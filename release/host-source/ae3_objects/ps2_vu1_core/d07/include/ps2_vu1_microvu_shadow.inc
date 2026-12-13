// microVU shadow diagnostic, namespace-scope part (CLAUDE2, 12.11.2026).
// Diagnostic only: the interpreter runs every program unchanged. At each real
// program start (first budgeted run() after execute()/MSCNT) the microVU engine
// (separate DLL, path in ae3_microvu_config.h) runs the same program on private copies, and
// CLAUDE1's value-free timing replay derives all cycles from its executed pair
// order. When the interpreter completes the program, every predicted field is
// compared with the real one. Between two run() calls of one program, any change
// of VU data counts as an external write (e.g. VIF1 UNPACK while VU1 runs).
// Output: stderr lines "[vu-shadow] ..." at selected start counts and at exit.
#include "ae3_microvu_api.h"
#include "ae3_module_path.h"
#define AE3_MUL_SECONDARY_DLL_NAME L"ae3_microvu_exact_c20_madd.dll"
#define AE3_MUL_SECONDARY_DLL_PATH ae3::modulePathText(AE3_MUL_SECONDARY_DLL_NAME)
#define AE3_MUL_SECONDARY_DLL_WPATH ae3::modulePathW(AE3_MUL_SECONDARY_DLL_NAME)
#define AE3_MUL_SECONDARY_DLL_BYTES 441344u
#define AE3_MUL_SECONDARY_DLL_SHA256 "4483007dc6b2bcd8181e14884f90852813a5d33fc9fdd3385922f0d8f1e2b3d7"
#define AE3_MUL_SECONDARY_CODE_SHA256 "f1c7d936a0e69baa1b95ffea40412163cfa7a3c12c009165a24bd48223b4744d"
#include "mul_secondary.inc"
#include "ps2_vu1_timing_replay.h"
#include "ps2_vu1_timing_replay_cache.h"
#include <array>
#include <chrono>
#include <vector>
#include <span>
#include <memory>
#include <unordered_map>

// 1 (default): research build with counters, host timers, stderr reports and the end-of-
// program field comparison. 0: production adapter; only those mechanical parts are left
// out, every acceptance check and every fail-loud path stays.
#ifndef AE3_MICROVU_DIAGNOSTICS
#define AE3_MICROVU_DIAGNOSTICS 1
#endif
#if !AE3_MICROVU_DIAGNOSTICS && !AE3_MICROVU_ADAPTER_BUILD
#error "AE3_MICROVU_DIAGNOSTICS 0 needs AE3_MICROVU_ADAPTER_BUILD 1 (a diagnostic build only reports)"
#endif
#if AE3_MICROVU_DIAGNOSTICS
#define AE3_MICROVU_COUNT(statement) statement
#else
#define AE3_MICROVU_COUNT(statement) ((void)0)
#endif

// Passive VU1-data read hook, defined in ps2_memory.cpp (no public-header change).
namespace ps2x::research
{
    extern void (*vu1DataReadHook)(uint32_t source, uint32_t offset, uint32_t bytes);
    extern const PS2Memory *vu1DataReadOwner;
}

namespace ps2x::research::vu1::shadow
{
    enum Field : uint32_t
    {
        FieldEndCycle, FieldPacketCount, FieldPacketCycle, FieldPacketBytes, FieldVf, FieldVi, FieldAcc,
        FieldQ, FieldP, FieldI, FieldR, FieldMac, FieldClip, FieldStatus, FieldPc, FieldData, FieldBackup,
        FieldSequence, FieldReady, FieldLatest, FieldEfuResource, FieldBranchTarget, FieldAccOverflow,
        FieldWorkingClip, FieldCount
    };
#if AE3_MICROVU_DIAGNOSTICS
    inline const char *const fieldNames[FieldCount] = {
        "end_cycle", "packet_count", "packet_cycle", "packet_bytes", "vf", "vi", "acc", "q", "p", "i", "r",
        "mac", "clip", "status", "pc", "data", "branch_backup", "next_write_sequence", "ready", "latest_write",
        "efu_resource", "branch_target", "acc_overflow", "working_clip"};
#endif

