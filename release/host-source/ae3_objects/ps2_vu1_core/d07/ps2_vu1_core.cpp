// Combined private diagnostic: explicitly activate Region13 coverage.
#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <type_traits>
#include <stdexcept>
#include <cfenv>
#include <map>
#include <tuple>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <optional>
#include <ps2_log.h>
#include "ps2x/iop/research_failure.h"
#include "ps2x/research_observation.h"
#include <sstream>
#include <string>
#include <string_view>
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
#include "ps2_vu1_dirty_input_census.h"
#endif
#if defined(PS2X_VU1_DIRTY_COPY)
#include "vu1_dirty_write_mask.h"
#endif


// Separate user-authorized time-model experiment. A is the default.
bool ps2xVu1TimeModelBEnabled()
{
    static const bool enabled = [] {
        const char *value = std::getenv("PS2X_RESEARCH_VU1_TIME_MODEL_B");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

namespace research_vu_time_model_b
{
#if defined(PS2X_VU1_DIRTY_COPY)
    struct DirtyCopyOwner
    {
        const VU1Interpreter* interpreter = nullptr;
        const PS2Memory* memory = nullptr;
        const uint8_t* data = nullptr;
        uint64_t generation = 0u;
        uint64_t epoch = 0u;
    };
    thread_local DirtyCopyOwner dirtyCopyOwner;

    bool dirtyCopyEnabled()
    {
        static const bool enabled = [] {
            const char* value = std::getenv("PS2X_RESEARCH_VU1_DIRTY_COPY");
            if (!value || std::strcmp(value, "1") != 0)
                return false;
            std::fprintf(stderr, "[vu1-dirty-copy:selection] requested=1 endpoint=final-dirty-v1\n");
            return true;
        }();
        return enabled;
    }
#endif
#if defined(PS2X_VU1_DIRTY_INPUT_CENSUS)
    struct ReportDirtyInputCensus : DirtyInputCensus
    {
        ~ReportDirtyInputCensus()
        {
            const auto &t = totals();
            if (t.starts == 0u)
                return;
            const auto count = [](uint64_t n) { return static_cast<unsigned long long>(n); };
            std::fprintf(stderr,
                "[vu1-dirty-input] block_bytes=256 blocks=64 period=127 starts=%llu accepted=%llu "
                "engine_refusals=%llu caller_refusals=%llu unfinished=%llu old_b_retries=%llu "
                "owner_changes=%llu generation_changes=%llu sampled=%llu "
                "skipped_owner=%llu skipped_generation=%llu skipped_no_commit=%llu "
                "missing_pairs=%llu missing_blocks=%llu\n",
                count(t.starts), count(t.accepted), count(t.engineRefusals), count(t.callerRefusals),
                count(t.starts - t.accepted - t.engineRefusals - t.callerRefusals), count(t.oldBRetries),
                count(t.ownerChanges), count(t.generationChanges), count(t.sampled),
                count(t.skippedOwner), count(t.skippedGeneration), count(t.skippedNoCommit),
                count(t.missingPairs), count(t.missingBlocks));
            for (size_t i = 0; i < t.chunks.size(); ++i)
                if (t.chunks[i] != 0u || t.runs[i] != 0u || t.markedChunks[i] != 0u || t.markedRuns[i] != 0u)
                    std::fprintf(stderr, "[vu1-dirty-input:bucket] n=%zu chunks=%llu runs=%llu "
                        "marked_chunks=%llu marked_runs=%llu\n",
                        i, count(t.chunks[i]), count(t.runs[i]), count(t.markedChunks[i]), count(t.markedRuns[i]));
        }
    };

    DirtyInputCensus *dirtyInputCensus()
    {
        static const bool enabled = [] {
            const char *value = std::getenv("PS2X_RESEARCH_VU1_DIRTY_INPUT_CENSUS");
            return value && std::strcmp(value, "1") == 0;
        }();
        if (!enabled)
            return nullptr;
        thread_local ReportDirtyInputCensus census;
        return &census;
    }
#endif
    thread_local const void *activeOwner = nullptr;
    struct ProgramLease
    {
        explicit ProgramLease(const void *owner) { activeOwner = owner; }
        ~ProgramLease() { activeOwner = nullptr; }
    };

    struct FallbackBucket
    {
        uint64_t count = 0u;
        uint64_t firstGeneration = 0u;
        uint64_t lastGeneration = 0u;
    };
    using FallbackKey = std::tuple<std::string, uint64_t, uint32_t>;
    struct FallbackCounters
    {
        uint64_t programs = 0u;
        uint64_t engineAdmissions = 0u;
        uint64_t fallbackAttempts = 0u;
        uint64_t fallbackCompleted = 0u;
        std::map<std::string, uint64_t> reasons;
        std::map<FallbackKey, FallbackBucket> signatures;
        ~FallbackCounters()
        {
            if (programs == 0u)
                return;
            std::fprintf(stderr,
                "[vu1-time-model-b] programs=%llu engine_admissions=%llu fallback_attempts=%llu fallback_completed=%llu unique_signatures=%llu\n",
                static_cast<unsigned long long>(programs), static_cast<unsigned long long>(engineAdmissions),
                static_cast<unsigned long long>(fallbackAttempts), static_cast<unsigned long long>(fallbackCompleted),
                static_cast<unsigned long long>(signatures.size()));
            for (const auto &[reason, count] : reasons)
                std::fprintf(stderr, "[vu1-time-model-b:reason] reason=%s count=%llu denominator_programs=%llu\n",
                    reason.c_str(), static_cast<unsigned long long>(count), static_cast<unsigned long long>(programs));
            for (const auto &[key, bucket] : signatures)
                std::fprintf(stderr,
                    "[vu1-time-model-b:signature] reason=%s pc=%04x code_fnv64=%016llx count=%llu denominator_programs=%llu first_generation=%llu last_generation=%llu\n",
                    std::get<0>(key).c_str(), std::get<2>(key), static_cast<unsigned long long>(std::get<1>(key)),
                    static_cast<unsigned long long>(bucket.count), static_cast<unsigned long long>(programs),
                    static_cast<unsigned long long>(bucket.firstGeneration), static_cast<unsigned long long>(bucket.lastGeneration));
        }
    };
    thread_local FallbackCounters counters;

    void recordFallback(const PS2Memory &memory, uint32_t pc, const char *reason)
    {
        struct FallbackFingerprint
        {
            const PS2Memory *owner = nullptr;
            const uint8_t *code = nullptr;
            uint64_t generation = 0u;
            uint64_t signature = 0u;
            std::array<uint8_t, PS2_VU1_CODE_SIZE> bytes{};
        };
        static thread_local FallbackFingerprint fingerprint;
        const uint8_t *code = memory.getVU1Code();
        const uint64_t generation = memory.getVU1CodeGeneration();
        // Verify bytes even on a matching owner and generation. A raw writer
        // can bypass the counter, and a later owner can reuse both addresses.
        if (fingerprint.owner != &memory || fingerprint.code != code ||
            fingerprint.generation != generation ||
            std::memcmp(fingerprint.bytes.data(), code, fingerprint.bytes.size()) != 0)
        {
            std::memcpy(fingerprint.bytes.data(), code, fingerprint.bytes.size());
            uint64_t signature = UINT64_C(14695981039346656037);
            for (uint8_t byte : fingerprint.bytes)
            {
                signature ^= byte;
                signature *= UINT64_C(1099511628211);
            }
            fingerprint.owner = &memory;
            fingerprint.code = code;
            fingerprint.generation = generation;
            fingerprint.signature = signature;
        }
        const uint64_t signature = fingerprint.signature;
        auto [position, inserted] = counters.signatures.try_emplace(FallbackKey{reason, signature, pc});
        auto &bucket = position->second;
        if (inserted)
            bucket.firstGeneration = generation;
        bucket.lastGeneration = generation;
        ++bucket.count;
        ++counters.reasons[reason];
        ++counters.fallbackAttempts;
        if (inserted)
            std::fprintf(stderr,
                "[vu1-time-model-b:fallback] pc=%04x code_fnv64=%016llx generation=%llu reason=%s fallback_index=%llu programs=%llu\n",
                pc, static_cast<unsigned long long>(signature), static_cast<unsigned long long>(generation), reason,
                static_cast<unsigned long long>(counters.fallbackAttempts), static_cast<unsigned long long>(counters.programs));
    }
}

// The scheduler is the only production caller. Its scoped prefix cannot
// complete a program or make an externally visible VU/VIF/PATH1 transition.
namespace research_vu_idle_prefix
{
    thread_local const VU1Interpreter *owner = nullptr;
}

uint32_t ps2xVu1RunIdlePrefix(VU1Interpreter &owner, uint8_t *code, uint32_t codeSize,
                            uint8_t *data, uint32_t dataSize, GS &gs, PS2Memory *memory,
                            uint32_t budget)
{
    const auto &state = owner.state();
    // E-bit alone is decided by the core: a running delay pair stays fenced
    // there; only an already ended program may drain pure PATH1 data ticks.
    if (budget == 0u || research_vu_idle_prefix::owner ||
        state.haltAfterDelaySlot || state.stoppedByD || state.stoppedByT ||
        state.cycles > UINT64_MAX - budget || !code || !data ||
        codeSize != 16384u || dataSize != 16384u)
        return 0u;
    const auto overlap = [](uintptr_t a, size_t as, uintptr_t b, size_t bs)
    { return a <= b ? b - a < as : a - b < bs; };
    const uintptr_t codeAddress = reinterpret_cast<uintptr_t>(code);
    const uintptr_t dataAddress = reinterpret_cast<uintptr_t>(data);
    const uintptr_t ownerAddress = reinterpret_cast<uintptr_t>(&owner);
    if (overlap(codeAddress, codeSize, dataAddress, dataSize) ||
        overlap(codeAddress, codeSize, ownerAddress, sizeof(owner)) ||
        overlap(dataAddress, dataSize, ownerAddress, sizeof(owner)))
        return 0u;
    struct Scope
    {
        explicit Scope(const VU1Interpreter *value) { research_vu_idle_prefix::owner = value; }
        ~Scope() { research_vu_idle_prefix::owner = nullptr; }
    } scope(&owner);
    const uint64_t before = state.cycles;
    const auto reason = owner.resume(code, codeSize, data, dataSize, gs, memory,
                                     state.top, state.itop, budget);
    const uint64_t consumed = state.cycles - before;
    if (reason != VU1Interpreter::StopReason::BudgetExhausted || consumed > budget)
        throw std::logic_error("VU idle prefix crossed its execution boundary");
    return static_cast<uint32_t>(consumed);
}

// Private query data produced by the real decoder/core, never an EE ABI field.
namespace research_vu_idle_boundary
{
    bool enabled() noexcept
    {
        static const bool value = [] {
            const char *text = std::getenv("PS2X_RESEARCH_VU1_IDLE_BATCH");
            return text && std::strcmp(text, "1") == 0;
        }();
        return value;
    }

    struct Node
    {
        bool boundary = false;
        bool branch = false;
        uint16_t target = 0u;
    };

    struct Cache
    {
        static constexpr uint16_t none = UINT16_MAX;
        const VU1Interpreter *owner = nullptr;
        const uint8_t *code = nullptr;
        const PS2Memory *memory = nullptr;
        uint64_t generation = 0u;
        uint32_t publishedPc = 0u;
        uint64_t publishedCycle = 0u;
        uint64_t safeSpan = 0u;
        std::array<uint16_t, 2048> distance{};

        bool matches(const VU1Interpreter *o, const uint8_t *c, const PS2Memory *m, uint64_t g) const noexcept
        {
            return owner == o && code == c && memory == m && generation == g;
        }

        template<class Describe>
        void build(const VU1Interpreter *o, const uint8_t *c, const PS2Memory *m, uint64_t g, Describe describe)
        {
            owner = o; code = c; memory = m; generation = g; safeSpan = 0u;
            distance.fill(none);
            std::array<uint16_t, 2048> heads{}, queue{};
            std::array<uint16_t, 4096> origins{}, next{};
            heads.fill(none);
            uint16_t edges = 0u, tail = 0u;
            const auto edge = [&](uint16_t from, uint16_t to)
            {
                origins[edges] = from;
                next[edges] = heads[to];
                heads[to] = edges++;
            };
            for (uint16_t index = 0u; index < 2048u; ++index)
            {
                const Node node = describe(index);
                if (node.boundary)
                {
                    distance[index] = 0u;
                    queue[tail++] = index;
                    continue;
                }
                // Extra sequential and immediate-target edges intentionally
                // underestimate real branch-delay paths, including taken B/BAL.
                edge(index, static_cast<uint16_t>((index + 1u) & 2047u));
                if (node.branch) edge(index, node.target);
            }
            for (uint16_t first = 0u; first < tail; ++first)
            {
                const uint16_t target = queue[first];
                for (uint16_t link = heads[target]; link != none; link = next[link])
                {
                    const uint16_t origin = origins[link];
                    if (distance[origin] == none)
                    {
                        distance[origin] = static_cast<uint16_t>(distance[target] + 1u);
                        queue[tail++] = origin;
                    }
                }
            }
        }
    };
    thread_local Cache cache;
}

uint64_t ps2xVu1IdleCyclesUntilBoundary(const VU1Interpreter &owner, const uint8_t *code,
                                      uint32_t codeSize, const PS2Memory *memory) noexcept
{
    const auto &cache = research_vu_idle_boundary::cache;
    const auto &state = owner.state();
    if (!research_vu_idle_boundary::enabled() || !memory || codeSize != 16384u ||
        code != memory->getVU1Code() ||
        !cache.matches(&owner, code, memory, memory->getVU1CodeGeneration()) ||
        state.pc != cache.publishedPc || state.cycles != cache.publishedCycle ||
        state.branchPending || state.ebit || state.haltAfterDelaySlot ||
        state.stoppedByD || state.stoppedByT)
        return 0u;
    return cache.safeSpan;
}

#if defined(PS2X_RESEARCH_VU1_BLOCK_NATIVE_TEST)
namespace {
std::atomic<uint64_t> researchPrefixAccepted{0},researchPrefixPairs{0};
std::array<std::atomic<uint64_t>,14> researchPrefixLengths{};
std::atomic<bool> researchPrefixOverflow{false};
void researchPrefixAdd(std::atomic<uint64_t>&counter,uint64_t count){if(counter.fetch_add(count,std::memory_order_relaxed)>UINT64_MAX-count)researchPrefixOverflow.store(true,std::memory_order_relaxed);}
}
extern "C" uint64_t ps2xResearchVu1BlockAccepted(){return researchPrefixAccepted.load(std::memory_order_relaxed);}
extern "C" uint64_t ps2xResearchVu1BlockPairs(){return researchPrefixPairs.load(std::memory_order_relaxed);}
extern "C" uint64_t ps2xResearchVu1BlockPrefixAccepted(uint32_t n){return n>=1u&&n<=13u?researchPrefixLengths[n].load(std::memory_order_relaxed):0u;}
#include "ps2_vu1_region13_coverage.inc"
#define PS2X_RESEARCH_VU1_ACTUAL_WITH_LOOP15 1
#include "ps2_vu1_actual_blocks_coverage.inc"
#endif

// Explicit diagnostic in this CPP only. No environment key or public ABI.
#define PS2X_RESEARCH_VU1_ENTRY_CAPTURE_1 0
#if PS2X_RESEARCH_VU1_ENTRY_CAPTURE_1
#pragma push_macro("EXCEPTION_BREAKPOINT")
#undef EXCEPTION_BREAKPOINT
#include "ps2_runtime.h"
#pragma pop_macro("EXCEPTION_BREAKPOINT")
#include <cerrno>
#include <fstream>
#include <memory>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// The proven host-FP helper is embedded here by prepare.py, byte-for-byte
// except for its header guard. No additional runtime header is required.

// Explicit private MSVC-x64 SSE2 input. No raw fenv/FXSAVE image is exported.
#include "ps2x/research_observation.h"
#include <array>
#include <cfenv>
#include <cstdint>
#include <cstring>
#include <exception>
#include <float.h>
#include <stdexcept>
#include <string>
#if defined(_MSC_VER) && defined(_M_X64) && !defined(_M_ARM64EC) && !defined(__clang__)
#define PS2X_VU1_HOST_FP_MSVC_X64 1
#include <immintrin.h>
#else
#define PS2X_VU1_HOST_FP_MSVC_X64 0
#endif

namespace ps2x::research::vu1::hostfp
{
struct Preserve
{
#if PS2X_VU1_HOST_FP_MSVC_X64
    uint32_t mxcsr = _mm_getcsr(); // first observation, before any library call
#endif
    std::fenv_t environment{};
    bool valid = std::fegetenv(&environment) == 0;
    int rounding = std::fegetround();
    bool restored = false;
    Preserve() = default;
    Preserve(const Preserve &) = delete;
    Preserve &operator=(const Preserve &) = delete;

    bool restore() noexcept
    {
        if (restored) return true;
        bool ok = valid && std::fesetenv(&environment) == 0;
#if PS2X_VU1_HOST_FP_MSVC_X64
        _mm_setcsr(mxcsr);
        ok = _mm_getcsr() == mxcsr && ok;
#endif
        ok = std::fegetround() == rounding && ok;
        restored = true;
        return ok;
    }
    ~Preserve() noexcept { if (!restore()) std::terminate(); }
};

struct Input
{
    uint32_t mxcsr = 0, maskRaw = 0, mask = 0, msvcVersion = 0, msvcFullVersion = 0;
    int rounding = -1;
};

struct Capability { uint32_t raw = 0, effective = 0; };
inline Capability capability()
{
#if PS2X_VU1_HOST_FP_MSVC_X64
    // Intel SDM1 11.6.6: named MXCSR_MASK bytes28..31 only; no image export.
    alignas(16) std::array<uint8_t, 512> image{};
    _fxsave64(image.data());
    Capability result;
    std::memcpy(&result.raw, image.data() + 28, sizeof(result.raw));
    result.effective = result.raw != 0u ? result.raw : 0xffbfu; // explicit Intel capability rule
    return result;
#else
    throw std::runtime_error("VU1 host FP input requires native MSVC x64");
#endif
}

inline void validate(const Input &input)
{
#if PS2X_VU1_HOST_FP_MSVC_X64
    static_assert(sizeof(float) == 4 && FLT_MANT_DIG == 24);
    static_assert(sizeof(double) == 8 && DBL_MANT_DIG == 53);
    static_assert(sizeof(long double) == 8 && LDBL_MANT_DIG == DBL_MANT_DIG);
    static_assert(FE_TONEAREST == 0 && FE_DOWNWARD == 0x100 && FE_UPWARD == 0x200 && FE_TOWARDZERO == 0x300);
    if (input.mask != (input.maskRaw != 0u ? input.maskRaw : 0xffbfu) ||
        (input.mask & 0xffbfu) != 0xffbfu || (input.mxcsr & ~0xffffu) != 0u ||
        (input.mxcsr & ~input.mask) != 0u || (input.mxcsr & 0x1f80u) != 0x1f80u ||
        (input.rounding != FE_TONEAREST && input.rounding != FE_DOWNWARD &&
         input.rounding != FE_UPWARD && input.rounding != FE_TOWARDZERO) ||
        uint32_t(input.rounding) != ((input.mxcsr >> 5u) & 0x300u) ||
        input.msvcVersion != _MSC_VER || input.msvcFullVersion != _MSC_FULL_VER)
        throw std::runtime_error("Unsupported/inconsistent VU1 host FP input: mxcsr=" + std::to_string(input.mxcsr) +
            " raw=" + std::to_string(input.maskRaw) + " mask=" + std::to_string(input.mask) +
            " round=" + std::to_string(input.rounding) + " msvc=" + std::to_string(input.msvcVersion) +
            " full=" + std::to_string(input.msvcFullVersion));
#else
    (void)input;
    throw std::runtime_error("VU1 host FP input requires native MSVC x64");
#endif
}

inline Input capture(const Preserve &incoming)
{
#if PS2X_VU1_HOST_FP_MSVC_X64
    if (!incoming.valid) throw std::runtime_error("Cannot capture VU1 host FP environment");
    const auto supported = capability();
    Input result{incoming.mxcsr, supported.raw, supported.effective, _MSC_VER, _MSC_FULL_VER, incoming.rounding};
    validate(result);
    return result;
#else
    (void)incoming;
    throw std::runtime_error("VU1 host FP input requires native MSVC x64");
#endif
}

inline void write(ObservationWriter &writer, const Input &input)
{
    writer.value("host_fp.contract", 1); writer.value("host_fp.mxcsr", input.mxcsr);
    writer.value("host_fp.mxcsr_mask_raw", input.maskRaw); writer.value("host_fp.mxcsr_mask", input.mask);
    writer.value("host_fp.rounding", uint32_t(input.rounding));
    writer.value("host_fp.msvc_ver", input.msvcVersion); writer.value("host_fp.msvc_full_ver", input.msvcFullVersion);
    writer.value("host_fp.x87_captured", 0);
}

class ReplayScope
{
public:
    explicit ReplayScope(const Input &input)
    {
        validate(input);
#if PS2X_VU1_HOST_FP_MSVC_X64
        const auto supported = capability();
        if ((input.mxcsr & ~supported.effective) != 0u)
            throw std::runtime_error("VU1 host FP input unsupported on replay CPU");
        if (std::fesetround(input.rounding) != 0)
            throw std::runtime_error("Cannot set VU1 replay rounding");
        _mm_setcsr(input.mxcsr); // exact captured word; never masked or normalized
        if (_mm_getcsr() != input.mxcsr || std::fegetround() != input.rounding)
            throw std::runtime_error("VU1 host FP replay readback mismatch");
#endif
    }
    void restore()
    {
        if (!m_previous.restore()) throw std::runtime_error("VU1 replay host FP restoration failed");
    }
private:
    Preserve m_previous;
};
} // namespace ps2x::research::vu1::hostfp


namespace ps2x::research::vu1::entrycapture
{
    inline std::atomic<uint8_t> attemptedMask{0};

    struct Environment
    {
        uint32_t mxcsr = _mm_getcsr();
        DWORD lastError = GetLastError();
        int savedErrno = errno;
        hostfp::Preserve fp;
        ~Environment() noexcept
        {
            // Preserve's later destructor is inert after explicit restore.
            if (!fp.restore()) std::terminate();
            _mm_setcsr(mxcsr);
            errno = savedErrno;
            SetLastError(lastError);
        }
    };

    inline unsigned claim(uint32_t pc, const PS2Memory *memory,
                          const uint8_t *code, uint32_t codeSize,
                          const uint8_t *data, uint32_t dataSize) noexcept
    {
        if (attemptedMask.load(std::memory_order_relaxed) == 7u) return 0u;
        const unsigned bit = pc == 0x20f8u ? 1u : pc == 0x24f8u ? 2u : pc == 0x0158u ? 4u : 0u;
        if (!bit || (attemptedMask.load(std::memory_order_relaxed) & bit) || !memory ||
            !code || !data || codeSize != 16384u || dataSize != 16384u ||
            code != memory->getVU1Code() || data != memory->getVU1Data()) return 0u;
        const uint64_t tick = memory->gs().vsyncTick.load(std::memory_order_relaxed);
        if (tick < 1600u || tick >= 1610u) return 0u;
        // Claim before any I/O. A failed attempt is never retried either.
        return (attemptedMask.fetch_or(uint8_t(bit), std::memory_order_relaxed) & bit) ? 0u : bit;
    }

    // Same exclusive wb-x contract as the existing raw GS witness writer.
    inline void writeFile(const std::filesystem::path &path, const void *data, size_t size)
    {
        std::FILE *raw = ::_wfopen(path.c_str(), L"wbx");
        if (!raw) throw std::runtime_error("VU entry create failed");
        std::unique_ptr<std::FILE, decltype(&std::fclose)> file(raw, &std::fclose);
        if (std::fwrite(data, 1u, size, file.get()) != size || std::fflush(file.get()) != 0)
            throw std::runtime_error("VU entry write failed");
        if (std::fclose(file.release()) != 0) throw std::runtime_error("VU entry close failed");
    }

    template<class Extra>
    void capture(const VU1Interpreter &vu, const uint8_t *code, uint32_t codeSize,
                 const uint8_t *data, uint32_t dataSize, const PS2Memory *memory,
                 uint64_t cycle, uint64_t budgetEnd, uint32_t runBudget,
                 bool commitAtPairEntry, Extra extra)
    {
        const Environment environment;
        const uint32_t pc = vu.state().pc;
        try
        {
            const auto fp = hostfp::capture(environment.fp);
            const auto &host = PS2Runtime::getIoPaths().hostRoot;
            if (host.empty() || !host.is_absolute() ||
                !std::filesystem::is_directory(std::filesystem::symlink_status(host)))
                throw std::runtime_error("VU entry requires mounted private absolute host root");
            const auto root = host / "vu1_entry_capture1";
            std::filesystem::create_directory(root);
            if (!std::filesystem::is_directory(std::filesystem::symlink_status(root)))
                throw std::runtime_error("VU entry root must be a real directory");
            const auto directory = root / (pc == 0x20f8u ? "pc_20f8" : pc == 0x24f8u ? "pc_24f8" : "pc_0158");
            if (!std::filesystem::create_directory(directory))
                throw std::runtime_error("VU entry PC directory must be fresh");
            std::ostringstream input(std::ios::binary), additional(std::ios::binary), parameters(std::ios::binary);
            vu.writeResearchObservation(input);
            extra(additional);
            ObservationWriter writer(parameters);
            writer.value("schema", 1u);
            writer.value("guest_vsync_tick", memory->gs().vsyncTick.load(std::memory_order_relaxed));
            writer.value("minimum_guest_vsync_tick", 1600u); writer.value("maximum_guest_vsync_tick_exclusive", 1610u);
            writer.value("normalized_pc", pc); writer.value("code_size", codeSize); writer.value("data_size", dataSize);
            writer.value("cycle", cycle); writer.value("budget_end", budgetEnd);
            writer.value("budget", budgetEnd - cycle); writer.value("run_budget", runBudget);
            writer.value("run_begin_cycle", budgetEnd - runBudget);
            writer.value("pair_entry_after_commit", 1u); writer.value("loop_commit_at_pair_entry", commitAtPairEntry);
            writer.value("top", vu.state().top); writer.value("itop", vu.state().itop);
            writer.value("owner.code_is_memory_vu1_code", code == memory->getVU1Code());
            writer.value("owner.data_is_memory_vu1_data", data == memory->getVU1Data());
            writer.value("code_generation", memory->getVU1CodeGeneration());
            writer.value("host_errno", uint32_t(environment.savedErrno));
            writer.value("host_last_error", environment.lastError);
            hostfp::write(writer, fp);
            const auto inputBytes = input.str(), extraBytes = additional.str(), parameterBytes = parameters.str();
            writeFile(directory / "input.obs", inputBytes.data(), inputBytes.size());
            writeFile(directory / "input_extra.obs", extraBytes.data(), extraBytes.size());
            writeFile(directory / "parameters.obs", parameterBytes.data(), parameterBytes.size());
            writeFile(directory / "input_data.bin", data, dataSize);
            writeFile(directory / "code.bin", code, codeSize);
            constexpr char finished[] = "{\"schema\":1,\"entry_capture_complete\":true,\"external_gs_state_captured\":false,\"native_replay_proven\":false}\n";
            writeFile(directory / "finished.json", finished, sizeof(finished) - 1u);
            std::fprintf(stderr, "[vu-entry-capture] {\"pc\":%u,\"complete\":true}\n", pc);
        }
        catch (...)
        {
            // No half fixture receives a finished marker, and no retries/I/O
            // occur for this PC after this bounded diagnostic attempt.
            std::fprintf(stderr, "[vu-entry-capture] {\"pc\":%u,\"complete\":false}\n", pc);
        }
    }
}
#endif


#if defined(PS2X_RESEARCH_VU1_BLOCK_NATIVE_TEST)
namespace {
std::atomic<uint64_t> researchSteadyAccepted{0},researchSteadyPairs{0};
std::array<std::atomic<uint64_t>,5> researchSteadyLengths{};
void researchSteadyAdd(std::atomic<uint64_t>&counter,uint64_t count){counter.fetch_add(count,std::memory_order_relaxed);}
}
extern "C" uint64_t ps2xResearchVu1SteadyAccepted(){return researchSteadyAccepted.load(std::memory_order_relaxed);}
extern "C" uint64_t ps2xResearchVu1SteadyPairs(){return researchSteadyPairs.load(std::memory_order_relaxed);}
#endif

#if defined(PS2X_RESEARCH_VU1_BLOCK_NATIVE_TEST)
namespace {
std::atomic<uint64_t> researchNextAccepted{0},researchNextPairs{0};
std::array<std::atomic<uint64_t>,16> researchNextLengths{};
void researchNextAdd(std::atomic<uint64_t>&counter,uint64_t n){counter.fetch_add(n,std::memory_order_relaxed);}
}
extern "C" uint64_t ps2xResearchVu1NextAccepted(){return researchNextAccepted.load(std::memory_order_relaxed);}
extern "C" uint64_t ps2xResearchVu1NextPairs(){return researchNextPairs.load(std::memory_order_relaxed);}
#endif

#if defined(PS2X_RESEARCH_VU1_BLOCK_NATIVE_TEST)
namespace {
std::atomic<uint64_t> researchBranchAccepted{0},researchBranchPairs{0};
std::array<std::atomic<uint64_t>,8> researchBranchLengths{};
void researchBranchAdd(std::atomic<uint64_t>&counter,uint64_t n){counter.fetch_add(n,std::memory_order_relaxed);}
}
extern "C" uint64_t ps2xResearchVu1BranchAccepted(){return researchBranchAccepted.load(std::memory_order_relaxed);}
extern "C" uint64_t ps2xResearchVu1BranchPairs(){return researchBranchPairs.load(std::memory_order_relaxed);}
#endif

#include "ps2_vu1_microvu_shadow.inc"
#if defined(PS2X_VU1_PATH1_ARENA)
#include "ps2_vu1_path1_arena.h" // after ae3_microvu_api.h (via the shadow include)
#endif
#include "ps2_vu0_hot_blocks_control.h"

void VU1Interpreter::writeResearchObservation(std::ostream &output) const
{
    ps2x::research::vu1::shadow::noteObservation(this);
    ps2x::research::ObservationWriter writer(output);
    writer.value("schema", 1u);
    writer.scalar("unit", m_unit);
    for (size_t reg = 0u; reg < 32u; ++reg)
        for (size_t lane = 0u; lane < 4u; ++lane)
            writer.scalar("state.vf." + std::to_string(reg) + "." + std::to_string(lane), m_state.vf[reg][lane]);
    for (size_t reg = 0u; reg < 16u; ++reg)
        writer.scalar("state.vi." + std::to_string(reg), m_state.vi[reg]);
    for (size_t lane = 0u; lane < 4u; ++lane)
        writer.scalar("state.acc." + std::to_string(lane), m_state.acc[lane]);
#define VU_STATE_FIELD(name) writer.scalar("state." #name, m_state.name)
    VU_STATE_FIELD(q); VU_STATE_FIELD(p); VU_STATE_FIELD(i); VU_STATE_FIELD(r);
    VU_STATE_FIELD(pc); VU_STATE_FIELD(mac); VU_STATE_FIELD(clip); VU_STATE_FIELD(status);
    VU_STATE_FIELD(accOverflow); VU_STATE_FIELD(cycles); VU_STATE_FIELD(ebit);
    VU_STATE_FIELD(haltAfterDelaySlot); VU_STATE_FIELD(dBitEnabled); VU_STATE_FIELD(tBitEnabled);
    VU_STATE_FIELD(stoppedByD); VU_STATE_FIELD(stoppedByT); VU_STATE_FIELD(top); VU_STATE_FIELD(itop);
    VU_STATE_FIELD(branchPending); VU_STATE_FIELD(branchTarget); VU_STATE_FIELD(branchDelay);
#undef VU_STATE_FIELD

#define VU_SCHEDULER_FIELD(name) writer.scalar(#name, m_##name)
    VU_SCHEDULER_FIELD(cycle); VU_SCHEDULER_FIELD(nextWriteSequence);
    VU_SCHEDULER_FIELD(efuResourceReady); VU_SCHEDULER_FIELD(workingClip);
    VU_SCHEDULER_FIELD(stopRequested); VU_SCHEDULER_FIELD(programEnded);
    VU_SCHEDULER_FIELD(pendingHaltD); VU_SCHEDULER_FIELD(pendingHaltT);
    VU_SCHEDULER_FIELD(viBranchBackupValid);
    if (m_viBranchBackupValid)
    {
        VU_SCHEDULER_FIELD(viBranchBackupReg);
        VU_SCHEDULER_FIELD(viBranchBackupValue);
    }
#undef VU_SCHEDULER_FIELD
    for (size_t reg = 0u; reg < 32u; ++reg)
        for (size_t lane = 0u; lane < 4u; ++lane)
        {
            const std::string suffix = "." + std::to_string(reg) + "." + std::to_string(lane);
            writer.scalar("vfReady" + suffix, m_vfReady[reg][lane]);
            writer.scalar("vfLatestWrite" + suffix, m_vfLatestWrite[reg][lane]);
        }
    for (size_t reg = 0u; reg < 16u; ++reg)
    {
        writer.scalar("viReady." + std::to_string(reg), m_viReady[reg]);
        writer.scalar("viLatestWrite." + std::to_string(reg), m_viLatestWrite[reg]);
    }
    for (size_t lane = 0u; lane < 4u; ++lane)
    {
        writer.scalar("accReady." + std::to_string(lane), m_accReady[lane]);
        writer.scalar("accLatestWrite." + std::to_string(lane), m_accLatestWrite[lane]);
    }

    // The slot index is observable: allocation uses first-free, and commits
    // traverse increasing indices. Omitted invalid payloads retain every hole.
    const auto writeSlots = [&](const char *name, const auto &slots, auto writeEntry) {
        size_t count = 0u;
        for (const auto &entry : slots)
            count += entry.valid ? 1u : 0u;
        writer.value(std::string(name) + ".count", count);
        for (size_t index = 0u; index < slots.size(); ++index)
            if (slots[index].valid)
                writeEntry(std::string(name) + "." + std::to_string(index), slots[index]);
    };
    writeSlots("flags", m_flagPipeline, [&](const std::string &key, const auto &entry) {
        writer.scalar(key + ".readyCycle", entry.readyCycle);
        writer.scalar(key + ".issueCycle", entry.issueCycle);
        writer.scalar(key + ".writesMac", entry.writesMac);
        writer.scalar(key + ".writesStatus", entry.writesStatus);
        writer.scalar(key + ".writesSticky", entry.writesSticky);
        writer.scalar(key + ".writesClip", entry.writesClip);
        if (entry.writesMac) writer.scalar(key + ".mac", entry.mac);
        if (entry.writesStatus || entry.writesSticky) writer.scalar(key + ".status", entry.status);
        if (entry.writesStatus) writer.scalar(key + ".extraSticky", entry.extraSticky);
        if (entry.writesClip) writer.scalar(key + ".clip", entry.clip);
    });
    writer.scalar("fdiv.valid", m_fdiv.valid);
    if (m_fdiv.valid)
    {
        writer.scalar("fdiv.readyCycle", m_fdiv.readyCycle);
        writer.scalar("fdiv.value", m_fdiv.value);
        writer.scalar("fdiv.statusDi", m_fdiv.statusDi);
    }
    writeSlots("efu", m_efu, [&](const std::string &key, const auto &entry) {
        writer.scalar(key + ".readyCycle", entry.readyCycle);
        writer.scalar(key + ".value", entry.value);
        // EFU commits only P; ScalarPipelineEntry::statusDi is FDIV-only.
    });
    writeSlots("stores", m_storePipeline, [&](const std::string &key, const auto &entry) {
        writer.scalar(key + ".readyCycle", entry.readyCycle);
        writer.scalar(key + ".address", entry.address);
        writer.scalar(key + ".laneMask", entry.laneMask);
        for (size_t lane = 0u; lane < 4u; ++lane)
            if ((entry.laneMask & (8u >> lane)) != 0u)
                writer.scalar(key + ".words." + std::to_string(lane), entry.words[lane]);
    });
    writeSlots("vfWrites", m_vfWritePipeline, [&](const std::string &key, const auto &entry) {
        writer.scalar(key + ".readyCycle", entry.readyCycle);
        writer.scalar(key + ".sequence", entry.sequence);
        writer.scalar(key + ".reg", entry.reg);
        writer.scalar(key + ".laneMask", entry.laneMask);
        for (size_t lane = 0u; lane < 4u; ++lane)
            if ((entry.laneMask & (8u >> lane)) != 0u)
                writer.scalar(key + ".value." + std::to_string(lane), entry.value[lane]);
    });
    writeSlots("viWrites", m_viWritePipeline, [&](const std::string &key, const auto &entry) {
        writer.scalar(key + ".readyCycle", entry.readyCycle);
        writer.scalar(key + ".sequence", entry.sequence);
        writer.scalar(key + ".reg", entry.reg);
        writer.scalar(key + ".value", entry.value);
    });
    writeSlots("accWrites", m_accWritePipeline, [&](const std::string &key, const auto &entry) {
        writer.scalar(key + ".readyCycle", entry.readyCycle);
        writer.scalar(key + ".sequence", entry.sequence);
        writer.scalar(key + ".laneMask", entry.laneMask);
        writer.value(key + ".overflow", entry.overflow & entry.laneMask);
        for (size_t lane = 0u; lane < 4u; ++lane)
            if ((entry.laneMask & (8u >> lane)) != 0u)
                writer.scalar(key + ".value." + std::to_string(lane), entry.value[lane]);
    });
    writer.scalar("xgkick.active", m_xgkick.active);
    if (m_xgkick.active)
    {
        if (m_xgkick.copiedBytes > m_xgkick.packet.size())
            throw std::logic_error("VU observation: XGKICK prefix exceeds packet storage");
#define VU_XGKICK_FIELD(name) writer.scalar("xgkick." #name, m_xgkick.name)
        VU_XGKICK_FIELD(sourceAddress); VU_XGKICK_FIELD(totalBytes); VU_XGKICK_FIELD(copiedBytes);
        VU_XGKICK_FIELD(currentTagEnd); VU_XGKICK_FIELD(cycleCredit); VU_XGKICK_FIELD(issueCycle);
        VU_XGKICK_FIELD(currentTagEop);
#undef VU_XGKICK_FIELD
        writer.bytes("xgkick.packet", m_xgkick.packet.data(), m_xgkick.copiedBytes);
    }
}

// Private CPP-only diagnostic; no class-layout or public-header change.
void ps2xResearchG4Observe(const void *, const char *, uint64_t, uint64_t, uint64_t, uint64_t,
                         const uint8_t *, uint32_t) noexcept;

namespace
{
    template<class State>
    void clearVuResetField(State &field) noexcept
    {
        // Every reset field is a named scalar or array of zero-initialized
        // integer, bool and IEEE-754 float fields. No cross-member padding,
        // pointer, cache identity or retained payload is included.
        static_assert(std::is_trivially_copyable_v<State>);
        static_assert(std::numeric_limits<float>::is_iec559);
        static_assert(std::bit_cast<uint32_t>(0.0f) == 0u);
        static_assert(std::bit_cast<uint8_t>(false) == 0u);
        std::memset(static_cast<void *>(&field), 0, sizeof(field));
    }

    template<class ReadyArray>
    bool vu0HasReadyAfterZero(const ReadyArray &ready) noexcept
    {
        // At cycle zero, every unsigned time greater than zero must be nonzero.
        static_assert(std::has_unique_object_representations_v<ReadyArray>);
        static constexpr ReadyArray zero{};
        return std::memcmp(&ready, &zero, sizeof(ready)) != 0;
    }

    template<class Pipeline>
    void resetXgkickMetadata(Pipeline &pipeline)
    {
        static_assert(std::is_standard_layout_v<Pipeline> && std::is_trivially_copyable_v<Pipeline>);
        constexpr size_t metadata = offsetof(Pipeline, sourceAddress);
        static_assert(offsetof(Pipeline, packet) == 0u && metadata == Pipeline::kBufferSize);
        // copiedBytes is reset to0. progressXgkick writes every16-byte prefix
        // before parsing it; finishXgkick submits only the completed prefix.
        // The64KiB scratch tail has no consumer and need not be cleared again.
        std::memset(reinterpret_cast<uint8_t *>(&pipeline) + metadata, 0, sizeof(Pipeline) - metadata);
    }
    // Opt-in process totals only; no interpreter state or scheduling changes.
    struct VuPipelineOccupancyCounters
    {
        struct UnitCounters
        {
            std::atomic<uint64_t> calls{0};
            std::atomic<uint64_t> validSlots{0};
            std::atomic<uint64_t> readySlots{0};
            std::atomic<uint64_t> emptyCalls{0};
        };
        UnitCounters units[2];

        ~VuPipelineOccupancyCounters()
        {
            const auto load = [](const std::atomic<uint64_t> &value) {
                return static_cast<unsigned long long>(value.load(std::memory_order_relaxed));
            };
            std::fprintf(stderr,
                "[vu_pipeline_occupancy] {\"schema\":1,\"slots_per_commit\":51,"
                "\"vu0\":{\"calls\":%llu,\"valid_slots\":%llu,\"ready_slots\":%llu,\"empty_calls\":%llu},"
                "\"vu1\":{\"calls\":%llu,\"valid_slots\":%llu,\"ready_slots\":%llu,\"empty_calls\":%llu}}\n",
                load(units[0].calls), load(units[0].validSlots), load(units[0].readySlots), load(units[0].emptyCalls),
                load(units[1].calls), load(units[1].validSlots), load(units[1].readySlots), load(units[1].emptyCalls));
        }
    };

    bool vuPipelineOccupancyEnabled()
    {
        static const bool enabled = [] {
            const char *value = std::getenv("PS2X_RESEARCH_VU_PIPELINE_OCCUPANCY");
            return value && std::strcmp(value, "1") == 0;
        }();
        return enabled;
    }

    void recordVuPipelineOccupancy(uint32_t unit, uint32_t valid, uint32_t ready)
    {
        static VuPipelineOccupancyCounters counters;
        auto &counts = counters.units[unit];
        counts.calls.fetch_add(1u, std::memory_order_relaxed);
        counts.validSlots.fetch_add(valid, std::memory_order_relaxed);
        counts.readySlots.fetch_add(ready, std::memory_order_relaxed);
        counts.emptyCalls.fetch_add(valid == 0u ? 1u : 0u, std::memory_order_relaxed);
    }

    // Reserved-instruction diagnostics can throw under the strict policy.
    // Restore the caller's floating-point environment on every exit path.
    struct VuRoundingModeGuard
    {
#if defined(_WIN32) && defined(_M_X64) && !defined(USE_SSE2NEON)
        const uint32_t previous = _mm_getcsr();

        VuRoundingModeGuard()
        {
            _mm_setcsr((previous & ~_MM_ROUND_MASK) | _MM_ROUND_TOWARD_ZERO);
        }

        ~VuRoundingModeGuard()
        {
            // Keep exception flags set by work inside the scope.
            _mm_setcsr((_mm_getcsr() & ~_MM_ROUND_MASK) | (previous & _MM_ROUND_MASK));
        }
#else
        int previous = std::fegetround();
        bool changed = std::fesetround(FE_TOWARDZERO) == 0;

        ~VuRoundingModeGuard()
        {
            if (changed && previous != -1)
                std::fesetround(previous);
        }
#endif
    };

    // A call that cannot issue an instruction has no host FP work of its
    // own. Only a PATH1 submit may reach FP code; it arms the guard first.
    thread_local std::optional<VuRoundingModeGuard> *deferredVuRounding = nullptr;

    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    if (m_unit == Unit::VU1 && research_vu_time_model_b::activeOwner != nullptr)
        throw ps2x::iop::research::UnimplementedService("VU1 time model B: reentrant resetScheduler");
    if (m_unit == Unit::VU1)
        ps2x::research::vu1::shadow::cancelPrediction(this, "reset the VU scheduler");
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
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_programEnded = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::resetForExecute()
{
    if (m_unit == Unit::VU1 && research_vu_time_model_b::activeOwner != nullptr)
        throw ps2x::iop::research::UnimplementedService("VU1 time model B: reentrant reset");
    if (m_unit == Unit::VU1)
        ps2x::research::vu1::shadow::cancelPrediction(this, "reset the VU");
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
}

void VU1Interpreter::reset()
{
    resetForExecute();
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

// normalizeOperand is defined inline in ps2_vu1_detail.h for all three VU1 units.

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = normalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = normalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = normalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = normalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = normalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, exactProduct);
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    queueFmacFlags(mac, status, extraSticky);
}

void VU1Interpreter::queueFmacFlags(uint32_t mac, uint32_t status, uint32_t extraSticky)
{
    FlagPipelineEntry *entry = nullptr;
    for (FlagPipelineEntry &candidate : m_flagPipeline)
    {
        if (!candidate.valid)
        {
            entry = &candidate;
            break;
        }
    }
    if (!entry)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }

    const uint64_t issue = m_cycle;
    entry->readyCycle = issue + kFmacLatency;
    entry->issueCycle = issue;
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->clip = 0;
    entry->valid = true;
    entry->writesMac = true;
    entry->writesStatus = true;
    entry->writesSticky = false;
    entry->writesClip = false;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
    for (unsigned lane = 0; lane < 4u; ++lane)
    {
        const unsigned bit = laneForComponent(lane);
        if (dest & bit)
            m_state.accOverflow = static_cast<uint8_t>((m_state.accOverflow & ~bit) |
                ((laneFlags[lane] & 8u) ? bit : 0u));
    }
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
            entry.writesSticky = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    if (m_unit != Unit::VU0)
        value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    for (PendingStore &store : m_storePipeline)
    {
        if (!store.valid)
        {
            store.valid = true;
            store.readyCycle = m_cycle + 1u;
            store.address = address;
            store.laneMask = laneMask;
            std::copy(words, words + 4, store.words.begin());
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    for (PendingVfWrite &write : m_vfWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_vfLatestWrite[reg][component] = write.sequence;
            }
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    for (PendingViWrite &write : m_viWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.value = value;
            m_viLatestWrite[reg] = write.sequence;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint8_t overflow, uint32_t latency)
{
    if (laneMask == 0u)
        return;
    for (PendingAccWrite &write : m_accWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            write.sequence = ++m_nextWriteSequence;
            write.laneMask = laneMask;
            write.overflow = overflow;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_accLatestWrite[component] = write.sequence;
            }
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

void VU1Interpreter::commitReadyPipelines()
{
    const auto commit = [this](auto observing) {
        uint32_t validSlots = 0u;
        uint32_t readySlots = 0u;
        // Build a branch-free validity mask, then preserve ascending slot
        // order while visiting only live entries. No cached queue state.
        const auto validMask = [](const auto &slots) {
            uint32_t mask = 0u;
            for (uint32_t index = 0u; index < slots.size(); ++index)
                mask |= static_cast<uint32_t>(slots[index].valid) << index;
            return mask;
        };
        for (uint32_t pending = validMask(m_flagPipeline); pending != 0u; pending &= pending - 1u)
        {
            FlagPipelineEntry &entry = m_flagPipeline[std::countr_zero(pending)];
            if constexpr (decltype(observing)::value)
            {
                ++validSlots;
                readySlots += entry.readyCycle <= m_cycle ? 1u : 0u;
            }
            if (entry.readyCycle > m_cycle)
                continue;

            if (entry.writesMac)
                m_state.mac = entry.mac;
            if (entry.writesStatus)
            {
                const uint32_t current = entry.status & 0xFu;
                m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
            }
            if (entry.writesSticky)
            {
                m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
            }
            if (entry.writesClip)
                m_state.clip = entry.clip;
            entry = {};
        }

        if constexpr (decltype(observing)::value)
        {
            validSlots += m_fdiv.valid ? 1u : 0u;
            readySlots += m_fdiv.valid && m_fdiv.readyCycle <= m_cycle ? 1u : 0u;
        }
        if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
        {
            m_state.q = m_fdiv.value;
            const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
            m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            m_fdiv = {};
        }

        for (uint32_t pending = validMask(m_efu); pending != 0u; pending &= pending - 1u)
        {
            ScalarPipelineEntry &entry = m_efu[std::countr_zero(pending)];
            if constexpr (decltype(observing)::value)
            {
                ++validSlots;
                readySlots += entry.readyCycle <= m_cycle ? 1u : 0u;
            }
            if (entry.readyCycle <= m_cycle)
            {
                m_state.p = entry.value;
                entry = {};
            }
        }

        for (uint32_t pending = validMask(m_storePipeline); pending != 0u; pending &= pending - 1u)
        {
            PendingStore &store = m_storePipeline[std::countr_zero(pending)];
            if constexpr (decltype(observing)::value)
            {
                ++validSlots;
                readySlots += store.readyCycle <= m_cycle ? 1u : 0u;
            }
            if (store.readyCycle > m_cycle)
                continue;
            if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
            {
                uint32_t oldWords[4]{};
                std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((store.laneMask & laneForComponent(component)) != 0u)
                        oldWords[component] = store.words[component];
                }
                std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
            }
            store = {};
        }

        for (uint32_t pending = validMask(m_vfWritePipeline); pending != 0u; pending &= pending - 1u)
        {
            PendingVfWrite &write = m_vfWritePipeline[std::countr_zero(pending)];
            if constexpr (decltype(observing)::value)
            {
                ++validSlots;
                readySlots += write.readyCycle <= m_cycle ? 1u : 0u;
            }
            if (write.readyCycle > m_cycle)
                continue;
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((write.laneMask & laneForComponent(component)) != 0u &&
                    m_vfLatestWrite[write.reg][component] == write.sequence)
                {
                    m_state.vf[write.reg][component] = write.value[component];
                }
            }
            write = {};
        }

        for (uint32_t pending = validMask(m_viWritePipeline); pending != 0u; pending &= pending - 1u)
        {
            PendingViWrite &write = m_viWritePipeline[std::countr_zero(pending)];
            if constexpr (decltype(observing)::value)
            {
                ++validSlots;
                readySlots += write.readyCycle <= m_cycle ? 1u : 0u;
            }
            if (write.readyCycle > m_cycle)
                continue;
            if (m_viLatestWrite[write.reg] == write.sequence)
                m_state.vi[write.reg] = static_cast<int16_t>(write.value);
            write = {};
        }

        for (uint32_t pending = validMask(m_accWritePipeline); pending != 0u; pending &= pending - 1u)
        {
            PendingAccWrite &write = m_accWritePipeline[std::countr_zero(pending)];
            if constexpr (decltype(observing)::value)
            {
                ++validSlots;
                readySlots += write.readyCycle <= m_cycle ? 1u : 0u;
            }
            if (write.readyCycle > m_cycle)
                continue;
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((write.laneMask & laneForComponent(component)) != 0u &&
                    m_accLatestWrite[component] == write.sequence)
                {
                    m_state.acc[component] = write.value[component];
                    const unsigned bit = laneForComponent(component);
                    m_state.accOverflow = static_cast<uint8_t>((m_state.accOverflow & ~bit) |
                        (write.overflow & bit));
                }
            }
            write = {};
        }
        if constexpr (decltype(observing)::value)
            recordVuPipelineOccupancy(m_unit == Unit::VU0 ? 0u : 1u, validSlots, readySlots);
    };
    if (vuPipelineOccupancyEnabled())
        commit(std::true_type{});
    else
        commit(std::false_type{});
}

void VU1Interpreter::progressXgkick()
{
    const uint8_t *const path1Source =
        ps2x::research::vu1::shadow::path1Source(this, m_activeVuData);
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t address = m_xgkick.sourceAddress + m_xgkick.copiedBytes;
        const uint32_t source = address % m_activeVuDataSize;
        if (address <= UINT32_MAX - 15u && m_activeVuDataSize - source >= 16u)
        {
            uint8_t *destination = m_xgkick.packet.data() + m_xgkick.copiedBytes;
            const uint8_t *sourceBytes = path1Source + source;
            const uintptr_t dst = reinterpret_cast<uintptr_t>(destination);
            const uintptr_t src = reinterpret_cast<uintptr_t>(sourceBytes);
            const bool disjoint = src <= dst ? dst - src >= 16u : src - dst >= 16u;
            if (m_xgkick.sourceAddress <= UINT32_MAX - m_xgkick.copiedBytes && disjoint)
                std::memcpy(destination, sourceBytes, 16u);
            else
            {
                // Overlap and initial uint32 wrap retain the original forward
                // propagation semantics, even when a16B span is contiguous.
                for (uint32_t i = 0; i < 16u; ++i)
                    m_xgkick.packet[m_xgkick.copiedBytes + i] = path1Source[source + i];
            }
        }
        else
        {
            // Preserve both VU data wrapping and uint32 address overflow.
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t wrapped = (address + i) % m_activeVuDataSize;
                m_xgkick.packet[m_xgkick.copiedBytes + i] = path1Source[wrapped];
            }
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u)
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    // Same mode as before for the callback and everything after it.
    if (deferredVuRounding && !deferredVuRounding->has_value())
        deferredVuRounding->emplace();

#if AE3_MICROVU_DIAGNOSTICS // packets only feed the research field comparison at the end
    if (ps2x::research::vu1::shadow::trackingOwner == this)
    {
        ps2x::research::vu1::shadow::actualPackets.emplace_back(m_xgkick.packet.data(),
            m_xgkick.packet.data() + m_xgkick.totalBytes);
        ps2x::research::vu1::shadow::actualCycles.push_back(m_cycle);
    }
#endif
    if (m_activeMemory)
    {
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
        ps2xResearchG4Observe(m_activeMemory, "path1_submit_returned", m_xgkick.sourceAddress,
                             m_xgkick.totalBytes, m_xgkick.issueCycle, m_cycle,
                             m_xgkick.packet.data(), m_xgkick.totalBytes);
    }
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    resetXgkickMetadata(m_xgkick);
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
    ps2xResearchG4Observe(m_activeMemory, "xgkick_issue", m_state.pc, sourceAddress, m_cycle, qwordAddress,
                         m_activeVuData, m_activeVuDataSize);
    if (m_activeMemory)
        ps2xResearchG4Observe(m_activeMemory, "xgkick_code", m_state.pc, m_cycle, 0u, 0u,
                             m_activeMemory->getVU1Code(), PS2_VU1_CODE_SIZE);
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    commitReadyPipelines();
    progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    const bool observeEveryCycle = vuPipelineOccupancyEnabled();
    while (m_cycle < targetCycle)
    {
        // Without PATH1 or the per-tick observer, only a ready queue entry
        // can change state between instruction issues. Keep its exact tick.
        if (!observeEveryCycle && !m_xgkick.active && targetCycle - m_cycle > 1u)
        {
            uint64_t next = targetCycle;
            const uint64_t first = m_cycle + 1u;
            if (m_fdiv.valid)
                next = std::min(next, m_fdiv.readyCycle);
            const auto scan = [&](const auto &entries) {
                for (const auto &entry : entries)
                {
                    if (!entry.valid)
                        continue;
                    next = std::min(next, entry.readyCycle);
                    if (next <= first)
                        return false; // Already due: do the existing dense tick.
                }
                return true;
            };
            if (next > first && scan(m_flagPipeline) && scan(m_efu) &&
                scan(m_storePipeline) && scan(m_vfWritePipeline) &&
                scan(m_viWritePipeline) && scan(m_accWritePipeline))
            {
                m_cycle = next - 1u;
                m_state.cycles = m_cycle;
            }
        }
        advanceOneCycle(); // Existing commit/store/flag/PATH1 ordering at boundary.
    }
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active)
        return true;
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            return true;
    for (const FlagPipelineEntry &entry : m_flagPipeline)
        if (entry.valid)
            return true;
    for (const PendingStore &store : m_storePipeline)
        if (store.valid)
            return true;
    for (const PendingVfWrite &write : m_vfWritePipeline)
        if (write.valid)
            return true;
    for (const PendingViWrite &write : m_viWritePipeline)
        if (write.valid)
            return true;
    for (const PendingAccWrite &write : m_accWritePipeline)
        if (write.valid)
            return true;
    return false;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
        advanceOneCycle();
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((access.lanes & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_vfReady[access.reg][component]);
            }
        }
    }

    // Reads from both halves contribute to the same maximum. VI0 is constant.
    uint32_t viReads = (decoded.upperUsage.viRead | decoded.lowerUsage.viRead) & ~1u;
    while (viReads != 0u)
    {
        const auto reg = std::countr_zero(viReads);
        ready = std::max(ready, m_viReady[reg]);
        viReads &= viReads - 1u;
    }

    const uint32_t accReads = decoded.upperUsage.accRead | decoded.lowerUsage.accRead;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((accReads & laneForComponent(component)) != 0u)
            ready = std::max(ready, m_accReady[component]);
    }

    if ((decoded.lowerUsage.pipeline == PipelineFdiv || decoded.lowerUsage.waitQ) && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[lowerWrite.reg][component] = m_cycle + latency;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[upperWrite.reg][component] = m_cycle + latency;
        }
    }

    uint32_t viWrites = decoded.lowerUsage.viWrite & ~1u;
    const uint32_t viLatency = decoded.lowerUsage.viLatency != 0u
        ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency;
    while (viWrites != 0u)
    {
        const auto reg = std::countr_zero(viWrites);
        m_viReady[reg] = m_cycle + viLatency;
        viWrites &= viWrites - 1u;
    }
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
            m_accReady[component] = m_cycle + kAccForwardLatency;
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
    case 0x7E:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x79: // ERSQRT
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7D: // EATAN
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x7C: // ESIN
            usage.latency = 29u;
            break;
        case 0x7E: // EEXP
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;

    if (research_vu_idle_boundary::enabled() && m_unit == Unit::VU1 &&
        codeSize == 16384u && pairCount == 2048u)
    {
        research_vu_idle_boundary::cache.build(this, vuCode, memory, generation,
            [&](uint32_t index)
            {
                const auto &pair = m_decodedCodeCache[index];
                const uint32_t op = (pair.lower >> 25u) & 0x7fu;
                research_vu_idle_boundary::Node node;
                node.boundary = pair.upperUsage.reserved || pair.lowerUsage.reserved ||
                    pair.eBit || pair.dBit || pair.tBit ||
                    pair.lowerUsage.pipeline == PipelineXgkick ||
                    (!pair.iBit && (op == 0x24u || op == 0x25u));
                node.branch = !pair.iBit && pair.lowerUsage.pipeline == PipelineBranch && !node.boundary;
                int32_t immediate = static_cast<int32_t>(pair.lower & 0x7ffu);
                if ((immediate & 0x400) != 0) immediate -= 0x800;
                node.target = static_cast<uint16_t>((int32_t(index) + 1 + immediate) & 2047);
                return node;
            });
    }
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    ps2x::research::vu1::shadow::cancelPrediction(this, "stop on a reserved instruction");
    std::ostringstream message;
    message << "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
            << " reserved " << (upper ? "upper" : "lower")
            << "] cycle=" << m_cycle
            << " pc=0x" << std::hex << m_state.pc
            << " instruction=0x" << instruction << std::dec;
    m_stopRequested = true;
    if (ps2x::iop::research::strictUnimplemented)
        throw ps2x::iop::research::UnimplementedService(message.str());
    RUNTIME_ERROR(message.str() << '\n');
}

