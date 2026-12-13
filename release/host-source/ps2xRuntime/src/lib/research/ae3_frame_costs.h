#pragma once

// Private, opt-in M0 observer. No guest state, callbacks into the guest, I/O,
// or synchronization with GS execution. Configure before creating any worker.
#include <array>
#include <atomic>
#include <cerrno>
#include <cfenv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>
#if defined(_WIN32)
#if defined(_M_AMD64) && !defined(_AMD64_)
#define _AMD64_
#elif defined(_M_IX86) && !defined(_X86_)
#define _X86_
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Do not pull GDI/User32 into Raylib or leak the Windows breakpoint macro
// into PS2Exception. Only the three integer clock/error API contracts are used.
#pragma push_macro("EXCEPTION_BREAKPOINT")
#include <profileapi.h>
#include <processthreadsapi.h>
#include <errhandlingapi.h>
#pragma pop_macro("EXCEPTION_BREAKPOINT")
#include <immintrin.h>
#endif

namespace ae3_frame_costs
{
    constexpr uint64_t noFrame = (std::numeric_limits<uint64_t>::max)();
    enum class Role : uint8_t { Executor, GsWorker };
    enum class Leaf : uint8_t
    {
        Other, EeIncludingVu0Macro, Vu0Micro, Vu1, DmaVif, GsFrontend,
        GsWorker, GsQueueWait, GsCompletionWait, SchedulerWait,
        InstrumentedCopy, Iop, Count
    };
    constexpr size_t leafCount = static_cast<size_t>(Leaf::Count);
    inline constexpr const char *leafNames[leafCount] = {
        "other", "ee_including_unsampled_vu0_macro", "vu0_micro", "vu1",
        "dma_vif", "gs_frontend", "gs_worker", "gs_queue_wait",
        "gs_completion_wait", "scheduler_wait", "instrumented_copy", "iop"
    };
    enum Status : uint32_t
    {
        AllocationFailure = 1u, CapacityExceeded = 2u, WallClockError = 4u,
        CpuClockError = 8u, AssignmentError = 16u, Interrupted = 32u,
        SampleBoundaryError = 64u, InvalidConfig = 128u
    };

    struct ClockSource
    {
        using Read = bool (*)(void *, uint64_t &) noexcept;
        Read wall = nullptr;
        Read cpu = nullptr;
        void *context = nullptr;
        uint64_t frequency = 0u;
    };
    struct Config
    {
        bool enabled = false;
        bool cpuPerScope = false; // Heavy mode; light mode reads CPU per field.
        int vu0SampleShift = 10;  // -1 = counts only, otherwise 1 / 2^shift.
        size_t frameCapacity = 8192u;
        ClockSource clock{};     // Empty selects the native Windows clock.
    };
    struct Cost { uint64_t wallQpc = 0u, cpu100ns = 0u; };
    struct MacroStats
    {
        uint64_t calls = 0u, samples = 0u, sampleWallQpc = 0u;
    };
    struct Row
    {
        uint64_t id = noFrame, endVsync = noFrame;
        uint64_t beginQpc = 0u, endQpc = 0u;
        uint64_t beginCpu100ns = 0u, endCpu100ns = 0u;
        std::array<Cost, leafCount> leaf{};
        std::array<MacroStats, 4> vu0Macro{}; // FMAC, DIV, SQRT, RSQRT; not additive.
        uint64_t transitions = 0u, wallReads = 0u, cpuReads = 0u, unwoundScopes = 0u;
        bool complete = false, wallValid = true, cpuValid = true;
        bool leafCpuMeasured = false, assignmentValid = true;
    };
    struct Buffer
    {
        Role role = Role::Executor;
        std::vector<Row> rows; // Sized before owner thread starts; never grows hot.
        std::atomic<size_t> published{0u}; // Rows below this count are immutable.
        std::atomic<uint32_t> status{0u};
        std::atomic<uint64_t> unassignedCommands{0u};
        std::atomic<bool> joined{false};
        size_t used = 0u; // Owner thread only.
        uint64_t lastId = noFrame; // Owner thread only.
    };
    struct Stamp
    {
        uint64_t wall = 0u, cpu = 0u;
        bool wallValid = false, cpuValid = false;
    };
    struct State
    {
        Buffer *buffer = nullptr; // Derived locally from an owning reference.
        Row *row = nullptr;       // Never transported in a worker command.
        Leaf leaf = Leaf::Other;
        Stamp last{};
    };
    inline Config config{};
    inline thread_local State state{};
    inline std::mutex workerRegistryMutex;
    inline std::vector<std::shared_ptr<Buffer>> workerRegistry;
    inline std::atomic<uint64_t> workerRegistryFailures{0u};
    inline std::atomic<uint64_t> environmentRestoreFailures{0u};

