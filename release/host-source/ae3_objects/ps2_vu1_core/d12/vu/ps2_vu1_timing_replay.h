// VU1 timing-only replay (CLAUDE1, draft; not compiled, not part of the runtime).
//
// Recomputes everything the interpreter's scheduler derives from WHEN pairs are
// issued, without executing any instruction: issue cycle of every pair, PATH1
// issue/submit cycles, the completion cycle and the write bookkeeping that the
// gate checkpoints record in vu1.obs. Inputs are value-free:
//   - the executed pair sequence as (start PC, pair count) runs,
//   - the byte length of each submitted PATH1 packet, in order,
//   - the static usage of each pair (from the existing decode cache),
//   - the scheduler state at program start (all zero after MSCAL).
//
// The rules mirror VU1Interpreter::calculatePairReadyCycle, markPairWrites,
// the queue order in run(), queueQ/queueP/queueStore, startXgkick/progressXgkick
// and the end drain (docs/VU1_TIMING_CONTRACT_CLAUDE1.md). The diagnostic core
// make_contract_replay_diagnostic.py checks the same rules against the real
// interpreter for every game program. check_against_reference.py implements
// the same rules in Python; on 11.11.2026 it matched the interpreter on all 16
// recorded programs (drained starts; end cycle, every PATH1 submit cycle,
// nextWriteSequence, branch backup). Not covered there: an XGKICK that waits
// for a previous packet.
#pragma once

#include <algorithm>
#include <cstdint>

namespace ps2x::vu1::timing
{
    // Static, value-independent facts about one upper/lower pair.
    struct Pair
    {
        struct Read { uint8_t reg, lanes; };       // lanes: bit 8 = x ... bit 1 = w
        Read vfRead[4]{};                          // upper reads, then lower reads
        uint8_t vfReadCount = 0;
        uint16_t viRead = 0;                       // bit per VI1..VI15
        uint8_t accRead = 0;
        uint8_t upperWriteReg = 0, upperWriteLanes = 0, upperWriteLatency = 0;
        // Lower VF write after suppression (reg 0 when suppressed or absent).
        uint8_t lowerWriteReg = 0, lowerWriteLanes = 0, lowerWriteLatency = 0;
        uint8_t accWriteLanes = 0;
        uint8_t viWriteReg = 0, viWriteLatency = 0; // first written VI, as in run()
        uint8_t flagEntries = 0;                   // FMAC with dest, CLIP, FCSET, FSSET
        bool store = false;                        // SQ, ISW, SQI, SQD, ISWR
        // FDIV/EFU pipeline pairs stall even with latency 0 (they then queue nothing).
        bool fdivPipeline = false, efuPipeline = false;
        uint8_t fdivLatency = 0;                   // DIV/SQRT 7, RSQRT 13; 0 = no Q queued
        uint8_t efuLatency = 0;                    // EFU result latency; 0 = no P queued
        bool waitQ = false, waitP = false, xgkick = false;
        bool delaysNextBranchRead = false;
    };

    // Pipeline numbers of VU1Interpreter::Pipeline.
    constexpr uint8_t kPipelineFdiv = 3u, kPipelineEfu = 4u, kPipelineXgkick = 7u;

