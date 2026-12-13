#pragma once

// Private NoCard research observation; no GS/device/cache operation belongs here.
#include "gs_nocard_trace.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>

namespace gs_nocard_snapshot
{
    inline std::mutex hostMutex;
    inline std::filesystem::path configuredHost;
    inline bool outputDirectoryChosen = false, mountChanged = false;

    inline bool enabled() noexcept
    {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
        static const bool value = [] {
            const char *flag = std::getenv("PS2X_RESEARCH_GS_NOCARD_SNAPSHOT");
            return flag && flag[0] == '1' && flag[1] == '\0';
        }();
        return value && gs_nocard_trace::enabled();
#else
        return false;
#endif
    }

    // Supplied by the existing normalized private-mount setter, not queried by GS.
    inline void configureHost(const std::filesystem::path &host) noexcept
    {
        if (!enabled()) return;
        try
        {
            std::lock_guard<std::mutex> lock(hostMutex);
            if (outputDirectoryChosen && configuredHost != host) mountChanged = true;
            configuredHost = host;
        }
        catch (...) { }
    }

    inline const std::filesystem::path &directory()
    {
        static const std::filesystem::path result = [] {
            namespace fs = std::filesystem;
            std::lock_guard<std::mutex> lock(hostMutex);
            const auto host = configuredHost;
            if (!host.is_absolute() || host.filename() != "host" || !fs::is_directory(host))
                throw std::runtime_error("NoCard snapshot requires private sandbox/host");
            const auto sandbox = fs::canonical(host.parent_path());
            if (sandbox.empty() || sandbox == sandbox.root_path() ||
                !fs::equivalent(sandbox, fs::canonical(host).parent_path()))
                throw std::runtime_error("Invalid NoCard snapshot sandbox");
            const auto output = sandbox / "gs_nocard_snapshot";
            if (!fs::create_directory(output))
                throw std::runtime_error("NoCard snapshot directory exists; refusing reuse");
            outputDirectoryChosen = true;
            return output;
        }();
        { std::lock_guard<std::mutex> lock(hostMutex);
          if (mountChanged) throw std::runtime_error("NoCard diagnostic mount changed; refusing further output"); }
        return result;
    }

    inline void writeFile(const std::filesystem::path &path, const void *data, size_t bytes)
    {
#ifdef _WIN32
        std::FILE *raw = ::_wfopen(path.c_str(), L"wbx");
#else
        std::FILE *raw = std::fopen(path.c_str(), "wbx");
#endif
        if (!raw) throw std::runtime_error("Cannot exclusively create NoCard snapshot file");
        std::unique_ptr<std::FILE, decltype(&std::fclose)> file(raw, &std::fclose);
        if (std::fwrite(data, 1u, bytes, file.get()) != bytes || std::fflush(file.get()) != 0)
            throw std::runtime_error("Cannot write NoCard snapshot file");
    }

    inline void writeJson(const std::filesystem::path &path, const std::ostringstream &stream)
    {
        const auto text = stream.str();
        writeFile(path, text.data(), text.size());
    }

    struct Presentation
    {
        bool valid = false, preferred = false;
        const void *owner = nullptr;
        uint64_t sequence = 0;
        GSPresentationRequest request{};
        uint32_t width = 0, height = 0, displayFbp = 0, sourceFbp = 0;
    };
    inline std::mutex metadataMutex;
    inline const void *selectedOwner = nullptr;
    inline Presentation latched{};
    inline std::atomic<uint64_t> latchTickets{0};
    inline thread_local Presentation copied{};
    inline std::array<std::atomic<bool>, 3> attempted{};
    inline std::atomic<bool> exportAttempted{false};

