// SPDX-License-Identifier: GPL-3.0-or-later
// Imported PCSX2 BDEC kernel with a separate per-InitState owner adapter.
// Source: PCSX2 tag v1.7.4988, Git tree 8552a8983835612169a05398dac97b58c38bd983.
// See ../../third_party/pcsx2_bdec/NOTICE.md and provenance.json for upstream
// paths, file hashes, adaptation notes and retained source-specific licenses.
#pragma once
#include <array>
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <stdexcept>
#include <string>

namespace ps2x::ipu::bdec_import
{
    using u8 = uint8_t; using u16 = uint16_t; using u32 = uint32_t;
    using s8 = int8_t; using s16 = int16_t; using s32 = int32_t;
    using uint = unsigned int; using uptr = uintptr_t;
    struct alignas(16) u128 { uint8_t bytes[16]; };
    namespace tables
    {
#include "original_mpeg2_vlc.h"
    }
    using namespace tables;
#define pxAssume(test) do { if (!(test)) throw std::logic_error("BDEC import invariant"); } while (false)
#define pxAssert(test) pxAssume(test)
#define pxAssertMsg(test, message) do { if (!(test)) throw std::logic_error(message); } while (false)
#pragma warning(push)
#pragma warning(disable: 4244 4324) // Intentional 16-byte decoder-owner padding.
struct macroblock_8{
	u8 Y[16][16];		//0
	u8 Cb[8][8];		//1
	u8 Cr[8][8];		//2
};

struct macroblock_16{
	s16 Y[16][16];			//0
	s16 Cb[8][8];			//1
	s16 Cr[8][8];			//2
};

struct macroblock_rgb32{
	struct {
		u8 r, g, b, a;
	} c[16][16];
};

struct rgb16_t{
	u16 r:5, g:5, b:5, a:1;
};

struct macroblock_rgb16{
	rgb16_t	c[16][16];
};

struct decoder_t {
	/* first, state that carries information from one macroblock to the */
	/* next inside a slice, and is never used outside of mpeg2_slice() */

	/* DCT coefficients - should be kept aligned ! */
	s16 DCTblock[64];

	u8 niq[64];			//non-intraquant matrix (sequence header)
	u8 iq[64];			//intraquant matrix (sequence header)

	macroblock_8 mb8;
	macroblock_16 mb16;
	macroblock_rgb32 rgb32;
	macroblock_rgb16 rgb16;

	uint ipu0_data;		// amount of data in the output macroblock (in QWC)
	uint ipu0_idx;

	int quantizer_scale;

	/* now non-slice-specific information */

	/* picture header stuff */

	/* what type of picture this is (I, P, B, D) */
	int coding_type;

	/* picture coding extension stuff */

	/* predictor for DC coefficients in intra blocks */
	s16 dc_dct_pred[3];

	/* quantization factor for intra dc coefficients */
	int intra_dc_precision;
	/* top/bottom/both fields */
	int picture_structure;
	/* bool to indicate all predictions are frame based */
	int frame_pred_frame_dct;
	/* bool to indicate whether intra blocks have motion vectors */
	/* (for concealment) */
	int concealment_motion_vectors;
	/* bit to indicate which quantization table to use */
	int q_scale_type;
	/* bool to use different vlc tables */
	int intra_vlc_format;
	/* used for DMV MC */
	int top_field_first;
	// Pseudo Sign Offset
	int sgn;
	// Dither Enable
	int dte;
	// Output Format
	int ofm;
	// Macroblock type
	int macroblock_modes;
	// DC Reset
	int dcr;
	// Coded block pattern
	int coded_block_pattern;

	/* stuff derived from bitstream */

	/* the zigzag scan we're supposed to be using, true for alt, false for normal */
	bool scantype;

	int mpeg1;

	template< typename T >
	void SetOutputTo( T& obj )
	{
		uint mb_offset = ((uptr)&obj - (uptr)&mb8);
		pxAssume( (mb_offset & 15) == 0 );
		ipu0_idx	= mb_offset / 16;
		ipu0_data	= sizeof(obj)/16;
	}

	u128* GetIpuDataPtr()
	{
		return ((u128*)&mb8) + ipu0_idx;
	}

	void AdvanceIpuDataBy(uint amt)
	{
		pxAssertMsg(ipu0_data>=amt, "IPU FIFO Overflow on advance!" );
		ipu0_idx  += amt;
		ipu0_data -= amt;
	}
};
#include "ipu_idec_color_import.inc"

union tIPU_CMD_IDEC
{
	struct
	{
		u32 FB  : 6;
		u32 UN2 :10;
		u32 QSC : 5;
		u32 UN1 : 3;
		u32 DTD : 1;
		u32 SGN : 1;
		u32 DTE : 1;
		u32 OFM : 1;
		u32 cmd : 4;
	};

	u32 _u32;

	tIPU_CMD_IDEC( u32 val ) { _u32 = val; }

	bool test(u32 flags) const { return !!(_u32 & flags); }
	void set_flags(u32 flags) { _u32 |= flags; }
	void clear_flags(u32 flags) { _u32 &= ~flags; }
	void reset() { _u32 = 0; }
};

struct mpeg2_scan_pack
{
	u8 norm[64];
	u8 alt[64];
};
union tIPU_CMD_BDEC
{
	struct
	{
		u32 FB  : 6;
		u32 UN2 :10;
		u32 QSC : 5;
		u32 UN1 : 4;
		u32 DT  : 1;
		u32 DCR : 1;
		u32 MBI : 1;
		u32 cmd : 4;
	} fields;
	u32 _u32;

	tIPU_CMD_BDEC( u32 val ) { _u32 = val; }

