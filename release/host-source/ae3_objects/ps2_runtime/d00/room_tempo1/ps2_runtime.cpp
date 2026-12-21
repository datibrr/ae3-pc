#include "ae3_achievements.h"
#define PS2X_RESEARCH_D1_VU_REGISTER_BOUNDARIES 1
#include "ps2_runtime.h"
#include "gs_transfer_binding.h"
#include "d1_worker_overlap.h"
#include "host_field_pause.h"
#include "host_frame_aspect.h"
#include <chrono>
#include <cstdio>
#include "../../d11/ps2_vu1_gif_owner.cpp"
#include "../../d02/d1_mscal_binding.h"
#include "../../d12/vu1_dirty_write_mask.h"
#include <charconv>
#include "d1_worker_overlap.inc"

// Defined by the isolated B Core adapter; no public class/ABI changes.
extern bool ps2xVu1TimeModelBEnabled();
#include "research/ae3_warm_checkpoint.h"
#if PS2X_VERIFIED_COPIED_LOOKUP
#include "copied_lookup_provider.h"
#endif
#include "ps2x/guest_timing.h"
#include "runtime/ps2_hardware_route.h"
#include "ps2_log.h"
#include "ps2_ipu_init_state.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "gs/gs_nocard_snapshot.h"
#include "gs/gs_pixel_witness.h"
#define PS2X_RESEARCH_PRESENTATION_PROVENANCE_1 1
#include "gs/gs_presentation_provenance.h"
#include "gs_presentation_copy_result.h"
#include "gs_terminal_presentation.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2_sio2_host.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2x/iop/research_failure.h"
#if defined(_WIN32) && !defined(NO_STRICT)
#define NO_STRICT
#endif
#include "research/ae3_frame_cost_hooks.h"

#include <cstdio>
#include <bit>
#include <exception>
#include <optional>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <vector>
#include "research/ae3_tempo_session.h"
#include "ps2x/research_observation.h"
#if defined(_WIN32) && defined(AE3_HOST_GLFW_PAD_PROBE)
#include "host_glfw_pad_probe.h"
#define GLFW_INCLUDE_NONE
#include "external/glfw/include/GLFW/glfw3.h"
#undef GLFW_INCLUDE_NONE
#include <iomanip>
#endif


// Opt-in diagnostic only. Existing game/device state and scheduling are untouched.
// Blobs are deduplicated by exact bytes; the offline index adds SHA256 hashes.
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
__declspec(noinline) static void recordG4Observation(const void *owner, const char *event,
                         uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                         const uint8_t *bytes, uint32_t size) noexcept
{
    // Optional late window: completed continuing-loop edges since the first
    // private mount. Zero preserves the original mount-start capture.
    static const uint64_t afterLoops = []() -> uint64_t
    {
        const char *value = std::getenv("PS2X_RESEARCH_G4_AFTER_LOOPS");
        if (!value)
            return 0u;
        uint64_t result = 0u;
        if (*value)
        {
            for (const char *p = value; *p; ++p)
            {
                if (*p < '0' || *p > '9' || result > 100000u)
                    return std::numeric_limits<uint64_t>::max();
                result = result * 10u + static_cast<unsigned>(*p - '0');
                if (result > 1000000u)
                    return std::numeric_limits<uint64_t>::max();
            }
            return result;
        }
        return std::numeric_limits<uint64_t>::max();
    }();
    if (afterLoops == std::numeric_limits<uint64_t>::max())
        return; // Invalid diagnostic setting cannot change guest execution.
    struct Recorder
    {
        std::mutex mutex;
        std::atomic<bool> failed{false};
        std::ofstream events;
        std::filesystem::path directory;
        std::map<std::vector<uint8_t>, uint64_t> blobs;
        uint64_t sequence = 0;
        uint64_t storedBytes = 0;
        uint64_t completedLoops = 0;
    };
    static Recorder recorder;
    if (recorder.failed.load(std::memory_order_relaxed))
        return;
    try
    {
        std::lock_guard<std::mutex> lock(recorder.mutex);
        if (recorder.failed.load(std::memory_order_relaxed))
            return;
        if (std::strcmp(event, "trace_armed") == 0)
        {
            if (!recorder.directory.empty())
                return; // Keep the first valid private mount, including while waiting.
            const auto &host = PS2Runtime::getIoPaths().hostRoot;
            if (!host.is_absolute() || host.filename() != "host")
                return;
            recorder.directory = host.parent_path() / "g4_sol2";
            if (afterLoops != 0u)
                return; // No trace files or blob work before the requested edge.
        }
        if (std::strcmp(event, "trace_loop_completed") == 0)
        {
            if (afterLoops == 0u || recorder.directory.empty() ||
                recorder.completedLoops >= afterLoops)
                return;
            if (++recorder.completedLoops != afterLoops)
                return;
            // a=count, b=thread id, c=SP, d=0. This is not a pipeline-idle claim.
            c = b;
            b = a;
            a = recorder.completedLoops;
            event = "trace_window_armed";
        }
        if (!recorder.events.is_open())
        {
            if (std::strcmp(event, "trace_armed") != 0 &&
                std::strcmp(event, "trace_window_armed") != 0)
                return;
            std::filesystem::create_directories(recorder.directory);
            if (std::filesystem::exists(recorder.directory / "events.jsonl"))
                throw std::runtime_error("G4 trace needs a fresh runner output directory");
            recorder.events.open(recorder.directory / "events.jsonl", std::ios::binary);
            if (!recorder.events)
                throw std::runtime_error("Cannot open private G4 trace");
        }
        else if (std::strcmp(event, "trace_armed") == 0)
            return; // Preserve the first private output directory across ELF remounts.
        if (recorder.sequence >= 65536u || size > 2u * 1024u * 1024u)
        {
            recorder.events << "{\"event\":\"trace_truncated\",\"reason\":\"bounded diagnostic limit\"}\n";
            recorder.events.flush();
            recorder.failed.store(true, std::memory_order_relaxed);
            return;
        }
        uint64_t blob = 0;
        if (size != 0u)
        {
            if (!bytes)
                throw std::runtime_error("Null G4 diagnostic payload");
            std::vector<uint8_t> value(bytes, bytes + size);
            const auto found = recorder.blobs.find(value);
            if (found != recorder.blobs.end())
                blob = found->second;
            else
            {
                if (recorder.storedBytes + size > 16u * 1024u * 1024u)
                {
                    recorder.events << "{\"event\":\"trace_truncated\",\"reason\":\"unique blob budget\"}\n";
                    recorder.events.flush();
                    recorder.failed.store(true, std::memory_order_relaxed);
                    return;
                }
                blob = static_cast<uint64_t>(recorder.blobs.size()) + 1u;
                std::ofstream output(recorder.directory / ("blob_" + std::to_string(blob) + ".bin"), std::ios::binary);
                output.write(reinterpret_cast<const char *>(value.data()), value.size());
                output.flush();
                if (!output)
                    throw std::runtime_error("Cannot commit private G4 blob");
                recorder.storedBytes += value.size();
                recorder.blobs.emplace(std::move(value), blob);
            }
        }
        recorder.events << "{\"seq\":" << ++recorder.sequence
                        << ",\"owner\":\"" << std::hex << reinterpret_cast<uintptr_t>(owner) << std::dec
                        << "\",\"event\":\"" << event << "\",\"a\":" << a << ",\"b\":" << b
                        << ",\"c\":" << c << ",\"d\":" << d << ",\"blob\":" << blob
                        << ",\"bytes\":" << size << "}\n";
        recorder.events.flush();
        if (!recorder.events)
            throw std::runtime_error("Cannot commit private G4 event");
    }
    catch (...)
    {
        recorder.failed.store(true, std::memory_order_relaxed);
        std::fprintf(stderr, "[g4-sol2] diagnostic disabled after output failure; no device result substituted\n");
    }
}
#endif

bool ps2xResearchG4Enabled() noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    static const bool enabled = []()
    {
        const char *value = std::getenv("PS2X_RESEARCH_G4_TRACE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
#else
    return false;
#endif
}

void ps2xResearchG4Observe(const void *owner, const char *event,
                         uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                         const uint8_t *bytes, uint32_t size) noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    if (ps2xResearchG4Enabled() && owner)
        recordG4Observation(owner, event, a, b, c, d, bytes, size);
#else
    (void)owner; (void)event; (void)a; (void)b; (void)c; (void)d; (void)bytes; (void)size;
#endif
}


extern "C" void ps2xResearchVuBoundaryConfigure(PS2Runtime*) noexcept;
extern "C" void ps2xResearchVuBoundaryExecutorBegin(PS2Runtime*) noexcept;
extern "C" bool ps2xResearchVuBoundaryIsExecutor(PS2Runtime*) noexcept;
extern "C" void ps2xResearchVuBoundaryFinish(PS2Runtime*,uint32_t) noexcept;
extern "C" void ps2xResearchVuBoundaryRunBegin(PS2Runtime*,uint32_t) noexcept;
extern "C" void ps2xResearchVuBoundaryRunEnd(PS2Runtime*,uint64_t,uint64_t,uint32_t,uint32_t) noexcept;
extern "C" void ps2xResearchEeVuMemoryAccess(PS2Runtime*,uint64_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint64_t,uint64_t) noexcept;
extern "C" void ps2xResearchVuBoundaryVif(PS2Memory*,uint32_t,uint32_t,uint32_t) noexcept;
namespace {
struct ResearchVuAccessCopy { uint32_t pc=0u, identity=0u; uint64_t tick=0u; uint32_t busy=0u; };
ResearchVuAccessCopy researchVuAccessCopy(PS2Runtime *runtime,EeScheduler *scheduler,
    PS2Memory &memory,uint8_t *rdram,R5900Context *ctx) noexcept
{
    if(!ps2xResearchVuBoundaryIsExecutor(runtime))return {};
    return {ctx?ctx->pc:0u,(ctx?1u:0u)|(scheduler && ctx && scheduler->currentContext()==ctx?2u:0u)|
        (scheduler && scheduler->isExecutingGuest()?4u:0u)|(rdram==memory.getRDRAM()?8u:0u),
        memory.gs().vsyncTick.load(std::memory_order_relaxed),runtime->vu1Busy()?1u:0u};
}
uint32_t researchVuStopFlags(const VU1State &state) noexcept
{return (state.ebit?1u:0u)|(state.stoppedByD?2u:0u)|(state.stoppedByT?4u:0u);}

bool useDirectScratchpad(PS2Runtime *runtime, uint32_t address, uint32_t alignmentMask) noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    static const bool enabled = []()
    {
        const char *flag = std::getenv("PS2X_RESEARCH_SPR_DIRECT");
        return flag && std::strcmp(flag, "1") == 0;
    }();
    static_assert(PS2_SCRATCHPAD_BASE % 16u == 0u && PS2_SCRATCHPAD_SIZE % 16u == 0u);
    return enabled && (address & alignmentMask) == 0u && ps2IsScratchpadAddress(address) &&
           !ps2xResearchVuBoundaryIsExecutor(runtime);
#else
    (void)runtime; (void)address; (void)alignmentMask;
    return false;
#endif
}
}

// Runtime-only experiment for the FUN_003ba568 inner loop (CLAUDE2, 03.12.2026). Both switches are
// resolved once and default to off; off leaves every path byte-for-byte as before.
#include "form13_simd.h"
#include "ps2_vu_fmac.h"
namespace ae3_ba568_direct
{
bool envOn(const char *name) noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    const char *value = std::getenv(name);
    return value && std::strcmp(value, "1") == 0;
#else
    (void)name;
    return false;
#endif
}
// The VU core's Form13 kernel declines while per-cycle occupancy recording is on; so does this path.
bool form13Enabled() noexcept
{
    static const bool enabled = envOn("PS2X_RESEARCH_VU0_FORM13_DIRECT") &&
                                !envOn("PS2X_RESEARCH_VU_PIPELINE_OCCUPANCY");
    return enabled;
}

// The exact pending-state query can be reused after a full run.
// A full run or core reset invalidates that result before mutating VU0.
std::atomic<uint64_t> vu0CleanEpoch{0};
struct Vu0CleanMark
{
    const PS2Runtime *owner = nullptr;
    uint64_t epoch = 0;
};
thread_local Vu0CleanMark vu0CleanMark;
inline void invalidateVu0Clean() noexcept { vu0CleanEpoch.fetch_add(1u, std::memory_order_relaxed); }
inline void markVu0Clean(const PS2Runtime *owner) noexcept { vu0CleanMark = {owner, vu0CleanEpoch.load(std::memory_order_relaxed)}; }
inline bool vu0KnownClean(const PS2Runtime *owner) noexcept
{
    return vu0CleanMark.owner == owner && vu0CleanMark.epoch == vu0CleanEpoch.load(std::memory_order_relaxed);
}

// Words and decode exactly as ps2_vu0_form13.inc (cd4d74dc) used by the release VU core.
#include "ps2_vu0_form13_direct_words.inc"
constexpr uint8_t kRegs0088[4] = {4u, 5u, 6u, 7u};
constexpr uint8_t kRegs0cd0[4] = {1u, 2u, 15u, 16u};
constexpr uint8_t kTarget[13] = {0u, 2u, 5u, 4u, 4u, 4u, 4u, 1u, 4u, 4u, 4u, 3u, 5u};
using Steps = std::array<Form13SimdStep, 11>;
consteval Steps decodeSteps(const uint32_t (&body)[26], const uint8_t (&registers)[4])
{
    Steps steps{};
    size_t index = 0u;
    for (size_t pair = 0u; pair < 13u; ++pair)
    {
        const uint32_t upper = body[2u * pair + 1u];
        const uint8_t target = kTarget[pair];
        if (target == 5u)
        {
            if (upper != 0x000002ffu)
                throw "Form13 no-write pair must be a NOP";
            continue;
        }
        const uint32_t function = upper & 63u;
        const uint32_t fd = (upper >> 6u) & 31u;
        const bool writesAcc = function >= 0x3cu;
        const uint32_t operation = writesAcc ? (fd << 2u) | (upper & 3u) : function;
        const bool multiply = operation >= 0x18u && operation <= 0x1bu;
        const bool multiplyAdd = operation >= 0x08u && operation <= 0x0bu;
        if (((upper >> 21u) & 15u) != 15u || (!multiply && !multiplyAdd) || writesAcc != (target == 4u) ||
            (!writesAcc && fd != registers[target]) || index == steps.size())
            throw "Unsupported Form13 FMAC step";
        steps[index++] = {static_cast<uint8_t>((upper >> 11u) & 31u), static_cast<uint8_t>((upper >> 16u) & 31u),
                          static_cast<uint8_t>(operation & 3u), target, multiplyAdd};
    }
    if (index != steps.size())
        throw "Incorrect Form13 FMAC step count";
    return steps;
}
constexpr Steps kSteps0088 = decodeSteps(kWords0088, kRegs0088);
constexpr Steps kSteps0cd0 = decodeSteps(kWords0cd0, kRegs0cd0);

// Same end state on ctx as copyVu0ContextToState + tryVu0Form13 + copyVu0StateToContext for an
// admitted entry (native gate: whole R5900Context byte-equal on the PAL captures 0088/0cd0).
constexpr std::array<uint8_t, 8> kDirectVfInputs{3, 8, 9, 10, 11, 12, 13, 14};

consteval bool coversDirectVfInputs(const Steps &steps, const uint8_t (&slots)[4])
{
    for (uint8_t slot : slots)
        if (slot == 0u)
            return false;
    for (const Form13SimdStep &step : steps)
        for (uint8_t operand : {step.left, step.right})
            if (operand != 0u &&
                std::find(std::begin(slots), std::end(slots), operand) == std::end(slots) &&
                std::find(kDirectVfInputs.begin(), kDirectVfInputs.end(), operand) == kDirectVfInputs.end())
                return false;
    return true;
}

static_assert(coversDirectVfInputs(kSteps0088, kRegs0088));
static_assert(coversDirectVfInputs(kSteps0cd0, kRegs0cd0));

bool tryForm13(uint32_t startPC, const uint8_t *vu0Code, R5900Context *ctx, uint32_t fbrst) noexcept
{
    const uint32_t *words = startPC == 0x88u ? kWords0088 : startPC == 0xcd0u ? kWords0cd0 : nullptr;
    if (!words || !vu0Code || std::memcmp(vu0Code + startPC, words, 104u) != 0)
        return false;
    const uint8_t *regs = startPC == 0x88u ? kRegs0088 : kRegs0cd0;
    ctx->vu0_fbrst = fbrst;
    alignas(16) float vf[32][4];
    for (uint8_t reg : kDirectVfInputs)
        _mm_storeu_ps(vf[reg], ctx->vu0_vf[reg]);
    vf[0][0] = vf[0][1] = vf[0][2] = 0.0f;
    vf[0][3] = 1.0f;
    Form13SimdIo io;
    for (uint32_t slot = 0; slot < 4u; ++slot)
    {
        std::memcpy(io.slots[slot].data(), &ctx->vu0_vf[regs[slot]], 16);
        io.regs[slot] = regs[slot];
    }
    io.vf = reinterpret_cast<const uint32_t (*)[4]>(vf);
    _mm_storeu_ps(reinterpret_cast<float *>(io.acc.data()), ctx->vu0_acc);
    io.accOverflow = ctx->vu0_acc_overflow;
    io.mac = ctx->vu0_mac_flags;
    io.status = ctx->vu0_status;
    {
        const Ps2VuForm13Rounding rounding;
        form13SimdBody(startPC == 0x88u ? kSteps0088 : kSteps0cd0, io);
    }
    for (uint32_t slot = 0; slot < 4u; ++slot)
        ctx->vu0_vf[regs[slot]] = _mm_loadu_ps(reinterpret_cast<const float *>(io.slots[slot].data()));
    ctx->vu0_acc = _mm_loadu_ps(reinterpret_cast<const float *>(io.acc.data()));
    ctx->vu0_acc_overflow = io.accOverflow;
    ctx->vu0_mac_flags = io.mac;
    ctx->vu0_status = static_cast<uint16_t>(io.status);
    alignas(16) uint32_t rWords[4];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
    ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(0x3F800000u | (rWords[0] & 0x007FFFFFu))));
    ctx->vu0_clip_flags2 = ctx->vu0_clip_flags;
    ctx->vu0_pc = startPC + 104u;
    ctx->vu0_tpc = startPC + 104u;
    ctx->vu0_vpu_stat = ctx->vu0_vpu_stat & 0xFF00u;
    ctx->vu0_vpu_stat2 = 0u;
    ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    ctx->vi[0] = 0;
    return true;
}
}

namespace
{
// Private EU diagnostic, deliberately CPP-only. No guest state is written.
bool ae3LabTraceEnabled() noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    static const bool enabled = [] {
        const char *v = std::getenv("PS2X_RESEARCH_AKIELAB_TRACE");
        return v && std::strcmp(v, "1") == 0;
    }();
    return enabled;
#else
    return false;
#endif
}

int ae3LabTarget(uint32_t source, uint32_t target, uint32_t next) noexcept
{
    if (source == 0x2809e0u && target == 0x26caf8u && next == 0x2809e8u) return 0;
    if (source == 0x280a90u && target == 0x26845cu && next == 0x280a98u) return 1;
    if (source == 0x2688d0u && target == 0x3b48b0u && next == 0x2688d8u) return 2;
    return -1;
}

bool ae3LabRange(uint32_t address, uint32_t size) noexcept
{
    return address != 0u && (address & 3u) == 0u && size <= PS2_RAM_SIZE &&
           address <= PS2_RAM_SIZE - size;
}

uint32_t ae3LabWord(const uint8_t *ram, uint32_t address) noexcept
{
    uint32_t value;
    std::memcpy(&value, ram + address, sizeof(value));
    return value;
}

struct Ae3LabProvider
{
    uint32_t scene = 0u, callback = 0u, environment = 0u, model = 0u;
    uint32_t cull = 0u, cullCamera = 0u, draw = 0u, drawCamera = 0u;
    uint32_t header = 0u, payload = 0u, levels = 0u;
    uint32_t flags = 0u, flags34 = 0u, disabled20 = 0u, modelMaskLo = 0u, modelMaskHi = 0u;
    uint32_t envMaskLo = 0u, envMaskHi = 0u;
};

bool ae3LabReadProvider(const uint8_t *ram, int kind, uint32_t a0, uint32_t a1,
                        uint32_t a2, Ae3LabProvider &out) noexcept
{
    if (!ram || kind < 0 || kind > 2) return false;
    const auto word = [ram](uint32_t p) { return ae3LabWord(ram, p); };
    const uint32_t scene = word(0x635900u);
    if (!ae3LabRange(scene, 8u) || word(scene) != 0x6adca8u || ram[scene + 4u] != 1u)
        return false;
    // Preserve the small cap for the fully entered neutral view, not its intro.
    if (word(0x647bb0u) != 0x206250u) return false;
    const uint32_t manager = word(0x73fd48u);
    if (!ae3LabRange(manager, 4u)) return false;
    const uint32_t head = word(manager);
    if (!ae3LabRange(head, 12u)) return false;
    uint32_t node = word(head), previous = head;
    unsigned environments = 0u, matches = 0u;
    Ae3LabProvider candidate{};
    while (node != head)
    {
        if (++environments > 4u || !ae3LabRange(node, 12u) || word(node + 4u) != previous)
            return false;
        const uint32_t env = word(node + 8u);
        if (!ae3LabRange(env, 0x60u)) return false;
        const uint32_t vectors = word(env + 0x24u);
        if (!ae3LabRange(vectors, 24u)) return false;
        for (uint32_t offset : {0u, 12u})
        {
            const uint32_t begin = word(vectors + offset), end = word(vectors + offset + 4u);
            if (begin > end || ((begin | end) & 3u) != 0u || end - begin > 16u * 4u)
                return false;
            if (begin != end && !ae3LabRange(begin, end - begin)) return false;
            for (uint32_t at = begin; at < end; at += 4u)
            {
                const uint32_t model = word(at);
                if (!ae3LabRange(model, 0x118u)) return false;
                static constexpr char name[32] = "akielab";
                if (std::memcmp(ram + model, name, sizeof(name)) != 0) continue;
                Ae3LabProvider p{};
                p.scene = scene; p.callback = word(0x647bb0u);
                p.environment = env; p.model = model;
                p.cull = word(env + 0x2cu);
                if (!ae3LabRange(p.cull, 4u)) return false;
                const uint32_t culler = word(p.cull);
                if (!ae3LabRange(culler, 16u)) return false;
                p.cullCamera = word(culler + 12u);
                if (!ae3LabRange(p.cullCamera, 0x3a0u)) return false;
                p.header = word(model + 0x3cu); p.levels = word(model + 0x40u);
                if (p.levels == 0u || p.levels > 4u || !ae3LabRange(p.header, p.levels * 128u))
                    return false;
                p.payload = word(p.header + 4u);
                bool identity = false;
                if (kind == 0)
                    identity = a0 == p.cull && a1 == model + 0x50u && a2 == model + 0xc0u;
                else if (kind == 1)
                {
                    identity = a0 == model;
                    p.draw = a1;
                }
                else
                {
                    p.draw = a0;
                    for (uint32_t level = 0u; level < p.levels; ++level)
                    {
                        const uint32_t payload = word(p.header + level * 128u + 4u);
                        if (payload == a1) { p.payload = payload; identity = true; }
                    }
                }
                if (!identity) continue;
                static constexpr char magic[8] = {'I','3','D','_','B','I','N','\0'};
                if (!ae3LabRange(p.payload, 16u) || std::memcmp(ram + p.payload, magic, 8u) != 0)
                    return false;
                if (kind != 0)
                {
                    if (!ae3LabRange(p.draw, 0x838u)) return false;
                    p.drawCamera = word(p.draw + 0x834u);
                    if (!ae3LabRange(p.drawCamera, 0x3a0u)) return false;
                }
                p.flags = word(model + 0x30u); p.flags34 = word(model + 0x34u);
                p.disabled20 = word(env + 0x20u);
                p.modelMaskLo = word(model + 0x20u); p.modelMaskHi = word(model + 0x24u);
                p.envMaskLo = word(env + 0x58u); p.envMaskHi = word(env + 0x5cu);
                candidate = p;
                ++matches;
            }
        }
        previous = node;
        node = word(node);
    }
    if (word(head + 4u) != previous || matches != 1u) return false;
    out = candidate;
    return true;
}

struct Ae3LabTraceState
{
    const void *runtime = nullptr;
    const uint8_t *ram = nullptr;
    uint64_t boot = 0u, serial = 0u;
    unsigned calls[3]{}, deferred[3]{}, truncated[3]{};
};
thread_local Ae3LabTraceState ae3LabTraceState;

bool ae3LabCanPrepare(const void *runtime, const uint8_t *ram, uint64_t boot, int kind) noexcept
{
    if (kind < 0 || kind > 2) return false;
    const auto &s = ae3LabTraceState;
    return s.runtime != runtime || s.ram != ram || s.boot != boot ||
           s.calls[kind] < 16u || s.truncated[kind] == 0u;
}

struct Ae3LabTicket
{
    bool eligible = false, active = false;
    int kind = -1, thread = -1;
    const void *runtime = nullptr, *context = nullptr;
    const uint8_t *ram = nullptr;
    uint64_t boot = 0u, tick = 0u, serial = 0u;
    uint32_t source = 0u, target = 0u, next = 0u, sp = 0u, ra = 0u, f12 = 0u;
    uint32_t args[5]{};
    Ae3LabProvider owner{};
};

namespace sol2_bbox772 {
// Fieldwise wire representation, not a dump of C++ padding or float text.
using StateWords = std::array<uint32_t,169>;
inline StateWords copyState(const VU1State& s) noexcept {
    StateWords words{};
    size_t n=0;
    for (const auto& vf:s.vf) for (float lane:vf) words[n++]=std::bit_cast<uint32_t>(lane);
    for (int32_t vi:s.vi) words[n++]=std::bit_cast<uint32_t>(vi);
    for (float acc:s.acc) words[n++]=std::bit_cast<uint32_t>(acc);
    words[n++]=std::bit_cast<uint32_t>(s.q);words[n++]=std::bit_cast<uint32_t>(s.p);words[n++]=std::bit_cast<uint32_t>(s.i);words[n++]=s.r;
    words[n++]=s.pc;words[n++]=s.mac;words[n++]=s.clip;words[n++]=s.status;
    words[n++]=static_cast<uint32_t>(s.cycles);words[n++]=static_cast<uint32_t>(s.cycles>>32);
    words[n++]=s.ebit;words[n++]=s.haltAfterDelaySlot;words[n++]=s.dBitEnabled;words[n++]=s.tBitEnabled;words[n++]=s.stoppedByD;words[n++]=s.stoppedByT;
    words[n++]=s.top;words[n++]=s.itop;words[n++]=s.branchPending;words[n++]=s.branchTarget;words[n++]=s.branchDelay;
    return words;
}
struct Sample {
    uint32_t eePc=0,startByte=0;
    uint64_t codeGeneration=0;
    std::array<uint8_t,PS2_VU0_CODE_SIZE> code{};
    std::array<uint8_t,PS2_VU0_DATA_SIZE> dataBefore{};
    StateWords before{},after{};
    uint32_t contextVi2After=0;
    VU1Interpreter::StopReason reason=VU1Interpreter::StopReason::BudgetExhausted;
    bool beforeKnown=false,afterKnown=false;
};
inline bool copyBefore(Sample& sample,uint32_t eePc,uint32_t startByte,
                       const uint8_t* code,const uint8_t* data,uint64_t generation,
                       const VU1State& actualInput) noexcept {
    sample.beforeKnown=false;sample.afterKnown=false;
    sample.eePc=eePc;sample.startByte=startByte;sample.codeGeneration=generation;
    if (!code || !data || (startByte&7u)!=0 || startByte>PS2_VU0_CODE_SIZE-8u) return false;
    std::memcpy(sample.code.data(),code,sample.code.size());
    std::memcpy(sample.dataBefore.data(),data,sample.dataBefore.size());
    sample.before=copyState(actualInput);sample.beforeKnown=true;
    return true;
}
inline void copyAfter(Sample& sample,const VU1State& output,const R5900Context& ctx,
                      VU1Interpreter::StopReason reason) noexcept {
    if (!sample.beforeKnown) return;
    sample.after=copyState(output);sample.contextVi2After=ctx.vi[2];
    sample.reason=reason;sample.afterKnown=true;
}
inline std::optional<uint32_t> copyClassification(const uint8_t* ram,uint32_t bytes,
    uint32_t entrySp,uint32_t restoredSp,bool live,bool normalReturn) noexcept {
    if (!ram || !live || !normalReturn || entrySp!=restoredSp || entrySp<0x58u) return {};
    const uint32_t slot=entrySp-0x58u;
    if ((slot&3u)!=0 || bytes<4u || slot>bytes-4u) return {};
    uint32_t value;std::memcpy(&value,ram+slot,4);
    return value; // Preserve even an unexpected raw word; never substitute classification 0.
}
} // namespace sol2_bbox772

// Requires the existing admitted Ae3LabTicket; never discovers another owner.
bool ae3BBoxEnabled() noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    static const bool enabled = [] {
        const char *v = std::getenv("PS2X_RESEARCH_AKIELAB_VU0_TRACE");
        return v && std::strcmp(v, "1") == 0;
    }();
    return enabled;
#else
    return false;
#endif
}

struct Ae3BBoxBinding;
thread_local Ae3BBoxBinding *ae3BBoxActive = nullptr;
struct Ae3BBoxRecorder
{
    const void *runtime = nullptr;
    const uint8_t *ram = nullptr;
    uint64_t boot = 0u;
    unsigned calls[3]{}, classifications = 0u;
    bool inFlight = false;
    sol2_bbox772::Sample sample{};
};
thread_local Ae3BBoxRecorder ae3BBoxRecorder;

void ae3BBoxHex(std::FILE *file, const uint8_t *bytes, size_t size) noexcept
{
    for (size_t i = 0u; i < size; ++i) std::fprintf(file, "%02x", static_cast<unsigned>(bytes[i]));
}
void ae3BBoxWords(std::FILE *file, const sol2_bbox772::StateWords &words) noexcept
{
    std::fputc('[', file);
    for (size_t i = 0u; i < words.size(); ++i)
        std::fprintf(file, "%s\"%08x\"", i ? "," : "", words[i]);
    std::fputc(']', file);
}

struct Ae3BBoxBinding
{
    const Ae3LabTicket *ticket = nullptr;
    Ae3BBoxBinding *previous = nullptr;
    std::filesystem::path host;
    int exceptions = 0;
    bool finished = false;

    void activate(const Ae3LabTicket &t, const std::filesystem::path &hostRoot) noexcept
    {
        if (!ae3BBoxEnabled() || !t.active || t.kind != 2) return;
        try
        {
            host = hostRoot.lexically_normal();
            if (!host.is_absolute() || host.filename() != "host" || host.parent_path().filename() != "sandbox")
            {
                std::fprintf(stderr, "[ae3-vu0-bbox] phase=unknown reason=nonprivate_host\n");
                return;
            }
            auto &s = ae3BBoxRecorder;
            if (s.runtime != t.runtime || s.ram != t.ram || s.boot != t.boot)
            {
                if (s.inFlight) return;
                s = {}; s.runtime = t.runtime; s.ram = t.ram; s.boot = t.boot;
            }
            ticket = &t; previous = ae3BBoxActive; ae3BBoxActive = this;
            exceptions = std::uncaught_exceptions();
        }
        catch (...)
        {
            std::fprintf(stderr, "[ae3-vu0-bbox] phase=unknown reason=binding_copy_failed\n");
        }
    }