    // The clock adapter also protects injected clocks. Never expose a clock's
    // errno, exception flags, rounding mode, MXCSR, or Win32 last error to L1/L2.
    class ClockEnvironment
    {
        int error_ = errno;
        std::fenv_t environment_{};
        bool saved_ = false;
#if defined(_WIN32)
        DWORD lastError_ = GetLastError();
        unsigned mxcsr_ = _mm_getcsr();
#endif
    public:
        ClockEnvironment() noexcept { saved_ = std::fegetenv(&environment_) == 0; }
        ~ClockEnvironment() noexcept
        {
            if (saved_ && std::fesetenv(&environment_) != 0)
                environmentRestoreFailures.fetch_add(1u, std::memory_order_relaxed);
#if defined(_WIN32)
            _mm_setcsr(mxcsr_);
#endif
            errno = error_;
#if defined(_WIN32)
            SetLastError(lastError_);
#endif
        }
        bool valid() const noexcept { return saved_; }
    };
    inline bool nativeWall(void *, uint64_t &out) noexcept
    {
#if defined(_WIN32)
        LARGE_INTEGER value{};
        if (!QueryPerformanceCounter(&value) || value.QuadPart < 0) return false;
        out = static_cast<uint64_t>(value.QuadPart);
        return true;
#else
        (void)out;
        return false;
#endif
    }
    inline bool nativeCpu(void *, uint64_t &out) noexcept
    {
#if defined(_WIN32)
        FILETIME creation{}, exit{}, kernel{}, user{};
        if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) return false;
        const auto value = [](FILETIME time) noexcept {
            return (uint64_t(time.dwHighDateTime) << 32u) | time.dwLowDateTime;
        };
        out = value(kernel) + value(user);
        return true;
#else
        (void)out;
        return false;
#endif
    }
    inline bool configure(Config requested) noexcept
    {
        const ClockEnvironment preserve;
        if (!requested.enabled) { config = requested; return true; }
        if (requested.vu0SampleShift < -1 || requested.vu0SampleShift > 20 ||
            requested.frameCapacity == 0u || requested.frameCapacity > 1000000u)
            return false;
        if (!requested.clock.wall)
        {
#if defined(_WIN32)
            LARGE_INTEGER frequency{};
            if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) return false;
            requested.clock = {nativeWall, nativeCpu, nullptr, uint64_t(frequency.QuadPart)};
#else
            return false;
#endif
        }
        if (!requested.clock.cpu || requested.clock.frequency == 0u || !preserve.valid()) return false;
        config = requested;
        return true;
    }
    inline bool prepareBuffer(Buffer &buffer, Role role) noexcept
    {
        if (!config.enabled) return false;
        const ClockEnvironment preserve;
        if (!buffer.rows.empty() || buffer.used != 0u)
        {
            buffer.status.fetch_or(InvalidConfig, std::memory_order_relaxed);
            return false;
        }
        try { buffer.rows.resize(config.frameCapacity); }
        catch (...) {
            buffer.status.fetch_or(AllocationFailure, std::memory_order_relaxed);
            return false;
        }
        buffer.role = role;
        return true;
    }
    inline void attach(Buffer &buffer) noexcept
    {
        if (!config.enabled) return;
        state = {};
        state.buffer = &buffer;
    }
    inline Stamp readClock(State &owner, bool forceCpu = false, bool wallOnly = false) noexcept
    {
        const ClockEnvironment preserve;
        Stamp next;
        if (preserve.valid())
        {
            next.wallValid = config.clock.wall(config.clock.context, next.wall);
            if (!wallOnly && (forceCpu || config.cpuPerScope))
                next.cpuValid = config.clock.cpu(config.clock.context, next.cpu);
        }
        if (owner.row)
        {
            ++owner.row->wallReads;
            if (!wallOnly && (forceCpu || config.cpuPerScope)) ++owner.row->cpuReads;
        }
        if (!next.wallValid && owner.buffer)
            owner.buffer->status.fetch_or(WallClockError, std::memory_order_relaxed);
        if (!wallOnly && (forceCpu || config.cpuPerScope) && !next.cpuValid && owner.buffer)
            owner.buffer->status.fetch_or(CpuClockError, std::memory_order_relaxed);
        return next;
    }
    inline void charge(State &owner, const Stamp &next) noexcept
    {
        if (!owner.row) return;
        Row &row = *owner.row;
        Cost &cost = row.leaf[static_cast<size_t>(owner.leaf)];
        if (next.wallValid && owner.last.wallValid && next.wall >= owner.last.wall)
            cost.wallQpc += next.wall - owner.last.wall;
        else {
            row.wallValid = false;
            owner.buffer->status.fetch_or(WallClockError, std::memory_order_relaxed);
        }
        if (config.cpuPerScope)
        {
            if (next.cpuValid && owner.last.cpuValid && next.cpu >= owner.last.cpu)
                cost.cpu100ns += next.cpu - owner.last.cpu;
            else {
                row.cpuValid = false;
                owner.buffer->status.fetch_or(CpuClockError, std::memory_order_relaxed);
            }
        }
        ++row.transitions;
    }
    inline void switchLeaf(State &owner, Leaf nextLeaf) noexcept
    {
        if (!owner.row) { owner.leaf = nextLeaf; return; }
        const Stamp next = readClock(owner);
        charge(owner, next);
        owner.last = next;
        owner.leaf = nextLeaf;
    }
    class Scope
    {
        State *owner_ = nullptr;
        Leaf previous_ = Leaf::Other;
        int exceptions_ = 0;
    public:
        explicit Scope(Leaf leaf) noexcept
        {
            if (!config.enabled) return; // No clock or TLS access in OFF mode.
            if (!state.row || state.leaf == leaf) return;
            owner_ = &state;
            previous_ = state.leaf;
            exceptions_ = std::uncaught_exceptions();
            switchLeaf(state, leaf);
        }
        ~Scope() noexcept
        {
            if (!owner_) return;
            if (owner_->row && std::uncaught_exceptions() > exceptions_)
                ++owner_->row->unwoundScopes;
            switchLeaf(*owner_, previous_);
        }
        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;
    };
    inline uint64_t currentFrame() noexcept
    {
        if (!config.enabled) return noFrame;
        return state.row ? state.row->id : noFrame;
    }
    inline void endFrame(bool complete, uint64_t endVsync = noFrame) noexcept
    {
        if (!config.enabled || !state.row) return;
        const Stamp next = readClock(state, true);
        charge(state, next);
        Row &row = *state.row;
        row.endQpc = next.wall;
        row.endCpu100ns = next.cpu;
        row.wallValid = row.wallValid && next.wallValid;
        row.cpuValid = row.cpuValid && next.cpuValid && next.cpu >= row.beginCpu100ns;
        row.endVsync = endVsync;
        row.complete = complete;
        if (!complete) state.buffer->status.fetch_or(Interrupted, std::memory_order_relaxed);
        state.buffer->lastId = row.id;
        state.row = nullptr;
        state.last = next;
        state.buffer->published.store(state.buffer->used, std::memory_order_release);
    }
    inline bool beginFrame(uint64_t id) noexcept
    {
        if (!config.enabled) return false;
        if (!state.buffer || id == noFrame) return false;
        if (state.row)
        {
            if (state.row->id == id) return true;
            state.row->assignmentValid = false;
            state.buffer->status.fetch_or(AssignmentError, std::memory_order_relaxed);
            endFrame(false);
        }
        Buffer &buffer = *state.buffer;
        if (buffer.used >= buffer.rows.size())
        {
            buffer.status.fetch_or(CapacityExceeded, std::memory_order_relaxed);
            return false;
        }
        Row &row = buffer.rows[buffer.used++];
        row.id = id;
        row.leafCpuMeasured = config.cpuPerScope;
        if (buffer.lastId != noFrame && id <= buffer.lastId)
        {
            row.assignmentValid = false;
            buffer.status.fetch_or(AssignmentError, std::memory_order_relaxed);
        }
        state.row = &row;
        state.last = readClock(state, true);
        row.beginQpc = state.last.wall;
        row.beginCpu100ns = state.last.cpu;
        row.wallValid = state.last.wallValid;
        row.cpuValid = state.last.cpuValid;
        return true;
    }
    inline void detach() noexcept
    {
        if (!config.enabled) return;
        endFrame(false);
        state = {};
    }
    inline std::shared_ptr<Buffer> prepareWorkerBuffer() noexcept
    {
        if (!config.enabled) return {};
        const ClockEnvironment preserve;
        try {
            auto buffer = std::make_shared<Buffer>();
            (void)prepareBuffer(*buffer, Role::GsWorker);
            std::lock_guard<std::mutex> lock(workerRegistryMutex);
            workerRegistry.push_back(buffer);
            return buffer;
        }
        catch (...) {
            workerRegistryFailures.fetch_add(1u, std::memory_order_relaxed);
            return {};
        }
    }
    inline void workerCommandBegin(uint64_t id) noexcept
    {
        if (!config.enabled || !state.buffer) return;
        if (id == noFrame)
        {
            state.buffer->unassignedCommands.fetch_add(1u, std::memory_order_relaxed);
            // Never charge a diagnostic/unassigned command to an active field.
            if (state.row) {
                state.row->assignmentValid = false;
                state.buffer->status.fetch_or(AssignmentError, std::memory_order_relaxed);
                endFrame(false);
            }
            return;
        }
        (void)beginFrame(id);
    }
    class MacroSample
    {
        Row *row_ = nullptr;
        unsigned operation_ = 0u;
        uint64_t start_ = 0u;
    public:
        explicit MacroSample(unsigned operation) noexcept
        {
            if (!config.enabled) return; // In particular, no OFF TLS access.
            if (!state.row || operation >= 4u) return;
            MacroStats &stats = state.row->vu0Macro[operation];
            ++stats.calls;
            if (config.vu0SampleShift < 0) return;
            const uint64_t mask = (uint64_t{1} << config.vu0SampleShift) - 1u;
            if (((stats.calls + state.row->id * 131u) & mask) != 0u) return;
            const Stamp start = readClock(state, false, true); // No per-instruction CPU API.
            if (!start.wallValid) { state.row->wallValid = false; return; }
            row_ = state.row;
            operation_ = operation;
            start_ = start.wall;
        }
        ~MacroSample() noexcept
        {
            if (!row_) return;
            if (state.row != row_)
            {
                if (state.buffer) state.buffer->status.fetch_or(SampleBoundaryError, std::memory_order_relaxed);
                return; // A published Row is immutable even for a malformed probe.
            }
            const Stamp end = readClock(state, false, true);
            if (!end.wallValid || end.wall < start_)
            {
                row_->wallValid = false;
                state.buffer->status.fetch_or(WallClockError, std::memory_order_relaxed);
                return;
            }
            MacroStats &stats = row_->vu0Macro[operation_];
            ++stats.samples;
            stats.sampleWallQpc += end.wall - start_;
        }
        MacroSample(const MacroSample &) = delete;
        MacroSample &operator=(const MacroSample &) = delete;
    };
}
