// Shared microVU admission at run() entry, after active pointers are set.
// Shadow mode checks a private prediction while the interpreter runs unchanged.
// Adapter mode takes over an admitted program through the replay code below.
{
    namespace shadow = ps2x::research::vu1::shadow;
    namespace timing = ps2x::vu1::timing;
    if (shadow::trackingOwner == this && m_cycle == shadow::prediction.startCycle && !m_programEnded &&
        maxCycles != 0u && vuData && dataSize == 16384u && shadow::exitCopy.size() == 16384u &&
        std::memcmp(shadow::exitCopy.data(), vuData, 16384u) != 0)
    {
        shadow::retirePrediction(this); // no replayed cycle yet: nothing was installed
        shadow::pendingOwner = this;
#if AE3_MICROVU_DIAGNOSTICS
        ++shadow::counters.deferred;
        --shadow::counters.starts;
        --shadow::counters.tracked;
        shadow::counters.pairs -= shadow::prediction.pairCount;
#endif
    }
    const bool programStart = shadow::pendingOwner == this && maxCycles != 0u && !m_programEnded && m_unit == Unit::VU1;
    if (programStart)
    {
        if (shadow::trackingOwner == this)
            AE3_MICROVU_COUNT(++shadow::counters.abandoned);
        // The global engine reuses its data and packet vectors even on refusal.
        // Reject an advanced borrower, then retire every old view BEFORE api.run.
        shadow::cancelPrediction(nullptr, "start another microVU program");
        // Bind the passive VU1-data read hook to THIS memory instance (idempotent).
        if (memory)
        {
            ps2x::research::vu1DataReadOwner = memory;
            ps2x::research::vu1DataReadHook = &shadow::onVu1DataRead;
        }
        shadow::pendingOwner = nullptr;
#if AE3_MICROVU_DIAGNOSTICS
        ++shadow::counters.starts;
        shadow::ensureReporter();
        const uint64_t starts = shadow::counters.starts;
        if (starts == 1000u || starts == 10000u || starts == 100000u || starts == 1000000u)
            shadow::print("progress");
#endif

        auto &api = ae3::microvu::api();
        Ae3MicroVuResult result{};
        bool track = false;
        if (!memory || vuCode != memory->getVU1Code() || codeSize != 16384u || dataSize != 16384u ||
            m_xgkick.active || pipelinesPending() || m_state.branchPending)
            AE3_MICROVU_COUNT(++shadow::counters.busyAtStart);
        else if (!api.available())
            AE3_MICROVU_COUNT(++shadow::counters.unavailable);
        else
        {
            Ae3MicroVuState entry{};
            std::memcpy(entry.vf, m_state.vf, sizeof(entry.vf));
            for (uint32_t reg = 0; reg < 16u; ++reg)
                entry.vi[reg] = m_state.vi[reg];
            std::memcpy(entry.acc, m_state.acc, sizeof(entry.acc));
            std::memcpy(&entry.q, &m_state.q, sizeof(entry.q));
            std::memcpy(&entry.p, &m_state.p, sizeof(entry.p));
            std::memcpy(&entry.i, &m_state.i, sizeof(entry.i));
            entry.r = m_state.r;
            entry.pc = m_state.pc;
            entry.mac = m_state.mac;
            entry.clip = m_state.clip;
            entry.status = m_state.status;
            entry.top = m_state.top;
            entry.itop = m_state.itop;
#if AE3_MICROVU_DIAGNOSTICS
            const auto engineBegin = std::chrono::steady_clock::now();
#endif
            const bool engineRan = api.run(&entry, vuCode, memory->getVU1CodeGeneration(), vuData, 1000000u, &result) != 0;
#if AE3_MICROVU_DIAGNOSTICS
            shadow::counters.nsEngine += std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - engineBegin).count();
#endif
            if (!engineRan)
                AE3_MICROVU_COUNT(++shadow::counters.refused);
            else if (!result.ended)
                AE3_MICROVU_COUNT(++shadow::counters.notEnded);
            else if (result.kickCount != result.packetCount || result.kickCount > 4096u)
                AE3_MICROVU_COUNT(++shadow::counters.kickMismatch);
            else if (result.branchTargetState == 2u)
                AE3_MICROVU_COUNT(++shadow::counters.branchUndecided);
            else if (result.exitMxcsr & 0x18u)
                AE3_MICROVU_COUNT(++shadow::counters.overflow);
            else
                track = true;
        }

        if (track)
        {
#if AE3_MICROVU_DIAGNOSTICS
            auto phaseBegin = std::chrono::steady_clock::now();
            const auto phaseEnd = [&](double &total) {
                const auto now = std::chrono::steady_clock::now();
                total += std::chrono::duration<double, std::nano>(now - phaseBegin).count();
                phaseBegin = now;
            };
#else
            const auto phaseEnd = [](double &) {};
#endif
            // Value-free timing from the executed pair order (CLAUDE1's replay).
            std::vector<timing::Run> runs(result.blockCount);
            std::vector<uint64_t> firstPair(result.blockCount);
            uint64_t pairTotal = 0;
            for (size_t block = 0; block < result.blockCount; ++block)
            {
                runs[block] = timing::Run{static_cast<uint16_t>(result.blockTrace[block] & 0xffffu),
                                          static_cast<uint16_t>(result.blockTrace[block] >> 16)};
                firstPair[block] = pairTotal;
                pairTotal += runs[block].pairs;
            }
            std::vector<uint32_t> kickBytes(result.packetCount);
            for (size_t packet = 0; packet < result.packetCount; ++packet)
                kickBytes[packet] = result.packets[packet].size;
            std::vector<timing::Kick> kicks(result.packetCount);
            timing::State timingState;
            timingState.cycle = m_cycle;
            timingState.sequence = m_nextWriteSequence;
            timingState.efuResourceReady = m_efuResourceReady;
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    timingState.vfReady[reg][lane] = m_vfReady[reg][lane];
                    timingState.vfLatest[reg][lane] = m_vfLatestWrite[reg][lane];
                }
            for (uint32_t reg = 0; reg < 16u; ++reg)
            {
                timingState.viReady[reg] = m_viReady[reg];
                timingState.viLatest[reg] = m_viLatestWrite[reg];
            }
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                timingState.accReady[lane] = m_accReady[lane];
                timingState.accLatest[lane] = m_accLatestWrite[lane];
            }
            static std::array<timing::Pair, 2048> pairCache;
            static std::array<uint8_t, 2048> prefixFenceCache{};
            static std::array<uint64_t, 2048> pairStamp{};
            static uint64_t stamp = 0;
            static const uint8_t *stampCode = nullptr;
            static uint64_t stampGeneration = ~0ull;
            // Decoded facts depend only on the code words: keep them while code and generation stay.
            if (stampCode != vuCode || stampGeneration != memory->getVU1CodeGeneration())
            {
                ++stamp;
                stampCode = vuCode;
                stampGeneration = memory->getVU1CodeGeneration();
            }
            // Same code identity as the decode stamp above, plus the owning memory.
            shadow::planCache.bindCode(vuCode, memory, memory->getVU1CodeGeneration());
            const auto decode = [&](uint32_t pc) -> const timing::Pair & {
                const uint32_t slot = (pc & 0x3fffu) / 8u;
                if (pairStamp[slot] != stamp)
                {
                    // Plain decode, the same function the cache uses per pair; the interpreter's
                    // decode cache is not touched ("no ensure/rebuild before AOT").
                    const auto decoded = decodeInstructionPair(vuCode, pc & 0x3ff8u);
                    pairCache[slot] = timing::fromDecoded(decoded);
                    const bool immediate = (decoded.upper & 0x80000000u) != 0u;
                    const uint32_t special = (decoded.lower & 3u) | ((decoded.lower >> 4u) & 0x7cu);
                    const bool vifOrKick = ((decoded.lower >> 25u) & 0x7fu) == 0x40u &&
                        (decoded.lower & 0x3fu) >= 0x3cu &&
                        (special == 0x68u || special == 0x69u || special == 0x6cu);
                    prefixFenceCache[slot] = ((decoded.upper & 0x78000000u) != 0u ||
                        decoded.upperUsage.reserved || (!immediate && (decoded.lowerUsage.reserved || vifOrKick))) ? 1u : 0u;
                    if ((decoded.upper & 0x40000000u) != 0u)
                        prefixFenceCache[slot] |= 2u; // E is a persistent terminal fence
                    pairStamp[slot] = stamp;
                }
                return pairCache[slot];
            };
            std::vector<uint64_t> issues;
            issues.reserve(static_cast<size_t>(pairTotal));
            std::vector<uint64_t> prefixBarrierPairs;
            uint64_t prefixTerminalPair = ~uint64_t(0);
            uint8_t accLanes = 0u;
            uint16_t viWrittenMask = 0u;
            uint8_t lastDelayedViReg = 0u;
            bool lastDelayedWrittenBefore = false;
            // Commit cycle of the latest writer per VI (issue + viWriteLatency, as queueViWrite).
            uint64_t viCommitCycle[16]{};
            bool lastDelayedInFlight = false;
            float expectedI = m_state.i; // preserve entry bits if no I write executes
            bool haltBits = false;
            bool efuUnproven = false;
            bool sawDBit = false, sawTBit = false, hasIWrite = false;
            const auto onIssue = [&](uint64_t, uint32_t pc, uint64_t cycle) {
                issues.push_back(cycle);
                const timing::Pair &pair = decode(pc);
                const uint64_t pairIndex = issues.size() - 1u;
                const uint8_t fence = prefixFenceCache[(pc & 0x3fffu) / 8u];
                if (fence & 1u)
                    prefixBarrierPairs.push_back(pairIndex);
                if ((fence & 2u) && prefixTerminalPair == ~uint64_t(0))
                    prefixTerminalPair = pairIndex;
                accLanes = static_cast<uint8_t>(accLanes | pair.accWriteLanes);
                if (pair.viWriteReg != 0u && pair.delaysNextBranchRead)
                {
                    lastDelayedViReg = pair.viWriteReg;
                    lastDelayedWrittenBefore = (viWrittenMask & (1u << pair.viWriteReg)) != 0u;
                    // The interpreter reads oldVi from the committed register: an earlier writer
                    // still in flight is not in it, but it is in microVU's old word.
                    lastDelayedInFlight = cycle < viCommitCycle[pair.viWriteReg];
                }
                if (pair.viWriteReg != 0u)
                {
                    viWrittenMask |= static_cast<uint16_t>(1u << pair.viWriteReg);
                    viCommitCycle[pair.viWriteReg] = cycle + pair.viWriteLatency;
                }
                uint32_t upper = 0u;
                std::memcpy(&upper, vuCode + (pc & 0x3ff8u) + 4u, sizeof(upper));
                if ((upper >> 28) & 1u) { sawDBit = true; if (m_state.dBitEnabled) haltBits = true; }
                if ((upper >> 27) & 1u) { sawTBit = true; if (m_state.tBitEnabled) haltBits = true; }
                if (upper & 0x80000000u)
                {
                    float immediate = 0.0f;
                    std::memcpy(&immediate, vuCode + (pc & 0x3ff8u), sizeof(immediate));
                    expectedI = normalizeOperand(immediate);
                    hasIWrite = true;
                }
                else
                {
                    uint32_t lower = 0u;
                    std::memcpy(&lower, vuCode + (pc & 0x3ff8u), sizeof(lower));
                    efuUnproven = efuUnproven || shadow::efuWithoutEvidence(lower);
                }
            };
            // CLAUDE1 prototype: a clean start with a stored plan skips the per-pair onIssue
            // work. The replay still runs (timing state, kicks, completion stay exact); its
            // issue callback is empty and issue cycles are rebuilt as start + offset.
            const uint64_t planBase = timingState.cycle;
            const bool planEligible = timing::ReplayCache::cleanStart(timingState);
            const shadow::TimingPlanCache::View planKey{runs.data(), runs.size(), kickBytes.data(), kickBytes.size(),
                                                        memory->getVU1CodeGeneration(), codeSize};
            const std::shared_ptr<const shadow::TimingPlan> plan =
                planEligible ? shadow::planCache.find(planKey) : nullptr;
            timing::Result replayed;
            std::shared_ptr<const shadow::TimingPlan> issuePlan; // issue offsets and pcs of this start
            std::shared_ptr<const timing::ReplayCache::Delta> replayDelta; // set on the clean cached path
            if (plan)
            {
                ++shadow::timingPlanHits;
                // The plan's delta is the cached replay's end-state change: no second lookup and no
                // pair loop; untouched Ready/Latest fields keep their entry values (apply() contract).
                if (plan->delta)
                    replayed = timing::ReplayCache::applyDelta(*plan->delta, timingState, kicks.data());
                else
                    replayed = shadow::replayCache.replay(timingState, runs.data(),
                        static_cast<uint32_t>(runs.size()), kickBytes.data(), static_cast<uint32_t>(kickBytes.size()), kicks.data(),
                        codeSize, memory->getVU1CodeGeneration(), decode, [](uint64_t, uint32_t, uint64_t) {});
                issuePlan = plan; // shared offsets and pcs: no per-pair materialization on a hit
                prefixBarrierPairs = plan->prefixBarrierPairs;
                prefixTerminalPair = plan->prefixTerminalPair;
                accLanes = plan->accLanes;
                viWrittenMask = plan->viWrittenMask;
                lastDelayedViReg = plan->lastDelayedViReg;
                lastDelayedWrittenBefore = plan->lastDelayedWrittenBefore;
                lastDelayedInFlight = plan->lastDelayedInFlight;
                efuUnproven = plan->efuUnproven;
                haltBits = (plan->sawDBit && m_state.dBitEnabled) || (plan->sawTBit && m_state.tBitEnabled);
                if (plan->hasIWrite)
                    expectedI = plan->lastI;
            }
            else
            {
                replayed = shadow::replayCache.replay(timingState, runs.data(),
                    static_cast<uint32_t>(runs.size()), kickBytes.data(), static_cast<uint32_t>(kickBytes.size()), kicks.data(),
                    codeSize, memory->getVU1CodeGeneration(), decode, onIssue, &replayDelta);
                // Every complete replay gets an immutable plan; only clean starts store it.
                bool offsetsFit = replayed.complete && issues.size() == pairTotal;
                for (size_t index = 0; offsetsFit && index < issues.size(); ++index)
                    offsetsFit = issues[index] >= planBase && issues[index] - planBase <= 0xffffffffull;
                if (offsetsFit)
                {
                    auto stored = std::make_shared<shadow::TimingPlan>();
                    stored->issueOffsets.resize(issues.size());
                    for (size_t index = 0; index < issues.size(); ++index)
                        stored->issueOffsets[index] = static_cast<uint32_t>(issues[index] - planBase);
                    stored->prefixBarrierPairs = prefixBarrierPairs;
                    stored->prefixTerminalPair = prefixTerminalPair;
                    stored->accLanes = accLanes;
                    stored->viWrittenMask = viWrittenMask;
                    stored->lastDelayedViReg = lastDelayedViReg;
                    stored->lastDelayedWrittenBefore = lastDelayedWrittenBefore;
                    stored->lastDelayedInFlight = lastDelayedInFlight;
                    stored->sawDBit = sawDBit;
                    stored->sawTBit = sawTBit;
                    stored->hasIWrite = hasIWrite;
                    stored->lastI = expectedI;
                    stored->efuUnproven = efuUnproven;
                    stored->delta = replayDelta;
                    stored->pairPcs.reserve(issues.size());
                    for (const timing::Run &run : runs)
                        for (uint32_t pair = 0; pair < run.pairs; ++pair)
                            stored->pairPcs.push_back(static_cast<uint16_t>((run.pc + 8u * pair) & 0x3fffu));
                    issuePlan = stored;
                    if (planEligible)
                    {
                        shadow::planCache.store(planKey, std::move(stored));
                        ++shadow::timingPlanStores;
                    }
                }
            }
            AE3_MICROVU_COUNT(shadow::counters.pairs += pairTotal);
            phaseEnd(shadow::counters.nsReplay);

            bool storeHit = false;
            for (size_t index = 0; index < result.storeCount && !storeHit; ++index)
            {
                const Ae3MicroVuStore &store = result.stores[index];
                // A VU1 data byte offset is below 16384. Anything else (for example a leaked host
                // address) cannot be checked against the kick window: refuse, the interpreter runs.
                if (store.offset >= 16384u) { storeHit = true; break; }
                const uint32_t block = api.storeBlock(&result, &store);
                if (block >= result.blockCount) { storeHit = true; break; }
                const uint64_t pair = firstPair[block] +
                    (((store.pairPc - (result.blockTrace[block] & 0xffffu)) & 0x3fffu) >> 3);
                if (!issuePlan || pair >= issuePlan->issueOffsets.size()) { storeHit = true; break; }
                for (size_t kick = 0; kick < kicks.size() && !storeHit; ++kick)
                    storeHit = timing::storeChangesPacket(planBase + issuePlan->issueOffsets[pair], store.offset, kicks[kick].issueCycle,
                                                          (result.kickAddresses[kick] & 0x3ffu) * 16u, kickBytes[kick], 16384u);
            }

            phaseEnd(shadow::counters.nsStores);
            if (haltBits)
                AE3_MICROVU_COUNT(++shadow::counters.haltBits);
            else if (efuUnproven)
                AE3_MICROVU_COUNT(++shadow::counters.efuUnproven);
            else if (!replayed.complete || !issuePlan) // no 32-bit issue plan: never install
                AE3_MICROVU_COUNT(++shadow::counters.replayIncomplete);
            else if (storeHit)
                AE3_MICROVU_COUNT(++shadow::counters.storeWindow);
            else if (lastDelayedInFlight && lastDelayedViReg == result.lastDelayedViRegister)
                AE3_MICROVU_COUNT(++shadow::counters.backupInFlight);
            else if (lastDelayedViReg != 0u && lastDelayedViReg == result.lastDelayedViRegister &&
                     !lastDelayedWrittenBefore &&
                     ((result.lastDelayedViOldValue ^ static_cast<uint32_t>(m_state.vi[lastDelayedViReg])) & 0xffffu) != 0u)
                AE3_MICROVU_COUNT(++shadow::counters.backupMismatch);
            else
            {
                shadow::Prediction &p = shadow::prediction;
                p.startPc = m_state.pc;
                p.startCycle = m_cycle;
                p.end = result.end;
                // The original I-bit assignment normalizes VU1 immediates.
                std::memcpy(&p.end.i, &expectedI, sizeof(expectedI));
#if AE3_MICROVU_DIAGNOSTICS
                p.data.assign(result.data, result.data + 16384u);
#else
                p.data = std::span<const uint8_t>(result.data, 16384u);
#endif
                p.packets.clear();
                p.submitCycles.clear();
                p.kickIssueCycles.clear();
                p.kickQwords.clear();
                for (size_t packet = 0; packet < result.packetCount; ++packet)
                {
#if AE3_MICROVU_DIAGNOSTICS
                    p.packets.emplace_back(result.packets[packet].bytes, result.packets[packet].bytes + kickBytes[packet]);
#else
                    p.packets.emplace_back(result.packets[packet].bytes, kickBytes[packet]);
#endif
                    p.submitCycles.push_back(kicks[packet].submitCycle);
                    p.kickIssueCycles.push_back(kicks[packet].issueCycle);
                    p.kickQwords.push_back(result.kickAddresses[packet]);
                }
                p.viWrittenMask = viWrittenMask;
                // Same register as the engine reports, never written before in this program.
                p.backupFromStart = lastDelayedViReg != 0u && lastDelayedViReg == result.lastDelayedViRegister &&
                                    !lastDelayedWrittenBefore;
                for (uint32_t reg = 0; reg < 16u; ++reg)
                    p.startVi[reg] = m_state.vi[reg];
                p.backupWritten = result.lastDelayedViRegister != 0u;
                p.startBackupValue = m_viBranchBackupValue;
                p.issueBase = planBase;
                p.issueOffsets = issuePlan->issueOffsets.data();
                p.pairPcs = issuePlan->pairPcs.data();
                p.pairCount = issuePlan->issueOffsets.size();
                p.issueOwner = issuePlan;
                p.prefixBarrierPairs.swap(prefixBarrierPairs);
                p.prefixTerminalPair = prefixTerminalPair;
                p.timing = timingState;
                p.endCycle = replayed.endCycle;
                p.pipelineEndCycle = replayed.pipelineEndCycle;
                p.backupValid = replayed.lastPairDelaysBranch;
                p.backupReg = result.lastDelayedViRegister != 0u ? result.lastDelayedViRegister : m_viBranchBackupReg;
                p.backupValue = result.lastDelayedViRegister != 0u ? result.lastDelayedViOldValue
                                                                     : (static_cast<uint32_t>(m_viBranchBackupValue) & 0xffffu);
                p.branchTarget = result.branchTargetState == 1u ? result.branchTarget : m_state.branchTarget;
                // Without OE/UE every ACC writer clears the overflow bit of its lanes.
                p.accOverflow = static_cast<uint8_t>(m_state.accOverflow & ~accLanes);
                shadow::trackingOwner = this;
                shadow::externalWrite = false;
                shadow::exitCopy.assign(vuData, vuData + 16384u); // reference until the first exit
#if AE3_MICROVU_DIAGNOSTICS
                shadow::actualPackets.clear();
                shadow::actualCycles.clear();
#endif
                AE3_MICROVU_COUNT(++shadow::counters.tracked);
                phaseEnd(shadow::counters.nsPredict);
                if (shadow::adapterEnabled())
                {
                    shadow::replayAdvanced = false;
                    shadow::playingOwner = this;
                    shadow::nextKick = 0u;
                    shadow::nextPair = 0u;
                }
            }
        }
    }
    else if (shadow::trackingOwner == this && !shadow::exitCopy.empty() && vuData && dataSize == 16384u &&
             (AE3_MICROVU_COUNT(++shadow::counters.continuedRuns), std::memcmp(shadow::exitCopy.data(), vuData, 16384u) != 0))
    {
        shadow::externalWrite = true; // between two run() calls only someone else changes VU data
        // A replayed program cannot fall back halfway: the interpreter never ran its pairs.
        if (shadow::playingOwner == this)
            throw std::runtime_error("microVU adapter: VU1 data changed by another unit during a replayed program");
    }
}
