#include "iop_memory.h"
#include "iop_spu2_registers.h"
#include "iop_sif_smflag.h"
#include "ps2x/iop/research_failure.h"
#include "../imports/iop_cdvd.h"
#include "ps2x/research_observation.h"

#include <algorithm>
#include <cstring>
#include <sstream>

namespace ps2x::iop::detail
{
    void IopMemory::writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const
    {
        const std::string key(prefix);
        writer.value(key + ".schema", 1u);
        // Read stored fields only. MMIO reads may consume SIO2/CDVD/SPU2 work.
        writer.bytes(key + ".ram", m_ram.data(), m_ram.size());
        writer.bytes(key + ".owned", m_owned.data(), m_owned.size());
        writer.bytes(key + ".scratch", m_scratch.data(), m_scratch.size());
        writer.scalar(key + ".rawRpcCallActive", m_rawRpcCallActive);
        writer.scalar(key + ".heapCursor", m_heapCursor);
        writer.scalar(key + ".interruptStatus", m_interruptStatus);
        writer.scalar(key + ".interruptMask", m_interruptMask);
        writer.scalar(key + ".interruptControl", m_interruptControl);
        std::vector<uint32_t> addresses;
        addresses.reserve(m_hardware.size());
        for (const auto &[address, value] : m_hardware) addresses.push_back(address);
        std::sort(addresses.begin(), addresses.end());
        writer.value(key + ".hardware.count", addresses.size());
        for (const uint32_t address : addresses)
            writer.scalar(key + ".hardware." + std::to_string(address), m_hardware.at(address));
        // Allocation order is retained: the allocator scans this vector.
        writer.value(key + ".allocations.count", m_allocations.size());
        for (size_t index = 0u; index < m_allocations.size(); ++index)
        {
            const std::string item = key + ".allocations." + std::to_string(index);
            writer.scalar(item + ".address", m_allocations[index].address);
            writer.scalar(item + ".size", m_allocations[index].size);
        }
        writer.value(key + ".dmaStart.present", m_dmaStart.has_value());
        if (m_dmaStart)
        {
            writer.scalar(key + ".dmaStart.irq", m_dmaStart->irq);
            writer.scalar(key + ".dmaStart.delayCycles", m_dmaStart->delayCycles);
        }
        for (size_t channel = 0u; channel < m_sio2Dma.size(); ++channel)
        {
            const std::string item = key + ".sio2Dma." + std::to_string(channel + 11u);
            for (size_t index = 0u; index < m_sio2Dma[channel].size(); ++index)
                writer.scalar(item + "." + std::to_string(index), m_sio2Dma[channel][index]);
            writer.scalar(item + ".completions", m_sio2DmaCompletions[channel]);
        }
        writer.value(key + ".coverage.sio2Device", 0u);
        writer.value(key + ".coverage.cdvdDevice", 0u);
        writer.value(key + ".coverage.spu2Device", 0u);
    }

    namespace
    {
        bool isSio2DmaRegister(uint32_t address)
        {
            return address >= 0x1F801540u && address <= 0x1F801558u &&
                   (address & 3u) == 0u && (address & 0xFu) <= 8u;
        }

        bool isSpu2DmaRegister(uint32_t address)
        {
            return (address >= 0x1F8010C0u && address <= 0x1F8010CCu) ||
                   (address >= 0x1F801500u && address <= 0x1F80150Cu);
        }

        bool isCdvdRegister(uint32_t address, uint32_t width = 1u)
        {
            return address < 0x1F402040u && static_cast<uint64_t>(address) + width > 0x1F402000u;
        }

        constexpr uint32_t kDpcr1Address = 0x1F8010F0u;
        constexpr uint32_t kDpcr2Address = 0x1F801570u;
        // Supported HLE boot/reset profile: PAL-ROM DMACMAN entryb38 writes
        // this software initialization value. It is not a power-on measurement.
        constexpr uint32_t kDmacmanDpcr2Initial = 0x07777777u;