    inline void batchJson(std::ostream &o, const GSPrimitiveBatch &batch,
                          const std::array<uint32_t, 2> &cbp)
    {
        const auto &s = batch.state; const auto &c = s.context; const auto &t = c.tex0;
        o << "\"vertex_count\":" << unsigned(batch.vertexCount) << ",\"prim\":[" << unsigned(s.prim.type) << ',' << s.prim.iip << ',' << s.prim.tme
          << ',' << s.prim.fge << ',' << s.prim.abe << ',' << s.prim.aa1 << ',' << s.prim.fst
          << ',' << s.prim.ctxt << ',' << s.prim.fix << "],\"tex0\":[" << t.tbp0
          << ',' << unsigned(t.tbw) << ',' << unsigned(t.psm) << ',' << unsigned(t.tw) << ',' << unsigned(t.th)
          << ',' << unsigned(t.tcc) << ',' << unsigned(t.tfx) << ',' << t.cbp << ',' << unsigned(t.cpsm)
          << ',' << unsigned(t.csm) << ',' << unsigned(t.csa) << ',' << unsigned(t.cld)
          << "],\"tex1\":" << c.tex1 << ",\"test\":" << c.test << ",\"alpha\":" << c.alpha
          << ",\"frame\":[" << c.frame.fbp << ',' << c.frame.fbw << ',' << unsigned(c.frame.psm) << ',' << c.frame.fbmsk
          << "],\"zbuf\":[" << c.zbuf.zbp << ',' << unsigned(c.zbuf.psm) << ',' << c.zbuf.zmask
          << "],\"scissor\":[" << c.scissor.x0 << ',' << c.scissor.y0 << ',' << c.scissor.x1 << ',' << c.scissor.y1
          << "],\"xyoffset\":[" << c.xyoffset.ofx << ',' << c.xyoffset.ofy << "],\"clamp\":" << c.clamp
          << ",\"fba\":" << c.fba << ",\"pabe\":" << s.pabe << ",\"scanmsk\":" << s.scanmsk
          << ",\"colclamp\":" << s.colclamp << ",\"texa\":[" << unsigned(s.texa.ta0) << ',' << s.texa.aem << ',' << unsigned(s.texa.ta1)
          << "],\"texclut\":[" << unsigned(s.texclut.cbw) << ',' << unsigned(s.texclut.cou) << ',' << s.texclut.cov
          << "],\"texture_size\":[" << s.textureWidth << ',' << s.textureHeight << "],\"linear\":" << s.linearFilter
          << ",\"clut_cbp\":[" << cbp[0] << ',' << cbp[1] << "],\"vertices\":[";
        for (unsigned i = 0; i < batch.vertexCount; ++i)
        {
            const auto &v = batch.vertices[i];
            if (i) o << ',';
            o << "{\"xyz\":["; gs_nocard_trace::number(o, v.x); o << ',';
            gs_nocard_trace::number(o, v.y); o << ','; gs_nocard_trace::number(o, v.z);
            o << "],\"uv_12_4\":[" << v.u << ',' << v.v << "],\"stq\":[";
            gs_nocard_trace::number(o, v.s); o << ','; gs_nocard_trace::number(o, v.t); o << ',';
            gs_nocard_trace::number(o, v.q);
            o << "],\"rgba\":[" << unsigned(v.r) << ',' << unsigned(v.g) << ',' << unsigned(v.b) << ',' << unsigned(v.a)
              << "],\"fog\":" << unsigned(v.fog) << '}';
        }
        o << ']';
    }

    inline void preDraw(const GSPrimitiveBatch &batch, const std::array<uint16_t, 512> &clut,
                        const std::array<uint32_t, 2> &cbp, const uint8_t *vram, uint32_t size) noexcept
    {
        if (!enabled()) return;
        const auto current = gs_nocard_trace::current;
        if (!current.backend || !current.draw || current.ordinal != 1 || current.kind >= 3 ||
            !vram || size != 4u * 1024u * 1024u) return;
        if (attempted[current.kind].exchange(true, std::memory_order_relaxed)) return;
        try
        {
            {
                std::lock_guard<std::mutex> lock(metadataMutex);
                if (selectedOwner && selectedOwner != current.owner) return;
                selectedOwner = current.owner;
            }
            const auto stem = "draw_" + std::to_string(current.draw) + "_kind_" + std::to_string(current.kind);
            const auto output = directory();
            // Submit already owns the backend mutex. Read existing backing bytes only.
            writeFile(output / (stem + ".vram.bin"), vram, size);
            std::array<uint8_t, 1024> words{};
            for (size_t i = 0; i < clut.size(); ++i)
            {
                words[i * 2] = static_cast<uint8_t>(clut[i]);
                words[i * 2 + 1] = static_cast<uint8_t>(clut[i] >> 8);
            }
            writeFile(output / (stem + ".clut_u16le.bin"), words.data(), words.size());
            std::ostringstream o;
            o << "{\"schema\":1,\"scope\":\"pre_draw\",\"draw\":" << current.draw
              << ",\"owner\":\"" << current.owner << "\",\"candidate_kind\":" << current.kind
              << ",\"admission_tick\":" << current.tick << ",\"admission_tick_known\":" << current.tickKnown
              << ",\"vram_bytes\":" << size << ",\"clut_bytes\":1024,\"texture_page_cache_dumped\":false,\"batch\":{";
            batchJson(o, batch, cbp);
            o << "},\"same_as_export_frame_proven\":false}\n";
            writeJson(output / (stem + ".json"), o);
        }
        catch (const std::exception &e)
        {
            try { std::osyncstream(std::cerr) << "[gs:nocard-snapshot] pre_draw_failed kind=" << current.kind << " " << e.what() << '\n'; } catch (...) { }
        }
        catch (...) { }
    }