    // Builds the static facts from the interpreter's decoded pair
    // (VU1Interpreter::DecodedInstructionPair); a template so that the private
    // type need not be named outside the class.
    template <class Decoded>
    Pair fromDecoded(const Decoded &decoded)
    {
        Pair pair;
        const auto &upper = decoded.upperUsage;
        const auto &lower = decoded.lowerUsage;
        for (const auto *usage : {&upper, &lower})
            for (uint32_t read = 0; read < usage->vfReadCount && pair.vfReadCount < 4u; ++read)
                pair.vfRead[pair.vfReadCount++] = Pair::Read{usage->vfRead[read].reg, usage->vfRead[read].lanes};
        pair.viRead = static_cast<uint16_t>(upper.viRead | lower.viRead);
        pair.accRead = static_cast<uint8_t>(upper.accRead | lower.accRead);
        pair.upperWriteReg = upper.vfWrite.reg;
        pair.upperWriteLanes = upper.vfWrite.lanes;
        pair.upperWriteLatency = upper.vfLatency != 0u ? upper.vfLatency : upper.latency;
        if (lower.vfWrite.reg != 0u && decoded.suppressedLowerVf != lower.vfWrite.reg)
        {
            pair.lowerWriteReg = lower.vfWrite.reg;
            pair.lowerWriteLanes = lower.vfWrite.lanes;
            pair.lowerWriteLatency = lower.vfLatency != 0u ? lower.vfLatency : lower.latency;
        }
        pair.accWriteLanes = upper.accWrite;
        for (uint8_t reg = 1; reg < 16u; ++reg)
            if (lower.viWrite & (1u << reg))
            {
                pair.viWriteReg = reg;
                pair.viWriteLatency = lower.viLatency != 0u ? lower.viLatency : lower.latency;
                break;
            }
        // Queue sites of execUpper/execLower, decided from the instruction words.
        const uint32_t op = decoded.upper & 0x3fu;
        const uint32_t code = op >= 0x3cu ? ((decoded.upper & 3u) | ((decoded.upper >> 4u) & 0x7cu)) : op;
        const bool fmac = code <= 0x0fu || (code >= 0x18u && code <= 0x1cu) || code == 0x1eu ||
                          (code >= 0x20u && code <= 0x2au) || (code >= 0x2cu && code <= 0x2eu);
        pair.flagEntries = ((op >= 0x3cu && code == 0x1fu) || (fmac && ((decoded.upper >> 21u) & 15u) != 0u)) ? 1u : 0u;
        if (!decoded.iBit)
        {
            const uint32_t lowerOp = decoded.lower >> 25u;
            const uint32_t special = (decoded.lower & 3u) | ((decoded.lower >> 4u) & 0x7cu);
            pair.flagEntries += (lowerOp == 0x11u || lowerOp == 0x15u) ? 1u : 0u;
            pair.store = lowerOp == 0x01u || lowerOp == 0x05u ||
                         (lowerOp == 0x40u && (decoded.lower & 0x3fu) >= 0x3cu &&
                          (special == 0x35u || special == 0x37u || special == 0x3fu));
        }
        const uint8_t pipeline = static_cast<uint8_t>(lower.pipeline);
        pair.fdivPipeline = pipeline == kPipelineFdiv;
        pair.efuPipeline = pipeline == kPipelineEfu;
        pair.fdivLatency = pair.fdivPipeline ? lower.latency : 0u;
        pair.efuLatency = pair.efuPipeline ? lower.latency : 0u;
        pair.waitQ = lower.waitQ;
        pair.waitP = lower.waitP;
        pair.xgkick = pipeline == kPipelineXgkick;
        pair.delaysNextBranchRead = lower.delaysNextBranchRead;
        return pair;
    }

    struct Run { uint16_t pc; uint16_t pairs; };   // byte PC, consecutive pairs

    struct State
    {
        uint64_t cycle = 0, sequence = 0, efuResourceReady = 0;
        uint64_t vfReady[32][4]{}, viReady[16]{}, accReady[4]{};
        uint64_t vfLatest[32][4]{}, viLatest[16]{}, accLatest[4]{};
    };

    struct Kick { uint64_t issueCycle = 0, submitCycle = 0; };

    struct Result
    {
        bool complete = false;        // false: inputs inconsistent (kick count)
        uint64_t endCycle = 0;        // completion cycle (ProgramEnd)
        uint64_t pipelineEndCycle = 0; // last pair+1 and all non-PATH1 commits
        uint32_t kicks = 0;
        // Index (in executed order) of the last pair whose VI write delays the
        // next branch read, and whether it is the final pair: the caller needs
        // the old VI value at that pair for viBranchBackup{Valid,Reg,Value}.
        int64_t lastDelayingViPair = -1;
        bool lastPairDelaysBranch = false;
    };

    constexpr uint32_t kFmacLatency = 4u, kAccForwardLatency = 1u, kStoreLatency = 1u;

