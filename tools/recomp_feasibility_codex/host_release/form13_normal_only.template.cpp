// Private building block (CLAUDE1). See form13_simd.h.
#include <cstddef>
#include "ps2_vu_fmac.h"
#include "form13_simd.h"
#include <cstring>
#include <emmintrin.h>

namespace form13_simd_detail
{
    // Same names and values the production FMAC namespace defines before it
    // includes packed_binary64.inc. The include below is the unchanged
    // production file, so expandPair and roundPair are identical in source.
    constexpr uint32_t VuSign = 0x80000000u;
    constexpr uint32_t VuMagnitude = 0x7fffffffu;
    constexpr uint32_t VuMaximum = 0x7fffffffu;
    struct VuResult
    {
        uint32_t word;
        unsigned flags; // Z, S, U, O, in STATUS low-nibble order.
    };
    enum class FmacOperation { Add, Subtract, Multiply, MultiplyAdd, MultiplySubtract };

#include "packed_binary64.inc"

    // expandWords without the load: identical integer operations on a register.
    PackedBinary64 expandVector(__m128i values)
    {
        const auto zero = _mm_setzero_si128();
        const auto hasExponent = _mm_cmpgt_epi32(_mm_and_si128(values, _mm_set1_epi32(0x7f800000)), zero);
        return {
            expandPair(_mm_unpacklo_epi32(values, zero), _mm_unpacklo_epi32(hasExponent, hasExponent)),
            expandPair(_mm_unpackhi_epi32(values, zero), _mm_unpackhi_epi32(hasExponent, hasExponent)),
        };
    }

    struct Rounded
    {
        __m128i words; // lane 0..3 = x, y, z, w
        __m128i flags; // Z=1, S=2, U=4, O=8 per lane
    };

    // roundWords without the store: roundPair yields word, flags, word, flags.
    Rounded roundVector(PackedBinary64 values)
    {
        const __m128 low = _mm_castsi128_ps(roundPair(values.low));
        const __m128 high = _mm_castsi128_ps(roundPair(values.high));
        return {_mm_castps_si128(_mm_shuffle_ps(low, high, _MM_SHUFFLE(2, 0, 2, 0))),
                _mm_castps_si128(_mm_shuffle_ps(low, high, _MM_SHUFFLE(3, 1, 3, 1)))};
    }

    __m128i select(__m128i mask, __m128i whenSet, __m128i otherwise)
    {
        return _mm_or_si128(_mm_and_si128(mask, whenSet), _mm_andnot_si128(mask, otherwise));
    }

    __m128i hasBits(__m128i flags, int bits)
    {
        const __m128i wanted = _mm_set1_epi32(bits);
        return _mm_cmpeq_epi32(_mm_and_si128(flags, wanted), wanted);
    }

    __m128i broadcastLane(__m128i value, uint8_t lane)
    {
        switch (lane)
        {
        case 0: return _mm_shuffle_epi32(value, _MM_SHUFFLE(0, 0, 0, 0));
        case 1: return _mm_shuffle_epi32(value, _MM_SHUFFLE(1, 1, 1, 1));
        case 2: return _mm_shuffle_epi32(value, _MM_SHUFFLE(2, 2, 2, 2));
        default: return _mm_shuffle_epi32(value, _MM_SHUFFLE(3, 3, 3, 3));
        }
    }

