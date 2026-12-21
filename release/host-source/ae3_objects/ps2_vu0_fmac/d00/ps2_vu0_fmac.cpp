#include "research/ae3_frame_costs.h"
// Regular VU0 COP2 FMAC arithmetic only; no EE fetch, dispatch or PC changes.
#include "ps2_runtime.h"
#include "ps2_vu_fmac.h"
#include "ps2x/iop/research_failure.h"
#include <array>
#include <cstddef>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <cmath>
#include <emmintrin.h>

namespace
{
    // Bit converters copied unchanged from canonical110 ps2_runtime.cpp;
    // PS2Recomp eb8688b2fd191129f103a39543002c005b33409c, GPLv3.
template <typename To, typename From>
To copyBits(const From &value)
{
    static_assert(sizeof(To) == sizeof(From), "Float word sizes must agree");
    To result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

    constexpr uint32_t VuSign = 0x80000000u;
    constexpr uint32_t VuMagnitude = 0x7fffffffu;
    constexpr uint32_t VuMaximum = 0x7fffffffu;

    // E=0 inputs are signed zero; E=255 remains finite. Construct a binary64
    // value by bits so an IEEE NaN encoding is never evaluated as a float.
    double vuValue(uint32_t word)
    {
        const uint64_t sign = static_cast<uint64_t>(word & VuSign) << 32u;
        const unsigned exponent = (word >> 23u) & 255u;
        const uint64_t bits = exponent == 0u ? sign : sign |
            (static_cast<uint64_t>(exponent + 896u) << 52u) |
            (static_cast<uint64_t>(word & 0x7fffffu) << 29u);
        return copyBits<double>(bits);
    }

    struct VuResult
    {
        uint32_t word;
        unsigned flags; // Z, S, U, O, in STATUS low-nibble order.
    };

    // Binary64 operations use RTZ below. Removing its low mantissa bits gives
    // the established 24-bit RTZ model without host-float overflow or FTZ.
    // Sony explicitly permits a differing hardware LSB (VU manual 2.2/2.4).
    VuResult vuResult(double value)
    {
        const uint64_t bits = copyBits<uint64_t>(value);
        const uint32_t sign = static_cast<uint32_t>(bits >> 32u) & VuSign;
        const unsigned exponent = static_cast<unsigned>((bits >> 52u) & 2047u);
        const unsigned signFlag = sign ? 2u : 0u;
        if ((bits & 0x7fffffffffffffffull) == 0u)
            return {sign, signFlag | 1u};
        if (exponent < 897u)
            return {sign, signFlag | 5u};
        if (exponent >= 1152u)
            return {sign | VuMaximum, signFlag | 8u};
        return {sign | ((exponent - 896u) << 23u) |
            (static_cast<uint32_t>(bits >> 29u) & 0x7fffffu), signFlag};
    }

    void enterFmacRounding(uint32_t mxcsr) noexcept;

    struct FmacHostEnvironment
    {
        uint32_t mxcsr = _mm_getcsr();
        void enter() const noexcept { enterFmacRounding(mxcsr); }
        ~FmacHostEnvironment() noexcept { _mm_setcsr(mxcsr); }
    };

    enum class FmacOperation { Add, Subtract, Multiply, MultiplyAdd, MultiplySubtract };

struct StateFmac
{
    Ps2VuFmacState &state;
    const std::array<uint32_t, 4> &rightOperand;
    static __m128i load(const std::array<uint32_t, 4> &words) noexcept
    {
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(words.data()));
    }
    __m128i left() const noexcept { return load(state.left); }
    __m128i right() const noexcept { return load(rightOperand); }
    __m128i acc() const noexcept { return load(state.accumulator); }
    uint32_t overflow() const noexcept { return state.accOverflow; }

    void store(__m128i result, unsigned mask, bool toAccumulator, unsigned zeros, unsigned signs) const noexcept
    {
        _mm_storeu_si128(reinterpret_cast<__m128i *>(state.result.data()), result);
        state.mac = zeros | (signs << 4u);
        state.current = (zeros ? 1u : 0u) | (signs ? 2u : 0u);
        state.sticky = state.current;
        if (toAccumulator)
            state.accOverflow = mask == 15u ? 0u : static_cast<uint8_t>(state.accOverflow & ~mask);
    }
};

struct RegisterFmac
{
    R5900Context &ctx;
    unsigned opcode;
    int broadcast;