    void write(const char *phase, int kind, unsigned attempt,
               const sol2_bbox772::Sample *sample, std::optional<uint32_t> classification = {}) const noexcept
    {
        std::FILE *file = nullptr;
        try
        {
            const auto output = host / "ae3_vu0_bbox";
            std::filesystem::create_directories(output);
            const auto path = output / ("b" + std::to_string(ticket->boot) + "_s" + std::to_string(ticket->serial) +
                "_p" + std::to_string(kind + 1) + "_n" + std::to_string(attempt) + ".json");
#if defined(_WIN32)
            file = ::_wfopen(path.c_str(), L"wbx");
#else
            file = std::fopen(path.c_str(), "wbx");
#endif
            if (!file) throw std::runtime_error("exclusive create failed");
            std::fprintf(file, "{\"schema\":772,\"phase\":\"%s\",\"boot\":%llu,\"serial\":%llu,\"thread\":%d,"
                "\"vsync\":%llu,\"model\":\"%08x\",\"payload\":\"%08x\",\"entry_a2\":\"%08x\",\"kind\":%d,"
                "\"classification_known\":%u,\"classification_raw\":",
                phase, static_cast<unsigned long long>(ticket->boot), static_cast<unsigned long long>(ticket->serial),
                ticket->thread, static_cast<unsigned long long>(ticket->tick), ticket->owner.model, ticket->owner.payload,
                ticket->args[2], kind, static_cast<unsigned>(classification.has_value()));
            if (classification) std::fprintf(file, "\"%08x\"", *classification); else std::fputs("null", file);
            if (sample)
            {
                std::fprintf(file, ",\"ee_pc\":\"%08x\",\"start_byte\":\"%08x\",\"code_generation\":%llu,"
                    "\"pre_known\":%u,\"post_known\":%u,\"reason_known\":%u,\"stop_reason\":",
                    sample->eePc, sample->startByte, static_cast<unsigned long long>(sample->codeGeneration),
                    static_cast<unsigned>(sample->beforeKnown), static_cast<unsigned>(sample->afterKnown), static_cast<unsigned>(sample->afterKnown));
                if (sample->afterKnown) std::fprintf(file, "%u", static_cast<unsigned>(sample->reason)); else std::fputs("null", file);
                if (sample->beforeKnown)
                {
                    std::fputs(",\"code_hex\":\"", file); ae3BBoxHex(file, sample->code.data(), sample->code.size());
                    std::fputs("\",\"data_pre_hex\":\"", file); ae3BBoxHex(file, sample->dataBefore.data(), sample->dataBefore.size());
                    std::fputs("\",\"state_pre\":", file); ae3BBoxWords(file, sample->before);
                }
                if (sample->afterKnown)
                {
                    std::fprintf(file, ",\"context_vi2_after\":\"%04x\",\"state_post\":", sample->contextVi2After);
                    ae3BBoxWords(file, sample->after);
                }
            }
            std::fputs("}\n", file);
            const bool okay = std::ferror(file) == 0 && std::fflush(file) == 0;
            const int closeResult = std::fclose(file); file = nullptr;
            if (!okay || closeResult != 0) throw std::runtime_error("write failed");
        }
        catch (...)
        {
            if (file) std::fclose(file);
            std::fprintf(stderr, "[ae3-vu0-bbox] phase=unknown reason=exclusive_output_failed\n");
        }
    }

    void finish(bool live, bool returned, uint32_t restoredSp) noexcept
    {
        finished = true;
        if (!ticket || ae3BBoxRecorder.classifications >= 2u) return;
        const auto value = sol2_bbox772::copyClassification(ticket->ram, PS2_RAM_SIZE, ticket->sp, restoredSp, live, returned);
        write(value ? "classification_return" : "classification_unknown", -1, ++ae3BBoxRecorder.classifications, nullptr, value);
    }
    ~Ae3BBoxBinding() noexcept
    {
        if (!ticket) return;
        if (!finished && ae3BBoxRecorder.classifications < 2u)
            write(std::uncaught_exceptions() > exceptions ? "owner_exception_unknown" : "owner_incomplete_unknown",
                  -1, ++ae3BBoxRecorder.classifications, nullptr);
        ae3BBoxActive = previous;
    }
};

struct Ae3BBoxMicroScope
{
    Ae3BBoxBinding *binding = nullptr;
    int kind = -1, exceptions = 0;
    unsigned attempt = 0u;
    bool finished = false;
    Ae3BBoxMicroScope(const void *runtime, R5900Context *ctx, uint32_t startByte) noexcept
    {
        if (!ae3BBoxEnabled() || !ae3BBoxActive || !ctx) return;
        const auto *ticket = ae3BBoxActive->ticket;
        if (!ticket || ticket->runtime != runtime || ticket->context != ctx || ticket->args[2] != 0u || ticket->sp < 0x340u) return;
        if (GPR_U32(ctx,29) != ticket->sp - 0x340u) return;
        const uint32_t ra = GPR_U32(ctx,31);
        if (ctx->pc == 0x3bd97cu && startByte == 0u && ra == 0x3b491cu) kind = 0;
        if (ctx->pc == 0x3bab84u && startByte == 0x4b0u && ra == 0x3b4928u) kind = 1;
        if (ctx->pc == 0x3babacu && startByte == 0x348u && ra == 0x3b4928u) kind = 2;
        auto &s = ae3BBoxRecorder;
        if (kind < 0 || s.inFlight || s.calls[kind] >= 2u) return;
        binding = ae3BBoxActive; attempt = ++s.calls[kind]; s.inFlight = true;
        exceptions = std::uncaught_exceptions();
        s.sample.beforeKnown = false; s.sample.afterKnown = false;
        s.sample.eePc = ctx->pc; s.sample.startByte = startByte; s.sample.codeGeneration = 0u;
    }
    void before(const uint8_t *code, const uint8_t *data, uint64_t generation, const VU1State &state) noexcept
    {
        if (!binding) return;
        auto &sample = ae3BBoxRecorder.sample;
        sol2_bbox772::copyBefore(sample,sample.eePc,sample.startByte,code,data,generation,state);
    }
    void after(const VU1State &state, const R5900Context *ctx, VU1Interpreter::StopReason reason) noexcept
    {
        if (!binding) return;
        finished = true;
        auto &s = ae3BBoxRecorder;
        sol2_bbox772::copyAfter(s.sample,state,*ctx,reason);
        binding->write(s.sample.afterKnown ? "micro_return" : "micro_unknown",kind,attempt,&s.sample);
        s.inFlight = false;
    }
    ~Ae3BBoxMicroScope() noexcept
    {
        if (binding && !finished)
        {
            auto &s = ae3BBoxRecorder;
            binding->write(std::uncaught_exceptions() > exceptions ? "micro_exception_unknown" : "micro_incomplete_unknown",kind,attempt,&s.sample);
            s.inFlight = false;
        }
    }
};

void ae3LabLog(const Ae3LabTicket &t, const char *phase, uint32_t pc = 0u,
               bool resultKnown = false, uint32_t v0 = 0u) noexcept
{
    const auto &p = t.owner;
    std::fprintf(stderr,
        "[ae3-akielab] phase=%s serial=%llu boot=%llu runtime=%p context=%p thread=%d vsync=%llu "
        "source=%08x target=%08x next=%08x sp=%08x ra=%08x scene=%08x callback=%08x "
        "env=%08x model=%08x cull=%08x cull_camera=%08x draw=%08x draw_camera=%08x "
        "header=%08x payload=%08x levels=%u flags30=%08x flags34=%08x disabled20=%08x model_mask=%08x%08x env_mask=%08x%08x "
        "a0=%08x a1=%08x a2=%08x a3=%08x t0=%08x f12=%08x post_pc=%08x result_known=%u v0=%08x\n",
        phase, static_cast<unsigned long long>(t.serial), static_cast<unsigned long long>(t.boot),
        t.runtime, t.context, t.thread, static_cast<unsigned long long>(t.tick),
        t.source,t.target,t.next,t.sp,t.ra,p.scene,p.callback,p.environment,p.model,p.cull,
        p.cullCamera,p.draw,p.drawCamera,p.header,p.payload,p.levels,p.flags,p.flags34,p.disabled20,
        p.modelMaskHi,p.modelMaskLo,p.envMaskHi,p.envMaskLo,
        t.args[0],t.args[1],t.args[2],t.args[3],t.args[4],t.f12,pc,
        static_cast<unsigned>(resultKnown),v0);
}

void ae3LabReset(const Ae3LabTicket &t) noexcept
{
    auto &s = ae3LabTraceState;
    if (s.runtime != t.runtime || s.ram != t.ram || s.boot != t.boot)
    {
        s = {};
        s.runtime = t.runtime; s.ram = t.ram; s.boot = t.boot;
    }
}

void ae3LabDeferred(const Ae3LabTicket &t) noexcept
{
    if (!t.eligible) return;
    ae3LabReset(t);
    if (ae3LabTraceState.deferred[t.kind] == 0u)
    {
        ae3LabTraceState.deferred[t.kind] = 1u;
        ae3LabLog(t,"deferred");
    }
}

// Generated by context_schema.py from the pinned public guest fields.
std::string ae3CullContextJson(const R5900Context &c)
{
    std::ostringstream out; bool first = true;
    const auto key = [&](const char *name) { if (!first) out << ","; first = false; out << "\"" << name << "\":"; };
    const auto scalar = [&](uint64_t value, unsigned width) { out << "\"" << std::hex << std::setfill('0') << std::setw(width) << value << "\""; };
    const auto vector = [&](const auto &value) { uint32_t words[4]{}; std::memcpy(words, &value, sizeof(words)); out << "["; for (unsigned i = 0u; i < 4u; ++i) { if (i) out << ","; scalar(words[i],8u); } out << "]"; };
    out << "{";
    key("r");
    out << "["; for (size_t i = 0u; i < 32u; ++i) { if (i) out << ","; const auto &value = c.r[i]; vector(value); } out << "]";
    key("pc");
    { const auto &value = c.pc; scalar(value,8u); }
    key("insn_count");
    { const auto &value = c.insn_count; scalar(value,16u); }
    key("hi");
    { const auto &value = c.hi; scalar(value,16u); }
    key("lo");
    { const auto &value = c.lo; scalar(value,16u); }
    key("hi1");
    { const auto &value = c.hi1; scalar(value,16u); }
    key("lo1");
    { const auto &value = c.lo1; scalar(value,16u); }
    key("sa");
    { const auto &value = c.sa; scalar(value,8u); }
    key("vu0_vf");
    out << "["; for (size_t i = 0u; i < 32u; ++i) { if (i) out << ","; const auto &value = c.vu0_vf[i]; vector(value); } out << "]";
    key("vi");
    out << "["; for (size_t i = 0u; i < 16u; ++i) { if (i) out << ","; const auto &value = c.vi[i]; scalar(value,4u); } out << "]";
    key("vu0_q");
    { const auto &value = c.vu0_q; scalar(std::bit_cast<uint32_t>(value),8u); }
    key("vu0_p");
    { const auto &value = c.vu0_p; scalar(std::bit_cast<uint32_t>(value),8u); }
    key("vu0_i");
    { const auto &value = c.vu0_i; scalar(std::bit_cast<uint32_t>(value),8u); }
    key("vu0_r");
    { const auto &value = c.vu0_r; vector(value); }
    key("vu0_acc_overflow"); scalar(c.vu0_acc_overflow,2u);
    key("vu0_acc");
    { const auto &value = c.vu0_acc; vector(value); }
    key("vu0_status");
    { const auto &value = c.vu0_status; scalar(value,4u); }
    key("vu0_mac_flags");
    { const auto &value = c.vu0_mac_flags; scalar(value,8u); }
    key("vu0_clip_flags");
    { const auto &value = c.vu0_clip_flags; scalar(value,8u); }
    key("vu0_clip_flags2");
    { const auto &value = c.vu0_clip_flags2; scalar(value,8u); }
    key("vu0_cmsar0");
    { const auto &value = c.vu0_cmsar0; scalar(value,8u); }
    key("vu0_cmsar1");
    { const auto &value = c.vu0_cmsar1; scalar(value,8u); }
    key("vu0_cmsar2");
    { const auto &value = c.vu0_cmsar2; scalar(value,8u); }
    key("vu0_cmsar3");
    { const auto &value = c.vu0_cmsar3; scalar(value,8u); }
    key("vu0_vpu_stat");
    { const auto &value = c.vu0_vpu_stat; scalar(value,8u); }
    key("vu0_vpu_stat2");
    { const auto &value = c.vu0_vpu_stat2; scalar(value,8u); }
    key("vu0_vpu_stat3");
    { const auto &value = c.vu0_vpu_stat3; scalar(value,8u); }
    key("vu0_vpu_stat4");
    { const auto &value = c.vu0_vpu_stat4; scalar(value,8u); }
    key("vu0_tpc");
    { const auto &value = c.vu0_tpc; scalar(value,8u); }
    key("vu0_tpc2");
    { const auto &value = c.vu0_tpc2; scalar(value,8u); }
    key("vu0_fbrst");
    { const auto &value = c.vu0_fbrst; scalar(value,8u); }
    key("vu0_fbrst2");
    { const auto &value = c.vu0_fbrst2; scalar(value,8u); }
    key("vu0_fbrst3");
    { const auto &value = c.vu0_fbrst3; scalar(value,8u); }
    key("vu0_fbrst4");
    { const auto &value = c.vu0_fbrst4; scalar(value,8u); }
    key("vu0_itop");
    { const auto &value = c.vu0_itop; scalar(value,8u); }
    key("vu0_top");
    { const auto &value = c.vu0_top; scalar(value,8u); }
    key("vu0_info");
    { const auto &value = c.vu0_info; scalar(value,8u); }
    key("vu0_xitop");
    { const auto &value = c.vu0_xitop; scalar(value,8u); }
    key("vu0_pc");
    { const auto &value = c.vu0_pc; scalar(value,8u); }
    key("vu0_cf");
    out << "["; for (size_t i = 0u; i < 4u; ++i) { if (i) out << ","; const auto &value = c.vu0_cf[i]; scalar(std::bit_cast<uint32_t>(value),8u); } out << "]";
    key("cop0_index");
    { const auto &value = c.cop0_index; scalar(value,8u); }
    key("cop0_random");
    { const auto &value = c.cop0_random; scalar(value,8u); }
    key("cop0_entrylo0");
    { const auto &value = c.cop0_entrylo0; scalar(value,8u); }
    key("cop0_entrylo1");
    { const auto &value = c.cop0_entrylo1; scalar(value,8u); }
    key("cop0_context");
    { const auto &value = c.cop0_context; scalar(value,8u); }
    key("cop0_pagemask");
    { const auto &value = c.cop0_pagemask; scalar(value,8u); }
    key("cop0_wired");
    { const auto &value = c.cop0_wired; scalar(value,8u); }
    key("cop0_badvaddr");
    { const auto &value = c.cop0_badvaddr; scalar(value,8u); }
    key("cop0_count");
    { const auto &value = c.cop0_count; scalar(value,8u); }
    key("cop0_entryhi");
    { const auto &value = c.cop0_entryhi; scalar(value,8u); }
    key("cop0_compare");
    { const auto &value = c.cop0_compare; scalar(value,8u); }
    key("cop0_status");
    { const auto &value = c.cop0_status; scalar(value,8u); }
    key("cop0_cause");
    { const auto &value = c.cop0_cause; scalar(value,8u); }
    key("cop0_epc");
    { const auto &value = c.cop0_epc; scalar(value,8u); }
    key("cop0_prid");
    { const auto &value = c.cop0_prid; scalar(value,8u); }
    key("cop0_config");
    { const auto &value = c.cop0_config; scalar(value,8u); }
    key("cop0_badpaddr");
    { const auto &value = c.cop0_badpaddr; scalar(value,8u); }
    key("cop0_debug");
    { const auto &value = c.cop0_debug; scalar(value,8u); }
    key("cop0_perf");
    { const auto &value = c.cop0_perf; scalar(value,8u); }
    key("cop0_taglo");
    { const auto &value = c.cop0_taglo; scalar(value,8u); }
    key("cop0_taghi");
    { const auto &value = c.cop0_taghi; scalar(value,8u); }
    key("cop0_errorepc");
    { const auto &value = c.cop0_errorepc; scalar(value,8u); }
    key("llbit");
    { const auto &value = c.llbit; scalar(value,8u); }
    key("lladdr");
    { const auto &value = c.lladdr; scalar(value,8u); }
    key("in_delay_slot");
    { const auto &value = c.in_delay_slot; scalar(value ? 1u : 0u,2u); }
    key("branch_pc");
    { const auto &value = c.branch_pc; scalar(value,8u); }
    key("cop2_ccr");
    out << "["; for (size_t i = 0u; i < 32u; ++i) { if (i) out << ","; const auto &value = c.cop2_ccr[i]; scalar(value,8u); } out << "]";
    key("f");
    out << "["; for (size_t i = 0u; i < 32u; ++i) { if (i) out << ","; const auto &value = c.f[i]; scalar(std::bit_cast<uint32_t>(value),8u); } out << "]";
    key("f_acc");
    { const auto &value = c.f_acc; scalar(std::bit_cast<uint32_t>(value),8u); }
    key("fcr31");
    { const auto &value = c.fcr31; scalar(value,8u); }
    out << "}\n"; return out.str();
}

// Existing private writer uses exclusive Unicode-safe "wbx" files.
void writeResearchFrameFile(const std::filesystem::path &, const void *, size_t);

bool ae3CullCaptureEnabled() noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    static const bool enabled = [] {
        const char *v = std::getenv("PS2X_RESEARCH_AKIELAB_CULL_CAPTURE");
        return v && std::strcmp(v,"1") == 0;
    }();
    return enabled;
#else
    return false;
#endif
}

struct Ae3CullCaptureEpoch
{
    const void *runtime = nullptr;
    const uint8_t *ram = nullptr;
    uint64_t boot = 0u;
    unsigned attempts = 0u;
};
thread_local Ae3CullCaptureEpoch ae3CullCaptureEpoch;

struct Ae3CullCaptureData
{
    Ae3LabTicket ticket;
    R5900Context before, after;
    std::vector<uint8_t> ramBefore, ramAfter;
    std::filesystem::path host;
    unsigned attempt = 0u;
    bool beforeKnown = false, afterKnown = false;
};

struct Ae3CullCapture
{
    std::unique_ptr<Ae3CullCaptureData> data;
    int exceptions = 0;
    bool finished = false;

    void begin(const Ae3LabTicket &ticket, const R5900Context *context,
               const std::filesystem::path &hostRoot) noexcept
    {
        if (!ae3CullCaptureEnabled() || !ticket.active || ticket.kind != 0 ||
            !context || ticket.context != context || !ticket.ram) return;
        auto &epoch = ae3CullCaptureEpoch;
        if (epoch.runtime != ticket.runtime || epoch.ram != ticket.ram || epoch.boot != ticket.boot)
        {
            epoch = {}; epoch.runtime = ticket.runtime; epoch.ram = ticket.ram; epoch.boot = ticket.boot;
        }
        if (epoch.attempts >= 2u) return;
        const unsigned attempt = ++epoch.attempts;
        try
        {
            auto host = hostRoot.lexically_normal();
            if (!host.is_absolute() || host.filename() != "host" || host.parent_path().filename() != "sandbox")
                throw std::runtime_error("capture requires private sandbox/host");
            auto capture = std::make_unique<Ae3CullCaptureData>();
            capture->ticket = ticket; capture->host = std::move(host); capture->attempt = attempt;
            // Allocate both buffers before observing input; no guest code runs here.
            capture->ramBefore.resize(PS2_RAM_SIZE); capture->ramAfter.resize(PS2_RAM_SIZE);
            capture->before = *context;
            std::memcpy(capture->ramBefore.data(),ticket.ram,PS2_RAM_SIZE);
            capture->beforeKnown = true;
            data = std::move(capture); exceptions = std::uncaught_exceptions();
        }
        catch (...)
        {
            std::fprintf(stderr,"[ae3-cull-capture] phase=unknown reason=pre_copy_failed serial=%llu\n",
                         static_cast<unsigned long long>(ticket.serial));
        }
    }

    void write(const char *phase) const noexcept
    {
        if (!data || !data->beforeKnown) return;
        try
        {
            const auto &t = data->ticket;
            const auto parent = data->host / "ae3_cull_input";
            std::filesystem::create_directories(parent);
            const auto output = parent / ("b" + std::to_string(t.boot) + "_s" + std::to_string(t.serial) + "_n" + std::to_string(data->attempt));
            if (!std::filesystem::create_directory(output))
                throw std::runtime_error("capture directory already exists");
            const auto pre = ae3CullContextJson(data->before);
            writeResearchFrameFile(output/"context_pre.json",pre.data(),pre.size());
            writeResearchFrameFile(output/"rdram_pre.bin",data->ramBefore.data(),data->ramBefore.size());
            if (data->afterKnown)
            {
                const auto post = ae3CullContextJson(data->after);
                writeResearchFrameFile(output/"context_post.json",post.data(),post.size());
                writeResearchFrameFile(output/"rdram_post.bin",data->ramAfter.data(),data->ramAfter.size());
            }
            std::ostringstream manifest;
            manifest << "{\"schema\":776,\"phase\":\"" << phase << "\",\"pre_known\":1,\"post_known\":"
                     << (data->afterKnown ? 1u : 0u) << ",\"complete_whole_call\":" << (data->afterKnown ? 1u : 0u)
                     << ",\"boot\":" << t.boot << ",\"serial\":" << t.serial << ",\"thread\":" << t.thread
                     << ",\"vsync\":" << t.tick << ",\"ram_bytes\":" << PS2_RAM_SIZE;
            const auto word = [&](const char *name, uint32_t value) {
                manifest << ",\"" << name << "\":\"" << std::hex << std::setfill('0') << std::setw(8) << value << "\"" << std::dec;
            };
            word("source",t.source); word("target",t.target); word("next",t.next); word("entry_sp",t.sp);
            word("scene",t.owner.scene); word("callback",t.owner.callback); word("environment",t.owner.environment);
            word("model",t.owner.model); word("cull",t.owner.cull); word("cull_camera",t.owner.cullCamera);
            word("payload",t.owner.payload);
            manifest << ",\"args\":[";
            for (unsigned i = 0u; i < 5u; ++i)
                manifest << (i ? "," : "") << "\"" << std::hex << std::setfill('0') << std::setw(8) << t.args[i] << "\"";
            manifest << "],\"context_format\":\"r5900-explicit-v1\",\"required_elf_sha256\":\"aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f\"}\n";
            const auto text = manifest.str();
            // Manifest is committed last; a partial directory is not a completed capture.
            writeResearchFrameFile(output/"manifest.json",text.data(),text.size());
        }
        catch (...)
        {
            std::fprintf(stderr,"[ae3-cull-capture] phase=unknown reason=exclusive_output_failed serial=%llu\n",
                         static_cast<unsigned long long>(data->ticket.serial));
        }
    }

    void finish(bool live, bool normalReturn, const R5900Context *context) noexcept
    {
        finished = true;
        if (!data) return;
        const bool valid = live && normalReturn && context && context == data->ticket.context &&
                           GPR_U32(context,29) == data->ticket.sp;
        if (valid)
        {
            data->after = *context;
            std::memcpy(data->ramAfter.data(),data->ticket.ram,PS2_RAM_SIZE);
            data->afterKnown = true;
        }
        write(valid ? "normal_return" : "incomplete_unknown");
    }
    ~Ae3CullCapture() noexcept
    {
        if (data && !finished)
            write(std::uncaught_exceptions() > exceptions ? "exception_unknown" : "incomplete_unknown");
    }
};

struct Ae3LabTraceScope
{
    Ae3BBoxBinding bbox;
    Ae3CullCapture cull;
    Ae3LabTicket *ticket;
    int exceptions = 0;
    bool finished = false;
    explicit Ae3LabTraceScope(Ae3LabTicket *t, const R5900Context *cullContext = nullptr) noexcept : ticket(t)
    {
        if (!ticket || !ticket->eligible) return;
        exceptions = std::uncaught_exceptions();
        ae3LabReset(*ticket);
        auto &s = ae3LabTraceState;
        if (s.calls[ticket->kind] >= 16u)
        {
            if (s.truncated[ticket->kind] == 0u)
            {
                s.truncated[ticket->kind] = 1u;
                ae3LabLog(*ticket,"truncated");
            }
            return;
        }
        ++s.calls[ticket->kind]; ticket->serial = ++s.serial; ticket->active = true;
        ae3LabLog(*ticket,"entry");
        if (ae3BBoxEnabled()) bbox.activate(*ticket, PS2Runtime::getIoPaths().hostRoot);
        if (ae3CullCaptureEnabled()) cull.begin(*ticket,cullContext,PS2Runtime::getIoPaths().hostRoot);
    }
    void finish(bool live, bool stopped, uint32_t pc, uint32_t v0, uint32_t restoredSp = 0u, const R5900Context *cullContext = nullptr) noexcept
    {
        finished = true;
        if (!ticket || !ticket->active) return;
        const bool returned = live && !stopped && pc != 0u && (pc == ticket->target || pc == ticket->next);
        ae3LabLog(*ticket,returned ? "return" : "incomplete",pc,returned,returned ? v0 : 0u);
        bbox.finish(live,returned,restoredSp);
        cull.finish(live,returned,cullContext);
    }
    ~Ae3LabTraceScope() noexcept
    {
        if (ticket && ticket->active && !finished)
            ae3LabLog(*ticket,std::uncaught_exceptions() > exceptions ? "exception" : "incomplete");
    }
};

struct Ae3TitleSample
{
    uint32_t scene = 0u;
    uint32_t vtable = 0u;
    uint32_t lifecycle = 0u;
    uint8_t initialized = 0u;
    bool valid = false;
    bool title = false;
};

struct Ae3TitleDiagnostic
{
    PS2Runtime *runtime = nullptr;
    R5900Context *context = nullptr;
    const uint8_t *rdram = nullptr;
    uint64_t boot = 0u;
    int threadId = 0;
    uint32_t loopSp = 0u;
    bool armed = false;
    bool reported = false;
};

std::atomic<uint64_t> ae3TitleBootSerial{0u};
thread_local Ae3TitleDiagnostic ae3TitleDiagnostic;

Ae3TitleSample readAe3TitleSample(const uint8_t *rdram) noexcept
{
    static_assert(PS2_RAM_SIZE >= 0x635918u);
    Ae3TitleSample sample{};
    if (rdram == nullptr)
        return sample;
    const auto readWord = [rdram](uint32_t address)
    {
        const uint8_t *bytes = rdram + address;
        return static_cast<uint32_t>(bytes[0]) |
               (static_cast<uint32_t>(bytes[1]) << 8) |
               (static_cast<uint32_t>(bytes[2]) << 16) |
               (static_cast<uint32_t>(bytes[3]) << 24);
    };
    sample.scene = readWord(0x635900u);
    sample.lifecycle = readWord(0x635914u);
    if (sample.scene == 0u)
    {
        sample.valid = true; // Actual false predicate; no object dereference.
        return sample;
    }
    // Canonical physical EE RAM only; never mask KSEG/uncached/MMIO pointers.
    if ((sample.scene & 3u) != 0u || sample.scene > PS2_RAM_SIZE - 5u)
        return sample;
    sample.vtable = readWord(sample.scene);
    sample.initialized = rdram[sample.scene + 4u];
    sample.valid = true;
    sample.title = sample.vtable == 0x6aeab8u && sample.initialized == 1u;
    return sample;
}

// Private EU diagnostic: const guest-RAM reads, host-side change cache only.
// VSync labels an observed change; it is deliberately not part of the key.
enum Ae3MenuField : size_t
{
    MenuScene, MenuVtable, MenuInitialized, MenuLifecycle, MenuOuter, MenuCore, MenuIme,
    MenuKnown, MenuInvalid, MenuTitleState, MenuGameState, MenuModeState, MenuImeState,
    MenuTitleSlot, MenuGameSlot, MenuModeSlot, MenuImeSlot, MenuX, MenuY,
    MenuImeSection, MenuKeyboardX, MenuKeyboardY, MenuConfirmX, MenuConfirmY,
    MenuName0Lo, MenuName0Hi, MenuHeld, MenuEdges, MenuAction, MenuFresh, MenuImeResult,
    MenuKeyFlags, MenuImeVariant, MenuImeCursor,
    MenuMovieState, MenuMovieReady, MenuMovieElapsedLo, MenuMovieElapsedHi,
    MenuCharCallback, MenuCharEnabled, MenuCharEntry, MenuCharComplete,
    MenuCharAnimReady, MenuCharAnimBits, MenuCharDialogActive, MenuCharChoice,
    MenuCharChoicePointer,
    MenuLangState, MenuLangIndex, MenuLangPadReady, MenuLangPortStatus,
    MenuLangSdkOpened, MenuLangSdkReady, MenuLangPadObject, MenuLangPadId,
    MenuLangDataPointer, MenuLangDataState, MenuLangDataValid, MenuLangDataLength,
    MenuLangDataFrame, MenuLangCachedFrame, MenuLangRawButtons,
    MenuTitleSelectorFlags, MenuContinueState, MenuContinueSlot, MenuContinueX,
    MenuContinueY, MenuContinueFlags, MenuSaveOwner, MenuSaveActive,
    MenuSaveMode, MenuSaveState, MenuSaveEntry, MenuSaveSubMode,
    MenuSaveSubState, MenuSaveResult, MenuSaveIndex, MenuSaveOperation,
    MenuSaveCardType, MenuSaveDeviceReady, MenuSaveDialogType, MenuSaveMessage,
    MenuSaveSlotMask, MenuSaveSelected, MenuSaveSelectedMagic, MenuSaveSelectedValid,
    MenuSaveDialogWrapper, MenuSaveDialog, MenuSaveDialogEnabled, MenuSaveDialogComplete,
    MenuSaveDialogChoice, MenuSaveDialogResult, MenuSaveTitleResult, MenuFieldCount
};