    // Lane i in movemask bit i  <->  PS2 lane bit 8 >> i.
    constexpr uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};

    __m128i laneMask(uint8_t laneBits)
    {
        return _mm_set_epi32((laneBits & 1u) ? -1 : 0, (laneBits & 2u) ? -1 : 0,
                             (laneBits & 4u) ? -1 : 0, (laneBits & 8u) ? -1 : 0);
    }

    uint32_t laneBits(__m128i mask)
    {
        return kReverse4[_mm_movemask_ps(_mm_castsi128_ps(mask))];
    }

    uint32_t orLanes(__m128i value)
    {
        value = _mm_or_si128(value, _mm_shuffle_epi32(value, _MM_SHUFFLE(1, 0, 3, 2)));
        value = _mm_or_si128(value, _mm_shuffle_epi32(value, _MM_SHUFFLE(2, 3, 0, 1)));
        return static_cast<uint32_t>(_mm_cvtsi128_si32(value));
    }
    bool tryNormalForm13(const std::array<Form13SimdStep, 11>& steps, Form13SimdIo& io)
    {
@@FORM13_NORMAL_SHAPES@@
        const auto magnitudeMask = _mm_set1_epi32(INT32_MAX);
        const auto expMask = _mm_set1_epi32(0x7f800000);
        const auto zero = _mm_setzero_si128();
        __m128i reject = zero;

        // The first two products have exponents 65..188 when both operands
        // are nonzero. Products of those vectors with an entry coefficient
        // have exponents 34..219, and any four-term sum stays within 11..221.
        // Cancellation cannot produce a smaller nonzero result: every
        // rounded term lies on the 2^(34-127-23) binary grid.
        const auto normalize = [&](__m128i input) {
            const auto exponent = _mm_and_si128(input, expMask);
            const auto zeroExponent = _mm_cmpeq_epi32(exponent, zero);
            const auto tooSmall = _mm_cmpgt_epi32(_mm_set1_epi32(96 << 23), exponent);
            const auto tooLarge = _mm_cmpgt_epi32(exponent, _mm_set1_epi32(157 << 23));
            reject = _mm_or_si128(reject, _mm_andnot_si128(zeroExponent, _mm_or_si128(tooSmall, tooLarge)));
            const auto denormalMagnitude = _mm_and_si128(zeroExponent, magnitudeMask);
            return _mm_castsi128_ps(_mm_andnot_si128(denormalMagnitude, input));
        };
        const auto input = [&](unsigned reg) {
            return _mm_loadu_si128(reinterpret_cast<const __m128i*>(io.vf[reg]));
        };
        const auto slot = [&](unsigned index) {
            return normalize(_mm_loadu_si128(reinterpret_cast<const __m128i*>(io.slots[index].data())));
        };
@@FORM13_NORMAL_INPUTS@@
        if (_mm_movemask_ps(_mm_castsi128_ps(reject)))
            return false;

        __m128i stickySign = zero;
        __m128i stickyZero = zero;
        const auto remember = [&](__m128 value) {
            const auto words = _mm_castps_si128(value);
            stickySign = _mm_or_si128(stickySign, words);
            stickyZero = _mm_or_si128(stickyZero, _mm_cmpeq_epi32(_mm_and_si128(words, magnitudeMask), zero));
            return value;
        };
@@FORM13_NORMAL_OPERATIONS@@

        const __m128 values[4] = {a, b, c, d};
        for (unsigned i = 0; i < 4; ++i)
            _mm_storeu_si128(reinterpret_cast<__m128i*>(io.slots[i].data()), _mm_castps_si128(values[i]));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(io.acc.data()), _mm_castps_si128(acc));
        io.accOverflow = 0;
@@FORM13_NORMAL_FLAGS@@
        io.mac = zeroBits | (signBits << 4u);
        const uint32_t current = (zeroBits ? 1u : 0u) | (signBits ? 2u : 0u);
        const uint32_t sticky = (laneBits(stickyZero) ? 1u : 0u) | (laneBits(stickySign) ? 2u : 0u);
        io.status = (io.status & 0xff0u) | current | (sticky << 6u);
        return true;
    }
}

