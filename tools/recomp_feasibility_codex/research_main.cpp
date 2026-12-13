// SPDX-License-Identifier: GPL-3.0-only
// Isolated entry for PS2Recomp 2c5fbb9389e11dd95693385969490c9e8e6f57b4.
// Requires runtime_strict.patch and runtime_hidden.patch on the runtime build.
// Link the real generated registry once; exclude upstream src/main.cpp and the
// placeholder src/runner/register_functions.cpp. This is not a gameplay test.
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "raylib.h"
#if defined(PS2X_RESEARCH_BOOT2_ARGUMENT) && PS2X_RESEARCH_BOOT2_ARGUMENT
#include "boot2_argument.h"
#endif
#if defined(PS2X_RESEARCH_COLD_IOP_BOOT) && PS2X_RESEARCH_COLD_IOP_BOOT
#include "cold_iop_argument.h"
#include "ps2_iop_transport.h"
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

#if !defined(PS2X_STRICT_UNIMPLEMENTED) || PS2X_STRICT_UNIMPLEMENTED != 1
#error Research runner requires PS2X_STRICT_UNIMPLEMENTED=1 on runtime and IOP too
#endif
#if !defined(PS2X_RESEARCH_HIDDEN_WINDOW) || PS2X_RESEARCH_HIDDEN_WINDOW != 1
#error Research runner requires runtime_hidden.patch and PS2X_RESEARCH_HIDDEN_WINDOW=1
#endif
#if defined(PS2X_RESEARCH_COLD_IOP_CDVD) && PS2X_RESEARCH_COLD_IOP_CDVD && \
    (!defined(PS2X_RESEARCH_COLD_IOP_BOOT) || !PS2X_RESEARCH_COLD_IOP_BOOT)
#error CDVDFSV profile requires PS2X_RESEARCH_COLD_IOP_BOOT=1
#endif

namespace
{
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;

    std::string jsonString(const std::string &value)
    {
        static constexpr char hex[] = "0123456789abcdef";
        std::string result = "\"";
        for (unsigned char character : value)
        {
            if (character == '"' || character == '\\')
                result += std::string("\\") + static_cast<char>(character);
            else if (character < 0x20u)
            {
                result += "\\u00";
                result += hex[character >> 4u];
                result += hex[character & 15u];
            }
            else
                result += static_cast<char>(character);
        }
        return result + '"';
    }

    std::string pathText(const fs::path &path)
    {
        const auto utf8 = path.generic_u8string();
        return {reinterpret_cast<const char *>(utf8.data()), utf8.size()};
    }

    // Compare existing ancestors by filesystem identity, including Windows
    // case aliases/junctions. Callers canonicalize all existing path prefixes.
    bool within(const fs::path &root, fs::path candidate)
    {
        for (;;)
        {
            std::error_code error;
            if (fs::exists(candidate, error) && fs::equivalent(root, candidate, error) && !error)
                return true;
            const auto parent = candidate.parent_path();
            if (parent.empty() || parent == candidate)
                return false;
            candidate = parent;
        }
    }

    struct Options
    {
        fs::path elf, cdRoot, sandbox, report, hostRoot, mcRoot;
        uint64_t budgetMs = 0;
        std::string boot2; // nur mit PS2X_RESEARCH_BOOT2_ARGUMENT: vom Parent geprüftes argv[0]
        std::string coldIopModule; // explizites Disc-FILEIO0212-Profil, kein ROM-Ersatz
        bool coldIopCdvd = false;
        bool visible = false; // Explicit diagnostic opt-in; default remains hidden.
    };