    struct Prediction
    {
        uint32_t startPc = 0;
        uint64_t startCycle = 0;
        Ae3MicroVuState end{};
#if AE3_MICROVU_DIAGNOSTICS
        std::vector<uint8_t> data;
        std::vector<std::vector<uint8_t>> packets;
#else
        // Engine-owned bytes stay valid until the next api.run. Every such
        // call first retires this lease; PATH1 keeps its separate private image.
        std::span<const uint8_t> data;
        std::vector<std::span<const uint8_t>> packets;
#endif
        std::vector<uint64_t> submitCycles;
        ps2x::vu1::timing::State timing;
        uint64_t endCycle = 0;
        uint64_t pipelineEndCycle = 0; // last original non-PATH1 commit, from timing replay
        bool backupValid = false;
        uint32_t backupReg = 0, backupValue = 0;
        uint32_t branchTarget = 0;
        uint8_t accOverflow = 0;
        // Adapter replay: XGKICK issue cycle and raw qword operand of every packet,
        // and the 32-bit VI values at the start (unchanged registers keep them).
        std::vector<uint64_t> kickIssueCycles;
        std::vector<uint32_t> kickQwords;
        int32_t startVi[16]{};
        uint16_t viWrittenMask = 0u; // VI writers in the executed pair trace; excludes VI0/I-bit lower.
        // The last delayed VI writer found its register still at the start value (no earlier
        // write in this program): the interpreter backs up that full 32-bit value.
        bool backupFromStart = false;
        bool backupWritten = false; // the program executed a delayed VI writer
        int32_t startBackupValue = 0;
        // Executed pair order: issue cycle = issueBase + issueOffsets[i], pc = pairPcs[i]. Both
        // arrays belong to an immutable TimingPlan that issueOwner keeps alive (a cache clear()
        // never frees them). The replay keeps state.pc moving as the interpreter would (pc of
        // the next pair once a pair has issued).
        uint64_t issueBase = 0;
        const uint32_t *issueOffsets = nullptr;
        const uint16_t *pairPcs = nullptr;
        size_t pairCount = 0;
        std::shared_ptr<const void> issueOwner;
        // Prefix fences name executed pair indices, not delayed issue cycles.
        std::vector<uint64_t> prefixBarrierPairs;
        uint64_t prefixTerminalPair = ~uint64_t(0); // E stays fenced after issue
    };

    struct Counters
    {
        uint64_t starts = 0, busyAtStart = 0, unavailable = 0, refused = 0, notEnded = 0, kickMismatch = 0,
                 branchUndecided = 0, overflow = 0, haltBits = 0, replayIncomplete = 0, storeWindow = 0,
                 tracked = 0, abandoned = 0, externalWrite = 0, equal = 0, mismatch = 0, pairs = 0,
                 continuedRuns = 0, // run() calls of a tracked program after its first one
                 deferred = 0,      // predictions redone: data changed before the first cycle
                 backupInFlight = 0, // last delayed VI writer issued while an earlier write to its register was pending
                 backupMismatch = 0, // register unwritten before the writer, but the engine old word differs
                 efuUnproven = 0,    // executed EFU operation without bit-equal evidence
                 eeDataReadsInFlight = 0,   // EE loads of VU1 data while a tracked program is in flight
                 dumpDataReadsInFlight = 0; // raw research dumps of VU1 data while a tracked program is in flight
        // Host time per phase in ns (engine, timing replay, store window check, prediction copy, replay loop).
        double nsEngine = 0, nsReplay = 0, nsStores = 0, nsPredict = 0, nsPlay = 0;
        std::array<uint64_t, FieldCount> field{};
    };

