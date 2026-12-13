#pragma once

#include "../detached_vif1/d1_vif_prefix.h"
#include <vector>

namespace d1_batch
{
    enum class Fence
    {
        NextTransfer,
        VifRegister,
        VifInput,
        VuMemory,
        VuFbrst,
        GifState,
        GifDma,
        GsRead,
        GsWrite,
        Presentation,
        ThreadContext,
        Shutdown,
    };

    // EE only. A rejected offer leaves the bytes and register state untouched.
    bool tryOfferPrefix(PS2Memory& memory, std::vector<uint8_t>& bytes, uint32_t prefix,
                        VIFRegisters& registers, bool finalDbf, uint64_t field);
    bool windowEnabled(uint64_t field) noexcept;
    void finishPrefix(Fence boundary);
    bool prefixOutstanding() noexcept;
    void recyclePrefixBuffer(std::vector<uint8_t>& bytes) noexcept;
}