    Options options(int argc, char **argv)
    {
        Options result;
        // Native research modules may wait for a bounded external compilation.
        // The ordinary strict runner retains its ten-minute ceiling.
        const char *nativeModules = std::getenv("PS2X_RESEARCH_NATIVE_MODULES");
        const uint64_t maximumBudgetMs = nativeModules && std::string(nativeModules) == "1"
            ? 3600000u : 600000u;
        std::set<std::string> seen;
        for (int index = 1; index < argc; ++index)
        {
            const std::string key = argv[index];
            if (!seen.insert(key).second)
                throw std::runtime_error("Repeated argument: " + key);
            if (key == "--hidden" || key == "--visible")
            {
                if (seen.contains(key == "--visible" ? "--hidden" : "--visible"))
                    throw std::runtime_error("--visible and --hidden are mutually exclusive");
                result.visible = key == "--visible";
                continue;
            }
#if defined(PS2X_RESEARCH_COLD_IOP_CDVD) && PS2X_RESEARCH_COLD_IOP_CDVD
            if (key == "--cold-iop-cdvd")
            {
                result.coldIopCdvd = true;
                continue;
            }
#endif
            if (key != "--elf" && key != "--cd-root" && key != "--sandbox" && key != "--report" && key != "--budget-ms"
#if defined(PS2X_RESEARCH_BOOT2_ARGUMENT) && PS2X_RESEARCH_BOOT2_ARGUMENT
                && key != "--boot2"
#endif
#if defined(PS2X_RESEARCH_COLD_IOP_BOOT) && PS2X_RESEARCH_COLD_IOP_BOOT
                && key != "--cold-iop-module"
#endif
               )
                throw std::runtime_error("Unknown argument: " + key);
            if (++index == argc)
                throw std::runtime_error("Missing value for " + key);
            const std::string value = argv[index];
#if defined(PS2X_RESEARCH_BOOT2_ARGUMENT) && PS2X_RESEARCH_BOOT2_ARGUMENT
            if (key == "--boot2")
            {
                if (!ae3::research::validBoot2Argument(value))
                    throw std::runtime_error("--boot2 must have the form cdrom0:\\NAME;1");
                result.boot2 = value;
                continue;
            }
#endif
#if defined(PS2X_RESEARCH_COLD_IOP_BOOT) && PS2X_RESEARCH_COLD_IOP_BOOT
            if (key == "--cold-iop-module")
            {
                if (!ae3::research::validColdIopModuleArgument(value))
                    throw std::runtime_error("--cold-iop-module requires host:ioprp_table_index_10.elf");
                result.coldIopModule = value;
                continue;
            }
#endif
            if (key == "--budget-ms")
            {
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result.budgetMs);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || result.budgetMs == 0 || result.budgetMs > maximumBudgetMs)
                    throw std::runtime_error("--budget-ms must be an integer from 1 to " + std::to_string(maximumBudgetMs));
            }
            else
            {
                const fs::path path = fs::u8path(value);
                if (!path.is_absolute())
                    throw std::runtime_error(key + " must be absolute");
                if (key == "--elf") result.elf = path;
                else if (key == "--cd-root") result.cdRoot = path;
                else if (key == "--sandbox") result.sandbox = path;
                else result.report = path;
            }
        }
        if (result.elf.empty() || result.cdRoot.empty() || result.sandbox.empty() || result.report.empty() || result.budgetMs == 0)
            throw std::runtime_error("Required: --elf --cd-root --sandbox --report --budget-ms [--hidden | --visible]");
        result.elf = fs::canonical(result.elf);
        result.cdRoot = fs::canonical(result.cdRoot);
        result.sandbox = fs::canonical(result.sandbox);
        result.report = fs::weakly_canonical(result.report);
        if (!fs::is_regular_file(result.elf) || !fs::is_directory(result.cdRoot) || !fs::is_directory(result.sandbox))
            throw std::runtime_error("Expected a local ELF file, CD directory and prepared sandbox directory");
        if (result.sandbox == result.sandbox.root_path() || !within(result.sandbox, result.elf) ||
            fs::equivalent(result.elf.parent_path(), result.sandbox))
            throw std::runtime_error("ELF must be a private copy in a separate subdirectory of the sandbox");
        if (!within(result.sandbox, result.report) || within(result.elf.parent_path(), result.report) ||
            within(result.cdRoot, result.report) || fs::exists(result.report) || result.report.filename().empty())
            throw std::runtime_error("Report must be new and below sandbox, outside ELF/CD input directories");
        result.hostRoot = fs::weakly_canonical(result.sandbox / "host");
        result.mcRoot = fs::weakly_canonical(result.sandbox / "mc0");
        for (const auto &path : {result.hostRoot, result.mcRoot})
        {
            if (!within(result.sandbox, path) || within(result.elf.parent_path(), path) || within(result.cdRoot, path))
                throw std::runtime_error("Writable mount escapes sandbox or overlaps an ELF/CD input directory");
        }
