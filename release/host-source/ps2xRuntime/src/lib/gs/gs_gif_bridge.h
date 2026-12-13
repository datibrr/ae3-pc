#pragma once

// SPDX-License-Identifier: GPL-3.0-or-later

// Private GS attachment experiment. The output is standard GIF PACKED A+D /
// IMAGE data accepted by GSgifTransfer (size in QWC), not a C++ object dump.
// The existing backend receives expanded primitive batches and explicit CLUT
// calls. Suppress additional CLD effects while reconstructing draw state.
#include "runtime/gs/gs_types.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

namespace ae3_gif_bridge
{
    inline uint64_t field(uint64_t value, unsigned bits, unsigned shift)
    {
        if (value >= (uint64_t{1} << bits))
            throw std::runtime_error("GS bridge: unrepresentable register field");
        return value << shift;
    }

    inline uint64_t tex0(const GSTex0Reg &t, bool loadClut)
    {
        return field(t.tbp0, 14, 0) | field(t.tbw, 6, 14) | field(t.psm, 6, 20) |
            field(t.tw, 4, 26) | field(t.th, 4, 30) | field(t.tcc, 1, 34) |
            field(t.tfx, 2, 35) | field(t.cbp, 14, 37) | field(t.cpsm, 4, 51) |
            field(t.csm, 1, 55) | field(t.csa, 5, 56) | field(loadClut ? t.cld : 0, 3, 61);
    }

    inline uint64_t texclut(const GSTexClutReg &t)
    { return field(t.cbw, 6, 0) | field(t.cou, 6, 6) | field(t.cov, 10, 12); }

    struct Packet
    {
        std::vector<uint8_t> bytes;
        std::vector<std::array<uint64_t, 2>> registers;

        void word(uint64_t value)
        {
            for (unsigned i = 0; i != 8; ++i)
                bytes.push_back(static_cast<uint8_t>(value >> (i * 8)));
        }
        void ad(uint8_t reg, uint64_t value) { registers.push_back({value, reg}); }
        void finish()
        {
            if (registers.empty() || registers.size() > 32767)
                throw std::runtime_error("GS bridge: invalid A+D packet size");
            word(registers.size() | (uint64_t{1} << 15) | (uint64_t{1} << 60));
            word(0xE); // GIF packed descriptor A+D is 0xE (GS register AD differs).
            for (const auto &r : registers) { word(r[0]); word(r[1]); }
        }
    };

    inline Packet clut(const GSTex0Reg &t, const GSTexClutReg &c)
    {
        Packet p;
        p.ad(GS_REG_TEXCLUT, texclut(c));
        p.ad(GS_REG_TEX0_1, tex0(t, true));
        p.finish();
        return p;
    }

    inline uint32_t xy(float value)
    {
        const double fixed = static_cast<double>(value) * 16;
        if (!std::isfinite(fixed) || fixed < 0 || fixed > 65535 || fixed != std::floor(fixed))
            throw std::runtime_error("GS bridge: vertex is not an exact GS fixed point");
        return static_cast<uint32_t>(fixed);
    }

