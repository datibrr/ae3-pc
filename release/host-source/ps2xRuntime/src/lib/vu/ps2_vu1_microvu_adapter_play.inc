// microVU adapter, replay inside run() (CLAUDE2, 12.11.2026). Included right
// after ps2_vu1_microvu_shadow_start.inc, before any translated block or pair.
// Only active with AE3_MICROVU_ADAPTER=1 for a program whose prediction passed
// every check at its start. The interpreter's own machinery does the visible
// work: advanceOneCycle() per cycle, the real startXgkick()/progressXgkick()/
// finishXgkick() for PATH1 (bytes from a private image, see path1Source), and
// the unchanged completion code below the pair loop (m_programEnded).
{
    namespace shadow = ps2x::research::vu1::shadow;
    if (shadow::playingOwner == this)
    {
        shadow::Prediction &p = shadow::prediction;
        uint64_t playEnd = budgetEnd;
        if (idlePrefix)
        {
            // The real prefix stops when a fenced PC becomes current, before
            // waiting for its operands. A prior E also forbids end drain.
            if (m_xgkick.active || p.prefixTerminalPair < shadow::nextPair)
                return StopReason::BudgetExhausted;
            const auto fence = std::lower_bound(p.prefixBarrierPairs.begin(), p.prefixBarrierPairs.end(),
                                                static_cast<uint64_t>(shadow::nextPair));
            if (fence == p.prefixBarrierPairs.end() || *fence >= p.pairCount)
                return StopReason::BudgetExhausted;
            uint64_t entryCycle = p.startCycle;
            if (*fence != 0u)
            {
                const uint64_t previousIssue = p.issueBase + p.issueOffsets[static_cast<size_t>(*fence - 1u)];
                if (previousIssue == ~uint64_t(0))
                    return StopReason::BudgetExhausted;
                entryCycle = previousIssue + 1u;
            }
            if (entryCycle <= m_cycle)
                return StopReason::BudgetExhausted;
            playEnd = std::min(playEnd, entryCycle);
        }
#if AE3_MICROVU_DIAGNOSTICS
        const auto playBegin = std::chrono::steady_clock::now();
        struct PlayTimer
        {
            std::chrono::steady_clock::time_point begin;
            ~PlayTimer()
            {
                ps2x::research::vu1::shadow::counters.nsPlay +=
                    std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - begin).count();
            }
        } playTimer{playBegin};
#endif
        // After a pair issues, the interpreter's pc names the next executed pair.
        const auto issuePairsUntil = [&](uint64_t lastCycle) {
            while (shadow::nextPair < p.pairCount && p.issueBase + p.issueOffsets[shadow::nextPair] <= lastCycle)
            {
                ++shadow::nextPair;
                m_state.pc = shadow::nextPair < p.pairCount ? p.pairPcs[shadow::nextPair] : p.end.pc;
            }
        };
        while (m_cycle < playEnd && !m_stopRequested && m_cycle < p.endCycle)
        {
            shadow::replayAdvanced = true; // before any cycle or PATH1 callback can progress
            // Pairs issued before this cycle; the XGKICK pair itself then sees its own pc.
            if (m_cycle != 0u)
                issuePairsUntil(m_cycle - 1u);
            if (shadow::nextKick < p.kickIssueCycles.size() && m_cycle == p.kickIssueCycles[shadow::nextKick])
            {
                // XGKICK waits for the previous packet, so one image suffices.
                const auto &bytes = p.packets[shadow::nextKick];
                const uint32_t source = (p.kickQwords[shadow::nextKick] * 16u) % 16384u;
                // Only the final ring-sized suffix survives a longer packet.
                // Engine packet bytes never alias this private PATH1 image.
                constexpr size_t ringSize = 16384u;
                const size_t copySize = std::min(bytes.size(), ringSize);
                if (copySize != 0u)
                {
                    const size_t inputOffset = bytes.size() - copySize;
                    const size_t ringOffset = (size_t(source) + inputOffset % ringSize) % ringSize;
                    const size_t firstSize = std::min(copySize, ringSize - ringOffset);
                    std::memcpy(shadow::path1Image + ringOffset, bytes.data() + inputOffset, firstSize);
                    if (firstSize < copySize)
                        std::memcpy(shadow::path1Image, bytes.data() + inputOffset + firstSize, copySize - firstSize);
                }
                startXgkick(p.kickQwords[shadow::nextKick]);
                ++shadow::nextKick;
            }
            issuePairsUntil(m_cycle);
            if (m_xgkick.active && !vuPipelineOccupancyEnabled())
            {
                // PATH1 moves a qword every two cycles and may submit. No queue is valid during
                // a replay, so commitReadyPipelines() would do nothing: tick PATH1 directly, as the
                // interpreter's own end drain does, with pc kept at the interpreter's value.
                const uint64_t limit = std::min<uint64_t>(playEnd, p.endCycle);
                do
                {
                    // Issue only the current cycle before its PATH1 tick.
                    // The next budget-end pair has not issued yet.
                    issuePairsUntil(m_cycle);
                    ++m_cycle;
                    m_state.cycles = m_cycle;
                    progressXgkick();
                } while (m_xgkick.active && m_cycle < limit && !m_stopRequested &&
                         (shadow::nextKick >= p.kickIssueCycles.size() || m_cycle < p.kickIssueCycles[shadow::nextKick]));
            }
            else if (m_xgkick.active)
                advanceOneCycle();
            else
            {
                // Nothing observable can happen before the next kick, the budget end or the
                // completion: advanceTo() skips the empty cycles (no queue is valid).
                uint64_t target = std::min<uint64_t>(playEnd, p.endCycle);
                if (shadow::nextKick < p.kickIssueCycles.size())
                    target = std::min<uint64_t>(target, p.kickIssueCycles[shadow::nextKick]);
                if (target <= m_cycle)
                    target = m_cycle + 1u;
                advanceTo(target);
            }
        }
        if (m_cycle != 0u)
            issuePairsUntil(m_cycle - 1u); // pc as the interpreter leaves it at the end of this call
        // Never issue a fenced pair, publish PATH1 or install the end
        // state from the prefix. The scheduler performs its unchanged drain.
        if (idlePrefix)
            return StopReason::BudgetExhausted;
        if (m_cycle >= p.endCycle && !m_stopRequested)
        {
            if (m_cycle != p.endCycle || shadow::nextKick != p.kickIssueCycles.size() || m_xgkick.active ||
                pipelinesPending())
                throw std::logic_error("microVU adapter: replay out of step at completion");
            const Ae3MicroVuState &e = p.end;
            std::memcpy(m_state.vf, e.vf, sizeof(e.vf));
            for (uint32_t reg = 0; reg < 16u; ++reg)
                m_state.vi[reg] = shadow::expectedVi(p.startVi[reg], e.vi[reg], (p.viWrittenMask & (1u << reg)) != 0u);
            std::memcpy(m_state.acc, e.acc, sizeof(e.acc));
            std::memcpy(&m_state.q, &e.q, 4);
            std::memcpy(&m_state.p, &e.p, 4);
            std::memcpy(&m_state.i, &e.i, 4);
            m_state.r = e.r;
            m_state.mac = e.mac;
            m_state.clip = e.clip;
            m_state.status = e.status;
            m_state.pc = e.pc;
            m_state.branchTarget = p.branchTarget;
            m_state.branchPending = false;
            m_state.branchDelay = 0u;
            m_state.accOverflow = p.accOverflow;
            std::memcpy(vuData, p.data.data(), 16384u);
            // Write bookkeeping from the timing replay (CLAUDE1, checked 16/16 against vu1.obs).
            m_nextWriteSequence = p.timing.sequence;
            m_efuResourceReady = p.timing.efuResourceReady;
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    m_vfReady[reg][lane] = p.timing.vfReady[reg][lane];
                    m_vfLatestWrite[reg][lane] = p.timing.vfLatest[reg][lane];
                }
            for (uint32_t reg = 0; reg < 16u; ++reg)
            {
                m_viReady[reg] = p.timing.viReady[reg];
                m_viLatestWrite[reg] = p.timing.viLatest[reg];
            }
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                m_accReady[lane] = p.timing.accReady[lane];
                m_accLatestWrite[lane] = p.timing.accLatest[lane];
            }
            m_viBranchBackupValid = p.backupValid;
            m_viBranchBackupReg = static_cast<uint8_t>(p.backupReg);
            m_viBranchBackupValue = shadow::expectedBackupValue(p);
            m_workingClip = m_state.clip;
            m_state.ebit = true;
            shadow::playingOwner = nullptr;
            ++shadow::replayedPrograms;
            m_programEnded = true; // the completion code below the pair loop finishes the program
        }
    }
}
