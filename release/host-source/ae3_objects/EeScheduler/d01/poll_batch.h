#pragma once

// Private Scheduler-only experiment. No public type or guest context changes.
// The generated P1 backedge books 32 cycles; its NOP delay slot is already over.
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace research_poll_batch
{
    constexpr uint32_t roundCycles = 32u;
    constexpr uint32_t maximumAdditionalRounds = 128u;
    constexpr uint64_t unbounded = std::numeric_limits<uint64_t>::max();

    inline uint64_t before(uint64_t distance) noexcept
    {
        return distance == unbounded ? unbounded : (distance == 0u ? 0u : distance - 1u);
    }

    inline uint32_t additionalCycles(uint64_t safeSpan) noexcept
    {
        return static_cast<uint32_t>(std::min<uint64_t>(safeSpan / roundCycles, maximumAdditionalRounds)) * roundCycles;
    }

    struct State
    {
        bool enabled = false, failed = false;
        uint64_t candidates = 0u, batches = 0u, additionalRounds = 0u, additionalCycleCount = 0u;
        uint64_t ownerRefused = 0u, workRefused = 0u, irqRefused = 0u, iopZero = 0u, horizonRefused = 0u;

        void fail(const char *message) noexcept
        {
            failed = true;
            try { throw ps2x::iop::research::UnimplementedService(message); }
            catch (...) { ps2x::iop::research::deferCurrentFailure(); }
        }

        State() noexcept
        {
            const uint64_t failures = ae3_frame_costs::environmentRestoreFailures.load(std::memory_order_relaxed);
            {
                ae3_frame_costs::ClockEnvironment environment;
                try
                {
                    if (!environment.valid()) throw ps2x::iop::research::UnimplementedService("poll batch: host environment save failed");
                    const char *value = std::getenv("PS2X_RESEARCH_VBLANK_POLL_BATCH");
                    if (value != nullptr && std::strcmp(value, "0") != 0 && std::strcmp(value, "1") != 0)
                        throw ps2x::iop::research::UnimplementedService("poll batch: flag must be 0 or 1");
                    enabled = value != nullptr && std::strcmp(value, "1") == 0;
                }
                catch (...) { failed = true; ps2x::iop::research::deferCurrentFailure(); }
            }
            if (ae3_frame_costs::environmentRestoreFailures.load(std::memory_order_relaxed) != failures)
                fail("poll batch: host environment restore failed after flag read");
        }

        ~State() noexcept
        {
            if (!enabled && !failed) return;
            bool ok = false;
            const uint64_t failures = ae3_frame_costs::environmentRestoreFailures.load(std::memory_order_relaxed);
            {
                ae3_frame_costs::ClockEnvironment environment;
                if (environment.valid())
                {
                    ok = std::fprintf(stderr,
                        "[poll-batch] scope=process pc=00436270 round_cycles=32 cap=128 candidates=%" PRIu64 " batches=%" PRIu64
                        " additional_rounds=%" PRIu64 " additional_cycles=%" PRIu64 " owner_refused=%" PRIu64
                        " work_refused=%" PRIu64 " irq_refused=%" PRIu64 " iop_zero=%" PRIu64 " horizon_refused=%" PRIu64 " status=%s\n",
                        candidates, batches, additionalRounds, additionalCycleCount, ownerRefused, workRefused, irqRefused,
                        iopZero, horizonRefused, failed ? "error" : "ok") >= 0 && std::fflush(stderr) == 0;
                }
            }
            if (failed || !ok || additionalCycleCount != additionalRounds * uint64_t(roundCycles) ||
                ae3_frame_costs::environmentRestoreFailures.load(std::memory_order_relaxed) != failures)
                std::_Exit(86);
        }
    };

    inline State &state() noexcept
    {
        static State value;
        return value;
    }

    template<class Context, class Inspect>
    uint32_t plan(uint32_t cycles, Context context, Inspect inspect) noexcept
    {
        State &batch = state();
        if (batch.failed) return 0u;
        if (!batch.enabled || cycles != roundCycles) return 0u;
        const auto *poll = context();
        if (poll == nullptr || poll->pc != 0x436270u) return 0u;
        uint32_t planned = 0u;
        const uint64_t failures = ae3_frame_costs::environmentRestoreFailures.load(std::memory_order_relaxed);
        {
            ae3_frame_costs::ClockEnvironment environment;
            try
            {
                if (!environment.valid()) throw ps2x::iop::research::UnimplementedService("poll batch: host environment save failed before planning");
                if (ps2x::iop::research::hasDeferredFailure()) batch.failed = true;
                else
                {
                    planned = inspect(batch, poll);
                    if (ps2x::iop::research::hasDeferredFailure()) batch.failed = true;
                }
            }
            catch (...) { batch.failed = true; ps2x::iop::research::deferCurrentFailure(); }
        }
        if (ae3_frame_costs::environmentRestoreFailures.load(std::memory_order_relaxed) != failures)
            batch.fail("poll batch: host environment restore failed after planning");
        return batch.failed ? 0u : planned;
    }
}