#if defined(PS2X_RESEARCH_COLD_IOP_BOOT) && PS2X_RESEARCH_COLD_IOP_BOOT
        if (result.coldIopCdvd && result.coldIopModule.empty())
            throw std::runtime_error("--cold-iop-cdvd requires --cold-iop-module");
        if (!result.coldIopModule.empty())
        {
            const auto module = fs::canonical(result.hostRoot / "ioprp_table_index_10.elf");
            if (!within(result.hostRoot, module) || !fs::is_regular_file(module) || fs::file_size(module) != 19661u)
                throw std::runtime_error("Prepared numeric FILEIO cache is missing or invalid");
            if (result.coldIopCdvd)
            {
                const auto cdvd = fs::canonical(result.hostRoot / "ioprp_table_index_12.elf");
                if (!within(result.hostRoot, cdvd) || !fs::is_regular_file(cdvd) || fs::file_size(cdvd) != 33429u)
                    throw std::runtime_error("Prepared numeric CDVDFSV cache is missing or invalid");
            }
        }
#endif
        return result;
    }

    class Report
    {
    public:
        explicit Report(const fs::path &path) : m_start(Clock::now())
        {
            fs::create_directories(path.parent_path());
#if defined(_WIN32)
            m_stream = ::_wfopen(path.c_str(), L"wbx");
#else
            m_stream = std::fopen(path.c_str(), "wbx");
#endif
            if (!m_stream)
                throw std::runtime_error("Cannot create exclusive report, errno=" + std::to_string(errno));
        }
        ~Report() { if (m_stream) std::fclose(m_stream); }
        void event(const std::string &name, const std::string &fields = {})
        {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - m_start).count();
            const std::string line = "{\"event\":" + jsonString(name) + ",\"elapsed_ms\":" + std::to_string(elapsed) +
                                     (fields.empty() ? "" : "," + fields) + "}\n";
            std::lock_guard lock(m_mutex);
            if (std::fwrite(line.data(), 1, line.size(), m_stream) != line.size() || std::fflush(m_stream) != 0)
                throw std::runtime_error("Report write/flush failed");
        }
    private:
        Clock::time_point m_start;
        std::FILE *m_stream = nullptr;
        std::mutex m_mutex;
    };

    void mountPrivatePaths(const Options &input)
    {
        PS2Runtime::IoPaths paths{};
        paths.elfPath = input.elf;
        paths.elfDirectory = input.elf.parent_path();
        paths.hostRoot = input.hostRoot;
        paths.mcRoot = input.mcRoot;
        paths.cdRoot = input.cdRoot;
        PS2Runtime::setIoPaths(paths);
        const auto &actual = PS2Runtime::getIoPaths();
        if (!fs::equivalent(actual.mcRoot, input.mcRoot) || !fs::equivalent(actual.hostRoot, input.hostRoot) ||
            !fs::equivalent(actual.cdRoot, input.cdRoot))
            throw std::runtime_error("Runtime did not retain the explicit private writable mounts");
    }

    void telemetry(PS2Runtime &runtime, Report &report, const std::string &event, const std::string &fields)
    {
        // snapshot() returns a mutex-protected cached publication. Its PC and
        // cycle count are not a new live executor read or a mainloop counter.
        const auto snapshot = runtime.eeScheduler().snapshot();
        const auto running = std::find_if(snapshot.threads.begin(), snapshot.threads.end(), [&](const auto &thread)
                                         { return thread.id == snapshot.runningThreadId; });
        const auto &memory = runtime.memory();
        report.event(event, fields + ",\"snapshot_sequence\":" + std::to_string(snapshot.sequence) +
                     ",\"cached_ee_cycle\":" + std::to_string(snapshot.eeCycle) +
                     ",\"pc_source\":\"cached_ee_snapshot\",\"cached_pc\":" +
                     (running == snapshot.threads.end() ? "null" : std::to_string(running->pc)) +
                     ",\"vsync_tick\":" + std::to_string(memory.gs().vsyncTick.load(std::memory_order_acquire)) +
                     ",\"dma_starts\":" + std::to_string(memory.dmaStartCount()) +
                     ",\"gif_copies\":" + std::to_string(memory.gifCopyCount()) +
                     ",\"gs_writes\":" + std::to_string(memory.gsWriteCount()) +
                     ",\"vif_writes\":" + std::to_string(memory.vifWriteCount()));
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && std::string(argv[1]) == "--help")
    {
        std::cout << "--elf <private absolute ELF> --cd-root <absolute read source> --sandbox <prepared private write-root> "
                     "--budget-ms <1..600000; native-module research up to 3600000> --report <new absolute JSONL below sandbox> [--hidden | --visible]\n"
                     "Cards: sandbox/mc0; host: sandbox/host. Budget is cooperative; parent must enforce a hard deadline.\n";
        return 0;
    }
    std::unique_ptr<Report> report;
    std::unique_ptr<PS2Runtime> runtime;
    std::string stage = "arguments";
    bool initialized = false;
    std::atomic<bool> budgetExpired{false};
    try
    {
        const auto input = options(argc, argv);
        stage = "prepare_private_outputs";
        report = std::make_unique<Report>(input.report);
        fs::create_directories(input.hostRoot);
        fs::create_directories(input.mcRoot);
        mountPrivatePaths(input);
        // This is a path-routing sandbox, not an OS access-control boundary.
        // Parent must protect the CD source and audit NativeHost path access.
        report->event("prepared", "\"elf\":" + jsonString(pathText(input.elf)) + ",\"cd_root\":" + jsonString(pathText(input.cdRoot)) +
                      ",\"host_root\":" + jsonString(pathText(input.hostRoot)) + ",\"mc_root\":" + jsonString(pathText(input.mcRoot)) +
                      ",\"budget_ms\":" + std::to_string(input.budgetMs) +
                      ",\"budget_scope\":\"run_only\",\"hard_timeout_enforced\":false,\"hidden\":" +
                      std::string(input.visible ? "false" : "true") + ",\"boot_success\":false"
                      ",\"runner_enforces_cd_read_only\":false,\"runner_enforces_os_sandbox\":false");
        stage = "initialize";
        runtime = std::make_unique<PS2Runtime>();
        runtime->setMissingFunctionPolicy(PS2Runtime::MissingFunctionPolicy::Stop);
        if (!runtime->initialize("Ape Escape 3 | bounded runtime research"))
            throw std::runtime_error("Runtime initialize returned false");
        initialized = true;
        if (!IsWindowReady() || !IsWindowState(FLAG_WINDOW_HIDDEN))
            throw std::runtime_error("Runtime did not create the required hidden window; check runtime_hidden.patch/build definition");
        if (input.visible)
        {
            // Window owner thread, before guest execution or input sampling.
            ClearWindowState(FLAG_WINDOW_HIDDEN);
            if (IsWindowState(FLAG_WINDOW_HIDDEN))
                throw std::runtime_error("Visible diagnostic requested but the window remained hidden");
        }
        stage = "load_elf";
        bool loaded = false;
        try { loaded = runtime->loadELF(input.elf.string()); }
        catch (...) { mountPrivatePaths(input); throw; }
        // loadELF unconditionally resets hostRoot/cdRoot/mcRoot from the ELF.
        // Restore and verify the explicit private mounts before any run().
        mountPrivatePaths(input);
        if (!loaded)
            throw std::runtime_error("Runtime loadELF returned false");
        if (g_ps2RecompiledFunctionTableSlotCount == 0 ||
            std::none_of(g_ps2RecompiledFunctionTable, g_ps2RecompiledFunctionTable + g_ps2RecompiledFunctionTableSlotCount,
                         [](auto function) { return function != nullptr; }))
            throw std::runtime_error("Empty generated registry; upstream placeholder is not a game-code binding");
#if defined(PS2X_RESEARCH_BOOT2_ARGUMENT) && PS2X_RESEARCH_BOOT2_ARGUMENT
        // Nach loadELF/mountPrivatePaths, vor run(): per-Runtime-Instanz, ohne Prozessglobal.
        if (!input.boot2.empty())
            runtime->setEeBootArguments({input.boot2});
#endif
#if defined(PS2X_RESEARCH_COLD_IOP_BOOT) && PS2X_RESEARCH_COLD_IOP_BOOT
        if (!input.coldIopModule.empty())
        {
            stage = "configure_cold_iop";
            const auto profile = input.coldIopCdvd ? ae3::research::kColdIopCdvdProfile : ae3::research::kColdIopProfile;
            PS2IopTransport::configureColdIopBoot(runtime.get(), profile, input.coldIopModule);
            if (!PS2IopTransport::coldIopBootConfigured(runtime.get()))
                throw std::runtime_error("Cold IOP profile configuration was not retained");
        }
#endif
        telemetry(*runtime, *report, "before_run", "\"missing_function_policy\":\"Stop\""
#if defined(PS2X_RESEARCH_BOOT2_ARGUMENT) && PS2X_RESEARCH_BOOT2_ARGUMENT
                  ",\"boot2_set\":" + std::string(input.boot2.empty() ? "false" : "true") +
                  (input.boot2.empty() ? std::string() : ",\"boot2\":" + jsonString(input.boot2))
#endif
#if defined(PS2X_RESEARCH_COLD_IOP_BOOT) && PS2X_RESEARCH_COLD_IOP_BOOT
                  + std::string(",\"cold_iop_profile_configured\":") + std::string(input.coldIopModule.empty() ? "false" : "true") +
                  (input.coldIopModule.empty() ? std::string() : ",\"cold_iop_profile\":" +
                   jsonString(std::string(input.coldIopCdvd ? ae3::research::kColdIopCdvdProfile : ae3::research::kColdIopProfile)) +
                   ",\"cold_iop_cdvd\":" + std::string(input.coldIopCdvd ? "true" : "false") +
                   ",\"cold_iop_module\":" + jsonString(input.coldIopModule))
#endif
        );
        stage = "run";
        std::exception_ptr timerFailure;
        {
            std::jthread timer([&](std::stop_token stop)
                              {
                try
                {
                    std::mutex mutex;
                    std::unique_lock lock(mutex);
                    std::condition_variable_any wake;
                    wake.wait_for(lock, stop, std::chrono::milliseconds(input.budgetMs), [] { return false; });
                    if (stop.stop_requested()) return;
                    budgetExpired.store(true, std::memory_order_release);
                    runtime->requestStop();
                    report->event("cooperative_stop_requested", "\"budget_expired\":true,\"hard_timeout_enforced\":false");
                    // run()/scheduler reset their stop flags during startup.
                    // Repeat only cooperative requests, never terminate a thread.
                    while (!stop.stop_requested())
                    {
                        wake.wait_for(lock, stop, std::chrono::milliseconds(25), [] { return false; });
                        if (!stop.stop_requested()) runtime->requestStop();
                    }
                }
                catch (...)
                {
                    timerFailure = std::current_exception();
                    try { runtime->requestStop(); } catch (...) {}
                } });
            runtime->run(); // Real hardware/state/presentation phases remain active.
            timer.request_stop();
            timer.join();
        }
        if (timerFailure) std::rethrow_exception(timerFailure);
        const bool expired = budgetExpired.load(std::memory_order_acquire);
        const int exitCode = expired ? 124 : 72;
        telemetry(*runtime, *report, "finished", "\"status\":" + jsonString(expired ? "budget_observed_stop" : "runtime_return_unclassified") +
                  ",\"budget_expired\":" + (expired ? "true" : "false") + ",\"exit_code\":" + std::to_string(exitCode) +
                  ",\"boot_success\":false,\"hard_timeout_enforced\":false");
        // Even a normal run() return proves no success: stock missing-target
        // Stop and swallowed thread failures have no public failure query.
        return exitCode;
    }
    catch (...)
    {
        std::string message = "Unknown C++ exception";
        try { throw; } catch (const std::exception &error) { message = error.what(); } catch (...) {}
        const int exitCode = stage == "arguments" ? 64 : 70;
        const std::string fields = "\"stage\":" + jsonString(stage) + ",\"error\":" + jsonString(message) +
                                   ",\"exit_code\":" + std::to_string(exitCode) + ",\"boot_success\":false";
        try
        {
            if (report && runtime && initialized) telemetry(*runtime, *report, "failed", fields);
            else if (report) report->event("failed", fields);
        }
        catch (...) {} // stderr below remains a nonzero fallback if reporting failed.
        std::cerr << "{\"event\":\"runner_failure\"," << fields << "}\n";
        return exitCode;
    }
}