bool ae3MenuTraceEnabled() noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    static const bool enabled = []()
    {
        const char *value = std::getenv("PS2X_RESEARCH_MENU_TRACE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
#else
    return false;
#endif
}

bool ae3MenuRamRange(uint32_t address, uint32_t bytes) noexcept
{
    return address != 0u && (address & 3u) == 0u && bytes <= PS2_RAM_SIZE &&
           address <= PS2_RAM_SIZE - bytes; // Never mask guest aliases/MMIO.
}

uint32_t ae3MenuWord(const uint8_t *rdram, uint32_t address) noexcept
{
    const uint8_t *p = rdram + address;
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// 1=unique PMF+owner,0=absent,-1=invalid/ambiguous. Null sentinel payloads skipped.
int ae3MenuCoroutine(const uint8_t *rdram, uint32_t manager, uint32_t function,
                     uint32_t &state, uint32_t &frameSlot) noexcept
{
    uint32_t node = ae3MenuWord(rdram, manager + 8u);
    unsigned count = 0u, matches = 0u;
    while (node != 0u)
    {
        if (++count > 80u || !ae3MenuRamRange(node, 16u))
            return -1;
        const uint32_t object = ae3MenuWord(rdram, node + 12u);
        if (object != 0u)
        {
            if (!ae3MenuRamRange(object, 0x330u))
                return -1;
            const uint32_t frame = ae3MenuWord(rdram, object + 0x40u);
            if (frame >= 8u)
                return -1;
            const uint32_t slot = ae3MenuWord(rdram, object + 0x44u + frame * 4u);
            if (slot >= 8u)
                return -1;
            if (ae3MenuWord(rdram, object + 0x264u + frame * 4u) == 2u &&
                ae3MenuWord(rdram, object + 0x284u + frame * 16u) == function &&
                ae3MenuWord(rdram, object + 0x288u + frame * 16u) == 0u &&
                ae3MenuWord(rdram, object + 0x28cu + frame * 16u) == manager)
            {
                if (++matches != 1u)
                    return -1;
                state = ae3MenuWord(rdram, object + 0x64u + 4u * (8u * frame + slot));
                frameSlot = (frame << 8) | slot;
            }
        }
        node = ae3MenuWord(rdram, node + 4u);
    }
    return matches == 1u ? 1 : 0;
}

std::array<uint32_t, MenuFieldCount> readAe3MenuSample(const uint8_t *rdram) noexcept
{
    std::array<uint32_t, MenuFieldCount> value;
    value.fill(0xffffffffu); // Known mask distinguishes legitimate state-1.
    value[MenuKnown] = value[MenuInvalid] = 0u;
    if (!rdram)
        return value;
    const auto word = [rdram](uint32_t address) { return ae3MenuWord(rdram, address); };
    const auto coroutine = [&](uint32_t manager, uint32_t function, unsigned bit,
                               Ae3MenuField stateIndex, Ae3MenuField slotIndex)
    {
        uint32_t state = 0u, slot = 0u;
        const int status = ae3MenuCoroutine(rdram, manager, function, state, slot);
        if (status == 1)
        {
            value[MenuKnown] |= 1u << bit;
            value[stateIndex] = state;
            value[slotIndex] = slot;
        }
        else if (status < 0)
            value[MenuInvalid] |= 1u << bit;
    };
    value[MenuLifecycle] = word(0x635914u);
    value[MenuHeld] = word(0x649ab8u);
    value[MenuEdges] = word(0x649abcu);
    value[MenuAction] = word(0x69a0f8u);
    value[MenuFresh] = rdram[0x69a0fcu];
    const uint32_t scene = value[MenuScene] = word(0x635900u);
    if (!ae3MenuRamRange(scene, 0x1cu))
        return value;
    value[MenuVtable] = word(scene);
    value[MenuInitialized] = rdram[scene + 4u];
    // Original4d9df0 language selector;0 guest-VBlank ticks are normal here.
    if (value[MenuInitialized] == 1u && value[MenuVtable] == 0x6ade68u)
    {
        if (!ae3MenuRamRange(scene, 0xd4u))
        {
            value[MenuInvalid] |= 0x10u;
            return value;
        }
        value[MenuKnown] |= 0x10u;
        value[MenuLangState] = word(scene + 8u);
        value[MenuLangIndex] = word(scene + 0xd0u);
        value[MenuLangPortStatus] = word(0x758140u);
        value[MenuLangSdkOpened] = word(0x7529d0u);
        value[MenuLangSdkReady] = word(0x7529d4u);
        value[MenuLangCachedFrame] = word(0x7529d8u);
        const uint32_t pad = value[MenuLangPadObject] = word(0x649ae8u);
        if (!ae3MenuRamRange(pad, 8u))
        {
            value[MenuInvalid] |= 0x10u;
            return value;
        }
        value[MenuLangPadId] = word(pad + 4u);
        value[MenuLangPadReady] = 0u;
        // The finite native mailbox addresses port0 only; do not redirect it.
        if (value[MenuLangPadId] != 0u || value[MenuLangPortStatus] != 1u ||
            value[MenuLangSdkOpened] != 1u || value[MenuLangSdkReady] != 1u)
            return value;
        const uint32_t data = value[MenuLangDataPointer] = word(0x7529e0u);
        if (!ae3MenuRamRange(data, 0x100u))
        {
            value[MenuLangPadReady] = 0xffffffffu;
            value[MenuInvalid] |= 0x10u;
            return value;
        }
        const uint32_t frame0 = word(data + 0x7cu), frame1 = word(data + 0xfcu);
        // Original405e60/405ec8 signed SLT; ties select the first128B record.
        const uint32_t latest = static_cast<int32_t>(frame0) < static_cast<int32_t>(frame1) ? data + 0x80u : data;
        value[MenuLangDataFrame] = word(latest + 0x7cu);
        value[MenuLangDataState] = rdram[latest];
        value[MenuLangDataLength] = rdram[latest + 2u];
        value[MenuLangDataValid] = word(latest + 4u);
        value[MenuLangRawButtons] = word(latest + 0x1cu) & 0xffffu;
        // Snapshot provider predicate, not an observed successful SDK call.
        value[MenuLangPadReady] = value[MenuLangDataFrame] != 0u &&
            value[MenuLangDataState] == 1u && value[MenuLangDataLength] != 0u &&
            value[MenuLangDataValid] != 0u ? 1u : 0u;
        return value;
    }
    if (value[MenuInitialized] == 1u && value[MenuVtable] == 0x6ae368u &&
        ae3MenuRamRange(scene, 0x124u))
    {
        value[MenuMovieState] = word(scene + 0xf4u);
        value[MenuMovieElapsedLo] = word(scene + 0x108u);
        value[MenuMovieElapsedHi] = word(scene + 0x10cu);
        value[MenuMovieReady] = value[MenuMovieState] == 2u &&
            (value[MenuMovieElapsedHi] != 0u || value[MenuMovieElapsedLo] > 75u) ? 1u : 0u;
        return value;
    }
    if (value[MenuInitialized] == 1u && value[MenuVtable] == 0x6adca8u)
    {
        const uint32_t callback = value[MenuCharCallback] = word(0x647bb0u);
        value[MenuCharEnabled] = rdram[0x647bb5u];
        value[MenuCharEntry] = rdram[0x647bb4u];
        value[MenuCharComplete] = rdram[0x73b644u];
        if (callback == 0x205290u || callback == 0x205a70u)
        {
            const bool boy = callback == 0x205290u;
            const uint32_t bits = word(boy ? 0x73b690u : 0x73b700u);
            value[MenuCharAnimBits] = bits;
            if (word(boy ? 0x6de66cu : 0x6de6ccu) == 0x3f7d70a4u &&
                (bits & 0x7f800000u) != 0x7f800000u)
            {
                // IEEE754 bit order for nonnegative finite progress, Original .99.
                value[MenuCharAnimReady] = (bits & 0x80000000u) == 0u && bits >= 0x3f7d70a4u ? 1u : 0u;
            }
        }
        if (callback == 0x204744u || callback == 0x204cf4u)
        {
            const bool boy = callback == 0x204744u;
            value[MenuCharDialogActive] = rdram[boy ? 0x73b650u : 0x73b660u];
            const uint32_t choice = value[MenuCharChoicePointer] = word(boy ? 0x73b658u : 0x73b668u);
            if (value[MenuCharDialogActive] == 1u && ae3MenuRamRange(choice, 12u))
                value[MenuCharChoice] = word(choice + 8u);
        }
        return value;
    }
    if (value[MenuVtable] != 0x6aeab8u || value[MenuInitialized] != 1u)
        return value;
    const uint32_t outer = value[MenuOuter] = word(scene + 0x18u);
    if (!ae3MenuRamRange(outer, 0x250u) || word(outer) != 0x6aeb50u)
        return value;
    coroutine(outer, 0x4f1dc8u, 0u, MenuTitleState, MenuTitleSlot);
    const uint32_t core = value[MenuCore] = word(outer + 0x240u);
    if (!ae3MenuRamRange(core, 0xb50u) || word(core) != 0x6aeb60u)
        return value;
    coroutine(core, 0x22f198u, 1u, MenuGameState, MenuGameSlot);
    coroutine(core, 0x2321d4u, 2u, MenuModeState, MenuModeSlot);
    value[MenuX] = word(core + 0xa9cu);
    value[MenuY] = word(core + 0xaa0u); // Initial/raw unless ModeSelect active.
    value[MenuTitleSelectorFlags] = word(core + 0xa98u);
    // Original ContinueSelect2327a4; selector read only while that PMF is present.
    coroutine(core, 0x2327a4u, 5u, MenuContinueState, MenuContinueSlot);
    if ((value[MenuKnown] & 0x20u) != 0u && (value[MenuInvalid] & 0x20u) == 0u)
    {
        value[MenuContinueFlags] = word(core + 0x778u);
        value[MenuContinueX] = word(core + 0x77cu);
        value[MenuContinueY] = word(core + 0x780u);
    }
    // Original231e24/231e3c: load modal lives only in GameTitle state21.
    if ((value[MenuKnown] & 3u) == 3u && value[MenuInvalid] == 0u &&
        value[MenuTitleState] == 2u && value[MenuGameState] == 21u)
    {
        value[MenuSaveTitleResult] = rdram[core + 0x904u];
        const uint32_t save = value[MenuSaveOwner] = word(core + 0x908u);
        if (ae3MenuRamRange(save, 0x560u) && word(save) == 0x6b0528u)
        {
            value[MenuKnown] |= 0x40u;
            value[MenuSaveActive] = rdram[save + 5u];
            value[MenuSaveMode] = word(save + 0x10u);
            value[MenuSaveState] = word(save + 8u);
            value[MenuSaveEntry] = rdram[save + 0xcu];
            value[MenuSaveSubMode] = word(save + 0x188u);
            value[MenuSaveSubState] = word(save + 0x18cu);
            value[MenuSaveResult] = word(save + 0x1c8u);
            const uint32_t index = value[MenuSaveIndex] = word(save + 0x160u);
            value[MenuSaveOperation] = word(save + 0xe0u);
            value[MenuSaveCardType] = word(0x771964u);
            value[MenuSaveDeviceReady] = rdram[0x771940u];
            value[MenuSaveDialogType] = word(save + 0x180u);
            value[MenuSaveMessage] = word(save + 0x28u);
            uint32_t mask = 0u;
            // Exactly six original16B slot records, not a memory search.
            for (unsigned slot = 0u; slot < 6u; ++slot)
            {
                const uint32_t data = word(save + 0x1d0u + slot * 16u);
                if (rdram[save + 0x1d4u + slot * 16u] != 0u &&
                    ae3MenuRamRange(data, 0x2800u) && word(data + 4u) == 0x00334753u &&
                    word(data + 8u) != 0u)
                    mask |= 1u << slot;
                if (index == slot)
                {
                    value[MenuSaveSelected] = data;
                    if (ae3MenuRamRange(data, 0x2800u))
                    {
                        value[MenuSaveSelectedMagic] = word(data + 4u);
                        value[MenuSaveSelectedValid] = word(data + 8u);
                    }
                }
            }
            value[MenuSaveSlotMask] = mask;
            value[MenuSaveDialogWrapper] = word(save + 0x174u);
            const uint32_t wrapper = value[MenuSaveDialogWrapper];
            if (ae3MenuRamRange(wrapper, 4u))
            {
                const uint32_t dialog = value[MenuSaveDialog] = word(wrapper);
                if (ae3MenuRamRange(dialog, 0x100u))
                {
                    // 53d490/2a7d08/2a7d14; choice and result are distinct.
                    value[MenuSaveDialogEnabled] = rdram[dialog + 0x68u];
                    value[MenuSaveDialogComplete] = rdram[dialog + 0x69u];
                    value[MenuSaveDialogChoice] = word(dialog + 0x60u);
                    value[MenuSaveDialogResult] = word(dialog + 0x70u);
                }
            }
        }
        else
            value[MenuInvalid] |= 0x40u;
    }
    if ((value[MenuKnown] & 2u) == 0u || value[MenuGameState] != 11u)
        return value;
    const uint32_t ime = value[MenuIme] = word(core + 0x8f8u);
    if (!ae3MenuRamRange(ime, 0x760u) || word(ime) != 0x6afd38u)
        return value;
    coroutine(ime, 0x28c308u, 3u, MenuImeState, MenuImeSlot);
    value[MenuKeyFlags] = word(ime + 0x388u);
    value[MenuImeVariant] = word(ime + 0x39cu);
    value[MenuImeCursor] = word(ime + 0x360u);
    value[MenuImeSection] = word(ime + 0x35cu);
    value[MenuKeyboardX] = word(ime + 0x38cu);
    value[MenuKeyboardY] = word(ime + 0x390u);
    value[MenuConfirmX] = word(ime + 0x6ccu);
    value[MenuConfirmY] = word(ime + 0x6d0u);
    value[MenuName0Lo] = word(ime + 0x530u);
    value[MenuName0Hi] = word(ime + 0x534u);
    value[MenuImeResult] = word(ime + 0x350u); // Positive while active != complete.
    return value;
}

void observeAe3MenuChanges(const uint8_t *rdram, const void *runtime, const void *context,
                          uint64_t boot, int thread, uint32_t sp, uint64_t vsync) noexcept
{
    if (!ae3MenuTraceEnabled())
        return; // Opt-out performs no additional guest-memory reads.
    struct Previous
    {
        const void *runtime = nullptr;
        const void *context = nullptr;
        const uint8_t *rdram = nullptr;
        uint64_t boot = 0u;
        bool seen = false;
        bool truncated = false;
        bool postBootCheckpointEmitted = false;
        uint32_t records = 0u;
        std::array<uint32_t, MenuFieldCount> value{};
    };
    static thread_local Previous previous;
    const auto value = readAe3MenuSample(rdram);
    auto key = value;
    // Continuously changing counters/progress are annotations, never log triggers.
    key[MenuMovieElapsedLo] = key[MenuMovieElapsedHi] = key[MenuCharAnimBits] = 0xffffffffu;
    key[MenuLangDataFrame] = key[MenuLangCachedFrame] = 0xffffffffu;
    const bool sameOwner = previous.runtime == runtime && previous.context == context &&
                           previous.rdram == rdram && previous.boot == boot;
    // Optional fresh observation after the existing producer's inclusive boot gate.
    // It emits no input and never reuses an earlier sample or changes guest RAM.
    static const bool postBootEnabled = []()
    {
        const char *setting = std::getenv("PS2X_RESEARCH_MENU_POST_BOOT_CHECKPOINT");
        return setting && std::strcmp(setting, "1") == 0;
    }();
    const bool postBootCheckpoint = postBootEnabled && vsync > 1110u &&
                                   (!sameOwner || !previous.postBootCheckpointEmitted);
    if (sameOwner && previous.seen && previous.value == key && !postBootCheckpoint)
        return;
    if (sameOwner && previous.records >= 2048u)
    {
        if (!previous.truncated)
        {
            previous.truncated = true;
            std::fprintf(stderr, "[ae3-menu-state] boot=%llu truncated=1 limit=2048\n",
                         static_cast<unsigned long long>(boot));
        }
        return;
    }
    if (!sameOwner)
    {
        previous.records = 0u;
        previous.truncated = false;
        previous.postBootCheckpointEmitted = false;
    }
    previous.postBootCheckpointEmitted |= postBootCheckpoint;
    previous.runtime = runtime;
    previous.context = context;
    previous.rdram = rdram;
    previous.boot = boot;
    previous.seen = true;
    previous.value = key;
    ++previous.records;
    std::fprintf(stderr,
        "[ae3-menu-state] boot=%llu runtime=%p context=%p thread=%d sp=%08x vsync=%llu post_boot_checkpoint=%u "
        "scene=%08x vtable=%08x init=%08x lifecycle=%08x outer=%08x core=%08x ime=%08x "
        "known=%x invalid=%x title_state=%08x game_state=%08x mode_state=%08x ime_state=%08x "
        "title_slot=%x game_slot=%x mode_slot=%x ime_slot=%x menu_x=%08x menu_y=%08x "
        "section=%08x key_x=%08x key_y=%08x confirm_x=%08x confirm_y=%08x "
        "name0_lo=%08x name0_hi=%08x held=%08x edges=%08x action=%08x fresh=%08x ime_result=%08x "
        "key_flags=%08x variant=%08x cursor=%08x movie_state=%08x movie_skip_ready=%08x "
        "movie_elapsed_lo=%08x movie_elapsed_hi=%08x char_callback=%08x char_enabled=%08x "
        "char_entry=%08x char_complete=%08x char_anim_ready=%08x char_anim_bits=%08x "
        "char_dialog_active=%08x char_choice=%08x char_choice_ptr=%08x "
        "lang_state=%08x lang_index=%08x lang_pad_ready=%08x lang_port_status=%08x "
        "lang_sdk_opened=%08x lang_sdk_ready=%08x lang_pad_object=%08x lang_pad_id=%08x "
        "lang_data_ptr=%08x lang_data_state=%08x lang_data_valid=%08x lang_data_length=%08x "
        "lang_data_frame=%08x lang_cached_frame=%08x lang_raw_buttons=%08x "
        "title_selector_flags=%08x continue_state=%08x continue_slot=%08x continue_x=%08x "
        "continue_y=%08x continue_flags=%08x save_owner=%08x save_active=%08x "
        "save_mode=%08x save_state=%08x save_entry=%08x save_submode=%08x "
        "save_substate=%08x save_result=%08x save_index=%08x save_operation=%08x "
        "save_card_type=%08x save_device_ready=%08x save_dialog_type=%08x save_message=%08x "
        "save_slot_mask=%08x save_selected=%08x save_selected_magic=%08x save_selected_valid=%08x "
        "save_dialog_wrapper=%08x save_dialog=%08x save_dialog_enabled=%08x save_dialog_complete=%08x "
        "save_dialog_choice=%08x save_dialog_result=%08x save_title_result=%08x\n",
        static_cast<unsigned long long>(boot), const_cast<void *>(runtime), const_cast<void *>(context),
        thread, static_cast<unsigned>(sp), static_cast<unsigned long long>(vsync),
        postBootCheckpoint ? 1u : 0u, value[MenuScene], value[MenuVtable], value[MenuInitialized], value[MenuLifecycle],
        value[MenuOuter], value[MenuCore], value[MenuIme], value[MenuKnown], value[MenuInvalid],
        value[MenuTitleState], value[MenuGameState], value[MenuModeState], value[MenuImeState],
        value[MenuTitleSlot], value[MenuGameSlot], value[MenuModeSlot], value[MenuImeSlot],
        value[MenuX], value[MenuY], value[MenuImeSection], value[MenuKeyboardX], value[MenuKeyboardY],
        value[MenuConfirmX], value[MenuConfirmY], value[MenuName0Lo], value[MenuName0Hi],
        value[MenuHeld], value[MenuEdges], value[MenuAction], value[MenuFresh], value[MenuImeResult],
        value[MenuKeyFlags], value[MenuImeVariant], value[MenuImeCursor], value[MenuMovieState],
        value[MenuMovieReady], value[MenuMovieElapsedLo], value[MenuMovieElapsedHi],
        value[MenuCharCallback], value[MenuCharEnabled], value[MenuCharEntry], value[MenuCharComplete],
        value[MenuCharAnimReady], value[MenuCharAnimBits], value[MenuCharDialogActive],
        value[MenuCharChoice], value[MenuCharChoicePointer],
        value[MenuLangState], value[MenuLangIndex], value[MenuLangPadReady], value[MenuLangPortStatus],
        value[MenuLangSdkOpened], value[MenuLangSdkReady], value[MenuLangPadObject], value[MenuLangPadId],
        value[MenuLangDataPointer], value[MenuLangDataState], value[MenuLangDataValid], value[MenuLangDataLength],
        value[MenuLangDataFrame], value[MenuLangCachedFrame], value[MenuLangRawButtons],
        value[MenuTitleSelectorFlags], value[MenuContinueState], value[MenuContinueSlot], value[MenuContinueX],
        value[MenuContinueY], value[MenuContinueFlags], value[MenuSaveOwner], value[MenuSaveActive],
        value[MenuSaveMode], value[MenuSaveState], value[MenuSaveEntry], value[MenuSaveSubMode],
        value[MenuSaveSubState], value[MenuSaveResult], value[MenuSaveIndex], value[MenuSaveOperation],
        value[MenuSaveCardType], value[MenuSaveDeviceReady], value[MenuSaveDialogType], value[MenuSaveMessage],
        value[MenuSaveSlotMask], value[MenuSaveSelected], value[MenuSaveSelectedMagic], value[MenuSaveSelectedValid],
        value[MenuSaveDialogWrapper], value[MenuSaveDialog], value[MenuSaveDialogEnabled], value[MenuSaveDialogComplete],
        value[MenuSaveDialogChoice], value[MenuSaveDialogResult], value[MenuSaveTitleResult]);
}

// BEGIN AE3_PLAYER_TRACE
// Private EU observation at the existing completed GameThread-loop boundary.
// ELF aad6ae76: selector221784, Entity34a514/34a520, action gate343c68.
// Integer/raw-bit reads only: no observer floating-point operations or RAM writes.
enum Ae3PlayerField : size_t
{
    PlayerKnown, PlayerGuard, PlayerScene, PlayerSceneVtable, PlayerInitialized,
    PlayerArea0, PlayerArea1,
    PlayerEntity, PlayerEntityVtable, PlayerRegistry, PlayerRegistrySlot,
    PlayerContext, PlayerBody, PlayerX, PlayerY, PlayerZ, PlayerW,
    PlayerState840, PlayerAir84c, PlayerDisabled47d, PlayerTimer45c,
    PlayerJumpGate479, PlayerJumpBuffer82c, PlayerFlags48c,
    PlayerHeld, PlayerEdges, PlayerLeftX, PlayerLeftY, PlayerRightX, PlayerRightY,
    PlayerFieldCount
};

bool ae3PlayerTraceEnabled() noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    static const bool enabled = []()
    {
        const char *value = std::getenv("PS2X_RESEARCH_PLAYER_TRACE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
#else
    return false;
#endif
}

std::array<uint32_t, PlayerFieldCount> readAe3PlayerSample(const uint8_t *rdram) noexcept
{
    static_assert(PS2_RAM_SIZE >= 0x649ad0u);
    std::array<uint32_t, PlayerFieldCount> value;
    value.fill(0xffffffffu); // Known/guard distinguish absent fields from raw all-ones.
    value[PlayerKnown] = 0u;
    value[PlayerGuard] = 1u;
    if (rdram == nullptr)
        return value;
    const auto word = [rdram](uint32_t address) { return ae3MenuWord(rdram, address); };
    // Original area bytes647cb0: raw words only, including the string terminator.
    value[PlayerArea0] = word(0x647cb0u);
    value[PlayerArea1] = word(0x647cb4u);
    // Original3440a0 uses this primary frame for jump edges, not a remapped slot.
    value[PlayerHeld] = word(0x649ab8u);
    value[PlayerEdges] = word(0x649abcu);
    value[PlayerLeftX] = word(0x649ac0u);
    value[PlayerLeftY] = word(0x649ac4u);
    value[PlayerRightX] = word(0x649ac8u);
    value[PlayerRightY] = word(0x649accu);
    value[PlayerGuard] = 2u;
    const uint32_t scene = value[PlayerScene] = word(0x635900u);
    if (!ae3MenuRamRange(scene, 0x30u))
        return value;
    value[PlayerSceneVtable] = word(scene);
    value[PlayerInitialized] = rdram[scene + 4u];
    value[PlayerGuard] = 3u;
    if (value[PlayerSceneVtable] != 0x6ae1d0u || value[PlayerInitialized] != 1u)
        return value;
    // Original current-player getter221784: null means absent, never player0.
    const uint32_t entity = value[PlayerEntity] = word(0x647f90u);
    value[PlayerGuard] = 4u;
    if (entity == 0u)
        return value;
    value[PlayerGuard] = 5u;
    if (!ae3MenuRamRange(entity, 0x260u))
        return value;
    value[PlayerEntityVtable] = word(entity);
    value[PlayerGuard] = 6u;
    if (value[PlayerEntityVtable] != 0x6b3cf0u)
        return value;
    const uint32_t registry = value[PlayerRegistry] = word(0x647e18u);
    value[PlayerGuard] = 7u;
    if (!ae3MenuRamRange(registry, 0x408u))
        return value;
    // Only the original registry's fixed256 slots (20afb0/4dd2f0); no RAM search.
    unsigned matches = 0u;
    for (uint32_t slot = 0u; slot < 256u; ++slot)
    {
        if (word(registry + 8u + slot * 4u) == entity)
        {
            ++matches;
            value[PlayerRegistrySlot] = slot;
        }
    }
    value[PlayerGuard] = 8u;
    if (matches != 1u)
        return value;
    const uint32_t context = value[PlayerContext] = word(entity + 0x58u);
    value[PlayerGuard] = 9u;
    if (!ae3MenuRamRange(context, 0x48u))
        return value;
    const uint32_t body = value[PlayerBody] = word(context + 0x40u);
    value[PlayerGuard] = 10u;
    if (!ae3MenuRamRange(body, 0x930u))
        return value;
    // Original3434b8/343570: separate height5c, planar20.y is not physical Y.
    value[PlayerX] = word(body + 0x20u);
    value[PlayerY] = word(body + 0x5cu);
    value[PlayerZ] = word(body + 0x28u);
    value[PlayerW] = word(body + 0x2cu);
    value[PlayerState840] = word(body + 0x840u);
    value[PlayerAir84c] = word(body + 0x84cu);
    value[PlayerDisabled47d] = rdram[body + 0x47du];
    value[PlayerTimer45c] = word(body + 0x45cu);
    value[PlayerJumpGate479] = rdram[body + 0x479u];
    value[PlayerJumpBuffer82c] = word(body + 0x82cu);
    value[PlayerFlags48c] = word(body + 0x48cu);
    value[PlayerGuard] = 0u;
    value[PlayerKnown] = 1u;
    return value;
}

void observeAe3PlayerChanges(const uint8_t *rdram, const void *runtime, const void *context,
                            uint64_t boot, int thread, uint32_t sp, uint64_t vsync) noexcept
{
    if (!ae3PlayerTraceEnabled())
        return; // Opt-out performs no additional guest-memory reads.
    struct Previous
    {
        const void *runtime = nullptr;
        const void *context = nullptr;
        const uint8_t *rdram = nullptr;
        uint64_t boot = 0u;
        uint32_t records = 0u;
        bool seen = false;
        bool truncated = false;
        std::array<uint32_t, PlayerFieldCount> value{};
    };
    static thread_local Previous previous;
    const auto value = readAe3PlayerSample(rdram);
    const bool sameOwner = previous.runtime == runtime && previous.context == context &&
                           previous.rdram == rdram && previous.boot == boot;
    if (sameOwner && previous.seen && previous.value == value)
        return; // VSync is an observation label, never part of the change key.
    if (sameOwner && previous.records >= 2048u)
    {
        if (!previous.truncated)
        {
            previous.truncated = true;
            std::fprintf(stderr, "[ae3-player-state] boot=%llu truncated=1 limit=2048\n",
                         static_cast<unsigned long long>(boot));
        }
        return;
    }
    if (!sameOwner)
    {
        previous.records = 0u;
        previous.truncated = false;
    }
    previous.runtime = runtime;
    previous.context = context;
    previous.rdram = rdram;
    previous.boot = boot;
    previous.seen = true;
    previous.value = value;
    ++previous.records;
    std::fprintf(stderr,
        "[ae3-player-state] boot=%llu runtime=%p context=%p thread=%d sp=%08x vsync=%llu "
        "known=%08x guard=%08x scene=%08x scene_vtable=%08x init=%08x area0=%08x area1=%08x "
        "selected_entity=%08x entity_vtable=%08x registry=%08x registry_slot=%08x "
        "player_context=%08x body=%08x x_bits=%08x y_bits=%08x z_bits=%08x w_bits=%08x "
        "state840=%08x air84c=%08x disabled47d=%08x timer45c_bits=%08x "
        "jump_gate479=%08x jump_buffer82c=%08x flags48c=%08x "
        "held=%08x edges=%08x left_x_bits=%08x left_y_bits=%08x right_x_bits=%08x right_y_bits=%08x\n",
        static_cast<unsigned long long>(boot), const_cast<void *>(runtime), const_cast<void *>(context),
        thread, static_cast<unsigned>(sp), static_cast<unsigned long long>(vsync),
        value[PlayerKnown], value[PlayerGuard], value[PlayerScene], value[PlayerSceneVtable],
        value[PlayerInitialized], value[PlayerArea0], value[PlayerArea1],
        value[PlayerEntity], value[PlayerEntityVtable],
        value[PlayerRegistry], value[PlayerRegistrySlot], value[PlayerContext], value[PlayerBody],
        value[PlayerX], value[PlayerY], value[PlayerZ], value[PlayerW],
        value[PlayerState840], value[PlayerAir84c], value[PlayerDisabled47d], value[PlayerTimer45c],
        value[PlayerJumpGate479], value[PlayerJumpBuffer82c], value[PlayerFlags48c],
        value[PlayerHeld], value[PlayerEdges], value[PlayerLeftX], value[PlayerLeftY],
        value[PlayerRightX], value[PlayerRightY]);
}
// END AE3_PLAYER_TRACE

// Opt-in passive observation of the original Lua 5.0 lua_open (ELF aad6ae76).
// Reads guest RAM only; scheduling, return values and game state stay untouched.
constexpr uint32_t kAe3LuaOpen = 0x3eed28u;
constexpr uint32_t kAe3LuaRawRunProtected = 0x3e8438u; // luaD_rawrunprotected
constexpr uint32_t kAe3LuaRawRunCallSite = 0x3eed70u;   // jal inside lua_open
constexpr uint32_t kAe3LuaThreadTag = 8u;               // L+4 tt after lua_open

std::atomic<uint64_t> ae3LuaOpenSerial{0u};

bool ae3LuaOpenTraceEnabled() noexcept
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    static const bool enabled = []()
    {
        const char *value = std::getenv("PS2X_RESEARCH_LUA_OPEN_TRACE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
#else
    return false;
#endif
}

bool readAe3GuestWord(const uint8_t *rdram, uint32_t address, uint32_t &out) noexcept
{
    out = 0u;
    if (rdram == nullptr || (address & 3u) != 0u || address > PS2_RAM_SIZE - sizeof(uint32_t))
        return false;
    std::memcpy(&out, rdram + address, sizeof(out));
    return true;
}

// f_luaopen 0x3ee9f0 sets L+0x10 = g (0x3eea44) and g+0x54 = L (0x3eea4c).
// "initialized" needs all three words; an unreadable or partial state stays 0.
// With statusRequired, a nonzero rawrunprotected status also keeps it 0.
void reportAe3LuaState(const char *phase, uint64_t serial, const uint8_t *rdram,
                       uint32_t l, uint32_t status, bool statusRequired) noexcept
{
    uint32_t g = 0u;
    uint32_t backlink = 0u;
    const bool lReadable = rdram != nullptr && l != 0u && (l & 3u) == 0u &&
                           l <= PS2_RAM_SIZE - 0x14u;
    const uint32_t tt = lReadable ? rdram[l + 4u] : 0u;
    // Bound g before forming g+0x54 so the sum cannot wrap around uint32.
    const bool gReadable = lReadable && readAe3GuestWord(rdram, l + 0x10u, g) && g != 0u &&
                           g <= PS2_RAM_SIZE - 0x58u;
    const bool backlinkReadable = gReadable && readAe3GuestWord(rdram, g + 0x54u, backlink);
    const bool initialized = backlinkReadable && backlink == l && tt == kAe3LuaThreadTag &&
                             (!statusRequired || status == 0u);
    std::fprintf(stderr,
                 "[ae3-lua-open] phase=%s serial=%llu L=%08x status=%08x tt=%02x g=%08x "
                 "backlink=%08x readable=%u initialized=%u\n",
                 phase, static_cast<unsigned long long>(serial), static_cast<unsigned>(l),
                 static_cast<unsigned>(status), static_cast<unsigned>(tt),
                 static_cast<unsigned>(g), static_cast<unsigned>(backlink),
                 static_cast<unsigned>(backlinkReadable), static_cast<unsigned>(initialized));
}
}

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = FB_WIDTH * 3 / 4; // 640x480: PS2 output is shown as 4:3
#endif
// Guest buffers and research captures stay unscaled. These are host display ratios.
static constexpr float HOST_DISPLAY_ASPECT = 4.0f / 3.0f;
static constexpr float HOST_WIDE_ASPECT = 16.0f / 9.0f;
static constexpr uint32_t AE3_PAL_ELF_CRC32 = 0x32d75018u;
static constexpr uint32_t AE3_PAL_WIDE_OPTION_ADDRESS = 0x0064a188u;
static constexpr uint32_t AE3_PAL_DISPLAY_REFRESH_ADDRESS = 0x00740294u;
// The D3D11 bridge only publishes RGBA8 surfaces through this same bound.
static constexpr uint32_t MAX_HOST_FRAME_DIMENSION = 4096;

static bool validHostFrame(uint32_t width, uint32_t height, size_t byteCount)
{
    return width != 0u && height != 0u &&
           width <= MAX_HOST_FRAME_DIMENSION && height <= MAX_HOST_FRAME_DIMENSION &&
           byteCount == static_cast<size_t>(width) * height * 4u;
}
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::filesystem::path &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        // The VU0 entry clears the state before loading the EE context.

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.accOverflow = ctx->vu0_acc_overflow;
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_acc_overflow = state.accOverflow;
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

namespace
{
    class ResearchFunctionFileTrace
    {
    public:
        ResearchFunctionFileTrace(const char *option, std::ostream *stream)
        {
            if (!option || std::strcmp(option, "1") == 0)
            {
                std::fprintf(stderr, "[research-function-trace] mode=full source=%s\n", option ? "explicit" : "default");
                return;
            }
            if (std::strcmp(option, "0") != 0)
                throw std::runtime_error("PS2X_RESEARCH_FUNCTION_TRACE requires exactly 0 or 1");

            // log_stream() may return cerr when its file could not be opened.
            // Never change a standard stream or a buffer shared with one.
            if (!stream || stream == &std::cerr || stream == &std::clog || stream == &std::cout ||
                stream->rdbuf() == std::cerr.rdbuf() || stream->rdbuf() == std::clog.rdbuf() ||
                stream->rdbuf() == std::cout.rdbuf())
                throw std::runtime_error("PS2X_RESEARCH_FUNCTION_TRACE=0 refused: standard-stream fallback must remain enabled");
            auto *file = dynamic_cast<std::ofstream *>(stream);
            if (!file || !file->is_open() || !file->good() ||
                (file->exceptions() & std::ios::failbit) != 0)
                throw std::runtime_error("PS2X_RESEARCH_FUNCTION_TRACE=0 requires an open, good owned file with nonthrowing failbit");

            m_stream = file;
            m_previousState = file->rdstate();
            file->setstate(std::ios::failbit);
            std::fprintf(stderr, "[research-function-trace] mode=off owned-file-only; stderr and runtime diagnostics preserved\n");
        }

        ~ResearchFunctionFileTrace() noexcept
        {
            if (m_stream)
            {
                try { m_stream->clear(m_previousState); }
                catch (...) { std::fprintf(stderr, "[research-function-trace] owned-file state restoration failed\n"); }
            }
        }

        ResearchFunctionFileTrace(const ResearchFunctionFileTrace &) = delete;
        ResearchFunctionFileTrace &operator=(const ResearchFunctionFileTrace &) = delete;

    private:
        std::ostream *m_stream = nullptr;
        std::ios::iostate m_previousState = std::ios::goodbit;
    };

    void writeResearchFrameFile(const std::filesystem::path &path, const void *data, size_t size)
    {
#if defined(_WIN32)
        std::FILE *raw = ::_wfopen(path.c_str(), L"wbx");
#else
        std::FILE *raw = std::fopen(path.c_str(), "wbx");
#endif
        if (!raw)
            throw std::runtime_error("Cannot create exclusive native-frame file");
        std::unique_ptr<std::FILE, decltype(&std::fclose)> file(raw, &std::fclose);
        if (std::fwrite(data, 1u, size, file.get()) != size || std::fflush(file.get()) != 0)
            throw std::runtime_error("Cannot write native-frame file");
    }

    // Private diagnostic consumer of prepared frames. It does not render.
    class ResearchFrameCheckpoints
    {
    public:
        void configure(const char *option, const std::filesystem::path &host) noexcept
        {
            if (!option)
                return; // Default off, including performance runs: no file work.
            try
            {
                const char *cursor = option;
                size_t count = 0u;
                do
                {
                    if (count == m_ticks.size() || *cursor < '0' || *cursor > '9')
                        throw std::runtime_error("Expected 1..6 strictly increasing decimal VSync ticks");
                    uint64_t value = 0u;
                    do
                    {
                        const unsigned digit = static_cast<unsigned>(*cursor++ - '0');
                        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u)
                            throw std::runtime_error("Checkpoint VSync tick overflows uint64");
                        value = value * 10u + digit;
                    } while (*cursor >= '0' && *cursor <= '9');
                    if (count != 0u && value <= m_ticks[count - 1u])
                        throw std::runtime_error("Checkpoint ticks must be strictly increasing");
                    m_ticks[count++] = value;
                    if (!*cursor)
                        break;
                    if (*cursor++ != ',' || !*cursor)
                        throw std::runtime_error("Checkpoint ticks require a finite comma-separated list");
                } while (true);

                namespace fs = std::filesystem;
                if (!host.is_absolute() || host.filename() != "host" || !fs::is_directory(host))
                    throw std::runtime_error("Checkpoint export requires an absolute private sandbox/host mount");
                const auto sandbox = fs::canonical(host.parent_path());
                if (sandbox.empty() || sandbox == sandbox.root_path() ||
                    !fs::equivalent(sandbox, fs::canonical(host).parent_path()))
                    throw std::runtime_error("Invalid private sandbox for checkpoint export");
                m_output = sandbox / "native_frames";
                if (!fs::create_directory(m_output))
                    throw std::runtime_error("native_frames already exists; refusing reuse");
                m_ownsOutput = true;
                m_count = count;
                std::ostringstream plan;
                plan << "{\"schema\":1,\"phase\":\"host_presentation_checkpoints\","
                     << "\"frame_tick_known\":false,\"requested_vsync_ticks\":[";
                for (size_t index = 0u; index < m_count; ++index)
                {
                    if (index) plan << ',';
                    plan << m_ticks[index];
                }
                plan << "]}\n";
                const auto text = plan.str();
                writeResearchFrameFile(m_output / "plan.json", text.data(), text.size());
                std::fprintf(stderr, "[frame-checkpoints] armed=%zu path=%s\n", m_count, m_output.string().c_str());
            }
            catch (const std::exception &error)
            {
                m_failed = true;
                std::fprintf(stderr, "[frame-checkpoints] diagnostic disabled: %s\n", error.what());
            }
            catch (...)
            {
                m_failed = true;
                std::fprintf(stderr, "[frame-checkpoints] diagnostic disabled: unknown exception\n");
            }
        }

        void captureAtVBlank(GS &gs, uint64_t tick) noexcept
        {
            if (m_failed)
                return;
            while (m_captureNext < m_count && m_ticks[m_captureNext] < tick)
                ++m_captureNext;
            if (m_captureNext == m_count || m_ticks[m_captureNext] != tick)
                return;
            auto &frame = m_captured[m_captureNext++];
            try
            {
                if (!gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height,
                                                          &frame.displayFbp, &frame.sourceFbp,
                                                          &frame.usedPreferred))
                    return;
                const auto provenance = gs_presentation_provenance::copiedFor(&gs);
                if (provenance.valid && provenance.requestTick == tick)
                    frame.provenance = provenance;
            }
            catch (const std::exception &error)
            {
                m_failed = true;
                std::fprintf(stderr, "[frame-checkpoints] VBlank copy failed: %s\n", error.what());
            }
            catch (...)
            {
                m_failed = true;
                std::fprintf(stderr, "[frame-checkpoints] VBlank copy failed: unknown exception\n");
            }
        }

        void exportCaptured() noexcept
        {
            // The game thread has joined. Image encoding and file I/O stay on
            // the host thread, outside the guest's field execution.
            while (!m_failed && m_next < m_captureNext)
            {
                auto &frame = m_captured[m_next];
                if (frame.provenance.valid)
                    observe(frame.provenance, frame.provenance.requestTick, frame.pixels,
                            frame.width, frame.height, frame.displayFbp, frame.sourceFbp, frame.usedPreferred,
                            "VBlank.copyLatchedHostPresentationFrame");
                else
                {
                    std::fprintf(stderr, "[frame-checkpoints] no prepared image at VBlank %llu\n",
                                 static_cast<unsigned long long>(m_ticks[m_next]));
                    m_status[m_next++] = "missed";
                }
            }
        }

        void observe(const gs_presentation_provenance::Token &provenance, uint64_t sampledLiveTick,
                     const std::vector<uint8_t> &prepared,
                     uint32_t width, uint32_t height, uint32_t displayFbp,
                     uint32_t sourceFbp, bool usedPreferred,
                     const char *source = "UploadFrame.copyLatchedHostPresentationFrame") noexcept
        {
            if (m_failed || m_next == m_count || !provenance.valid)
                return;
            const uint64_t observedTick = provenance.requestTick;
            while (m_next < m_count && m_ticks[m_next] < observedTick)
            {
                m_status[m_next] = "missed";
                std::fprintf(stderr, "[frame-checkpoints] missed=%llu observed=%llu\n",
                             static_cast<unsigned long long>(m_ticks[m_next]),
                             static_cast<unsigned long long>(observedTick));
                ++m_next;
            }
            if (m_next == m_count || m_ticks[m_next] != observedTick)
                return; // Never substitute a later host image for a missed tick.
            const size_t index = m_next++;
            m_status[index] = "failed";
            try
            {
                if (!validHostFrame(width, height, prepared.size()))
                    throw std::runtime_error("Invalid prepared RGBA dimensions or byte count");
                // Freeze exactly the already composed image, including alpha.
                // No extra copyLatched/latch/Flush/Present/DMA/raster operation.
                std::vector<uint8_t> pixels = prepared;
                uint8_t alphaMin = 255u, alphaMax = 0u;
                uint64_t transparent = 0u, nonOpaque = 0u;
                for (size_t offset = 3u; offset < pixels.size(); offset += 4u)
                {
                    const uint8_t alpha = pixels[offset];
                    alphaMin = std::min(alphaMin, alpha);
                    alphaMax = std::max(alphaMax, alpha);
                    transparent += alpha == 0u;
                    nonOpaque += alpha != 255u;
                }
                Image image{pixels.data(), static_cast<int>(width), static_cast<int>(height),
                            1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                int pngSize = 0;
                std::unique_ptr<unsigned char, decltype(&MemFree)> png(
                    ExportImageToMemory(image, ".png", &pngSize), &MemFree);
                if (!png || pngSize <= 0)
                    throw std::runtime_error("Checkpoint PNG encoding failed");
                const auto output = m_output / ("vsync_" + std::to_string(observedTick));
                if (!std::filesystem::create_directory(output))
                    throw std::runtime_error("Checkpoint directory already exists; refusing reuse");
                writeResearchFrameFile(output / "frame.png", png.get(), static_cast<size_t>(pngSize));
                std::ostringstream metadata;
                metadata << "{\"schema\":1,\"phase\":\"host_presentation_checkpoint\","
                         << "\"source\":\"" << source << "\","
                         << "\"requested_vsync_tick\":" << m_ticks[index]
                         << ",\"observed_vsync_tick\":" << sampledLiveTick
                         << ",\"sampled_live_vsync_tick\":" << sampledLiveTick;
                gs_presentation_provenance::writeJson(metadata, provenance);
                metadata
                         << ",\"width\":" << width << ",\"height\":" << height
                         << ",\"rgba_bytes\":" << pixels.size() << ",\"display_fbp\":" << displayFbp
                         << ",\"source_fbp\":" << sourceFbp << ",\"used_preferred\":" << (usedPreferred ? "true" : "false")
                         << ",\"alpha_min\":" << static_cast<unsigned>(alphaMin)
                         << ",\"alpha_max\":" << static_cast<unsigned>(alphaMax)
                         << ",\"alpha_zero_pixels\":" << transparent
                         << ",\"alpha_below_255_pixels\":" << nonOpaque << "}\n";
                const auto text = metadata.str();
                writeResearchFrameFile(output / "frame.json", text.data(), text.size());
                m_status[index] = "exported";
                std::fprintf(stderr, "[frame-checkpoints] exported=%llu path=%s\n",
                             static_cast<unsigned long long>(observedTick), output.string().c_str());
            }
            catch (const std::exception &error)
            {
                m_failed = true; // No retries or replacement images after failure.
                std::fprintf(stderr, "[frame-checkpoints] diagnostic disabled: %s\n", error.what());
            }
            catch (...)
            {
                m_failed = true;
                std::fprintf(stderr, "[frame-checkpoints] diagnostic disabled: unknown exception\n");
            }
        }

        ~ResearchFrameCheckpoints() noexcept
        {
            if (!m_ownsOutput)
                return;
            try
            {
                std::ostringstream summary;
                summary << "{\"schema\":1,\"diagnostic_failed\":" << (m_failed ? "true" : "false")
                        << ",\"checkpoints\":[";
                for (size_t index = 0u; index < m_count; ++index)
                {
                    if (index) summary << ',';
                    summary << "{\"requested_vsync_tick\":" << m_ticks[index] << ",\"status\":\""
                            << (m_status[index] ? m_status[index] : "not_observed") << "\"}";
                }
                summary << "]}\n";
                const auto text = summary.str();
                writeResearchFrameFile(m_output / "summary.json", text.data(), text.size());
            }
            catch (...)
            {
                std::fprintf(stderr, "[frame-checkpoints] diagnostic summary failed\n");
            }
        }

        ResearchFrameCheckpoints() = default;
        ResearchFrameCheckpoints(const ResearchFrameCheckpoints &) = delete;
        ResearchFrameCheckpoints &operator=(const ResearchFrameCheckpoints &) = delete;

    private:
        struct CapturedFrame
        {
            gs_presentation_provenance::Token provenance{};
            std::vector<uint8_t> pixels;
            uint32_t width = 0u, height = 0u, displayFbp = 0u, sourceFbp = 0u;
            bool usedPreferred = false;
        };
        std::array<CapturedFrame, 6> m_captured{};
        size_t m_captureNext = 0u;
        std::array<uint64_t, 6> m_ticks{};
        std::array<const char *, 6> m_status{};
        std::filesystem::path m_output;
        size_t m_count = 0u, m_next = 0u;
        bool m_ownsOutput = false, m_failed = false;
    };

    thread_local ResearchFrameCheckpoints *s_vblankFrameCheckpoints = nullptr;
    thread_local ae3::host::FrameAspectHistory *s_frameAspectHistory = nullptr;

    void exportResearchFrame(PS2Runtime &runtime, bool guestThreadFailed,
                             const std::filesystem::path *parkRequest = nullptr) noexcept
    {
        try
        {
            const char *enabled = std::getenv(parkRequest ? "PS2X_RESEARCH_WARM_FRAME" : "PS2X_RESEARCH_EXPORT_FRAME");
            if (!enabled || std::strcmp(enabled, "1") != 0)
                return;
            namespace fs = std::filesystem;
            const auto host = PS2Runtime::getIoPaths().hostRoot;
            if (!host.is_absolute() || host.filename() != "host" || !fs::is_directory(host))
                throw std::runtime_error("Native-frame export requires an absolute private sandbox/host mount");
            const auto sandbox = fs::canonical(host.parent_path());
            if (sandbox.empty() || sandbox == sandbox.root_path() ||
                !fs::equivalent(sandbox, fs::canonical(host).parent_path()))
                throw std::runtime_error("Invalid private sandbox for native-frame export");
            if (parkRequest && (!parkRequest->is_absolute() ||
                fs::canonical(parkRequest->parent_path()) != fs::canonical(host) / "ae3_native"))
                throw std::runtime_error("Warm frame requires the owned native request directory");
            const auto output = parkRequest
                ? parkRequest->parent_path() / (parkRequest->stem().string() + ".frame")
                : sandbox / "native_frame";
            if (!fs::create_directory(output))
                throw std::runtime_error("Native-frame directory already exists; refusing reuse");

            // Terminal-only raw context: the worker has joined. Preserve every
            // register/padding byte; never substitute the published CPU cache.
            const char *exportEeContext = std::getenv("PS2X_RESEARCH_EXPORT_EE_CONTEXT");
            if (!parkRequest && exportEeContext && std::strcmp(exportEeContext, "1") == 0)
            {
                if (const R5900Context *context = runtime.eeScheduler().currentContext())
                {
                    uint32_t vf1Bits[4]{}, vf2Bits[4]{};
                    std::memcpy(vf1Bits, &context->vu0_vf[1], sizeof(vf1Bits));
                    std::memcpy(vf2Bits, &context->vu0_vf[2], sizeof(vf2Bits));
                    writeResearchFrameFile(output / "ee_context.bin", context, sizeof(R5900Context));
                    std::ostringstream contextMetadata;
                    contextMetadata << "{\"schema\":1,\"phase\":\"after_game_thread_join\","
                                    << "\"source\":\"eeScheduler.currentContext\",\"pc\":" << context->pc
                                    << ",\"a0\":" << getRegU32(context, 4)
                                    << ",\"sizeof_R5900Context\":" << sizeof(R5900Context)
                                    << ",\"alignof_R5900Context\":" << alignof(R5900Context)
                                    << ",\"vf1_uint32_bits\":[";
                    for (size_t lane = 0u; lane < 4u; ++lane)
                    {
                        if (lane) contextMetadata << ',';
                        contextMetadata << vf1Bits[lane];
                    }
                    contextMetadata << "],\"vf2_uint32_bits\":[";
                    for (size_t lane = 0u; lane < 4u; ++lane)
                    {
                        if (lane) contextMetadata << ',';
                        contextMetadata << vf2Bits[lane];
                    }
                    contextMetadata << "]}\n";
                    const auto contextText = contextMetadata.str();
                    writeResearchFrameFile(output / "ee_context.json", contextText.data(), contextText.size());
                }
            }

            // Terminal caller is after join; optional warm caller is parked on
            // its existing guest stack. Copy only the mutex-protected prepared
            // frame; never latch, flush, render, run DMA or update the guest.
            const auto &memory = runtime.memory();
            const uint64_t gsWrites = memory.gsWriteCount();
            const uint64_t observedTick = runtime.eeScheduler().currentVSyncTick();
            std::vector<uint8_t> pixels;
            uint32_t width = 0u, height = 0u, displayFbp = 0u, sourceFbp = 0u;
            bool preferred = false;
            const char *status = "no_latched_frame";
            bool exported = false;
            gs_presentation_provenance::Token provenance{};
            uint8_t alphaMin = 255u, alphaMax = 0u;
            uint64_t transparent = 0u, nonOpaque = 0u;
            // A prepared frame is authoritative; GS-MMIO count is diagnostic only.
            if (runtime.gs().copyLatchedHostPresentationFrame(pixels, width, height,
                                                             &displayFbp, &sourceFbp, &preferred))
            {
                provenance = gs_presentation_provenance::copiedFor(&runtime.gs());
                if (!validHostFrame(width, height, pixels.size()))
                    throw std::runtime_error("Invalid native-frame dimensions or RGBA byte count");
                for (size_t offset = 3u; offset < pixels.size(); offset += 4u)
                {
                    const uint8_t alpha = pixels[offset];
                    alphaMin = std::min(alphaMin, alpha);
                    alphaMax = std::max(alphaMax, alpha);
                    transparent += alpha == 0u;
                    nonOpaque += alpha != 255u;
                }
                Image image{pixels.data(), static_cast<int>(width), static_cast<int>(height),
                            1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                int pngSize = 0;
                // Same Raylib PNG encoder as ExportImage; memory export
                // permits exclusive Unicode-path writes instead of "wb".
                std::unique_ptr<unsigned char, decltype(&MemFree)> png(
                    ExportImageToMemory(image, ".png", &pngSize), &MemFree);
                if (!png || pngSize <= 0)
                    throw std::runtime_error("Native-frame PNG encoding failed");
                writeResearchFrameFile(output / "frame.png", png.get(), static_cast<size_t>(pngSize));
                // image borrows pixels: do not UnloadImage or change alpha.
                status = "exported";
                exported = true;
            }
            if (parkRequest)
            {
                // PNG-only early return: no RAM/IOP dump, scheduler snapshot,
                // nocard export-once consumption or misleading after-join label.
                std::ostringstream metadata;
                metadata << "{\"schema\":1,\"phase\":\"warm_park\",\"status\":\"" << status
                         << "\",\"png_written\":" << (exported ? "true" : "false")
                         << ",\"observed_vsync_tick\":" << observedTick;
                gs_presentation_provenance::writeJson(metadata, provenance);
                metadata
                         << ",\"width\":" << width << ",\"height\":" << height
                         << ",\"rgba_bytes\":" << pixels.size() << ",\"display_fbp\":" << displayFbp
                         << ",\"source_fbp\":" << sourceFbp << ",\"used_preferred\":" << (preferred ? "true" : "false")
                         << ",\"alpha_min\":";
                if (exported) metadata << static_cast<unsigned>(alphaMin); else metadata << "null";
                metadata << ",\"alpha_max\":";
                if (exported) metadata << static_cast<unsigned>(alphaMax); else metadata << "null";
                metadata << ",\"alpha_zero_pixels\":" << transparent
                         << ",\"alpha_below_255_pixels\":" << nonOpaque << "}\n";
                const auto text = metadata.str();
                writeResearchFrameFile(output / "frame.json", text.data(), text.size());
                std::fprintf(stderr, "[warm-frame] status=%s path=%s\n", status, output.string().c_str());
                return;
            }
            // EU diagnostic only: original3c4d84 reads14 bytes into0069a890.
            // Snapshot after GameThread.join(), including strict failures. A
            // matching value alone is not a FILEIO/boot success predicate.
            std::string romverHex;
            const uint8_t *rdram = runtime.memory().getRDRAM();
            const char *exportRdram = std::getenv("PS2X_RESEARCH_EXPORT_RDRAM");
            const bool rdramRequested = exportRdram && std::strcmp(exportRdram, "1") == 0;
            if (rdramRequested)
            {
                if (!rdram)
                    throw std::runtime_error("RDRAM checkpoint requested without initialized RAM");
                const uint8_t *scratchpad = runtime.memory().getScratchpad();
                if (!scratchpad)
                    throw std::runtime_error("Scratchpad checkpoint requested without initialized scratchpad");
                static_assert(PS2_SCRATCHPAD_SIZE == 16u * 1024u);
                // No guest/MMIO reads: the joined worker can no longer mutate either buffer.
                // Private research output only; contains original game code and data.
                writeResearchFrameFile(output / "rdram.bin", rdram, PS2_RAM_SIZE);
                writeResearchFrameFile(output / "scratchpad.bin", scratchpad, PS2_SCRATCHPAD_SIZE);
            }
            const char *exportIop = std::getenv("PS2X_RESEARCH_EXPORT_IOP_RAM");
            const bool iopRequested = exportIop && std::strcmp(exportIop, "1") == 0;
            constexpr size_t iopRamBytes = 2u * 1024u * 1024u;
            if (iopRequested)
            {
                // GameThread has joined. This existing bulk API copies RAM only;
                // it neither reads MMIO nor advances IOP, DMA, IRQ or audio work.
                // Keep original code/data in the same exclusive private output.
                std::vector<uint8_t> iopRam(iopRamBytes);
                if (!runtime.readIopMemory(0u, iopRam.data(), iopRam.size()))
                    throw std::runtime_error("IOP RAM checkpoint requested without readable RAM");
                writeResearchFrameFile(output / "iop_ram.bin", iopRam.data(), iopRam.size());
            }
            if (rdram)
            {
                constexpr char digits[] = "0123456789abcdef";
                for (uint32_t offset = 0u; offset < 14u; ++offset)
                {
                    const uint8_t value = rdram[0x69A890u + offset];
                    romverHex.push_back(digits[value >> 4u]);
                    romverHex.push_back(digits[value & 15u]);
                }
            }
            std::ostringstream metadata;
            metadata << "{\"schema\":1,\"status\":\"" << status << "\",\"png_written\":" << (exported ? "true" : "false")
                     << ",\"phase\":\"after_game_thread_join\",\"guest_thread_failed\":" << (guestThreadFailed ? "true" : "false")
                     << ",\"boot_success_claimed\":false,\"observed_vsync_tick\":" << observedTick;
            gs_presentation_provenance::writeJson(metadata, provenance);
            metadata
                     << ",\"eu_romver_read14_address\":6924432,\"eu_romver_read14_hex\":\"" << romverHex << "\""
                     << ",\"rdram_checkpoint_bytes\":" << (rdramRequested ? PS2_RAM_SIZE : 0u)
                     << ",\"scratchpad_checkpoint_bytes\":" << (rdramRequested ? PS2_SCRATCHPAD_SIZE : 0u)
                     << ",\"iop_ram_checkpoint_bytes\":" << (iopRequested ? iopRamBytes : 0u)
                     << ",\"gs_writes\":" << gsWrites << ",\"dma_starts\":" << memory.dmaStartCount()
                     << ",\"gif_copies\":" << memory.gifCopyCount() << ",\"vif_writes\":" << memory.vifWriteCount()
                     << ",\"width\":" << width << ",\"height\":" << height << ",\"rgba_bytes\":" << pixels.size()
                     << ",\"display_fbp\":" << displayFbp << ",\"source_fbp\":" << sourceFbp
                     << ",\"used_preferred\":" << (preferred ? "true" : "false") << ",\"alpha_min\":";
            if (exported) metadata << static_cast<unsigned int>(alphaMin); else metadata << "null";
            metadata << ",\"alpha_max\":";
            if (exported) metadata << static_cast<unsigned int>(alphaMax); else metadata << "null";
            metadata << ",\"alpha_zero_pixels\":" << transparent << ",\"alpha_below_255_pixels\":" << nonOpaque << "}\n";
            const auto text = metadata.str();
            writeResearchFrameFile(output / "frame.json", text.data(), text.size());
            gs_nocard_snapshot::exportBinding(&runtime.gs(), exported, width, height,
                                               displayFbp, sourceFbp, preferred, observedTick);

            // Passive EU render-fence snapshot after join. Read stored values;
            // do not poll MMIO, drain a queue or execute another guest phase.
            const auto snapshot = runtime.eeScheduler().snapshot();
            const auto &vif = memory.vif1_regs;
            const auto &vu = runtime.vu1().state();
            const auto &input = memory.m_vif1Input;
            const size_t inputOffset = memory.m_vif1InputOffset;
            const bool inputRangeValid = inputOffset <= input.size();
            const auto floatBits = [](const float &value) {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };
            std::ostringstream fence;
            fence << "{\"schema\":1,\"phase\":\"after_game_thread_join\",\"snapshot_sequence\":" << snapshot.sequence
                  << ",\"ee_cycle\":" << snapshot.eeCycle << ",\"vsync_tick\":" << observedTick
                  << ",\"published_cpu_pc\":" << runtime.cpu().pc
                  << ",\"published_cpu_cop0_status\":" << runtime.cpu().cop0_status
                  << ",\"eu_fence_address\":6594980,\"eu_fence_counter\":";
            if (rdram)
            {
                uint32_t counter = 0u;
                std::memcpy(&counter, rdram + 0x64A1A4u, sizeof(counter));
                fence << counter;
            }
            else fence << "null";
            fence << ",\"vif1\":{\"stat\":" << vif.stat << ",\"err\":" << vif.err << ",\"mark\":" << vif.mark
                  << ",\"code\":" << vif.code << ",\"cycle\":" << vif.cycle << ",\"num\":" << vif.num
                  << ",\"top\":" << vif.top << ",\"tops\":" << vif.tops << ",\"itop\":" << vif.itop
                  << ",\"itops\":" << vif.itops << ",\"pending_input_bytes\":";
            if (inputRangeValid) fence << input.size() - inputOffset; else fence << "null";
            fence << ",\"input_size\":" << input.size() << ",\"input_offset\":" << inputOffset
                  << ",\"input_range_valid\":" << (inputRangeValid ? "true" : "false")
                  << ",\"waiting\":" << (memory.m_vif1Waiting ? "true" : "false")
                  << ",\"processing\":" << (memory.m_vif1Processing ? "true" : "false")
                  << ",\"dma_awaiting_completion\":" << (memory.m_vif1DmaAwaitingCompletion ? "true" : "false")
                  << ",\"queued_transfers\":" << memory.m_pendingVif1Transfers.size()
                  << ",\"path2_image_qwc\":" << memory.m_vif1PendingPath2ImageQwc
                  << ",\"path2_direct_hl\":" << (memory.m_vif1PendingPath2DirectHl ? "true" : "false")
                  << ",\"path3_masked\":" << (memory.m_path3Masked ? "true" : "false")
                  << ",\"path3_masked_fifo_count\":" << memory.m_path3MaskedFifo.size()
                  << ",\"next_input_word\":";
            if (inputRangeValid && input.size() - inputOffset >= sizeof(uint32_t))
            {
                uint32_t word = 0u;
                std::memcpy(&word, input.data() + inputOffset, sizeof(word));
                fence << word;
            }
            else fence << "null";
            fence << ",\"input_tail_hex\":\"";
            constexpr char hexDigits[] = "0123456789abcdef";
            const size_t tailStart = input.size() > 64u ? input.size() - 64u : 0u;
            for (size_t index = tailStart; index < input.size(); ++index)
                fence << hexDigits[input[index] >> 4u] << hexDigits[input[index] & 15u];
            fence << "\"},\"gif_pending\":{\"path1\":" << (runtime.gifArbiter().hasPending(GifPathId::Path1) ? "true" : "false")
                  << ",\"path2\":" << (runtime.gifArbiter().hasPending(GifPathId::Path2) ? "true" : "false")
                  << ",\"path3\":" << (runtime.gifArbiter().hasPending(GifPathId::Path3) ? "true" : "false") << "}"
                  << ",\"stored_mmio\":{";
            constexpr std::array<uint32_t, 8> addresses{
                0x1000F000u, 0x1000F010u, 0x1000E010u, 0x10009000u,
                0x10009010u, 0x10009020u, 0x10009030u, 0x10003C10u};
            for (size_t index = 0u; index < addresses.size(); ++index)
            {
                if (index) fence << ',';
                const auto value = memory.m_ioRegisters.find(addresses[index]);
                fence << '"' << addresses[index] << "\":";
                if (value == memory.m_ioRegisters.end()) fence << "null";
                else fence << value->second;
            }
            fence << "},\"vu1\":{\"pending_work\":" << (runtime.hasPendingVu1Work() ? "true" : "false")
                  << ",\"stop_reason\":" << static_cast<unsigned>(runtime.vu1StopReason())
                  << ",\"pc\":" << vu.pc << ",\"cycles\":" << vu.cycles
                  << ",\"ebit\":" << (vu.ebit ? "true" : "false")
                  << ",\"halt_after_delay\":" << (vu.haltAfterDelaySlot ? "true" : "false")
                  << ",\"stopped_by_d\":" << (vu.stoppedByD ? "true" : "false")
                  << ",\"stopped_by_t\":" << (vu.stoppedByT ? "true" : "false")
                  << ",\"branch_pending\":" << (vu.branchPending ? "true" : "false")
                  << ",\"branch_target\":" << vu.branchTarget << ",\"branch_delay\":" << vu.branchDelay
                  << ",\"top\":" << vu.top << ",\"itop\":" << vu.itop
                  << ",\"mac\":" << vu.mac << ",\"clip\":" << vu.clip << ",\"status\":" << vu.status
                  << ",\"q_bits\":" << floatBits(vu.q) << ",\"p_bits\":" << floatBits(vu.p)
                  << ",\"i_bits\":" << floatBits(vu.i) << ",\"r_bits\":" << vu.r << ",\"vi_bits\":[";
            for (size_t index = 0u; index < 16u; ++index)
            {
                if (index) fence << ',';
                fence << static_cast<uint32_t>(vu.vi[index]);
            }
            fence << "],\"acc_bits\":[";
            for (size_t index = 0u; index < 4u; ++index)
            {
                if (index) fence << ',';
                fence << floatBits(vu.acc[index]);
            }
            fence << "],\"vf_bits\":[";
            for (size_t reg = 0u; reg < 32u; ++reg)
            {
                if (reg) fence << ',';
                fence << '[';
                for (size_t lane = 0u; lane < 4u; ++lane)
                {
                    if (lane) fence << ',';
                    fence << floatBits(vu.vf[reg][lane]);
                }
                fence << ']';
            }
            fence << "]}}\n";
            const auto fenceText = fence.str();
            writeResearchFrameFile(output / "fence.json", fenceText.data(), fenceText.size());
            // Passive device checkpoint after the same joined worker as the frame/RAM.
            // The const snapshot copies fields; do not poll MMIO or advance DMA here.
            std::ostringstream ipu;
            ipu << "{\"schema\":1,\"phase\":\"after_game_thread_join\",\"state\":";
            if (memory.m_ipuState)
            {
                const auto state = memory.m_ipuState->snapshot();
                ipu << "{\"control\":" << state.control
                    << ",\"command_data\":" << state.commandData << ",\"command_busy\":" << state.commandBusy
                    << ",\"top_data\":" << state.topData << ",\"top_busy\":" << state.topBusy
                    << ",\"bit_pointer\":" << state.bitPointer << ",\"bit_position\":" << state.bitPosition
                    << ",\"input_qwords\":" << state.inputQwords << ",\"internal_qwords\":" << state.internalQwords
                    << ",\"opcode\":" << state.opcode << ",\"pending_phase\":" << state.pendingPhase
                    << ",\"table_bytes\":" << state.tableBytes << ",\"vdec_table\":" << state.vdecTable
                    << ",\"vdec_result_ready\":" << (state.vdecResultReady ? "true" : "false")
                    << ",\"data_requested\":" << (state.dataRequested ? "true" : "false")
                    << ",\"interrupt_pending\":" << (state.interruptPending ? "true" : "false") << '}';
            }
            else ipu << "null";
            ipu << ",\"stored_mmio\":{";
            constexpr std::array<uint32_t, 23> ipuAddresses{
                0x1000B000u, 0x1000B010u, 0x1000B020u, 0x1000B400u,
                0x1000B410u, 0x1000B420u, 0x1000B430u, 0x1000E000u,
                0x1000E010u, 0x1000F000u, 0x1000F010u, 0x1000F520u,
                0x1000D000u, 0x1000D010u, 0x1000D020u, 0x1000D030u, 0x1000D080u,
                0x1000D400u, 0x1000D410u, 0x1000D420u, 0x1000D430u, 0x1000D480u,
                0x1000E030u};
            for (size_t index = 0u; index < ipuAddresses.size(); ++index)
            {
                if (index) ipu << ',';
                const auto value = memory.m_ioRegisters.find(ipuAddresses[index]);
                ipu << '"' << ipuAddresses[index] << "\":";
                if (value == memory.m_ioRegisters.end()) ipu << "null";
                else ipu << value->second;
            }
            ipu << "}}\n";
            const auto ipuText = ipu.str();
            writeResearchFrameFile(output / "ipu.json", ipuText.data(), ipuText.size());
            std::fprintf(stderr, "[native-frame] %s\n", status);
        }
        catch (const std::exception &error)
        {
            std::fprintf(stderr, "[native-frame] diagnostic failed: %s\n", error.what());
        }
        catch (...)
        {
            std::fprintf(stderr, "[native-frame] diagnostic failed: unknown exception\n");
        }
    }
}

// Private free function; no public game header or class-layout change.
namespace ae3::research
{
    void exportWarmParkFrame(PS2Runtime &runtime, const std::filesystem::path &request) noexcept
    {
        exportResearchFrame(runtime, false, &request);
    }
}

namespace ae3::presentation
{
// Estimate motion on a 320x224 grid around the symmetric midpoint. Each
// candidate samples a neighbourhood on both images. No guest geometry is used.
static constexpr char motionShader[] = R"GLSL(#version 330
in vec2 fragTexCoord;
out vec4 finalColor;
uniform sampler2D texture0;
uniform sampler2D previous;
uniform vec2 extent;
uniform vec2 stepUV;
vec3 sampleAt(sampler2D image, vec2 uv) {
    return texture(image, clamp(uv, 0.5 / textureSize(image,0), extent - 0.5 / textureSize(image,0))).rgb;
}
float distanceAt(vec2 uv, vec2 delta) {
    vec3 e = abs(sampleAt(previous,uv-delta) - sampleAt(texture0,uv+delta));
    return dot(e,vec3(0.30,0.50,0.20));
}
float score(vec2 uv,vec2 v, float spacing) {
    vec2 d=v*stepUV;
    vec2 r=spacing*stepUV;
    float sum=distanceAt(uv,d)*2.0;
    sum+=distanceAt(uv+vec2(r.x,0),d)+distanceAt(uv-vec2(r.x,0),d);
    sum+=distanceAt(uv+vec2(0,r.y),d)+distanceAt(uv-vec2(0,r.y),d);
    sum+=distanceAt(uv+r,d)+distanceAt(uv-r,d);
    sum+=distanceAt(uv+vec2(r.x,-r.y),d)+distanceAt(uv-vec2(r.x,-r.y),d);
    return sum*0.1+dot(v,v)*0.00006;
}
void main() {
    vec2 uv=fragTexCoord;
    vec2 v=vec2(0);
    float zero=score(uv,v,1.5);
    if(zero<0.008) { finalColor=vec4(128.0/255.0,128.0/255.0,0,1); return; }
    float best=zero;
    for(float radius=4.0;radius>=0.5;radius*=0.5) {
        float spacing=max(1.5,radius);
        vec2 center=v;
        best=score(uv,center,spacing);
        for(int y=-1;y<=1;++y) for(int x=-1;x<=1;++x) {
            if(x==0 && y==0) continue;
            vec2 candidate=center+vec2(x,y)*radius;
            float e=score(uv,candidate,spacing);
            if(e<best) { best=e; v=candidate; }
        }
        // Keep small displacements available even after a coarse false match.
        float still=score(uv,vec2(0),spacing);
        if(still<best) { best=still; v=vec2(0); }
    }
    float confidence=smoothstep(0.003,0.025,zero-best)*(1.0-smoothstep(0.09,0.22,best));
    finalColor=vec4((128.0+v*16.0)/255.0,confidence,1.0);
}
)GLSL";

static constexpr char interpolateShader[] = R"GLSL(#version 330
in vec2 fragTexCoord;
out vec4 finalColor;
uniform sampler2D texture0;
uniform sampler2D previous;
uniform sampler2D flowMap;
uniform vec2 extent;
uniform vec2 stepUV;
uniform float phase;
vec3 sampleAt(sampler2D image, vec2 uv) {
    return texture(image,clamp(uv,0.5/textureSize(image,0),extent-0.5/textureSize(image,0))).rgb;
}
float errorRGB(vec3 a,vec3 b) { return dot(abs(a-b),vec3(0.3,0.5,0.2)); }
vec3 motion(vec2 uv) {
    vec3 f=texture(flowMap,vec2(uv.x,extent.y-uv.y)/extent).rgb;
    return vec3((f.xy*255.0-128.0)*stepUV/16.0,f.z);
}
void main() {
    vec2 p=fragTexCoord;
    vec3 a=sampleAt(previous,p), b=sampleAt(texture0,p);
    float unchanged=errorRGB(a,b);
    if(unchanged<0.012) { finalColor=vec4(b,1); return; }
    vec3 f=motion(p);
    if(abs(phase-0.5)>0.01) f=motion(p+(1.0-2.0*phase)*f.xy);
    vec3 left=sampleAt(previous,p-2.0*phase*f.xy);
    vec3 right=sampleAt(texture0,p+2.0*(1.0-phase)*f.xy);
    float residual=errorRGB(left,right);
    float trust=f.z*(1.0-smoothstep(0.025,0.16,residual-unchanged*0.25));
    // Fall back to a real endpoint at disocclusions. Do not double static HUD edges.
    vec3 fallback=phase<0.5 ? a : b;
    if(unchanged<0.06) fallback=mix(a,b,phase);
    finalColor=vec4(mix(fallback,mix(left,right,phase),trust),1.0);
}
)GLSL";

struct FrameGenerator
{
    Shader motion{}, synthesis{};
    RenderTexture2D flow{};
    Texture2D previous{};
    int rate = 50;
    int phase = 0;
    bool valid = false, pair = false, enabled = false, stats = false, sync = false;
    int width = 0, height = 0;
    float aspect = 0;
    unsigned char samples[16 * 12]{};
    double deadline = 0, lastSource = 0, intervalStart = 0;
    unsigned originals = 0, generated = 0, presented = 0, cuts = 0, changed = 0;
    uint64_t firstTick = 0;
    char fpsLabel[24] = "-- FPS", speedLabel[24] = "-- %";
    bool slow = false;

    void init()
    {
        const auto requested = [](const char *key) {
            const char *value = std::getenv(key);
            return value && std::strcmp(value, "1") == 0;
        };
        stats = requested("PS2X_HOST_STATS");
        sync = requested("PS2X_HOST_VSYNC");
        if (sync)
            SetWindowState(FLAG_VSYNC_HINT);
        const char *option = std::getenv("PS2X_HOST_TARGET_FPS");
        if (option)
        {
            for (int candidate : {50, 60, 75, 90, 100, 120, 144, 150, 165, 180, 200, 240, 250})
                if (std::to_string(candidate) == option)
                    rate = candidate;
        }
        if (rate > 50)
        {
            enabled = loadShaders();
            if (!enabled)
                rate = 50;
        }
        if (enabled || sync)
            SetTargetFPS(0);
        std::fprintf(stderr, "[display] target=%d vsync=%d stats=%d\n", rate, int(sync), int(stats));
    }

    bool loadShaders()
    {
        motion = LoadShaderFromMemory(nullptr, motionShader);
        synthesis = LoadShaderFromMemory(nullptr, interpolateShader);
        flow = LoadRenderTexture(320, 224);
        if (!flow.id || !motion.id || !synthesis.id || GetShaderLocation(motion, "previous") < 0 ||
            GetShaderLocation(synthesis, "flowMap") < 0)
        {
            std::fprintf(stderr, "[fg] shader initialization failed, using normal presentation\n");
            return false;
        }
        SetTextureFilter(flow.texture, TEXTURE_FILTER_BILINEAR);
        return true;
    }

    void reset()
    {
        valid = pair = false;
        phase = 0;
        deadline = 0;
        intervalStart = 0;
    }

    // One phase unit is 1/rate of a PAL field. A fractional remainder survives
    // each source change, so 144 outputs span 50 fields without rounding to 150.
    bool needsSource()
    {
        if (!enabled && !sync)
            return true;
        if (!deadline)
            deadline = GetTime();
        if (!enabled)
            return true;
        if (phase > 0 && phase <= rate)
            return false;
        phase = phase ? (phase - 1) % rate + 1 : 50;
        pair = false;
        return true;
    }

    // Only switch buffers if UploadFrame has actually received a new scanout.
    void prepare(Texture2D &current, const unsigned char *rgba, int w, int h, float imageAspect)
    {
        if (!enabled)
            return;
        const double now = GetTime();
        if (previous.width != current.width || previous.height != current.height)
        {
            if (previous.id)
                UnloadTexture(previous);
            Image blank = GenImageColor(current.width, current.height, BLANK);
            previous = blank.data ? LoadTextureFromImage(blank) : Texture2D{};
            UnloadImage(blank);
            if (!previous.id)
            {
                enabled = false;
                reset();
                rate = 50;
                if (!sync)
                    SetTargetFPS(50);
                return;
            }
            reset();
        }
        bool continuous = valid && w == width && h == height && aspect == imageAspect && now - lastSource < 0.05;
        int difference = 0;
        for (int y = 0; y < 12; ++y)
            for (int x = 0; x < 16; ++x)
            {
                const unsigned char *pixel = rgba + 4 * ((2 * y + 1) * h / 24 * w + (2 * x + 1) * w / 32);
                const int luminance = (pixel[0] + 2 * pixel[1] + pixel[2]) / 4;
                auto &old = samples[y * 16 + x];
                difference += std::abs(luminance - int(old));
                old = static_cast<unsigned char>(luminance);
            }
        if (continuous && difference > 16 * 12)
            ++changed;
        if (continuous && difference > 16 * 12 * 36)
        {
            continuous = false;
            ++cuts;
        }
        width = w;
        height = h;
        aspect = imageAspect;
        lastSource = now;
        if (continuous)
            std::swap(previous, current);
        pair = continuous;
        valid = true;
        ++originals;
    }

    void uniforms(Shader shader, const Texture2D &current) const
    {
        const Vector2 extent = {float(width) / current.width, float(height) / current.height};
        const Vector2 step = {extent.x / 640.0f, extent.y / 448.0f};
        SetShaderValue(shader, GetShaderLocation(shader, "extent"), &extent, SHADER_UNIFORM_VEC2);
        SetShaderValue(shader, GetShaderLocation(shader, "stepUV"), &step, SHADER_UNIFORM_VEC2);
        SetShaderValueTexture(shader, GetShaderLocation(shader, "previous"), previous);
    }

    void estimate(const Texture2D &current)
    {
        if (!pair)
            return;
        BeginTextureMode(flow);
        BeginShaderMode(motion);
        uniforms(motion, current);
        DrawTexturePro(current, {0, 0, float(width), float(height)},
                       {0, 0, float(flow.texture.width), float(flow.texture.height)}, {0, 0}, 0, WHITE);
        EndShaderMode();
        EndTextureMode();
    }

    void draw(const Texture2D &current, Rectangle src, Rectangle dst)
    {
        if (!enabled || !pair || phase >= rate)
        {
            DrawTexturePro(current, src, dst, {0, 0}, 0, WHITE);
            return;
        }
        const float fraction = float(phase) / rate;
        BeginShaderMode(synthesis);
        uniforms(synthesis, current);
        SetShaderValueTexture(synthesis, GetShaderLocation(synthesis, "flowMap"), flow.texture);
        SetShaderValue(synthesis, GetShaderLocation(synthesis, "phase"), &fraction, SHADER_UNIFORM_FLOAT);
        DrawTexturePro(current, src, dst, {0, 0}, 0, WHITE);
        EndShaderMode();
        ++generated;
    }

    void toggleStats()
    {
        stats = !stats;
        intervalStart = 0;
        std::fprintf(stderr, "[display] stats=%d\n", int(stats));
    }

    void overlay() const
    {
        if (!stats)
            return;
        const int font = GetScreenHeight() >= 900 ? 20 : 16;
        const int split = 30 + MeasureText("888 FPS", font);
        const int right = split + 10 + MeasureText("888.8 %", font);
        const Color accent = slow ? Color{255, 195, 106, 255} : Color{64, 224, 208, 255};
        DrawRectangle(10, 10, right + 2, font + 16, Color{9, 17, 30, 218});
        DrawRectangle(10, 10, 3, font + 16, accent);
        DrawRectangle(split, 18, 1, font, Color{74, 88, 110, 255});
        DrawText(fpsLabel, split - 9 - MeasureText(fpsLabel, font), 18, font, WHITE);
        DrawText(speedLabel, right - MeasureText(speedLabel, font), 18, font, accent);
    }

    void finish(uint64_t tick, bool paused)
    {
        if (!stats && !enabled && !sync)
            return;
        const double now = GetTime();
        if (!intervalStart || paused)
        {
            intervalStart = now;
            firstTick = tick;
            changed = originals = generated = presented = cuts = 0;
        }
        else
        {
            ++presented;
            const double elapsed = now - intervalStart;
            if (elapsed >= 1.0)
            {
                const double speed = 100.0 * double(tick - firstTick) / (50.0 * elapsed);
                slow = speed < 98.0;
                std::snprintf(fpsLabel, sizeof(fpsLabel), "%.0f FPS", presented / elapsed);
                std::snprintf(speedLabel, sizeof(speedLabel), "%.1f %%", speed);
                std::fprintf(stderr, "[display] fps=%.2f speed=%.2f uploads=%u changed=%u generated=%u cuts=%u\n",
                             presented / elapsed, speed, originals, changed, generated, cuts);
                intervalStart = now;
                firstTick = tick;
                changed = originals = generated = presented = cuts = 0;
            }
        }
        if (!enabled && !sync)
            return;

        // A blocking swap already spent some or all of the budget. Advance
        // past lost output slots instead of queuing stale intermediate frames.
        const double period = 1.0 / rate;
        if (!deadline || now - deadline > 0.1)
        {
            deadline = now;
            valid = pair = false;
            phase = rate;
        }
        int slots = 1;
        while (deadline + (slots + 0.5) * period <= now)
            ++slots;
        deadline += slots * period;
        if (enabled)
            phase += slots * 50;
        const double remaining = deadline - GetTime();
        if (remaining > 0.001)
            std::this_thread::sleep_for(std::chrono::duration<double>(remaining - 0.0006));
        while (GetTime() < deadline)
            std::this_thread::yield();
    }

    void close()
    {
        if (previous.id)
            UnloadTexture(previous);
        if (flow.id)
            UnloadRenderTexture(flow);
        if (motion.id)
            UnloadShader(motion);
        if (synthesis.id)
            UnloadShader(synthesis);
    }
};
}


static void UploadFrame(ae3::presentation::FrameGenerator &generator, Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight, float &outAspect,
                        const ae3::host::FrameAspectHistory *aspectHistory, ResearchFrameCheckpoints *checkpoints)
{
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    // Scanout is produced by the guest VBlank event. A UI refresh must not
    // read mutable display registers, flush, or inspect live VRAM.
    const uint64_t currentTick = rt->memory().gs().vsyncTick.load(std::memory_order_acquire);

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        using namespace gs_presentation_copy_result;
        if (statusFor(&rt->gs()) == Status::Unchanged && s_lastWidth && s_lastHeight)
        {
            outWidth = s_lastWidth;
            outHeight = s_lastHeight;
            return;
        }
        // A placeholder cannot be a source for the next interpolated pair.
        generator.valid = generator.pair = false;
        Image blank = GenImageColor(tex.width, tex.height, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        outAspect = HOST_DISPLAY_ASPECT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        return;
    }

    if (!validHostFrame(width, height, s_scratch.size()))
    {
        std::cerr << "Invalid host GS frame dimensions or RGBA byte count\n";
        rt->requestStop();
        return;
    }

    const auto provenance = checkpoints || aspectHistory ? gs_presentation_provenance::copiedFor(&rt->gs()) :
                                                           gs_presentation_provenance::Token{};
    auto aspect = ae3::host::FrameAspect::Standard;
    if (aspectHistory)
    {
        const uint64_t guestField = rt->memory().gs().vsyncTick.load(std::memory_order_acquire);
        aspect = aspectHistory->forCopiedFrame(provenance.valid ? provenance.requestTick : 0u, guestField);
        if (aspect == ae3::host::FrameAspect::Hold)
        {
            if (checkpoints)
                checkpoints->observe(provenance, currentTick, s_scratch,
                                     width, height, displayFbp, sourceFbp, usedPreferredDisplaySource);
            return;
        }
    }
    if (width > static_cast<uint32_t>(tex.width) || height > static_cast<uint32_t>(tex.height))
    {
        const int textureWidth = std::max(tex.width, static_cast<int>(width));
        const int textureHeight = std::max(tex.height, static_cast<int>(height));
        Image blank = GenImageColor(textureWidth, textureHeight, BLANK);
        const Texture2D resized = blank.data ? LoadTextureFromImage(blank) : Texture2D{};
        UnloadImage(blank);
        if (resized.id == 0)
        {
            std::cerr << "Could not allocate the host GS texture\n";
            rt->requestStop();
            return;
        }
        UnloadTexture(tex);
        tex = resized;
    }

    if (checkpoints)
        checkpoints->observe(provenance, currentTick, s_scratch,
                             width, height, displayFbp, sourceFbp, usedPreferredDisplaySource);

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    generator.prepare(tex, s_scratch.data(), width, height,
                      aspect == ae3::host::FrameAspect::Wide ? HOST_WIDE_ASPECT : HOST_DISPLAY_ASPECT);
    const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
    const size_t dstRowBytes = static_cast<size_t>(tex.width) * 4u;
    if (srcRowBytes == dstRowBytes && height == static_cast<uint32_t>(tex.height))
    {
        UpdateTexture(tex, s_scratch.data());
    }
    else
    {
        s_uploadBuffer.resize(dstRowBytes * static_cast<size_t>(tex.height));
        std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(s_uploadBuffer.data() + y * dstRowBytes, s_scratch.data() + y * srcRowBytes, srcRowBytes);
        UpdateTexture(tex, s_uploadBuffer.data());
    }
    outWidth = width;
    outHeight = height;
    outAspect = aspect == ae3::host::FrameAspect::Wide ? HOST_WIDE_ASPECT : HOST_DISPLAY_ASPECT;
}


namespace
{
struct Ae3TempoClockPoint
{
    uint64_t tick = 0;
    int64_t arrivalNs = 0;
    int64_t captureFinishedNs = 0;
};

void writeAe3TempoClock(const std::filesystem::path &root,
                        const std::array<Ae3TempoClockPoint, 3> &points)
{
    for (size_t index = 0; index < points.size(); ++index)
    {
        const auto &point = points[index];
        if (point.tick == 0 || point.arrivalNs <= 0 || point.captureFinishedNs < point.arrivalNs ||
            (index != 0 && (point.tick <= points[index - 1].tick ||
                           point.arrivalNs <= points[index - 1].captureFinishedNs)))
            throw std::runtime_error("Invalid monotonic tempo checkpoint times");
    }
    ae3::research::TempoSession::writeFile(root, "timing.json", [&](std::ostream &output)
    {
        output << R"({"schema":1,"feature":"research_tempo_clock_v1","clock":"steady_clock","unit":"nanoseconds","capture_io_excluded":true,"checkpoints":[)";
        for (size_t index = 0; index < points.size(); ++index)
        {
            if (index != 0) output << ',';
            const auto &point = points[index];
            output << R"({"tick":)" << point.tick << R"(,"arrival_ns":)" << point.arrivalNs
                   << R"(,"capture_finished_ns":)" << point.captureFinishedNs << '}';
        }
        output << R"(],"segments":[)";
        for (size_t index = 0; index + 1 < points.size(); ++index)
        {
            if (index != 0) output << ',';
            output << R"({"start_tick":)" << points[index].tick
                   << R"(,"end_tick":)" << points[index + 1].tick
                   << R"(,"fields":)" << points[index + 1].tick - points[index].tick
                   << R"(,"wall_ns":)" << points[index + 1].arrivalNs - points[index].captureFinishedNs << '}';
        }
        output << "]}\n";
    });
}
} // namespace

void PS2Runtime::configureResearchTempoSession()
{
    const ae3::research::TempoObserverEnvironment environment;
    m_researchTempoSession.reset();
    m_researchTempoSession = ae3::research::TempoSession::configure(
        std::getenv("PS2X_RESEARCH_TEMPO_SESSION"), std::getenv("PS2X_RESEARCH_TEMPO_T0"),
        std::getenv("PS2X_RESEARCH_TEMPO_PILOT_STEP"), std::getenv("PS2X_RESEARCH_TEMPO_STOP_AFTER_LAST"),
        ps2x::timing::kGuestPal50Hz, getIoPaths().hostRoot,
        std::getenv("PS2X_RESEARCH_TEMPO_LOOP_PLAYERS"),
        std::getenv("PS2X_RESEARCH_TEMPO_EXPECTED_AREA"),
        std::getenv("PS2X_RESEARCH_TEMPO_FIELD_TIMES"));
    if (m_researchTempoSession)
        std::fprintf(stderr, "[tempo-session] armed t0=%llu step=%llu pilot=%u stop_after_last=%u; scene validation pending\n",
            static_cast<unsigned long long>(m_researchTempoSession->t0),
            static_cast<unsigned long long>(m_researchTempoSession->step),
            m_researchTempoSession->pilot ? 1u : 0u, m_researchTempoSession->stopAfterLast ? 1u : 0u);
}

void PS2Runtime::observeResearchVBlank(uint64_t tick)
{
    if (s_frameAspectHistory)
    {
        // The same EE field boundary that requested the scanout still owns RAM.
        const uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t wide = 0u, refresh = 0u;
            std::memcpy(&wide, rdram + AE3_PAL_WIDE_OPTION_ADDRESS, sizeof(wide));
            std::memcpy(&refresh, rdram + AE3_PAL_DISPLAY_REFRESH_ADDRESS, sizeof(refresh));
            s_frameAspectHistory->observe(tick, wide, refresh);
        }
    }
    if (s_vblankFrameCheckpoints)
        s_vblankFrameCheckpoints->captureAtVBlank(m_gs, tick);
    if (!m_researchTempoSession)
        return;
    const ae3::research::TempoObserverEnvironment environment;
    auto &session = *m_researchTempoSession;
    try
    {
        if (session.finished || session.nextCheckpoint == session.targets.size())
            return;
        if (!m_eeScheduler || m_eeScheduler->isExecutingGuest() || m_eeScheduler->currentVSyncTick() != tick)
            throw std::logic_error("Tempo observation requires the matching quiescent EE VBlank");
        if (tick < session.t0)
            return;
        if (tick > session.targets.back())
            throw std::runtime_error("Tempo observation missed its required last guest tick");

        // Reuse the existing source-bound EU reader; never scan guest RAM or
        // infer a player from another slot. No floating-point arithmetic.
        const auto *rdram = m_memory.getRDRAM();
        const auto sample = readAe3PlayerSample(rdram);
        ae3::research::TempoPlayerRecord player{tick, {
            sample[PlayerKnown], sample[PlayerGuard], sample[PlayerArea0], sample[PlayerArea1], sample[PlayerDisabled47d],
            sample[PlayerX], sample[PlayerY], sample[PlayerZ], sample[PlayerW]}};
        if (rdram && session.expectedArea == ae3::research::TempoArea::NamedPilot)
            player.fullAreaMatches = std::memcmp(rdram + 0x647cb0u,
                                                session.pilotArea.c_str(), session.pilotArea.size() + 1u) == 0;
        session.appendPlayer(player);
        const uint64_t target = session.targets[session.nextCheckpoint];
        const bool atCheckpoint = tick == target;
        if (tick > target)
            throw std::runtime_error("Tempo observation missed a required checkpoint tick");
        if (!atCheckpoint && !session.fieldTimesEnabled)
            return;

        const auto readClockNs = []
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        };
        const auto arrivalNs = readClockNs();
        if (session.fieldTimesEnabled)
        {
            if (tick != session.t0)
            {
                if (arrivalNs <= session.fieldResumeNs)
                    throw std::runtime_error("Invalid monotonic per-field tempo clock times");
                session.fieldElapsedNs.push_back(arrivalNs - session.fieldResumeNs);
            }
            session.fieldResumeNs = arrivalNs;
        }
        if (!atCheckpoint)
            return;

        // The clock excludes the state files written at the three checkpoints.
        static thread_local std::array<Ae3TempoClockPoint, 3> clockPoints{};
        const size_t clockIndex = session.nextCheckpoint;
        if (clockIndex == 0) clockPoints = {};
        clockPoints[clockIndex] = {tick, arrivalNs, 0};
        const auto directory = session.root / ("tick_" + std::to_string(tick));
        ae3::research::TempoSession::requireAbsent(directory);
        if (!std::filesystem::create_directory(directory))
            throw std::runtime_error("Cannot create a fresh tempo checkpoint directory");
        ae3::research::TempoSession::Checkpoint checkpoint;
        checkpoint.tick = tick;
        checkpoint.player = player;
        const auto write = [&](const char *name, const std::function<void(std::ostream &)> &writer)
        {
            checkpoint.files.push_back(ae3::research::TempoSession::writeFile(directory, name, writer));
        };
        write("ee.obs", [&](std::ostream &output) { m_eeScheduler->writeResearchObservation(output); });
        write("iop.obs", [&](std::ostream &output) { m_iopSubsystem->writeResearchObservation(output); });
        write("vu0.obs", [&](std::ostream &output) { m_vu0.writeResearchObservation(output); });
        write("vu1.obs", [&](std::ostream &output) { m_vu1.writeResearchObservation(output); });
        write("runtime_vu.obs", [&](std::ostream &output)
        {
            ps2x::research::ObservationWriter writer(output);
            writer.value("schema", 1u);
            writer.scalar("tick", tick);
            writer.scalar("eeCycle", m_eeScheduler->currentCycle());
            writer.scalar("vu1Running", m_vu1Running);
            writer.scalar("vu1StopReason", m_vu1StopReason);
            writer.scalar("vu1ExecutionBudget", m_vu1ExecutionBudget);
            writer.scalar("vu1StartEeCycle", m_vu1StartEeCycle);
            writer.scalar("vu1StartVuCycle", m_vu1StartVuCycle);
            writer.scalar("vif1ResumeEeCycle.present", m_vif1ResumeEeCycle.has_value());
            if (m_vif1ResumeEeCycle)
                writer.scalar("vif1ResumeEeCycle.value", *m_vif1ResumeEeCycle);
        });
        const auto raw = [&](const char *name, const uint8_t *data, size_t size)
        {
            if (!data) throw std::runtime_error("Tempo checkpoint requested unavailable guest memory");
            write(name, [&](std::ostream &output) { output.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size)); });
        };
        raw("rdram.bin", m_memory.getRDRAM(), PS2_RAM_SIZE);
        raw("scratchpad.bin", m_memory.getScratchpad(), PS2_SCRATCHPAD_SIZE);
        raw("vu0_code.bin", m_memory.getVU0Code(), PS2_VU0_CODE_SIZE);
        raw("vu0_data.bin", m_memory.getVU0Data(), PS2_VU0_DATA_SIZE);
        raw("vu1_code.bin", m_memory.getVU1Code(), PS2_VU1_CODE_SIZE);
        raw("vu1_data.bin", m_memory.getVU1Data(), PS2_VU1_DATA_SIZE);
        session.checkpoints[session.nextCheckpoint++] = std::move(checkpoint);
        std::fprintf(stderr, "[tempo-session] copied tick=%llu checkpoint=%zu/3 files=11\n",
            static_cast<unsigned long long>(tick), session.nextCheckpoint);
        clockPoints[clockIndex].captureFinishedNs = readClockNs();
        if (session.fieldTimesEnabled)
            session.fieldResumeNs = clockPoints[clockIndex].captureFinishedNs;
        if (session.nextCheckpoint == session.targets.size())
            writeAe3TempoClock(session.root, clockPoints);
        if (session.nextCheckpoint == session.targets.size() && session.stopAfterLast)
        {
            requestStop(); // Explicit diagnostic stop only; no game-state edit.
            session.stopAfterLastIssued = true;
        }
    }
    catch (const std::exception &error)
    {
        session.failure = error.what();
        throw;
    }
    catch (...)
    {
        session.failure = "Unknown tempo observation failure";
        throw;
    }
}

