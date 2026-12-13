// SPDX-License-Identifier: GPL-3.0-or-later
// Input/table and raw-bit/VLC semantics adapted from PCSX2 v1.7.4988 IPU.cpp/IPU.h,
// IPU_Fifo.cpp and the table/bit-buffer portions of IPU_MultiISA.cpp.
// Copyright (C) 2002-2022 PCSX2 Dev Team. Original notices and exact source
// provenance are retained with this private delivery. BDEC is supplied by the private adapter.
// MPEG VLC provenance: Copyright (C) 2000-2002 Michel Lespinasse;
// Copyright (C) 1999-2000 Aaron Holtzman. See the included table notice.
#pragma once

#include "ps2x/iop/research_failure.h"
#include "ps2_ipu_vlc_tables.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace ps2x::ipu
{
    class BdecAdapter;
    // One stationary register/FIFO/table owner per PS2Memory, with an optional BDEC adapter.

    class InitState
    {
    public:
        InitState() noexcept = default;
        InitState(const InitState &) = delete;
        InitState &operator=(const InitState &) = delete;
        InitState(InitState &&) = delete;
        InitState &operator=(InitState &&) = delete;
        BdecAdapter &bdecAdapter(); // Defined after the private adapter is complete.
        BdecAdapter *existingBdecAdapter() const noexcept { return m_bdecAdapter.get(); }
        uint64_t eeCycle() const noexcept { return m_eeCycle; }
        void setEeCycle(uint64_t cycle) noexcept { m_eeCycle = cycle; }
        void reset() noexcept
        {
            // Whole-device cold reset: discard the borrowing decoder first.
            // No move/copy can transfer its InitState reference to another owner.
            m_bdecAdapter.reset();
            m_eeCycle = 0u;
            m_input = {};
            m_internal = {};
            m_readPosition = m_writePosition = m_inputCount = 0u;
            m_bitPosition = m_internalCount = m_control = 0u;
            m_commandData = m_commandBusy = m_top = m_topBusy = 0u;
            m_pending = Pending::None;
            m_lastOpcode = m_vdecTable = 0u;
            m_vdecResultReady = false;
            m_tableBytes = 0u;
            m_interrupt = false;
            m_inputDataRequested = true;
            m_intra = {};
            m_nonIntra = {};
            m_vq = {};
            m_thresholds = {};
        }

        void writeControl(uint32_t value)
        {
            if ((value & 0x40000000u) != 0u && (m_lastOpcode == 1u || m_lastOpcode == 2u) && (m_control & 0x80000000u) != 0u)
                throw ps2x::iop::research::UnimplementedService("IPU InitState: active external image-decoder reset requires its owner");
            m_control = (value & 0x47F30000u) | (m_control & 0x8000FFFFu);
            if ((m_control & 0x00030000u) == 0x00030000u)
                m_control = (m_control & ~0x00030000u) | 0x00010000u;
            if ((value & 0x40000000u) != 0u)
            {
                clearInput();
                m_control &= 0x07F30000u;
                m_commandData = 0u;
                m_commandBusy = 0u;
                m_top = 0u; // TOP.BUSY is retained by soft reset.
                m_thresholds = {};
                m_pending = Pending::None;
                m_lastOpcode = 0u;
                m_tableBytes = 0u;
                m_interrupt = true;
                // Soft reset retains quantization and VQ tables, unlike reset().
            }
        }

        void issueCommand(uint32_t value)
        {
            if ((m_lastOpcode == 1u || m_lastOpcode == 2u) && (m_control & 0x80000000u) != 0u)
                throw ps2x::iop::research::UnimplementedService("IPU InitState: active external image-decoder command requires its owner");
            const uint32_t opcode = value >> 28u;
            if (opcode != 0u && opcode != 3u && opcode != 4u && opcode != 5u && opcode != 6u && opcode != 9u)
                throw ps2x::iop::research::UnimplementedService("IPU InitState: unsupported decoder/command");
            if (m_pending != Pending::None && opcode != 0u)
                throw ps2x::iop::research::UnimplementedService("IPU InitState: command replacement while BUSY is unsupported");

            m_lastOpcode = opcode;
            m_control &= ~0x0000C000u; // Accepted commands clear ECD/SCD.
            if (opcode == 0u)
            {
                clearInput();
                m_bitPosition = value & 0x7Fu;
                m_control &= ~0x8000C00Fu;
                m_commandBusy = 0u;
                m_pending = Pending::None;
                m_tableBytes = 0u;
                m_interrupt = true;
                return;
            }
            if (opcode == 9u)
            {
                m_thresholds[0] = static_cast<uint16_t>(value & 0x1FFu);
                m_thresholds[1] = static_cast<uint16_t>((value >> 16u) & 0x1FFu);
                m_control &= ~0x80000000u;
                m_interrupt = true;
                return;
            }
            if (opcode == 3u || opcode == 4u)
            {
                m_pending = opcode == 3u ? Pending::Vdec : Pending::Fdec;
                m_vdecTable = (value >> 26u) & 3u;
                m_vdecResultReady = false;
                m_control |= 0x80000000u;
                m_commandBusy = 0x80000000u;
                m_topBusy = 0x80000000u;
                advance(value & 0x3Fu); // FB is applied once, even if input is not ready.
                progressCommand();
                return;
            }
            m_pending = opcode == 6u ? Pending::Vq :
                        (value & 0x08000000u) != 0u ? Pending::NonIntra : Pending::Intra;
            m_tableBytes = 0u;
            m_control |= 0x80000000u;
            if (opcode == 5u)
                advance(value & 0x3Fu);
            progressCommand();
        }

        void pushInputQword(const uint8_t *bytes)
        {
            if (!bytes || m_inputCount == m_input.size())
                throw ps2x::iop::research::UnimplementedService("IPU InitState: input FIFO full or missing Qword");
            std::memcpy(m_input[m_writePosition].data(), bytes, 16u);
            m_writePosition = (m_writePosition + 1u) % m_input.size();
            ++m_inputCount;
            if (m_inputCount == m_input.size())
                m_inputDataRequested = false;
            progressCommand();
        }

        uint32_t readWord(uint32_t physicalAddress)
        {
            switch (physicalAddress)
            {
            case 0x10002000u:
                // A read can prefetch a Qword into the bit buffer, but consumes
                // no stream bits and never completes a pending command.
                if (m_lastOpcode != 3u && m_lastOpcode != 4u && fillBuffer(32u))
                {
                    uint8_t bytes[4];
                    readBits(bytes, 4u);
                    m_commandData = (uint32_t(bytes[0]) << 24u) | (uint32_t(bytes[1]) << 16u) |
                                    (uint32_t(bytes[2]) << 8u) | uint32_t(bytes[3]);
                }
                return m_commandData;
            case 0x10002004u: return m_commandBusy;
            case 0x10002010u: return (m_control & ~0xFu) | static_cast<uint32_t>(m_inputCount);
            case 0x10002020u:
                return (m_bitPosition & 0x7Fu) | (static_cast<uint32_t>(m_inputCount) << 8u) |
                       (m_internalCount << 16u);
            case 0x10002030u: return m_top;
            case 0x10002034u: return m_topBusy;
            default:
                throw ps2x::iop::research::UnimplementedService("IPU InitState: unsupported word register");
            }
        }

        struct Snapshot
        {
            uint32_t control;
            uint32_t commandData;
            uint32_t commandBusy;
            uint32_t topData;
            uint32_t topBusy;
            uint32_t bitPointer;
            uint32_t bitPosition;
            uint32_t inputQwords;
            uint32_t internalQwords;
            uint32_t opcode;
            uint32_t pendingPhase; // 0 none,1 intra,2 non-intra,3 VQ,4 FDEC,5 VDEC
            uint32_t tableBytes;
            uint32_t vdecTable;
            bool vdecResultReady;
            bool dataRequested;
            bool interruptPending;
        };

        // Passive diagnostics only: no MMIO read, prefetch, command progress or IRQ ACK.
        Snapshot snapshot() const noexcept
        {
            return Snapshot{
                (m_control & ~0xFu) | static_cast<uint32_t>(m_inputCount),
                m_commandData, m_commandBusy, m_top, m_topBusy,
                (m_bitPosition & 0x7Fu) | (static_cast<uint32_t>(m_inputCount) << 8u) | (m_internalCount << 16u),
                m_bitPosition, static_cast<uint32_t>(m_inputCount), m_internalCount,
                m_lastOpcode, static_cast<uint32_t>(m_pending), static_cast<uint32_t>(m_tableBytes),
                m_vdecTable, m_vdecResultReady, m_inputDataRequested, m_interrupt};
        }

        size_t inputQwordCapacity() const noexcept { return m_input.size() - m_inputCount; }
        bool inputDataRequested() const noexcept { return m_inputDataRequested; }

        bool consumeInterrupt() noexcept
        {
            const bool pending = m_interrupt;
            m_interrupt = false;
            return pending;
        }

        const std::array<uint8_t, 64> &intraQuantization() const noexcept { return m_intra; }
        const std::array<uint8_t, 64> &nonIntraQuantization() const noexcept { return m_nonIntra; }
        const std::array<uint8_t, 32> &vqTable() const noexcept { return m_vq; }
        const std::array<uint16_t, 2> &thresholds() const noexcept { return m_thresholds; }

    private:
        friend class BdecAdapter;
        enum class Pending { None, Intra, NonIntra, Vq, Fdec, Vdec };

        void clearInput() noexcept
        {
            m_input = {};
            m_internal = {};
            m_readPosition = 0u;
            m_writePosition = 0u;
            m_inputCount = 0u;
            m_bitPosition = 0u;
            m_internalCount = 0u;
            m_inputDataRequested = true;
        }

        bool popInput(uint8_t *bytes) noexcept
        {
            // PCSX2 IPU_Fifo input requests another burst at the low watermark,
            // not whenever a single slot opens after a full FIFO.
            if (m_inputCount <= 1u)
                m_inputDataRequested = true;
            if (m_inputCount == 0u)
                return false;
            std::memcpy(bytes, m_input[m_readPosition].data(), 16u);
            m_readPosition = (m_readPosition + 1u) % m_input.size();
            --m_inputCount;
            return true;
        }

        bool fillBuffer(uint32_t bits) noexcept
        {
            while (m_internalCount * 128u < m_bitPosition + bits)
            {
                if (m_internalCount == 2u || !popInput(m_internal.data() + m_internalCount * 16u))
                    return false;
                ++m_internalCount;
            }
            return true;
        }

        void advance(uint32_t bits) noexcept
        {
            (void)fillBuffer(bits);
            m_bitPosition += bits;
            if (m_bitPosition >= 128u)
            {
                m_bitPosition -= 128u;
                if (m_internalCount == 2u)
                {
                    std::memcpy(m_internal.data(), m_internal.data() + 16u, 16u);
                    m_internalCount = 1u;
                }
                else
                    m_internalCount = popInput(m_internal.data()) ? 1u : 0u;
            }
        }

        void readBits(uint8_t *bytes, size_t count) const noexcept
        {
            const size_t offset = m_bitPosition / 8u;
            const uint32_t shift = m_bitPosition & 7u;
            for (size_t index = 0u; index < count; ++index)
            {
                const uint32_t current = uint32_t(m_internal[offset + index]) << shift;
                const uint32_t next = shift == 0u ? 0u : uint32_t(m_internal[offset + index + 1u]) >> (8u - shift);
                bytes[index] = static_cast<uint8_t>(current | next);
            }
        }

        uint32_t peekBits(uint32_t count) const noexcept
        {
            uint8_t bytes[4];
            readBits(bytes, 4u);
            const uint32_t word = (uint32_t(bytes[0]) << 24u) | (uint32_t(bytes[1]) << 16u) |
                                  (uint32_t(bytes[2]) << 8u) | uint32_t(bytes[3]);
            return word >> (32u - count);
        }

        uint32_t decodeVdec() noexcept
        {
            using namespace ps2x::ipu::vlc;
            if (m_vdecTable == 0u)
            {
                const uint32_t code = peekBits(16u);
                const MBAtab *entry = nullptr;
                if (code >= 4096u)
                    entry = &MBA.mba5[peekBits(5u) - 2u];
                else if (code >= 768u)
                    entry = &MBA.mba11[peekBits(11u) - 24u];
                else
                {
                    const uint32_t prefix = peekBits(11u);
                    if (prefix == 8u || (prefix == 15u && (m_control & 0x00800000u) != 0u))
                    {
                        advance(11u);
                        return prefix == 8u ? 0x000B0023u : 0x000B0022u;
                    }
                    return 0u;
                }
                advance(entry->len);
                return uint32_t(entry->mba + 1u) | (uint32_t(entry->len) << 16u);
            }
            if (m_vdecTable == 1u)
            {
                uint32_t pictureType = (m_control >> 24u) & 7u;
                if (pictureType == 0u) pictureType = 1u;
                // VDEC forces frame_pred_frame_dct=1. The supported command set
                // leaves the reset picture_structure=FRAME_PICTURE unchanged;
                // BDEC/IDEC remain strict and must own its updates when added.
                const MBtab *entry = nullptr;
                if (pictureType == I_TYPE)
                {
                    const uint32_t code = peekBits(2u);
                    if (code == 0u) return 0u;
                    entry = &MB_I[code >> 1u];
                }
                else if (pictureType == P_TYPE || pictureType == B_TYPE)
                {
                    const uint32_t code = peekBits(6u);
                    if (code == 0u) return 0u;
                    entry = pictureType == P_TYPE ? &MB_P[code >> 1u] : &MB_B[code];
                }
                else if (pictureType == D_TYPE)
                {
                    const uint32_t code = peekBits(1u);
                    advance(1u);
                    return code == 0u ? 0u : 0x00010001u;
                }
                else return 0u;
                advance(entry->len);
                uint32_t modes = entry->modes;
                if (pictureType == B_TYPE)
                    return modes | uint32_t(MC_FRAME) | (uint32_t(entry->len) << 16u);
                if (pictureType == P_TYPE && (modes & MACROBLOCK_MOTION_FORWARD) != 0u)
                    modes |= MC_FRAME;
                return modes;
            }
            if (m_vdecTable == 2u)
            {
                const uint32_t code = peekBits(16u);
                if ((code & 0x8000u) != 0u)
                {
                    advance(1u);
                    return 0x00010000u;
                }
                const MVtab &entry = ((code & 0xF000u) != 0u || (code & 0xFC00u) == 0x0C00u)
                                         ? MV_4[peekBits(4u)] : MV_10[peekBits(10u)];
                advance(entry.len);
                const bool negative = peekBits(1u) != 0u;
                advance(1u);
                const int32_t magnitude = int32_t(entry.delta) + 1;
                const uint32_t delta = static_cast<uint32_t>(negative ? -magnitude : magnitude);
                return delta | (uint32_t(entry.len) << 16u);
            }
            const DMVtab &entry = DMV_2[peekBits(2u)];
            advance(entry.len);
            return static_cast<uint32_t>(int32_t(entry.dmv)) | (uint32_t(entry.len) << 16u);
        }

        void progressCommand() noexcept
        {
            if (m_pending == Pending::None)
                return;
            if (m_pending == Pending::Vdec)
            {
                if (!m_vdecResultReady)
                {
                    if (!fillBuffer(32u)) return;
                    m_commandData = decodeVdec();
                    if (m_commandData == 0u) m_control |= 0x00004000u;
                    m_vdecResultReady = true;
                }
                // VDEC has already consumed its VLC. If TOP needs another
                // Qword, retain that result and resume only this refill phase.
                if (!fillBuffer(32u)) return;
                m_top = peekBits(32u);
                m_commandBusy = 0u;
                m_topBusy = 0u;
                m_pending = Pending::None;
                m_control &= ~0x80000000u;
                m_interrupt = true;
                return;
            }
            if (m_pending == Pending::Fdec)
            {
                if (!fillBuffer(32u))
                    return;
                uint8_t bytes[4];
                readBits(bytes, 4u); // FDEC peeks; only the command's FB advances the stream.
                m_commandData = (uint32_t(bytes[0]) << 24u) | (uint32_t(bytes[1]) << 16u) |
                                (uint32_t(bytes[2]) << 8u) | uint32_t(bytes[3]);
                m_top = m_commandData;
                m_commandBusy = 0u;
                m_topBusy = 0u;
                m_pending = Pending::None;
                m_control &= ~0x80000000u;
                m_interrupt = true;
                return;
            }
            uint8_t *table = m_pending == Pending::Vq ? m_vq.data() :
                             m_pending == Pending::Intra ? m_intra.data() : m_nonIntra.data();
            const size_t required = m_pending == Pending::Vq ? m_vq.size() : m_intra.size();
            while (m_tableBytes < required)
            {
                if (!fillBuffer(64u))
                    return;
                readBits(table + m_tableBytes, 8u);
                advance(64u);
                m_tableBytes += 8u;
            }
            m_pending = Pending::None;
            m_control &= ~0x80000000u;
            m_interrupt = true;
        }

        std::shared_ptr<BdecAdapter> m_bdecAdapter;
        uint64_t m_eeCycle = 0u;
        std::array<std::array<uint8_t, 16>, 8> m_input{};
        std::array<uint8_t, 32> m_internal{};
        size_t m_readPosition = 0u;
        size_t m_writePosition = 0u;
        size_t m_inputCount = 0u;
        uint32_t m_bitPosition = 0u;
        uint32_t m_internalCount = 0u;
        uint32_t m_control = 0u;
        uint32_t m_commandData = 0u;
        uint32_t m_commandBusy = 0u;
        uint32_t m_top = 0u;
        uint32_t m_topBusy = 0u;
        Pending m_pending = Pending::None;
        uint32_t m_lastOpcode = 0u;
        uint32_t m_vdecTable = 0u;
        bool m_vdecResultReady = false;
        size_t m_tableBytes = 0u;
        bool m_interrupt = false;
        bool m_inputDataRequested = true;
        std::array<uint8_t, 64> m_intra{};
        std::array<uint8_t, 64> m_nonIntra{};
        std::array<uint8_t, 32> m_vq{};
        std::array<uint16_t, 2> m_thresholds{};
    };
}
