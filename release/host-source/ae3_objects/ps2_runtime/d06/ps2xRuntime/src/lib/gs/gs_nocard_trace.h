#pragma once

// Private research-only observation. No device/cache operations belong here.
#include "runtime/gs/gs_types.h"
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <syncstream>

namespace gs_nocard_trace
{
    struct Context
    {
        uint64_t draw = 0, tick = 0;
        const void *owner = nullptr;
        unsigned kind = 0, ordinal = 0, samples = 0, stores = 0;
        uint32_t psm = 0, base = 0, width = 0, u = 0, v = 0, index = 0;
        bool tickKnown = false, backend = false, texturePoint = false;
    };
    inline thread_local Context current{};
    inline std::array<std::atomic<unsigned>, 3> budgets{};
    inline std::atomic<uint64_t> nextDraw{0};

    inline bool enabled() noexcept
    {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
        static const bool value = [] {
            const char *flag = std::getenv("PS2X_RESEARCH_GS_NOCARD_TRACE");
            return flag && flag[0] == '1' && flag[1] == '\0';
        }();
        return value;
#else
        return false;
#endif
    }

    template <typename Writer> inline void record(const char *event, Writer writer) noexcept
    {
        try
        {
            std::osyncstream out(std::cerr);
            out << "[gs:nocard] {\"event\":\"" << event << "\",\"draw\":" << current.draw
                << ",\"owner\":\"" << current.owner << "\",\"vsync_tick\":" << current.tick
                << ",\"vsync_known\":" << current.tickKnown << ",\"candidate_kind\":" << current.kind;
            writer(out);
            out << "}\n";
        }
        catch (...) { } // Observation failure must not change guest/device control flow.
    }

    inline void number(std::ostream &out, double value)
    {
        if (std::isfinite(value)) out << std::setprecision(17) << value;
        else out << "null";
    }

    class DrawScope
    {
        Context previous{};
        bool changed = false;
    public:
        DrawScope(const GSPrimitiveBatch &batch, const void *owner, uint64_t tick, bool known) noexcept
        {
            if (!enabled()) return;
            previous = current;
            changed = true;
            current = {};
            const auto &s = batch.state;
            const auto &t = s.context.tex0;
            if (batch.vertexCount != 3 || s.prim.type != GS_PRIM_TRISTRIP ||
                !s.prim.tme || !s.prim.fst || !s.prim.abe || s.prim.ctxt || t.psm != 19 || t.tbw != 2)
                return;
            unsigned kind = 3;
            if (t.tw == 6 && t.th == 6) kind = 2;
            if (t.tw == 7 && t.th == 7)
            {
                bool upper = true, lower = true;
                for (const auto &v : batch.vertices)
                {
                    upper = upper && v.v >= 16 && v.v <= 496;
                    lower = lower && v.v >= 528 && v.v <= 1008;
                }
                if (upper) kind = 0;
                if (lower) kind = 1;
            }
            if (kind == 3) return;
            for (const auto &v : batch.vertices)
            {
                const float x = v.x - s.context.xyoffset.ofx / 16.0f;
                const float y = v.y - s.context.xyoffset.ofy / 16.0f;
                if (!std::isfinite(x) || !std::isfinite(y) || x < 80 || x > 432 || y < 390 || y > 490 || v.a < 64)
                    return;
            }
            unsigned used = budgets[kind].load(std::memory_order_relaxed);
            while (used < 6 && !budgets[kind].compare_exchange_weak(used, used + 1, std::memory_order_relaxed)) { }
            if (used >= 6) return;
            current.draw = nextDraw.fetch_add(1, std::memory_order_relaxed) + 1;
            current.owner = owner;
            current.tick = tick;
            current.tickKnown = known;
            current.kind = kind;
            current.ordinal = used + 1;
        }
        ~DrawScope() { if (changed) current = previous; }
        DrawScope(const DrawScope &) = delete;
        DrawScope &operator=(const DrawScope &) = delete;
    };