void PS2Runtime::finishResearchTempoSession(bool runFailed)
{
    if (!m_researchTempoSession)
        return;
    const ae3::research::TempoObserverEnvironment environment;
    m_researchTempoSession->finish(runFailed);
}

bool PS2Runtime::researchTempoSessionCompleted() const noexcept
{
    return m_researchTempoSession && m_researchTempoSession->completed();
}

PS2Runtime::PS2Runtime()
{
    ae3_frame_cost_hooks::initializeFromEnvironment();
    m_iopHost = std::make_unique<PS2Sio2HostAdapter>(*this, m_padBackend, m_memory.gs().vsyncTick);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    ae3_ba568_direct::invalidateVu0Clean();
    try
    {
        requestStop();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    m_iopSubsystem->runEeCycles(eeCycles);
    if (ps2x::iop::research::hasDeferredFailure())
        requestStop();
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    const GsTransferBinding gsBinding{m_gs};
    m_gifArbiter.setProcessPacketFn(gsBinding);
    m_memory.setGifPacketCallback(gsBinding);
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1BusyCallback([this]() { const bool busy=vu1Busy();
        ps2xResearchVuBoundaryVif(&m_memory,0u,0u,busy?1u:0u); return busy; });
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                               { startVu1Microprogram(startPC, top, itop, false); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                               { startVu1Microprogram(0u, top, itop, true); });
    m_vu1Running = false;
    m_vu1StopReason = VU1Interpreter::StopReason::BudgetExhausted;
    m_vif1ResumeEeCycle.reset();
    resetIop();
    ae3_ba568_direct::invalidateVu0Clean();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

void PS2Runtime::setVu1ExecutionBudget(uint32_t cycles)
{
    if (cycles == 0u)
        throw std::invalid_argument("VU1 host execution budget must be positive");
    m_vu1ExecutionBudget = cycles;
}

#if defined(PS2X_RESEARCH_D1_VU_REGISTER_BOUNDARIES)
bool ps2xD1ReadVu1ControlShadow(const PS2Runtime &, uint32_t reg, uint32_t &value) noexcept;
void ps2xD1FenceBeforeVu1FbrstWrite(PS2Runtime &, R5900Context &);
#endif

uint32_t PS2Runtime::readVuFbrst() const noexcept
{
    // The EE owns the current VU0 latches and the admitted D1 job's VU1 latch.
    const uint32_t vu0 = (m_vu0.state().dBitEnabled ? 0x0004u : 0u) |
                         (m_vu0.state().tBitEnabled ? 0x0008u : 0u);
#if defined(PS2X_RESEARCH_D1_VU_REGISTER_BOUNDARIES)
    uint32_t vu1 = 0u;
    if (ps2xD1ReadVu1ControlShadow(*this, 28u, vu1))
        return vu0 | (vu1 & 0x0C00u);
#endif
    return vu0 | (m_vu1.state().dBitEnabled ? 0x0400u : 0u) |
                 (m_vu1.state().tBitEnabled ? 0x0800u : 0u);
}

void PS2Runtime::writeVuFbrst(R5900Context &context, uint32_t value)
{
    const bool resetVu0 = (value & 0x0002u) != 0u;
    const bool resetVu1 = (value & 0x0200u) != 0u;
    // ForceBreak and reset of in-flight pipelines/PATH1 need a separate owner
    // contract. Reject before touching latches, status, VIF or queued work.
    if ((value & 0x0101u) != 0u)
        throw ps2x::iop::research::UnimplementedService("VU FBRST ForceBreak requires an execution owner");
    if ((resetVu0 && (value & 0x000Cu) != 0u) ||
        (resetVu1 && (value & 0x0C00u) != 0u))
        throw ps2x::iop::research::UnimplementedService("VU FBRST reset with D/T enable has unresolved latch ordering");
    if (resetVu0 && (((context.vu0_vpu_stat | m_cpuContext.vu0_vpu_stat) & 1u) != 0u ||
                     m_vu0.hasPendingExecution()))
        throw ps2x::iop::research::UnimplementedService("VU0 FBRST reset while execution is in flight requires a reset owner");
#if defined(PS2X_RESEARCH_D1_VU_REGISTER_BOUNDARIES)
    // Every valid write replaces both VU1 D/T enables, including zero bits.
    ps2xD1FenceBeforeVu1FbrstWrite(*this, context);
#endif
    if (resetVu1 && (vu1Busy() || m_vu1.hasPendingExecution() || m_memory.m_vif1Processing))
        throw ps2x::iop::research::UnimplementedService("VU1 FBRST reset while execution is in flight requires a reset owner");

    const uint32_t settings = value & 0x0C0Cu;
    m_vu0.state().dBitEnabled = (settings & 0x0004u) != 0u;
    m_vu0.state().tBitEnabled = (settings & 0x0008u) != 0u;
    m_vu1.state().dBitEnabled = (settings & 0x0400u) != 0u;
    m_vu1.state().tBitEnabled = (settings & 0x0800u) != 0u;
    const uint32_t statusMask = (resetVu0 ? 0x00FFu : 0u) | (resetVu1 ? 0xFF00u : 0u);
    const auto updateContext = [&](R5900Context &target)
    {
        target.vu0_fbrst = settings;
        target.vu0_vpu_stat &= ~statusMask;
    };
    updateContext(context);
    updateContext(m_cpuContext);
    if (m_eeScheduler)
        if (R5900Context *active = m_eeScheduler->currentContext())
            updateContext(*active);
    if (resetVu0)
    {
        m_vu0.state().stoppedByD = false;
        m_vu0.state().stoppedByT = false;
        m_memory.vif0_regs.stat &= ~0x4u; // VEW only; no VIF/FIFO reset.
    }
    if (resetVu1)
    {
        m_vu1Running = false;
        m_vu1StopReason = VU1Interpreter::StopReason::BudgetExhausted;
        m_vu1.state().stoppedByD = false;
        m_vu1.state().stoppedByT = false;
        m_vif1ResumeEeCycle.reset();
        m_memory.vif1_regs.stat &= ~0x4u; // Existing DMA backlog/STR remains owned.
    }
}

bool PS2Runtime::vu1Busy() const noexcept
{
    // An unsupported default-policy stop must not release dependent VIF work.
    return m_vu1Running || m_vu1StopReason == VU1Interpreter::StopReason::ReservedInstruction ||
           m_vu1StopReason == VU1Interpreter::StopReason::InvalidCode;
}

bool PS2Runtime::hasPendingVu1Work() const noexcept
{
    if (!m_vu1Running || !m_eeScheduler)
        return false;
    const uint64_t now = m_eeScheduler->currentCycle();
    return now >= m_vu1StartEeCycle &&
           m_vu1.state().cycles - m_vu1StartVuCycle < now - m_vu1StartEeCycle;
}

void PS2Runtime::syncVu1Status(R5900Context &context) const
{
    if (d1_batch::prefixOutstanding())
    {
        context.vu0_vpu_stat &= ~0x0700u;
        return; // Do not inspect VU1 latches currently owned by the worker.
    }
    context.vu0_vpu_stat = (context.vu0_vpu_stat & ~0x0700u) |
                          (m_vu1Running ? 0x0100u : 0u) |
                          (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                          (m_vu1.state().stoppedByT ? 0x0400u : 0u);
}

void PS2Runtime::startVu1Microprogram(uint32_t startPC, uint32_t top, uint32_t itop, bool resume)
{
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::Vu1);
    if (vu1Busy())
        throw std::logic_error("VU1 guest start reached a busy execution owner");
    R5900Context *context = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
    if (!context)
        context = &m_cpuContext;
    const uint32_t fbrst = readVuFbrst();
    m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0u;
    m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0u;
    m_vu1StartEeCycle = m_vif1ResumeEeCycle.value_or(m_eeScheduler->currentCycle());
    m_vu1StartVuCycle = m_vu1.state().cycles;
    // B is an explicitly selected experiment: host-complete the VU program,
    // leaving EE/device time unchanged. A retains its zero-budget priming.
    const bool immediateB = ps2xVu1TimeModelBEnabled();
    const uint32_t startBudget = immediateB ? 1000000u : 0u;
    if (immediateB)
        m_vu1Running = true; // Preserve ownership if PATH1 callbacks re-enter.
    m_vu1StopReason = resume
                         ? m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                        m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                        m_gs, &m_memory, top, itop, startBudget)
                         : m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                         m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                         m_gs, &m_memory, startPC, top, itop, startBudget);
    if (immediateB && m_vu1StopReason != VU1Interpreter::StopReason::ProgramEnd)
        throw ps2x::iop::research::UnimplementedService(
            "time model B: VU1 did not complete at its start, reason=" +
            std::to_string(static_cast<unsigned>(m_vu1StopReason)));
    m_vu1Running = !immediateB;
    ps2xResearchVuBoundaryVif(&m_memory,1u,resume?0x17u:0x14u,1u);
    ps2xResearchG4Observe(&m_memory, immediateB ? (resume ? "vu_continue_immediate_b" : "vu_start_immediate_b")
                                    : (resume ? "vu_continue_primed" : "vu_start_primed"),
                         m_vu1.state().pc, (uint64_t(top) << 32u) | itop, m_vu1StartEeCycle,
                         context->pc, m_memory.getVU1Code(), PS2_VU1_CODE_SIZE);
    ps2xResearchG4Observe(&m_memory, "vu_data_at_priming", 0u, 0u, 0u, 0u,
                         m_memory.getVU1Data(), PS2_VU1_DATA_SIZE);
    syncVu1Status(m_cpuContext);
    syncVu1Status(*context);
}

