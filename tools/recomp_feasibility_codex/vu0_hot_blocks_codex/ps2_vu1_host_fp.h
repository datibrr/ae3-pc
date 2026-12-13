#pragma once

// Explicit private MSVC-x64 SSE2 input. No raw fenv/FXSAVE image is exported.
#include "ps2x/research_observation.h"
#include <array>
#include <cfenv>
#include <cstdint>
#include <cstring>
#include <exception>
#include <float.h>
#include <stdexcept>
#include <string>
#if defined(_MSC_VER) && defined(_M_X64) && !defined(_M_ARM64EC) && !defined(__clang__)
#define PS2X_VU1_HOST_FP_MSVC_X64 1
#include <immintrin.h>
#else
#define PS2X_VU1_HOST_FP_MSVC_X64 0
#endif

namespace ps2x::research::vu1::hostfp
{
struct Preserve
{
#if PS2X_VU1_HOST_FP_MSVC_X64
    uint32_t mxcsr = _mm_getcsr(); // first observation, before any library call
#endif
    std::fenv_t environment{};
    bool valid = std::fegetenv(&environment) == 0;
    int rounding = std::fegetround();
    bool restored = false;
    Preserve() = default;
    Preserve(const Preserve &) = delete;
    Preserve &operator=(const Preserve &) = delete;

    bool restore() noexcept
    {
        if (restored) return true;
        bool ok = valid && std::fesetenv(&environment) == 0;
#if PS2X_VU1_HOST_FP_MSVC_X64
        _mm_setcsr(mxcsr);
        ok = _mm_getcsr() == mxcsr && ok;
#endif
        ok = std::fegetround() == rounding && ok;
        restored = true;
        return ok;
    }
    ~Preserve() noexcept { if (!restore()) std::terminate(); }
};

struct Input
{
    uint32_t mxcsr = 0, maskRaw = 0, mask = 0, msvcVersion = 0, msvcFullVersion = 0;
    int rounding = -1;
};

struct Capability { uint32_t raw = 0, effective = 0; };
inline Capability capability()
{
#if PS2X_VU1_HOST_FP_MSVC_X64
    // Intel SDM1 11.6.6: named MXCSR_MASK bytes28..31 only; no image export.
    alignas(16) std::array<uint8_t, 512> image{};
    _fxsave64(image.data());
    Capability result;
    std::memcpy(&result.raw, image.data() + 28, sizeof(result.raw));
    result.effective = result.raw != 0u ? result.raw : 0xffbfu; // explicit Intel capability rule
    return result;
#else
    throw std::runtime_error("VU1 host FP input requires native MSVC x64");
#endif
}

inline void validate(const Input &input)
{
#if PS2X_VU1_HOST_FP_MSVC_X64
    static_assert(sizeof(float) == 4 && FLT_MANT_DIG == 24);
    static_assert(sizeof(double) == 8 && DBL_MANT_DIG == 53);
    static_assert(sizeof(long double) == 8 && LDBL_MANT_DIG == DBL_MANT_DIG);
    static_assert(FE_TONEAREST == 0 && FE_DOWNWARD == 0x100 && FE_UPWARD == 0x200 && FE_TOWARDZERO == 0x300);
    if (input.mask != (input.maskRaw != 0u ? input.maskRaw : 0xffbfu) ||
        (input.mask & 0xffbfu) != 0xffbfu || (input.mxcsr & ~0xffffu) != 0u ||
        (input.mxcsr & ~input.mask) != 0u || (input.mxcsr & 0x1f80u) != 0x1f80u ||
        (input.rounding != FE_TONEAREST && input.rounding != FE_DOWNWARD &&
         input.rounding != FE_UPWARD && input.rounding != FE_TOWARDZERO) ||
        uint32_t(input.rounding) != ((input.mxcsr >> 5u) & 0x300u) ||
        input.msvcVersion != _MSC_VER || input.msvcFullVersion != _MSC_FULL_VER)
        throw std::runtime_error("Unsupported/inconsistent VU1 host FP input: mxcsr=" + std::to_string(input.mxcsr) +
            " raw=" + std::to_string(input.maskRaw) + " mask=" + std::to_string(input.mask) +
            " round=" + std::to_string(input.rounding) + " msvc=" + std::to_string(input.msvcVersion) +
            " full=" + std::to_string(input.msvcFullVersion));
#else
    (void)input;
    throw std::runtime_error("VU1 host FP input requires native MSVC x64");
#endif
}

inline Input capture(const Preserve &incoming)
{
#if PS2X_VU1_HOST_FP_MSVC_X64
    if (!incoming.valid) throw std::runtime_error("Cannot capture VU1 host FP environment");
    const auto supported = capability();
    Input result{incoming.mxcsr, supported.raw, supported.effective, _MSC_VER, _MSC_FULL_VER, incoming.rounding};
    validate(result);
    return result;
#else
    (void)incoming;
    throw std::runtime_error("VU1 host FP input requires native MSVC x64");
#endif
}

inline void write(ObservationWriter &writer, const Input &input)
{
    writer.value("host_fp.contract", 1); writer.value("host_fp.mxcsr", input.mxcsr);
    writer.value("host_fp.mxcsr_mask_raw", input.maskRaw); writer.value("host_fp.mxcsr_mask", input.mask);
    writer.value("host_fp.rounding", uint32_t(input.rounding));
    writer.value("host_fp.msvc_ver", input.msvcVersion); writer.value("host_fp.msvc_full_ver", input.msvcFullVersion);
    writer.value("host_fp.x87_captured", 0);
}

class ReplayScope
{
public:
    explicit ReplayScope(const Input &input)
    {
        validate(input);
#if PS2X_VU1_HOST_FP_MSVC_X64
        const auto supported = capability();
        if ((input.mxcsr & ~supported.effective) != 0u)
            throw std::runtime_error("VU1 host FP input unsupported on replay CPU");
        if (std::fesetround(input.rounding) != 0)
            throw std::runtime_error("Cannot set VU1 replay rounding");
        _mm_setcsr(input.mxcsr); // exact captured word; never masked or normalized
        if (_mm_getcsr() != input.mxcsr || std::fegetround() != input.rounding)
            throw std::runtime_error("VU1 host FP replay readback mismatch");
#endif
    }
    void restore()
    {
        if (!m_previous.restore()) throw std::runtime_error("VU1 replay host FP restoration failed");
    }
private:
    Preserve m_previous;
};
} // namespace ps2x::research::vu1::hostfp
