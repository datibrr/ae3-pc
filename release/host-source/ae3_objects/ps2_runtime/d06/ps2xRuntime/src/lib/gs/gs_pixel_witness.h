#pragma once

// Private, bounded observation only. No raster, texture resolution or device writes.
#include "runtime/gs/gs_types.h"
#include "runtime/gs/gs_texture_page_cache.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cfenv>
#include <xmmintrin.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <type_traits>

namespace gs_pixel_witness
{
    static_assert(std::is_trivially_copyable_v<GSPrimitiveBatch> && sizeof(GSPrimitiveBatch) == 312u);
    static_assert(sizeof(GSVertex) == 40u && offsetof(GSPrimitiveBatch, state) == 128u);
    static_assert(std::is_trivially_copyable_v<GSPresentationRequest> && sizeof(GSPresentationRequest) == 120u);
    static_assert(std::is_trivially_copyable_v<GSMem::TexturePageCache>);
    static_assert(std::is_standard_layout_v<GSMem::TexturePageCache>);
    static_assert(sizeof(GSMem::TexturePageCache) == 8256u && alignof(GSMem::TexturePageCache) == 64u);

    constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;
    constexpr size_t kCacheBaseOffset = GSMem::TexturePageCache::kPageSize;
    struct Config { bool enabled = false; uint64_t first = 0, last = 0; uint32_t x = 0, y = 0, fbp = 0, mode = 0; };

    // Six decimal fields: first:last:x:y:frameBasePages:mode (0 triangle, 1 sprite, 2 either).
    inline Config parse(const char *text) noexcept
    {
        Config c{};
        if (!text) return c;
        uint64_t v[6]{};
        for (unsigned i = 0; i < 6; ++i)
        {
            if (*text < '0' || *text > '9') return c;
            do
            {
                const unsigned d = static_cast<unsigned>(*text++ - '0');
                if (v[i] > (UINT64_MAX - d) / 10u) return c;
                v[i] = v[i] * 10u + d;
            } while (*text >= '0' && *text <= '9');
            if (i != 5 ? *text++ != ':' : *text != '\0') return c;
        }
        if (v[0] > v[1] || v[1] - v[0] > 15u || v[2] > 2047u || v[3] > 2047u || v[4] > 511u || v[5] > 2u) return c;
        c.enabled = true; c.first = v[0]; c.last = v[1]; c.x = static_cast<uint32_t>(v[2]);
        c.y = static_cast<uint32_t>(v[3]); c.fbp = static_cast<uint32_t>(v[4]); c.mode = static_cast<uint32_t>(v[5]);
        return c;
    }
    inline const Config &config() noexcept
    {
        static const Config c = [] {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            const char *flag = std::getenv("PS2X_RESEARCH_GS_PIXEL_WITNESS");
            if (flag && flag[0] == '1' && flag[1] == '\0') return parse(std::getenv("PS2X_RESEARCH_GS_PIXEL_SPEC"));
#endif
            return Config{};
        }();
        return c;
    }
    inline bool enabled() noexcept { return config().enabled; }
    inline bool inWindow(uint64_t tick) noexcept { const auto &c = config(); return c.enabled && tick >= c.first && tick <= c.last; }