void PS2Runtime::processPendingVu1()
{
    if (d1_batch::prefixOutstanding())
        return; // The admitted B prefix already completed logically on the EE.
    std::optional<uint64_t> completionCycle;
    if (hasPendingVu1Work())
    {
        ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::Vu1);
        const uint64_t elapsed = m_eeScheduler->currentCycle() - m_vu1StartEeCycle;
        const uint64_t executed = m_vu1.state().cycles - m_vu1StartVuCycle;
        const uint32_t budget = static_cast<uint32_t>(std::min<uint64_t>(elapsed - executed, m_vu1ExecutionBudget));
        const uint64_t researchVuBefore=m_vu1.state().cycles;
        ps2xResearchVuBoundaryRunBegin(this,budget);
        try
        {
            m_vu1StopReason = m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                          m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                          m_gs, &m_memory, m_vu1.state().top, m_vu1.state().itop, budget);
            ps2xResearchVuBoundaryRunEnd(this,researchVuBefore,m_vu1.state().cycles,
                static_cast<uint32_t>(m_vu1StopReason),researchVuStopFlags(m_vu1.state()));
        }
        catch (const ps2x::iop::research::UnimplementedService &)
        {
            m_vu1Running = false;
            m_vu1StopReason = VU1Interpreter::StopReason::ReservedInstruction;
            ps2xResearchVuBoundaryRunEnd(this,researchVuBefore,m_vu1.state().cycles,
                static_cast<uint32_t>(m_vu1StopReason),researchVuStopFlags(m_vu1.state()));
            syncVu1Status(m_cpuContext);
            if (auto *context = m_eeScheduler->currentContext())
                syncVu1Status(*context);
            throw;
        }
        if (m_vu1StopReason == VU1Interpreter::StopReason::ProgramEnd ||
            m_vu1StopReason == VU1Interpreter::StopReason::DebugHalt)
        {
            m_vu1Running = false;
            completionCycle = m_vu1StartEeCycle + m_vu1.state().cycles - m_vu1StartVuCycle;
        }
        else if (m_vu1StopReason != VU1Interpreter::StopReason::BudgetExhausted)
        {
            m_vu1Running = false;
            if (ps2x::iop::research::strictUnimplemented)
                throw ps2x::iop::research::UnimplementedService("VU1 execution stopped without completion");
        }
        syncVu1Status(m_cpuContext);
        if (auto *context = m_eeScheduler->currentContext())
            syncVu1Status(*context);
    }
    // A queued next start inherits the actual completion point on the same EE
    // timeline, even when host slicing catches up several steps at one checkpoint.
    m_vif1ResumeEeCycle = completionCycle;
    try
    {
        m_memory.resumeVif1();
    }
    catch (...)
    {
        m_vif1ResumeEeCycle.reset();
        throw;
    }
    m_vif1ResumeEeCycle.reset();
}

