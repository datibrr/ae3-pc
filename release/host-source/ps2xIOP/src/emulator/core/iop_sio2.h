// Protocol tables adapted from PCSX2 v1.7.4988, tree
// 8552a8983835612169a05398dac97b58c38bd983, SIO/Sio2.cpp and
// SIO/Pad/PadDualshock2.cpp. Copyright (C) 2002-2023 PCSX2 Dev Team.
// Memory-card DMA/absence profile additionally follows PCSX2
// da6bae1050843d47ef1a8c00a1708f0cfb9a0ff5 (SIO/Sio2.cpp and
// SIO/Memcard/MemoryCardProtocol.cpp), GPL-3.0-or-later.
// SPDX-License-Identifier: GPL-3.0-or-later
// See the accompanying PCSX2 COPYING.LGPLv3 and COPYING.GPLv3.
#pragma once

#include "ps2x/iop/research_failure.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <sstream>
#include <span>
#include <vector>

namespace ps2x::iop::detail
{
    struct IopSio2PadSample
    {
        bool connected = false;
        uint16_t buttons = 0u; // Active-low, libpad bit order.
        std::array<uint8_t, 4> axes{}; // RX, RY, LX, LY.
        std::array<uint8_t, 12> pressures{}; // Right .. R2, raw bus order.
    };

    // Optional private host capability. Implementations must provide a complete
    // synchronized snapshot; the IOP thread must never query UI input directly.
    class IopSio2PadHost
    {
    public:
        virtual ~IopSio2PadHost() = default;
        virtual bool sampleSio2Pad(uint32_t port, IopSio2PadSample &sample) const = 0;
    };

    // Explicit research configuration, separate from Pad and filesystem paths.
    // False means unconfigured, never an inferred absent memory card.
    class IopSio2MemoryCardHost
    {
    public:
        virtual ~IopSio2MemoryCardHost() = default;
        virtual bool sio2MemoryCardAbsent(uint32_t port, uint32_t slot) const = 0;
        virtual std::span<const uint8_t> sio2MemoryCardImage(uint32_t, uint32_t) const { return {}; }
        virtual bool sio2MemoryCardWritable(uint32_t, uint32_t) const { return false; }
        virtual void sio2MemoryCardProgram(uint32_t, uint32_t, uint32_t, std::span<const uint8_t>)
        { throw research::UnimplementedService("MC: no explicit flash-write backend"); }
        virtual void sio2MemoryCardErase(uint32_t, uint32_t, uint32_t)
        { throw research::UnimplementedService("MC: no explicit flash-erase backend"); }
    };

    class IopSio2
    {
    public:
        void attach(IopSio2PadHost *host) noexcept { m_host = host; }
        void attachMemoryCard(IopSio2MemoryCardHost *host) noexcept { m_memoryCardHost = host; }
        [[nodiscard]] bool attached() const noexcept { return m_host != nullptr; }

        // Optional private observer; no extra host sampling or guest writes.
        struct WireEvent
        {
            uint32_t descriptor = 0u, index = 0u, length = 0u;
            uint32_t send1 = 0u, send2 = 0u, recv1 = 0u, ctrl = 0u;
            size_t fifoBefore = 0u, fifoAfter = 0u, replyBytes = 0u;
            bool failed = false;
            std::array<uint8_t, 21> tx{}, rx{};
            // config, mode, analog light, lock, motor map[2], motors[2].
            std::array<uint8_t, 8> before{}, after{};
        };
        using WireObserver = void (*)(void *, const WireEvent &) noexcept;
        void attachWireObserver(void *owner, WireObserver observer) noexcept
        { m_wireOwner = owner; m_wireObserver = observer; }

        void reset()
        {
            m_send1 = {};
            m_send2 = {};
            m_send3 = {};
            m_pads = {};
            m_cards = {};
            m_input = {};
            m_inputSize = m_descriptor = 0u;
            m_output.clear();
            m_ctrl = 0x3BCu;
            m_recv1 = 0x1D100u;
            m_istat = 0u;
            m_irq = m_completed = false;
        }