#include "ps2_vu_fmac.h" // Ps2VuFmacState/Ps2VuFmacCalculate for the generated VU0 block
#include "form13_simd.h" // private Form13 SSE2 kernel (CLAUDE1)

namespace ps2x::research::vu0
{
    // Test evidence only (plain scalar, extern-readable like shadow::replayedPrograms):
    // number of admitted whole runs of the generated VU0 matrix block 0x00..0x87.
    inline uint64_t matrixAotHits = 0;
}

namespace ps2x::research::vu0
{
    // Test evidence only: admitted whole runs of the generated 13-pair VU0 blocks 0x88/0xcd0.
    inline uint64_t form13AotHits = 0;
}

namespace
{
    thread_local VU1Interpreter *freshSchedulerOwner = nullptr;
}

VU1Interpreter::StopReason VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    if (m_unit == Unit::VU1 && research_vu_time_model_b::activeOwner != nullptr)
        throw ps2x::iop::research::UnimplementedService("VU1 time model B: reentrant execute");
    resetScheduler();
    if (m_unit == Unit::VU1) ps2x::research::vu1::shadow::pendingOwner = this;
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    // One call only. resume() never arms a ticket.
    freshSchedulerOwner = this;
    return run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

VU1Interpreter::StopReason VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    if (m_unit == Unit::VU1 && research_vu_time_model_b::activeOwner != nullptr)
        throw ps2x::iop::research::UnimplementedService("VU1 time model B: reentrant resume");
    if (maxCycles == 0u && m_unit == Unit::VU1)
        ps2x::research::vu1::shadow::cancelPrediction(this, "start MSCNT");
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    if (maxCycles == 0u && m_unit == Unit::VU1) ps2x::research::vu1::shadow::pendingOwner = this; // MSCNT
    return run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