    // Reconstruct the exact original unsigned 16.4 XYZ without any observer FP operation.
    inline bool fixed16(const float &value, int64_t &result) noexcept
    {
        uint32_t bits = 0; std::memcpy(&bits, &value, sizeof(bits));
        if (bits == 0u) { result = 0; return true; }
        const uint32_t exponent = (bits >> 23u) & 255u;
        if ((bits >> 31u) || exponent < 123u || exponent > 138u) return false;
        const uint32_t mantissa = (bits & 0x7fffffu) | 0x800000u;
        const unsigned shift = 146u - exponent;
        if ((mantissa & ((1u << shift) - 1u)) != 0u) return false;
        result = mantissa >> shift;
        return result <= 65535;
    }
    inline bool matches(const GSPrimitiveBatch &batch, const Config &c) noexcept
    {
        if (!c.enabled || batch.state.context.frame.fbp != c.fbp) return false;
        const auto &ctx = batch.state.context;
        if (c.x < ctx.scissor.x0 || c.x > ctx.scissor.x1 || c.y < ctx.scissor.y0 || c.y > ctx.scissor.y1) return false;
        const auto type = batch.state.prim.type;
        const bool sprite = type == GS_PRIM_SPRITE && batch.vertexCount == 2u;
        const bool triangle = (type == GS_PRIM_TRIANGLE || type == GS_PRIM_TRISTRIP || type == GS_PRIM_TRIFAN) && batch.vertexCount == 3u;
        if ((!sprite && !triangle) || (sprite && c.mode == 0u) || (triangle && c.mode == 1u)) return false;
        int64_t x[3]{}, y[3]{};
        for (unsigned i = 0; i < batch.vertexCount; ++i)
        {
            if (!fixed16(batch.vertices[i].x, x[i]) || !fixed16(batch.vertices[i].y, y[i])) return false;
            x[i] -= static_cast<int64_t>(ctx.xyoffset.ofx >> 4u) * 16;
            y[i] -= static_cast<int64_t>(ctx.xyoffset.ofy >> 4u) * 16;
        }
        if (sprite)
        {
            // DrawSprite truncates positive original XYZ before subtracting integer XYOFFSET.
            // Division here must precede subtraction for a negative screen coordinate.
            int64_t sx[2]{}, sy[2]{};
            for (unsigned i = 0; i < 2; ++i)
            {
                sx[i] = (x[i] + static_cast<int64_t>(ctx.xyoffset.ofx >> 4u) * 16) / 16 - (ctx.xyoffset.ofx >> 4u);
                sy[i] = (y[i] + static_cast<int64_t>(ctx.xyoffset.ofy >> 4u) * 16) / 16 - (ctx.xyoffset.ofy >> 4u);
            }
            const int64_t left = std::min(sx[0], sx[1]), top = std::min(sy[0], sy[1]);
            const int64_t right = left + std::max<int64_t>(1, std::max(sx[0], sx[1]) - left) - 1;
            const int64_t bottom = top + std::max<int64_t>(1, std::max(sy[0], sy[1]) - top) - 1;
            return c.x >= left && c.x <= right && c.y >= top && c.y <= bottom;
        }
        const int64_t px = static_cast<int64_t>(c.x) * 16 + 8, py = static_cast<int64_t>(c.y) * 16 + 8;
        const int64_t area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
        if (!area) return false;
        const int64_t magnitude = area < 0 ? -area : area;
        // Conservative interior only; selection does not assert that alpha/Z tests will store.
        const int64_t margin = std::max<int64_t>(1024, magnitude / 10000 + 1);
        for (unsigned i = 0; i < 3; ++i)
        {
            const unsigned j = (i + 1) % 3;
            const int64_t edge = (x[j] - x[i]) * (py - y[i]) - (y[j] - y[i]) * (px - x[i]);
            if ((area < 0 ? -edge : edge) <= margin) return false;
        }
        return true;
    }

    struct Current { const void *owner = nullptr; uint64_t tick = 0; bool known = false; };
    inline thread_local Current current{};
    struct DrawScope
    {
        Current previous{};
        DrawScope(const void *owner, uint64_t tick, bool known) noexcept : previous(current)
        { if (enabled()) current = {owner, tick, known}; }
        ~DrawScope() { current = previous; }
    };
    inline std::mutex mutex;
    inline std::filesystem::path hostRoot, outputRoot;
    inline bool chosen = false, failed = false;
    inline const void *selectedOwner = nullptr, *selectedBackend = nullptr;
    inline uint32_t attempts = 0, markerCount = 0;
    inline uint64_t latchSequence = 0, copiedSequence = 0;
    inline const void *latchOwner = nullptr;
    inline bool latchSelected = false;

    inline void fail() noexcept
    {
        if (!failed) std::fprintf(stderr, "[GSPixelWitness] stopped: diagnostic output/guard failure; renderer unchanged\n");
        failed = true;
    }
    inline void configureHost(const std::filesystem::path &host) noexcept
    {
        if (!enabled()) return;
        try { std::lock_guard<std::mutex> lock(mutex); if (chosen && hostRoot != host) { fail(); return; } hostRoot = host; }
        catch (...) { }
    }
    inline const std::filesystem::path &directory()
    {
        if (!chosen)
        {
            namespace fs = std::filesystem;
            if (!hostRoot.is_absolute() || hostRoot.filename() != "host" || !fs::is_directory(hostRoot)) throw std::runtime_error("pixel host");
            const auto sandbox = fs::canonical(hostRoot.parent_path());
            if (sandbox == sandbox.root_path() || !fs::equivalent(sandbox, fs::canonical(hostRoot).parent_path())) throw std::runtime_error("pixel sandbox");
            outputRoot = sandbox / "gs_pixel_witness";
            if (!fs::create_directory(outputRoot)) throw std::runtime_error("pixel output exists");
            chosen = true;
        }
        return outputRoot;
    }
    inline void writeFile(const std::filesystem::path &path, const void *data, size_t bytes)
    {
#ifdef _WIN32
        std::FILE *raw = ::_wfopen(path.c_str(), L"wbx");
#else
        std::FILE *raw = std::fopen(path.c_str(), "wbx");
#endif
        if (!raw) throw std::runtime_error("pixel create");
        std::unique_ptr<std::FILE, decltype(&std::fclose)> file(raw, &std::fclose);
        if (std::fwrite(data, 1, bytes, file.get()) != bytes || std::fflush(file.get()) != 0) throw std::runtime_error("pixel write");
    }
    inline void json(const std::filesystem::path &path, const std::ostringstream &s)
    { const auto text = s.str(); writeFile(path, text.data(), text.size()); }