#if defined(_WIN32) && !defined(PLATFORM_VITA)
// Exact Windows SDK signatures, using the Win32 declarations already included
// by ThreadNaming.h. Avoid windows.h here because of raylib and guest macros.
extern "C" __declspec(dllimport) long WINAPI RegGetValueW(
    HANDLE key, const wchar_t *subKey, const wchar_t *name, unsigned long flags,
    unsigned long *type, void *data, unsigned long *size);
extern "C" __declspec(dllimport) HMODULE WINAPI LoadLibraryExW(
    const wchar_t *fileName, HANDLE file, unsigned long flags);
extern "C" __declspec(dllimport) int WINAPI FreeLibrary(HMODULE module);

static void applyWindowsTitleBarTheme() noexcept
{
    void *const window = GetWindowHandle();
    if (!window)
        return;

    // Win32 defines HKEY_CURRENT_USER as a sign-extended 0x80000001.
    const auto currentUser = reinterpret_cast<HANDLE>(static_cast<intptr_t>(-2147483647L));
    constexpr unsigned long regDwordOnly = 0x00000010u; // RRF_RT_REG_DWORD
    unsigned long lightTheme = 1u;
    unsigned long size = sizeof(lightTheme);
    if (::RegGetValueW(currentUser, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      L"AppsUseLightTheme", regDwordOnly, nullptr, &lightTheme, &size) != 0 ||
        size != sizeof(lightTheme) || lightTheme != 0u)
        return;

    constexpr unsigned long searchSystem32 = 0x00000800u; // LOAD_LIBRARY_SEARCH_SYSTEM32
    HMODULE dwm = ::LoadLibraryExW(L"dwmapi.dll", nullptr, searchSystem32);
    if (!dwm)
        return;
    using SetWindowAttribute = HRESULT(WINAPI *)(void *, unsigned long, const void *, unsigned long);
    const auto setWindowAttribute = reinterpret_cast<SetWindowAttribute>(::GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (setWindowAttribute)
    {
        constexpr unsigned long immersiveDarkMode = 20u;
        constexpr unsigned long legacyImmersiveDarkMode = 19u;
        const int enabled = 1; // Win32 BOOL
        if (setWindowAttribute(window, immersiveDarkMode, &enabled, sizeof(enabled)) < 0)
            setWindowAttribute(window, legacyImmersiveDarkMode, &enabled, sizeof(enabled));
    }
    ::FreeLibrary(dwm);
}
#endif

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        // initialize() requires the previous guest/UI owner to be stopped.
        // Drain/reset GS before PS2Memory can release its old backing store.
        m_gs.reset();
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        SetConfigFlags(FLAG_WINDOW_RESIZABLE
#if defined(PS2X_RESEARCH_HIDDEN_WINDOW) && PS2X_RESEARCH_HIDDEN_WINDOW
                       | FLAG_WINDOW_HIDDEN
#endif
        );
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        // Esc is the PS2 Circle key (ps2_pad.cpp); without this raylib closes the game on Esc.
        // The window close button still stops the runtime.
        SetExitKey(KEY_NULL);
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
        SetTargetFPS(ps2x::timing::kHostPresentationFps);
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

namespace
{
    std::string nativePathText(const std::filesystem::path &path)
    {
        const auto utf8 = path.u8string();
        return {reinterpret_cast<const char *>(utf8.data()), utf8.size()};
    }

    void configureNativeElfPaths(const std::filesystem::path &elfPath)
    {
        PS2Runtime::IoPaths paths = runtimeIoPaths();
        paths.elfPath = normalizeAbsolutePath(elfPath);
        if (!paths.elfPath.empty())
        {
            paths.elfDirectory = paths.elfPath.parent_path();
        }

        if (!paths.elfDirectory.empty())
        {
            paths.hostRoot = paths.elfDirectory;
            paths.cdRoot = paths.elfDirectory;
            paths.mcRoot = paths.elfDirectory / "mc0";
        }

        PS2Runtime::setIoPaths(paths);
    }
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    return loadElfPath(std::filesystem::path(elfPath));
}

bool PS2Runtime::loadElfPath(const std::filesystem::path &elfPath)
{
    configureNativeElfPaths(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << nativePathText(elfPath) << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << nativePathText(elfPath) << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << nativePathText(elfPath) << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = nativePathText(elfPath.filename());
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << nativePathText(elfPath) << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      module.name,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    // Pinned SCPH-70004 ExecPS2: DI clears EIE; ORI 0x13 and normal ERET clear EXL.
    // Entry differs from the later guest-EI steady status. Context reset stays unchanged.
    m_cpuContext.cop0_status = 0x70020c11u;

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
    gs_nocard_snapshot::configureHost(normalized.hostRoot);
    gs_pixel_witness::configureHost(normalized.hostRoot);
    // Actual mount observation; no synthetic VIF reset or device operation.
    ps2xResearchG4Observe(&runtimeIoPaths(), "trace_armed", 0u, 0u, 0u, 0u, nullptr, 0u);
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    configureNativeElfPaths(std::filesystem::path(elfPath));
}
namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

static PS2Runtime::RecompiledFunction resolveExactFunction(const PS2Runtime &runtime, uint32_t address)
{
#if PS2X_VERIFIED_COPIED_LOOKUP
    // The verified provider owns only exact entry/resume addresses in KSEG0.
    // Preserve its byte guard and priority at every possible copied entry.
    if (address >= 0x80000000u)
        if (auto function = copied_lookup::resolve(runtime, address)) return function;
#else
    (void)runtime;
#endif
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) ? g_ps2RecompiledFunctionTable[slot] : nullptr;
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    return resolveExactFunction(*this, address) != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);
    if (auto function = resolveExactFunction(*this, address))
        return function;

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
        if (ps2x::iop::research::strictUnimplemented)
        {
            std::ostringstream message;
            message << "Missing EE function target=0x" << std::hex << targetPc
                    << " source=0x" << sourcePc
                    << " kind=" << describeGuestBranchKind(kind)
                    << " op=" << (debugName ? debugName : "<unknown>");
            throw ps2x::iop::research::UnimplementedService(message.str());
        }
    }
}

namespace
{
    // These are live host call frames, never persistent context-address records.
    struct GuestDispatchCheckpointFrame;
    thread_local GuestDispatchCheckpointFrame *activeGuestDispatchFrame = nullptr;

    struct GuestDispatchCheckpointFrame
    {
        const PS2Runtime *runtime;
        const R5900Context *context;
        GuestDispatchCheckpointFrame *previous;
        bool yielded = false;

        GuestDispatchCheckpointFrame(const PS2Runtime *owner, const R5900Context *ctx) noexcept
            : runtime(owner), context(ctx), previous(activeGuestDispatchFrame)
        {
            activeGuestDispatchFrame = this;
        }

        ~GuestDispatchCheckpointFrame() noexcept
        {
            activeGuestDispatchFrame = previous;
        }

        GuestDispatchCheckpointFrame(const GuestDispatchCheckpointFrame &) = delete;
        GuestDispatchCheckpointFrame &operator=(const GuestDispatchCheckpointFrame &) = delete;
    };

    void markGuestDispatchCheckpointYield(const PS2Runtime *runtime, const R5900Context *context) noexcept
    {
        if (!context)
            return;
        for (auto *frame = activeGuestDispatchFrame; frame; frame = frame->previous)
            if (frame->runtime == runtime && frame->context == context)
                frame->yielded = true;
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    GuestDispatchCheckpointFrame checkpointFrame(this, ctx);
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // Only the table bounds and the slot address are invariant across
    // a checkpoint. Function replacement and missing targets stay observable.
    const RecompiledFunction *ordinarySlot = nullptr;
    uint32_t slot = 0u;
    if (isCall && targetPc < 0x80000000u && generatedFunctionTableSlot(targetPc, slot))
    {
        ordinarySlot = &g_ps2RecompiledFunctionTable[slot];
#if defined(_M_X64)
        _mm_prefetch(reinterpret_cast<const char *>(ordinarySlot), _MM_HINT_T0);
#endif
    }

    // Original startup JAL after its delay slot, before a possible safe-point yield.
    if (kind == GuestBranchKind::DirectCall && sourcePc == 0x10036cu &&
        targetPc == 0x1037e8u && fallthroughPc == 0x100374u &&
        !ctx->in_delay_slot && ctx->branch_pc == 0x10036cu && m_eeScheduler &&
        m_eeScheduler->isExecutingGuest())
    {
        GuestThread *thread = m_eeScheduler->currentThread();
        if (thread != nullptr && thread->invocations.empty() &&
            ctx == &thread->context && ctx == m_eeScheduler->currentContext())
        {
            const Ae3TitleSample sample =
                readAe3TitleSample(rdram == m_memory.getRDRAM() ? rdram : nullptr);
            const uint32_t entrySp = GPR_U32(ctx, 29);
            Ae3TitleDiagnostic &diagnostic = ae3TitleDiagnostic;
            diagnostic = {};
            diagnostic.runtime = this;
            diagnostic.context = ctx;
            diagnostic.rdram = rdram;
            diagnostic.boot = ae3TitleBootSerial.fetch_add(1u, std::memory_order_relaxed) + 1u;
            diagnostic.threadId = m_eeScheduler->currentThreadId();
            diagnostic.loopSp = entrySp >= 0x20u ? entrySp - 0x20u : 0u;
            // Read actual pre-main null/zero values; do not synthesize initial false.
            diagnostic.armed = sample.valid && sample.scene == 0u &&
                               sample.lifecycle == 0u && entrySp >= 0x20u;
            std::fprintf(stderr,
                         "[ae3-title-sample] phase=boot boot=%llu runtime=%p context=%p thread=%d "
                         "entry_sp=%08x loop_sp=%08x source=10036c target=1037e8 "
                         "value=%s eligible=%u lifecycle=%08x scene=%08x vtable=%08x init=%02x\n",
                         static_cast<unsigned long long>(diagnostic.boot),
                         static_cast<void *>(this), static_cast<void *>(ctx), diagnostic.threadId,
                         static_cast<unsigned>(entrySp), static_cast<unsigned>(diagnostic.loopSp),
                         sample.valid ? (sample.title ? "true" : "false") : "invalid",
                         static_cast<unsigned>(diagnostic.armed),
                         static_cast<unsigned>(sample.lifecycle), static_cast<unsigned>(sample.scene),
                         static_cast<unsigned>(sample.vtable), static_cast<unsigned>(sample.initialized));
        }
    }


    // Private diagnostic prepares only copied host metadata before a possible yield.
    std::optional<Ae3LabTicket> labTicket;
    const int labKind = isCall ? ae3LabTarget(sourcePc, targetPc, fallthroughPc) : -1;
    if (labKind >= 0 && ae3LabTraceEnabled() && m_eeScheduler &&
        m_eeScheduler->isExecutingGuest() && m_eeScheduler->currentContext() == ctx &&
        rdram == m_memory.getRDRAM())
    {
        const uint64_t labBoot = ae3TitleDiagnostic.runtime == this ? ae3TitleDiagnostic.boot : 0u;
        if (ae3LabCanPrepare(this, rdram, labBoot, labKind))
        {
            Ae3LabTicket t;
            t.kind = labKind; t.runtime = this; t.context = ctx; t.ram = rdram;
            t.boot = labBoot;
            t.thread = m_eeScheduler->currentThreadId(); t.tick = m_eeScheduler->currentVSyncTick();
            t.source = sourcePc; t.target = targetPc; t.next = fallthroughPc;
            t.sp = GPR_U32(ctx, 29); t.ra = GPR_U32(ctx, 31);
            for (unsigned i = 0u; i < 5u; ++i) t.args[i] = GPR_U32(ctx, 4u + i);
            std::memcpy(&t.f12, &ctx->f[12], sizeof(t.f12));
            t.eligible = ae3LabReadProvider(rdram,labKind,t.args[0],t.args[1],t.args[2],t.owner);
            if (t.eligible) labTicket = t;
        }
    }

    const bool traceLuaCall =
        isCall && ae3LuaOpenTraceEnabled() &&
        (targetPc == kAe3LuaOpen ||
         (targetPc == kAe3LuaRawRunProtected && sourcePc == kAe3LuaRawRunCallSite));
    const uint64_t luaSerial =
        traceLuaCall ? ae3LuaOpenSerial.fetch_add(1u, std::memory_order_relaxed) + 1u : 0u;
    const char *const luaCallName = targetPc == kAe3LuaOpen ? "lua_open" : "rawrunprotected";
    const uint32_t luaStateArg = traceLuaCall ? GPR_U32(ctx, 4) : 0u;

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        if (labTicket) ae3LabDeferred(*labTicket);
        if (traceLuaCall)
        {
            // The call resumes later through the central dispatcher; this hook
            // then sees neither entry nor return.
            std::fprintf(stderr,
                         "[ae3-lua-open] phase=deferred serial=%llu call=%s source=%08x "
                         "observed_entry=0 observed_return=0\n",
                         static_cast<unsigned long long>(luaSerial), luaCallName,
                         static_cast<unsigned>(sourcePc));
        }
        markGuestDispatchCheckpointYield(this, ctx);
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc) &&
            !ae3::research::tryWarmMissingEntry(*this, rdram, ctx, targetPc, sourcePc, kind, debugName))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    // One exact resolution serves both the presence check and the call target.
    RecompiledFunction targetFn = ordinarySlot ? *ordinarySlot : resolveExactFunction(*this, targetPc);
    if (targetFn == nullptr &&
            !ae3::research::tryWarmMissingEntry(*this, rdram, ctx, targetPc, sourcePc, kind, debugName))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    if (targetFn != nullptr)
        pushDispatchPc(targetPc); // lookupFunction's only side effect, in the same place
    else
        targetFn = lookupFunction(targetPc); // entry added by the warm path: unchanged lookup
    const uint32_t entryPc = ctx->pc;
    // EU research only, after the admission checkpoint: these records observe
    // an actual generated-body call, including returns that yield for an IRQ.
    const char *waitTrace = targetPc == 0x2846a0u ? std::getenv("PS2X_RESEARCH_WAIT_TRACE") : nullptr;
    const bool traceWait = waitTrace && std::strcmp(waitTrace, "1") == 0;
    if (traceWait)
        std::fprintf(stderr, "[ae3-wait-call] phase=enter thread=%d source=%08x target=%08x pc=%08x sp=%08x branch=%08x delay=%u\n",
                     m_eeScheduler->currentThreadId(), sourcePc, targetPc, ctx->pc,
                     GPR_U32(ctx, 29), ctx->branch_pc, static_cast<unsigned>(ctx->in_delay_slot));
    if (traceLuaCall)
    {
        std::fprintf(stderr,
                     "[ae3-lua-open] phase=entry serial=%llu call=%s source=%08x ra=%08x "
                     "sp=%08x a0=%08x a1=%08x thread=%d\n",
                     static_cast<unsigned long long>(luaSerial), luaCallName,
                     static_cast<unsigned>(sourcePc), static_cast<unsigned>(GPR_U32(ctx, 31)),
                     static_cast<unsigned>(GPR_U32(ctx, 29)), static_cast<unsigned>(luaStateArg),
                     static_cast<unsigned>(GPR_U32(ctx, 5)),
                     m_eeScheduler ? m_eeScheduler->currentThreadId() : -1);
    }
    const R5900Context *cullContext = ae3CullCaptureEnabled() ? ctx : nullptr;
    std::optional<Ae3LabTraceScope> labScope;
    if (labTicket)
        labScope.emplace(&*labTicket, cullContext);
    targetFn(rdram, ctx, this);
    if (labScope && labTicket->active)
    {
        // A yielded dispatcher may have replaced or destroyed the old context.
        const bool live = m_eeScheduler && m_eeScheduler->currentContext() == ctx;
        const bool stopped = isStopRequested();
        labScope->finish(live, stopped, live ? ctx->pc : 0u, live ? GPR_U32(ctx, 2) : 0u,
                        ae3BBoxEnabled() && live ? GPR_U32(ctx, 29) : 0u,
                        ae3CullCaptureEnabled() && live ? ctx : nullptr);
    }
    if (traceWait)
        std::fprintf(stderr, "[ae3-wait-call] phase=leave thread=%d source=%08x target=%08x pc=%08x sp=%08x branch=%08x delay=%u\n",
                     m_eeScheduler->currentThreadId(), sourcePc, targetPc, ctx->pc,
                     GPR_U32(ctx, 29), ctx->branch_pc, static_cast<unsigned>(ctx->in_delay_slot));

    if (traceLuaCall)
    {
        // Same completion rule as below: unchanged PC is normalized to the
        // fallthrough. Any other PC is a yield or transfer, never an init result.
        const bool stopped = isStopRequested() || ctx->pc == 0u;
        const bool returned = !stopped && !checkpointFrame.yielded &&
                              (ctx->pc == entryPc || ctx->pc == fallthroughPc);
        const uint32_t v0 = GPR_U32(ctx, 2);
        // Same RDRAM guard as the title sample; test buffers are never read.
        const uint8_t *const luaRdram = rdram == m_memory.getRDRAM() ? rdram : nullptr;
        if (!returned)
        {
            std::fprintf(stderr,
                         "[ae3-lua-open] phase=incomplete serial=%llu call=%s pc=%08x "
                         "stopped=%u init_claim=0\n",
                         static_cast<unsigned long long>(luaSerial), luaCallName,
                         static_cast<unsigned>(ctx->pc), static_cast<unsigned>(stopped));
        }
        else if (targetPc == kAe3LuaOpen)
        {
            reportAe3LuaState("lua_open_return", luaSerial, luaRdram, v0, 0u, false);
        }
        else
        {
            // status 0 = f_luaopen completed; the state words are reported anyway.
            reportAe3LuaState("rawrun_return", luaSerial, luaRdram, luaStateArg, v0, true);
        }
    }

    // An inner checkpoint may defer the same entry PC as this outer call.
    // Finish diagnostics above, but never treat that yield as a callee return.
    if (checkpointFrame.yielded)
        return false;

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::Vu0Micro);
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;
    Ae3BBoxMicroScope bboxScope(this, ctx, startPC);

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    const uint32_t fbrst = readVuFbrst();
    // Direct Form13 only without a bound bbox diagnostic, without the VU boundary observer and with an
    // empty VU0 scheduler (no pipeline, branch, E/D/T halt or pending end from an earlier start).
    if ((startPC == 0x88u || startPC == 0xcd0u) && ae3_ba568_direct::form13Enabled() && !bboxScope.binding &&
        !ps2xResearchVuBoundaryIsExecutor(this) &&
        (ae3_ba568_direct::vu0KnownClean(this) || !m_vu0.hasPendingExecution()) &&
        ae3_ba568_direct::tryForm13(startPC, vu0Code, ctx, fbrst))
        return;
    // execute() resets the scheduler after the complete context copy.
    ae3_ba568_direct::invalidateVu0Clean();
    m_vu0.resetForExecute();
    ctx->vu0_fbrst = fbrst;
    copyVu0ContextToState(ctx, m_vu0.state());
    if (bboxScope.binding)
        bboxScope.before(vu0Code,vu0Data,m_memory.getVU0CodeGeneration(),m_vu0.state());
    const auto vu0StopReason = m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
    if (bboxScope.binding) bboxScope.after(m_vu0.state(),ctx,vu0StopReason);
    if (ae3_ba568_direct::form13Enabled() && !m_vu0.hasPendingExecution())
        ae3_ba568_direct::markVu0Clean(this);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    // Native services run inside a guest call as well as from explicit native
    // clients. Never inspect a destroyed frame while unwinding a dispatcher transfer.
    struct ReturnedStatus
    {
        PS2Runtime &runtime;
        R5900Context *context;
        bool schedulerOwned;
        ~ReturnedStatus()
        {
            // Caller-owned native contexts live for the whole call. A scheduler
            // frame may have been erased or moved by a dispatcher transfer.
            if (!schedulerOwned || runtime.eeScheduler().currentContext() == context)
                runtime.cpu().cop0_status = context->cop0_status;
        }
    } returnedStatus{*this, ctx, eeScheduler().currentContext() == ctx};
    m_cpuContext.cop0_status = ctx->cop0_status;

    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    // Completion notifications do not establish IRQ priority. Raw D_STAT owns
    // pending status, including an older masked cause absent from this queue.
    m_memory.discardCompletedDmacCauses();
    const uint32_t dstat = m_memory.readIORegister(0x1000E010u);
    const uint32_t pending = dstat & 0xE3FFu & (((dstat >> 16u) & 0x63FFu) | 0x8000u);
    for (uint32_t cause = 16u; cause-- > 0u;)
    {
        if ((pending & (1u << cause)) != 0u)
        {
            ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
            break; // Reevaluate raw status/masks after the selected IRQ returns.
        }
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t entryHi = 0;
    uint32_t entryLo0 = 0;
    uint32_t entryLo1 = 0;
    uint32_t mask = 0;
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, entryHi, entryLo0, entryLo1, mask))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    ctx->cop0_entryhi = entryHi;
    ctx->cop0_entrylo0 = entryLo0;
    ctx->cop0_entrylo1 = entryLo1;
    ctx->cop0_pagemask = mask;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbWrite(index, ctx->cop0_entryhi, ctx->cop0_entrylo0,
                           ctx->cop0_entrylo1, ctx->cop0_pagemask))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    if (!m_memory.tlbWrite(random, ctx->cop0_entryhi, ctx->cop0_entrylo0,
                           ctx->cop0_entrylo1, ctx->cop0_pagemask))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