VU1Interpreter::StopReason VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    const bool freshExecute = freshSchedulerOwner == this;
    freshSchedulerOwner = nullptr;
    const bool freshScheduler = m_unit == Unit::VU0 && freshExecute;
    const uint32_t entryPc = m_state.pc;
    const bool idlePrefix = m_unit == Unit::VU1 && research_vu_idle_prefix::owner == this;
    const auto prefixBoundary = [&]()
    {
        // In particular, even an entry commit or pipeline drain is forbidden
        // for a zero-length prefix. Active PATH1 can submit from any advance.
        if (m_unit != Unit::VU1 || m_xgkick.active || m_programEnded || m_stopRequested ||
            m_state.cycles != m_cycle || m_state.ebit || m_state.haltAfterDelaySlot || m_state.stoppedByD ||
            m_state.stoppedByT || m_pendingHaltD || m_pendingHaltT ||
            !vuCode || !vuData || codeSize != 16384u || dataSize != 16384u ||
            (m_state.pc & 7u) != 0u || m_state.pc > codeSize - 8u)
            return true;
        uint32_t lower, upper;
        std::memcpy(&lower, vuCode + m_state.pc, sizeof(lower));
        std::memcpy(&upper, vuCode + m_state.pc + sizeof(lower), sizeof(upper));
        // M is conservatively fenced too. Under I, the entire lower word is
        // immediate data and must never be classified as a lower opcode.
        if ((upper & 0x78000000u) != 0u)
            return true;
        const bool immediate = (upper & 0x80000000u) != 0u;
        if (!immediate)
        {
            const uint32_t op = (lower >> 25u) & 0x7fu;
            const uint32_t special = (lower & 3u) | ((lower >> 4u) & 0x7cu);
            if (op == 0x40u && (lower & 0x3fu) >= 0x3cu &&
                (special == 0x68u || special == 0x69u || special == 0x6cu))
                return true;
        }
        // Reuse only a matching existing snapshot. No ensure/rebuild before
        // AOT: its literal-word guards may succeed without any pair cache.
        if (memory && vuCode == memory->getVU1Code() && m_decodedCodeCacheValid &&
            m_cachedVuCode == vuCode && m_cachedMemory == memory &&
            m_cachedCodeSize == codeSize &&
            m_cachedCodeGeneration == memory->getVU1CodeGeneration())
        {
            const auto &cached = m_decodedCodeCache[m_state.pc / 8u];
            if (cached.lower == lower && cached.upper == upper)
                return cached.upperUsage.reserved || (!immediate && cached.lowerUsage.reserved);
        }
        return decodeUpperUsage(upper).reserved ||
               (!immediate && decodeLowerUsage(lower).reserved);
    };
    const auto drainQuietPath1Prefix = [&](uint64_t prefixEnd) -> StopReason
    {
        // Ended program, PATH1 still transferring. Only ticks that cannot
        // parse a GIFtag, reach a tag end, submit, fail or complete are run
        // here; every such tick is left to the unchanged 8-cycle drain.
        const auto anyValid = [](const auto &entries)
        { return std::any_of(entries.begin(), entries.end(), [](const auto &v) { return v.valid; }); };
        if (m_unit != Unit::VU1 || !m_xgkick.active || m_stopRequested ||
            m_state.cycles != m_cycle || m_state.haltAfterDelaySlot || m_pendingHaltD || m_pendingHaltT ||
            !vuData || dataSize != 16384u || m_activeVuData != vuData || m_activeVuDataSize != dataSize ||
            m_activeGs != &gs || m_activeMemory != memory || vuPipelineOccupancyEnabled() ||
            m_fdiv.valid || anyValid(m_flagPipeline) || anyValid(m_efu) || anyValid(m_storePipeline) ||
            anyValid(m_vfWritePipeline) || anyValid(m_viWritePipeline) || anyValid(m_accWritePipeline))
            return StopReason::BudgetExhausted;
        while (m_cycle < prefixEnd)
        {
            // Credit 0: this tick only raises the credit. Credit 1: it moves
            // exactly one qword, which must be payload strictly inside the
            // already parsed tag. Anything else is an external boundary.
            if (m_xgkick.cycleCredit > 1u ||
                (m_xgkick.cycleCredit == 1u &&
                 (m_xgkick.currentTagEnd == 0u || m_xgkick.copiedBytes >= m_xgkick.currentTagEnd ||
                  m_xgkick.currentTagEnd - m_xgkick.copiedBytes <= 16u ||
                  m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)))
                break;
            ++m_cycle;
            m_state.cycles = m_cycle;
            progressXgkick();
        }
        return StopReason::BudgetExhausted;
    };
    if (idlePrefix && m_programEnded)
        return drainQuietPath1Prefix(m_cycle + maxCycles);
    const bool replayTailPrefix = [&]()
    {
        namespace shadow = ps2x::research::vu1::shadow;
        // The adapter deliberately has empty live queues. Only the timing
        // replay proves that every original pipeline commit has passed.
        if (!idlePrefix || maxCycles == 0u || shadow::trackingOwner != this || shadow::playingOwner != this ||
            shadow::pendingOwner != nullptr || !shadow::replayAdvanced || m_programEnded ||
            m_unit != Unit::VU1 || m_stopRequested || m_state.cycles != m_cycle ||
            m_state.stoppedByD || m_state.stoppedByT || !m_xgkick.active ||
            !vuData || dataSize != 16384u || m_activeVuData != vuData || m_activeVuDataSize != dataSize ||
            m_activeGs != &gs || m_activeMemory != memory ||
            m_xgkick.currentTagEnd == 0u || m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
            return false;
        const auto &p = shadow::prediction;
        // Exactly one consumed E and its delay, all pair/kick issues consumed.
        // Equality at the last commit is deliberately left to the normal drain.
        return p.pairCount >= 2u && p.issueOwner && p.issueOffsets && p.pairPcs &&
               p.prefixTerminalPair == p.pairCount - 2u && shadow::nextPair == p.pairCount &&
               shadow::nextKick == p.kickIssueCycles.size() && m_state.pc == p.end.pc &&
               m_cycle > p.startCycle && m_cycle > p.pipelineEndCycle && m_cycle < p.endCycle &&
               m_cycle >= p.issueBase &&
               m_cycle - p.issueBase > p.issueOffsets[p.pairCount - 1u];
    }();
    if (idlePrefix && !replayTailPrefix && prefixBoundary())
        return StopReason::BudgetExhausted;

    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
#include "ps2_vu0_form13.inc"
    // Form13 rejects pending writes and occupancy observations. With those
    // absent, the pair-entry commit and the exit drain have no work to do.
    if (m_unit == Unit::VU0 && (m_state.pc == 0x88u || m_state.pc == 0xcd0u) && tryVu0Form13(freshScheduler))
        return m_state.stoppedByD || m_state.stoppedByT ? StopReason::DebugHalt : StopReason::ProgramEnd;

    // Zero budget or an already ended program: no pair can issue. Empty
    // commits and PATH1 byte copies are rounding independent moves.
    std::optional<VuRoundingModeGuard> roundingMode;
    struct DeferredRounding
    {
        std::optional<VuRoundingModeGuard> *previous = deferredVuRounding;
        ~DeferredRounding() { deferredVuRounding = previous; }
    } deferredRounding;
    const bool deferForm13Rounding = m_unit == Unit::VU0 &&
        (m_state.pc == 0x88u || m_state.pc == 0xcd0u);
    if (maxCycles == 0u || m_programEnded || deferForm13Rounding)
        deferredVuRounding = &roundingMode;
    else
    {
        deferredVuRounding = nullptr;
        roundingMode.emplace();
    }
    bool timeModelBFallback = false;
    std::optional<research_vu_time_model_b::ProgramLease> timeModelBLease;
    if (m_unit == Unit::VU1)
    {
#include "ps2_vu1_time_model_b.inc"
#if defined(PS2X_VU1_DIRTY_COPY)
        // Software execution and the A replay can write VU data directly.
        // A successful B invocation returns before reaching this invalidation.
        ps2x::research::vu1::invalidateVu1WriteMask(memory, vuData);
#endif
    }
    StopReason reason = StopReason::BudgetExhausted;
    bool commitAtPairEntry = true;
    if (m_unit == Unit::VU1 && !timeModelBFallback)
    {
#include "ps2_vu1_microvu_shadow_start.inc"
    }
    // Preserve the original foreign-write check above BEFORE any tail tick.
    // No tag end, callback, new issue or end-state publication is allowed.
    if (replayTailPrefix)
        return drainQuietPath1Prefix(std::min<uint64_t>(budgetEnd,
            ps2x::research::vu1::shadow::prediction.endCycle));
    if (m_unit == Unit::VU1 && !timeModelBFallback)
    {
#include "ps2_vu1_microvu_adapter_play.inc"
    }
#include "ps2_vu0_matrix_whole.inc"
    bool firstVu0PairAfterReset = freshScheduler;
    const auto runPairs = [&](const auto &tryVu1Block)
    {
        while (m_cycle < budgetEnd && !m_stopRequested && !m_programEnded)
        {
            if (idlePrefix && prefixBoundary())
                break;
            if (commitAtPairEntry)
                commitReadyPipelines();
#if PS2X_RESEARCH_VU1_ENTRY_CAPTURE_1
            // Actual pair boundary after the original entry commit, before decode,
            // ready-cycle stalls, register snapshots or any instruction executes.
            if (m_unit == Unit::VU1 && ps2x::research::vu1::entrycapture::claim(
                    m_state.pc, memory, vuCode, codeSize, vuData, dataSize))
                ps2x::research::vu1::entrycapture::capture(*this, vuCode, codeSize, vuData, dataSize,
                    memory, m_cycle, budgetEnd, maxCycles, commitAtPairEntry, [&](std::ostream &output) {
            ps2x::research::ObservationWriter w(output);
            w.value("schema", 1);
            w.value("currentUpperInstruction", m_currentUpperInstruction);
            w.scalar("viBranchBackupValid", m_viBranchBackupValid);
            w.scalar("viBranchBackupReg", m_viBranchBackupReg);
            w.scalar("viBranchBackupValue", m_viBranchBackupValue);
            w.scalar("activeVuDataSize", m_activeVuDataSize);
            // Alias categories are stable between separately allocated reference
            // and candidate fixtures. No host address enters any output.
            const auto alias = [](const void *actual, const void *expected) -> uint64_t {
                return actual == expected ? 1u : actual == nullptr ? 0u : 2u;
            };
            w.value("owner.data", alias(m_activeVuData, vuData));
            w.value("owner.gs", alias(m_activeGs, &gs));
            w.value("owner.memory", alias(m_activeMemory, memory));
            w.value("owner.dataSizeMatches", m_activeVuDataSize == dataSize);
            const auto slots = [&](const char *name, const auto &entries, auto entryWriter) {
                w.value(std::string(name) + ".slots", entries.size());
                for (size_t i = 0; i != entries.size(); ++i)
                    entryWriter(std::string(name) + '.' + std::to_string(i), entries[i]);
            };
            slots("allFlags", m_flagPipeline, [&](const std::string &key, const auto &v) {
                w.scalar(key + ".valid", v.valid); w.scalar(key + ".readyCycle", v.readyCycle);
                w.scalar(key + ".issueCycle", v.issueCycle); w.scalar(key + ".mac", v.mac);
                w.scalar(key + ".status", v.status); w.scalar(key + ".extraSticky", v.extraSticky);
                w.scalar(key + ".clip", v.clip); w.scalar(key + ".writesMac", v.writesMac);
                w.scalar(key + ".writesStatus", v.writesStatus); w.scalar(key + ".writesSticky", v.writesSticky);
                w.scalar(key + ".writesClip", v.writesClip);
            });
            const auto scalar = [&](const std::string &key, const auto &v) {
                w.scalar(key + ".valid", v.valid); w.scalar(key + ".readyCycle", v.readyCycle);
                w.scalar(key + ".value", v.value); w.scalar(key + ".statusDi", v.statusDi);
            };
            scalar("allFdiv", m_fdiv);
            slots("allEfu", m_efu, scalar);
            slots("allStores", m_storePipeline, [&](const std::string &key, const auto &v) {
                w.scalar(key + ".valid", v.valid); w.scalar(key + ".readyCycle", v.readyCycle);
                w.scalar(key + ".address", v.address); w.scalar(key + ".laneMask", v.laneMask);
                for (size_t lane = 0; lane != 4; ++lane)
                    w.scalar(key + ".words." + std::to_string(lane), v.words[lane]);
            });
            slots("allVfWrites", m_vfWritePipeline, [&](const std::string &key, const auto &v) {
                w.scalar(key + ".valid", v.valid); w.scalar(key + ".readyCycle", v.readyCycle);
                w.scalar(key + ".sequence", v.sequence); w.scalar(key + ".reg", v.reg);
                w.scalar(key + ".laneMask", v.laneMask);
                for (size_t lane = 0; lane != 4; ++lane)
                    w.scalar(key + ".value." + std::to_string(lane), v.value[lane]);
            });
            slots("allViWrites", m_viWritePipeline, [&](const std::string &key, const auto &v) {
                w.scalar(key + ".valid", v.valid); w.scalar(key + ".readyCycle", v.readyCycle);
                w.scalar(key + ".sequence", v.sequence); w.scalar(key + ".reg", v.reg);
                w.scalar(key + ".value", v.value);
            });
            slots("allAccWrites", m_accWritePipeline, [&](const std::string &key, const auto &v) {
                w.scalar(key + ".valid", v.valid); w.scalar(key + ".readyCycle", v.readyCycle);
                w.scalar(key + ".sequence", v.sequence); w.scalar(key + ".laneMask", v.laneMask);
                w.scalar(key + ".overflow", v.overflow);
                for (size_t lane = 0; lane != 4; ++lane)
                    w.scalar(key + ".value." + std::to_string(lane), v.value[lane]);
            });
            const auto &x = m_xgkick;
            w.scalar("allXgkick.active", x.active); w.scalar("allXgkick.sourceAddress", x.sourceAddress);
            w.scalar("allXgkick.totalBytes", x.totalBytes); w.scalar("allXgkick.copiedBytes", x.copiedBytes);
            w.scalar("allXgkick.currentTagEnd", x.currentTagEnd); w.scalar("allXgkick.cycleCredit", x.cycleCredit);
            w.scalar("allXgkick.issueCycle", x.issueCycle); w.scalar("allXgkick.currentTagEop", x.currentTagEop);
            if (x.copiedBytes > x.packet.size()) throw std::logic_error("Invalid XGKICK prefix");
            w.bytes("allXgkick.packetPrefix", x.packet.data(), x.copiedBytes);
            w.bytes("allXgkick.packetStorage", x.packet.data(), x.packet.size());
            w.scalar("decodeCache.valid", m_decodedCodeCacheValid);
            w.scalar("decodeCache.codeSize", m_cachedCodeSize);
            w.scalar("decodeCache.generation", m_cachedCodeGeneration);
            w.value("decodeCache.codeAlias", alias(m_cachedVuCode, vuCode));
            w.value("decodeCache.memoryAlias", alias(m_cachedMemory, memory));

                });
#endif

            if (m_state.pc + 8u > codeSize)
            {
                reason = StopReason::InvalidCode;
                break;
            }

            // execute() reset the scheduler. No instruction has issued on this first pair.
            const bool freshVu0Entry = firstVu0PairAfterReset && m_state.pc == entryPc;
            firstVu0PairAfterReset = false;

            if (tryVu1Block())
                continue;

            if (m_unit == Unit::VU0 && (m_state.pc == 0x88u || m_state.pc == 0xcd0u) && tryVu0Form13(false))
            {
                programEnded = true; // E pair and delay slot are part of the block
                break;
            }
            // Form13 installs its own MXCSR policy. The fallback still needs the CRT guard.
            if (deferForm13Rounding && !roundingMode)
                roundingMode.emplace();
            if (m_unit == Unit::VU0 && m_state.pc == 0u && tryVu0MatrixWhole(freshVu0Entry))
            {
                programEnded = true; // E pair and delay slot are part of the block
                break;
            }
            if (m_unit == Unit::VU0 && (m_state.pc == 0x00f0u || m_state.pc == 0x0348u || m_state.pc == 0x04b0u) &&
                ps2x::research::vu0::hotblocks::enabled())
            {
#include "ps2_vu0_hot_blocks.inc"
                if (tryVu0HotBlocks(freshVu0Entry)) break;
            }
            const DecodedInstructionPair decoded = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
            if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
            {
                reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
                break;
            }

            uint64_t readyCycle = calculatePairReadyCycle(decoded);
            while (readyCycle > m_cycle)
            {
                if (readyCycle >= budgetEnd)
                {
                    advanceTo(budgetEnd);
                    break;
                }
                advanceTo(readyCycle);
                readyCycle = calculatePairReadyCycle(decoded);
            }
            if (m_cycle >= budgetEnd)
                break;

            uint8_t writtenVi = 0u;
            int32_t oldVi = 0;
            const uint32_t viWrites = decoded.lowerUsage.viWrite & ~1u;
            if (viWrites != 0u)
            {
                writtenVi = static_cast<uint8_t>(std::countr_zero(viWrites));
                oldVi = m_state.vi[writtenVi];
            }

            const VfAccess upperWrite = decoded.upperUsage.vfWrite;
            const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
            const bool hasUpperWrite = upperWrite.reg != 0u;
            const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
            const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
            float oldUpperVf[4]{};
            float newUpperVf[4]{};
            float oldLowerVf[4]{};
            float newLowerVf[4]{};
            float oldAcc[4]{};
            float newAcc[4]{};
            const uint8_t oldAccOverflow = m_state.accOverflow;
            if (hasUpperWrite)
                std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
            if (hasDistinctLowerWrite)
                std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
            if (decoded.upperUsage.accWrite != 0u)
                std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

            if (decoded.iBit)
            {
                execUpper(decoded.upper);
                float immediate = 0.0f;
                std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
                m_state.i = m_unit == Unit::VU0 ? immediate : normalizeOperand(immediate);
            }
            else if (decoded.upperVfShadowReg != 0u)
            {
                float oldVf[4]{};
                float upperVf[4]{};
                std::memcpy(oldVf,
                            m_state.vf[decoded.upperVfShadowReg],
                            sizeof(oldVf));
                execUpper(decoded.upper);
                std::memcpy(upperVf,
                            m_state.vf[decoded.upperVfShadowReg],
                            sizeof(upperVf));
                std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                            oldVf,
                            sizeof(oldVf));
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
                std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                            upperVf,
                            sizeof(upperVf));
            }
            else
            {
                execUpper(decoded.upper);
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            }

            m_viBranchBackupValid = false;

            if (hasUpperWrite)
            {
                std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
                std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
                const uint32_t latency =
                    decoded.upperUsage.vfLatency != 0u
                        ? decoded.upperUsage.vfLatency
                        : decoded.upperUsage.latency;
                queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
            }
            if (hasDistinctLowerWrite)
            {
                std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
                std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
                const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                             ? decoded.lowerUsage.vfLatency
                                             : decoded.lowerUsage.latency;
                queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
            }
            if (decoded.upperUsage.accWrite != 0u)
            {
                std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
                const uint8_t newAccOverflow = m_state.accOverflow;
                std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
                m_state.accOverflow = oldAccOverflow;
                // ACC is forwarded to the next upper instruction. Its arithmetic
                // flags still use the normal four-cycle FMAC timeline.
                queueAccWrite(decoded.upperUsage.accWrite, newAcc, newAccOverflow,
                              kAccForwardLatency);
            }
            if (writtenVi != 0u)
            {
                const int32_t newVi = m_state.vi[writtenVi];
                m_state.vi[writtenVi] = oldVi;
                const uint32_t latency =
                    decoded.lowerUsage.viLatency != 0u
                        ? decoded.lowerUsage.viLatency
                        : decoded.lowerUsage.latency;
                queueViWrite(writtenVi, newVi, latency);
            }

            markPairWrites(decoded);
            if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
                recordViWriteForBranch(writtenVi, oldVi);

            m_state.vf[0][0] = 0.0f;
            m_state.vf[0][1] = 0.0f;
            m_state.vf[0][2] = 0.0f;
            m_state.vf[0][3] = 1.0f;
            m_state.vi[0] = 0;

            uint32_t nextPc = m_state.pc + 8u;
            if (nextPc >= codeSize)
                nextPc = 0u;
            m_state.pc = nextPc;

            if (m_state.branchPending)
            {
                if (m_state.branchDelay == 0u)
                {
                    m_state.pc = m_state.branchTarget & microAddressMask();
                    m_state.branchPending = false;
                }
                else
                {
                    --m_state.branchDelay;
                }
            }

            const bool dHalt = decoded.dBit && m_state.dBitEnabled;
            const bool tHalt = decoded.tBit && m_state.tBitEnabled;
            const bool haltBit = dHalt || tHalt;
            const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

            if (m_state.haltAfterDelaySlot)
            {
                m_state.stoppedByD = m_pendingHaltD;
                m_state.stoppedByT = m_pendingHaltT;
                programEnded = true;
            }
            else if (m_state.ebit)
                programEnded = true;
            else if (haltBit && !haltBranch)
            {
                m_state.stoppedByD = dHalt;
                m_state.stoppedByT = tHalt;
                programEnded = true;
            }
            else if (decoded.eBit)
                m_state.ebit = true;
            else if (haltBranch)
            {
                m_state.haltAfterDelaySlot = true;
                m_pendingHaltD = dHalt;
                m_pendingHaltT = tHalt;
            }

            // advanceOneCycle commits at the next cycle. Only PATH1 progress can
            // invoke an external callback afterwards; keep the entry scan then.
            commitAtPairEntry = m_xgkick.active;
            advanceOneCycle();
            if (programEnded)
                break;
        }
    };

