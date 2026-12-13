// microVU shadow diagnostic, run() exit (CLAUDE2, 12.11.2026). Included inside
// VU1Interpreter::run() right after the completion bookkeeping. On completion
// of a tracked program every predicted field is compared with the interpreter.
{
    namespace shadow = ps2x::research::vu1::shadow;
    if (shadow::trackingOwner == this)
    {
        if (completed)
        {
#if AE3_MICROVU_DIAGNOSTICS
            // Research only: compare every predicted field with the interpreter (in the
            // adapter build with the installed state).
            const shadow::Prediction &p = shadow::prediction;
            const Ae3MicroVuState &e = p.end;
            uint32_t first = shadow::FieldCount;
            const auto check = [&](bool ok, uint32_t field) {
                if (ok)
                    return;
                ++shadow::counters.field[field];
                if (first == shadow::FieldCount)
                    first = field;
            };
            check(m_cycle == p.endCycle, shadow::FieldEndCycle);
            check(shadow::actualPackets.size() == p.packets.size(), shadow::FieldPacketCount);
            if (shadow::actualPackets.size() == p.packets.size())
            {
                bool cycles = true, bytes = true;
                for (size_t packet = 0; packet < p.packets.size(); ++packet)
                {
                    cycles = cycles && shadow::actualCycles[packet] == p.submitCycles[packet];
                    bytes = bytes && shadow::actualPackets[packet] == p.packets[packet];
                }
                check(cycles, shadow::FieldPacketCycle);
                check(bytes, shadow::FieldPacketBytes);
            }
            check(std::memcmp(m_state.vf, e.vf, sizeof(e.vf)) == 0, shadow::FieldVf);
            bool vi = true;
            for (uint32_t reg = 0; reg < 16u; ++reg)
                vi = vi && m_state.vi[reg] == shadow::expectedVi(p.startVi[reg], e.vi[reg], (p.viWrittenMask & (1u << reg)) != 0u);
            check(vi, shadow::FieldVi);
            check(std::memcmp(m_state.acc, e.acc, sizeof(e.acc)) == 0, shadow::FieldAcc);
            check(std::memcmp(&m_state.q, &e.q, 4) == 0, shadow::FieldQ);
            check(std::memcmp(&m_state.p, &e.p, 4) == 0, shadow::FieldP);
            check(std::memcmp(&m_state.i, &e.i, 4) == 0, shadow::FieldI);
            check(m_state.r == e.r, shadow::FieldR);
            check(m_state.mac == e.mac, shadow::FieldMac);
            check(m_state.clip == e.clip, shadow::FieldClip);
            check(m_state.status == e.status, shadow::FieldStatus);
            check(m_state.pc == e.pc, shadow::FieldPc);
            if (shadow::externalWrite)
                ++shadow::counters.externalWrite; // data and packets may legitimately differ then
            else if (vuData && dataSize == 16384u)
                check(std::memcmp(vuData, p.data.data(), 16384u) == 0, shadow::FieldData);
            check(m_viBranchBackupValid == p.backupValid && m_viBranchBackupReg == p.backupReg &&
                      m_viBranchBackupValue == shadow::expectedBackupValue(p),
                  shadow::FieldBackup);
            check(m_nextWriteSequence == p.timing.sequence, shadow::FieldSequence);
            bool ready = true, latest = true;
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    ready = ready && m_vfReady[reg][lane] == p.timing.vfReady[reg][lane];
                    latest = latest && m_vfLatestWrite[reg][lane] == p.timing.vfLatest[reg][lane];
                }
            for (uint32_t reg = 1; reg < 16u; ++reg)
            {
                ready = ready && m_viReady[reg] == p.timing.viReady[reg];
                latest = latest && m_viLatestWrite[reg] == p.timing.viLatest[reg];
            }
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                ready = ready && m_accReady[lane] == p.timing.accReady[lane];
                latest = latest && m_accLatestWrite[lane] == p.timing.accLatest[lane];
            }
            check(ready, shadow::FieldReady);
            check(latest, shadow::FieldLatest);
            check(m_efuResourceReady == p.timing.efuResourceReady, shadow::FieldEfuResource);
            check(m_state.branchTarget == p.branchTarget, shadow::FieldBranchTarget);
            check(m_state.accOverflow == p.accOverflow, shadow::FieldAccOverflow);
            check(m_workingClip == m_state.clip, shadow::FieldWorkingClip);
            if (first == shadow::FieldCount)
                ++shadow::counters.equal;
            else
            {
                ++shadow::counters.mismatch;
                if (shadow::details.size() < 16u)
                {
                    char line[256];
                    std::snprintf(line, sizeof(line),
                                  "start_pc=%04x start_cycle=%llu first=%s external=%d end_cycle=%llu/%llu packets=%zu/%zu",
                                  p.startPc, (unsigned long long)p.startCycle, shadow::fieldNames[first],
                                  shadow::externalWrite ? 1 : 0, (unsigned long long)(m_cycle - p.startCycle),
                                  (unsigned long long)(p.endCycle - p.startCycle), shadow::actualPackets.size(),
                                  p.packets.size());
                    shadow::details.emplace_back(line);
                }
            }
#endif
            shadow::retirePrediction(this); // after the last diagnostic use
        }
        else if (m_stopRequested)
        {
            shadow::cancelPrediction(this, "stop");
            AE3_MICROVU_COUNT(++shadow::counters.abandoned);
        }
        else if (shadow::playingOwner != this && vuData && dataSize == 16384u)
            shadow::exitCopy.assign(vuData, vuData + 16384u);
    }
}