    __m128i read(unsigned index) const noexcept
    {
        return index ? _mm_castps_si128(ctx.vu0_vf[index]) : _mm_set_epi32(0x3f800000,0,0,0);
    }
    __m128i left() const noexcept { return read((opcode >> 11u) & 31u); }
    __m128i right() const noexcept
    {
        const auto ft = read((opcode >> 16u) & 31u);
        switch (broadcast)
        {
        case 0: return _mm_shuffle_epi32(ft, 0x00);
        case 1: return _mm_shuffle_epi32(ft, 0x55);
        case 2: return _mm_shuffle_epi32(ft, 0xaa);
        case 3: return _mm_shuffle_epi32(ft, 0xff);
        case 4: return _mm_castps_si128(_mm_set1_ps(ctx.vu0_q));
        case 5: return _mm_castps_si128(_mm_set1_ps(ctx.vu0_i));
        default: return ft;
        }
    }
    __m128i acc() const noexcept { return _mm_castps_si128(ctx.vu0_acc); }
    uint32_t overflow() const noexcept { return ctx.vu0_acc_overflow; }

    void store(__m128i result, unsigned mask, bool toAccumulator, unsigned zeros, unsigned signs) const noexcept
    {
        const unsigned fd = (opcode >> 6u) & 31u;
        if (toAccumulator || fd)
        {
            __m128 &dest = toAccumulator ? ctx.vu0_acc : ctx.vu0_vf[fd];
            if (mask != 15u)
            {
                const auto enabled = _mm_set_epi32(1,2,4,8);
                const auto changed = _mm_cmpeq_epi32(_mm_and_si128(enabled, _mm_set1_epi32(mask)), enabled);
                // Inactive result words are zero in the common arithmetic helper.
                result = _mm_or_si128(result, _mm_andnot_si128(changed, _mm_castps_si128(dest)));
            }
            dest = _mm_castsi128_ps(result);
        }
        if (toAccumulator)
            ctx.vu0_acc_overflow = mask == 15u ? 0u : static_cast<uint8_t>(ctx.vu0_acc_overflow & ~mask);
        ctx.vu0_mac_flags = zeros | (signs << 4u);
        const unsigned flags = (zeros ? 1u : 0u) | (signs ? 2u : 0u);
        ctx.vu0_status = static_cast<uint16_t>((ctx.vu0_status & 0xff0u) | flags | (flags << 6u));
    }
};

template<bool Xyz = false, bool Partial = false, class Operands>
bool tryNormalFmacArithmetic(const Operands &src, FmacOperation arithmetic,
                             bool accumulatorDestination, bool cross = false, unsigned laneMask = 0u) noexcept
{
    const bool ternary = arithmetic == FmacOperation::MultiplyAdd || arithmetic == FmacOperation::MultiplySubtract;
    const unsigned destinationMask = Partial ? laneMask : Xyz ? 14u : 15u;
    if (ternary && (Xyz || Partial ? (src.overflow() & destinationMask) : src.overflow()) != 0u)
        return false;

    // With exponents 96..157, rounded products have exponents 65..188.
    // A nonzero ADD or SUB result stays above the subnormal range even
    // after cancellation. Binary32 RTZ therefore has the same Z/S flags
    // and intermediate product as the binary64 model.
    const auto magnitude = _mm_set1_epi32(INT32_MAX);
    const auto zero = _mm_setzero_si128();
    __m128i rejected = zero;
    // Only enabled lanes participate in the bounds check and arithmetic.
    const auto bits = _mm_set_epi32(1, 2, 4, 8);
    const auto active = Partial
        ? _mm_cmpeq_epi32(_mm_and_si128(_mm_set1_epi32(destinationMask), bits), bits)
        : _mm_set_epi32(0, -1, -1, -1);
    const auto normalize = [&](__m128i input) {
        if constexpr (Xyz || Partial)
            input = _mm_and_si128(input, active);
        const auto exponent = _mm_and_si128(input, _mm_set1_epi32(0x7f800000));
        const auto isZero = _mm_cmpeq_epi32(exponent, zero);
        const auto low = _mm_cmpgt_epi32(_mm_set1_epi32(96 << 23), exponent);
        const auto high = _mm_cmpgt_epi32(exponent, _mm_set1_epi32(157 << 23));
        rejected = _mm_or_si128(rejected, _mm_andnot_si128(isZero, _mm_or_si128(low, high)));
        return _mm_castsi128_ps(_mm_andnot_si128(_mm_and_si128(magnitude, isZero), input));
    };
    auto leftWords = src.left();
    auto rightWords = src.right();
    if constexpr (Xyz)
    {
        if (cross)
        {
            // Match the scalar OPM formula for lanes X, Y and Z.
            leftWords = _mm_shuffle_epi32(leftWords, _MM_SHUFFLE(3, 0, 2, 1));
            rightWords = _mm_shuffle_epi32(rightWords, _MM_SHUFFLE(3, 1, 0, 2));
        }
    }
    const auto x = normalize(leftWords);
    const auto y = normalize(rightWords);
    const auto acc = ternary ? normalize(src.acc()) : _mm_setzero_ps();
    if (_mm_movemask_ps(_mm_castsi128_ps(rejected)))
        return false;

    __m128 value;
    switch (arithmetic)
    {
    case FmacOperation::Add: value = _mm_add_ps(x, y); break;
    case FmacOperation::Subtract: value = _mm_sub_ps(x, y); break;
    case FmacOperation::Multiply: value = _mm_mul_ps(x, y); break;
    case FmacOperation::MultiplyAdd: value = _mm_add_ps(acc, _mm_mul_ps(x, y)); break;
    case FmacOperation::MultiplySubtract: value = _mm_sub_ps(acc, _mm_mul_ps(x, y)); break;
    default: return false;
    }

    const auto words = Xyz || Partial ? _mm_and_si128(_mm_castps_si128(value), active) : _mm_castps_si128(value);
    const auto isZero = _mm_cmpeq_epi32(_mm_and_si128(words, magnitude), zero);
    constexpr uint8_t reverseLaneBits[] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    const unsigned zeros = reverseLaneBits[_mm_movemask_ps(_mm_castsi128_ps(isZero))] & destinationMask;
    const unsigned signs = reverseLaneBits[_mm_movemask_ps(value)] & destinationMask;
    src.store(words, destinationMask, accumulatorDestination, zeros, signs);
    return true;
}



#include "packed_binary64.inc"

template<bool Form13 = false>
void calculateFmacArithmetic(Ps2VuFmacState &state, const std::array<uint32_t, 4> &right,
                             FmacOperation arithmetic, unsigned mask, bool cross,
                             bool accumulatorDestination) noexcept
{
    const bool product = Form13 || arithmetic == FmacOperation::Multiply ||
                         arithmetic == FmacOperation::MultiplyAdd ||
                         arithmetic == FmacOperation::MultiplySubtract;
    const bool ternary = arithmetic == FmacOperation::MultiplyAdd ||
                         arithmetic == FmacOperation::MultiplySubtract;
    const bool packed = Form13 || (mask == 15u && !cross);
    PackedArithmetic prepared;
    if (packed)
        prepared = calculatePackedArithmetic(state, right, arithmetic, product, ternary);
    std::array<uint32_t, 4> result{};
    unsigned current = 0u, sticky = 0u, overflow = 0u;
    uint32_t mac = 0u;
    for (unsigned lane = 0; lane < 4u; ++lane)
    {
        const unsigned laneBit = 8u >> lane;
        if ((mask & laneBit) == 0u) continue;
        const double x = packed ? 0.0 : vuValue(state.left[cross ? (lane + 1u) % 3u : lane]);
        const double y = packed ? 0.0 : vuValue(right[cross ? (lane + 2u) % 3u : lane]);
        VuResult value{};
        unsigned multiplicationFlags = 0u;
        if (product)
        {
            const VuResult multiplied = packed ? prepared.products[lane] : vuResult(x * y);
            value = multiplied;
            if (ternary)
            {
                multiplicationFlags = multiplied.flags;
                if (multiplied.flags & 8u)
                {
                    // Product overflow has priority over a saturated ACC.
                    if (arithmetic == FmacOperation::MultiplySubtract)
                    {
                        value.word ^= VuSign;
                        value.flags ^= 2u;
                    }
                }
                else if (state.accOverflow & laneBit)
                {
                    value = {state.accumulator[lane], 8u |
                        ((state.accumulator[lane] & VuSign) ? 2u : 0u)};
                }
                else if (packed)
                    value = prepared.values[lane];
                else
                {
                    const double c = vuValue(state.accumulator[lane]);
                    const double p = vuValue(multiplied.word);
                    value = vuResult(arithmetic == FmacOperation::MultiplyAdd ? c + p : c - p);
                }
            }
        }
        else
            value = packed ? prepared.values[lane]
                           : vuResult(arithmetic == FmacOperation::Add ? x + y : x - y);
        result[lane] = value.word;
        current |= value.flags;
        // Manual 3.3.6 tables distinguish ordinary ACC, saturated ACC,
        // product U/O and final add/sub U/O. A blanket OR of product flags
        // is incorrect, e.g. product UDF with ACC=1 sets US, not ZS.
        unsigned laneSticky = value.flags;
        if (ternary)
        {
            if (state.accOverflow & laneBit)
                laneSticky |= multiplicationFlags;
            else if (multiplicationFlags & 4u)
                laneSticky |= 4u;
            else if ((value.flags & 12u) && !(multiplicationFlags & 8u))
                laneSticky |= multiplicationFlags & 3u;
        }
        sticky |= laneSticky;
        if (value.flags & 8u) overflow |= laneBit;
        for (unsigned flag = 0; flag < 4u; ++flag)
            if (value.flags & (1u << flag)) mac |= laneBit << (4u * flag);
    }
    state.result = result;
    state.mac = mac;
    state.current = current;
    state.sticky = sticky;
    if (accumulatorDestination)
        state.accOverflow = static_cast<uint8_t>((state.accOverflow & ~mask) | overflow);
}

void enterFmacRounding(uint32_t mxcsr) noexcept
{
    // All actual arithmetic is binary64. Preserve the incoming pending flags.
    _mm_setcsr(((mxcsr | static_cast<uint32_t>(_MM_MASK_MASK)) &
        ~(static_cast<uint32_t>(_MM_ROUND_MASK) | 0x8040u)) | _MM_ROUND_TOWARD_ZERO);
}
}

