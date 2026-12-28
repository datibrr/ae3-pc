// B admits engine values before touching live VU state. A representation or
// engine refusal takes the existing interpreter to E in this same invocation.
if (m_unit == Unit::VU1 && maxCycles != 0u && ps2xVu1TimeModelBEnabled())
{
    namespace shadow = ps2x::research::vu1::shadow;
    const auto fail = [](const char *reason) -> void {
        throw ps2x::iop::research::UnimplementedService(std::string("VU1 time model B: ") + reason);
    };
    struct AdmissionRefusal { const char *reason; };
    const auto reject = [](const char *reason) -> void { throw AdmissionRefusal{reason}; };
    if (research_vu_time_model_b::activeOwner != nullptr)
        fail("reentrant program execution would invalidate engine result storage");
    if (idlePrefix || !memory || !vuCode || !vuData || codeSize != 16384u || dataSize != 16384u ||
        vuCode != memory->getVU1Code() || vuData != memory->getVU1Data() ||
        (m_state.pc & 7u) != 0u || m_state.pc >= codeSize || m_state.cycles != m_cycle ||
        m_stopRequested || m_programEnded || m_state.ebit || m_state.branchPending ||
        m_state.haltAfterDelaySlot || m_pendingHaltD || m_pendingHaltT ||
        m_cycle > UINT64_MAX - 1000000u)
        fail("invalid whole-program entry or canonical buffer ownership");

    // This still refuses an already advanced A replay; no halfway fallback.
    shadow::cancelPrediction(nullptr, "enter VU1 time model B");
    timeModelBLease.emplace(this);
#if defined(PS2X_VU1_DIRTY_COPY)
    const bool dirtyCopy = research_vu_time_model_b::dirtyCopyEnabled();
    uint64_t previousEpoch = 0u;
    uint64_t returnedEpoch = 0u;
    const uint64_t dirtyGeneration = dirtyCopy ? memory->getVU1CodeGeneration() : 0u;
    auto& dirtyOwner = research_vu_time_model_b::dirtyCopyOwner;
    if (dirtyCopy)
    {
        if (dirtyOwner.interpreter == this && dirtyOwner.memory == memory &&
            dirtyOwner.data == vuData && dirtyOwner.generation == dirtyGeneration)
            previousEpoch = dirtyOwner.epoch;
        // Refusal, exceptions and callback failure cannot publish a reusable token.
        dirtyOwner.epoch = 0u;
    }
#endif
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
    auto *census = research_vu_time_model_b::dirtyInputCensus();
    if (census)
        census->begin({this, memory, vuData, memory->getVU1CodeGeneration()});
#endif
    ++research_vu_time_model_b::counters.programs;
    Ae3MicroVuState entry{};
    Ae3MicroVuResult result{};
    constexpr uint64_t allDataChunks = ~uint64_t{0};
    constexpr uint32_t dataChunkBytes = 256u;
    uint64_t writtenDataChunks = allDataChunks;
    std::optional<ps2x::vu1::timing::State> fallbackTiming;
    bool usedMulSecondary = false;
    bool reuseReset = false;
    uint16_t writtenVi = 0u;
    uint8_t writtenAcc = 0u;
    float expectedI = m_state.i;
    uint8_t lastDelayedReg = 0u;
    bool lastDelayedWrittenBefore = false;
    bool finalPairDelaysBranch = false;
    bool lastDelayedPriorCommitted = false;
    uint64_t issuedPairs = 0u;
    uint64_t lastViWriterPair[16]{};
    uint8_t lastViWriterLatency[16]{};
    uint64_t pairs = 0u;
#if !(defined(_WIN32) && defined(_M_X64) && !defined(USE_SSE2NEON))
    std::fenv_t interpreterFp{};
    if (std::fegetenv(&interpreterFp) != 0)
        fail("cannot preserve the interpreter floating-point environment");
#endif
    // The Windows x64 CRT snapshot only encodes MXCSR. The raw value also
    // preserves all flags and is restored before an interpreter fallback.
    const uint32_t interpreterMxcsr = _mm_getcsr();
#if defined(PS2X_VU1_PATH1_ARENA)
    namespace path1_arena = ps2x::research::vu1::path1_arena;
    if (!path1_arena::applyReleaseMark())
        fail("PATH1 arena release mark passed the committed head");
    // Every exit before the PATH1 hand-over (admission refusal and interpreter fallback,
    // strict failure, exception) leaves this scope uncommitted and discards the start.
    path1_arena::Admission path1ArenaAdmission;
#endif
    try
    {
        // Independent startup opt-in: default0 preserves the old B path.
        static const bool finalEnabled = [] {
            const char* value = std::getenv("PS2X_RESEARCH_VU1_FINAL_V1");
            return value && std::strcmp(value, "1") == 0;
        }();
        // Resolve the explicit native-fixture witness once per process.
        // Normal game execution performs integer counting only, then one
        // thread-end summary, never fprintf for each accepted program.
        static const bool fixtureWitness = [] {
            const char* value = std::getenv("PS2X_RESEARCH_VU1_FINAL_WITNESS");
            return value && std::strcmp(value, "1") == 0;
        }();
        struct FinalTotals
        {
            uint64_t programs = 0u, blocks = 0u, pairs = 0u, descriptors = 0u, oldBPrograms = 0u;
            bool requested = false;
            FinalTotals(bool enabled, bool witness) : requested(enabled)
            {
                std::fprintf(stderr, "[vu1-final-v1:selection] requested=%u endpoint_required=%u witness=%u cached=1\n",
                    enabled ? 1u : 0u, enabled ? 1u : 0u, witness ? 1u : 0u);
            }
            ~FinalTotals()
            {
                std::fprintf(stderr, "[vu1-final-v1:totals] programs=%llu blocks=%llu pairs=%llu descriptors=%llu final_root_pair_walk=0 old_b_programs=%llu requested=%u\n",
                    static_cast<unsigned long long>(programs), static_cast<unsigned long long>(blocks),
                    static_cast<unsigned long long>(pairs), static_cast<unsigned long long>(descriptors), static_cast<unsigned long long>(oldBPrograms), requested ? 1u : 0u);
            }
        };
        static thread_local FinalTotals totals(finalEnabled, fixtureWitness);
#if defined(AE3_MICROVU_FINAL_V1) && AE3_MICROVU_FINAL_V1
        // Requested1 must bind the fresh endpoint even when this entry later
        // needs the existing interpreter refusal route. Missing never means old B.
        const auto runFinalV1 = finalEnabled ? ae3::microvu::finalV1() : nullptr;
#if defined(PS2X_VU1_DIRTY_COPY)
        if (dirtyCopy && !finalEnabled)
            fail("dirty input copy requires Final1");
        const auto runFinalDirtyV1 = dirtyCopy ? ae3::microvu::finalDirtyV1() : nullptr;
#endif
#else
        if (finalEnabled)
            fail("Final-v1 requested but the optional endpoint was not compiled");
#if defined(PS2X_VU1_DIRTY_COPY)
        if (dirtyCopy)
            fail("dirty input copy requested but Final1 was not compiled");
#endif
#endif
        if (m_viBranchBackupValid || m_state.accOverflow != 0u || pipelinesPending())
            reject("entry state is not represented by the engine ABI");
        auto &api = ae3::microvu::api();
        if (!api.available())
            fail("the pinned microVU engine is unavailable");
        std::memcpy(entry.vf, m_state.vf, sizeof(entry.vf));
        std::memcpy(entry.vi, m_state.vi, sizeof(entry.vi));
        std::memcpy(entry.acc, m_state.acc, sizeof(entry.acc));
        std::memcpy(&entry.q, &m_state.q, 4u);
        std::memcpy(&entry.p, &m_state.p, 4u);
        std::memcpy(&entry.i, &m_state.i, 4u);
        entry.r = m_state.r;
        entry.pc = m_state.pc;
        entry.mac = m_state.mac;
        entry.clip = m_state.clip;
        entry.status = m_state.status;
        entry.top = m_state.top;
        entry.itop = m_state.itop;
#if defined(AE3_MICROVU_FINAL_V1) && AE3_MICROVU_FINAL_V1
        // Same Original decoder and same first-fault ordering as B12. Called at
        // native block translation only; the returned POD contains no live values.
        const auto describeFinalBlock = [](void* context, const uint8_t* code, uint32_t start,
                                           uint32_t count, Ae3MicroVuBlockV1* out) -> uint32_t {
            auto* owner = static_cast<VU1Interpreter*>(context);
            if (!out || !code || (start & 7u) != 0u || start >= 16384u || count == 0u || count > 65535u)
                return 0u;
            Ae3MicroVuBlockV1 block;
            block.packed = start | (count << 16u);
            for (uint32_t pair = 0u; pair < count; ++pair)
            {
                const auto decoded = owner->decodeInstructionPair(code, (start + pair * 8u) & 0x3fffu);
                if (decoded.upperUsage.reserved || (!decoded.iBit && decoded.lowerUsage.reserved))
                    block.firstReserved = std::min(block.firstReserved, pair);
                if (decoded.dBit) block.firstD = std::min(block.firstD, pair);
                if (decoded.tBit) block.firstT = std::min(block.firstT, pair);
                block.writtenAcc |= decoded.upperUsage.accWrite;
                const uint16_t mask = decoded.iBit ? 0u : static_cast<uint16_t>(decoded.lowerUsage.viWrite & ~1u);
                uint8_t reg = 0u;
                for (uint8_t index = 1u; index < 16u; ++index)
                    if (mask & (1u << index))
                    {
                        if (reg != 0u) block.firstMultipleVi = std::min(block.firstMultipleVi, pair);
                        reg = index;
                    }
                block.finalPairDelaysBranch = reg != 0u && decoded.lowerUsage.delaysNextBranchRead;
                if (block.finalPairDelaysBranch)
                {
                    block.lastDelayedReg = reg;
                    block.lastDelayedPair = pair;
                    block.lastDelayedHadPriorLocal = (block.writtenVi & (1u << reg)) != 0u;
                    block.lastDelayedPriorPair = block.lastViPair[reg];
                    block.lastDelayedPriorLatency = block.lastViLatency[reg];
                }
                block.writtenVi |= mask;
                if (reg != 0u)
                {
                    block.lastViPair[reg] = pair;
                    block.lastViLatency[reg] = decoded.lowerUsage.viLatency != 0u
                        ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency;
                }
                if (decoded.iBit)
                {
                    block.hasI = 1u;
                    block.lastILiteral = decoded.lower;
                }
                else if (shadow::efuWithoutEvidence(decoded.lower))
                    block.firstEfu = std::min(block.firstEfu, pair);
            }
            *out = block;
            return 1u;
        };

        Ae3MicroVuFinalResultV1 finalResult;
        bool useFinal = false;
        if (finalEnabled)
        {
            // Optional endpoint still executes only in private Engine13 storage.
            const uint32_t enabledHalts = (m_state.dBitEnabled ? 1u : 0u) | (m_state.tBitEnabled ? 2u : 0u);
            uint32_t finalStatus;
#if defined(PS2X_VU1_DIRTY_COPY)
            if (dirtyCopy)
            {
                const uint64_t mask = ps2x::research::vu1::currentVu1WriteMask(memory, vuData);
                finalStatus = runFinalDirtyV1(&entry, vuCode, dirtyGeneration, vuData, 1000000u,
                    enabledHalts, describeFinalBlock, this, &finalResult, previousEpoch, mask, &returnedEpoch);
                if (finalStatus != 1u && returnedEpoch != 0u)
                    fail("invalid dirty input epoch on refusal");
            }
            else
#endif
                finalStatus = runFinalV1(&entry, vuCode, memory->getVU1CodeGeneration(), vuData, 1000000u,
                    enabledHalts, describeFinalBlock, this, &finalResult);
            if (finalResult.version != kAe3MicroVuFinalV1 || finalStatus != finalResult.status || finalStatus > 3u)
                fail("invalid final-v1 result ABI");
            if (finalStatus == 3u)
                fail("final-v1 descriptor/trace integrity failure");
            if (finalStatus == 0u && entry.pc == 8u &&
                ae3::microvu::mulSecondarySupportsCode(vuCode, codeSize))
            {
                Ae3MicroVuFinalResultV1 alternate;
                const uint32_t status = ae3::microvu::mulSecondary().run(&entry, vuCode,
                    memory->getVU1CodeGeneration(), vuData, 1000000u, enabledHalts,
                    describeFinalBlock, this, &alternate);
                if (alternate.version != kAe3MicroVuFinalV1 || alternate.status != status || status > 2u)
                    fail("invalid secondary MUL final-v1 result");
                if (status == 1u)
                {
                    finalResult = alternate;
                    finalStatus = status;
                    usedMulSecondary = true;
                }
            }
            if (finalStatus == 0u)
            {
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
                if (census)
                    census->engineRefused();
#endif
                reject("engine explicitly refused this program");
            }
            if (finalStatus == 1u)
            {
                result = finalResult.shadow;
                useFinal = true;
            }
            else
            {
                // Counted old-B fallback, before any Core live mutation. This is
                // distinct from the existing interpreter fallback counters.
                static uint64_t oldBFallbacks = 0u;
                ++oldBFallbacks;
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
                if (census)
                    census->oldBRetry();
#endif
                uint64_t signature = UINT64_C(14695981039346656037);
                for (uint32_t byte = 0u; byte < 16384u; ++byte)
                    signature = (signature ^ vuCode[byte]) * UINT64_C(1099511628211);
                std::fprintf(stderr, "[vu1-final-v1:old-b] count=%llu reason=%u pc=%04x code_fnv64=%016llx generation=%llu\n",
                    static_cast<unsigned long long>(oldBFallbacks), finalResult.reason, entry.pc,
                    static_cast<unsigned long long>(signature),
                    static_cast<unsigned long long>(memory->getVU1CodeGeneration()));
            }
        }
#else
        Ae3MicroVuFinalResultV1 finalResult;
        const bool useFinal = false;
#endif
        // A finite engine safety budget, not a scheduler slice or EE-time advance.
        if (!useFinal && !api.run(&entry, vuCode, memory->getVU1CodeGeneration(), vuData, 1000000u, &result))
        {
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
            if (census)
                census->engineRefused();
#endif
            reject("engine explicitly refused this program");
        }
        if (!result.ended || result.microVuCycles == 0u)
            reject("program did not reach E within the finite engine budget");
        if (!result.data || !result.blockTrace || result.blockCount == 0u || result.blockCount > 1000000u ||
            result.kickCount != result.packetCount || result.kickCount > 4096u ||
            (result.packetCount != 0u && (!result.packets || !result.kickAddresses)) ||
            (result.storeCount != 0u && !result.stores))
            fail("incomplete engine result metadata");
        if (result.branchTargetState > 1u)
            reject("engine branch target is ambiguous");
        if (result.exitMxcsr & 0x18u)
            reject("unproven FMAC overflow or underflow result");
        if (m_cycle > UINT64_MAX - result.microVuCycles)
            fail("local VU cycle counter would overflow");
        for (size_t packet = 0u; packet < result.packetCount; ++packet)
            if (!result.packets[packet].bytes || result.packets[packet].size == 0u ||
                (result.packets[packet].size & 15u) != 0u)
                fail("invalid PATH1 packet bytes or size");
        // The pinned Final1 recorder covers every admitted VU1 data store.
        // Another engine image must retain the complete data copy.
        constexpr bool verifiedRecorder = std::string_view{AE3_MICROVU_DLL_SHA256} ==
            "3db91369ee636de5de2fab95326782e51e72800698a620a69687297751ce4e73" ||
            std::string_view{AE3_MICROVU_DLL_SHA256} == "6e3b1e4dad3cb3ab7f3eb5084148a1c6dc74670514674897a3bb88f637f06e65" ||
            std::string_view{AE3_MICROVU_DLL_SHA256} == "d98c24d543be74c949883fd21f16c0d8eed187e2c57cfc8d6ebc5d59cbb5138c";
        const bool useStoreMask = verifiedRecorder && useFinal && !usedMulSecondary;
        if (useStoreMask)
            writtenDataChunks = 0u;
        uint32_t combinedStoreOffsets = 0u;
        for (size_t store = 0u; store < result.storeCount; ++store)
        {
            const uint32_t offset = result.stores[store].offset;
            if (offset >= 16384u)
                fail("engine store offset is outside VU1 data");
            if (useStoreMask)
            {
                combinedStoreOffsets |= offset;
                writtenDataChunks |= uint64_t{1} << (offset / dataChunkBytes);
            }
        }
        // Each admitted emitter address starts a 16-byte vector. If an
        // endpoint cannot provide that guarantee, keep the full copy.
        if ((combinedStoreOffsets & 15u) != 0u)
            writtenDataChunks = allDataChunks;

        if (useFinal)
        {
            const auto& summary = finalResult.summary;
            if (summary.faultKind != UINT32_MAX)
            {
                if (summary.faultKind == 0u) fail("executed reserved instruction");
                if (summary.faultKind == 1u) fail("enabled D/T halt requires a separately evidenced endpoint");
                if (summary.faultKind == 2u) fail("ambiguous multiple VI writers in one lower instruction");
                if (summary.faultKind == 3u) reject("executed EFU operation without value-parity evidence");
                fail("invalid final-v1 fault kind");
            }
            if (summary.blocks != result.blockCount || summary.pairs == 0u || summary.pairs > 1000000u)
                fail("invalid final-v1 composition extent");
            writtenVi = summary.writtenVi;
            writtenAcc = summary.writtenAcc;
            lastDelayedReg = summary.lastDelayedReg;
            lastDelayedWrittenBefore = summary.lastDelayedWrittenBefore != 0u;
            lastDelayedPriorCommitted = summary.lastDelayedPriorCommitted != 0u;
            finalPairDelaysBranch = summary.finalPairDelaysBranch != 0u;
            if (summary.hasI)
            {
                float immediate;
                std::memcpy(&immediate, &summary.lastILiteral, 4u);
                expectedI = normalizeOperand(immediate);
            }
        }
        else
        {
        // VU1-only: the decoder reads these eight bytes and the fixed unit.
        // PC selects the slot; no borrowed code, owner or generation is kept.
        struct CachedDecodedPair
        {
            uint64_t words = 0u;
            DecodedInstructionPair decoded{};
            bool valid = false;
        };
        static_assert(std::is_trivially_copyable_v<DecodedInstructionPair>);
        static thread_local std::array<CachedDecodedPair, kMaxDecodedPairs> decodedPairs{};

        for (size_t block = 0u; block < result.blockCount; ++block)
        {
            const uint32_t startPc = result.blockTrace[block] & 0xffffu;
            const uint32_t count = result.blockTrace[block] >> 16u;
            if ((startPc & 7u) != 0u || startPc >= codeSize || count == 0u ||
                pairs + count > 1000000u)
                fail("invalid executed block trace");
            pairs += count;
            for (uint32_t pair = 0u; pair < count; ++pair)
            {
                const uint32_t pc = (startPc + pair * 8u) & 0x3fffu;
                uint64_t words;
                std::memcpy(&words, vuCode + pc, sizeof(words));
                auto &cached = decodedPairs[pc / 8u];
                if (!cached.valid || cached.words != words)
                {
                    cached.decoded = decodeInstructionPair(vuCode, pc);
                    cached.words = words;
                    cached.valid = true;
                }
                const auto &decoded = cached.decoded;
                if (decoded.upperUsage.reserved || (!decoded.iBit && decoded.lowerUsage.reserved))
                    fail("executed reserved instruction");
                if ((decoded.dBit && m_state.dBitEnabled) || (decoded.tBit && m_state.tBitEnabled))
                    fail("enabled D/T halt requires a separately evidenced endpoint");
                writtenAcc |= decoded.upperUsage.accWrite;
                const uint16_t mask = decoded.iBit ? 0u : static_cast<uint16_t>(decoded.lowerUsage.viWrite & ~1u);
                uint8_t reg = 0u;
                for (uint8_t index = 1u; index < 16u; ++index)
                    if (mask & (1u << index))
                    {
                        if (reg != 0u)
                            fail("ambiguous multiple VI writers in one lower instruction");
                        reg = index;
                    }
                finalPairDelaysBranch = reg != 0u && decoded.lowerUsage.delaysNextBranchRead;
                if (finalPairDelaysBranch)
                {
                    lastDelayedReg = reg;
                    lastDelayedWrittenBefore = (writtenVi & (1u << reg)) != 0u;
                    // Every executed pair advances at least one original cycle.
                    // This proves a commit without reconstructing stalls or issue times.
                    lastDelayedPriorCommitted = !lastDelayedWrittenBefore ||
                        issuedPairs - lastViWriterPair[reg] >= lastViWriterLatency[reg];
                }
                writtenVi |= mask;
                if (reg != 0u)
                {
                    lastViWriterPair[reg] = issuedPairs;
                    lastViWriterLatency[reg] = decoded.lowerUsage.viLatency != 0u
                        ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency;
                }
                ++issuedPairs;
                if (decoded.iBit)
                {
                    float immediate;
                    std::memcpy(&immediate, &decoded.lower, 4u);
                    expectedI = normalizeOperand(immediate); // same I assignment as the original run
                }
                else if (shadow::efuWithoutEvidence(decoded.lower))
                    reject("executed EFU operation without value-parity evidence");
            }
        }
        }
        if (result.lastDelayedViRegister != lastDelayedReg)
            fail("engine and original decoder disagree on the last delayed VI writer");
        if (lastDelayedReg != 0u && !lastDelayedWrittenBefore &&
            ((result.lastDelayedViOldValue ^ static_cast<uint32_t>(entry.vi[lastDelayedReg])) & 0xffffu) != 0u)
            reject("engine delayed-VI old value disagrees with its untouched entry value");
        // A prior write is usable only when its commit is statically proved above.
        // A shorter pair distance might contain stalls, but B never guesses them.
        if (finalPairDelaysBranch && lastDelayedWrittenBefore && !lastDelayedPriorCommitted)
            reject("live delayed-VI WAW backup needs timing evidence");

#include "timing_probe.inc"
        if (useFinal)
        {
            ++totals.programs;
            totals.blocks += finalResult.summary.blocks;
            totals.pairs += finalResult.summary.pairs;
            totals.descriptors = std::max(totals.descriptors, finalResult.descriptorsBuilt);
            if (fixtureWitness)
                std::fprintf(stderr, "[vu1-final-v1] blocks=%llu pairs=%llu descriptors=%llu root_pair_walk=0\n",
                    static_cast<unsigned long long>(finalResult.summary.blocks), static_cast<unsigned long long>(finalResult.summary.pairs),
                    static_cast<unsigned long long>(finalResult.descriptorsBuilt));
        }
        reuseReset = freshExecute && useFinal && !usedMulSecondary;
        if (!useFinal) ++totals.oldBPrograms;
        ++research_vu_time_model_b::counters.engineAdmissions;
    }
    catch (const AdmissionRefusal &refusal)
    {
        timeModelBFallback = true;
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
        if (census)
            census->reject();
#endif
        maxCycles = 1000000u; // Same full-program safety bound, never an 8-cycle slice.
        research_vu_time_model_b::recordFallback(*memory, m_state.pc, refusal.reason);
#if !(defined(_WIN32) && defined(_M_X64) && !defined(USE_SSE2NEON))
        if (std::fesetenv(&interpreterFp) != 0)
            fail("cannot restore the interpreter floating-point environment");
#endif
        _mm_setcsr(interpreterMxcsr);
    }
    // No exception from the live install or a PATH1 callback is caught as fallback.
    if (!timeModelBFallback)
    {
        // All acceptance is complete before mutating live architectural state.
        // Completed programs have no live pipeline in B. Ready/Latest/sequence are
        // deliberately reset, not reconstructed from A's discarded cycle schedule.
        std::memcpy(m_state.vf, result.end.vf, sizeof(m_state.vf));
        for (uint32_t reg = 1u; reg < 16u; ++reg)
            m_state.vi[reg] = shadow::expectedVi(entry.vi[reg], result.end.vi[reg], (writtenVi & (1u << reg)) != 0u);
        m_state.vi[0] = 0; // original run() canonicalizes VI0 after every executed pair
        std::memcpy(m_state.acc, result.end.acc, sizeof(m_state.acc));
        std::memcpy(&m_state.q, &result.end.q, 4u);
        std::memcpy(&m_state.p, &result.end.p, 4u);
        std::memcpy(&m_state.i, &expectedI, 4u);
        m_state.r = result.end.r;
        m_state.mac = result.end.mac;
        m_state.clip = result.end.clip;
        m_state.status = result.end.status;
        m_state.pc = result.end.pc;
        m_state.branchTarget = result.branchTargetState == 1u ? result.branchTarget : m_state.branchTarget;
        m_state.branchPending = false;
        m_state.branchDelay = 0u;
        m_state.accOverflow = static_cast<uint8_t>(m_state.accOverflow & ~writtenAcc);
        if (writtenDataChunks == allDataChunks)
        {
            std::memcpy(vuData, result.data, 16384u);
        }
        else
        {
            // The private entry starts as the live buffer. The store trace
            // bounds all later changes, including stores before XGKICK.
            while (writtenDataChunks != 0u)
            {
                const unsigned first = static_cast<unsigned>(std::countr_zero(writtenDataChunks));
                const unsigned count = static_cast<unsigned>(std::countr_one(writtenDataChunks >> first));
                const unsigned offset = first * dataChunkBytes;
                std::memcpy(vuData + offset, result.data + offset, count * dataChunkBytes);
                const unsigned end = first + count;
                if (end == 64u)
                    break;
                writtenDataChunks &= allDataChunks << end;
            }
        }
#if defined(PS2X_VU1_DIRTY_COPY)
        // Record callback writes after the copy, even before the epoch is accepted.
        if (dirtyCopy && returnedEpoch != 0u)
            ps2x::research::vu1::resetVu1WriteMask(memory, vuData);
#endif
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
        if (census)
            census->rememberCommit(vuData);
#endif
        // execute() reset these queues before entering run(). Final works
        // in private storage. No interpreter step has run on this branch.
        if (!reuseReset)
        {
            clearVuResetField(m_flagPipeline);
            clearVuResetField(m_fdiv);
            clearVuResetField(m_efu);
            clearVuResetField(m_storePipeline);
            clearVuResetField(m_vfWritePipeline);
            clearVuResetField(m_viWritePipeline);
            clearVuResetField(m_accWritePipeline);
            resetXgkickMetadata(m_xgkick);
            clearVuResetField(m_vfReady);
            clearVuResetField(m_viReady);
            clearVuResetField(m_accReady);
            clearVuResetField(m_vfLatestWrite);
            clearVuResetField(m_viLatestWrite);
            clearVuResetField(m_accLatestWrite);
        }
        m_nextWriteSequence = 0u;
        m_efuResourceReady = 0u;
        m_workingClip = m_state.clip;
        if (lastDelayedReg != 0u)
        {
            m_viBranchBackupReg = lastDelayedReg;
            m_viBranchBackupValue = shadow::expectedVi(entry.vi[lastDelayedReg],
                static_cast<int32_t>(result.lastDelayedViOldValue), lastDelayedWrittenBefore);
        }
        m_viBranchBackupValid = finalPairDelaysBranch;
        m_pendingHaltD = m_pendingHaltT = false;
        m_stopRequested = m_programEnded = false;
        m_state.ebit = m_state.haltAfterDelaySlot = false;
        m_state.stoppedByD = m_state.stoppedByT = false;
        m_cycle += result.microVuCycles; // B-local VU time only; no EE/IOP/timer advance
#include "timing_probe_install.inc"
        m_state.cycles = m_cycle;
        // Borrowed packet views remain protected until every synchronous callback
        // returns. A recursive B program is refused before another api.run.
#if defined(PS2X_VU1_PATH1_ARENA)
        // Admitted: the packets live in the core-owned ring. Hand each range to the raw queue as an
        // owned item; a packet the runner cannot consume directly takes the copying path. The
        // marker after the last packet releases the start once the worker has consumed it.
        if (!usedMulSecondary && path1ArenaAdmission.commit() == 1)
        {
            for (size_t packet = 0u; packet < result.packetCount; ++packet)
                if (!ps2xGsSubmitPath1Owned(memory, result.packets[packet].bytes, result.packets[packet].size))
                    memory->submitGifPacket(GifPathId::Path1, result.packets[packet].bytes, result.packets[packet].size);
            ps2xGsSubmitPath1ReleaseMark(memory, path1_arena::head());
        }
        else
#endif
        for (size_t packet = 0u; packet < result.packetCount; ++packet)
            memory->submitGifPacket(GifPathId::Path1, result.packets[packet].bytes, result.packets[packet].size);
#if defined(PS2X_VU1_DIRTY_COPY)
        if (dirtyCopy)
            dirtyOwner = {this, memory, vuData, dirtyGeneration, returnedEpoch};
#endif
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
        if (census)
            census->accepted();
#endif
        return StopReason::ProgramEnd;
    }
}