    // Only the VU1 owner thread touches these.
    inline const void *pendingOwner = nullptr;  // set by execute()/MSCNT
    inline const void *trackingOwner = nullptr; // program in flight with a prediction
    inline Prediction prediction;
    inline std::vector<uint8_t> exitCopy;        // VU data at the end of the previous run() call
    inline bool externalWrite = false;
#if AE3_MICROVU_DIAGNOSTICS
    inline std::vector<std::vector<uint8_t>> actualPackets;
    inline std::vector<uint64_t> actualCycles;
#endif
    inline Counters counters;
#if AE3_MICROVU_DIAGNOSTICS
    inline std::vector<std::string> details;
#endif
    // CLAUDE1's exact result cache for the timing replay (clean starts only, full key check).
    inline ps2x::vu1::timing::ReplayCache replayCache;

    // Test evidence only (plain scalars, ODR-safe extern access like replayedPrograms):
    // plan uses, plan stores and code-identity rebinds of the timing plan cache.
    inline uint64_t timingPlanHits = 0, timingPlanStores = 0, timingPlanRebinds = 0;

    // CLAUDE1 prototype: key-fixed results of start.inc's per-pair onIssue pass. Valid
    // only for clean starts (ReplayCache::cleanStart) with a complete replay; then the
    // issue cycles are start + offset exactly as the replay cache applies them, and
    // every field below is a function of the executed pairs and code words alone.
    // Entry-dependent facts (D/T enable bits, I without a writer, VI register values)
    // are deliberately absent and evaluated per start.
    struct TimingPlan
    {
        std::vector<uint32_t> issueOffsets;   // issue cycle - start cycle, executed order
        std::vector<uint16_t> pairPcs;        // executed pair pcs; a function of the runs in the key
        // End-state change of the cached replay (clean starts only); nullptr keeps the replay() path.
        std::shared_ptr<const ps2x::vu1::timing::ReplayCache::Delta> delta;
        std::vector<uint64_t> prefixBarrierPairs;
        uint64_t prefixTerminalPair = ~uint64_t(0);
        uint8_t accLanes = 0u;
        uint16_t viWrittenMask = 0u;
        uint8_t lastDelayedViReg = 0u;
        bool lastDelayedWrittenBefore = false;
        bool lastDelayedInFlight = false;     // relative cycles of one trace: shift-invariant
        bool sawDBit = false;
        bool sawTBit = false;
        bool hasIWrite = false;
        float lastI = 0.0f;                   // normalized like the original I write
        bool efuUnproven = false;
    };

    // Same key as ReplayCache (runs, kick bytes, code generation, code size). Lookups use
    // a borrowed view; stored plans are immutable and shared, so clear() never frees a
    // plan a prediction still holds.
    class TimingPlanCache
    {
    public:
        struct View
        {
            const ps2x::vu1::timing::Run *runs;
            size_t runCount;
            const uint32_t *kickBytes;
            size_t kickCount;
            uint64_t codeGeneration;
            uint32_t codeSize;
        };

        explicit TimingPlanCache(size_t capacity = 256u) : m_capacity(capacity) {}

        // Plans hold facts read from the code words (fences, I literals, EFU, D/T bits).
        // The key has no code identity, so the cache is bound to one code buffer, its
        // owning memory and its generation; any change drops every stored plan (plans a
        // prediction still holds stay valid through their shared_ptr). Assumption: for a
        // given (buffer, memory) pair the generation changes on every code write, the same
        // contract as start.inc's stampCode cache and the ReplayCache key.
        void bindCode(const void *code, const void *memoryOwner, uint64_t generation)
        {
            if (code == m_code && memoryOwner == m_memory && generation == m_generation)
                return;
            m_plans.clear();
            m_code = code;
            m_memory = memoryOwner;
            m_generation = generation;
            ++timingPlanRebinds;
        }

        std::shared_ptr<const TimingPlan> find(const View &view) const
        {
            const auto it = m_plans.find(view);
            return it == m_plans.end() ? nullptr : it->second;
        }

        void store(const View &view, std::shared_ptr<const TimingPlan> plan)
        {
            if (m_plans.size() >= m_capacity)
                m_plans.clear();
            Key key{std::vector<ps2x::vu1::timing::Run>(view.runs, view.runs + view.runCount),
                    std::vector<uint32_t>(view.kickBytes, view.kickBytes + view.kickCount),
                    view.codeGeneration, view.codeSize};
            m_plans.insert_or_assign(std::move(key), std::move(plan));
        }