        [[nodiscard]] static bool contains(uint32_t address, uint32_t width) noexcept
        {
            return address < 0x1F808284u && static_cast<uint64_t>(address) + width > 0x1F808200u;
        }

        uint8_t read8(uint32_t address)
        {
            if (address != 0x1F808264u || m_output.empty())
                fail("RX8 address or FIFO underflow", address);
            const auto value = m_output.front();
            m_output.pop_front();
            return value;
        }

        void write8(uint32_t address, uint8_t value)
        {
            if (address != 0x1F808260u || m_descriptor >= m_send3.size())
                fail("TX8 address or exhausted SEND3", address);
            const uint32_t descriptor = m_send3[m_descriptor];
            const uint32_t inputLength = (descriptor >> 8u) & 0x3FFu;
            const uint32_t outputLength = (descriptor >> 18u) & 0x3FFu;
            if (((descriptor & 0xFEu) != 0x40u && (descriptor & 0xFEu) != 0x42u) ||
                (descriptor & 0xF0000000u) != 0u || inputLength < 3u ||
                inputLength > m_input.size() || outputLength != inputLength)
                fail("unsupported SEND3 descriptor", descriptor);
            if (m_output.size() + inputLength > 512u)
                fail("RX FIFO capacity", descriptor);
            if (m_inputSize >= inputLength || m_inputSize >= m_input.size())
                fail("TX cursor outside descriptor", descriptor);
            m_input[m_inputSize++] = value;
            if (m_inputSize != inputLength)
                return;
            if (m_input[0] == 0x81u)
            {
                const uint32_t port = descriptor & 1u;
                if ((descriptor & 0xFEu) != 0x42u)
                    fail("unsupported memory-card PIO selector", descriptor);
                const auto image = m_memoryCardHost ? m_memoryCardHost->sio2MemoryCardImage(port, 0u) : std::span<const uint8_t>{};
                if (!image.empty())
                    completeReadOnlyCard(port, std::span(m_input.data(), inputLength), inputLength, outputLength, image);
                else
                {
                    if (m_memoryCardHost == nullptr || !m_memoryCardHost->sio2MemoryCardAbsent(port, 0u))
                        fail("unconfigured memory-card serial backend", port);
                    // Pinned Sio2::Memcard supplies two FF; absent PS1Read returns
                    // FF for each remaining actual input byte, before state/ACK.
                    if (m_input[1] != 0x52u)
                        fail("unsupported absent memory-card PIO command", m_input[1]);
                    for (uint32_t i = 0u; i < inputLength; ++i) m_output.push_back(0xFFu);
                    m_recv1 = 0x1D100u;
                }
            }
            else
            {
                if ((descriptor & 0xFEu) != 0x40u)
                    fail("unsupported Pad PIO selector", descriptor);
                completePadTraced(descriptor & 1u, inputLength);
            }
            m_inputSize = 0u;
            ++m_descriptor;
            m_completed = true;
        }

