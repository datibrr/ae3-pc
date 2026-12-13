#pragma once

#include <cstdint>

namespace ps2x::iop::detail
{
    // Private optional host capability. The public IopHost ABI is unchanged.
    // A real SMFLAG access without this capability fails in IopMemory.
    class IopSifSmflagHost
    {
    public:
        virtual ~IopSifSmflagHost() = default;
        [[nodiscard]] virtual uint32_t readSifSmflag() const = 0;
        [[nodiscard]] virtual uint32_t setSifSmflag(uint32_t mask) = 0;
        virtual void resetSifSmflag() = 0;
    };
}
