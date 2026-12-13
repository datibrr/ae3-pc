#pragma once
#include <cstdint>
#include "ps2x/guest_timing.h"

constexpr uint32_t kThreadReturnSentinel = 0x1FFFFF00u;
constexpr uint32_t kCallReturnSentinel = 0x1FFFFF04u;
constexpr uint32_t kRpcReturnSentinel = 0x1FFFFF08u;
constexpr uint32_t kModuleStartReturnSentinel = 0x1FFFFF0Cu;
constexpr uint64_t kIopClockHz = ps2x::timing::kIopClockHz;
// Selected field cadence. VBlank imports are
// scheduler waits, not no-op timing hints: returning immediately lets
// high-priority IRX threads busy-loop and starve RPC server threads.
constexpr uint64_t kVblankPeriodCycles = ps2x::timing::kIopVblankPeriodCycles;
constexpr uint64_t kVblankEndPhaseCycles = ps2x::timing::kIopVblankEndPhaseCycles;
constexpr uint32_t kDefaultSlice = 256u;
constexpr uint32_t kMaxCallInstructions = 2'000'000u;
constexpr uint32_t kModuleLoadBase = 0x00010000u;
constexpr uint32_t kStackGuardBytes = 64u;