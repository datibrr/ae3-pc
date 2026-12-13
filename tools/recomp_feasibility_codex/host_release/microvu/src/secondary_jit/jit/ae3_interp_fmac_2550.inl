// AE3 compatibility experiment: interpreter-exact host call for exactly two
// VU1 instructions of program 0e7fc14c, selected by guest PC and instruction word in the secondary DLL:
//   0x2550 MULA.xyzw ACC, vf1, vf10  (upper 0x01ea0abe)
//   0x2568 MADDw.xyzw vf6, vf2, vf10w (upper 0x01ea118b)
// Rule taken from the runner interpreter (ps2_vu1_detail.h normalizeOperand, VuRoundingModeGuard,
// VU1Interpreter::normalizeFmacExactResult): operands with exponent 0 become signed zero, exponent 255
// becomes +-0x7f7fffff; product and sum are each rounded toward zero in single precision; zero, overflow
// and underflow are then decided from the double ("long double" under MSVC) value, also rounded toward
// zero. Checked offline against all 20 recorded exponent-255 visits (model_2550_2568.py).
// Flag storage follows ae3EmitExactMul (ae3_exact_mul_c20.inl). The MADD product's Z/S/U/O also go to the
// sticky status like the interpreter's extraSticky.
#include <cfloat>
#include <xmmintrin.h>