    // Both calls below execute inside GS's existing presentation mutex. No pixel copy.
    inline void rememberLatched(const void *owner, const GSPresentationRequest &request,
                                uint32_t width, uint32_t height, uint32_t displayFbp,
                                uint32_t sourceFbp, bool preferred, bool valid) noexcept
    {
        if (!enabled()) return;
        const uint64_t ticket = latchTickets.fetch_add(1, std::memory_order_relaxed) + 1;
        try
        {
            std::lock_guard<std::mutex> lock(metadataMutex);
            if (selectedOwner != owner) return;
            latched.owner = owner; latched.request = request; latched.sequence = ticket;
            latched.width = width; latched.height = height; latched.displayFbp = displayFbp;
            latched.sourceFbp = sourceFbp; latched.preferred = preferred; latched.valid = valid;
        }
        catch (...) { }
    }

    inline void clearCopied() noexcept { if (enabled()) copied = {}; }

    inline void rememberCopied(const void *owner) noexcept
    {
        if (!enabled()) return;
        try
        {
            std::lock_guard<std::mutex> lock(metadataMutex);
            copied = latched.owner == owner && latched.sequence == latchTickets.load(std::memory_order_relaxed)
                         ? latched : Presentation{};
        }
        catch (...) { copied = {}; }
    }

    inline void exportBinding(const void *owner, bool exported, uint32_t width, uint32_t height,
                              uint32_t displayFbp, uint32_t sourceFbp, bool preferred,
                              uint64_t observedStopTick) noexcept
    {
        if (!enabled() || exportAttempted.exchange(true, std::memory_order_relaxed)) return;
        try
        {
            bool selected = false;
            { std::lock_guard<std::mutex> lock(metadataMutex); selected = selectedOwner == owner; }
            if (!selected) return;
            const auto c = copied;
            const bool known = exported && c.valid && c.owner == owner && c.width == width && c.height == height &&
                c.displayFbp == displayFbp && c.sourceFbp == sourceFbp && c.preferred == preferred;
            std::ostringstream o;
            o << "{\"schema\":1,\"scope\":\"existing_export_after_join\",\"owner\":\"" << owner
              << "\",\"png_exported\":" << exported << ",\"copied_latch_binding_known\":" << known
              << ",\"observed_stop_tick\":" << observedStopTick << ",\"width\":" << width << ",\"height\":" << height
              << ",\"display_fbp\":" << displayFbp << ",\"source_fbp\":" << sourceFbp << ",\"preferred\":" << preferred;
            if (known)
            {
                const auto &r = c.request;
                o << ",\"latch_sequence\":" << c.sequence << ",\"presentation_request_tick\":" << r.vsyncTick
                  << ",\"presentation_odd_field_from_tick\":" << (r.vsyncTick & 1u)
                  << ",\"pmode\":" << r.pmode << ",\"smode2\":" << r.smode2
                  << ",\"dispfb1\":" << r.dispfb1 << ",\"display1\":" << r.display1
                  << ",\"dispfb2\":" << r.dispfb2 << ",\"display2\":" << r.display2
                  << ",\"bgcolor\":" << r.bgcolor;
            }
            o << ",\"same_as_pre_draw_snapshot_proven\":false,\"additional_readback\":false}\n";
            writeJson(directory() / "export_binding.json", o);
        }
        catch (const std::exception &e)
        {
            try { std::osyncstream(std::cerr) << "[gs:nocard-snapshot] export_binding_failed " << e.what() << '\n'; } catch (...) { }
        }
        catch (...) { }
    }
}