Ps2VuForm13Rounding::Ps2VuForm13Rounding() noexcept : savedMxcsr_(_mm_getcsr())
{
    enterFmacRounding(savedMxcsr_);
}

Ps2VuForm13Rounding::~Ps2VuForm13Rounding() noexcept
{
    _mm_setcsr(savedMxcsr_);
}

void Ps2VuFmacCalculateForm13(Ps2VuForm13Operation operation, bool accumulatorDestination,
                             Ps2VuFmacState &state) noexcept
{
    const auto arithmetic = operation == Ps2VuForm13Operation::Multiply
        ? FmacOperation::Multiply : FmacOperation::MultiplyAdd;
    calculateFmacArithmetic<true>(state, state.right, arithmetic, 15u, false, accumulatorDestination);
}

template<bool Direct, class Target>
static __forceinline bool calculateMacro(uint32_t rawOpcode, Target &state)
{
    const FmacHostEnvironment host;
    const unsigned function = rawOpcode & 63u;
    const unsigned fd = (rawOpcode >> 6u) & 31u;
    const bool accumulatorDestination = function >= 0x3cu;
    const unsigned operation = accumulatorDestination ? (fd << 2u) | (rawOpcode & 3u) : function;
    const bool cross = operation == 0x2eu;
    const unsigned mask = cross ? 14u : (rawOpcode >> 21u) & 15u;
    if (cross && ((rawOpcode >> 21u) & 15u) != 14u) return false;
    FmacOperation arithmetic;
    int broadcast = -1;
    if (operation <= 0x0fu)
    {
        arithmetic = operation < 4u ? FmacOperation::Add : operation < 8u ? FmacOperation::Subtract
            : operation < 12u ? FmacOperation::MultiplyAdd : FmacOperation::MultiplySubtract;
        broadcast = operation & 3u;
    }
    else if (operation >= 0x18u && operation <= 0x1bu)
    {
        arithmetic = FmacOperation::Multiply;
        broadcast = operation & 3u;
    }
    else
    {
        switch (operation)
        {
        case 0x1c: arithmetic=FmacOperation::Multiply; broadcast=4; break;
        case 0x1e: arithmetic=FmacOperation::Multiply; broadcast=5; break;
        case 0x20: arithmetic=FmacOperation::Add; broadcast=4; break;
        case 0x21: arithmetic=FmacOperation::MultiplyAdd; broadcast=4; break;
        case 0x22: arithmetic=FmacOperation::Add; broadcast=5; break;
        case 0x23: arithmetic=FmacOperation::MultiplyAdd; broadcast=5; break;
        case 0x24: arithmetic=FmacOperation::Subtract; broadcast=4; break;
        case 0x25: arithmetic=FmacOperation::MultiplySubtract; broadcast=4; break;
        case 0x26: arithmetic=FmacOperation::Subtract; broadcast=5; break;
        case 0x27: arithmetic=FmacOperation::MultiplySubtract; broadcast=5; break;
        case 0x28: arithmetic=FmacOperation::Add; break;
        case 0x29: arithmetic=FmacOperation::MultiplyAdd; break;
        case 0x2a: arithmetic=FmacOperation::Multiply; break;
        case 0x2c: arithmetic=FmacOperation::Subtract; break;
        case 0x2d: arithmetic=FmacOperation::MultiplySubtract; break;
        case 0x2e: arithmetic=accumulatorDestination ? FmacOperation::Multiply : FmacOperation::MultiplySubtract; break;
        default: return false;
        }
    }
    if constexpr (Direct)
    {
        RegisterFmac operands{state, rawOpcode, broadcast};
        host.enter();
        if (mask == 15u && !cross && tryNormalFmacArithmetic(operands, arithmetic, accumulatorDestination))
            return true;
        if (mask == 14u && tryNormalFmacArithmetic<true>(operands, arithmetic, accumulatorDestination, cross))
            return true;
        if (mask < 14u && tryNormalFmacArithmetic<false, true>(
                operands, arithmetic, accumulatorDestination, false, mask))
            return true;
        return false;
    }
    else
    {
        auto right = state.right;
        if (broadcast >= 0)
            right.fill(broadcast < 4 ? state.right[broadcast] : broadcast == 4 ? state.q : state.i);
        StateFmac operands{state, right};
        host.enter();
        if (mask == 15u && !cross && tryNormalFmacArithmetic(operands, arithmetic, accumulatorDestination))
            return true;
        if (mask == 14u && tryNormalFmacArithmetic<true>(operands, arithmetic, accumulatorDestination, cross))
            return true;
        if (mask < 14u && tryNormalFmacArithmetic<false, true>(
                operands, arithmetic, accumulatorDestination, false, mask))
            return true;
        calculateFmacArithmetic(state, right, arithmetic, mask, cross, accumulatorDestination);
        return true;
    }
}