        // Source profile: PCSX2 da6bae1050843d47ef1a8c00a1708f0cfb9a0ff5.
        // DMA capacity and logical SEND3 length differ. Process complete DMA
        // blocks, then pad the source FIFO; no extra serial clocks are claimed.
        void writeDma(std::span<const uint8_t> input, uint32_t blockBytes)
        {
            if (blockBytes == 0u || input.empty() || input.size() % blockBytes != 0u ||
                m_inputSize != 0u || !m_output.empty())
                fail("DMA TX geometry or unread RX", blockBytes);
            for (size_t at = 0u; at < input.size(); at += blockBytes)
            {
                if (m_descriptor >= m_send3.size())
                    fail("DMA exhausted SEND3", static_cast<uint32_t>(m_descriptor));
                const uint32_t descriptor = m_send3[m_descriptor];
                const uint32_t logicalInput = (descriptor >> 8u) & 0x3FFu;
                const uint32_t logicalOutput = (descriptor >> 18u) & 0x3FFu;
                if ((descriptor & 0xFEu) != 0x72u || (descriptor & 0xF0000000u) != 0u ||
                    logicalInput < 2u || logicalInput > blockBytes || logicalInput != logicalOutput)
                    fail("unsupported memory-card DMA descriptor", descriptor);
                const auto block = input.subspan(at, blockBytes);
                if (block[0] != 0x81u)
                    fail("unsupported DMA serial device address", block[0]);
                const uint32_t port = descriptor & 1u;
                const auto image = m_memoryCardHost ? m_memoryCardHost->sio2MemoryCardImage(port, 0u) : std::span<const uint8_t>{};
                if (!image.empty())
                {
                    if (blockBytes > 512u) fail("bounded memory-card DMA block size", blockBytes);
                    completeReadOnlyCard(port, block, logicalInput, logicalOutput, image);
                }
                else
                {
                    if (m_memoryCardHost == nullptr || !m_memoryCardHost->sio2MemoryCardAbsent(port, 0u))
                        fail("unconfigured memory-card serial backend", port);
                    if (!((block[1] == 0x11u && logicalInput == 4u) ||
                          (block[1] == 0xF3u && logicalInput == 5u)) ||
                        !std::all_of(block.begin() + 2, block.end(), [](uint8_t v) { return v == 0u; }))
                        fail("unsupported absent memory-card command", block[1]);
                    // Memcard prefixes two FF; absent Probe/AuthF3 add four more
                    // (MemoryCardProtocol.cpp78..94,506..523 in the pinned source).
                    for (unsigned i = 0; i < 6u; ++i) m_output.push_back(0xFFu);
                }
                while (m_output.size() % blockBytes != 0u) m_output.push_back(0u);
                if (image.empty()) m_recv1 = 0x1D100u;
                ++m_descriptor;
                m_completed = true;
            }
        }

        void readDma(std::span<uint8_t> output)
        {
            if (output.empty() || output.size() > m_output.size())
                fail("DMA RX FIFO underflow", static_cast<uint32_t>(output.size()));
            for (auto &byte : output) byte = read8(0x1F808264u);
        }

        uint32_t read32(uint32_t address) const
        {
            if (!contains(address, 4u) || (address & 3u) != 0u)
                fail("unaligned word read", address);
            if (address < 0x1F808240u)
                return m_send3[(address - 0x1F808200u) / 4u];
            if (address < 0x1F808260u)
                return (address & 4u) ? m_send2[(address - 0x1F808244u) / 8u]
                                      : m_send1[(address - 0x1F808240u) / 8u];
            switch (address)
            {
            case 0x1F808268u: return m_ctrl;
            case 0x1F80826Cu: return m_recv1;
            case 0x1F808270u: return 0xFu;
            case 0x1F808274u: return 0u;
            case 0x1F808280u: return m_istat;
            default: fail("unsupported word read", address);
            }
        }

        void write32(uint32_t address, uint32_t value)
        {
            if (!contains(address, 4u) || (address & 3u) != 0u)
                fail("unaligned word write", address);
            if (address < 0x1F808240u)
            {
                if (m_inputSize != 0u && (address - 0x1F808200u) / 4u == m_descriptor)
                    fail("SEND3 changed during partial TX packet", address);
                // Pinned Sio2::SetSend3(0) resets the input descriptor cursor,
                // but does not discard unread output or reset pad configuration.
                if (address == 0x1F808200u)
                {
                    if (m_inputSize != 0u || !m_output.empty())
                        fail("new SEND3 before prior FIFO consumed", address);
                    m_descriptor = 0u;
                    m_completed = false;
                }
                m_send3[(address - 0x1F808200u) / 4u] = value;
                return;
            }
            if (address < 0x1F808260u)
            {
                if (address & 4u) m_send2[(address - 0x1F808244u) / 8u] = value;
                else m_send1[(address - 0x1F808240u) / 8u] = value;
                return;
            }
            if (address == 0x1F808280u)
            {
                m_istat = value; // Pinned IopHwWrite.cpp is a plain latch.
                return;
            }
            if (address != 0x1F808268u)
                fail("unsupported word write", address);
            if ((value & 1u) != 0u)
            {
                if (!m_completed || m_inputSize != 0u ||
                    (m_descriptor < m_send3.size() && ((m_send3[m_descriptor] >> 8u) & 0x3FFu) != 0u))
                    fail("START without completed TX command", value);
                m_irq = true;
            }
            // Pinned SetCtrl stores START unchanged; no invented auto-clear.
            m_ctrl = value;
        }

