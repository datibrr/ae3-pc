#pragma once

// Private, default-off recording of one bounded backend interval. This is not
// a guest save state or an alternate renderer; no guest bytes are modified.
#include "gs_pixel_witness.h"
#include <cerrno>
#include <fstream>
#include <limits>

namespace gs_frame_capture
{
    enum class Kind : uint32_t
    {
        Submit = 1, Clut, Transfer, Upload, TextureFlush, Reset,
        Clear, Write, Consume, Flush, Sync, Present
    };
    struct ClutArgs { GSTex0Reg tex0; GSTexClutReg texclut; };
    struct ClearArgs { GSContext context; uint32_t rgba; };
    struct ConsumeArgs { uint32_t capacity, hasDestination; };
    struct StateView
    {
        const uint8_t *vram;
        uint32_t vramBytes;
        const std::array<uint16_t, 512> &clut;
        const std::array<uint32_t, 2> &cbp;
        const GSMem::TexturePageCache &cache;
        const GSTransferCommand &transfer;
        const GSTransferSnapshot &progress;
        const std::vector<uint8_t> &readback;
        size_t readPosition;
    };
    constexpr uint64_t kMaxBytes = 256u * 1024u * 1024u;
    constexpr uint32_t kMaxEvents = 100000u;
    inline uint64_t configuredTick() noexcept
    {
        static const uint64_t tick = [] {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            const char *text = std::getenv("PS2X_RESEARCH_GS_FRAME_CAPTURE");
            if (text && *text && gs_pixel_witness::enabled())
            {
                uint64_t value = 0;
                for (; *text; ++text)
                {
                    if (*text < '0' || *text > '9' || value > (UINT64_MAX - (*text - '0')) / 10u)
                        return UINT64_MAX;
                    value = value * 10u + (*text - '0');
                }
                return value;
            }
#endif
            return UINT64_MAX;
        }();
        return tick;
    }
    struct EnvironmentGuard
    {
        std::fenv_t environment{};
        unsigned mxcsr = _mm_getcsr();
        int savedErrno = errno;
        bool valid = std::fegetenv(&environment) == 0;
        ~EnvironmentGuard()
        {
            if (valid) std::fesetenv(&environment);
            _mm_setcsr(mxcsr);
            errno = savedErrno;
        }
    };
    inline std::mutex mutex;
    inline const void *owner = nullptr;
    inline std::filesystem::path output;
    inline std::unique_ptr<std::FILE, decltype(&std::fclose)> stream(nullptr, &std::fclose);
    inline uint64_t eventBytes = 0;
    inline uint32_t events = 0;
    inline bool finished = false, failed = false;