bool Ps2VuFmacCalculate(uint32_t rawOpcode, Ps2VuFmacState &state)
{
    return calculateMacro<false>(rawOpcode, state);
}

void Ps2Vu0Fmac(R5900Context *ctx, uint32_t rawOpcode)
{
    ae3_frame_costs::MacroSample costSample(0u);
    const auto reject = [&]() -> void {
        const FmacHostEnvironment host;
        std::ostringstream message;
        message << "Strict research: unmodeled VU0 FMAC opcode=0x" << std::hex
            << rawOpcode << " pc=0x" << (ctx ? ctx->pc : 0u);
        throw ps2x::iop::research::UnimplementedService(message.str());
    };
    if (!ctx || (rawOpcode & 0xfe000000u) != 0x4a000000u) reject();
    // Load straight from VF/ACC on the normal-exponent path. A rejection
    // has published no register or flag and uses the existing scalar path.
    if (calculateMacro<true>(rawOpcode, *ctx))
        return;
    Ps2VuFmacState state;
    const unsigned fs = (rawOpcode >> 11u) & 31u, ft = (rawOpcode >> 16u) & 31u;
    const std::array<uint32_t, 4> vf0{0u, 0u, 0u, 0x3f800000u};
    if (fs) std::memcpy(state.left.data(), &ctx->vu0_vf[fs], 16); else state.left = vf0;
    if (ft) std::memcpy(state.right.data(), &ctx->vu0_vf[ft], 16); else state.right = vf0;
    std::memcpy(state.accumulator.data(), &ctx->vu0_acc, 16);
    std::memcpy(&state.q, &ctx->vu0_q, 4);
    std::memcpy(&state.i, &ctx->vu0_i, 4);
    state.accOverflow = ctx->vu0_acc_overflow;
    if (!calculateMacro<false>(rawOpcode, state)) reject();
    const unsigned mask = (rawOpcode >> 21u) & 15u;
    const unsigned fd = (rawOpcode >> 6u) & 31u;
    const bool acc = (rawOpcode & 63u) >= 0x3cu;
    if (acc || fd != 0u)
    {
        __m128 &destination = acc ? ctx->vu0_acc : ctx->vu0_vf[fd];
        if (mask == 15u)
        {
            std::memcpy(&destination, state.result.data(), 16);
        }
        else
        {
            std::array<uint32_t, 4> words{};
            std::memcpy(words.data(), &destination, 16);
            for (unsigned lane = 0; lane < 4u; ++lane)
                if (mask & (8u >> lane)) words[lane] = state.result[lane];
            std::memcpy(&destination, words.data(), 16);
        }
    }
    ctx->vu0_acc_overflow = state.accOverflow;
    ctx->vu0_mac_flags = state.mac;
    ctx->vu0_status = static_cast<uint16_t>((ctx->vu0_status & 0xff0u) |
        state.current | (state.sticky << 6u));
}