        [[nodiscard]] bool interruptPending() const noexcept { return m_irq; }
        void acknowledgeInterrupt() noexcept { m_irq = false; }

    private:
        // Read-only subset adapted from PCSX2 da6bae1050843d47ef1a8c00a1708f0cfb9a0ff5,
        // SIO/Sio2.cpp::Memcard and SIO/Memcard/MemoryCardProtocol.cpp.
        // Copyright (C) 2002-2026 PCSX2 Dev Team; GPL-3.0-or-later.
        struct MemoryCard
        {
            uint32_t sector = 0u, address = 0u;
            uint8_t terminator = 0x55u, sectorCommand = 0u;
            bool selected = false, goodSector = false;
        };

        void completeReadOnlyCard(uint32_t port, std::span<const uint8_t> packet,
                                  uint32_t logicalInput, uint32_t logicalOutput,
                                  std::span<const uint8_t> image)
        {
            const uint8_t command = packet.size() > 1u ? packet[1] : 0u;
            MemoryCard next = port < 2u ? m_cards[port] : MemoryCard{};
            const auto reject = [&](const char *reason) -> void {
                std::ostringstream text;
                text << "SIO2 readonly card: " << reason << " opcode=0x" << std::hex << unsigned(command)
                     << " port=" << port << " address=0x" << next.address << " sector=0x" << next.sector
                     << " logical_in=" << std::dec << logicalInput << " logical_out=" << logicalOutput
                     << " physical=" << packet.size();
                throw research::UnimplementedService(text.str());
            };
            if (port >= 2u || image.size() != 8650752u || packet.size() < 2u || packet[0] != 0x81u)
                reject("invalid bounded image/packet");
            std::vector<uint8_t> reply(2u, 0u); // Present PS2 card prefix, Sio2::Memcard.
            const auto end = [&](size_t length) {
                // Primary helper measures the shared FIFO, including earlier
                // DMA blocks which have not been read yet.
                while (m_output.size() + reply.size() < length - 2u) reply.push_back(0u);
                reply.push_back(0x2Bu);reply.push_back(next.terminator);
            };
            size_t consumed = 2u;
            uint32_t programAddress = 0u, programBytes = 0u;
            bool erase = false;
            uint32_t expectedLength = 0u;
            switch (command)
            {
            case 0x11u: expectedLength = 4u;end(4u); break; // Probe
            case 0xF3u: expectedLength = 5u;next.terminator = 0x55u;end(5u);break; // AuthF3 resets READY.
            case 0xF7u: // Primary AuthF7, card key-select handshake, no image write.
                if (packet.size() < 3u || packet[2] != 1u) reject("unsupported AuthF7 mode");
                consumed = 3u; expectedLength = 5u; end(5u); break;
            case 0xF0u: // Primary AuthXor; these packets only change virtual auth/serial state.
            {
                if (packet.size() < 3u) reject("short authentication command");
                const auto mode = packet[2]; consumed = 3u;
                switch (mode)
                {
                case 0x01u: case 0x02u: case 0x04u: case 0x0Fu: case 0x11u: case 0x13u:
                {
                    if (packet.size() < 14u) reject("short authentication read");
                    expectedLength = 14u; consumed = 11u; uint8_t checksum = 0u;
                    reply.insert(reply.end(), {0x00u, 0x2Bu});
                    for (unsigned i = 0u; i < 8u; ++i) { checksum ^= packet[3u+i]; reply.push_back(0u); }
                    reply.push_back(checksum); reply.push_back(next.terminator); break;
                }
                case 0x06u: case 0x07u: case 0x0Bu:
                    if (packet.size() < 14u) reject("short authentication write");
                    expectedLength = 14u; consumed = 12u; end(14u); break;
                case 0x00u: case 0x03u: case 0x05u: case 0x08u: case 0x09u: case 0x0Au:
                case 0x0Cu: case 0x0Du: case 0x0Eu: case 0x10u: case 0x12u: case 0x14u:
                    expectedLength = 5u; end(5u); break;
                default: reject("unsupported authentication subcommand");
                }
                break;
            }
            case 0xBFu: // Actual post-auth MCMAN boot probe; primary ignores its3 payload bytes.
                consumed = 5u; expectedLength = 5u; end(5u); break;
            case 0x21u: case 0x22u:
                if (!m_memoryCardHost || !m_memoryCardHost->sio2MemoryCardWritable(port, 0u))
                    reject("write/erase sector requires explicit work profile");
                [[fallthrough]];
            case 0x23u: // SetReadSector; the primary records bad XOR without inventing an error reply.
                if (packet.size() < 7u) reject("short sector command");
                next.sector = uint32_t(packet[2]) | (uint32_t(packet[3]) << 8u) |
                              (uint32_t(packet[4]) << 16u) | (uint32_t(packet[5]) << 24u);
                next.goodSector = (packet[2] ^ packet[3] ^ packet[4] ^ packet[5]) == packet[6];
                if (next.sector >= 16384u) reject("sector outside copied image");
                next.sectorCommand = command;
                next.address = 528u * next.sector;next.selected = true;consumed = 7u;expectedLength = 9u;end(9u);break;
            case 0x26u: // FileMemoryCard::GetSizeInfo:512B,16 sectors,16384 sectors,XOR0x52.
                expectedLength = 13u;
                reply.insert(reply.end(), {0x2Bu, 0x00u, 0x02u, 0x10u, 0x00u, 0x00u, 0x40u, 0x00u, 0x00u, 0x52u, next.terminator});
                break;
            case 0x27u:
                if (packet.size() < 3u) reject("short terminator command");
                next.terminator = packet[2];consumed = 3u;expectedLength = 5u;
                reply.insert(reply.end(), {0x00u, 0x2Bu, next.terminator});break;
            case 0x28u:
                expectedLength = 5u;
                reply.insert(reply.end(), {0x2Bu, next.terminator, next.terminator});break;
            case 0x43u:
            {
                if (packet.size() < 3u || !next.selected) reject("read without selected sector");
                const uint32_t length = packet[2];consumed = 3u;expectedLength = length + 6u;
                if (next.address > image.size() || length > image.size() - next.address)
                    reject("read outside copied image");
                reply.insert(reply.end(), {0x00u, 0x2Bu});uint8_t checksum = 0u;
                for (uint32_t i = 0u; i < length; ++i)
                { const auto value = image[next.address + i];reply.push_back(value);checksum ^= value; }
                reply.push_back(checksum);reply.push_back(next.terminator);next.address += length;break;
            }
            case 0x12u: // Primary UnknownWriteDeleteEnd, acknowledgement only.
                if (!m_memoryCardHost || !m_memoryCardHost->sio2MemoryCardWritable(port, 0u))
                    reject("write/delete end requires explicit work profile");
                expectedLength = 4u;end(4u);break;
            case 0x42u: // Primary WriteData: returned XOR, raw data including supplied spare.
            {
                if (!m_memoryCardHost || !m_memoryCardHost->sio2MemoryCardWritable(port, 0u) ||
                    !next.selected || next.sectorCommand != 0x22u || packet.size() < 3u)
                    reject("program requires explicit selected write sector");
                const uint32_t length = packet[2];
                if (length == 0u || packet.size() < length + 6u || next.address > image.size() || length > image.size() - next.address)
                    reject("invalid bounded program data");
                consumed = length + 3u;expectedLength = length + 6u;
                reply.insert(reply.end(), {0x00u, 0x2Bu});uint8_t checksum = 0u;
                for (uint32_t i = 0u; i < length; ++i) { checksum ^= packet[3u+i];reply.push_back(0u); }
                reply.push_back(checksum);reply.push_back(next.terminator);
                programAddress = next.address;programBytes = length;next.address += length;break;
            }
            case 0x82u:
                if (!m_memoryCardHost || !m_memoryCardHost->sio2MemoryCardWritable(port, 0u) ||
                    !next.selected || next.sectorCommand != 0x21u || next.address % (16u*528u) != 0u ||
                    next.address > image.size() || 16u*528u > image.size() - next.address)
                    reject("erase requires explicit aligned selected block");
                erase = true;expectedLength = 4u;end(4u);break;
            case 0x81u: expectedLength = 4u;end(4u);break;
            default: reject("unsupported command; writes/erase are forbidden");
            }
            // Only the proven full-duplex form. Physical DMA padding is separate
            // from SEND3 length and is never treated as additional serial clocks.
            // The primary handlers only consume their declared parameters.
            // Remaining clock bytes (e.g. actual GetSpecs TX[2]=55) and DMA
            // capacity padding are discarded by Sio2::Write before the next command.
            if (logicalInput != expectedLength || logicalOutput != expectedLength || consumed > logicalInput ||
                logicalInput > packet.size())
                reject("unsupported logical length");
            if (m_output.size() + reply.size() > 8192u) reject("RX FIFO bound");
            // Validate the complete packet before any persistent media effect.
            if (programBytes != 0u)
                m_memoryCardHost->sio2MemoryCardProgram(port, 0u, programAddress, packet.subspan(3u, programBytes));
            if (erase) m_memoryCardHost->sio2MemoryCardErase(port, 0u, next.address);
            for (uint8_t byte : reply) m_output.push_back(byte);
            m_cards[port] = next;m_recv1 = 0x1100u;
        }