	bool test(u32 flags) const { return !!(_u32 & flags); }
	void set_flags(u32 flags) { _u32 |= flags; }
	void clear_flags(u32 flags) { _u32 &= ~flags; }
	void reset() { _u32 = 0; }
};
inline constexpr std::array<u8, 1024> make_clip_lut()
{
	std::array<u8, 1024> lut = {};
	for (int i = -384; i < 640; i++)
		lut[i+384] = (i < 0) ? 0 : ((i > 255) ? 255 : i);
	return lut;
}

inline constexpr mpeg2_scan_pack make_scan_pack()
{
	constexpr u8 mpeg2_scan_norm[64] = {
		/* Zig-Zag scan pattern */
		0,  1,  8,  16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
		12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
		35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
		58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
	};

	constexpr u8 mpeg2_scan_alt[64] = {
		/* Alternate scan pattern */
		0,  8,  16, 24,  1,  9,  2, 10, 17, 25, 32, 40, 48, 56, 57, 49,
		41, 33, 26, 18,  3, 11,  4, 12, 19, 27, 34, 42, 50, 58, 35, 43,
		51, 59, 20, 28,  5, 13,  6, 14, 21, 29, 36, 44, 52, 60, 37, 45,
		53, 61, 22, 30,  7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63
	};

	mpeg2_scan_pack pack = {};

	for (int i = 0; i < 64; i++) {
		int j = mpeg2_scan_norm[i];
		pack.norm[i] = ((j & 0x36) >> 1) | ((j & 0x09) << 2);
		j = mpeg2_scan_alt[i];
		pack.alt[i] = ((j & 0x36) >> 1) | ((j & 0x09) << 2);
	}

	return pack;
}
alignas(16) inline const std::array<u8,1024> g_idct_clip_lut = make_clip_lut();
alignas(16) inline const mpeg2_scan_pack mpeg2_scan = make_scan_pack();
alignas(16) inline constexpr int non_linear_quantizer_scale[32] =
{
	0,  1,  2,  3,  4,  5,	6,	7,
	8, 10, 12, 14, 16, 18,  20,  22,
	24, 28, 32, 36, 40, 44,  48,  52,
	56, 64, 72, 80, 88, 96, 104, 112
};

    // Bind these methods to the SAME InitState bit buffer/registers and the
    // real output FIFO/DMA3 owner. There are no default/no-op implementations.
    struct Port
    {
        virtual ~Port() = default;
        virtual bool fillInput(uint32_t bits) = 0;
        virtual uint32_t peekInput(uint32_t bits) const = 0;
        virtual void advanceInput(uint32_t bits) = 0;
        virtual void alignInputByte() = 0;
        virtual uint32_t controlWord() const = 0;
        virtual const std::array<uint8_t,64> &intraQuantization() const = 0;
        virtual const std::array<uint8_t,64> &nonIntraQuantization() const = 0;
        virtual const std::array<uint16_t,2> &thresholds() const = 0;
        virtual bool outputDmaActive() const = 0;
        virtual uint32_t outputDmaQwc() const = 0;
        virtual uint32_t outputFifoQwords() const = 0;
        virtual uint32_t writeOutputQwords(const uint32_t *bytes, uint32_t qwords) = 0;
        virtual void scheduleProcessing(uint32_t eeCycles) = 0;
        virtual void setErrorCode(bool value) = 0;
        virtual void setStartCode(bool value) = 0;
        virtual void setTop(uint32_t value) = 0;
        virtual void setCodedBlockPattern(uint32_t value) = 0;
    };

    class Kernel
    {
    public:
        explicit Kernel(Port &owner) : port(owner) { decoder.picture_structure = FRAME_PICTURE; }
        Kernel(const Kernel &) = delete;
        Kernel &operator=(const Kernel &) = delete;

        // The future L1 coordinator owns opcode admission, BUSY/INTC8 and
        // event eligibility. This does not enable BDEC in the running port.
        void begin(uint32_t commandWord)
        {
            const uint32_t opcode = commandWord >> 28u;
            if ((opcode != 1u && opcode != 2u) || active)
                throw std::logic_error("BDEC import: invalid command or active replacement");
            ipu_cmd.pos.fill(0);
            m_dctTable = nullptr;
            ready_to_decode = true;
            port.advanceInput(commandWord & 63u);
            std::memcpy(decoder.iq, port.intraQuantization().data(), sizeof(decoder.iq));
            std::memcpy(decoder.niq, port.nonIntraQuantization().data(), sizeof(decoder.niq));
            m_opcode = opcode;
            if (opcode == 1u) ipuIDEC(tIPU_CMD_IDEC(commandWord));
            else ipuBDEC(tIPU_CMD_BDEC(commandWord));
            active = true;
        }
        bool progress()
        {
            if (!active) throw std::logic_error("BDEC import: no active command");
            const bool complete = m_opcode == 1u ? mpeg2sliceIDEC() : mpeg2_slice();
            if (complete) active = false;
            return complete;
        }
        const decoder_t &decoderState() const noexcept { return decoder; }
        const std::array<int,6> &resumePositions() const noexcept { return ipu_cmd.pos; }