        // Original LIBSD1550 configures only these SPU2 bus mappings/delays.
        // Other values need a separate provider; these are not generic latches.
        std::optional<uint32_t> ssbusConfigurationValue(uint32_t address)
        {
            switch (address)
            {
            case 0x1F801404u: return 0xBF900000u;
            case 0x1F80140Cu: return 0xBF900800u;
            case 0x1F801014u:
            case 0x1F801414u: return 0x200B31E1u;
            default: return std::nullopt;
            }
        }

        bool overlapsBusConfiguration(uint32_t address, uint32_t width)
        {
            for (uint32_t base : {kDpcr1Address, 0x1F801404u, 0x1F80140Cu, 0x1F801014u, 0x1F801414u})
                if (address < base + 4u && static_cast<uint64_t>(address) + width > base)
                    return true;
            return false;
        }

        bool overlapsDpcr2(uint32_t address, uint32_t width)
        {
            return address < kDpcr2Address + 4u &&
                static_cast<uint64_t>(address) + width > kDpcr2Address;
        }

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }
    }

    IopMemory::IopMemory()
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize)
    {
        reset();
    }

    void IopMemory::reset()
    {
        m_sio2.reset();
        if (m_sifSmflag != nullptr)
            m_sifSmflag->resetSifSmflag();
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_hardware.clear();
        // PAL-ROM DMACMAN b60..b68 initializes DPCR1 to the same profile.
        m_hardware[kDpcr1Address] = kDmacmanDpcr2Initial;
        m_hardware[kDpcr2Address] = kDmacmanDpcr2Initial;
        m_allocations.clear();
        m_heapCursor = HeapBase;
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_dmaStart.reset();
        m_sio2Dma = {};
        m_sio2DmaCompletions = {};
    }

    uint32_t IopMemory::physicalAddress(uint32_t address) noexcept
    {
        return address & 0x1FFFFFFFu;
    }

    uint8_t IopMemory::read8(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys < 0x1F80155Cu && static_cast<uint64_t>(phys) + 1u > 0x1F801540u))
            throw research::UnimplementedService("SIO2 DMA: unsupported register width/alignment");
        if (overlapsBusConfiguration(phys, 1u))
            throw research::UnimplementedService("IOP bus configuration: unsupported read width/alignment");
        if (overlapsDpcr2(phys, 1u))
            throw research::UnimplementedService("DPCR2 L1: unsupported read width/alignment");
        if (IopSio2::contains(phys, 1u))
        {
            return m_sio2.read8(phys);
        }
        if (phys >= Spu2Base && phys < Spu2End &&
            (m_spu2Registers != nullptr || research::strictUnimplemented))
            throw research::UnimplementedService("SPU2 L1: unsupported register access width");
        if (phys < 0x1D000034u && static_cast<uint64_t>(phys) + 1u > 0x1D000030u)
            throw research::UnimplementedService("SIF SMFLAG: unsupported IOP access width or alignment");
        if (isCdvdRegister(phys))
        {
            if (m_cdvdDevice == nullptr)
                throw research::UnimplementedService("CDVD L1: missing device owner");
            return m_cdvdDevice->readRegister8(phys);
        }
        if (phys < RamSize)
            return m_ram[phys];
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    uint16_t IopMemory::read16(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys < 0x1F80155Cu && static_cast<uint64_t>(phys) + 2u > 0x1F801540u))
            throw research::UnimplementedService("SIO2 DMA: unsupported register width/alignment");
        if (overlapsBusConfiguration(phys, 2u))
            throw research::UnimplementedService("IOP bus configuration: unsupported read width/alignment");
        if (overlapsDpcr2(phys, 2u))
            throw research::UnimplementedService("DPCR2 L1: unsupported read width/alignment");
        if (IopSio2::contains(phys, 2u))
        {
            throw research::UnimplementedService("SIO2 L1: unsupported halfword read");
        }
        if (phys >= Spu2Base && phys < Spu2End &&
            (m_spu2Registers != nullptr || research::strictUnimplemented))
        {
            if ((phys & 1u) != 0u)
                throw research::UnimplementedService("SPU2 L1: unaligned register access");
            if (m_spu2Registers == nullptr)
                throw research::UnimplementedService("SPU2 L1: missing device owner");
            return m_spu2Registers->readRegister16(phys);
        }
        if (phys < 0x1D000034u && static_cast<uint64_t>(phys) + 2u > 0x1D000030u)
            throw research::UnimplementedService("SIF SMFLAG: unsupported IOP access width or alignment");
        if (isCdvdRegister(phys, 2u))
            throw research::UnimplementedService("CDVD L1: unsupported access width");
        if (phys + 1u < RamSize)
        {
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys < 0x1F80155Cu && static_cast<uint64_t>(phys) + 4u > 0x1F801540u) && !isSio2DmaRegister(phys))
            throw research::UnimplementedService("SIO2 DMA: unsupported register width/alignment");
        if (overlapsBusConfiguration(phys, 4u) && (phys & 3u) != 0u)
            throw research::UnimplementedService("IOP bus configuration: unsupported read width/alignment");
        if (overlapsDpcr2(phys, 4u) && phys != kDpcr2Address)
            throw research::UnimplementedService("DPCR2 L1: unsupported read width/alignment");
        if (IopSio2::contains(phys, 4u))
        {
            return m_sio2.read32(phys);
        }
        if (phys >= Spu2Base && phys < Spu2End &&
            (m_spu2Registers != nullptr || research::strictUnimplemented))
            throw research::UnimplementedService("SPU2 L1: unsupported register access width");
        if ((phys < 0x1D000034u && static_cast<uint64_t>(phys) + 4u > 0x1D000030u) && phys != 0x1D000030u)
            throw research::UnimplementedService("SIF SMFLAG: unsupported IOP access width or alignment");
        if (isCdvdRegister(phys, 4u))
            throw research::UnimplementedService("CDVD L1: unsupported access width");
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
            return readHardware32(phys);

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8(uint32_t address, uint8_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys < 0x1F80155Cu && static_cast<uint64_t>(phys) + 1u > 0x1F801540u))
            throw research::UnimplementedService("SIO2 DMA: unsupported register width/alignment");
        if (overlapsBusConfiguration(phys, 1u))
            throw research::UnimplementedService("IOP bus configuration: unsupported write width/alignment");
        if (overlapsDpcr2(phys, 1u))
            throw research::UnimplementedService("DPCR2 L1: unsupported write width/alignment");
        if (IopSio2::contains(phys, 1u))
        {
            m_sio2.write8(phys, value);
            return;
        }
        if (phys >= Spu2Base && phys < Spu2End &&
            (m_spu2Registers != nullptr || research::strictUnimplemented))
            throw research::UnimplementedService("SPU2 L1: unsupported register access width");
        if (phys < 0x1D000034u && static_cast<uint64_t>(phys) + 1u > 0x1D000030u)
            throw research::UnimplementedService("SIF SMFLAG: unsupported IOP access width or alignment");
        if (isCdvdRegister(phys, 1u))
            throw research::UnimplementedService("CDVD L1: unmodeled register write");
        if (phys < RamSize)
        {
            m_ram[phys] = value;
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16(uint32_t address, uint16_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys < 0x1F80155Cu && static_cast<uint64_t>(phys) + 2u > 0x1F801540u))
            throw research::UnimplementedService("SIO2 DMA: unsupported register width/alignment");
        if (overlapsBusConfiguration(phys, 2u))
            throw research::UnimplementedService("IOP bus configuration: unsupported write width/alignment");
        if (overlapsDpcr2(phys, 2u))
            throw research::UnimplementedService("DPCR2 L1: unsupported write width/alignment");
        if (IopSio2::contains(phys, 2u))
        {
            throw research::UnimplementedService("SIO2 L1: unsupported halfword write");
        }
        if (phys >= Spu2Base && phys < Spu2End &&
            (m_spu2Registers != nullptr || research::strictUnimplemented))
        {
            if ((phys & 1u) != 0u)
                throw research::UnimplementedService("SPU2 L1: unaligned register access");
            if (m_spu2Registers == nullptr)
                throw research::UnimplementedService("SPU2 L1: missing device owner");
            m_spu2Registers->writeRegister16(phys, value);
            return;
        }
        if (phys < 0x1D000034u && static_cast<uint64_t>(phys) + 2u > 0x1D000030u)
            throw research::UnimplementedService("SIF SMFLAG: unsupported IOP access width or alignment");
        if (isCdvdRegister(phys, 2u))
            throw research::UnimplementedService("CDVD L1: unmodeled register write");
        if (phys + 1u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
    }

    void IopMemory::write32(uint32_t address, uint32_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys < 0x1F80155Cu && static_cast<uint64_t>(phys) + 4u > 0x1F801540u) && !isSio2DmaRegister(phys))
            throw research::UnimplementedService("SIO2 DMA: unsupported register width/alignment");
        if (overlapsBusConfiguration(phys, 4u) && (phys & 3u) != 0u)
            throw research::UnimplementedService("IOP bus configuration: unsupported write width/alignment");
        if (overlapsDpcr2(phys, 4u) && phys != kDpcr2Address)
            throw research::UnimplementedService("DPCR2 L1: unsupported write width/alignment");
        if (IopSio2::contains(phys, 4u))
        {
            m_sio2.write32(phys, value);
            if (m_sio2.interruptPending())
                m_interruptStatus |= (1u << 17u);
            return;
        }
        if (phys >= Spu2Base && phys < Spu2End &&
            (m_spu2Registers != nullptr || research::strictUnimplemented))
            throw research::UnimplementedService("SPU2 L1: unsupported register access width");
        if ((phys < 0x1D000034u && static_cast<uint64_t>(phys) + 4u > 0x1D000030u) && phys != 0x1D000030u)
            throw research::UnimplementedService("SIF SMFLAG: unsupported IOP access width or alignment");
        if (isCdvdRegister(phys, 4u))
            throw research::UnimplementedService("CDVD L1: unmodeled register write");
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::commitSpu2DmaWrite(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            throw research::UnimplementedService("SPU2 L1: DMA write outside stable IOP RAM");
        markOwned(address, size);
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::fill(m_owned.begin() + address, m_owned.begin() + address + size, uint8_t{1});
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        if (isSio2DmaRegister(address))
            return m_sio2Dma[(address - 0x1F801540u) / 16u][(address & 15u) / 4u];
        if (address == kDpcr1Address || address == kDpcr2Address)
            return m_hardware.at(address);
        if (ssbusConfigurationValue(address))
        {
            const auto configured = m_hardware.find(address);
            if (configured == m_hardware.end())
                throw research::UnimplementedService("SSBUS L1: read before supported mapping write");
            return configured->second;
        }
        if (isSpu2DmaRegister(address))
        {
            if (m_spu2Registers == nullptr)
                throw research::UnimplementedService("SPU2 L1: missing DMA device owner");
            return m_spu2Registers->readDmaRegister32(address);
        }
        if (address == 0x1D000030u)
        {
            if (m_sifSmflag == nullptr)
                throw research::UnimplementedService("SIF SMFLAG: missing IOP owner");
            return m_sifSmflag->readSifSmflag();
        }
#if defined(PS2X_STRICT_UNIMPLEMENTED) && PS2X_STRICT_UNIMPLEMENTED
        if (address == 0x1F40200Cu)
            throw research::UnimplementedService("CDVD L1: unmodeled register word 0x1f40200c (TYPE)");
        if (address == 0x1F402004u)
            throw research::UnimplementedService("CDVD L1: unmodeled register word 0x1f402004 (NREADY)");
#endif
        // A previous write to the generic latch map does not establish a
        // hardware provider. Only the explicit devices/registers above and IRQ
        // registers below are implemented. Strict mode must not turn other
        // addresses into generic latches outside a guarded direct RPC call.
        if ((m_rawRpcCallActive || research::strictUnimplemented) && address != 0x1F801070u &&
            address != 0x1F801074u && address != 0x1F801078u)
        {
            std::ostringstream detail;
            detail << (m_rawRpcCallActive ? "SIF raw direct call: " : "")
                   << "unimplemented IOP MMIO read address=0x"
                   << std::hex << address << " width=32";
            throw research::UnimplementedService(detail.str());
        }
        const auto value = m_hardware.find(address);
        if (value != m_hardware.end())
            return value->second;
        switch (address)
        {
        case 0x1F801070u:
            return m_interruptStatus;
        case 0x1F801074u:
            return m_interruptMask;
        case 0x1F801078u:
            return m_interruptControl;
        default:
            return 0u;
        }
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        if (isSio2DmaRegister(address))
        {
            const uint32_t index = (address - 0x1F801540u) / 16u;
            const uint32_t field = (address & 15u) / 4u;
            auto &dma = m_sio2Dma[index];
            if ((dma[2] & 0x01000000u) != 0u)
                throw research::UnimplementedService("SIO2 DMA: register changed before completion");
            if (field != 2u || (value & 0x01000000u) == 0u)
            {
                dma[field] = value;
                return;
            }
            const uint32_t expected = index == 0u ? 0x01000201u : 0x41000200u;
            const uint32_t words = dma[1] & 0xFFFFu, count = dma[1] >> 16u;
            const uint64_t bytes = static_cast<uint64_t>(words) * count * 4u;
            const uint32_t shift = index == 0u ? 16u : 20u;
            if (value != expected || (m_hardware.at(kDpcr2Address) & (8u << shift)) == 0u ||
                words == 0u || count == 0u || bytes > 4096u || (dma[0] & 3u) != 0u ||
                !ownsRamRange(dma[0], static_cast<size_t>(bytes)) || m_dmaStart)
                throw research::UnimplementedService("SIO2 DMA: unsupported control/priority/owned RAM geometry");
            auto block = std::span<uint8_t>(m_ram).subspan(dma[0], static_cast<size_t>(bytes));
            if (index == 0u) m_sio2.writeDma(block, words * 4u);
            else { m_sio2.readDma(block); markOwned(dma[0], static_cast<size_t>(bytes)); }
            dma[0] += static_cast<uint32_t>(bytes);
            dma[2] = value;
            // Source scheduler expressions, not measured hardware timing.
            m_dmaStart = DmaStart{static_cast<int>(0x100u + 11u + index),
                index == 0u ? (static_cast<uint64_t>(words) * count >> 2u) : bytes >> 2u};
            return;
        }
        if (address == kDpcr1Address || address == kDpcr2Address)
        {
            // Priority/enable state only. A register write neither starts a
            // DMA transfer nor invents a channel completion or interrupt.
            m_hardware.at(address) = value;
            return;
        }
        if (const auto supported = ssbusConfigurationValue(address))
        {
            if (value != *supported)
            {
                std::ostringstream detail;
                detail << "SSBUS L1: unsupported mapping address=0x" << std::hex << address
                       << " value=0x" << value << " width=32";
                throw research::UnimplementedService(detail.str());
            }
            m_hardware[address] = value;
            return;
        }
        if (isSpu2DmaRegister(address))
        {
            if (m_spu2Registers == nullptr)
                throw research::UnimplementedService("SPU2 L1: missing DMA device owner");
            m_spu2Registers->writeDmaRegister32(address, value);
            return;
        }
        if (address == 0x1D000020u)
        {
            m_hardware[address] &= ~value;
            return;
        }
        if (address == 0x1D000030u)
        {
            if (m_sifSmflag == nullptr)
                throw research::UnimplementedService("SIF SMFLAG: missing IOP owner");
            (void)m_sifSmflag->setSifSmflag(value);
            return;
        }
        switch (address)
        {
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        default:
            break;
        }

        if (m_rawRpcCallActive || research::strictUnimplemented)
        {
            std::ostringstream detail;
            detail << (m_rawRpcCallActive ? "SIF raw direct call: " : "")
                   << "unimplemented IOP MMIO write address=0x"
                   << std::hex << address << " value=0x" << value << " width=32";
            throw research::UnimplementedService(detail.str());
        }
        m_hardware[address] = value;
    }

    void IopMemory::completeSio2Dma(uint32_t channel)
    {
        if (channel != 11u && channel != 12u)
            throw research::UnimplementedService("SIO2 DMA: unknown completion channel");
        auto &dma = m_sio2Dma[channel - 11u];
        if ((dma[2] & 0x01000000u) == 0u)
            throw research::UnimplementedService("SIO2 DMA: completion without STR");
        dma[2] &= ~0x01000000u;
        // DMAC2 completion inputs4/5, independently of card presence.
        // This bounded boot profile has no registered/enabled DMA IRQ owner;
        // DICR2/MMIO remains strict rather than inventing its configuration.
        ++m_sio2DmaCompletions[channel - 11u];
    }

    std::optional<IopMemory::DmaStart> IopMemory::takeDmaStart() noexcept
    {
        std::optional<DmaStart> result = m_dmaStart;
        m_dmaStart.reset();
        return result;
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        size = alignUp(std::max(size, 1u), 16u);
        alignment = std::max<uint32_t>(alignment, 4u);
        if (fixed)
        {
            const uint32_t address = *fixed;
            if (address < HeapBase || address + size > HeapLimit)
                return 0u;
            for (const auto &block : m_allocations)
                if (address < block.address + block.size && block.address < address + size)
                    return 0u;
            m_allocations.push_back({address, size});
            markOwned(address, size);
            return address;
        }

        // Bottom-up allocation must reuse freed holes, including when the
        // previous high-water mark has reached HeapLimit.
        uint32_t candidate = alignUp(HeapBase, alignment);
        for (;;)
        {
            bool overlap = false;
            for (const auto &block : m_allocations)
            {
                if (candidate < block.address + block.size && block.address < candidate + size)
                {
                    candidate = alignUp(block.address + block.size, alignment);
                    overlap = true;
                    break;
                }
            }
            if (!overlap)
                break;
        }
        if (candidate > HeapLimit || size > HeapLimit - candidate)
            return 0u;
        m_allocations.push_back({candidate, size});
        markOwned(candidate, size);
        m_heapCursor = std::max(m_heapCursor, candidate + size);
        return candidate;
    }

    uint32_t IopMemory::allocateFromTop(uint32_t size, uint32_t alignment)
    {
        if (size == 0u || size > HeapLimit - HeapBase || alignment == 0u ||
            (alignment & (alignment - 1u)) != 0u)
            return 0u;
        // All native command buffers, thread stacks and temporary arguments
        // already use this allocation list. Modules lie below HeapBase and
        // fixed executor call stacks at/above HeapLimit remain outside it.
        auto occupied = m_allocations;
        std::sort(occupied.begin(), occupied.end(), [](const Allocation &lhs, const Allocation &rhs)
                  { return lhs.address > rhs.address; });
        uint32_t upper = HeapLimit;
        for (const auto &block : occupied)
        {
            const uint32_t lower = block.address + block.size;
            if (upper >= size)
            {
                const uint32_t candidate = (upper - size) & ~(alignment - 1u);
                if (candidate >= lower && candidate >= HeapBase)
                    return allocate(size, alignment, candidate);
            }
            upper = std::min(upper, block.address);
        }
        if (upper < size)
            return 0u;
        const uint32_t candidate = (upper - size) & ~(alignment - 1u);
        return candidate >= HeapBase ? allocate(size, alignment, candidate) : 0u;
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == address; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        return true;
    }

    uint32_t IopMemory::maxFreeMemory() const
    {
        return m_heapCursor < HeapLimit ? HeapLimit - m_heapCursor : 0u;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }
}