#if !defined(PS2X_DISABLE_VU1_STATIC_AOT) || !PS2X_DISABLE_VU1_STATIC_AOT
    // Construct the VU1 AOT closures once per VU1 run. VU0 shares the pair loop.
    if (m_unit == Unit::VU1)
    {
#include "ps2_vu1_static_region13.inc"
#include "ps2_vu1_actual24f8.inc"
#include "ps2_vu1_actual0158.inc"
#include "ps2_vu1_actual_loop15.inc"
#include "ps2_vu1_actual_tail2170.inc"
#include "ps2_vu1_actual2908.inc"
#include "ps2_vu1_steady0158.inc"
#include "ps2_vu1_next29d8.inc"
#include "ps2_vu1_loop0158.inc"
#include "ps2_vu1_disp0028.inc"
#include "ps2_vu1_clipq1.inc"
#include "ps2_vu1_ret24f8.inc"
#include "ps2_vu1_clip28a0.inc"
#include "ps2_vu1_loop0c88.inc"
#include "ps2_vu1_loop1c90.inc"
#include "ps2_vu1_loop16c0.inc"
        const auto tryVu1Block = [&]() -> bool
        {
            switch (m_state.pc)
            {
            case 0x28u:
                if (try_disp0028_d0() || try_disp0028_d1() || try_disp0028_d2() || try_disp0028_d3()) return true;
                break;
            case 0xc88u:
                if (try_loop0c88_s0() || try_loop0c88_s1()) return true;
                break;
            case 0x16c0u:
                if (try_loop16c0_s0() || try_loop16c0_s1() || try_loop16c0_s2() || try_loop16c0_s3()) return true;
                break;
            case 0x1c90u:
                if (try_loop1c90_s0() || try_loop1c90_s1() || try_loop1c90_s2()) return true;
                break;
            case 0x24e8u:
                if (try_clipq1_s()) return true;
                break;
            case 0x24f8u:
                if (try_ret24f8_r0()) return true;
                break;
            case 0x28a0u:
                if (try_clip28a0_c0()) return true;
                break;
            default:
                break;
            }
            return tryLoop0158_0() || tryLoop0158_7() || tryLoop0158_13() ||
                   tryActualLoop15() || tryActual24f8() || tryActual0158() ||
                   tryActualTail2170() ||
                   tryActual2908() ||
                   trySteady0158_7() || trySteady0158_13() ||
                   tryNext29d8() ||
                   tryCompiledBlock();
        };
        runPairs(tryVu1Block);
    }
    else
