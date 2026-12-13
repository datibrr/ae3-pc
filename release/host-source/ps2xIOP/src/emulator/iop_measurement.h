#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps2x::iop::detail
{
    // Private, opt-in accounting. No clocks, locks or per-instruction hooks.
    // One owner is used synchronously by the EE worker; emit only at quiescence.
    class IopMeasurement
    {
    public:
        IopMeasurement() noexcept
        {
#if defined(PS2X_RESEARCH_PRIVATE_IO)
            const char *value = std::getenv("PS2X_RESEARCH_MEASURE_IOP");
            m_enabled = value && std::strcmp(value, "1") == 0;
#endif
        }

        void onEeRun(uint64_t requested) noexcept
        {
            if (m_enabled)
            {
                ++m_eeCalls;
                m_requestedEe += requested;
            }
        }

        void onCycleRun(uint64_t requested) noexcept
        {
            if (m_enabled)
            {
                ++m_cycleCalls;
                m_requestedIop += requested;
            }
        }

        void onCpuRun() noexcept
        {
            if (m_enabled)
                ++m_cpuCalls;
        }

        // The existing totals include native/import accounting. Elapsed cycles
        // also include idle skips; neither number is a host-CPU measurement.
        void finishEpoch(const void *owner, const char *reason, uint64_t cycles,
                         uint64_t instructions, std::FILE *output = stderr) noexcept
        {
            if (!m_enabled)
                return;
            if (m_eeCalls || m_cycleCalls || m_cpuCalls || cycles || instructions)
            {
                std::fprintf(output,
                    "[iop:measure] owner=%p epoch=%llu reason=%s"
                    " ee_run_calls=%llu cycle_run_calls=%llu cpu_slice_calls=%llu"
                    " requested_ee_cycles=%llu requested_iop_cycles=%llu"
                    " elapsed_iop_cycles=%llu accounted_instructions=%llu\n",
                    owner, static_cast<unsigned long long>(m_epoch), reason,
                    static_cast<unsigned long long>(m_eeCalls),
                    static_cast<unsigned long long>(m_cycleCalls),
                    static_cast<unsigned long long>(m_cpuCalls),
                    static_cast<unsigned long long>(m_requestedEe),
                    static_cast<unsigned long long>(m_requestedIop),
                    static_cast<unsigned long long>(cycles),
                    static_cast<unsigned long long>(instructions));
            }
            ++m_epoch;
            m_eeCalls = m_cycleCalls = m_cpuCalls = 0u;
            m_requestedEe = m_requestedIop = 0u;
        }

    private:
        bool m_enabled = false;
        uint64_t m_epoch = 0u;
        uint64_t m_eeCalls = 0u;
        uint64_t m_cycleCalls = 0u;
        uint64_t m_cpuCalls = 0u;
        uint64_t m_requestedEe = 0u;
        uint64_t m_requestedIop = 0u;
    };
}