    // decode(pc) -> const Pair&; onIssue(pairIndex, pc, issueCycle) for every pair.
    // state is advanced in place to the completion state.
    template <class Decode, class OnIssue>
    Result replay(State &state, const Run *runs, uint32_t runCount,
                  const uint32_t *kickBytes, uint32_t kickCount, Kick *kickTimes,
                  uint32_t codeSize, Decode &&decode, OnIssue &&onIssue)
    {
        Result result;
        uint64_t cycle = state.cycle, fdivReady = 0, efuMaximum = 0, kickEnd = 0, pending = 0;
        uint64_t pipelinePending = 0; // original pending deadlines, excluding PATH1
        int64_t executed = 0;
        for (uint32_t run = 0; run != runCount; ++run)
        {
            uint32_t pc = runs[run].pc;
            for (uint32_t n = 0; n != runs[run].pairs; ++n, ++executed)
            {
                const Pair &pair = decode(pc);
                uint64_t ready = cycle;
                for (uint32_t read = 0; read != pair.vfReadCount; ++read)
                    for (uint32_t lane = 0; lane != 4u; ++lane)
                        if (pair.vfRead[read].lanes & (8u >> lane))
                            ready = std::max(ready, state.vfReady[pair.vfRead[read].reg][lane]);
                for (uint32_t reg = 1; reg != 16u; ++reg)
                    if (pair.viRead & (1u << reg))
                        ready = std::max(ready, state.viReady[reg]);
                for (uint32_t lane = 0; lane != 4u; ++lane)
                    if (pair.accRead & (8u >> lane))
                        ready = std::max(ready, state.accReady[lane]);
                if (pair.fdivPipeline || pair.waitQ)
                    ready = std::max(ready, fdivReady);
                if (pair.efuPipeline)
                    ready = std::max(ready, state.efuResourceReady);
                if (pair.waitP)
                    ready = std::max(ready, efuMaximum);
                // XGKICK waits until the previous packet has been submitted.
                if (pair.xgkick)
                    ready = std::max(ready, kickEnd);
                onIssue(static_cast<uint64_t>(executed), pc, ready);

                // Queue order of run(): upper VF, distinct lower VF, ACC, VI.
                const bool upperWrite = pair.upperWriteReg != 0u;
                if (upperWrite && pair.upperWriteLanes)
                {
                    ++state.sequence;
                    pending = std::max(pending, ready + pair.upperWriteLatency);
                    pipelinePending = std::max(pipelinePending, ready + pair.upperWriteLatency);
                    for (uint32_t lane = 0; lane != 4u; ++lane)
                        if (pair.upperWriteLanes & (8u >> lane))
                            state.vfLatest[pair.upperWriteReg][lane] = state.sequence;
                }
                if (pair.lowerWriteReg && (!upperWrite || pair.lowerWriteReg != pair.upperWriteReg) && pair.lowerWriteLanes)
                {
                    ++state.sequence;
                    pending = std::max(pending, ready + pair.lowerWriteLatency);
                    pipelinePending = std::max(pipelinePending, ready + pair.lowerWriteLatency);
                    for (uint32_t lane = 0; lane != 4u; ++lane)
                        if (pair.lowerWriteLanes & (8u >> lane))
                            state.vfLatest[pair.lowerWriteReg][lane] = state.sequence;
                }
                if (pair.accWriteLanes)
                {
                    ++state.sequence;
                    pending = std::max(pending, ready + kAccForwardLatency);
                    pipelinePending = std::max(pipelinePending, ready + kAccForwardLatency);
                    for (uint32_t lane = 0; lane != 4u; ++lane)
                        if (pair.accWriteLanes & (8u >> lane))
                            state.accLatest[lane] = state.sequence;
                }
                if (pair.viWriteReg)
                {
                    ++state.sequence;
                    state.viLatest[pair.viWriteReg] = state.sequence;
                    pending = std::max(pending, ready + pair.viWriteLatency);
                    pipelinePending = std::max(pipelinePending, ready + pair.viWriteLatency);
                    state.viReady[pair.viWriteReg] = ready + pair.viWriteLatency;
                }
                // markPairWrites: lower first, upper overrides the same lanes.
                if (pair.lowerWriteReg)
                    for (uint32_t lane = 0; lane != 4u; ++lane)
                        if (pair.lowerWriteLanes & (8u >> lane))
                            state.vfReady[pair.lowerWriteReg][lane] = ready + pair.lowerWriteLatency;
                if (upperWrite)
                    for (uint32_t lane = 0; lane != 4u; ++lane)
                        if (pair.upperWriteLanes & (8u >> lane))
                            state.vfReady[pair.upperWriteReg][lane] = ready + pair.upperWriteLatency;
                for (uint32_t lane = 0; lane != 4u; ++lane)
                    if (pair.accWriteLanes & (8u >> lane))
                        state.accReady[lane] = ready + kAccForwardLatency;

                if (pair.flagEntries)
                {
                    pending = std::max(pending, ready + kFmacLatency);
                    pipelinePending = std::max(pipelinePending, ready + kFmacLatency);
                }
                if (pair.store)
                {
                    pending = std::max(pending, ready + kStoreLatency);
                    pipelinePending = std::max(pipelinePending, ready + kStoreLatency);
                }
                if (pair.fdivLatency)
                {
                    fdivReady = ready + pair.fdivLatency;
                    pending = std::max(pending, fdivReady);
                    pipelinePending = std::max(pipelinePending, fdivReady);
                }
                if (pair.efuLatency)
                {
                    efuMaximum = std::max(efuMaximum, ready + pair.efuLatency);
                    state.efuResourceReady = ready + pair.efuLatency - 1u;
                    pending = std::max(pending, efuMaximum);
                    pipelinePending = std::max(pipelinePending, efuMaximum);
                }
                if (pair.xgkick)
                {
                    if (result.kicks == kickCount)
                        return result;
                    // Qword k is copied at issue + 1 + 2k; a packet of B bytes is
                    // submitted at issue + B/8 - 1 and frees PATH1 at that cycle.
                    kickEnd = ready + kickBytes[result.kicks] / 8u - 1u;
                    if (kickTimes)
                        kickTimes[result.kicks] = Kick{ready, kickEnd};
                    ++result.kicks;
                    pending = std::max(pending, kickEnd);
                }
                result.lastPairDelaysBranch = pair.viWriteReg != 0u && pair.delaysNextBranchRead;
                if (result.lastPairDelaysBranch)
                    result.lastDelayingViPair = executed;
                cycle = ready + 1u;
                pc = pc + 8u >= codeSize ? 0u : pc + 8u;
            }
        }
        // End drain: the clock runs until nothing is pending.
        result.endCycle = std::max(cycle, pending);
        result.pipelineEndCycle = std::max(cycle, pipelinePending);
        state.cycle = result.endCycle;
        result.complete = result.kicks == kickCount;
        return result;
    }

    template <class Decode>
    Result replay(State &state, const Run *runs, uint32_t runCount,
                  const uint32_t *kickBytes, uint32_t kickCount, Kick *kickTimes,
                  uint32_t codeSize, Decode &&decode)
    {
        return replay(state, runs, runCount, kickBytes, kickCount, kickTimes, codeSize, decode,
                      [](uint64_t, uint32_t, uint64_t) {});
    }

    // PATH1 reads qword k of a packet issued at cycle c at c+1+2k, after that
    // cycle's store commits; a store issued at s commits at s+1. A store issued
    // at s into qword k therefore changes the transferred bytes iff c < s <= c+2k.
    // microVU copies the packet at XGKICK, so such a store forces the interpreter.
    inline bool storeChangesPacket(uint64_t storeIssue, uint32_t storeByteOffset,
                                   uint64_t kickIssue, uint32_t kickSourceByte, uint32_t packetBytes,
                                   uint32_t dataSize)
    {
        if (storeIssue <= kickIssue)
            return false;
        const uint32_t qword = ((storeByteOffset + dataSize - kickSourceByte % dataSize) % dataSize) / 16u;
        return qword < packetBytes / 16u && storeIssue <= kickIssue + 2ull * qword;
    }
}