    inline Packet draw(const GSPrimitiveBatch &b)
    {
        const auto &s = b.state;
        const auto &c = s.context;
        const auto &r = s.prim;
        const unsigned needed = r.type == GS_PRIM_POINT ? 1 :
            (r.type == GS_PRIM_LINE || r.type == GS_PRIM_LINESTRIP || r.type == GS_PRIM_SPRITE) ? 2 :
            (r.type == GS_PRIM_TRIANGLE || r.type == GS_PRIM_TRISTRIP || r.type == GS_PRIM_TRIFAN) ? 3 : 0;
        if (!needed || b.vertexCount != needed)
            throw std::runtime_error("GS bridge: primitive shape not admitted");
        Packet p;
        const uint8_t ci = r.ctxt ? 1 : 0;
        p.ad(GS_REG_PRMODECONT, 1);
        p.ad(GS_REG_PRIM, field(r.type, 3, 0) | field(r.iip, 1, 3) | field(r.tme, 1, 4) |
            field(r.fge, 1, 5) | field(r.abe, 1, 6) | field(r.aa1, 1, 7) | field(r.fst, 1, 8) |
            field(r.ctxt, 1, 9) | field(r.fix, 1, 10));
        p.ad(GS_REG_TEXCLUT, texclut(s.texclut));
        p.ad(GS_REG_TEX0_1 + ci, tex0(c.tex0, false));
        p.ad(GS_REG_TEX1_1 + ci, c.tex1);
        p.ad(GS_REG_MIPTBP1_1 + ci, c.miptbp1);
        p.ad(GS_REG_MIPTBP2_1 + ci, c.miptbp2);
        p.ad(GS_REG_CLAMP_1 + ci, c.clamp);
        p.ad(GS_REG_XYOFFSET_1 + ci, field(c.xyoffset.ofx, 16, 0) | field(c.xyoffset.ofy, 16, 32));
        p.ad(GS_REG_SCISSOR_1 + ci, field(c.scissor.x0, 11, 0) | field(c.scissor.x1, 11, 16) |
            field(c.scissor.y0, 11, 32) | field(c.scissor.y1, 11, 48));
        p.ad(GS_REG_ALPHA_1 + ci, c.alpha);
        p.ad(GS_REG_TEST_1 + ci, c.test);
        p.ad(GS_REG_FBA_1 + ci, c.fba);
        p.ad(GS_REG_FRAME_1 + ci, field(c.frame.fbp, 9, 0) | field(c.frame.fbw, 6, 16) |
            field(c.frame.psm, 6, 24) | field(c.frame.fbmsk, 32, 32));
        p.ad(GS_REG_ZBUF_1 + ci, field(c.zbuf.zbp, 9, 0) | field(c.zbuf.psm & 15, 4, 24) | field(c.zbuf.zmask, 1, 32));
        p.ad(GS_REG_TEXA, field(s.texa.ta0, 8, 0) | field(s.texa.aem, 1, 15) | field(s.texa.ta1, 8, 32));
        p.ad(GS_REG_FOGCOL, field(s.fogR, 8, 0) | field(s.fogG, 8, 8) | field(s.fogB, 8, 16));
        p.ad(GS_REG_SCANMSK, s.scanmsk);
        p.ad(GS_REG_DIMX, s.dimx);
        p.ad(GS_REG_DTHE, s.dthe);
        p.ad(GS_REG_COLCLAMP, s.colclamp);
        p.ad(GS_REG_PABE, s.pabe);
        for (unsigned i = 0; i < b.vertexCount; ++i)
        {
            const auto &v = b.vertices[i];
            if (!std::isfinite(v.z) || v.z < 0 || v.z > UINT32_MAX || v.z != std::floor(v.z))
                throw std::runtime_error("GS bridge: Z is not an exact GS integer");
            p.ad(GS_REG_RGBAQ, field(v.r, 8, 0) | field(v.g, 8, 8) | field(v.b, 8, 16) | field(v.a, 8, 24) |
                (static_cast<uint64_t>(std::bit_cast<uint32_t>(v.q)) << 32));
            p.ad(GS_REG_ST, std::bit_cast<uint32_t>(v.s) | (static_cast<uint64_t>(std::bit_cast<uint32_t>(v.t)) << 32));
            p.ad(GS_REG_UV, field(v.u, 14, 0) | field(v.v, 14, 16));
            p.ad(GS_REG_FOG, field(v.fog, 8, 56));
            p.ad(GS_REG_XYZ2, xy(v.x) | (static_cast<uint64_t>(xy(v.y)) << 16) |
                (static_cast<uint64_t>(v.z) << 32));
        }
        p.finish();
        return p;
    }

    inline Packet transfer(const GSTransferCommand &c)
    {
        Packet p;
        const auto &b = c.bitbltbuf;
        p.ad(GS_REG_BITBLTBUF, field(b.sbp, 14, 0) | field(b.sbw, 6, 16) | field(b.spsm, 6, 24) |
            field(b.dbp, 14, 32) | field(b.dbw, 6, 48) | field(b.dpsm, 6, 56));
        p.ad(GS_REG_TRXPOS, field(c.trxpos.ssax, 11, 0) | field(c.trxpos.ssay, 11, 16) |
            field(c.trxpos.dsax, 11, 32) | field(c.trxpos.dsay, 11, 48) | field(c.trxpos.dir, 2, 59));
        p.ad(GS_REG_TRXREG, field(c.trxreg.rrw, 12, 0) | field(c.trxreg.rrh, 12, 32));
        p.ad(GS_REG_TRXDIR, field(c.direction, 2, 0));
        p.finish();
        return p;
    }

    inline Packet image(const uint8_t *data, size_t size)
    {
        if (!data || !size || size % 16)
            throw std::runtime_error("GS bridge: IMAGE must have whole nonempty quadwords");
        Packet p;
        for (size_t offset = 0; offset < size;)
        {
            const size_t count = std::min<size_t>(size - offset, 32767 * 16);
            p.word(count / 16 | (uint64_t{1} << 15) | (uint64_t{2} << 58));
            p.word(0);
            p.bytes.insert(p.bytes.end(), data + offset, data + offset + count);
            offset += count;
        }
        return p;
    }
}
