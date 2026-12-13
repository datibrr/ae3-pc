#pragma once

#include "iop_sio2.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ps2x::research { class ObservationWriter; }

namespace ps2x::iop::detail
{
    class IopCdvd;
    class IopSifSmflagHost;
    class IopSpu2Registers;

    class IopMemory
    {
    public:
        static constexpr uint32_t RamSize = 2u * 1024u * 1024u;
        static constexpr uint32_t ScratchBase = 0x1F800000u;
        static constexpr uint32_t ScratchSize = 0x400u;
        static constexpr uint32_t HardwareBase = 0x1F801000u;
        static constexpr uint32_t HardwareEnd = 0x1F900000u;
        static constexpr uint32_t Spu2Base = 0x1F900000u;
        static constexpr uint32_t Spu2End = 0x1FA00000u;
        static constexpr uint32_t SifBase = 0x1D000000u;
        static constexpr uint32_t SifEnd = 0x1D001000u;
        // The hashed phase-0 profile (five reboot IRX and eleven disc loads)
        // ends at 0x72A00, including two ds1o images and ModuleInfo gaps.
        // The next 256-byte boundary preserves moduleEnd < HeapBase.
        static constexpr uint32_t HeapBase = 0x00072B00u;
        static constexpr uint32_t HeapLimit = 0x001F0000u;

        struct Allocation
        {
            uint32_t address = 0;
            uint32_t size = 0;
        };

        struct DmaStart
        {
            int irq = 0;
            uint64_t delayCycles = 0;
        };

        // A synchronous raw RPC call has no resumable kernel-thread CPU.
        // Keep the context active through nested IOP calls and restore it on failure.
        class RawRpcCallGuard
        {
        public:
            explicit RawRpcCallGuard(IopMemory &memory) noexcept
                : m_memory(memory), m_previous(memory.m_rawRpcCallActive)
            {
                m_memory.m_rawRpcCallActive = true;
            }
            ~RawRpcCallGuard() { m_memory.m_rawRpcCallActive = m_previous; }
            RawRpcCallGuard(const RawRpcCallGuard &) = delete;
            RawRpcCallGuard &operator=(const RawRpcCallGuard &) = delete;

        private:
            IopMemory &m_memory;
            bool m_previous;
        };

        [[nodiscard]] bool rawRpcCallActive() const noexcept { return m_rawRpcCallActive; }

        IopMemory();

        IopMemory(const IopMemory &) = delete;
        IopMemory &operator=(const IopMemory &) = delete;
        IopMemory(IopMemory &&) = delete;
        IopMemory &operator=(IopMemory &&) = delete;

        void reset();
        [[nodiscard]] IopSio2 &sio2() noexcept { return m_sio2; }
        [[nodiscard]] bool attachSifSmflag(IopSifSmflagHost *host) noexcept
        {
            if (host == nullptr || (m_sifSmflag != nullptr && m_sifSmflag != host))
                return false;
            m_sifSmflag = host;
            return true;
        }

        [[nodiscard]] bool attachCdvdDevice(IopCdvd *device) noexcept
        {
            if (device == nullptr || (m_cdvdDevice != nullptr && m_cdvdDevice != device))
                return false;
            m_cdvdDevice = device;
            return true;
        }
        void detachCdvdDevice(const IopCdvd *device) noexcept
        {
            if (m_cdvdDevice == device)
                m_cdvdDevice = nullptr;
        }

        void detachSifSmflag(const IopSifSmflagHost *host) noexcept
        {
            if (m_sifSmflag == host)
                m_sifSmflag = nullptr;
        }

        [[nodiscard]] bool attachSpu2Registers(IopSpu2Registers *device) noexcept
        {
            if (device == nullptr || (m_spu2Registers != nullptr && m_spu2Registers != device))
                return false;
            m_spu2Registers = device;
            return true;
        }
        void detachSpu2Registers(const IopSpu2Registers *device) noexcept
        {
            if (m_spu2Registers == device)
                m_spu2Registers = nullptr;
        }
        // m_ram is allocated once; reset fills it without invalidating pointers.
        [[nodiscard]] std::span<uint8_t> spu2Ram() noexcept { return m_ram; }
        void commitSpu2DmaWrite(uint32_t address, size_t size);

        [[nodiscard]] uint8_t read8(uint32_t address) const;
        [[nodiscard]] uint16_t read16(uint32_t address) const;
        [[nodiscard]] uint32_t read32(uint32_t address) const;
        void write8(uint32_t address, uint8_t value);
        void write16(uint32_t address, uint16_t value);
        void write32(uint32_t address, uint32_t value);

        [[nodiscard]] bool readRam(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeRam(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroRam(uint32_t address, size_t size);
        [[nodiscard]] bool ownsRamRange(uint32_t address, size_t size) const;
        [[nodiscard]] bool isHardwareAddress(uint32_t address) const;
        [[nodiscard]] std::string readString(uint32_t address, size_t limit = 1024u) const;

        [[nodiscard]] uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt);
        [[nodiscard]] uint32_t allocateFromTop(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] bool freeAllocation(uint32_t address);
        [[nodiscard]] uint32_t maxFreeMemory() const;
        [[nodiscard]] std::optional<Allocation> allocationContaining(uint32_t address) const;

        [[nodiscard]] uint32_t interruptStatus() const noexcept { return m_interruptStatus; }
        [[nodiscard]] uint32_t interruptMask() const noexcept { return m_interruptMask; }
        [[nodiscard]] uint32_t interruptControl() const noexcept { return m_interruptControl; }
        void setInterruptStatus(uint32_t value) noexcept { m_interruptStatus = value; }
        void setInterruptMask(uint32_t value) noexcept { m_interruptMask = value; }
        void setInterruptControl(uint32_t value) noexcept { m_interruptControl = value & 1u; }

        [[nodiscard]] std::optional<DmaStart> takeDmaStart() noexcept;
        void completeSio2Dma(uint32_t channel);
        [[nodiscard]] uint64_t sio2DmaCompletions(uint32_t channel) const
        { return m_sio2DmaCompletions.at(channel - 11u); }
        [[nodiscard]] std::span<const uint8_t> ram() const noexcept { return m_ram; }
        void writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const;

        [[nodiscard]] static uint32_t physicalAddress(uint32_t address) noexcept;

    private:
        [[nodiscard]] uint32_t readHardware32(uint32_t address) const;
        void writeHardware32(uint32_t address, uint32_t value);
        void markOwned(uint32_t address, size_t size);

        bool m_rawRpcCallActive = false;
        mutable IopSio2 m_sio2; // RX FIFO reads consume device state.
        std::vector<uint8_t> m_ram;
        std::vector<uint8_t> m_owned;
        std::vector<uint8_t> m_scratch;
        std::unordered_map<uint32_t, uint32_t> m_hardware;
        std::vector<Allocation> m_allocations;
        uint32_t m_heapCursor = HeapBase;
        uint32_t m_interruptStatus = 0;
        uint32_t m_interruptMask = 0;
        uint32_t m_interruptControl = 1;
        std::optional<DmaStart> m_dmaStart;
        std::array<std::array<uint32_t, 3>, 2> m_sio2Dma{}; // MADR, BCR, CHCR.
        std::array<uint64_t, 2> m_sio2DmaCompletions{};
        IopCdvd *m_cdvdDevice = nullptr;
        IopSifSmflagHost *m_sifSmflag = nullptr;
        IopSpu2Registers *m_spu2Registers = nullptr;
    };
}
