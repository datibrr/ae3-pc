#pragma once

#include <cstdint>

namespace d1_batch
{
    constexpr uint32_t kVifMrk = 1u << 6;
    constexpr uint32_t kVifDbf = 1u << 7;
    constexpr uint32_t kVifInt = 1u << 11;
    constexpr uint32_t kVifStc = 0x3f00u;
    constexpr uint32_t kVifIntc = 1u << 5;
    constexpr uint32_t kDmacStr = 1u << 8;

    struct TailState
    {
        uint32_t stat;
        uint32_t err;
        uint32_t chcr;
        bool vifIdle;
        bool gifIdle;
        bool dmaEnabled;
    };

    // The first arm is limited to one D1 transfer with an empty VIF
    // input, no suspended transfer and no graphics path to reconcile.
    constexpr bool hasImmediateTail(const TailState& state) noexcept
    {
        constexpr uint32_t observedStatusBits = kVifMrk | kVifDbf;
        return (state.stat & ~observedStatusBits) == 0u && (state.err & ~2u) == 0u
            && (state.chcr & kDmacStr) != 0u && state.vifIdle && state.gifIdle && state.dmaEnabled;
    }

    // The guarded tail is FLUSH, interrupt MARK 0x2000 and six NOPs.
    // The caller still completes D1 through the ordinary DMAC helper.
    struct TailRegisters
    {
        uint32_t stat;
        uint32_t mark;
        uint32_t code;
        uint32_t num;
        uint32_t intcStat;
    };

    constexpr TailRegisters tailRegisters(const TailState& initial, bool finalDbf, uint32_t intcStat) noexcept
    {
        const uint32_t stat = (initial.stat & ~kVifDbf) | kVifMrk | kVifInt | (finalDbf ? kVifDbf : 0u);
        return {stat, 0x2000u, 0u, 0u, intcStat | kVifIntc};
    }

    constexpr uint32_t acknowledgedStat(uint32_t stat) noexcept
    {
        return stat & ~kVifStc;
    }
}