        struct Pad
        {
            bool config = false;
            uint8_t mode = 0x41u;
            bool analogLight = false;
            bool analogLocked = false;
            std::array<uint8_t, 2> motorMap{0xFFu, 0xFFu};
            std::array<uint8_t, 2> motors{};
        };

        [[noreturn]] static void fail(const char *reason, uint32_t value)
        {
            std::ostringstream out;
            out << "SIO2 L1: " << reason << " value=0x" << std::hex << value;
            throw research::UnimplementedService(out.str());
        }

        std::array<uint8_t, 8> wirePadState(uint32_t port) const noexcept
        {
            const auto &pad = m_pads[port];
            return {static_cast<uint8_t>(pad.config), pad.mode,
                    static_cast<uint8_t>(pad.analogLight), static_cast<uint8_t>(pad.analogLocked),
                    pad.motorMap[0], pad.motorMap[1], pad.motors[0], pad.motors[1]};
        }

        void completePadTraced(uint32_t port, uint32_t length)
        {
            if (!m_wireObserver)
                return completePad(port, length);
            WireEvent event;
            event.descriptor = m_send3[m_descriptor];
            event.index = static_cast<uint32_t>(m_descriptor);
            event.length = length;
            event.send1 = m_send1[port]; event.send2 = m_send2[port];
            event.ctrl = m_ctrl; event.tx = m_input;
            event.before = wirePadState(port);
            event.fifoBefore = m_output.size();
            const auto publish = [&]() noexcept
            {
                event.after = wirePadState(port);
                event.recv1 = m_recv1;
                event.fifoAfter = m_output.size();
                if (event.fifoAfter >= event.fifoBefore)
                {
                    event.replyBytes = std::min(event.fifoAfter - event.fifoBefore, event.rx.size());
                    for (size_t i = 0u; i < event.replyBytes; ++i)
                        event.rx[i] = m_output[event.fifoBefore + i];
                }
                m_wireObserver(m_wireOwner, event);
            };
            try { completePad(port, length); }
            catch (...) { event.failed = true; publish(); throw; }
            publish();
        }

