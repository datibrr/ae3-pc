#pragma once

#include <bit>
#include <cstdint>

namespace ps2x::research::vu1
{
    // VU1 data has 1024 circular 16-byte vectors. A bit covers 16 vectors.
    constexpr uint64_t dirtyVectorSpan(uint32_t start, uint32_t extent) noexcept
    {
        if (extent == 0u)
            return 0u;
        if (extent >= 1024u)
            return ~uint64_t{0};

        start &= 1023u;
        const uint32_t blocks = ((start & 15u) + extent + 15u) >> 4u;
        if (blocks >= 64u)
            return ~uint64_t{0};
        const uint64_t low = (uint64_t{1} << blocks) - 1u;
        return std::rotl(low, static_cast<int>(start >> 4u));
    }

    // CL and WL are normalized by the decoder before calculating the span.
    constexpr uint64_t dirtyUnpackSpan(uint32_t start, uint32_t writes,
                                       uint32_t cl, uint32_t wl) noexcept
    {
        if (writes == 0u)
            return 0u;
        if (writes >= 1024u)
            return ~uint64_t{0};

        // Skip cycles leave holes. Treat their enclosing span as dirty so the
        // common path performs one update per complete UNPACK command.
        const uint32_t gaps = cl > wl ? ((writes - 1u) / wl) * (cl - wl) : 0u;
        return dirtyVectorSpan(start, writes + gaps);
    }
}