namespace
{
    [[noreturn]] void rethrowHardwareFailure(const ps2x::iop::research::UnimplementedService &error,
                                            const R5900Context *ctx,
                                            const GuestThread *thread)
    {
        std::ostringstream message;
        message << error.what();
        if (ctx)
        {
            // Read the same access argument as ee_pc/ra/a0, never cached state.
            message << " ee_pc=0x" << std::hex << ctx->pc
                    << " ra=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0))
                    << " a0=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0))
                    << " ee_sp=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0))
                    << " ee_s1_low64=0x" << static_cast<uint64_t>(_mm_extract_epi64(ctx->r[17], 0))
                    << " ee_branch_pc=0x" << ctx->branch_pc
                    << " ee_delay=" << std::dec << (ctx->in_delay_slot ? 1 : 0)
                    << " ee_context=access_argument ee_tid=";
            // A saved owner context is not the active invocation context.
            if (thread && thread->id > 0 && thread->status == EeThreadStatus::Running &&
                &thread->activeContext() == ctx)
                message << thread->id;
            else
                message << "unknown";
        }
        else
        {
            message << " ee_pc=unknown ra=unknown a0=unknown ee_sp=unknown"
                    << " ee_s1_low64=unknown ee_branch_pc=unknown ee_delay=unknown"
                    << " ee_context=unknown ee_tid=unknown";
        }
        throw ps2x::iop::research::UnimplementedService(message.str());
    }
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 8u, false, ctx ? ctx->pc : 0u);
        const auto researchValue=m_memory.read8(vaddr);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,8u,0u,static_cast<uint64_t>(researchValue),0u);
        return researchValue;
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 16u, false, ctx ? ctx->pc : 0u);
        const auto researchValue=m_memory.read16(vaddr);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,16u,0u,static_cast<uint64_t>(researchValue),0u);
        return researchValue;
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (useDirectScratchpad(this, vaddr, 3u))
    {
        uint32_t value;
        std::memcpy(&value, m_memory.getScratchpad() + ps2ScratchpadOffset(vaddr), sizeof(value));
        return value;
    }
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 32u, false, ctx ? ctx->pc : 0u);
        const auto researchValue=m_memory.read32(vaddr);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,32u,0u,static_cast<uint64_t>(researchValue),0u);
        return researchValue;
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 64u, false, ctx ? ctx->pc : 0u);
        const auto researchValue=m_memory.read64(vaddr);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,64u,0u,static_cast<uint64_t>(researchValue),0u);
        return researchValue;
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (useDirectScratchpad(this, vaddr, 15u))
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(
            m_memory.getScratchpad() + ps2ScratchpadOffset(vaddr)));
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 128u, false, ctx ? ctx->pc : 0u);
        const auto researchValue=m_memory.read128(vaddr);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,128u,0u,static_cast<uint64_t>(_mm_extract_epi64(researchValue,0)),static_cast<uint64_t>(_mm_extract_epi64(researchValue,1)));
        return researchValue;
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 8u, true, ctx ? ctx->pc : 0u);
        m_memory.write8(vaddr, value);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,8u,1u,static_cast<uint64_t>(value),0u);
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 16u, true, ctx ? ctx->pc : 0u);
        m_memory.write16(vaddr, value);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,16u,1u,static_cast<uint64_t>(value),0u);
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 32u, true, ctx ? ctx->pc : 0u);
        m_memory.write32(vaddr, value);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,32u,1u,static_cast<uint64_t>(value),0u);
        if ((vaddr & 0x1FFFFFFFu) == 0x12001000u && (value & 0x200u) != 0u)
        {
            // Reset GS frontend/backend state after the CSR register command.
            // Keep EE/IOP/VU, upstream GIF queues and backing VRAM independent.
            m_gs.reset();
        }
        drainCompletedDmacHandlers(rdram);
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 64u, true, ctx ? ctx->pc : 0u);
        m_memory.write64(vaddr, value);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,64u,1u,static_cast<uint64_t>(value),0u);
        if ((vaddr & 0x1FFFFFFFu) == 0x12001000u && (value & 0x200u) != 0u)
        {
            // Reset GS frontend/backend state after the CSR register command.
            // Keep EE/IOP/VU, upstream GIF queues and backing VRAM independent.
            m_gs.reset();
        }
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    if (useDirectScratchpad(this, vaddr, 15u))
    {
        _mm_storeu_si128(reinterpret_cast<__m128i *>(
            m_memory.getScratchpad() + ps2ScratchpadOffset(vaddr)), value);
        return;
    }
    try
    {
        const auto researchAccess=researchVuAccessCopy(this,m_eeScheduler.get(),m_memory,rdram,ctx);
        ps2x::research::validateHardwareRoute(m_memory, vaddr, 128u, true, ctx ? ctx->pc : 0u);
        m_memory.write128(vaddr, value);
        ps2xResearchEeVuMemoryAccess(this,researchAccess.tick,researchAccess.busy,researchAccess.pc,researchAccess.identity,vaddr,128u,1u,_parts[0],_parts[1]);
    }
    catch (const ps2x::iop::research::UnimplementedService &error)
    {
        rethrowHardwareFailure(error, ctx, m_eeScheduler ? m_eeScheduler->currentThread() : nullptr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    d1_batch::finishPrefix(d1_batch::Fence::GifDma);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    // Count the completed continuing AE3 loop before the checkpoint can yield.
    GuestThread *thread = m_eeScheduler->currentThread();
    R5900Context *ctx = thread ? &thread->activeContext() : nullptr;
    if (m_eeScheduler->isExecutingGuest() && thread != nullptr &&
        thread->invocations.empty() && ctx == &thread->context &&
        ctx->pc == 0x10384cu && ctx->branch_pc == 0x103968u &&
        !ctx->in_delay_slot)
    {
        const auto observeLoop = [this, ctx]() {
            const bool loopPlayerCapture = m_researchTempoSession && m_researchTempoSession->loopPlayersEnabled;
            if (loopPlayerCapture)
            {
                // Exact existing EU back edge, on the EE executor before a yield.
                // Bounds/type guards are shared with the existing VBlank tape.
                const auto sample = readAe3PlayerSample(m_memory.getRDRAM());
                const ae3::research::TempoPlayerRecord player{m_eeScheduler->currentVSyncTick(), {
                    sample[PlayerKnown], sample[PlayerGuard], sample[PlayerArea0], sample[PlayerArea1], sample[PlayerDisabled47d],
                    sample[PlayerX], sample[PlayerY], sample[PlayerZ], sample[PlayerW]}};
                m_researchTempoSession->appendLoopPlayer(player, m_eeScheduler->currentCycle());
            }
            else
                std::fprintf(stderr, "[ae3-loop-complete] thread=%d sp=%08x edge=103968->10384c\n",
                             m_eeScheduler->currentThreadId(),
                             static_cast<unsigned>(GPR_U32(ctx, 29)));
            ps2xResearchG4Observe(&m_memory, "trace_loop_completed",
                                 m_eeScheduler->currentThreadId(), GPR_U32(ctx, 29),
                                 0u, 0u, nullptr, 0u);

            Ae3TitleDiagnostic &diagnostic = ae3TitleDiagnostic;
            if (diagnostic.armed && !diagnostic.reported && diagnostic.runtime == this &&
                diagnostic.context == ctx && diagnostic.rdram == m_memory.getRDRAM() &&
                diagnostic.threadId == m_eeScheduler->currentThreadId() &&
                diagnostic.loopSp == GPR_U32(ctx, 29))
            {
                const Ae3TitleSample sample = readAe3TitleSample(diagnostic.rdram);
                if (!sample.valid || sample.title)
                {
                    if (!sample.valid)
                        diagnostic.armed = false; // Invalid is not false; disarm this boot.
                    else
                        diagnostic.reported = true;
                    std::fprintf(stderr,
                                 "[ae3-title-sample] phase=loop boot=%llu runtime=%p context=%p thread=%d "
                                 "sp=%08x edge=103968->10384c value=%s lifecycle=%08x "
                                 "scene=%08x vtable=%08x init=%02x\n",
                                 static_cast<unsigned long long>(diagnostic.boot),
                                 static_cast<void *>(this), static_cast<void *>(ctx), diagnostic.threadId,
                                 static_cast<unsigned>(GPR_U32(ctx, 29)),
                                 sample.valid ? "true" : "invalid",
                                 static_cast<unsigned>(sample.lifecycle), static_cast<unsigned>(sample.scene),
                                 static_cast<unsigned>(sample.vtable), static_cast<unsigned>(sample.initialized));
                }
            }
            if (ae3MenuTraceEnabled() && diagnostic.boot != 0u &&
                diagnostic.runtime == this && diagnostic.context == ctx &&
                diagnostic.rdram == m_memory.getRDRAM() &&
                diagnostic.threadId == m_eeScheduler->currentThreadId() &&
                diagnostic.loopSp == GPR_U32(ctx, 29))
            {
                observeAe3MenuChanges(diagnostic.rdram, this, ctx, diagnostic.boot,
                                     diagnostic.threadId, diagnostic.loopSp,
                                     m_eeScheduler->currentVSyncTick());
            }
            if (ae3AchievementsEnabled() && diagnostic.boot != 0u &&
                diagnostic.runtime == this && diagnostic.context == ctx &&
                diagnostic.rdram == m_memory.getRDRAM() &&
                diagnostic.threadId == m_eeScheduler->currentThreadId() &&
                diagnostic.loopSp == GPR_U32(ctx, 29))
            {
                const auto state = readAe3PlayerSample(diagnostic.rdram);
                const bool playable = state[PlayerKnown] != 0;
                // MenuKnown bit 6 requires the PAL GameTitle load dialog and a valid save owner.
                const bool loadMenu = !playable && (readAe3MenuSample(diagnostic.rdram)[MenuKnown] & 0x40u);
                ae3AchievementFrame(diagnostic.rdram, playable, loadMenu);
            }
            if (ae3PlayerTraceEnabled() && diagnostic.boot != 0u &&
                diagnostic.runtime == this && diagnostic.context == ctx &&
                diagnostic.rdram == m_memory.getRDRAM() &&
                diagnostic.threadId == m_eeScheduler->currentThreadId() &&
                diagnostic.loopSp == GPR_U32(ctx, 29))
            {
                observeAe3PlayerChanges(diagnostic.rdram, this, ctx, diagnostic.boot,
                                       diagnostic.threadId, diagnostic.loopSp,
                                       m_eeScheduler->currentVSyncTick());
            }
        };
        observeLoop();
    }
    const bool due = m_eeScheduler->checkpointDue(cycles);
    if (due)
        markGuestDispatchCheckpointYield(this, ctx);
    return due;
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
#if defined(_WIN32) && !defined(PLATFORM_VITA)
    // The launcher reveals the initially hidden raylib window before run().
    if (IsWindowReady() && !IsWindowState(FLAG_WINDOW_HIDDEN))
        applyWindowsTitleBarTheme();
#endif
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    ResearchFunctionFileTrace functionFileTrace(
        std::getenv("PS2X_RESEARCH_FUNCTION_TRACE"),
#if AGRESSIVE_LOGS
        &ps2_log::log_stream()
#else
        nullptr
#endif
    );
#endif

    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    ResearchFrameCheckpoints frameCheckpoints;
    const char *vblankCapture = std::getenv("PS2X_RESEARCH_FRAME_VBLANK");
    const bool captureAtVBlank = vblankCapture && std::strcmp(vblankCapture, "1") == 0
        && std::getenv("PS2X_RESEARCH_FRAME_TICKS");
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    frameCheckpoints.configure(std::getenv("PS2X_RESEARCH_FRAME_TICKS"), PS2Runtime::getIoPaths().hostRoot);
#endif

    std::atomic<bool> gameThreadFinished{false};
    std::exception_ptr gameThreadFailure;

    auto &padHost = static_cast<PS2Sio2HostAdapter &>(*m_iopHost);
#if !defined(PLATFORM_VITA)
    bool requireWindowFocus = !IsWindowState(FLAG_WINDOW_HIDDEN);
#endif
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
#if !defined(PLATFORM_VITA)
    // Keep the prior host policy for scripted research: a present
    // research input setting leaves the existing host input policy in place.
    requireWindowFocus = requireWindowFocus && !std::getenv("PS2X_RESEARCH_CROSS_WINDOW") &&
                         !std::getenv("PS2X_RESEARCH_PAD_MAILBOX") && !std::getenv("PS2X_RESEARCH_PAD_PLAN");
#endif
    padHost.configureResearchCrossWindow(
        std::getenv("PS2X_RESEARCH_CROSS_WINDOW"), ps2x::timing::kGuestPal50Hz);
    padHost.configureResearchPadMailbox(
        std::getenv("PS2X_RESEARCH_PAD_MAILBOX"), PS2Runtime::getIoPaths().hostRoot, ps2x::timing::kGuestPal50Hz);
    padHost.configureResearchGuestPadPlan(
        std::getenv("PS2X_RESEARCH_PAD_PLAN"), PS2Runtime::getIoPaths().hostRoot, ps2x::timing::kGuestPal50Hz);
    configureResearchTempoSession();
#endif

    ps2xResearchVuBoundaryConfigure(this);

    uint32_t elfCrc32 = 0u;
    const auto &elfPath = getIoPaths().elfPath;
    const bool followGuestAspect = ps2x::timing::kGuestPal50Hz && elfPath.filename() == "SCES_536.42" &&
                                 computeFileCrc32(elfPath, elfCrc32) && elfCrc32 == AE3_PAL_ELF_CRC32;
    ae3::host::FrameAspectHistory frameAspectHistory;
    ae3::presentation::FrameGenerator generator;
    ae3::host::FieldPause fieldPause;
    bool hostSettingsEnabled = false;
    bool settingsOpen = false;
#if defined(_WIN32)
    const char *settingsOption = std::getenv("PS2X_HOST_SETTINGS");
    hostSettingsEnabled = settingsOption && std::strcmp(settingsOption, "1") == 0 &&
                          requireWindowFocus && !captureAtVBlank && !std::getenv("PS2X_RESEARCH_TEMPO_SESSION");
    const char *launcherUiOption = std::getenv("PS2X_HOST_LAUNCHER_UI");
    const bool launcherUi = launcherUiOption && std::strcmp(launcherUiOption, "1") == 0;
    constexpr const char *launcherCommands[] = {
        "[ae3-ui] controls\n",
        "[ae3-ui] settings\n",
        "[ae3-ui] github\n",
    };
    if (launcherUi && hostSettingsEnabled && followGuestAspect)
        generator.init();
    const int settingsButtonCount = launcherUi ? 6 : 2;
    ae3::host::SettingsPadGate settingsPad;
    int settingsSelection = 0;
    Rectangle settingsButtons[6]{};
#endif
#if defined(_WIN32) && defined(AE3_HOST_GLFW_PAD_PROBE)
    // The live, focus-bound session always selects a mapped controller.
    // Scripted research input (requireWindowFocus false) keeps the legacy path.
    // PS2X_HOST_PAD_PROBE=1 only adds the focus/slot/selection log lines.
    std::optional<ae3::host::GlfwPadProbe> padProbe;
    const char *padProbeOption = std::getenv("PS2X_HOST_PAD_PROBE");
    int assignedPadSlot = -1;
    std::string assignedPadGuid;
    std::optional<ae3::host::InputBindings> inputBindings;
    const char *backgroundOption = std::getenv("PS2X_HOST_BACKGROUND_CONTROLLER");
    const bool backgroundController = hostSettingsEnabled && launcherUi &&
                                      backgroundOption && std::strcmp(backgroundOption, "1") == 0;
    const char *liveInputOption = std::getenv("PS2X_HOST_LIVE_INPUT_BINDINGS");
    const bool liveInputBindings = hostSettingsEnabled && launcherUi &&
                                   liveInputOption && std::strcmp(liveInputOption, "1") == 0;
    const auto liveInputFile = liveInputBindings ? getIoPaths().hostRoot / "launcher_input.bindings"
                                                 : std::filesystem::path{};
    std::chrono::steady_clock::time_point nextLiveInputRead;
    int liveInputResumePolls = 0;
    const auto refreshLiveInputBindings = [&]
    {
        try
        {
            // The longest canonical packet (44 signed/unsigned values) is 176 bytes.
            std::array<char, 256> wire;
            std::ifstream file(liveInputFile, std::ios::binary);
            if (!file)
                return;
            file.read(wire.data(), wire.size());
            const auto size = file.gcount();
            if (file.bad() || !file.eof() || size < 1 || wire[size - 1] != '\n')
                return;
            char *const contentEnd = wire.data() + size - 1;
            if (std::find(wire.data(), contentEnd, '\0') != contentEnd)
                return;
            *contentEnd = '\0';
            if (size == 1)
                inputBindings.reset();
            else
                inputBindings = ae3::host::InputBindings(wire.data());
        }
        catch (const std::exception &)
        {
            // An incomplete or invalid update leaves the last valid mapping in use.
        }
    };
    if (requireWindowFocus)
    {
        const char *slot = std::getenv("PS2X_HOST_CONTROLLER_SLOT");
        if (slot)
        {
            if (slot[0] < '1' || slot[0] > '0' + ae3::host::RaylibPadSlots || slot[1] != '\0')
                throw std::invalid_argument("PS2X_HOST_CONTROLLER_SLOT must be a single controller slot from 1 to 4");
            assignedPadSlot = slot[0] - '1';
        }
        if (const char *guid = std::getenv("PS2X_HOST_CONTROLLER_GUID"))
        {
            assignedPadGuid = guid;
            if (assignedPadSlot < 0 || assignedPadGuid.size() != 32 ||
                assignedPadGuid.find_first_not_of("0123456789abcdef") != std::string::npos)
                throw std::invalid_argument("Invalid fixed controller GUID");
        }
        if (const char *bindings = std::getenv("PS2X_HOST_INPUT_BINDINGS"))
            inputBindings.emplace(bindings);
        padProbe.emplace(padProbeOption && std::strcmp(padProbeOption, "1") == 0);
    }
#endif

    const auto publishHostPad = [&]
    {
#if defined(PLATFORM_VITA)
        padHost.publishHostInput();
#else
        const bool focused = !requireWindowFocus || IsWindowFocused();
        bool acceptLiveInput = focused;
#if defined(_WIN32) && defined(AE3_HOST_GLFW_PAD_PROBE)
        acceptLiveInput = focused || (backgroundController && padProbe.has_value());
#endif
#if defined(_WIN32)
        if (hostSettingsEnabled)
        {
            const bool menuKeyDown = IsKeyDown(KEY_ENTER) || IsKeyDown(KEY_UP) || IsKeyDown(KEY_DOWN);
            acceptLiveInput = settingsPad.allow(settingsOpen, IsKeyDown(KEY_ESCAPE), menuKeyDown) && acceptLiveInput;
        }
#endif
#if defined(_WIN32) && defined(AE3_HOST_GLFW_PAD_PROBE)
        if (padProbe)
        {
            // Borrowed strings only: GLFW keeps the GUID and raylib the name in
            // fixed per-slot arrays. raylib's ready flag is this frame's cached
            // presence (no device poll); each GLFW query polls presence once.
            const auto readGlfw = [&](int slot) -> ae3::host::GlfwPadView {
                if ((assignedPadSlot >= 0 && slot != assignedPadSlot) || !IsGamepadAvailable(slot))
                    return {};
                const char *guid = glfwGetJoystickGUID(slot);
                if (!guid || (!assignedPadGuid.empty() && assignedPadGuid != guid))
                    return {};
                const char *name = GetGamepadName(slot);
                return {true, glfwJoystickIsGamepad(slot) == GLFW_TRUE, name ? name : "", guid};
            };
            const auto isActive = [acceptLiveInput](int slot) {
                if (!acceptLiveInput)
                    return false;
                for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB; ++button)
                    if (IsGamepadButtonDown(slot, button))
                        return true;
                constexpr float stickThreshold = 0.65f;
                for (int axis = GAMEPAD_AXIS_LEFT_X; axis <= GAMEPAD_AXIS_RIGHT_Y; ++axis)
                {
                    const float value = GetGamepadAxisMovement(slot, axis);
                    if (value >= stickThreshold || value <= -stickThreshold)
                        return true;
                }
                return false;
            };
            const auto reportFocus = [](bool focused) {
                std::cerr << "[host-pad] focused=" << static_cast<int>(focused) << '\n';
            };
            // Log-only copy; runs on a slot or selection change, never per frame.
            const auto printable = [](std::string text) {
                for (char &character : text)
                    if (static_cast<unsigned char>(character) < 0x20u || character == '\x7f')
                        character = ' ';
                return text;
            };
            const auto reportPad = [&](int slot, const ae3::host::GlfwPadView &info) {
                std::cerr << "[host-pad] slot=" << slot << " present=" << static_cast<int>(info.present)
                          << " mapped=" << static_cast<int>(info.mapped) << " name=" << std::quoted(printable(info.name))
                          << " guid=" << std::quoted(info.guid) << '\n';
            };
            const auto reportSelection = [&](int slot, const ae3::host::GlfwPadView &info) {
                std::cerr << "[host-pad] selected=" << slot << " name=" << std::quoted(printable(info.name))
                          << " guid=" << std::quoted(info.guid) << '\n';
            };
            const int selected =
                padProbe->sample(focused, readGlfw, isActive, reportFocus, reportPad, reportSelection);
            // Never forward keyboard input from another application.
            std::optional<ae3::host::InputBindings> controllerOnly;
            if (!focused && acceptLiveInput)
            {
                controllerOnly = inputBindings.value_or(ae3::host::InputBindings{});
                controllerOnly->disableKeyboard();
            }
            const auto &activeBindings = controllerOnly ? controllerOnly : inputBindings;
            const ae3::host::ScopedProbeGamepad choose(selected, activeBindings ? &*activeBindings : nullptr);
            padHost.publishHostInput(acceptLiveInput);
            return;
        }
#endif
        padHost.publishHostInput(acceptLiveInput);
#endif
    };

    // Poll and sample on the window owner before any IOP device can ask.
    PollInputEvents();
    publishHostPad();

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        s_vblankFrameCheckpoints = captureAtVBlank ? &frameCheckpoints : nullptr;
        s_frameAspectHistory = followGuestAspect ? &frameAspectHistory : nullptr;
        ps2xResearchVuBoundaryExecutorBegin(this);
        try
        {
            const char* d1Trace = std::getenv("PS2X_RESEARCH_D1_OVERLAP_TRACE");
            const auto d1Window = d1_batch::parseWindow(std::getenv("PS2X_RESEARCH_D1_WINDOW"));
            std::optional<d1_batch::PrefixWorker> d1Worker;
            if (d1Window.end)
                d1Worker.emplace(m_memory, m_vu1, m_gs, d1Trace && std::strcmp(d1Trace, "1") == 0);
            const d1_batch::Hooks d1Hooks{
                *this, d1Worker ? &*d1Worker : nullptr, d1Window,
                [&](PS2Memory& memory, std::vector<uint8_t>& bytes, uint32_t size,
                    VIFRegisters& registers, bool finalDbf, uint64_t field)
                {
                    GuestThread* thread = m_eeScheduler->currentThread();
                    if (&memory != &m_memory || !ps2xVu1TimeModelBEnabled() || vu1Busy()
                        || !thread || !thread->invocations.empty())
                        return false;
                    const uint32_t fbrst = readVuFbrst();
                    if ((fbrst & 0x0c00u) != 0u)
                        return false;
                    R5900Context& context = thread->context;
                    const d1_batch::Owner::GuestStamp stamp{
                        m_vif1ResumeEeCycle.value_or(m_eeScheduler->currentCycle()), context.pc, fbrst};
                    d1Worker->offer(bytes, size, registers, finalDbf, stamp, field);
                    // Publish B's logical VPU state to both guest contexts now.
                    // The worker owns no context pointer, including at completion.
                    m_cpuContext.vu0_vpu_stat &= ~0x0700u;
                    context.vu0_vpu_stat &= ~0x0700u;
                    return true;
                },
                [&](d1_batch::Fence boundary)
                {
                    const auto completion = d1Worker->finish(boundary);
                    m_vu1StartEeCycle = completion.kick.eeCycle;
                    m_vu1StartVuCycle = completion.startVuCycle;
                    m_vu1StopReason = completion.reason;
                    m_vu1Running = false;
                }};
            const d1_batch::HookScope d1Binding(d1Hooks);
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_iopHost->startConfiguredColdIopBoot();
            ae3::host::executorFieldPause = hostSettingsEnabled ? &fieldPause : nullptr;
            m_eeScheduler->run();
            d1_batch::finishPrefix(d1_batch::Fence::Shutdown);
            ps2x::iop::research::rethrowDeferredFailure();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            if (ps2x::iop::research::strictUnimplemented)
                gameThreadFailure = std::current_exception();
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            if (ps2x::iop::research::strictUnimplemented)
                gameThreadFailure = std::current_exception();
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    uint32_t presentWidth = FB_WIDTH;
    uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
    float presentAspect = HOST_DISPLAY_ASPECT;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

            }
        });
        if (generator.needsSource())
        {
            UploadFrame(generator, frameTex, this, presentWidth, presentHeight, presentAspect,
                        followGuestAspect ? &frameAspectHistory : nullptr,
                        captureAtVBlank ? nullptr : &frameCheckpoints);
            generator.estimate(frameTex);
        }

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        const float dstWidth = std::min(screenWidth, screenHeight * presentAspect);
        const float dstHeight = dstWidth / presentAspect;
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        const Rectangle dstRect{
            (screenWidth - dstWidth) * 0.5f,
            (screenHeight - dstHeight) * 0.5f,
            dstWidth,
            dstHeight};
        generator.draw(frameTex, srcRect, dstRect);
        if (!settingsOpen)
            generator.overlay();
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
#if defined(_WIN32)
        if (settingsOpen)
        {
            DrawRectangle(0, 0, GetScreenWidth(), GetScreenHeight(), Color{0, 0, 0, 150});
            const float panelWidth = std::min(400.0f, std::max(80.0f, screenWidth - 24.0f));
            const float panelX = (screenWidth - panelWidth) * 0.5f;
            const float row = launcherUi
                ? std::clamp((screenHeight - 74.0f) / settingsButtonCount, 22.0f, 50.0f)
                : 50.0f;
            const float panelHeight = 70.0f + row * settingsButtonCount;
            const float panelY = std::max(0.0f, (screenHeight - panelHeight) * 0.5f);
            DrawRectangleRec(Rectangle{panelX, panelY, panelWidth, panelHeight}, Color{25, 30, 39, 255});
            DrawText("Einstellungen", static_cast<int>(panelX + 16.0f), static_cast<int>(panelY + 13.0f), 21, WHITE);
            const bool fullscreen = IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE);
            const char *labels[] = {"Fortsetzen", fullscreen ? "Anzeige: Vollbild (F11)" : "Anzeige: Fenster (F11)",
                                    "Steuerung", "Launcher-Einstellungen", "GitHub",
                                    generator.stats ? "FPS / Tempo: ON (F10)" : "FPS / Tempo: OFF (F10)"};
            for (int button = 0; button < settingsButtonCount; ++button)
            {
                settingsButtons[button] = {panelX + 16.0f, panelY + 53.0f + row * button, panelWidth - 32.0f, row - 8.0f};
                const Rectangle &bounds = settingsButtons[button];
                DrawRectangleRec(bounds, button == settingsSelection ? Color{64, 97, 140, 255} : Color{41, 52, 65, 255});
                const int textSize = std::max(11, std::min(18, static_cast<int>(bounds.height - 4.0f)));
                DrawText(labels[button], static_cast<int>(bounds.x + 10.0f),
                         static_cast<int>(bounds.y + (bounds.height - textSize) * 0.5f), textSize, WHITE);
            }
        }
#endif
        EndDrawing();
        // EndDrawing already polled Raylib input on this UI thread.
        const bool wasSettingsOpen = settingsOpen;