    private:
        uint32_t UBITS(uint32_t bits) const { return port.peekInput(bits); }
        int32_t SBITS(uint32_t bits) const
        {
            const uint32_t value = UBITS(bits);
            return (value & (1u << (bits-1u))) != 0u
                       ? static_cast<int32_t>(int64_t(value)-(int64_t(1)<<bits)) : static_cast<int32_t>(value);
        }
        int GETWORD() { return port.fillInput(16u); }
        void DUMPBITS(uint32_t bits) { port.advanceInput(bits); }
        uint32_t GETBITS(uint32_t bits) { const auto value = UBITS(bits); DUMPBITS(bits); return value; }
        int BitstreamInit() { return port.fillInput(32u); }
        uint8_t getBits8(uint8_t *destination, bool advance)
        {
            if (!port.fillInput(8u)) return 0u;
            *destination = static_cast<uint8_t>(port.peekInput(8u));
            if (advance) port.advanceInput(8u);
            return 1u;
        }
        uint8_t getBits32(uint8_t *destination, bool advance)
        {
            if (!port.fillInput(32u)) return 0u;
            const uint32_t value = port.peekInput(32u);
            destination[0] = static_cast<uint8_t>(value >> 24u);
            destination[1] = static_cast<uint8_t>(value >> 16u);
            destination[2] = static_cast<uint8_t>(value >> 8u);
            destination[3] = static_cast<uint8_t>(value);
            if (advance) port.advanceInput(32u);
            return 1u;
        }
        static uint32_t BigEndian(uint32_t value) noexcept
        {
            return ((value & 255u) << 24u) | ((value & 0xff00u) << 8u) |
                   ((value >> 8u) & 0xff00u) | (value >> 24u);
        }
#define jNO_DEFAULT default: throw std::logic_error("BDEC import: invalid resume phase");
#define W1 2841 /* 2048*sqrt (2)*cos (1*pi/16) */
#define W2 2676 /* 2048*sqrt (2)*cos (2*pi/16) */
#define W3 2408 /* 2048*sqrt (2)*cos (3*pi/16) */
#define W5 1609 /* 2048*sqrt (2)*cos (5*pi/16) */
#define W6 1108 /* 2048*sqrt (2)*cos (6*pi/16) */
#define W7 565  /* 2048*sqrt (2)*cos (7*pi/16) */

/*
 * In legal streams, the IDCT output should be between -384 and +384.
 * In corrupted streams, it is possible to force the IDCT output to go
 * to +-3826 - this is the worst case for a column IDCT where the
 * column inputs are 16-bit values.
 */

void BUTTERFLY(int& t0, int& t1, int w0, int w1, int d0, int d1)
{
	int tmp = w0 * (d0 + d1);
	t0 = tmp + (w1 - w0) * d1;
	t1 = tmp - (w1 + w0) * d0;
}

void IDCT_Block(s16* block)
{
	for (int i = 0; i < 8; i++)
	{
		s16* const rblock = block + 8 * i;
		if (!(rblock[1] | ((s32*)rblock)[1] | ((s32*)rblock)[2] |
				((s32*)rblock)[3]))
		{
			u32 tmp = (u16)(rblock[0] << 3);
			tmp |= tmp << 16;
			((s32*)rblock)[0] = tmp;
			((s32*)rblock)[1] = tmp;
			((s32*)rblock)[2] = tmp;
			((s32*)rblock)[3] = tmp;
			continue;
		}

		int a0, a1, a2, a3;
		{
			const int d0 = (rblock[0] << 11) + 128;
			const int d1 = rblock[1];
			const int d2 = rblock[2] << 11;
			const int d3 = rblock[3];
			int t0 = d0 + d2;
			int t1 = d0 - d2;
			int t2, t3;
			BUTTERFLY(t2, t3, W6, W2, d3, d1);
			a0 = t0 + t2;
			a1 = t1 + t3;
			a2 = t1 - t3;
			a3 = t0 - t2;
		}

		int b0, b1, b2, b3;
		{
			const int d0 = rblock[4];
			const int d1 = rblock[5];
			const int d2 = rblock[6];
			const int d3 = rblock[7];
			int t0, t1, t2, t3;
			BUTTERFLY(t0, t1, W7, W1, d3, d0);
			BUTTERFLY(t2, t3, W3, W5, d1, d2);
			b0 = t0 + t2;
			b3 = t1 + t3;
			t0 -= t2;
			t1 -= t3;
			b1 = ((t0 + t1) * 181) >> 8;
			b2 = ((t0 - t1) * 181) >> 8;
		}

		rblock[0] = (a0 + b0) >> 8;
		rblock[1] = (a1 + b1) >> 8;
		rblock[2] = (a2 + b2) >> 8;
		rblock[3] = (a3 + b3) >> 8;
		rblock[4] = (a3 - b3) >> 8;
		rblock[5] = (a2 - b2) >> 8;
		rblock[6] = (a1 - b1) >> 8;
		rblock[7] = (a0 - b0) >> 8;
	}

	for (int i = 0; i < 8; i++)
	{
		s16* const cblock = block + i;

		int a0, a1, a2, a3;
		{
			const int d0 = (cblock[8 * 0] << 11) + 65536;
			const int d1 = cblock[8 * 1];
			const int d2 = cblock[8 * 2] << 11;
			const int d3 = cblock[8 * 3];
			const int t0 = d0 + d2;
			const int t1 = d0 - d2;
			int t2;
			int t3;
			BUTTERFLY(t2, t3, W6, W2, d3, d1);
			a0 = t0 + t2;
			a1 = t1 + t3;
			a2 = t1 - t3;
			a3 = t0 - t2;
		}

		int b0, b1, b2, b3;
		{
			const int d0 = cblock[8 * 4];
			const int d1 = cblock[8 * 5];
			const int d2 = cblock[8 * 6];
			const int d3 = cblock[8 * 7];
			int t0, t1, t2, t3;
			BUTTERFLY(t0, t1, W7, W1, d3, d0);
			BUTTERFLY(t2, t3, W3, W5, d1, d2);
			b0 = t0 + t2;
			b3 = t1 + t3;
			t0 = (t0 - t2) >> 8;
			t1 = (t1 - t3) >> 8;
			b1 = (t0 + t1) * 181;
			b2 = (t0 - t1) * 181;
		}

		cblock[8 * 0] = (a0 + b0) >> 17;
		cblock[8 * 1] = (a1 + b1) >> 17;
		cblock[8 * 2] = (a2 + b2) >> 17;
		cblock[8 * 3] = (a3 + b3) >> 17;
		cblock[8 * 4] = (a3 - b3) >> 17;
		cblock[8 * 5] = (a2 - b2) >> 17;
		cblock[8 * 6] = (a1 - b1) >> 17;
		cblock[8 * 7] = (a0 - b0) >> 17;
	}
}

void IDCT_Copy(s16* block, u8* dest, const int stride)
{
	IDCT_Block(block);

	// The clip LUT covers IDCT outputs -384..639 only. A value outside would read
	// past g_idct_clip_lut (UB in PCSX2 4988); no hardware saturation is pinned,
	// so stop before any byte of this block is written.
	for (int k = 0; k < 64; k++)
	{
		if (block[k] < -384 || block[k] > 639)
			throw std::logic_error("BDEC import: intra IDCT output outside clip LUT at row " + std::to_string(k / 8) +
			                       ", column " + std::to_string(k % 8) + ", value " + std::to_string(block[k]) +
			                       ", LUT index " + std::to_string(block[k] + 384) + " of 0..1023");
	}

	for (int i = 0; i < 8; i++)
	{
		dest[0] = (g_idct_clip_lut.data() + 384)[block[0]];
		dest[1] = (g_idct_clip_lut.data() + 384)[block[1]];
		dest[2] = (g_idct_clip_lut.data() + 384)[block[2]];
		dest[3] = (g_idct_clip_lut.data() + 384)[block[3]];
		dest[4] = (g_idct_clip_lut.data() + 384)[block[4]];
		dest[5] = (g_idct_clip_lut.data() + 384)[block[5]];
		dest[6] = (g_idct_clip_lut.data() + 384)[block[6]];
		dest[7] = (g_idct_clip_lut.data() + 384)[block[7]];

		std::memset(block, 0, 16);

		dest += stride;
		block += 8;
	}
}


// stride = increment for dest in 16-bit units (typically either 8 [128 bits] or 16 [256 bits]).
void IDCT_Add(const int last, s16* block, s16* dest, const int stride)
{
	// on the IPU, stride is always assured to be multiples of QWC (bottom 3 bits are 0).

	if (last != 129 || (block[0] & 7) == 4)
	{
		IDCT_Block(block);

		__m128 zero = _mm_setzero_ps();
		for (int i = 0; i < 8; i++)
		{
			_mm_store_ps((float*)dest, _mm_load_ps((float*)block));
			_mm_store_ps((float*)block, zero);

			dest += stride;
			block += 8;
		}
	}
	else
	{
		s16 DC = ((int)block[0] + 4) >> 3;
		s16 dcf[2] = {DC, DC};
		block[0] = block[63] = 0;

		__m128 dc128 = _mm_set_ps1(*(float*)dcf);

		for (int i = 0; i < 8; ++i)
			_mm_store_ps((float*)(dest + (stride * i)), dc128);
	}
}
bool get_luma_dc_dct_diff(int &dc_diff)
{
    const u16 code = UBITS(5);
    const auto &entry = code < 31 ? DCtable.lum0[code] : DCtable.lum1[UBITS(9) - 0x1f0];
    // GETWORD guarantees only 16 bits, but prefix+amplitude can need20.
    // Reserve the complete symbol before consuming its prefix or predictor.
    if (!port.fillInput(entry.len + entry.size)) return false;
    DUMPBITS(entry.len);
    dc_diff = entry.size == 0 ? 0 : GETBITS(entry.size);
    if (entry.size != 0 && (dc_diff & (1 << (entry.size - 1))) == 0)
        dc_diff -= (1 << entry.size) - 1;
    return true;
}

bool get_chroma_dc_dct_diff(int &dc_diff)
{
    const u16 code = UBITS(5);
    const auto &entry = code < 31 ? DCtable.chrom0[code] : DCtable.chrom1[UBITS(10) - 0x3e0];
    if (!port.fillInput(entry.len + entry.size)) return false;
    DUMPBITS(entry.len);
    dc_diff = entry.size == 0 ? 0 : GETBITS(entry.size);
    if (entry.size != 0 && (dc_diff & (1 << (entry.size - 1))) == 0)
        dc_diff -= (1 << entry.size) - 1;
    return true;
}

void SATURATE(int& val)
{
	if ((u32)(val + 2048) > 4095)
		val = (val >> 31) ^ 2047;
}

bool get_intra_block()
{
	const u8 * scan = decoder.scantype ? mpeg2_scan.alt : mpeg2_scan.norm;
	const u8 (&quant_matrix)[64] = decoder.iq;
	int quantizer_scale = decoder.quantizer_scale;
	s16 * dest = decoder.DCTblock;
	u16 code;

	/* decode AC coefficients */
  for (int i=1 + ipu_cmd.pos[4]; ; i++)
  {
	  switch (ipu_cmd.pos[5])
	  {
	  case 0:
		if (!GETWORD())
		{
		  ipu_cmd.pos[4] = i - 1;
		  return false;
		}

		code = UBITS(16);

		if (code >= 16384 && (!decoder.intra_vlc_format || decoder.mpeg1))
		{
		  m_dctTable = &DCT.next[(code >> 12) - 4];
		}
		else if (code >= 1024)
		{
			if (decoder.intra_vlc_format && !decoder.mpeg1)
			{
				m_dctTable = &DCT.tab0a[(code >> 8) - 4];
			}
			else
			{
				m_dctTable = &DCT.tab0[(code >> 8) - 4];
			}
		}
		else if (code >= 512)
		{
			if (decoder.intra_vlc_format && !decoder.mpeg1)
			{
				m_dctTable = &DCT.tab1a[(code >> 6) - 8];
			}
			else
			{
				m_dctTable = &DCT.tab1[(code >> 6) - 8];
			}
		}

		// [TODO] Optimization: Following codes can all be done by a single "expedited" lookup
		// that should use a single unrolled DCT table instead of five separate tables used
		// here.  Multiple conditional statements are very slow, while modern CPU data caches
		// have lots of room to spare.

		else if (code >= 256)
		{
			m_dctTable = &DCT.tab2[(code >> 4) - 16];
		}
		else if (code >= 128)
		{
			m_dctTable = &DCT.tab3[(code >> 3) - 16];
		}
		else if (code >= 64)
		{
			m_dctTable = &DCT.tab4[(code >> 2) - 16];
		}
		else if (code >= 32)
		{
			m_dctTable = &DCT.tab5[(code >> 1) - 16];
		}
		else if (code >= 16)
		{
			m_dctTable = &DCT.tab6[code - 16];
		}
		else
		{
		  ipu_cmd.pos[4] = 0;
		  return true;
		}

		DUMPBITS(m_dctTable->len);

		if (m_dctTable->run==64) /* end_of_block */
		{
			ipu_cmd.pos[4] = 0;
			return true;
		}

		i += (m_dctTable->run == 65) ? GETBITS(6) : m_dctTable->run;
		if (i >= 64)
		{
			ipu_cmd.pos[4] = 0;
			return true;
		}
		[[fallthrough]];

	  case 1:
	  {
			if (!GETWORD())
			{
				ipu_cmd.pos[4] = i - 1;
				ipu_cmd.pos[5] = 1;
				return false;
			}

			uint j = scan[i];
			int val;

			if (m_dctTable->run==65) /* escape */
			{
				if(!decoder.mpeg1)
				{
				  val = (SBITS(12) * quantizer_scale * quant_matrix[i]) >> 4;
				  DUMPBITS(12);
				}
				else
				{
				  val = SBITS(8);
				  DUMPBITS(8);

				  if (!(val & 0x7f))
				  {
					val = GETBITS(8) + 2 * val;
				  }

				  val = (val * quantizer_scale * quant_matrix[i]) >> 4;
				  val = (val + ~ (((s32)val) >> 31)) | 1;
				}
			}
			else
			{
				val = (m_dctTable->level * quantizer_scale * quant_matrix[i]) >> 4;
				if(decoder.mpeg1)
				{
					/* oddification */
					val = (val - 1) | 1;
				}

				/* if (bitstream_get (1)) val = -val; */
				int bit1 = SBITS(1);
				val = (val ^ bit1) - bit1;
				DUMPBITS(1);
			}

			SATURATE(val);
			dest[j] = val;
			ipu_cmd.pos[5] = 0;
		}
	 }
  }

  ipu_cmd.pos[4] = 0;
  return true;
}

bool get_non_intra_block(int * last)
{
	int i;
	int j;
	int val;
	const u8 * scan = decoder.scantype ? mpeg2_scan.alt : mpeg2_scan.norm;
	const u8 (&quant_matrix)[64] = decoder.niq;
	int quantizer_scale = decoder.quantizer_scale;
	s16 * dest = decoder.DCTblock;
	u16 code;

	/* decode AC coefficients */
	for (i= ipu_cmd.pos[4] ; ; i++)
	{
		switch (ipu_cmd.pos[5])
		{
		case 0:
			if (!GETWORD())
			{
				ipu_cmd.pos[4] = i;
				return false;
			}

			code = UBITS(16);

			if (code >= 16384)
			{
				if (i==0)
				{
					m_dctTable = &DCT.first[(code >> 12) - 4];
				}
				else
				{
					m_dctTable = &DCT.next[(code >> 12)- 4];
				}
			}
			else if (code >= 1024)
			{
				m_dctTable = &DCT.tab0[(code >> 8) - 4];
			}
			else if (code >= 512)
			{
				m_dctTable = &DCT.tab1[(code >> 6) - 8];
			}

			// [TODO] Optimization: Following codes can all be done by a single "expedited" lookup
			// that should use a single unrolled DCT table instead of five separate tables used
			// here.  Multiple conditional statements are very slow, while modern CPU data caches
			// have lots of room to spare.

			else if (code >= 256)
			{
				m_dctTable = &DCT.tab2[(code >> 4) - 16];
			}
			else if (code >= 128)
			{
				m_dctTable = &DCT.tab3[(code >> 3) - 16];
			}
			else if (code >= 64)
			{
				m_dctTable = &DCT.tab4[(code >> 2) - 16];
			}
			else if (code >= 32)
			{
				m_dctTable = &DCT.tab5[(code >> 1) - 16];
			}
			else if (code >= 16)
			{
				m_dctTable = &DCT.tab6[code - 16];
			}
			else
			{
				// PCSX2 4988 returns true here without assigning *last, and
				// slice_non_intra_DCT then passes the indeterminate value to
				// IDCT_Add. No IPU contract for this malformed code is pinned,
				// so stop before this code consumes bits or reaches IDCT_Add.
				throw std::logic_error("BDEC import: malformed non-intra AC code below 16 at coefficient " +
				                       std::to_string(i) + ", code " + std::to_string(code) +
				                       "; last unassigned in original");
			}

			DUMPBITS(m_dctTable->len);

			if (m_dctTable->run==64) /* end_of_block */
			{
				*last = i;
				ipu_cmd.pos[4] = 0;
				return true;
			}

			i += (m_dctTable->run == 65) ? GETBITS(6) : m_dctTable->run;
			if (i >= 64)
			{
				*last = i;
				ipu_cmd.pos[4] = 0;
				return true;
			}
			[[fallthrough]];

		case 1:
			if (!GETWORD())
			{
			  ipu_cmd.pos[4] = i;
			  ipu_cmd.pos[5] = 1;
			  return false;
			}

			j = scan[i];

			if (m_dctTable->run==65) /* escape */
			{
				if (!decoder.mpeg1)
				{
					val = ((2 * (SBITS(12) + SBITS(1)) + 1) * quantizer_scale * quant_matrix[i]) >> 5;
					DUMPBITS(12);
				}
				else
				{
				  val = SBITS(8);
				  DUMPBITS(8);

				  if (!(val & 0x7f))
				  {
					val = GETBITS(8) + 2 * val;
				  }

				  val = ((2 * (val + (((s32)val) >> 31)) + 1) * quantizer_scale * quant_matrix[i]) / 32;
				  val = (val + ~ (((s32)val) >> 31)) | 1;
				}
			}
			else
			{
				int bit1 = SBITS(1);
				val = ((2 * m_dctTable->level + 1) * quantizer_scale * quant_matrix[i]) >> 5;
				val = (val ^ bit1) - bit1;
				DUMPBITS(1);
			}

			SATURATE(val);
			dest[j] = val;
			ipu_cmd.pos[5] = 0;
		}
	}

	ipu_cmd.pos[4] = 0;
	return true;
}

bool slice_intra_DCT(const int cc, u8 * const dest, const int stride, const bool skip)
{
	if (!skip || ipu_cmd.pos[3])
	{
		ipu_cmd.pos[3] = 0;
		if (!GETWORD())
		{
			ipu_cmd.pos[3] = 1;
			return false;
		}

		/* Get the intra DC coefficient and inverse quantize it */
        int dc_diff;
        if (!(cc == 0 ? get_luma_dc_dct_diff(dc_diff) : get_chroma_dc_dct_diff(dc_diff)))
        {
            ipu_cmd.pos[3] = 1; // Resume the whole unconsumed DC symbol.
            return false;
        }
        decoder.dc_dct_pred[cc] += dc_diff;

		decoder.DCTblock[0] = decoder.dc_dct_pred[cc] << (3 - decoder.intra_dc_precision);
	}

	if (!get_intra_block())
	{
		return false;
	}

	IDCT_Copy(decoder.DCTblock, dest, stride);

	return true;
}

bool slice_non_intra_DCT(s16 * const dest, const int stride, const bool skip)
{
	int last;

	if (!skip)
	{
		std::memset(decoder.DCTblock, 0, sizeof(decoder.DCTblock));
	}

	if (!get_non_intra_block(&last))
	{
		return false;
	}

	IDCT_Add(last, decoder.DCTblock, dest, stride);

	return true;
}
void ipuIDEC(tIPU_CMD_IDEC idec)
{

	//from IPU_CTRL
	// The adapter publishes PCT=I_TYPE in the existing control owner.

	decoder.coding_type			= I_TYPE;
	decoder.mpeg1				= ((port.controlWord() >> 23u) & 1u);
	decoder.q_scale_type		= ((port.controlWord() >> 22u) & 1u);
	decoder.intra_vlc_format	= ((port.controlWord() >> 21u) & 1u);
	decoder.scantype			= ((port.controlWord() >> 20u) & 1u);
	decoder.intra_dc_precision	= ((port.controlWord() >> 16u) & 3u);

//from IDEC value
	decoder.quantizer_scale		= idec.QSC;
	decoder.frame_pred_frame_dct= !idec.DTD;
	decoder.sgn = idec.SGN;
	decoder.dte = idec.DTE;
	decoder.ofm = idec.OFM;

	//other stuff
	decoder.dcr = 1; // resets DC prediction value
}

int GetMacroblockModes()
{
	int macroblock_modes;
	const MBtab* tab;
	switch (decoder.coding_type)
	{
		case I_TYPE:
			macroblock_modes = UBITS(2);

			if (macroblock_modes == 0) return 0;   // error

			tab = MB_I + (macroblock_modes >> 1);
			DUMPBITS(tab->len);
			macroblock_modes = tab->modes;

			if ((!(decoder.frame_pred_frame_dct)) &&
				(decoder.picture_structure == FRAME_PICTURE))
			{
				macroblock_modes |= GETBITS(1) * DCT_TYPE_INTERLACED;
			}
			return macroblock_modes;
	default: throw std::logic_error("IDEC import: non-intra picture type");
	}
}

void finishmpeg2sliceIDEC()
{
	port.setStartCode(false);
	port.setCodedBlockPattern(decoder.coded_block_pattern);
}

bool mpeg2sliceIDEC()
{
	u16 code;
	switch (ipu_cmd.pos[0])
	{
	case 0:
		decoder.dc_dct_pred[0] =
		decoder.dc_dct_pred[1] =
		decoder.dc_dct_pred[2] = 128 << decoder.intra_dc_precision;

		port.setTop(0u);
		port.setErrorCode(false);
		[[fallthrough]];

	case 1:
		ipu_cmd.pos[0] = 1;
		if (!BitstreamInit())
		{
			return false;
		}
		[[fallthrough]];

	case 2:
		ipu_cmd.pos[0] = 2;
		while (1)
		{
			// IPU0 isn't ready for data, so let's wait for it to be
			if ((!port.outputDmaActive() || port.outputFifoQwords() || port.outputDmaQwc() == 0) && ipu_cmd.pos[1] <= 2)
			{
				return false;
			}
			macroblock_8& mb8 = decoder.mb8;
			macroblock_rgb16& rgb16 = decoder.rgb16;
			macroblock_rgb32& rgb32 = decoder.rgb32;

			int DCT_offset, DCT_stride;
			const MBAtab * mba;

			switch (ipu_cmd.pos[1])
			{
			case 0:
				decoder.macroblock_modes = GetMacroblockModes();

				if (decoder.macroblock_modes & MACROBLOCK_QUANT) //only IDEC
				{
					const int quantizer_scale_code = GETBITS(5);
					if (decoder.q_scale_type)
						decoder.quantizer_scale = non_linear_quantizer_scale[quantizer_scale_code];
					else
						decoder.quantizer_scale = quantizer_scale_code << 1;
				}

				decoder.coded_block_pattern = 0x3F;//all 6 blocks
				std::memset(&mb8, 0, sizeof(mb8));
				std::memset(&rgb32, 0, sizeof(rgb32));
				[[fallthrough]];

			case 1:
				ipu_cmd.pos[1] = 1;

				if (decoder.macroblock_modes & DCT_TYPE_INTERLACED)
				{
					DCT_offset = decoder_stride;
					DCT_stride = decoder_stride * 2;
				}
				else
				{
					DCT_offset = decoder_stride * 8;
					DCT_stride = decoder_stride;
				}

				switch (ipu_cmd.pos[2])
				{
				case 0:
				case 1:
					if (!slice_intra_DCT(0, (u8*)mb8.Y, DCT_stride, ipu_cmd.pos[2] == 1))
					{
						ipu_cmd.pos[2] = 1;
						return false;
					}
					[[fallthrough]];

				case 2:
					if (!slice_intra_DCT(0, (u8*)mb8.Y + 8, DCT_stride, ipu_cmd.pos[2] == 2))
					{
						ipu_cmd.pos[2] = 2;
						return false;
					}
					[[fallthrough]];

				case 3:
					if (!slice_intra_DCT(0, (u8*)mb8.Y + DCT_offset, DCT_stride, ipu_cmd.pos[2] == 3))
					{
						ipu_cmd.pos[2] = 3;
						return false;
					}
					[[fallthrough]];

				case 4:
					if (!slice_intra_DCT(0, (u8*)mb8.Y + DCT_offset + 8, DCT_stride, ipu_cmd.pos[2] == 4))
					{
						ipu_cmd.pos[2] = 4;
						return false;
					}
					[[fallthrough]];

				case 5:
					if (!slice_intra_DCT(1, (u8*)mb8.Cb, decoder_stride >> 1, ipu_cmd.pos[2] == 5))
					{
						ipu_cmd.pos[2] = 5;
						return false;
					}
					[[fallthrough]];

				case 6:
					if (!slice_intra_DCT(2, (u8*)mb8.Cr, decoder_stride >> 1, ipu_cmd.pos[2] == 6))
					{
						ipu_cmd.pos[2] = 6;
						return false;
					}
					break;

				jNO_DEFAULT;
				}

				// Send The MacroBlock via DmaIpuFrom
				idec_color::ipu_csc(mb8, rgb32, decoder.sgn, port.thresholds());

				if (decoder.ofm == 0)
					decoder.SetOutputTo(rgb32);
				else
				{
					idec_color::ipu_dither_sse2(rgb32, rgb16, decoder.dte);
					decoder.SetOutputTo(rgb16);
				}
				ipu_cmd.pos[1] = 2;
				[[fallthrough]];
			case 2:
			{
				if (ready_to_decode == true)
				{
					ready_to_decode = false;
					port.scheduleProcessing(64u); // Should probably be much higher, but myst 3 doesn't like it right now.
					ipu_cmd.pos[1] = 2;
					return false;
				}
				pxAssert(decoder.ipu0_data > 0);
				uint read = port.writeOutputQwords((u32*)decoder.GetIpuDataPtr(), decoder.ipu0_data);
				decoder.AdvanceIpuDataBy(read);

				if (decoder.ipu0_data != 0)
				{
					// IPU FIFO filled up -- Will have to finish transferring later.
					ipu_cmd.pos[1] = 2;
					return false;
				}

				mbaCount = 0;
				if (read)
				{
					ipu_cmd.pos[1] = 3;
					return false;
				}
			}
				[[fallthrough]];

			case 3:
				ready_to_decode = true;
				while (1)
				{
					if (!GETWORD())
					{
						ipu_cmd.pos[1] = 3;
						return false;
					}

					code = UBITS(16);
					if (code >= 0x1000)
					{
						mba = MBA.mba5 + (UBITS(5) - 2);
						break;
					}
					else if (code >= 0x0300)
					{
						mba = MBA.mba11 + (UBITS(11) - 24);
						break;
					}
					else switch (UBITS(11))
					{
						case 8:		/* macroblock_escape */
							mbaCount += 33;
							[[fallthrough]];

						case 15:	/* macroblock_stuffing (MPEG1 only) */
							DUMPBITS(11);
							continue;

						default:	/* end of slice/frame, or error? */
						{
							goto finish_idec;
						}
					}
				}

				DUMPBITS(mba->len);
				mbaCount += mba->mba;

				if (mbaCount)
				{
					decoder.dc_dct_pred[0] =
					decoder.dc_dct_pred[1] =
					decoder.dc_dct_pred[2] = 128 << decoder.intra_dc_precision;
				}
				[[fallthrough]];

			case 4:
				if (!GETWORD())
				{
					ipu_cmd.pos[1] = 4;
					return false;
				}
				break;

			jNO_DEFAULT;
			}

			ipu_cmd.pos[1] = 0;
			ipu_cmd.pos[2] = 0;
		}

finish_idec:
		finishmpeg2sliceIDEC();
		[[fallthrough]];

	case 3:
	{
		u8 bit8;
		u32 start_check;
		if (!getBits8((u8*)&bit8, 0))
		{
			ipu_cmd.pos[0] = 3;
			return false;
		}

		if (bit8 == 0)
		{
			port.alignInputByte();
			do
			{
				if (!port.fillInput(24))
				{
					ipu_cmd.pos[0] = 3;
					return false;
				}
				start_check = UBITS(24);
				if (start_check != 0)
				{
					if (start_check == 1)
					{
						port.setStartCode(true);
					}
					else
					{
						port.setErrorCode(true);
					}
					break;
				}
				DUMPBITS(8);
			} while (1);
		}
	}
		[[fallthrough]];

	case 4:
		if (!getBits32((u8*)&topWord, 0))
		{
			ipu_cmd.pos[0] = 4;
			return false;
		}

		port.setTop(BigEndian(topWord));
		break;

	jNO_DEFAULT;
	}

	return true;
}

void ipuBDEC(tIPU_CMD_BDEC bdec)
{

	decoder.coding_type			= I_TYPE;
	decoder.mpeg1				= ((port.controlWord() >> 23u) & 1u);
	decoder.q_scale_type		= ((port.controlWord() >> 22u) & 1u);
	decoder.intra_vlc_format	= ((port.controlWord() >> 21u) & 1u);
	decoder.scantype			= ((port.controlWord() >> 20u) & 1u);
	decoder.intra_dc_precision	= ((port.controlWord() >> 16u) & 3u);

	//from BDEC value
	decoder.quantizer_scale		= decoder.q_scale_type ? non_linear_quantizer_scale [bdec.fields.QSC] : bdec.fields.QSC << 1;
	decoder.macroblock_modes	= bdec.fields.DT ? DCT_TYPE_INTERLACED : 0;
	decoder.dcr					= bdec.fields.DCR;
	decoder.macroblock_modes	|= bdec.fields.MBI ? MACROBLOCK_INTRA : MACROBLOCK_PATTERN;

	std::memset(&decoder.mb8, 0, sizeof(decoder.mb8));
	std::memset(&decoder.mb16, 0, sizeof(decoder.mb16));
}
bool mpeg2_slice()
{
	int DCT_offset, DCT_stride;

	macroblock_8& mb8 = decoder.mb8;
	macroblock_16& mb16 = decoder.mb16;

	switch (ipu_cmd.pos[0])
	{
	case 0:
		if (decoder.dcr)
		{
			decoder.dc_dct_pred[0] =
			decoder.dc_dct_pred[1] =
			decoder.dc_dct_pred[2] = 128 << decoder.intra_dc_precision;
		}

		port.setErrorCode(false);
		port.setTop(0u);
		std::memset(&mb8, 0, sizeof(mb8));
		std::memset(&mb16, 0, sizeof(mb16));
		[[fallthrough]];

	case 1:
		if (!BitstreamInit())
		{
			ipu_cmd.pos[0] = 1;
			return false;
		}
		[[fallthrough]];

	case 2:
		ipu_cmd.pos[0] = 2;

		// IPU0 isn't ready for data, so let's wait for it to be
		if ((!port.outputDmaActive() || port.outputFifoQwords() || port.outputDmaQwc() == 0) && ipu_cmd.pos[0] <= 3)
		{
			return false;
		}

		if (decoder.macroblock_modes & DCT_TYPE_INTERLACED)
		{
			DCT_offset = decoder_stride;
			DCT_stride = decoder_stride * 2;
		}
		else
		{
			DCT_offset = decoder_stride * 8;
			DCT_stride = decoder_stride;
		}

		if (decoder.macroblock_modes & MACROBLOCK_INTRA)
		{
			switch(ipu_cmd.pos[1])
			{
			case 0:
				decoder.coded_block_pattern = 0x3F;
				[[fallthrough]];

			case 1:
				if (!slice_intra_DCT(0, (u8*)mb8.Y, DCT_stride, ipu_cmd.pos[1] == 1))
				{
					ipu_cmd.pos[1] = 1;
					return false;
				}
				[[fallthrough]];

			case 2:
				if (!slice_intra_DCT(0, (u8*)mb8.Y + 8, DCT_stride, ipu_cmd.pos[1] == 2))
				{
					ipu_cmd.pos[1] = 2;
					return false;
				}
				[[fallthrough]];

			case 3:
				if (!slice_intra_DCT(0, (u8*)mb8.Y + DCT_offset, DCT_stride, ipu_cmd.pos[1] == 3))
				{
					ipu_cmd.pos[1] = 3;
					return false;
				}
				[[fallthrough]];

			case 4:
				if (!slice_intra_DCT(0, (u8*)mb8.Y + DCT_offset + 8, DCT_stride, ipu_cmd.pos[1] == 4))
				{
					ipu_cmd.pos[1] = 4;
					return false;
				}
				[[fallthrough]];

			case 5:
				if (!slice_intra_DCT(1, (u8*)mb8.Cb, decoder_stride >> 1, ipu_cmd.pos[1] == 5))
				{
					ipu_cmd.pos[1] = 5;
					return false;
				}
				[[fallthrough]];

			case 6:
				if (!slice_intra_DCT(2, (u8*)mb8.Cr, decoder_stride >> 1, ipu_cmd.pos[1] == 6))
				{
					ipu_cmd.pos[1] = 6;
					return false;
				}
				break;

			jNO_DEFAULT;
			}

			// Copy macroblock8 to macroblock16 - without sign extension.
			// Manually inlined due to MSVC refusing to inline the SSE-optimized version.
			{
				const u8	*s = (const u8*)&mb8;
				u16			*d = (u16*)&mb16;

				//Y  bias	- 16 * 16
				//Cr bias	- 8 * 8
				//Cb bias	- 8 * 8

				__m128i zeroreg = _mm_setzero_si128();

				for (uint i = 0; i < (256+64+64) / 32; ++i)
				{
					//*d++ = *s++;
					__m128i woot1 = _mm_load_si128((__m128i*)s);
					__m128i woot2 = _mm_load_si128((__m128i*)s+1);
					_mm_store_si128((__m128i*)d,	_mm_unpacklo_epi8(woot1, zeroreg));
					_mm_store_si128((__m128i*)d+1,	_mm_unpackhi_epi8(woot1, zeroreg));
					_mm_store_si128((__m128i*)d+2,	_mm_unpacklo_epi8(woot2, zeroreg));
					_mm_store_si128((__m128i*)d+3,	_mm_unpackhi_epi8(woot2, zeroreg));
					s += 32;
					d += 32;
				}
			}
		}
		else
		{
			if (decoder.macroblock_modes & MACROBLOCK_PATTERN)
			{
				switch (ipu_cmd.pos[1])
				{
				case 0:
				{
					// Get coded block pattern
					const CBPtab* tab;
					u16 code = UBITS(16);

					if (code >= 0x2000)
						tab = CBP_7 + (UBITS(7) - 16);
					else
						tab = CBP_9 + UBITS(9);

					DUMPBITS(tab->len);
					decoder.coded_block_pattern = tab->cbp;
				}
				[[fallthrough]];

				case 1:
					if (decoder.coded_block_pattern & 0x20)
					{
						if (!slice_non_intra_DCT((s16*)mb16.Y, DCT_stride, ipu_cmd.pos[1] == 1))
						{
							ipu_cmd.pos[1] = 1;
							return false;
						}
					}
					[[fallthrough]];

				case 2:
					if (decoder.coded_block_pattern & 0x10)
					{
						if (!slice_non_intra_DCT((s16*)mb16.Y + 8, DCT_stride, ipu_cmd.pos[1] == 2))
						{
							ipu_cmd.pos[1] = 2;
							return false;
						}
					}
					[[fallthrough]];

				case 3:
					if (decoder.coded_block_pattern & 0x08)
					{
						if (!slice_non_intra_DCT((s16*)mb16.Y + DCT_offset, DCT_stride, ipu_cmd.pos[1] == 3))
						{
							ipu_cmd.pos[1] = 3;
							return false;
						}
					}
					[[fallthrough]];

				case 4:
					if (decoder.coded_block_pattern & 0x04)
					{
						if (!slice_non_intra_DCT((s16*)mb16.Y + DCT_offset + 8, DCT_stride, ipu_cmd.pos[1] == 4))
						{
							ipu_cmd.pos[1] = 4;
							return false;
						}
					}
					[[fallthrough]];

				case 5:
					if (decoder.coded_block_pattern & 0x2)
					{
						if (!slice_non_intra_DCT((s16*)mb16.Cb, decoder_stride >> 1, ipu_cmd.pos[1] == 5))
						{
							ipu_cmd.pos[1] = 5;
							return false;
						}
					}
					[[fallthrough]];

				case 6:
					if (decoder.coded_block_pattern & 0x1)
					{
						if (!slice_non_intra_DCT((s16*)mb16.Cr, decoder_stride >> 1, ipu_cmd.pos[1] == 6))
						{
							ipu_cmd.pos[1] = 6;
							return false;
						}
					}
					break;

					jNO_DEFAULT;
				}
			}
			else
				throw std::logic_error("BDEC import: invalid macroblock mode");
		}

		// Send The MacroBlock via DmaIpuFrom
		port.setStartCode(false);
		port.setCodedBlockPattern(decoder.coded_block_pattern);

		decoder.SetOutputTo(mb16);
		[[fallthrough]];
	case 3:
	{
		if (ready_to_decode == true)
		{
			ipu_cmd.pos[0] = 3;
			ready_to_decode = false;
			port.scheduleProcessing(64u); // Should probably be much higher, but myst 3 doesn't like it right now.
			return false;
		}

		pxAssert(decoder.ipu0_data > 0);
		uint read = port.writeOutputQwords((u32*)decoder.GetIpuDataPtr(), decoder.ipu0_data);
		decoder.AdvanceIpuDataBy(read);

		if (decoder.ipu0_data != 0)
		{
			// IPU FIFO filled up -- Will have to finish transferring later.
			ipu_cmd.pos[0] = 3;
			return false;
		}

		mbaCount = 0;
		if (read)
		{
			ipu_cmd.pos[0] = 4;
			return false;
		}
	}
		[[fallthrough]];

	case 4:
	{
		u8 bit8;
		u32 start_check;
		if (!getBits8((u8*)&bit8, 0))
		{
			ipu_cmd.pos[0] = 4;
			return false;
		}

		if (bit8 == 0)
		{
			port.alignInputByte();
			do
			{
				if (!port.fillInput(24))
				{
					ipu_cmd.pos[0] = 4;
					return false;
				}
				start_check = UBITS(24);
				if (start_check != 0)
				{
					if (start_check == 1)
					{
						port.setStartCode(true);
					}
					else
					{
						port.setErrorCode(true);
					}
					break;
				}
				DUMPBITS(8);
			} while (1);
		}
	}
		[[fallthrough]];

	case 5:
		if (!getBits32((u8*)&topWord, 0))
		{
			ipu_cmd.pos[0] = 5;
			return false;
		}

		port.setTop(BigEndian(topWord));
		break;
	}

	ready_to_decode = true;
	return true;
}

#undef jNO_DEFAULT

        Port &port;
        alignas(16) decoder_t decoder{};
        struct { std::array<int,6> pos{}; } ipu_cmd;
        const DCTtab *m_dctTable = nullptr;
        int mbaCount = 0;
        bool ready_to_decode = true;
        bool active = false;
        uint32_t topWord = 0u;
        uint32_t m_opcode = 2u;
        static constexpr uint32_t decoder_stride = 16u;
    };
#pragma warning(pop)
#undef pxAssume
#undef pxAssert
#undef pxAssertMsg
#undef INTRA
#undef QUANT
#undef MC
#undef CODED
#undef FWD
#undef BWD
#undef INTER
#undef W1
#undef W2
#undef W3
#undef W5
#undef W6
#undef W7
}