    private:
        struct Key
        {
            std::vector<ps2x::vu1::timing::Run> runs;
            std::vector<uint32_t> kickBytes;
            uint64_t codeGeneration = 0;
            uint32_t codeSize = 0;
        };
        static View view(const Key &key)
        {
            return View{key.runs.data(), key.runs.size(), key.kickBytes.data(), key.kickBytes.size(),
                        key.codeGeneration, key.codeSize};
        }
        static bool same(const View &a, const View &b)
        {
            if (a.codeGeneration != b.codeGeneration || a.codeSize != b.codeSize ||
                a.runCount != b.runCount || a.kickCount != b.kickCount)
                return false;
            for (size_t i = 0; i < a.runCount; ++i)
                if (a.runs[i].pc != b.runs[i].pc || a.runs[i].pairs != b.runs[i].pairs)
                    return false;
            return a.kickCount == 0u ||
                   std::memcmp(a.kickBytes, b.kickBytes, a.kickCount * sizeof(uint32_t)) == 0;
        }
        struct Hash
        {
            using is_transparent = void;
            static uint64_t mix(uint64_t hash, uint64_t value)
            {
                return hash ^ (value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2));
            }
            size_t operator()(const View &v) const
            {
                uint64_t value = mix(mix(mix(0, v.codeGeneration), v.codeSize), v.runCount);
                for (size_t i = 0; i < v.runCount; ++i)
                    value = mix(value, (uint64_t(v.runs[i].pc) << 16) | v.runs[i].pairs);
                value = mix(value, v.kickCount);
                for (size_t i = 0; i < v.kickCount; ++i)
                    value = mix(value, v.kickBytes[i]);
                return static_cast<size_t>(value);
            }
            size_t operator()(const Key &k) const { return (*this)(view(k)); }
        };
        struct Equal
        {
            using is_transparent = void;
            bool operator()(const Key &a, const Key &b) const { return same(view(a), view(b)); }
            bool operator()(const Key &a, const View &b) const { return same(view(a), b); }
            bool operator()(const View &a, const Key &b) const { return same(a, view(b)); }
        };
        size_t m_capacity;
        const void *m_code = nullptr;
        const void *m_memory = nullptr;
        uint64_t m_generation = ~0ull;
        std::unordered_map<Key, std::shared_ptr<const TimingPlan>, Hash, Equal> m_plans;
    };
    inline TimingPlanCache planCache;

    // Adapter (AE3_MICROVU_ADAPTER_BUILD 1): instead of interpreting a tracked program,
    // run() only advances cycles, issues each PATH1 packet at its replayed issue
    // cycle from a private image, and installs the predicted end state at the
    // replayed completion cycle. With AE3_MICROVU_ADAPTER_BUILD 0 this file is diagnostic only.
    inline const void *playingOwner = nullptr;
    inline bool replayAdvanced = false; // cancellation cannot reconstruct partial registers
    inline size_t nextKick = 0;
    inline size_t nextPair = 0;
    inline uint64_t replayedPrograms = 0;
    alignas(16) inline uint8_t path1Image[16384]{};
    // The only production api.run caller and all VU callbacks use one owner
    // thread. A non-null owner may retire only its own prediction/pending start.
    // nullptr is reserved for the global engine gateway before a new api.run.
    inline void retirePrediction(const void *owner = nullptr)
    {
        const bool ownsPrediction = !owner || trackingOwner == owner || playingOwner == owner;
        if (!owner || pendingOwner == owner)
            pendingOwner = nullptr;
        if (!ownsPrediction)
            return;
        trackingOwner = nullptr;
        playingOwner = nullptr;
        replayAdvanced = false;
#if AE3_MICROVU_DIAGNOSTICS
        prediction.data.clear();
#else
        prediction.data = {};
#endif
        prediction.packets.clear();
    }

    inline void cancelPrediction(const void *owner, const char *operation)
    {
        // After progress the live registers still hold the start image. Do not
        // pretend a hardware cancel can continue from that incomplete state.
        if (playingOwner && (!owner || playingOwner == owner) && replayAdvanced)
            throw ps2x::iop::research::UnimplementedService(
                std::string("microVU adapter: cannot ") + operation +
                " while a replayed program has advanced (partial state not materialized)");
        retirePrediction(owner);
    }

    inline bool adapterEnabled()
    {
        return AE3_MICROVU_ADAPTER_BUILD != 0;
    }
    // A vu1.obs observation (checkpoint) while a tracked program is in flight. Diagnostic:
    // counted. Adapter: registers and VU data still show the start state -> the observation
    // is refused before anything is written (strict stop, not a warning).
    inline uint64_t observedInFlight = 0, observedWhilePlaying = 0;
    inline void noteObservation(const void *owner)
    {
        if (trackingOwner != owner)
            return;
        ++observedInFlight;
        if (playingOwner == owner)
        {
            ++observedWhilePlaying;
            throw ps2x::iop::research::UnimplementedService(
                "microVU adapter: vu1.obs observation while a replayed program is in flight (start state only)");
        }
    }

    // Reads of VU1 DATA from outside the VU1, reported by PS2Memory (EE loads of every width,
    // source 0) or by the raw research dump (source 1) BEFORE the bytes are read. VU1 code is
    // not observed: a replay never changes it. Diagnostic shadow: counted only. Adapter: the
    // replayed program still holds the start data, so the read is refused loudly with
    // UnimplementedService (a std::exception would become a guest AddressError or zero).
    inline void onVu1DataRead(uint32_t source, uint32_t offset, uint32_t bytes)
    {
        if (trackingOwner == nullptr)
            return;
        if (source == 1u)
            AE3_MICROVU_COUNT(++counters.dumpDataReadsInFlight);
        else
            AE3_MICROVU_COUNT(++counters.eeDataReadsInFlight);
        if (playingOwner == nullptr)
            return;
        std::ostringstream message;
        message << "microVU adapter: " << (source == 1u ? "research dump" : "EE load") << " of VU1 data offset=0x"
                << std::hex << offset << std::dec << " bytes=" << bytes << " while a replayed program is in flight";
        throw ps2x::iop::research::UnimplementedService(message.str());
    }

    // Full 32-bit VI value the interpreter holds after the program: unchanged registers
    // keep their start value, written ones hold a sign-extended 16-bit value (every VI
    // writer of the interpreter stores int16 in int32). A same-value write still
    // canonicalizes the high bits. Unexpected changes to an unwritten VI remain
    // visible as a mismatch rather than being replaced by its start value.
    inline int32_t expectedVi(int32_t start, int32_t end16, bool written)
    {
        const uint32_t value = static_cast<uint32_t>(end16) & 0xffffu;
        return !written && value == (static_cast<uint32_t>(start) & 0xffffu) ? start
                                                                   : static_cast<int32_t>(static_cast<int16_t>(value));
    }
    // recordViWriteForBranch keeps the register's full int32 value before the delayed write.
    // Unwritten before -> the start value (possibly non-canonical high bits), only if the
    // engine's 16-bit old value agrees; written before -> canonical int16.
    inline int32_t expectedBackupValue(const Prediction &p)
    {
        if (!p.backupWritten)
            return p.startBackupValue;
        const uint32_t old16 = p.backupValue & 0xffffu;
        if (p.backupFromStart && p.backupReg < 16u &&
            old16 == (static_cast<uint32_t>(p.startVi[p.backupReg]) & 0xffffu))
            return p.startVi[p.backupReg];
        return static_cast<int32_t>(static_cast<int16_t>(old16));
    }

    // Lower EFU operations (field encoding: special code = bits 1..0 | bits 10..6 << 2) whose
    // engine result is not yet shown bit-equal to the reference: ESADD, ERSADD, ELENG, EATANxy,
    // EATANxz, ESUM, ESIN, EATAN, EEXP. Evidenced: ERLENG 0x73, ESQRT 0x78, ERSQRT 0x79,
    // ERCPR 0x7a, WAITP 0x7b. 0x77/0x7f are reserved (the interpreter stops on them).
    inline bool efuWithoutEvidence(uint32_t lower)
    {
        if ((lower >> 25) != 0x40u || (lower & 0x3cu) != 0x3cu)
            return false;
        const uint32_t code = (lower & 3u) | ((lower >> 4) & 0x7cu);
        return code >= 0x70u && code <= 0x7eu && code != 0x73u && code != 0x77u && (code < 0x78u || code > 0x7bu);
    }

    // Source of PATH1 reads: the packet image while a replayed program kicks.
    inline const uint8_t *path1Source(const void *owner, const uint8_t *vuData)
    {
        return playingOwner == owner ? path1Image : vuData;
    }