#if defined(_WIN32)
        if (IsWindowFocused() && !IsWindowState(FLAG_WINDOW_HIDDEN))
        {
            bool toggleDisplay = !hostSettingsEnabled && IsKeyPressed(KEY_F11);
            if (hostSettingsEnabled)
            {
                const auto activateSelection = [&]
                {
                    if (settingsSelection == 0)
                    {
                        settingsOpen = false;
                        settingsPad.holdUntilRelease();
                    }
                    else if (settingsSelection == 1)
                        toggleDisplay = !toggleDisplay;
                    else if (launcherUi && settingsSelection == 5)
                        generator.toggleStats();
                    else if (launcherUi)
                    {
                        std::fputs(launcherCommands[settingsSelection - 2], stdout);
                        std::fflush(stdout);
                    }
                };

                // Raylib queues each press, even when its release follows in this poll.
                for (int key = GetKeyPressed(); key != 0; key = GetKeyPressed())
                {
                    switch (key)
                    {
                    case KEY_ESCAPE:
                        settingsOpen = !settingsOpen;
                        if (!settingsOpen)
                            settingsPad.holdUntilRelease();
                        settingsSelection = 0;
                        break;
                    case KEY_UP:
                    case KEY_DOWN:
                        if (settingsOpen)
                        {
                            const int step = key == KEY_UP ? -1 : 1;
                            settingsSelection = (settingsSelection + settingsButtonCount + step) % settingsButtonCount;
                        }
                        break;
                    case KEY_ENTER:
                        if (settingsOpen)
                            activateSelection();
                        break;
                    case KEY_F10:
                    {
                        if (!launcherUi)
                            break;
                        bool gameOwnsKey = false;
#if defined(AE3_HOST_GLFW_PAD_PROBE)
                        if (inputBindings)
                        {
                            for (int binding = 0; binding < ae3::host::InputBindings::KeyboardCount; ++binding)
                            {
                                if (inputBindings->keyboard(binding) == KEY_F10)
                                {
                                    gameOwnsKey = true;
                                    break;
                                }
                            }
                        }
#endif
                        if (!gameOwnsKey)
                            generator.toggleStats();
                        break;
                    }
                    case KEY_F11:
                        toggleDisplay = !toggleDisplay;
                        break;
                    default:
                        break;
                    }
                }
                if (wasSettingsOpen && settingsOpen && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                {
                    for (int button = 0; button < settingsButtonCount; ++button)
                    {
                        if (CheckCollisionPointRec(GetMousePosition(), settingsButtons[button]))
                        {
                            settingsSelection = button;
                            activateSelection();
                            break;
                        }
                    }
                }
            }
            if (toggleDisplay)
                ToggleBorderlessWindowed();
        }
#endif
#if defined(_WIN32) && defined(AE3_HOST_GLFW_PAD_PROBE)
        if (liveInputBindings && (settingsOpen || wasSettingsOpen || liveInputResumePolls > 0))
        {
            const bool resumed = wasSettingsOpen && !settingsOpen;
            // Keep a brief grace period for the asynchronous launcher publisher
            // if the player resumes immediately after saving the new mapping.
            if (resumed)
                liveInputResumePolls = 3;
            const auto now = std::chrono::steady_clock::now();
            if (resumed || now >= nextLiveInputRead)
            {
                nextLiveInputRead = now + std::chrono::milliseconds(250);
                refreshLiveInputBindings();
                if (!settingsOpen && !resumed)
                    --liveInputResumePolls;
            }
        }
#endif
        publishHostPad();
        if (wasSettingsOpen != settingsOpen)
        {
            fieldPause.request(settingsOpen);
            generator.reset();
        }
        generator.finish(memory().gs().vsyncTick.load(std::memory_order_acquire), settingsOpen);

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    if (captureAtVBlank)
        frameCheckpoints.exportCaptured();

    std::exception_ptr presentationFailure;
    try { gs_terminal_presentation::retire(gs()); }
    catch (...) { presentationFailure = std::current_exception(); }

    std::exception_ptr padExportFailure;
    std::exception_ptr tempoFailure;
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    // Export pad consumption before publishing the final session marker. Keep
    // both errors available and continue through report/window cleanup.
    try { static_cast<PS2Sio2HostAdapter &>(*m_iopHost).exportResearchGuestPadSamples(PS2Runtime::getIoPaths().hostRoot); }
    catch (...) { padExportFailure = std::current_exception(); }
    try { finishResearchTempoSession(gameThreadFailure || presentationFailure || padExportFailure); }
    catch (...) { tempoFailure = std::current_exception(); }
#endif
    const auto reportExportFailure = [](const char *stage, const std::exception_ptr &failure)
    {
        if (!failure) return;
        try { std::rethrow_exception(failure); }
        catch (const std::exception &error) { std::fprintf(stderr, "[m0-export] %s: %s\n", stage, error.what()); }
        catch (...) { std::fprintf(stderr, "[m0-export] %s: unknown exception\n", stage); }
    };
    reportExportFailure("terminal GS presentation", presentationFailure);
    reportExportFailure("pad sample export", padExportFailure);
    reportExportFailure("tempo session finalization", tempoFailure);
    const bool diagnosticFailure = gameThreadFailure || presentationFailure || padExportFailure || tempoFailure;
    if (!presentationFailure)
        exportResearchFrame(*this, static_cast<bool>(gameThreadFailure));
    ae3_frame_cost_hooks::exportConfiguredAfterExecutorJoin(diagnosticFailure);
    ps2xResearchVuBoundaryFinish(this,diagnosticFailure?1u:0u);

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    generator.close();
    UnloadTexture(frameTex);
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
    // join() above publishes the worker's exception before this read. Let
    // main's existing fatal handler return failure instead of _Exit(0).
    if (gameThreadFailure)
        std::rethrow_exception(gameThreadFailure);
    if (presentationFailure)
        std::rethrow_exception(presentationFailure);
    if (padExportFailure)
        std::rethrow_exception(padExportFailure);
    if (tempoFailure)
        std::rethrow_exception(tempoFailure);
}

// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-FileCopyrightText: 2026 yaps2 Dev Team
// SPDX-License-Identifier: GPL-3.0-or-later
// EE COP1 numerical contract adapted from ARMSX2/ARMSX2
// 2d73c39f03e8ab515c36f4a9b0f91f0db79ca0e7, pcsx2/FPU.cpp.
// Arithmetic, Booth multiplier and SRT recurrence retain that source's rules.
// See primary/COPYING.GPLv3 and the pinned console tables in matrix.json.
// This fragment replaces only the old scalar-helper tail in ps2_runtime.cpp.
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>

#if defined(_MSC_VER)
#pragma float_control(precise, on, push)
#pragma fenv_access(on)
#endif

namespace ps2_ee_fpu
{
using u32 = uint32_t;
using s32 = int32_t;
using u64 = uint64_t;

template <typename To, typename From>
To bits(const From& value)
{
    static_assert(sizeof(To) == sizeof(From));
    To result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

// Local to this invocation. On x64 the double arithmetic below runs only in
// SSE2, so MXCSR is the only host state it depends on: round toward zero, all
// exceptions masked, sticky flags clear, FTZ/DAZ off (the state the former
// feholdexcept/fesetround/_mm_setcsr sequence produced). The caller's MXCSR
// (rounding, sticky flags, masks, FTZ/DAZ) is restored bit-exactly on every
// exit; x87 state and errno are never touched.
class FloatEnvironment
{
public:
    FloatEnvironment() : mxcsr(_mm_getcsr())
    {
        _mm_setcsr((mxcsr & ~0xFFFFu) | 0x7F80u);
    }
    ~FloatEnvironment()
    {
        _mm_setcsr(mxcsr);
    }
    FloatEnvironment(const FloatEnvironment&) = delete;
    FloatEnvironment& operator=(const FloatEnvironment&) = delete;
private:
    unsigned int mxcsr;
};

static double eeToDouble(u32 f)
{
	const u32 exp = (f >> 23) & 0xFF;
	u64 bits = static_cast<u64>(f & 0x80000000u) << 32;
	if (exp != 0)
	{
		bits |= (static_cast<u64>(exp) + (1023 - 127)) << 52;
		bits |= static_cast<u64>(f & 0x007FFFFFu) << 29;
	}
	double d;
	std::memcpy(&d, &bits, sizeof(d));
	return d;
}

static constexpr double kEeFpuMax = 0x1.fffffep+128;
static constexpr double kEeMinNormal = 0x1p-126;

static void raiseOrClearOU(u32& fcr31, double exact)
{
    fcr31 &= ~0x0000C000u;
    if (std::fabs(exact) > kEeFpuMax)
        fcr31 |= 0x00008010u;
    else if (exact != 0.0 && std::fabs(exact) < kEeMinNormal)
        fcr31 |= 0x00004008u;
}

// Chop the double's significand directly. No host-single conversion, no
// overflow to IEEE Inf, and no dependence on the caller's rounding mode.
static u32 eeRoundToSingle(double exact, bool addsub = false)
{
    const u64 raw = bits<u64>(exact);
    const u32 sign = static_cast<u32>(raw >> 32) & 0x80000000u;
    const double magnitude = std::fabs(exact);
    if (magnitude > kEeFpuMax)
        return sign | 0x7FFFFFFFu;
    const u32 mantissa = static_cast<u32>((raw >> 29) & 0x7FFFFFu);
    if (magnitude < kEeMinNormal)
        return sign | ((addsub && exact != 0.0) ? mantissa : 0u);
    const u32 exponent = static_cast<u32>((raw >> 52) & 0x7FFu) - (1023u - 127u);
    return sign | (exponent << 23) | mantissa;
}

static void fpuGuardMask(u32& a, u32& b)
{
	const s32 diff = (s32)((a >> 23) & 0xFF) - (s32)((b >> 23) & 0xFF);

	if (diff >= 25)
		b &= 0x80000000;
	else if (diff >= 2)
		b &= 0xffffffffu << (diff - 1);
	else if (diff <= -25)
		a &= 0x80000000;
	else if (diff <= -2)
		a &= 0xffffffffu << (-diff - 1);
}

static u32 eeGuardedAddSub(u32 a, u32 b, bool issub)
{
	fpuGuardMask(a, b);
	if (issub)
		b ^= 0x80000000;
	return eeRoundToSingle(eeToDouble(a) + eeToDouble(b), true);
}

struct EeSrtRemainder
{
	u32 sum, carry;
};

struct EeSrtDigitMask
{
	u32 plus, minus;
};

static inline u32 eeSrtDigitValue(EeSrtDigitMask d)
{
	return d.minus - d.plus;
}

static inline EeSrtRemainder eeSrtCarrySave(u32 a, u32 b, u32 c)
{
	const u32 u = a ^ b;
	const u32 h = (a & b) | (u & c);
	return {u ^ c, h << 1};
}

static inline EeSrtDigitMask eeSrtDigit(EeSrtRemainder r)
{
	constexpr u32 mask = (1u << 24) - 1u;
	const s32 estimate = (s32)(((r.sum & ~mask) + r.carry) | (r.sum & mask));
	return {(u32)0 - (u32)(estimate >= (1 << 23)),
			(u32)0 - (u32)(estimate < (s32)(~0u << 24))};
}

static inline EeSrtRemainder eeSrtSelect(EeSrtRemainder cur, EeSrtRemainder next, EeSrtDigitMask d)
{
	const u32 m = d.plus | d.minus;
	return {(cur.sum & ~m) | (next.sum & m), (cur.carry & ~m) | (next.carry & m)};
}

static inline u32 eeDivideCap(u32 mb, u32 lt)
{
	return lt ? ((mb > (3u << 22)) ? mb - (1u << 22) : (1u << 23)) : (1u << 22);
}

static u32 eeDivideSignificand(u32 sma, u32 smb)
{
	{
		const u32 lt = (sma < smb) ? 1u : 0u;
		const u64 num = (u64)sma << (23 + lt);
		const u32 T = (u32)(num / smb);
		const u32 rem = (u32)(num - (u64)T * smb);
		if ((smb - rem) > eeDivideCap(smb, lt))
		{

			return lt ? T : (T << 1);
		}
	}

	const u32 divisor = smb << 2;
	const u32 ndivisor = ~divisor;
	EeSrtRemainder rem = {sma << 2, 0};
	u32 quotient = 0;
	EeSrtDigitMask digit = {~0u, 0}; 

	for (int i = 0; i < 24; ++i)
	{
		quotient = (quotient << 1) + eeSrtDigitValue(digit);
		const u32 addend = (ndivisor & digit.plus) | (divisor & digit.minus);
		
		const EeSrtRemainder cur = {rem.sum, rem.carry - digit.plus};
		const EeSrtRemainder next = eeSrtCarrySave(cur.sum, cur.carry, addend);
		digit = eeSrtDigit(eeSrtSelect(cur, next, digit));
		rem.sum = next.sum << 1;
		rem.carry = next.carry << 1;
	}
	return (quotient << 1) + eeSrtDigitValue(digit);
}

static u32 eeDivide(u32 a, u32 b)
{
	const s32 ea = (s32)((a >> 23) & 0xFF);
	const s32 eb = (s32)((b >> 23) & 0xFF);
	const u32 sign = (a ^ b) & 0x80000000u;

	if (ea == 0)
		return sign; 

	u32 quotient = eeDivideSignificand(0x800000u | (a & 0x7FFFFFu), 0x800000u | (b & 0x7FFFFFu));
	s32 e = ea - eb + 126;
	if (quotient >= (1u << 24))
	{
		quotient >>= 1;
		++e;
	}

	if (e > 255)
		return sign | 0x7FFFFFFFu; 
	if (e < 1)
		return sign; 
	return sign | ((u32)e << 23) | (quotient & 0x7FFFFFu);
}

// floor(sqrt(x)), x < 2^48, using integers only. The donor's double
// seed is replaced so even the SRT shortcut cannot touch the host FP state.
static u32 eeISqrt48(u64 x)
{
    u64 result = 0;
    u64 step = u64{1} << 46;
    while (step != 0)
    {
        if (x >= result + step)
        {
            x -= result + step;
            result = (result >> 1) + step;
        }
        else
            result >>= 1;
        step >>= 2;
    }
    return static_cast<u32>(result);
}

static u32 eeSqrtSignificand(u32 m)
{
	{

		const u64 x = (u64)m << 22;
		const u32 root = eeISqrt48(x);
		if ((2ull * root + 1ull - (x - (u64)root * root)) > (1u << 23))
			return root;
	}

	EeSrtRemainder rem = {m, 0};
	u32 root = 0;
	EeSrtDigitMask digit = {~0u, 0}; 

	for (int i = 0; i < 24; ++i)
	{
		const u32 w = 1u << (24 - i);
		const u32 base_plus = root + w, base_minus = root - w;
		const u32 root_plus = base_plus + w, root_minus = base_minus - w;
		const u32 addend = (~base_plus & digit.plus) | (base_minus & digit.minus);
		const u32 any = digit.plus | digit.minus;
		root = (root_plus & digit.plus) | (root_minus & digit.minus) | (root & ~any);
		const EeSrtRemainder cur = {rem.sum, rem.carry - digit.plus};
		const EeSrtRemainder next = eeSrtCarrySave(cur.sum, cur.carry, addend);
		digit = eeSrtDigit(eeSrtSelect(cur, next, digit));
		rem.sum = next.sum << 1;
		rem.carry = next.carry << 1;
	}

	root += eeSrtDigitValue(digit) << 1;
	return (root >> 2) & 0xFFFFFFu;
}

static u32 eeSqrtBits(u32 t)
{
	const u32 E = (t >> 23) & 0xFFu;
	if (E == 0)
		return 0; 

	const u32 m = (0x800000u | (t & 0x7FFFFFu)) << ((E & 1u) ? 1 : 2);
	return (((E + 127u) >> 1) << 23) | (eeSqrtSignificand(m) & 0x7FFFFFu);
}

static u32 eeBoothWindow(u32 b, u32 bit)
{
	return (bit ? b >> (bit * 2 - 1) : b << 1) & 7;
}

static u32 eeBoothPartial(u32 a, u32 b, u32 bit)
{
	const u32 window = eeBoothWindow(b, bit);
	a <<= bit * 2;
	a += (window == 3 || window == 4) ? a : 0;
	if (window >= 4 && window <= 6)
		a ^= 0u - (1u << (bit * 2));
	return (window >= 1 && window <= 6) ? a : 0;
}

static u32 eeBoothCorrection(u32 b, u32 bit)
{
	const u32 window = eeBoothWindow(b, bit);
	return (window >= 4 && window <= 6) ? (1u << (bit * 2)) : 0;
}

static u32 eeCarrySaveAdd(u32 a, u32 b, u32 c, u32& carry)
{
	const u32 u = a ^ b;
	carry = ((u & c) | (a & b)) << 1;
	return u ^ c;
}

static u64 eeMulArray(u32 a, u32 b)
{
	const u64 full = static_cast<u64>(a) * static_cast<u64>(b);

	const u32 p0 = eeBoothPartial(a, b, 0);
	const u32 p1 = eeBoothPartial(a, b, 1);
	const u32 p2 = eeBoothPartial(a, b, 2);
	const u32 p3 = eeBoothPartial(a, b, 3);
	const u32 p4 = eeBoothPartial(a, b, 4);
	const u32 p5 = eeBoothPartial(a, b, 5);
	const u32 p6 = eeBoothPartial(a, b, 6);
	const u32 p7 = eeBoothPartial(a, b, 7);

	u32 carry0, carry1, carry2, carry3, carry4, carry5;
	const u32 sum0 = eeCarrySaveAdd(p1, p2, p3, carry0);
	const u32 sum1 = eeCarrySaveAdd(p4 & ~0x7ffu, p5 & ~0xfffu, p6, carry1);

	const u32 hi1 = carry1 | eeBoothCorrection(b, 6) | (p5 & 0x800);
	const u32 row7 = p7 | ((p5 & 0x400) + eeBoothCorrection(b, 5));

	const u32 sum2 = eeCarrySaveAdd(p0, sum0, carry0, carry2);
	const u32 sum3 = eeCarrySaveAdd(row7, sum1, hi1, carry3);
	const u32 sum4 = eeCarrySaveAdd(carry2, sum3, carry3, carry4);
	const u32 sum5 = eeCarrySaveAdd(sum2, sum4, carry4, carry5);

	const u32 lo = sum5 & ~0x7fffu;
	const u32 hi = (carry5 + eeBoothCorrection(b, 7)) & ~0x7fffu;
	return full - (((lo + hi) ^ full) & 0x8000);
}

static bool eeMulOneUlpLow(u32 fs, u32 ft)
{
	if ((fs & 0x7F800000) == 0 || (ft & 0x7F800000) == 0)
		return false; 

	const u32 a = 0x800000u | (fs & 0x7FFFFF);
	const u32 b = 0x800000u | (ft & 0x7FFFFF);
	const u64 prod = static_cast<u64>(a) * static_cast<u64>(b); 
	const int k = (prod >> 47) ? 24 : 23;
	if ((prod & ((1ull << k) - 1u)) >= 0x8000u)
		return false; 

	return (prod >> k) != (eeMulArray(a, b) >> k);
}

// MUL.S and MULA.S do not consume the unrounded product. A normal EE
// significand has 24 bits, so its exact product occupies at most 48 bits.
// Keep the original Booth correction and the sticky bits of FCR31.
static u32 eeMulSingle(u32 fs, u32 ft, u32& fcr31)
{
    const u32 sign = (fs ^ ft) & 0x80000000u;
    const u32 es = (fs >> 23) & 255u;
    const u32 et = (ft >> 23) & 255u;
    fcr31 &= ~0x0000C000u;
    if (es == 0u || et == 0u)
        return sign;

    const u32 a = 0x800000u | (fs & 0x7FFFFFu);
    const u32 b = 0x800000u | (ft & 0x7FFFFFu);
    const u64 product = static_cast<u64>(a) * b;
    const u32 high = static_cast<u32>(product >> 47);
    const u32 shift = 23u + high;
    const s32 exponent = static_cast<s32>(es + et + high) - 127;
    if (exponent <= 0)
    {
        fcr31 |= 0x00004008u;
        return sign;
    }
    // Compare before chopping, including the fractional tail at E255.
    if (exponent > 255 || (exponent == 255 && product > (0xFFFFFFull << shift)))
    {
        fcr31 |= 0x00008010u;
        return sign | 0x7FFFFFFFu;
    }
    const u32 magnitude = (static_cast<u32>(exponent) << 23) |
                          (static_cast<u32>(product >> shift) & 0x7FFFFFu);
    const u32 word = sign | magnitude;
    if (magnitude == 0x00800000u || (product & ((1ull << shift) - 1u)) >= 0x8000u)
        return word;
    return (product >> shift) != (eeMulArray(a, b) >> shift) ? word - 1u : word;
}

// ADD(S)/SUB(S) and their accumulator forms. The reference keeps one
// guard bit after alignment. Flags use the unmasked sum instead.
static u32 eeAddSingle(u32 a, u32 b, u32& fcr31)
{
    constexpr u32 signBit = 0x80000000u;
    constexpr u32 fraction = 0x7FFFFFu;
    fcr31 &= ~0x0000C000u;
    const bool reverse = (a & ~signBit) < (b & ~signBit);
    const u32 larger = reverse ? b : a;
    const u32 smaller = reverse ? a : b;
    const u32 hi = (larger >> 23) & 255u;
    const u32 lo = (smaller >> 23) & 255u;
    if (lo == 0u)
        return hi == 0u ? a & b & signBit : larger;

    const u32 distance = hi - lo;
    const u32 lhs = (larger & fraction) | 0x800000u;
    const u32 rhs = (smaller & fraction) | 0x800000u;
    const u32 aligned = (rhs << 1) >> (distance < 25u ? distance : 25u);
    const bool subtract = ((a ^ b) & signBit) != 0u;
    const u32 magnitude = (lhs << 1) + (subtract ? 0u - aligned : aligned);
    if (magnitude == 0u)
        return 0u;

    // At E255 an addition can exceed the maximum before clipping even
    // if the aligned operand vanished. At d >= 53 it is smaller than
    // one binary64 step at the maximum and truncates away under RZ.
    if (hi == 255u && !subtract && distance <= 52u)
    {
        const u32 room = 0xFFFFFFu - lhs;
        if (distance < 24u ? ((rhs - 1u) >> distance) >= room : room == 0u)
        {
            fcr31 |= 0x00008010u;
            return (larger & signBit) | 0x7FFFFFFFu;
        }
    }

    const int zeros = std::countl_zero(magnitude);
    const int exponent = static_cast<int>(hi) + 7 - zeros;
    // An underflow requires cancellation at distance zero or one, where
    // alignment is exact. Keep the normalized fraction on underflow.
    if (exponent <= 0)
        fcr31 |= 0x00004008u;
    const u32 bits = ((magnitude << zeros) >> 8) & fraction;
    return (larger & signBit) | (exponent > 0 ? static_cast<u32>(exponent) << 23 : 0u) | bits;
}

static u32 eeMulRound(u32 fs, u32 ft, double exact)
{
	const u32 w = eeRoundToSingle(exact);

	if (std::fabs(exact) > kEeFpuMax) 
		return w;
	if ((w & 0x7F800000) == 0) 
		return w;
	if ((w & 0x7FFFFFFF) == 0x00800000) 
		return w;

	return eeMulOneUlpLow(fs, ft) ? w - 1u : w;
}

static u32 cvtWord(u32 raw)
{
    const u32 exponent = (raw >> 23) & 0xFFu;
    if (exponent < 127u)
        return 0u;
    if (exponent >= 158u)
        return (raw & 0x80000000u) ? 0x80000000u : 0x7FFFFFFFu;
    const u32 shift = exponent - 127u;
    const u32 mantissa = 0x800000u | (raw & 0x7FFFFFu);
    const u32 magnitude = shift <= 23u ? mantissa >> (23u - shift) : mantissa << (shift - 23u);
    return (raw & 0x80000000u) ? 0u - magnitude : magnitude;
}

static u32 minMax(u32 a, u32 b, bool minimum)
{
    const s32 sa = bits<s32>(a), sb = bits<s32>(b);
    const bool bothNegative = sa < 0 && sb < 0;
    return (minimum != bothNegative) ? (sa < sb ? a : b) : (sa > sb ? a : b);
}
}

// Keep the six established exports usable by old generated bodies/modules.
// The new dispatcher does not evaluate any arithmetic in host float.
float Ps2EeDivS(float a, float b)
{
    using namespace ps2_ee_fpu;
    const u32 fs = bits<u32>(a), ft = bits<u32>(b);
    return bits<float>((ft & 0x7F800000u) == 0u
        ? ((fs ^ ft) & 0x80000000u) | 0x7FFFFFFFu : eeDivide(fs, ft));
}

float Ps2EeSqrtS(float a)
{
    return ps2_ee_fpu::bits<float>(ps2_ee_fpu::eeSqrtBits(ps2_ee_fpu::bits<uint32_t>(a)));
}

float Ps2EeRsqrtS(float a, float b)
{
    using namespace ps2_ee_fpu;
    const u32 fs = bits<u32>(a), ft = bits<u32>(b);
    return bits<float>((ft & 0x7F800000u) == 0u
        ? (fs & 0x80000000u) | 0x7FFFFFFFu : eeDivide(fs, eeSqrtBits(ft)));
}

uint32_t Ps2EeDivFcr31(uint32_t previous, uint32_t fs, uint32_t ft)
{
    uint32_t result = previous & ~0x00030000u; // Current I/D only.
    if ((ft & 0x7F800000u) == 0u)
        result |= (fs & 0x7F800000u) == 0u ? 0x00020040u : 0x00010020u;
    return result;
}

uint32_t Ps2EeSqrtFcr31(uint32_t previous, uint32_t ft)
{
    return (previous & ~0x00030000u) | ((ft & 0x80000000u) ? 0x00020040u : 0u);
}

uint32_t Ps2EeRsqrtFcr31(uint32_t previous, uint32_t fs, uint32_t ft)
{
    uint32_t result = Ps2EeSqrtFcr31(previous, ft);
    // Do not call Ps2EeDivFcr31 here: its cause clear would erase the I raised
    // by the negative-radicand half of this SINGLE instruction.
    if ((ft & 0x7F800000u) == 0u)
        result |= (fs & 0x7F800000u) == 0u ? 0x00020040u : 0x00010020u;
    return result;
}

// Dedicated EE COP1.S/CVT.S.W adapter, with the literal original word
// supplied by the generator. All source bits are captured before any write.
void Ps2EeFpuOp(R5900Context* ctx, uint32_t instruction)
{
    using namespace ps2_ee_fpu;
    const u32 format = (instruction >> 21) & 31u;
    const u32 function = instruction & 63u;
    const u32 fd = (instruction >> 6) & 31u;
    const u32 fs = (instruction >> 11) & 31u;
    const u32 ft = (instruction >> 16) & 31u;
    if ((instruction >> 26) != 0x11u || (format != 16u && format != 20u))
        throw std::runtime_error("Ps2EeFpuOp: unsupported COP1 format");

    const u32 a = bits<u32>(ctx->f[fs]);
    const u32 b = bits<u32>(ctx->f[ft]);
    const u32 acc = bits<u32>(ctx->f_acc);
    u32 result = 0;
    bool accumulator = false;
    // eeToDouble flushes exponent-zero inputs to zero and expands every other
    // exponent (including 255) to a finite, normal host double. COP1 comparisons
    // therefore use neither host rounding nor denormal/exception handling.
    const bool usesHostArithmetic = format == 20u || (function == 3u || function == 4u) ||
                                    (function >= 0x16u && function <= 0x1Fu && (function < 0x18u || function > 0x1Au));
    std::optional<FloatEnvironment> environment;
    if (usesHostArithmetic)
        environment.emplace();
    if (format == 20u)
    {
        if (function != 0x20u)
            throw std::runtime_error("Ps2EeFpuOp: unsupported COP1.W function");
        result = eeRoundToSingle(static_cast<double>(bits<s32>(a)));
    }
    else
    {
        switch (function)
        {
        case 0x00u: case 0x01u: case 0x18u: case 0x19u:
        {
            const bool subtract = (function & 1u) != 0u;
            result = eeAddSingle(a, subtract ? b ^ 0x80000000u : b, ctx->fcr31);
            accumulator = (function & 0x18u) == 0x18u;
            break;
        }
        case 0x02u: case 0x1Au:
        {
            result = eeMulSingle(a, b, ctx->fcr31);
            accumulator = function == 0x1Au;
            break;
        }
        case 0x1Cu: case 0x1Du: case 0x1Eu: case 0x1Fu:
        {
            const bool subtract = (function & 1u) != 0u;
            const double product = eeToDouble(a) * eeToDouble(b);
            const u32 rounded = eeMulRound(a, b, product) ^ (subtract ? 0x80000000u : 0u);
            raiseOrClearOU(ctx->fcr31, product);
            if (std::fabs(product) > kEeFpuMax)
                result = rounded;
            else
            {
                result = eeGuardedAddSub(acc, rounded, false);
                const double flushed = std::fabs(product) < kEeMinNormal ? std::copysign(0.0, product) : product;
                raiseOrClearOU(ctx->fcr31, subtract ? eeToDouble(acc) - flushed : eeToDouble(acc) + flushed);
            }
            accumulator = (function & 2u) != 0u;
            break;
        }
        case 0x03u:
            ctx->fcr31 = Ps2EeDivFcr31(ctx->fcr31, a, b);
            result = (b & 0x7F800000u) == 0u ? ((a ^ b) & 0x80000000u) | 0x7FFFFFFFu : eeDivide(a, b);
            break;
        case 0x04u:
            ctx->fcr31 = Ps2EeSqrtFcr31(ctx->fcr31, b);
            result = eeSqrtBits(b);
            break;
        case 0x16u:
            ctx->fcr31 = Ps2EeRsqrtFcr31(ctx->fcr31, a, b);
            result = (b & 0x7F800000u) == 0u ? (a & 0x80000000u) | 0x7FFFFFFFu : eeDivide(a, eeSqrtBits(b));
            break;
        case 0x05u: case 0x07u:
            result = function == 0x05u ? a & 0x7FFFFFFFu : a ^ 0x80000000u;
            ctx->fcr31 &= ~0x0000C000u;
            break;
        case 0x06u:
            result = a;
            break;
        case 0x24u:
            result = cvtWord(a);
            break;
        case 0x28u: case 0x29u:
            result = minMax(a, b, function == 0x29u);
            ctx->fcr31 &= ~0x0000C000u;
            break;
        case 0x30u: case 0x32u: case 0x34u: case 0x36u:
        {
            const bool condition = function == 0x32u ? eeToDouble(a) == eeToDouble(b)
                : function == 0x34u ? eeToDouble(a) < eeToDouble(b)
                : function == 0x36u ? eeToDouble(a) <= eeToDouble(b) : false;
            ctx->fcr31 = (ctx->fcr31 & ~0x00800000u) | (condition ? 0x00800000u : 0u);
            return;
        }
        default:
            throw std::runtime_error("Ps2EeFpuOp: unsupported COP1.S function");
        }
    }
    if (accumulator)
        std::memcpy(&ctx->f_acc, &result, sizeof(result));
    else
        std::memcpy(&ctx->f[fd], &result, sizeof(result));
}

#if defined(_MSC_VER)
#pragma float_control(pop)
#endif