    class BackendScope
    {
        bool active = false;
    public:
        BackendScope(const GSPrimitiveBatch &batch, const std::array<uint16_t, 512> &clut,
                     const std::array<uint32_t, 2> &cbp) noexcept
        {
            if (!current.draw) return;
            active = current.backend = true;
            record("draw_begin", [&](std::ostream &o) {
                const auto &s = batch.state; const auto &c = s.context; const auto &t = c.tex0;
                o << ",\"ordinal\":" << current.ordinal << ",\"prim\":[" << unsigned(s.prim.type)
                  << ',' << s.prim.iip << ',' << s.prim.tme << ',' << s.prim.fge << ',' << s.prim.abe
                  << ',' << s.prim.aa1 << ',' << s.prim.fst << ',' << s.prim.ctxt << ',' << s.prim.fix
                  << "],\"tex0\":[" << t.tbp0 << ',' << unsigned(t.tbw) << ',' << unsigned(t.psm)
                  << ',' << unsigned(t.tw) << ',' << unsigned(t.th) << ',' << unsigned(t.tcc)
                  << ',' << unsigned(t.tfx) << ',' << t.cbp << ',' << unsigned(t.cpsm)
                  << ',' << unsigned(t.csm) << ',' << unsigned(t.csa) << ',' << unsigned(t.cld)
                  << "],\"tex1\":" << c.tex1 << ",\"test\":" << c.test << ",\"alpha\":" << c.alpha
                  << ",\"scissor\":[" << c.scissor.x0 << ',' << c.scissor.y0 << ',' << c.scissor.x1 << ',' << c.scissor.y1
                  << "],\"frame\":[" << c.frame.fbp << ',' << c.frame.fbw << ',' << unsigned(c.frame.psm) << ',' << c.frame.fbmsk
                  << "],\"zbuf\":[" << c.zbuf.zbp << ',' << unsigned(c.zbuf.psm) << ',' << c.zbuf.zmask
                  << "],\"xyoffset\":[" << c.xyoffset.ofx << ',' << c.xyoffset.ofy
                  << "],\"clamp\":" << c.clamp << ",\"fba\":" << c.fba << ",\"pabe\":" << s.pabe
                  << ",\"scanmsk\":" << s.scanmsk << ",\"colclamp\":" << s.colclamp
                  << ",\"texa\":[" << unsigned(s.texa.ta0) << ',' << s.texa.aem << ',' << unsigned(s.texa.ta1)
                  << "],\"texclut\":[" << unsigned(s.texclut.cbw) << ',' << unsigned(s.texclut.cou) << ',' << s.texclut.cov
                  << "],\"texture_size\":[" << s.textureWidth << ',' << s.textureHeight << "],\"linear\":" << s.linearFilter
                  << ",\"clut_cbp\":[" << cbp[0] << ',' << cbp[1] << "],\"vertices\":[";
                for (unsigned i = 0; i < batch.vertexCount; ++i)
                {
                    const auto &v = batch.vertices[i];
                    if (i) o << ',';
                    o << "{\"xyz\":["; number(o, v.x); o << ','; number(o, v.y); o << ','; number(o, v.z);
                    o << "],\"uv_12_4\":[" << v.u << ',' << v.v << "],\"stq\":[";
                    number(o, v.s); o << ','; number(o, v.t); o << ','; number(o, v.q);
                    o << "],\"rgba\":[" << unsigned(v.r) << ',' << unsigned(v.g) << ',' << unsigned(v.b) << ',' << unsigned(v.a)
                      << "],\"fog\":" << unsigned(v.fog) << '}';
                }
                o << ']';
            });
            if (current.ordinal == 1)
                record("clut_cache", [&](std::ostream &o) {
                    o << ",\"u16_words\":[";
                    for (unsigned i = 0; i < clut.size(); ++i) { if (i) o << ','; o << clut[i]; }
                    o << ']';
                });
        }
        ~BackendScope()
        {
            if (!active) return;
            record("draw_end", [](std::ostream &o) { o << ",\"glyph_samples\":" << current.samples << ",\"pixel_stores\":" << current.stores; });
            current.backend = false;
        }
        BackendScope(const BackendScope &) = delete;
        BackendScope &operator=(const BackendScope &) = delete;
    };

    inline void textureRead(uint32_t psm, uint32_t base, uint32_t width, uint32_t x, uint32_t y, uint32_t value) noexcept
    {
        if (!current.backend || current.samples >= 4) return;
        current.psm = psm; current.base = base; current.width = width;
        current.u = x; current.v = y; current.index = value;
        current.texturePoint = true;
    }

    inline void clutRead(uint32_t sourceIndex, uint32_t clutIndex, uint32_t raw) noexcept
    {
        if (!current.backend || !current.texturePoint || current.samples >= 4 || (raw >> 24) == 0) return;
        ++current.samples;
        record("glyph_sample", [&](std::ostream &o) {
            o << ",\"texture_point\":[" << current.psm << ',' << current.base << ',' << current.width << ',' << current.u << ',' << current.v
              << "],\"texture_value\":" << current.index << ",\"source_index\":" << sourceIndex
              << ",\"clut_index\":" << clutIndex << ",\"clut_raw_before_texa\":" << raw;
        });
        current.texturePoint = false;
    }

    inline void pixelStore(uint32_t psm, uint32_t base, uint32_t width, int x, int y, int z, uint32_t value, uint8_t sourceAlpha) noexcept
    {
        if (!current.backend || current.stores >= 2 || sourceAlpha == 0) return;
        ++current.stores;
        record("pixel_store_returned", [&](std::ostream &o) {
            o << ",\"destination\":[" << psm << ',' << base << ',' << width << ',' << x << ',' << y
              << "],\"z_argument\":" << z << ",\"packed_value\":" << value << ",\"source_alpha\":" << unsigned(sourceAlpha);
        });
    }
}