#endif
    {
        runPairs([]() noexcept { return false; });
    }

    if (programEnded)
        m_programEnded = true;
    if (m_programEnded)
    {
        while (pipelinesPending() && m_cycle < budgetEnd && !m_stopRequested)
        {
            if (m_xgkick.active && !vuPipelineOccupancyEnabled() && !m_fdiv.valid &&
                std::none_of(m_flagPipeline.begin(), m_flagPipeline.end(), [](const auto &v) { return v.valid; }) &&
                std::none_of(m_efu.begin(), m_efu.end(), [](const auto &v) { return v.valid; }) &&
                std::none_of(m_storePipeline.begin(), m_storePipeline.end(), [](const auto &v) { return v.valid; }) &&
                std::none_of(m_vfWritePipeline.begin(), m_vfWritePipeline.end(), [](const auto &v) { return v.valid; }) &&
                std::none_of(m_viWritePipeline.begin(), m_viWritePipeline.end(), [](const auto &v) { return v.valid; }) &&
                std::none_of(m_accWritePipeline.begin(), m_accWritePipeline.end(), [](const auto &v) { return v.valid; }))
            {
                if (timeModelBFallback && m_xgkick.cycleCredit <= 1u && m_activeVuData &&
                    m_activeVuDataSize != 0u && m_xgkick.currentTagEnd <= XgkickPipeline::kBufferSize &&
                    m_xgkick.currentTagEnd > m_xgkick.copiedBytes &&
                    m_xgkick.currentTagEnd - m_xgkick.copiedBytes > 16u &&
                    ps2x::research::vu1::shadow::path1Source(this, m_activeVuData) == m_activeVuData)
                {
                    // Leave the last qword to progressXgkick: it can end a tag
                    // or publish PATH1 and run a synchronous external callback.
                    const uint32_t bytes = m_xgkick.currentTagEnd - m_xgkick.copiedBytes - 16u;
                    const uint64_t address = static_cast<uint64_t>(m_xgkick.sourceAddress) + m_xgkick.copiedBytes;
                    const uint32_t source = static_cast<uint32_t>(address % m_activeVuDataSize);
                    const uint64_t ticks = 2u * (bytes / 16u) - m_xgkick.cycleCredit;
                    uint8_t *const dest = m_xgkick.packet.data() + m_xgkick.copiedBytes;
                    const uint8_t *const input = m_activeVuData + source;
                    const uintptr_t dst = reinterpret_cast<uintptr_t>(dest);
                    const uintptr_t src = reinterpret_cast<uintptr_t>(input);
                    const bool disjoint = src <= dst ? dst - src >= bytes : src - dst >= bytes;
                    if ((bytes & 15u) == 0u && ticks <= budgetEnd - m_cycle &&
                        address <= UINT32_MAX - (bytes - 1u) && bytes <= m_activeVuDataSize - source && disjoint)
                    {
                        std::memcpy(dest, input, bytes);
                        m_xgkick.copiedBytes += bytes;
                        m_xgkick.cycleCredit = 0u;
                        m_cycle += ticks;
                        m_state.cycles = m_cycle;
                        if (m_cycle == budgetEnd)
                            continue;
                    }
                }
                do
                {
                    ++m_cycle;
                    m_state.cycles = m_cycle;
                    progressXgkick();
                    // A finish callback can create new queues. Never commit
                    // them on this same tick or carry empty admission over it.
                } while (m_xgkick.active && m_cycle < budgetEnd && !m_stopRequested);
            }
            else
                advanceOneCycle();
        }
    }
    const bool completed = m_programEnded && !pipelinesPending() && !m_stopRequested;
    if (timeModelBFallback && completed)
        ++research_vu_time_model_b::counters.fallbackCompleted;
    if (completed)
    {
        m_programEnded = false;
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    m_state.cycles = m_cycle;
    if (m_unit == Unit::VU1 && !timeModelBFallback)
    {
#include "ps2_vu1_microvu_shadow_exit.inc"
    }

    if (m_unit == Unit::VU1 && research_vu_idle_boundary::enabled())
    {
        auto &cache = research_vu_idle_boundary::cache;
        cache.safeSpan = 0u;
        if (m_unit == Unit::VU1 && memory && vuCode == memory->getVU1Code() &&
            vuData == memory->getVU1Data() && codeSize == 16384u && dataSize == 16384u &&
            !completed && !programEnded && !m_programEnded && !m_stopRequested &&
            reason == StopReason::BudgetExhausted &&
            !m_state.branchPending && !m_state.ebit && !m_state.haltAfterDelaySlot &&
            !m_pendingHaltD && !m_pendingHaltT && !m_xgkick.active &&
            m_decodedCodeCacheValid && cache.matches(this, vuCode, memory, memory->getVU1CodeGeneration()) &&
            m_cachedVuCode == vuCode && m_cachedMemory == memory && m_cachedCodeSize == codeSize &&
            m_cachedCodeGeneration == memory->getVU1CodeGeneration() &&
            (m_state.pc & 7u) == 0u && m_state.pc < codeSize)
        {
            cache.publishedPc = m_state.pc;
            cache.publishedCycle = m_state.cycles;
            const uint16_t distance = cache.distance[m_state.pc / 8u];
            // At budgetEnd the external pair has not issued yet. Each pair
            // consumes at least one cycle; ignored stalls only shorten this bound.
            if (distance != research_vu_idle_boundary::Cache::none)
                cache.safeSpan = distance;
            // Exact Original0158..0180 loop: SQI168 is the sole VI5
            // writer, VI6 stays fixed, IBNE178 reads the committed VI5 after
            // the VI1 writer170 and branches to0158 after NOP180. This is a
            // lower bound on real issues, not a predicted stall schedule.
            static constexpr uint32_t loopWords[]{
                0x81e7fb7du, 0x01e509bcu, 0x01850800u, 0x01e510bdu,
                0x81e5337du, 0x01e518beu, 0x80650b7cu, 0x01e5218bu,
                0x52062ffbu, 0x000002ffu, 0x8000033cu, 0x000002ffu};
            const uint32_t pc = m_state.pc;
            if (pc >= 0x158u && pc <= 0x178u &&
                !(pc == 0x178u && m_viBranchBackupValid &&
                  (m_viBranchBackupReg == 5u || m_viBranchBackupReg == 6u)) &&
                std::memcmp(vuCode + 0x158u, loopWords, sizeof(loopWords)) == 0 &&
                std::none_of(m_viWritePipeline.begin(), m_viWritePipeline.end(),
                             [](const auto &write) { return write.valid; }))
            {
                const auto canonical = [](int32_t value) { return value >= -32768 && value <= 32767; };
                const uintptr_t object = reinterpret_cast<uintptr_t>(this);
                const uintptr_t data = reinterpret_cast<uintptr_t>(vuData);
                const uintptr_t code = reinterpret_cast<uintptr_t>(vuCode);
                const auto overlap = [](uintptr_t a, size_t as, uintptr_t b, size_t bs)
                { return a <= b ? b - a < as : a - b < bs; };
                if (canonical(m_state.vi[1]) && canonical(m_state.vi[5]) &&
                    canonical(m_state.vi[6]) && canonical(m_state.vi[7]) &&
                    !overlap(object, sizeof(*this), data, dataSize) &&
                    !overlap(object, sizeof(*this), code, codeSize) &&
                    !overlap(code, codeSize, data, dataSize))
                {
                    const uint32_t delta = (uint32_t(uint16_t(m_state.vi[6])) -
                                            uint32_t(uint16_t(m_state.vi[5]))) & 0xffffu;
                    const uint32_t index = (pc - 0x158u) / 8u;
                    const uint64_t loopSpan = index < 3u
                        ? uint64_t(delta != 0u ? delta : 65536u) * 6u - index
                        : uint64_t(delta) * 6u + 6u - index;
                    cache.safeSpan = std::max(cache.safeSpan, loopSpan);
                }
            }

            // Exact Original20f8..2168 loop. Only2150 changes VI9 (+4,
            // int16); VI8 is invariant. SQ2158 clears the branch backup
            // before IBNE2160, and DIV2168 is its mandatory delay pair.
            static constexpr uint32_t loop20f8Words[]{
                0x09072000u, 0x01eb52eau, 0x81cc137cu, 0x01c049dcu,
                0x10042001u, 0x01ea417cu, 0x022937f5u, 0x002049dfu,
                0x01e93a7cu, 0x002101beu, 0x01eb3accu, 0x01e05a10u,
                0x0a274804u, 0x01c0631cu, 0x03e957fbu, 0x002009a1u,
                0x81ea1b7cu, 0x01e91abeu, 0x81c92b3cu, 0x01e9214bu,
                0x03c967feu, 0x01f05abeu, 0x10094804u, 0x01f012e9u,
                0x03c937f4u, 0x01e0421fu, 0x520947f2u, 0x00203250u,
                0x81e503bcu, 0x01e6397du};
            const uint32_t loop20f8Pc = m_state.pc;
            if (loop20f8Pc >= 0x20f8u && loop20f8Pc <= 0x2160u &&
                !(loop20f8Pc == 0x2160u && m_viBranchBackupValid &&
                  (m_viBranchBackupReg == 8u || m_viBranchBackupReg == 9u)) &&
                std::memcmp(vuCode + 0x20f8u, loop20f8Words, sizeof(loop20f8Words)) == 0 &&
                std::none_of(m_viWritePipeline.begin(), m_viWritePipeline.end(),
                             [](const auto &write) { return write.valid; }))
            {
                const auto canonical = [](int32_t value) { return value >= -32768 && value <= 32767; };
                const uintptr_t object = reinterpret_cast<uintptr_t>(this);
                const uintptr_t data = reinterpret_cast<uintptr_t>(vuData);
                const uintptr_t code = reinterpret_cast<uintptr_t>(vuCode);
                const auto overlap = [](uintptr_t a, size_t as, uintptr_t b, size_t bs)
                { return a <= b ? b - a < as : a - b < bs; };
                if (canonical(m_state.vi[2]) && canonical(m_state.vi[3]) &&
                    canonical(m_state.vi[4]) && canonical(m_state.vi[7]) &&
                    canonical(m_state.vi[8]) && canonical(m_state.vi[9]) &&
                    !overlap(object, sizeof(*this), data, dataSize) &&
                    !overlap(object, sizeof(*this), code, codeSize) &&
                    !overlap(code, codeSize, data, dataSize))
                {
                    const uint32_t delta = (uint32_t(uint16_t(m_state.vi[8])) -
                                            uint32_t(uint16_t(m_state.vi[9]))) & 0xffffu;
                    const uint32_t index = (loop20f8Pc - 0x20f8u) / 8u;
                    // Before2150 the first comparison follows an increment.
                    // Keep delta0 (a full16384-trip wrap) on the old CFG path.
                    // At2158/2160 the increment has already committed; delta0
                    // means fallthrough after only3/2 remaining issues.
                    if ((delta & 3u) == 0u && (delta != 0u || index >= 12u))
                    {
                        const uint64_t iterations = delta / 4u;
                        const uint64_t loopSpan = index <= 11u
                            ? iterations * 15u - index
                            : iterations * 15u + 15u - index;
                        cache.safeSpan = std::max(cache.safeSpan, loopSpan);
                    }
                }
            }
        }
    }
    if (m_stopRequested)
        return StopReason::ReservedInstruction;
    if (completed)
        return (m_state.stoppedByD || m_state.stoppedByT)
                   ? StopReason::DebugHalt
                   : StopReason::ProgramEnd;
    return reason;
}
