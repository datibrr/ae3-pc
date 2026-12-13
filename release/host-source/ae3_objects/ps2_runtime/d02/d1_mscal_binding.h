#pragma once

#include "ps2_runtime.h"
#include "ps2x/iop/research_failure.h"

#include <optional>
#include <stdexcept>
#include <string>

namespace ae3::research::d1
{
    // Captured on the EE before handing off one already admitted D1 job.
    struct Vu1KickStamp
    {
        uint64_t eeCycle;
        uint32_t eePc;
        uint32_t vu1Fbrst;
    };

    struct Vu1Completion
    {
        Vu1KickStamp kick;
        uint64_t startVuCycle;
        VU1Interpreter::StopReason reason;
        uint32_t vpuStatus;
    };

    // One instance per job. The worker must own the interpreter, canonical VU
    // buffers and ordered GIF sink for the whole job. A subsequent job must
    // retain the full VU state. The wrapper owns handoff and strict failures.
    class MscalBinding
    {
    public:
        MscalBinding(VU1Interpreter &vu, PS2Memory &memory, GS &gs, Vu1KickStamp kick)
            : m_vu(vu), m_memory(memory), m_gs(gs), m_kick(kick)
        {
        }

        [[nodiscard]] bool busy() const noexcept { return m_running; }

        void start(uint32_t pc, uint32_t top, uint32_t itop)
        {
            if (m_running)
                throw std::logic_error("D1 worker: VU1 MSCAL reentry");

            m_last.reset();
            auto &state = m_vu.state();
            state.dBitEnabled = (m_kick.vu1Fbrst & 0x0400u) != 0u;
            state.tBitEnabled = (m_kick.vu1Fbrst & 0x0800u) != 0u;
            const uint64_t startVuCycle = state.cycles;
            m_running = true;
            struct ClearRunning
            {
                bool &running;
                ~ClearRunning() { running = false; }
            } clear{m_running};

            const auto reason = m_vu.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                             m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                             m_gs, &m_memory, pc, top, itop, 1'000'000u);
            if (reason != VU1Interpreter::StopReason::ProgramEnd)
                throw ps2x::iop::research::UnimplementedService(
                    "D1 worker: VU1 did not complete at its start, reason=" +
                    std::to_string(static_cast<unsigned>(reason)));

            const uint32_t status = (state.stoppedByD ? 0x0200u : 0u) |
                                    (state.stoppedByT ? 0x0400u : 0u);
            m_last = Vu1Completion{m_kick, startVuCycle, reason, status};
        }

        [[nodiscard]] std::optional<Vu1Completion> lastCompleted() const noexcept
        {
            return m_last;
        }

    private:
        VU1Interpreter &m_vu;
        PS2Memory &m_memory;
        GS &m_gs;
        Vu1KickStamp m_kick;
        std::optional<Vu1Completion> m_last;
        bool m_running = false;
    };

    // EE owner calls this after the worker fence. Mirror to the canonical
    // m_cpuContext and to the context that the synchronous MSCAL would update.
    inline void mirrorVu1Status(R5900Context &context, const Vu1Completion &done) noexcept
    {
        context.vu0_vpu_stat = (context.vu0_vpu_stat & ~0x0700u) | done.vpuStatus;
    }
}