#if AE3_MICROVU_DIAGNOSTICS
    inline void print(const char *when)
    {
        const Counters &c = counters;
        std::fprintf(stderr,
                     "[vu-shadow] %s starts=%llu tracked=%llu equal=%llu mismatch=%llu external_write=%llu "
                     "abandoned=%llu busy_at_start=%llu unavailable=%llu refused=%llu not_ended=%llu "
                     "kick_mismatch=%llu branch_undecided=%llu overflow=%llu halt_bits=%llu replay_incomplete=%llu "
                     "store_window=%llu pairs=%llu adapter=%d replayed=%llu observed_in_flight=%llu "
                     "observed_while_playing=%llu",
                     when, (unsigned long long)c.starts, (unsigned long long)c.tracked, (unsigned long long)c.equal,
                     (unsigned long long)c.mismatch, (unsigned long long)c.externalWrite,
                     (unsigned long long)c.abandoned, (unsigned long long)c.busyAtStart,
                     (unsigned long long)c.unavailable, (unsigned long long)c.refused, (unsigned long long)c.notEnded,
                     (unsigned long long)c.kickMismatch, (unsigned long long)c.branchUndecided,
                     (unsigned long long)c.overflow, (unsigned long long)c.haltBits,
                     (unsigned long long)c.replayIncomplete, (unsigned long long)c.storeWindow,
                     (unsigned long long)c.pairs, adapterEnabled() ? 1 : 0, (unsigned long long)replayedPrograms,
                     (unsigned long long)observedInFlight, (unsigned long long)observedWhilePlaying);
        std::fprintf(stderr, " ns.engine=%.0f ns.replay=%.0f ns.stores=%.0f ns.predict=%.0f ns.play=%.0f"
                     " replay_cache.hits=%llu replay_cache.misses=%llu replay_cache.bypasses=%llu continued_runs=%llu"
                     " deferred=%llu",
                     c.nsEngine, c.nsReplay, c.nsStores, c.nsPredict, c.nsPlay,
                     (unsigned long long)replayCache.hits(), (unsigned long long)replayCache.misses(),
                     (unsigned long long)replayCache.bypasses(), (unsigned long long)c.continuedRuns,
                     (unsigned long long)c.deferred);
        std::fprintf(stderr, " backup_in_flight=%llu backup_mismatch=%llu efu_unproven=%llu",
                     (unsigned long long)c.backupInFlight, (unsigned long long)c.backupMismatch,
                     (unsigned long long)c.efuUnproven);
        std::fprintf(stderr, " ee_vu1_data_reads_in_flight=%llu dump_vu1_data_reads_in_flight=%llu",
                     (unsigned long long)c.eeDataReadsInFlight, (unsigned long long)c.dumpDataReadsInFlight);
        for (uint32_t field = 0; field < FieldCount; ++field)
            if (c.field[field])
                std::fprintf(stderr, " field.%s=%llu", fieldNames[field], (unsigned long long)c.field[field]);
        std::fputc('\n', stderr);
        for (const std::string &detail : details)
            std::fprintf(stderr, "[vu-shadow-detail] %s\n", detail.c_str());
        std::fflush(stderr);
    }

    struct Reporter
    {
        ~Reporter() { print("exit"); }
    };
    // Function-local static: an unreferenced inline variable's initializer may be
    // discarded by the linker (/OPT:REF), and then nothing prints at exit.
    inline void ensureReporter()
    {
        static Reporter reporter;
    }
#endif
}
