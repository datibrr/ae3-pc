#pragma once

#include <cstdint>

namespace ps2x::iop::detail
{
    // Private IOP bus boundary. All calls synchronize with the one IOP guest clock.
    class IopSpu2Registers
    {
    public:
        virtual ~IopSpu2Registers() = default;
        [[nodiscard]] virtual uint16_t readRegister16(uint32_t physicalAddress) = 0;
        virtual void writeRegister16(uint32_t physicalAddress, uint16_t value) = 0;
        [[nodiscard]] virtual uint32_t readDmaRegister32(uint32_t physicalAddress) = 0;
        virtual void writeDmaRegister32(uint32_t physicalAddress, uint32_t value) = 0;
    };
}
