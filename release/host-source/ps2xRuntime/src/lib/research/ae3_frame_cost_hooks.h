#pragma once

// Private additional M0 wiring. Requires the separately sealed cost observer.
// No guest state, snapshot implementation, GS barrier, or public class changes.
#include "ae3_frame_costs.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <utility>

namespace ae3_frame_cost_hooks
{
    namespace cost = ae3_frame_costs;
    struct HostObservation
    {
        uint64_t frame = cost::noFrame, vsync = cost::noFrame;
        cost::Stamp previousEnd{}, callbackBegin{}, callbackEnd{}, nextBegin{};
        bool callbackComplete = false, resumed = false;
    };
    inline cost::Buffer executor;
    inline std::vector<HostObservation> hostObservations;
    inline size_t hostUsed = 0u; // EE owner only; never read by terminal export.
    inline std::atomic<size_t> hostPublished{0u};
    inline std::atomic<uint32_t> hostStatus{0u};
    inline std::atomic<uint64_t> executorStarts{0u};
    inline std::once_flag initialization;
    inline bool requested = false, setupOk = false;
    inline std::filesystem::path configuredOutput;

    inline bool initialize(cost::Config settings) noexcept
    {
        const cost::ClockEnvironment preserve;
        requested = settings.enabled;
        if (!cost::configure(settings)) return false;
        if (!settings.enabled) { setupOk = true; return true; }
        try {
            if (!cost::prepareBuffer(executor, cost::Role::Executor)) return false;
            hostObservations.resize(settings.frameCapacity);
            setupOk = true;
            return true;
        }
        catch (...) {
            hostStatus.fetch_or(cost::AllocationFailure, std::memory_order_relaxed);
            return false;
        }
    }
    inline bool envFlag(const char *name) noexcept
    {
        const char *value = std::getenv(name);
        return value && value[0] == '1' && value[1] == '\0';
    }
    inline bool envNumber(const char *name, long minimum, long maximum, long &result) noexcept
    {
        const char *value = std::getenv(name);
        if (!value) return true;
        errno = 0;
        char *end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (errno != 0 || end == value || *end != '\0' || parsed < minimum || parsed > maximum) return false;
        result = parsed;
        return true;
    }
    inline void initializeFromEnvironment() noexcept
    {
        const cost::ClockEnvironment preserve;
        try {
            std::call_once(initialization, [] {
                cost::Config settings;
                settings.enabled = envFlag("PS2X_RESEARCH_FRAME_COSTS");
                requested = settings.enabled;
                if (!requested) { (void)initialize(settings); return; }
                if (const char *prefix = std::getenv("PS2X_RESEARCH_FRAME_COSTS_OUTPUT"))
                    configuredOutput = std::filesystem::u8path(prefix);
                settings.cpuPerScope = envFlag("PS2X_RESEARCH_FRAME_COSTS_CPU");
                long capacity = 16384, shift = 10;
                if (!envNumber("PS2X_RESEARCH_FRAME_COSTS_CAPACITY", 1, 1000000, capacity) ||
                    !envNumber("PS2X_RESEARCH_FRAME_COSTS_VU0_SHIFT", -1, 20, shift))
                {
                    hostStatus.fetch_or(cost::InvalidConfig, std::memory_order_relaxed);
                    return;
                }
                settings.frameCapacity = static_cast<size_t>(capacity);
                settings.vu0SampleShift = static_cast<int>(shift);
                if (!initialize(settings)) {
                    cost::config.enabled = false; // Still before any worker creation.
                    hostStatus.fetch_or(cost::InvalidConfig, std::memory_order_relaxed);
                }
            });
        }
        catch (...) {
            cost::config.enabled = false;
            hostStatus.fetch_or(cost::AllocationFailure, std::memory_order_relaxed);
        }
    }
    inline void executorEnter() noexcept
    {
        if (!cost::config.enabled) return;
        if (executorStarts.fetch_add(1u, std::memory_order_relaxed) != 0u)
        {
            executor.status.fetch_or(cost::AssignmentError, std::memory_order_relaxed);
            return; // One guest executor session per measured process.
        }
        cost::attach(executor);
        (void)cost::beginFrame(0u); // Startup partial field; exclude from scene statistics.
    }
    struct ExecutorExit
    {
        ~ExecutorExit() noexcept { cost::detach(); }
    };
    template <typename Callback>
    decltype(auto) schedulerWait(Callback &&wait)
    {
        cost::Scope scope(cost::Leaf::SchedulerWait);
        return std::forward<Callback>(wait)();
    }

