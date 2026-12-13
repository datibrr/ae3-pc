#pragma once

#include <cstdint>
#include <numeric>

#ifndef PS2X_GUEST_PAL_50HZ
#define PS2X_GUEST_PAL_50HZ 0
#endif

#if PS2X_GUEST_PAL_50HZ != 0 && PS2X_GUEST_PAL_50HZ != 1
#error PS2X_GUEST_PAL_50HZ must be 0 or 1
#endif

namespace ps2x::timing
{
    inline constexpr bool kGuestPal50Hz = PS2X_GUEST_PAL_50HZ != 0;

    // Keep the upstream CPU clocks. This is a field-cadence selection, not
    // a CPU over/underclock or a cycle-accurate PAL clock reconstruction.
    inline constexpr uint64_t kEeClockHz = 294912000ull;
    inline constexpr uint64_t kIopClockHz = 36864000ull;

    // Preserve each upstream NTSC approximation when the option is disabled.
    inline constexpr uint64_t kEeFieldMicroseconds = kGuestPal50Hz ? 20000ull : 16667ull;
    inline constexpr uint64_t kFieldRateNumerator = kGuestPal50Hz ? 50ull : 60000ull;
    inline constexpr uint64_t kFieldRateDenominator = kGuestPal50Hz ? 1ull : 1001ull;
    inline constexpr uint64_t kHlineClockHz = kGuestPal50Hz ? 15625ull : 15734ull;
    inline constexpr int kHostPresentationFps = kGuestPal50Hz ? 50 : 60;

    // Existing blanking approximations remain explicit. Neither models the
    // GS scanline/interlace-dependent blanking edges accurately.
    inline constexpr uint64_t kEeVblankMicroseconds = 500ull;
    inline constexpr uint64_t kIopVblankPeriodCycles =
        (kIopClockHz * kFieldRateDenominator + kFieldRateNumerator / 2ull) / kFieldRateNumerator;
    inline constexpr uint64_t kIopVblankEndPhaseCycles = kIopVblankPeriodCycles / 16ull;

    // Reduced 90 kHz PTS -> field ratio avoids a large multiply before Q32.
    inline constexpr uint64_t kPtsRatioGcd = std::gcd(kFieldRateNumerator, 90000ull * kFieldRateDenominator);
    inline constexpr uint64_t kPtsFieldMultiplier = kFieldRateNumerator / kPtsRatioGcd;
    inline constexpr uint64_t kPtsFieldDivisor = 90000ull * kFieldRateDenominator / kPtsRatioGcd;
}
