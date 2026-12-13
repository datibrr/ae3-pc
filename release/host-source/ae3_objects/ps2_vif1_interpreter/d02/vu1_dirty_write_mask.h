#pragma once

#include "vu1_dirty_span.h"

namespace ps2x::research::vu1
{
    struct Vu1WriteMask
    {
        const void *memory = nullptr;
        const uint8_t *data = nullptr;
        uint64_t bits = 0u;
    };

    // The diagnostic is bound to Stage3's serial guest thread.
    inline thread_local Vu1WriteMask vu1WriteMask;

    inline void resetVu1WriteMask(const void *memory, const uint8_t *data) noexcept
    {
        vu1WriteMask = {memory, data, 0u};
    }

    inline uint64_t currentVu1WriteMask(const void *memory, const uint8_t *data) noexcept
    {
        return vu1WriteMask.memory == memory && vu1WriteMask.data == data ?
            vu1WriteMask.bits : ~uint64_t{0};
    }

    inline void invalidateVu1WriteMask(const void *memory, const uint8_t *data) noexcept
    {
        if (vu1WriteMask.memory == memory && vu1WriteMask.data == data)
            vu1WriteMask.bits = ~uint64_t{0};
    }

    inline void markVu1Unpack(const void *memory, const uint8_t *data, uint32_t start,
                              uint32_t writes, uint32_t cl, uint32_t wl) noexcept
    {
        if (vu1WriteMask.memory == memory && vu1WriteMask.data == data)
            vu1WriteMask.bits |= dirtyUnpackSpan(start, writes, cl, wl);
    }

    inline void markVu1Bytes(const void *memory, const uint8_t *data,
                             uint32_t offset, uint32_t width) noexcept
    {
        if (vu1WriteMask.memory != memory || vu1WriteMask.data != data || width == 0u)
            return;
        if (offset >= 16384u || width > 16384u - offset)
        {
            vu1WriteMask.bits = ~uint64_t{0};
            return;
        }
        const uint32_t end = offset + width - 1u;
        vu1WriteMask.bits |= dirtyVectorSpan(offset / 16u, end / 16u - offset / 16u + 1u);
    }
}