    class ObservationGap
    {
        HostObservation *row_ = nullptr;
        uint64_t frame_ = cost::noFrame;
        bool finished_ = false;

        void finish(bool callbackComplete) noexcept
        {
            if (finished_) return;
            finished_ = true;
            if (row_) row_->callbackEnd = cost::readClock(cost::state, true);
            if (callbackComplete && frame_ != cost::noFrame && frame_ + 1u != cost::noFrame)
            {
                const bool resumed = cost::beginFrame(frame_ + 1u);
                if (row_) { row_->resumed = resumed; row_->nextBegin = cost::state.last; }
            }
            if (row_)
            {
                row_->callbackComplete = callbackComplete;
                if (!callbackComplete) hostStatus.fetch_or(cost::Interrupted, std::memory_order_relaxed);
                hostPublished.store(hostUsed, std::memory_order_release);
            }
        }
    public:
        explicit ObservationGap(uint64_t vsync) noexcept
        {
            if (!cost::config.enabled) return; // OFF does not inspect TLS or clocks.
            frame_ = cost::currentFrame();
            if (frame_ == cost::noFrame) return;
            cost::endFrame(true, vsync); // First: close game time, including existing Present.
            if (hostUsed < hostObservations.size())
            {
                row_ = &hostObservations[hostUsed++];
                row_->frame = frame_; row_->vsync = vsync;
                row_->previousEnd = cost::state.last;
                row_->callbackBegin = cost::readClock(cost::state, true);
            }
            else hostStatus.fetch_or(cost::CapacityExceeded, std::memory_order_relaxed);
        }
        ~ObservationGap() noexcept { finish(false); } // Callback exception: no false next-field start.
        void resume() noexcept { finish(true); } // Last: begin the next game field after callback.
        ObservationGap(const ObservationGap &) = delete;
        ObservationGap &operator=(const ObservationGap &) = delete;
    };
    template <typename Callback>
    void afterPresentation(uint64_t vsync, Callback &&rootSnapshot)
    {
        if (!cost::config.enabled) { std::forward<Callback>(rootSnapshot)(); return; }
        ObservationGap gap(vsync);          // endFrame, before the Root snapshot.
        std::forward<Callback>(rootSnapshot)(); // Synchronous, measured host observer callback.
        gap.resume();                      // beginFrame, after the Root snapshot.
    }