        void completePad(uint32_t port, uint32_t length)
        {
            if (m_input[0] != 0x01u)
                fail("unsupported serial device address", m_input[0]);
            if (m_host == nullptr)
                fail("missing synchronized Pad host", port);
            IopSio2PadSample sample;
            if (!m_host->sampleSio2Pad(port, sample))
                fail("Pad snapshot unavailable", port);
            std::array<uint8_t, 21> reply{};
            reply[0] = 0xFFu;
            if (!sample.connected)
            {
                // Pinned PadNotConnected: leading SIO2 FF, then zero bytes.
                for (uint32_t i = 0u; i < length; ++i) m_output.push_back(reply[i]);
                m_recv1 = 0x1100u; // Sio2::Pad also uses this for absent pads.
                return;
            }
            Pad next = m_pads[port];
            const uint8_t command = m_input[1];
            reply[1] = next.config ? 0xF3u : next.mode;
            reply[2] = 0x5Au;
            if (command != 0x42u && command != 0x43u && length != 9u)
                fail("configuration command length", length);
            if (command == 0x42u && length != 5u && length != 9u && length != 21u)
                fail("poll command length", length);
            if (command == 0x43u && length != 3u && length != 5u && length != 9u && length != 21u)
                fail("config command length", length);
            switch (command)
            {
            case 0x40u: reply[5] = 2u; reply[8] = 0x5Au; break;
            case 0x41u:
                if (next.mode == 0x73u || next.mode == 0x79u)
                { reply[3] = reply[4] = 0xFFu; reply[5] = 3u; reply[8] = 0x5Au; }
                break;
            case 0x42u:
                reply[3] = static_cast<uint8_t>(sample.buttons);
                reply[4] = static_cast<uint8_t>(sample.buttons >> 8u);
                for (uint32_t i = 5u; i < length && i < 9u; ++i) reply[i] = sample.axes[i - 5u];
                for (uint32_t i = 9u; i < length; ++i) reply[i] = sample.pressures[i - 9u];
                next.motors = {m_input[3], m_input[4]};
                break;
            case 0x43u:
                // A three-byte prefix has no fourth-byte configuration selector.
                if (length > 3u)
                    next.config = m_input[3] != 0u;
                break;
            case 0x44u:
                next.analogLight = m_input[3] != 0u;
                next.mode = next.analogLight ? 0x73u : 0x41u;
                next.analogLocked = m_input[4] == 3u;
                break;
            case 0x45u:
                reply[3] = 3u; reply[4] = 2u; reply[5] = next.analogLight;
                reply[6] = 2u; reply[7] = 1u;
                break;
            case 0x46u:
                if (m_input[3] > 1u) fail("unsupported 46 selector", m_input[3]);
                reply[5] = 1u; reply[6] = m_input[3] ? 1u : 2u;
                reply[7] = m_input[3] ? 1u : 0u; reply[8] = m_input[3] ? 0x14u : 0x0Au;
                break;
            case 0x47u: reply[5] = 2u; reply[7] = 1u; break;
            case 0x4Cu:
                if (m_input[3] > 1u) fail("unsupported 4C selector", m_input[3]);
                reply[6] = m_input[3] ? 7u : 4u;
                break;
            case 0x4Du:
                for (uint32_t i = 3u; i < 9u; ++i) reply[i] = 0xFFu;
                reply[3] = next.motorMap[0]; reply[4] = next.motorMap[1];
                next.motorMap = {m_input[3], m_input[4]};
                break;
            case 0x4Fu:
            {
                const uint32_t mask = m_input[3] | (m_input[4] << 8u) | (m_input[5] << 16u);
                if (mask != 0x3Fu && mask != 0x3FFFFu)
                    fail("unsupported response-byte mask", mask);
                next.mode = mask == 0x3Fu ? 0x73u : 0x79u;
                next.analogLight = true; reply[8] = 0x5Au;
                break;
            }
            default: fail("unknown Pad command", command);
            }
            m_pads[port] = next;
            for (uint32_t i = 0u; i < length; ++i) m_output.push_back(reply[i]);
            m_recv1 = 0x1100u;
        }

        void *m_wireOwner = nullptr;
        WireObserver m_wireObserver = nullptr;
        IopSio2PadHost *m_host = nullptr; // Host outlives IOP subsystem.
        IopSio2MemoryCardHost *m_memoryCardHost = nullptr;
        std::array<uint32_t, 4> m_send1{}, m_send2{};
        std::array<uint32_t, 16> m_send3{};
        std::array<Pad, 2> m_pads{};
        std::array<MemoryCard, 2> m_cards{};
        std::array<uint8_t, 21> m_input{};
        size_t m_inputSize = 0u, m_descriptor = 0u;
        std::deque<uint8_t> m_output;
        uint32_t m_ctrl = 0x3BCu, m_recv1 = 0x1D100u, m_istat = 0u;
        bool m_irq = false, m_completed = false;
    };
}