namespace {

struct Ae3InterpFmacScratch
{
	alignas(16) u32 left[4];
	alignas(16) u32 right[4];
	alignas(16) u32 acc[4];
	alignas(16) u32 result[4];
	u32 mac;
	u32 current;
	u32 sticky;
	u32 madd; // 0: MULA (left * right), 1: MADDw (acc + left * right.w), 2: MADD (acc + left * right)
};

static Ae3InterpFmacScratch ae3InterpFmacScratch;

static float ae3InterpNormalize(u32 bits)
{
	const u32 exponent = (bits >> 23) & 0xffu;
	if (exponent == 0u)
		bits &= 0x80000000u;
	else if (exponent == 0xffu)
		bits = (bits & 0x80000000u) | 0x7f7fffffu;
	float value;
	std::memcpy(&value, &bits, sizeof(value));
	return value;
}

// Returns flags 1 zero, 2 sign, 4 underflow, 8 overflow and replaces 'value' like the interpreter.
static unsigned ae3InterpFinish(float& value, double exact)
{
	const bool negative = std::signbit(exact);
	const double magnitude = std::fabs(exact);
	unsigned flags = negative ? 2u : 0u;
	u32 bits = negative ? 0x80000000u : 0u;
	if (magnitude == 0.0)
	{
		flags |= 1u;
		std::memcpy(&value, &bits, sizeof(value));
	}
	else if (magnitude > static_cast<double>(FLT_MAX))
	{
		flags |= 8u;
		bits |= 0x7f7fffffu;
		std::memcpy(&value, &bits, sizeof(value));
	}
	else if (magnitude < static_cast<double>(FLT_MIN))
	{
		flags |= 5u;
		std::memcpy(&value, &bits, sizeof(value));
	}
	return flags;
}

static void ae3ComputeInterpFmac2550()
{
	auto& words = ae3InterpFmacScratch;
	const unsigned savedCsr = _mm_getcsr();
	_mm_setcsr(0x1f80u | 0x6000u); // all exceptions masked, round toward zero, no FTZ/DAZ
	u32 mac = 0u;
	unsigned status = 0u, productStatus = 0u;
	u32 productZs = 0u;
	const float w = ae3InterpNormalize(words.right[3]);
	for (unsigned lane = 0; lane < 4u; ++lane)
	{
		const float left = ae3InterpNormalize(words.left[lane]);
		const float right = words.madd == 1u ? w : ae3InterpNormalize(words.right[lane]);
		float product = left * right;
		float value;
		double exact;
		if (words.madd)
		{
			const float acc = ae3InterpNormalize(words.acc[lane]);
			value = acc + product;
			exact = static_cast<double>(acc) + static_cast<double>(left) * static_cast<double>(right);
			const unsigned productFlags = ae3InterpFinish(product, static_cast<double>(left) * static_cast<double>(right));
			productStatus |= productFlags;
			if (productFlags & 1u) productZs |= 8u >> lane;
			if (productFlags & 2u) productZs |= (8u >> lane) << 4u;
		}
		else
		{
			value = product;
			exact = static_cast<double>(left) * static_cast<double>(right);
		}
		const unsigned flags = ae3InterpFinish(value, exact);
		std::memcpy(&words.result[lane], &value, sizeof(value));
		const u32 mask = 8u >> lane;
		for (unsigned flag = 0; flag < 4u; ++flag)
			if (flags & (1u << flag))
				mac |= mask << (flag * 4u);
		status |= flags;
	}
	_mm_setcsr(savedCsr);

	// Same denormalized STATUS layout as ae3ComputeExactMulC20.
	const u32 underflow = (status & 4u) ? 0x00010000u : 0u;
	const u32 overflow = (status & 8u) ? 0x00020000u : 0u;
	const u32 zs = mac & 0x00ffu;
	words.mac = mac;
	words.current = (zs << 8) | underflow | overflow;
	words.sticky = zs | ((underflow | overflow) << 6) | productZs |
		((productStatus & 4u) ? 0x00400000u : 0u) | ((productStatus & 8u) ? 0x00800000u : 0u);
}

// fs: Fs (MULA) or Fs (MADDw source, result register); ft: Ft (MADDw: broadcast w in lane 3);
// acc: ACC register for MADDw, ignored for MULA. The result replaces fs.
static void ae3EmitInterpFmac2550(microVU& mVU, const xmm& fs, const xmm& ft, const xmm& acc, bool madd)
{
	xMOVAPS(ptr128[ae3InterpFmacScratch.left], fs);
	xMOVAPS(ptr128[ae3InterpFmacScratch.right], ft);
	if (madd)
		xMOVAPS(ptr128[ae3InterpFmacScratch.acc], acc);
	xMOV(ptr32[&ae3InterpFmacScratch.madd], madd ? 1u : 0u);
	mVUbackupRegs(mVU, true, false);
	xFastCall(ae3ComputeInterpFmac2550);
	mVUrestoreRegs(mVU, true, false);
	xMOVAPS(fs, ptr128[ae3InterpFmacScratch.result]);

	if (mFLAG.doFlag)
	{
		xMOV(gprT1, ptr32[&ae3InterpFmacScratch.mac]);
		mVUallocMFLAGb(mVU, gprT1, mFLAG.write);
	}
	if (sFLAG.doFlag)
	{
		const x32& status = getFlagReg(sFLAG.write);
		mVUallocSFLAGa(status, sFLAG.lastWrite);
		if (sFLAG.doNonSticky)
		{
			xAND(status, 0xfffc00ffu);
			xOR(status, ptr32[&ae3InterpFmacScratch.current]);
		}
		xOR(status, ptr32[&ae3InterpFmacScratch.sticky]);
	}
}

// 0x25b0 MADD.xyzw: result into fs; MAC/STATUS are handed to the common
// mVUupdateFlags of mVU_FMACc through ae3Interp25b0Flags (same pattern as ae3MaddOverflowZ).
static void ae3EmitInterpMadd25b0(microVU& mVU, const xmm& fs, const xmm& ft, const xmm& acc)
{
	xMOVAPS(ptr128[ae3InterpFmacScratch.left], fs);
	xMOVAPS(ptr128[ae3InterpFmacScratch.right], ft);
	xMOVAPS(ptr128[ae3InterpFmacScratch.acc], acc);
	xMOV(ptr32[&ae3InterpFmacScratch.madd], 2u);
	mVUbackupRegs(mVU, true, false);
	xFastCall(ae3ComputeInterpFmac2550);
	mVUrestoreRegs(mVU, true, false);
	xMOVAPS(fs, ptr128[ae3InterpFmacScratch.result]);
	if (sFLAG.doFlag || mFLAG.doFlag)
	{
		xMOV(gprT1, ptr32[&ae3InterpFmacScratch.mac]);
		xMOV(ptr32[&ae3Interp25b0Flags.mac], gprT1);
		xMOV(gprT1, ptr32[&ae3InterpFmacScratch.current]);
		xMOV(ptr32[&ae3Interp25b0Flags.current], gprT1);
		xMOV(gprT1, ptr32[&ae3InterpFmacScratch.sticky]);
		xMOV(ptr32[&ae3Interp25b0Flags.sticky], gprT1);
		xMOV(ptr32[&ae3Interp25b0Flags.valid], 1u);
	}
}

// Generic stash variant: result into fs, flags handed to mVUupdateFlags through 'flags'.
static void ae3EmitInterpFmacStash(microVU& mVU, const xmm& fs, const xmm& ft, const xmm& acc, u32 mode,
	Ae3InterpFlags& flags)
{
	xMOVAPS(ptr128[ae3InterpFmacScratch.left], fs);
	xMOVAPS(ptr128[ae3InterpFmacScratch.right], ft);
	if (mode != 0u)
		xMOVAPS(ptr128[ae3InterpFmacScratch.acc], acc);
	xMOV(ptr32[&ae3InterpFmacScratch.madd], mode);
	mVUbackupRegs(mVU, true, false);
	xFastCall(ae3ComputeInterpFmac2550);
	mVUrestoreRegs(mVU, true, false);
	xMOVAPS(fs, ptr128[ae3InterpFmacScratch.result]);
	if (sFLAG.doFlag || mFLAG.doFlag)
	{
		xMOV(gprT1, ptr32[&ae3InterpFmacScratch.mac]);
		xMOV(ptr32[&flags.mac], gprT1);
		xMOV(gprT1, ptr32[&ae3InterpFmacScratch.current]);
		xMOV(ptr32[&flags.current], gprT1);
		xMOV(gprT1, ptr32[&ae3InterpFmacScratch.sticky]);
		xMOV(ptr32[&flags.sticky], gprT1);
		xMOV(ptr32[&flags.valid], 1u);
	}
}

} // namespace