bool Ps2Vu0FmacColumnAllowed() noexcept
{
    return !ae3_frame_costs::config.enabled;
}

// Only run adjacent, validated VMULAx, VMADDAy, VMADDAz and VMADDw operations
// as a unit. The caller must rule out any intervening observer or source change.
static bool tryColumn(R5900Context &cpu, unsigned first, unsigned second, unsigned third, unsigned last) noexcept
{
    const unsigned right = (first >> 16) & 31u;
    constexpr unsigned shape = 0xffe007ffu;
    if ((first & shape) != 0x4be001bcu || (second & shape) != 0x4be000bdu ||
        (third & shape) != 0x4be000beu || (last & 0xffe0003fu) != 0x4be0000bu ||
        (((second ^ first) | (third ^ first) | (last ^ first)) & 0x1f0000u))
        return false;

    // E0 is signed zero. E96..157 inputs produce separately rounded products
    // smaller than 2^62, all exact multiples of 2^-85. The four partial sums
    // retain that grid on truncation and have magnitudes below 2^64. Thus
    // neither exceptional exponents nor ACC saturation can occur in this chain.
    __m128i rejected = _mm_setzero_si128();
    const auto input = [&](unsigned index) {
        const auto v = index ? _mm_castps_si128(cpu.vu0_vf[index]) : _mm_set_epi32(0x3f800000,0,0,0);
        const auto mag = _mm_and_si128(v, _mm_set1_epi32(0x7fffffff));
        const auto biased = _mm_add_epi32(mag, _mm_set1_epi32(0x50000000));
        const auto outside = _mm_cmpgt_epi32(biased, _mm_set1_epi32(-0x61000001));
        const auto dropped = _mm_and_si128(mag, outside);
        rejected = _mm_or_si128(rejected, dropped);
        return _mm_castsi128_ps(_mm_xor_si128(v, dropped));
    };
    const auto r = input(right);
    const auto x = input((first >> 11) & 31u);
    const auto y = input((second >> 11) & 31u);
    const auto z = input((third >> 11) & 31u);
    const auto w = input((last >> 11) & 31u);
    if (_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(rejected,_mm_set1_epi32(0x007fffff)))))
        return false;

    const FmacHostEnvironment host;
    host.enter();
    const auto a = _mm_mul_ps(x, _mm_shuffle_ps(r,r,0x00));
    const auto b = _mm_add_ps(a, _mm_mul_ps(y, _mm_shuffle_ps(r,r,0x55)));
    const auto c = _mm_add_ps(b, _mm_mul_ps(z, _mm_shuffle_ps(r,r,0xaa)));
    const auto d = _mm_add_ps(c, _mm_mul_ps(w, _mm_shuffle_ps(r,r,0xff)));

    const auto zero = _mm_setzero_ps();
    const auto priorZero = _mm_or_ps(_mm_cmpeq_ps(c, zero),
        _mm_or_ps(_mm_cmpeq_ps(a, zero), _mm_cmpeq_ps(b, zero)));
    const unsigned priorSigns = _mm_movemask_ps(_mm_or_ps(c, _mm_or_ps(a,b)));
    const unsigned signs = _mm_movemask_ps(d);
    const unsigned zeros = _mm_movemask_ps(_mm_cmpeq_ps(d,zero));
    const unsigned current = (zeros ? 1u : 0u) | (signs ? 2u : 0u);
    const unsigned sticky = current | (_mm_movemask_ps(priorZero) ? 1u : 0u) | (priorSigns ? 2u : 0u);
    constexpr uint8_t reverse[] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    const unsigned dest = (last >> 6) & 31u;
    if (dest) cpu.vu0_vf[dest] = d;
    cpu.vu0_acc = c;
    cpu.vu0_acc_overflow = 0;
    cpu.vu0_status = static_cast<uint16_t>((cpu.vu0_status & 0xff0u) | current | (sticky << 6u));
    cpu.vu0_mac_flags = reverse[zeros] | (reverse[signs] << 4u);
    return true;
}