    inline bool delta(const cost::Stamp &begin, const cost::Stamp &end, bool cpu, uint64_t &out) noexcept
    {
        if (cpu ? !(begin.cpuValid && end.cpuValid && end.cpu >= begin.cpu)
                : !(begin.wallValid && end.wallValid && end.wall >= begin.wall)) return false;
        out = cpu ? end.cpu - begin.cpu : end.wall - begin.wall;
        return true;
    }
    inline void optional(std::ostream &out, bool valid, uint64_t value, bool json)
    {
        if (valid) out << value;
        else if (json) out << "null";
    }
    inline const char *boolean(bool value) noexcept { return value ? "true" : "false"; }
    inline void emitDelta(std::ostream &out, const cost::Stamp &begin, const cost::Stamp &end, bool cpu, bool json)
    {
        uint64_t value = 0u;
        const bool valid = delta(begin, end, cpu, value);
        optional(out, valid, value, json);
    }
    struct BufferView
    {
        std::shared_ptr<cost::Buffer> owner; // Keeps worker storage alive; no cross-thread Row pointer.
        const cost::Buffer *buffer = nullptr;
        size_t count = 0u;
        uint32_t status = 0u;
        uint64_t unassigned = 0u;
        bool joined = false;
    };
    inline void jsonRow(std::ostream &out, const cost::Row &row)
    {
        out << "{\"frame_id\":" << row.id << ",\"end_vsync\":";
        optional(out, row.endVsync != cost::noFrame, row.endVsync, true);
        out << ",\"complete\":" << boolean(row.complete)
            << ",\"assignment_valid\":" << boolean(row.assignmentValid)
            << ",\"wall_valid\":" << boolean(row.wallValid)
            << ",\"cpu_valid\":" << boolean(row.cpuValid)
            << ",\"leaf_cpu_measured\":" << boolean(row.leafCpuMeasured)
            << ",\"wall_qpc\":";
        optional(out, row.wallValid && row.endQpc >= row.beginQpc, row.endQpc - row.beginQpc, true);
        out << ",\"thread_cpu_100ns\":";
        optional(out, row.cpuValid, row.endCpu100ns - row.beginCpu100ns, true);
        out << ",\"transitions\":" << row.transitions << ",\"wall_reads\":" << row.wallReads
            << ",\"cpu_reads\":" << row.cpuReads << ",\"unwound_scopes\":" << row.unwoundScopes;
        for (unsigned cpu = 0u; cpu < 2u; ++cpu)
        {
            out << (cpu ? ",\"leaf_cpu_100ns\":" : ",\"leaf_wall_qpc\":");
            if (cpu && (!row.leafCpuMeasured || !row.cpuValid)) { out << "null"; continue; }
            if (!cpu && !row.wallValid) { out << "null"; continue; }
            out << '{';
            for (size_t leaf = 0u; leaf < cost::leafCount; ++leaf)
            {
                if (leaf) out << ',';
                out << '"' << cost::leafNames[leaf] << "\":"
                    << (cpu ? row.leaf[leaf].cpu100ns : row.leaf[leaf].wallQpc);
            }
            out << '}';
        }
        out << ",\"nonadditive_vu0_macro\":[";
        for (size_t op = 0u; op < row.vu0Macro.size(); ++op)
        {
            if (op) out << ',';
            const auto &sample = row.vu0Macro[op];
            out << "{\"calls\":" << sample.calls << ",\"samples\":" << sample.samples
                << ",\"sample_wall_qpc\":" << sample.sampleWallQpc << '}';
        }
        out << "]}";
    }
    inline void csvRow(std::ostream &out, size_t index, const cost::Buffer &buffer, const cost::Row &row)
    {
        out << "game," << index << ',' << (buffer.role == cost::Role::Executor ? "executor" : "gs_worker")
            << ',' << row.id << ',';
        optional(out, row.endVsync != cost::noFrame, row.endVsync, false);
        out << ',' << row.complete << ',' << row.assignmentValid << ',' << row.wallValid
            << ',' << row.cpuValid << ',' << row.leafCpuMeasured << ',';
        optional(out, row.wallValid && row.endQpc >= row.beginQpc, row.endQpc - row.beginQpc, false);
        out << ','; optional(out, row.cpuValid, row.endCpu100ns - row.beginCpu100ns, false);
        for (unsigned cpu = 0u; cpu < 2u; ++cpu)
            for (const auto &leaf : row.leaf)
            {
                out << ',';
                optional(out, cpu ? row.leafCpuMeasured && row.cpuValid : row.wallValid,
                         cpu ? leaf.cpu100ns : leaf.wallQpc, false);
            }
        out << ",,,,\n"; // Four host-only columns.
    }
    inline bool writeExclusive(const std::filesystem::path &path, const std::string &bytes) noexcept
    {
#if defined(_WIN32)
        FILE *stream = nullptr;
        if (_wfopen_s(&stream, path.c_str(), L"wbx") != 0 || !stream) return false;
        const bool wrote = std::fwrite(bytes.data(), 1u, bytes.size(), stream) == bytes.size();
        const bool closed = std::fclose(stream) == 0;
        return wrote && closed;
#else
        (void)path; (void)bytes;
        return false;
#endif
    }
    // Terminal API: caller supplies an absolute fresh prefix after its existing
    // executor join. The GS worker may still be alive: only its immutable,
    // atomically published prefix is read, and joined=false stays explicit.
    inline bool exportTerminal(const std::filesystem::path &prefix, bool executorJoined, bool guestFailed = false) noexcept
    {
        const cost::ClockEnvironment preserve;
        if (!requested) return true; // OFF never touches the filesystem.
        if (!executorJoined || !prefix.is_absolute()) return false;
        try {
            std::vector<BufferView> views;
            views.push_back({{}, &executor, executor.published.load(std::memory_order_acquire),
                executor.status.load(), 0u, executorJoined});
            {
                std::lock_guard<std::mutex> lock(cost::workerRegistryMutex);
                for (const auto &worker : cost::workerRegistry)
                    views.push_back({worker, worker.get(), worker->published.load(std::memory_order_acquire),
                        worker->status.load(), worker->unassignedCommands.load(), worker->joined.load()});
            }
            const size_t hostCount = hostPublished.load(std::memory_order_acquire);
            std::ostringstream json, csv;
            json.imbue(std::locale::classic()); csv.imbue(std::locale::classic());
            json << "{\"schema\":\"ae3_m0_costs_v2\",\"requested\":" << boolean(requested)
                 << ",\"setup_ok\":" << boolean(setupOk) << ",\"effective_enabled\":" << boolean(cost::config.enabled)
                 << ",\"executor_joined\":" << boolean(executorJoined) << ",\"guest_failed\":" << boolean(guestFailed)
                 << ",\"cpu_per_scope\":" << boolean(cost::config.cpuPerScope)
                 << ",\"qpc_frequency\":" << cost::config.clock.frequency
                 << ",\"vu0_sample_shift\":" << cost::config.vu0SampleShift
                 << ",\"capacity\":" << cost::config.frameCapacity << ",\"executor_starts\":" << executorStarts.load()
                 << ",\"host_status\":" << hostStatus.load()
                 << ",\"worker_registry_failures\":" << cost::workerRegistryFailures.load()
                 << ",\"environment_restore_failures\":" << cost::environmentRestoreFailures.load()
                 << ",\"gpu_qpc\":null,\"backend\":\"cpu\",\"atomic_file_pair\":false,\"buffers\":[";
            csv << "kind,buffer,role,frame_id,end_vsync,complete,assignment_valid,wall_valid,cpu_valid,leaf_cpu_measured,wall_qpc,thread_cpu_100ns";
            for (unsigned cpu = 0u; cpu < 2u; ++cpu)
                for (const char *name : cost::leafNames) csv << ',' << name << (cpu ? "_cpu_100ns" : "_wall_qpc");
            csv << ",callback_wall_qpc,callback_thread_cpu_100ns,excluded_gap_wall_qpc,excluded_gap_thread_cpu_100ns\n";
            for (size_t index = 0u; index < views.size(); ++index)
            {
                const auto &view = views[index];
                const auto &buffer = *view.buffer;
                if (index) json << ',';
                json << "{\"index\":" << index << ",\"role\":\""
                     << (buffer.role == cost::Role::Executor ? "executor" : "gs_worker")
                     << "\",\"joined\":" << boolean(view.joined) << ",\"status\":" << view.status
                     << ",\"unassigned_commands\":" << view.unassigned << ",\"published_rows\":" << view.count << ",\"rows\":[";
                for (size_t i = 0u; i < view.count; ++i)
                {
                    if (i) json << ',';
                    jsonRow(json, buffer.rows[i]); csvRow(csv, index, buffer, buffer.rows[i]);
                }
                json << "]}";
            }
            json << "],\"host_observation_callbacks\":[";
            for (size_t i = 0u; i < hostCount; ++i)
            {
                if (i) json << ',';
                const auto &row = hostObservations[i];
                json << "{\"after_frame\":" << row.frame << ",\"vsync\":" << row.vsync
                     << ",\"complete\":" << boolean(row.callbackComplete) << ",\"resumed\":" << boolean(row.resumed)
                     << ",\"callback_wall_qpc\":";
                emitDelta(json, row.callbackBegin, row.callbackEnd, false, true);
                json << ",\"callback_thread_cpu_100ns\":";
                emitDelta(json, row.callbackBegin, row.callbackEnd, true, true);
                const auto &end = row.resumed ? row.nextBegin : row.callbackEnd;
                json << ",\"excluded_gap_wall_qpc\":";
                emitDelta(json, row.previousEnd, end, false, true);
                json << ",\"excluded_gap_thread_cpu_100ns\":";
                emitDelta(json, row.previousEnd, end, true, true);
                json << '}';
                uint64_t unused = 0u;
                const bool wallValid = delta(row.callbackBegin, row.callbackEnd, false, unused);
                const bool cpuValid = delta(row.callbackBegin, row.callbackEnd, true, unused);
                csv << "host_observation,,executor," << row.frame << ',' << row.vsync
                    << ',' << row.callbackComplete << ",1," << wallValid << ',' << cpuValid << ",0,,";
                for (size_t leaf = 0u; leaf < cost::leafCount * 2u; ++leaf) csv << ',';
                csv << ','; emitDelta(csv, row.callbackBegin, row.callbackEnd, false, false);
                csv << ','; emitDelta(csv, row.callbackBegin, row.callbackEnd, true, false);
                csv << ','; emitDelta(csv, row.previousEnd, end, false, false);
                csv << ','; emitDelta(csv, row.previousEnd, end, true, false);
                csv << '\n';
            }
            json << "]}\n";
            auto jsonPath = prefix; jsonPath += ".json";
            auto csvPath = prefix; csvPath += ".csv";
            return writeExclusive(jsonPath, json.str()) && writeExclusive(csvPath, csv.str());
        }
        catch (...) { return false; }
    }
    inline void exportConfiguredAfterExecutorJoin(bool guestFailed) noexcept
    {
        if (!requested || configuredOutput.empty()) return;
        if (!exportTerminal(configuredOutput, true, guestFailed))
            std::fputs("[ae3-costs] terminal cost export failed; no cost result claimed\n", stderr);
    }
}
