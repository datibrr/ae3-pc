// Experimental SSE2 arithmetic only. Included inside the FMAC private namespace.
struct PackedBinary64
{
    __m128d low;
    __m128d high;
};

__m128d expandPair(__m128i words, __m128i hasExponent)
{
    const auto sign = _mm_slli_epi64(_mm_and_si128(words, _mm_set1_epi64x(VuSign)), 32);
    const auto magnitude = _mm_and_si128(words, _mm_set1_epi64x(VuMagnitude));
    const auto value = _mm_add_epi64(_mm_slli_epi64(magnitude, 29), _mm_set1_epi64x(896ll << 52));
    return _mm_castsi128_pd(_mm_or_si128(sign, _mm_and_si128(value, hasExponent)));
}

PackedBinary64 expandWords(const std::array<uint32_t, 4>& words)
{
    const auto values = _mm_loadu_si128(reinterpret_cast<const __m128i*>(words.data()));
    const auto zero = _mm_setzero_si128();
    const auto hasExponent = _mm_cmpgt_epi32(_mm_and_si128(values, _mm_set1_epi32(0x7f800000)), zero);
    return {
        expandPair(_mm_unpacklo_epi32(values, zero), _mm_unpacklo_epi32(hasExponent, hasExponent)),
        expandPair(_mm_unpackhi_epi32(values, zero), _mm_unpackhi_epi32(hasExponent, hasExponent)),
    };
}

// SSE2 converts the two binary64 lanes to VU words and their Z/S/U/O flags.
// Keep the already rounded binary64 arithmetic and signed zero unchanged.
__m128i roundPair(__m128d value) noexcept
{
    const __m128i bits = _mm_castpd_si128(value);
    const __m128i high = _mm_shuffle_epi32(bits, _MM_SHUFFLE(3, 1, 3, 1));
    const __m128i low = _mm_shuffle_epi32(bits, _MM_SHUFFLE(2, 0, 2, 0));
    const __m128i sign = _mm_and_si128(high, _mm_set1_epi32(INT32_MIN));
    const __m128i magnitude = _mm_and_si128(high, _mm_set1_epi32(INT32_MAX));
    const __m128i exponent = _mm_and_si128(magnitude, _mm_set1_epi32(0x7ff00000));
    const __m128i isZero = _mm_cmpeq_epi32(_mm_or_si128(magnitude, low), _mm_setzero_si128());
    const __m128i roundsToZero = _mm_cmpgt_epi32(_mm_set1_epi32(897 << 20), exponent);
    const __m128i overflows = _mm_cmpgt_epi32(exponent, _mm_set1_epi32(1151 << 20));

    const __m128i truncated = _mm_shuffle_epi32(_mm_srli_epi64(bits, 29), _MM_SHUFFLE(2, 0, 2, 0));
    // Rebase the exponent by 896 in the low 32 bits, then drop the old sign.
    const __m128i rebased = _mm_sub_epi32(truncated, _mm_set1_epi32(-0x40000000));
    const __m128i normalWord = _mm_andnot_si128(_mm_or_si128(roundsToZero, overflows), rebased);
    const __m128i saturated = _mm_or_si128(normalWord, overflows);
    const __m128i words = _mm_or_si128(sign, _mm_and_si128(saturated, _mm_set1_epi32(INT32_MAX)));

    const __m128i underflows = _mm_andnot_si128(isZero, roundsToZero);
    const __m128i zeroAndSign = _mm_or_si128(_mm_and_si128(roundsToZero, _mm_set1_epi32(1)),
                                            _mm_srli_epi32(sign, 30));
    const __m128i rangeFlags = _mm_or_si128(_mm_and_si128(underflows, _mm_set1_epi32(4)),
                                          _mm_and_si128(overflows, _mm_set1_epi32(8)));
    return _mm_unpacklo_epi32(words, _mm_or_si128(zeroAndSign, rangeFlags));
}

std::array<VuResult, 4> roundWords(PackedBinary64 values)
{
    static_assert(sizeof(VuResult) == 8 && offsetof(VuResult, flags) == 4);
    const __m128i low = roundPair(values.low);
    const __m128i high = roundPair(values.high);
    std::array<VuResult, 4> result;
    std::memcpy(result.data(), &low, sizeof(low));
    std::memcpy(result.data() + 2, &high, sizeof(high));
    return result;
}

std::array<VuResult, 4> packedAddSub(PackedBinary64 left, PackedBinary64 right, bool subtract)
{
    if (subtract)
        return roundWords({_mm_sub_pd(left.low, right.low), _mm_sub_pd(left.high, right.high)});
    return roundWords({_mm_add_pd(left.low, right.low), _mm_add_pd(left.high, right.high)});
}

struct PackedArithmetic
{
    std::array<VuResult, 4> products{};
    std::array<VuResult, 4> values{};
};

PackedArithmetic calculatePackedArithmetic(const Ps2VuFmacState& state,
                                           const std::array<uint32_t, 4>& right,
                                           FmacOperation operation, bool product, bool ternary)
{
    PackedArithmetic result;
    const auto leftWide = expandWords(state.left);
    const auto rightWide = expandWords(right);
    if (!product)
    {
        result.values = packedAddSub(leftWide, rightWide, operation == FmacOperation::Subtract);
        return result;
    }

    result.products = roundWords({_mm_mul_pd(leftWide.low, rightWide.low),
                                  _mm_mul_pd(leftWide.high, rightWide.high)});
    if (ternary)
    {
        // The PS2 product is already quantized here. The separate second operation
        // also sees the scalar path's signed-zero representation of underflow.
        const std::array<uint32_t, 4> words{result.products[0].word, result.products[1].word,
                                          result.products[2].word, result.products[3].word};
        result.values = packedAddSub(expandWords(state.accumulator), expandWords(words),
                                     operation == FmacOperation::MultiplySubtract);
    }
    return result;
}