void form13SimdBody(const std::array<Form13SimdStep, 11> &steps, Form13SimdIo &io) noexcept
{
    using namespace form13_simd_detail;
    if (tryNormalForm13(steps, io))
        return;
    __m128i slots[4];
    for (unsigned slot = 0; slot < 4u; ++slot)
        slots[slot] = _mm_loadu_si128(reinterpret_cast<const __m128i *>(io.slots[slot].data()));
    const auto read = [&](uint8_t reg) -> __m128i {
        if (reg == 0u)
            return _mm_set_epi32(0x3f800000, 0, 0, 0); // VF0 = 0, 0, 0, 1
        for (unsigned slot = 0; slot < 4u; ++slot)
            if (io.regs[slot] == reg)
                return slots[slot];
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(io.vf[reg]));
    };
    __m128i acc = _mm_loadu_si128(reinterpret_cast<const __m128i *>(io.acc.data()));
    __m128i accOverflow = laneMask(io.accOverflow);
    __m128i sticky = _mm_setzero_si128();
    __m128i lastFlags = _mm_setzero_si128();
    const __m128i eight = _mm_set1_epi32(8), four = _mm_set1_epi32(4);
    const __m128i three = _mm_set1_epi32(3), two = _mm_set1_epi32(2), twelve = _mm_set1_epi32(12);
    const __m128i zero = _mm_setzero_si128();

    for (const auto &step : steps)
    {
        const PackedBinary64 left = expandVector(read(step.left));
        const PackedBinary64 right = expandVector(broadcastLane(read(step.right), step.broadcast));
        // calculatePackedArithmetic: rounded product first.
        const Rounded product = roundVector({_mm_mul_pd(left.low, right.low),
                                             _mm_mul_pd(left.high, right.high)});
        __m128i words = product.words, flags = product.flags, laneSticky = product.flags;
        if (step.multiplyAdd)
        {
            // packedAddSub(expandWords(accumulator), expandWords(product words), add).
            const PackedBinary64 c = expandVector(acc), p = expandVector(product.words);
            const Rounded sum = roundVector({_mm_add_pd(c.low, p.low), _mm_add_pd(c.high, p.high)});
            // Lane priority of calculateFmacArithmetic: product O, then saturated ACC, else sum.
            const __m128i productOverflow = hasBits(product.flags, 8);
            const __m128i accFlags = _mm_or_si128(eight, _mm_and_si128(_mm_srli_epi32(acc, 30), two));
            words = select(productOverflow, product.words, select(accOverflow, acc, sum.words));
            flags = select(productOverflow, product.flags, select(accOverflow, accFlags, sum.flags));
            // Sticky table: saturated ACC adds all product flags; else product U adds U;
            // else a U/O result without product O adds the product Z/S bits.
            const __m128i productUnderflow = hasBits(product.flags, 4);
            const __m128i rangeResult = _mm_xor_si128(_mm_cmpeq_epi32(_mm_and_si128(flags, twelve), zero),
                                                      _mm_set1_epi32(-1));
            const __m128i zeroSign = _mm_and_si128(_mm_andnot_si128(productOverflow, rangeResult),
                                                   _mm_and_si128(product.flags, three));
            const __m128i extra = select(accOverflow, product.flags, select(productUnderflow, four, zeroSign));
            laneSticky = _mm_or_si128(flags, extra);
        }
        sticky = _mm_or_si128(sticky, laneSticky);
        lastFlags = flags;
        if (step.target == 4u)
        {
            acc = words;
            accOverflow = hasBits(flags, 8); // mask 15: every lane is replaced
        }
        else
            slots[step.target] = words;
    }

    for (unsigned slot = 0; slot < 4u; ++slot)
        _mm_storeu_si128(reinterpret_cast<__m128i *>(io.slots[slot].data()), slots[slot]);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(io.acc.data()), acc);
    io.accOverflow = static_cast<uint8_t>(laneBits(accOverflow));
    // Only the last step's MAC and current flags remain visible to the caller.
    uint32_t mac = 0u;
    for (unsigned flag = 0; flag < 4u; ++flag)
        mac |= laneBits(hasBits(lastFlags, 1 << flag)) << (4u * flag);
    io.mac = mac;
    io.status = (io.status & 0xFF0u) | orLanes(lastFlags) | (orLanes(sticky) << 6u);
}
