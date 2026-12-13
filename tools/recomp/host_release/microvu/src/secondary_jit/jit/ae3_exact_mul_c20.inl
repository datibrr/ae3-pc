#include <cstdint>

namespace {


constexpr std::uint32_t signBit = 0x80000000;
constexpr std::uint32_t fractionMask = 0x007fffff;
constexpr std::uint32_t implicitBit = 0x00800000;
constexpr std::uint32_t maxFinite = 0x7f7fffff;
constexpr unsigned zeroFlag = 1;
constexpr unsigned signFlag = 2;
constexpr unsigned underflowFlag = 4;
constexpr unsigned overflowFlag = 8;

struct Operand {
    std::uint32_t significand;
    int exponent;
};

struct Product {
    std::uint32_t word;
    unsigned flags;
    constexpr bool operator==(const Product&) const = default;
};

constexpr Operand unpack(std::uint32_t word) {
    const int exponent = static_cast<int>((word >> 23) & 0xff);
    if (exponent == 0)
        return {0, 0};
    if (exponent == 255)
        return {fractionMask | implicitBit, 127};
    return {(word & fractionMask) | implicitBit, exponent - 127};
}

constexpr Product exactMultiply(std::uint32_t left, std::uint32_t right) {
    const std::uint32_t sign = (left ^ right) & signBit;
    const unsigned flags = sign ? signFlag : 0;
    const Operand a = unpack(left);
    const Operand b = unpack(right);
    const auto product = static_cast<std::uint64_t>(a.significand) * b.significand;
    if (product == 0)
        return {sign, flags | zeroFlag};

    // Both nonzero significands have bit 23 set. Their product leads with bit 46 or 47.
    const bool highBit = (product & (std::uint64_t{1} << 47)) != 0;
    const int shift = highBit ? 24 : 23;
    const int exponent = a.exponent + b.exponent + (highBit ? 1 : 0);
    if (exponent < -126)
        return {sign, flags | zeroFlag | underflowFlag};
    const std::uint64_t maxSignificand = fractionMask | implicitBit;
    if (exponent > 127 || (exponent == 127 && product > (maxSignificand << shift)))
        return {sign | maxFinite, flags | overflowFlag};

    const auto magnitude = (static_cast<std::uint32_t>(exponent + 127) << 23)
        | (static_cast<std::uint32_t>(product >> shift) & fractionMask);
    return {sign | magnitude, flags};
}

// This experimental DLL is selected separately. The primary JIT keeps all
// guards. This emitter handles only the observed full-width MUL instruction.
struct Ae3ExactMulScratch
{
	alignas(16) u32 left[4];
	alignas(16) u32 right[4];
	alignas(16) u32 result[4];
	u32 mac;
	u32 current;
	u32 sticky;
	u32 lanes;
};

static Ae3ExactMulScratch ae3ExactMulScratch;

static void ae3ComputeExactMulC20()
{
	auto& words = ae3ExactMulScratch;
	u32 mac = 0;
	unsigned status = 0;
	for (unsigned lane = 0; lane < words.lanes; ++lane)
	{
		const Product product = exactMultiply(words.left[lane], words.right[lane]);
		words.result[lane] = product.word;
		const u32 mask = 8u >> lane;
		for (unsigned flag = 0; flag < 4; ++flag)
		{
			if (product.flags & (1u << flag))
				mac |= mask << (flag * 4u);
		}
		status |= product.flags;
	}

	// microVU keeps the Z/S lane masks in its denormalized STATUS and
	// stores U/O as single bits before the normal scheduled writeback.
	const u32 underflow = (status & underflowFlag) ? 0x00010000u : 0u;
	const u32 overflow = (status & overflowFlag) ? 0x00020000u : 0u;
	const u32 zs = mac & 0x00ffu;
	words.mac = mac;
	words.current = (zs << 8) | underflow | overflow;
	words.sticky = zs | ((underflow | overflow) << 6);
}

static void ae3EmitExactMul(microVU& mVU, const xmm& fs, const xmm& ft, bool scalarVf0)
{
	xMOVAPS(ptr128[ae3ExactMulScratch.left], fs);
	xMOVAPS(ptr128[ae3ExactMulScratch.right], ft);
	xMOV(ptr32[&ae3ExactMulScratch.lanes], scalarVf0 ? 1u : 4u);
	mVUbackupRegs(mVU, true, false);
	xFastCall(ae3ComputeExactMulC20);
	mVUrestoreRegs(mVU, true, false);
	// The scalar MUL targets VF0. Its product only affects flags.
	if (!scalarVf0)
		xMOVAPS(fs, ptr128[ae3ExactMulScratch.result]);

	if (mFLAG.doFlag)
	{
		xMOV(gprT1, ptr32[&ae3ExactMulScratch.mac]);
		mVUallocMFLAGb(mVU, gprT1, mFLAG.write);
	}
	if (sFLAG.doFlag)
	{
		const x32& status = getFlagReg(sFLAG.write);
		mVUallocSFLAGa(status, sFLAG.lastWrite);
		if (sFLAG.doNonSticky)
		{
			xAND(status, 0xfffc00ffu);
			xOR(status, ptr32[&ae3ExactMulScratch.current]);
		}
		xOR(status, ptr32[&ae3ExactMulScratch.sticky]);
	}
}

} // namespace