void Ps2Vu0FmacColumn(R5900Context *cpu, unsigned a, unsigned b, unsigned c, unsigned d)
{
    if (cpu && !ae3_frame_costs::config.enabled && tryColumn(*cpu,a,b,c,d))
        return;
    Ps2Vu0Fmac(cpu,a);
    Ps2Vu0Fmac(cpu,b);
    Ps2Vu0Fmac(cpu,c);
    Ps2Vu0Fmac(cpu,d);
}

// The numerical divide unit is shared with the console-validated EE SRT
// implementation. VU exception flags and publication timing remain separate.
float Ps2EeDivS(float, float);
float Ps2EeSqrtS(float);
float Ps2EeRsqrtS(float, float);

bool Ps2VuFdivCalculate(Ps2VuFdivOperation operation, uint32_t fsBits,
                       uint32_t ftBits, Ps2VuFdivResult &output)
{
    float fs, ft, value;
    std::memcpy(&fs, &fsBits, sizeof(fs));
    std::memcpy(&ft, &ftBits, sizeof(ft));
    switch (operation)
    {
    case Ps2VuFdivOperation::Divide:
        value = Ps2EeDivS(fs, ft);
        break;
    case Ps2VuFdivOperation::SquareRoot:
        value = Ps2EeSqrtS(ft);
        break;
    case Ps2VuFdivOperation::ReciprocalSquareRoot:
        value = Ps2EeRsqrtS(fs, ft);
        break;
    default:
        return false;
    }

    // Hardware captures include negative zero and negative denormals: their
    // sign bit raises I for SQRT/RSQRT even when their magnitude flushes to zero.
    const bool fsZero = (fsBits & 0x7f800000u) == 0u;
    const bool ftZero = (ftBits & 0x7f800000u) == 0u;
    unsigned current = operation != Ps2VuFdivOperation::Divide && (ftBits & VuSign)
        ? 0x10u : 0u;
    if (operation != Ps2VuFdivOperation::SquareRoot && ftZero)
        current |= fsZero ? 0x10u : 0x20u;
    uint32_t word;
    std::memcpy(&word, &value, sizeof(word));
    output = {word, current};
    return true;
}