    inline uint32_t cacheBase(const GSMem::TexturePageCache &cache) noexcept
    { uint32_t base = 0; std::memcpy(&base, reinterpret_cast<const uint8_t *>(&cache) + kCacheBaseOffset, sizeof(base)); return base; }
    inline bool cacheValid(uint32_t base) noexcept
    { return base == UINT32_MAX || ((base & 8191u) == 0u && base <= kVramBytes - 8192u); }
    template <typename T> inline uint64_t bits(const T &value) noexcept
    { static_assert(sizeof(T) <= sizeof(uint64_t)); uint64_t raw = 0; std::memcpy(&raw, &value, sizeof(T)); return raw; }
    inline void stage(const char *phase, uint32_t ticket, const GSPrimitiveBatch &batch,
                      const std::array<uint16_t, 512> &clut, const std::array<uint32_t, 2> &cbp,
                      const GSMem::TexturePageCache &cache, const uint8_t *vram)
    {
        std::fenv_t fpEnvironment{};
        if (std::fegetenv(&fpEnvironment) != 0) throw std::runtime_error("pixel fenv read");
        const uint32_t mxcsr = _mm_getcsr();
        const auto stem = "draw_" + std::to_string(ticket) + "_" + phase;
        const auto root = directory();
        writeFile(root / (stem + ".vram.bin"), vram, kVramBytes);
        writeFile(root / (stem + ".clut.bin"), clut.data(), sizeof(clut));
        writeFile(root / (stem + ".cbp.bin"), cbp.data(), sizeof(cbp));
        writeFile(root / (stem + ".cache.bin"), &cache, sizeof(cache));
        writeFile(root / (stem + ".batch.bin"), &batch, sizeof(batch));
        writeFile(root / (stem + ".fenv.bin"), &fpEnvironment, sizeof(fpEnvironment));
        writeFile(root / (stem + ".mxcsr.bin"), &mxcsr, sizeof(mxcsr));
        const auto &c = config();
        std::ostringstream s;
        s << "{\"schema\":1,\"phase\":\"" << phase << "\",\"ticket\":" << ticket
          << ",\"observed_vsync\":" << current.tick << ",\"frame_tick_known\":false,\"owner\":" << reinterpret_cast<uintptr_t>(current.owner)
          << ",\"backend\":" << reinterpret_cast<uintptr_t>(selectedBackend) << ",\"pixel\":[" << c.x << ',' << c.y << "],\"fbp\":" << c.fbp
          << ",\"window\":[" << c.first << ',' << c.last << "],\"mode\":" << c.mode
          << ",\"cache_base\":" << cacheBase(cache) << ",\"cache_valid\":" << (cacheBase(cache) != UINT32_MAX ? "true" : "false")
          << ",\"header_normalized_sha256\":[\"ec42ebfb1d1f20f748ba46510fa6a857fb5cd917405dcf338711a465feb40937\",\"51bef021981a9834cc7bcadc9a4527d3588b058c481212353499e7936d12a3e6\"]"
          << ",\"fenv_bytes\":" << sizeof(fpEnvironment)
          << ",\"layout\":{\"byte_order\":\"little\",\"batch\":312,\"vertex\":40,\"batch_state\":128,\"cache\":8256,\"cache_page\":8192,\"cache_base_offset\":8192,\"cache_align\":64,\"padding_semantic\":false}}\n";
        // Raw frontend values only; never evaluate STQ or floating-point XYZ here.
        std::string text = s.str();
        text.resize(text.size() - 2u); // Append beside the layout object, before the root closing brace.
        std::ostringstream vertices;
        vertices << text << ",\"primitive\":" << unsigned(batch.state.prim.type) << ",\"vertex_count\":" << unsigned(batch.vertexCount) << ",\"vertices_bits\":[";
        for (unsigned i = 0; i < batch.vertexCount; ++i)
        {
            const auto &v = batch.vertices[i];
            if (i) vertices << ',';
            vertices << "{\"xy_f32\":[" << bits(v.x) << ',' << bits(v.y) << "],\"z_f64\":" << bits(v.z)
                     << ",\"stq_f32\":[" << bits(v.s) << ',' << bits(v.t) << ',' << bits(v.q) << "],\"uv_12_4\":[" << v.u << ',' << v.v
                     << "],\"rgba\":[" << unsigned(v.r) << ',' << unsigned(v.g) << ',' << unsigned(v.b) << ',' << unsigned(v.a) << "],\"fog\":" << unsigned(v.fog) << '}';
        }
        vertices << "]}\n";
        json(root / (stem + ".json"), vertices);
    }
    inline uint32_t preDraw(const void *backend, const GSPrimitiveBatch &batch,
                            const std::array<uint16_t, 512> &clut, const std::array<uint32_t, 2> &cbp,
                            const GSMem::TexturePageCache &cache, const uint8_t *vram, uint32_t bytes) noexcept
    {
        if (!enabled() || !current.known || !current.owner || !backend || !inWindow(current.tick) || !vram || bytes != kVramBytes || !matches(batch, config())) return 0;
        try
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (failed || attempts >= 8u || (selectedOwner && selectedOwner != current.owner) || (selectedBackend && selectedBackend != backend)) return 0;
            if (!cacheValid(cacheBase(cache))) { fail(); return 0; }
            selectedOwner = current.owner; selectedBackend = backend;
            const uint32_t ticket = ++attempts; // Failed attempts consume the same finite budget.
            stage("pre", ticket, batch, clut, cbp, cache, vram);
            return ticket;
        }
        catch (...) { std::lock_guard<std::mutex> lock(mutex); fail(); return 0; }
    }
    inline void postDraw(uint32_t ticket, const void *backend, const GSPrimitiveBatch &batch,
                         const std::array<uint16_t, 512> &clut, const std::array<uint32_t, 2> &cbp,
                         const GSMem::TexturePageCache &cache, const uint8_t *vram, uint32_t bytes) noexcept
    {
        if (!ticket) return;
        try
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (failed || backend != selectedBackend || current.owner != selectedOwner || !vram || bytes != kVramBytes || !cacheValid(cacheBase(cache))) { fail(); return; }
            stage("post", ticket, batch, clut, cbp, cache, vram);
            const std::string done = "{\"complete\":true,\"ticket\":" + std::to_string(ticket) + "}\n";
            writeFile(directory() / ("draw_" + std::to_string(ticket) + "_complete.json"), done.data(), done.size());
        }
        catch (...) { std::lock_guard<std::mutex> lock(mutex); fail(); }
    }

    // Called only under the existing presentation mutex. No extra image copy or phase.
    inline void rememberLatched(const void *owner, const GSPresentationRequest &request, uint32_t width, uint32_t height,
                                uint32_t displayFbp, uint32_t sourceFbp, bool preferred, bool valid) noexcept
    {
        if (!enabled()) return;
        try
        {
            std::lock_guard<std::mutex> lock(mutex);
            latchSelected = false;
            if (failed || !owner || !inWindow(request.vsyncTick) || markerCount >= 32u || (selectedOwner && selectedOwner != owner)) return;
            selectedOwner = owner; latchOwner = owner; latchSelected = true; ++latchSequence;
            const auto stem = "handoff_" + std::to_string(++markerCount);
            writeFile(directory() / (stem + ".request.bin"), &request, sizeof(request));
            std::ostringstream s;
            s << "{\"schema\":1,\"event\":\"latched\",\"sequence\":" << latchSequence << ",\"owner\":" << reinterpret_cast<uintptr_t>(owner)
              << ",\"observed_vsync\":" << request.vsyncTick << ",\"frame_tick_known\":false,\"width\":" << width << ",\"height\":" << height
              << ",\"display_fbp\":" << displayFbp << ",\"source_fbp\":" << sourceFbp << ",\"preferred\":" << preferred << ",\"valid\":" << valid << "}\n";
            json(directory() / (stem + ".json"), s);
        }
        catch (...) { std::lock_guard<std::mutex> lock(mutex); fail(); }
    }
    inline void rememberCopied(const void *owner) noexcept
    {
        if (!enabled()) return;
        try
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (failed || !latchSelected || owner != latchOwner || copiedSequence == latchSequence || markerCount >= 32u) return;
            copiedSequence = latchSequence;
            std::ostringstream s;
            s << "{\"schema\":1,\"event\":\"copied\",\"sequence\":" << copiedSequence << ",\"owner\":" << reinterpret_cast<uintptr_t>(owner)
              << ",\"frame_tick_known\":false}\n";
            json(directory() / ("handoff_" + std::to_string(++markerCount) + ".json"), s);
        }
        catch (...) { std::lock_guard<std::mutex> lock(mutex); fail(); }
    }
}