    inline void fail() noexcept
    {
        failed = true;
        stream.reset();
        std::fprintf(stderr, "[GSFrameCapture] incomplete: observation guard/output failed; renderer continues unchanged\n");
    }
    inline void checked(bool condition)
    {
        if (!condition) throw std::runtime_error("bounded GS frame capture");
    }
    inline void snapshot(const char *phase, const StateView &state)
    {
        using gs_pixel_witness::writeFile;
        checked(state.vram && state.vramBytes == (4u << 20) &&
                state.readback.size() <= (16u << 20) && state.readPosition <= state.readback.size());
        const auto stem = output / phase;
        writeFile(stem.string() + ".vram", state.vram, state.vramBytes);
        writeFile(stem.string() + ".clut", state.clut.data(), sizeof(state.clut));
        writeFile(stem.string() + ".cbp", state.cbp.data(), sizeof(state.cbp));
        writeFile(stem.string() + ".cache", &state.cache, sizeof(state.cache));
        writeFile(stem.string() + ".transfer", &state.transfer, sizeof(state.transfer));
        writeFile(stem.string() + ".progress", &state.progress, sizeof(state.progress));
        writeFile(stem.string() + ".readback", state.readback.data(), state.readback.size());
        const uint64_t position = state.readPosition;
        writeFile(stem.string() + ".position", &position, sizeof(position));
    }
    inline void append(Kind kind, const void *data, uint32_t size, const EnvironmentGuard &environment)
    {
        checked(environment.valid && stream && (size == 0 || data));
        constexpr uint32_t prefixBytes = 8u + sizeof(std::fenv_t) + sizeof(unsigned);
        checked(events < kMaxEvents && eventBytes + prefixBytes + size <= kMaxBytes);
        const uint32_t header[2]{static_cast<uint32_t>(kind), size};
        checked(std::fwrite(header, 1, sizeof(header), stream.get()) == sizeof(header));
        checked(std::fwrite(&environment.environment, 1, sizeof(environment.environment), stream.get()) == sizeof(environment.environment));
        checked(std::fwrite(&environment.mxcsr, 1, sizeof(environment.mxcsr), stream.get()) == sizeof(environment.mxcsr));
        if (size) checked(std::fwrite(data, 1, size, stream.get()) == size);
        eventBytes += prefixBytes + size;
        ++events;
    }
    inline void event(const void *backend, Kind kind, const void *data = nullptr, uint32_t size = 0) noexcept
    {
        if (configuredTick() == UINT64_MAX) return;
        EnvironmentGuard environment;
        try
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!failed && !finished && owner == backend) append(kind, data, size, environment);
        }
        catch (...) { fail(); }
    }
    template<class T> inline void event(const void *backend, Kind kind, const T &value) noexcept
    {
        static_assert(std::is_trivially_copyable_v<T>);
        event(backend, kind, &value, sizeof(value));
    }
    inline void submit(const void *backend, const GSPrimitiveBatch &batch, const StateView &state) noexcept
    {
        const uint64_t target = configuredTick();
        if (target == UINT64_MAX) return;
        EnvironmentGuard environment;
        try
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (failed || finished) return;
            const auto current = gs_pixel_witness::current;
            if (!owner)
            {
                if (!current.known || !current.owner || current.tick != target) return;
                checked(environment.valid);
                // configureHost is established by the existing private I/O mount.
                const auto host = gs_pixel_witness::hostRoot;
                checked(host.is_absolute() && host.filename() == "host" && std::filesystem::is_directory(host));
                const auto sandbox = std::filesystem::canonical(host.parent_path());
                checked(sandbox != sandbox.root_path() &&
                        std::filesystem::equivalent(sandbox, std::filesystem::canonical(host).parent_path()));
                output = sandbox / "gs_frame_capture";
                checked(std::filesystem::create_directory(output));
                snapshot("pre", state);
#ifdef _WIN32
                stream.reset(::_wfopen((output / "events.bin").c_str(), L"wbx"));
#else
                stream.reset(std::fopen((output / "events.bin").c_str(), "wbx"));
#endif
                checked(bool(stream));
                owner = backend;
            }
            if (owner != backend) return;
            if (current.known && current.tick > target)
            {
                checked(current.tick == target + 1u);
                snapshot("post", state);
                checked(std::fflush(stream.get()) == 0);
                stream.reset();
                std::ostringstream report;
                report << "{\"complete\":true,\"schema\":1,\"start_observed_vsync\":" << target
                       << ",\"end_observed_vsync\":" << current.tick
                       << ",\"event_count\":" << events << ",\"event_bytes\":" << eventBytes
                       << ",\"fenv_bytes\":" << sizeof(std::fenv_t)
                       << ",\"image_generation_tick_known\":false,\"guest_writes\":0}\n";
                gs_pixel_witness::json(output / "complete.json", report);
                finished = true;
                std::fprintf(stderr, "[GSFrameCapture] complete: events=%u bytes=%llu\n", events, static_cast<unsigned long long>(eventBytes));
                return;
            }
            append(Kind::Submit, &batch, sizeof(batch), environment);
        }
        catch (...) { fail(); }
    }
}