// Macro FDIV publishes immediately, as before. Micro callers queue these
// same value/exception results using their existing seven/thirteen cycles.
namespace
{
    void vuFdiv(R5900Context *ctx, uint32_t rawOpcode, Ps2VuFdivOperation operation)
    {
        const FmacHostEnvironment host;
        uint32_t fsBits = 0u, ftBits = 0u;
        const auto reject = [&](const char *stage) -> void {
            std::ostringstream message;
            message << "Strict research: unmodeled VU0 FDIV stage=" << stage
                << " opcode=0x" << std::hex << rawOpcode
                << " pc=0x" << (ctx ? ctx->pc : 0u)
                << " fs_bits=0x" << fsBits << " ft_bits=0x" << ftBits;
            throw ps2x::iop::research::UnimplementedService(message.str());
        };
        if (!ctx) reject("null-context");
        const unsigned expected = operation == Ps2VuFdivOperation::Divide ? 0x3bcu :
            operation == Ps2VuFdivOperation::SquareRoot ? 0x3bdu : 0x3beu;
        if ((rawOpcode & 0xfe000000u) != 0x4a000000u ||
            (rawOpcode & 0x7ffu) != expected) reject("unknown-opcode");
        const auto operand = [&](unsigned reg, unsigned component) {
            if (reg == 0u) return component == 3u ? 0x3f800000u : 0u;
            std::array<uint32_t, 4> words{};
            std::memcpy(words.data(), &ctx->vu0_vf[reg], 16);
            return words[component];
        };
        fsBits = operand((rawOpcode >> 11u) & 31u, (rawOpcode >> 21u) & 3u);
        ftBits = operand((rawOpcode >> 16u) & 31u, (rawOpcode >> 23u) & 3u);
        Ps2VuFdivResult result;
        if (!Ps2VuFdivCalculate(operation, fsBits, ftBits, result))
            reject("rsqrt-zero-over-zero");
        std::memcpy(&ctx->vu0_q, &result.word, 4);
        // FDIV changes I/D/IS/DS only, including on value U/O clamping.
        ctx->vu0_status = static_cast<uint16_t>((ctx->vu0_status & 0xfcfu) |
            result.current | (result.current << 6u));
    }
}

void Ps2Vu0Div(R5900Context *ctx, uint32_t rawOpcode)
{
    ae3_frame_costs::MacroSample costSample(1u);
    vuFdiv(ctx, rawOpcode, Ps2VuFdivOperation::Divide);
}

void Ps2Vu0Sqrt(R5900Context *ctx, uint32_t rawOpcode)
{
    ae3_frame_costs::MacroSample costSample(2u);
    vuFdiv(ctx, rawOpcode, Ps2VuFdivOperation::SquareRoot);
}

void Ps2Vu0Rsqrt(R5900Context *ctx, uint32_t rawOpcode)
{
    ae3_frame_costs::MacroSample costSample(3u);
    vuFdiv(ctx, rawOpcode, Ps2VuFdivOperation::ReciprocalSquareRoot);
}
