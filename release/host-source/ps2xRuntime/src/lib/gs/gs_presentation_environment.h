#pragma once

// Host scanout must not inherit or alter the guest executor's floating-point
// state. This is private L1 code; no game-facing ABI or layout changes.
#include <cerrno>
#include <cfenv>
#include <stdexcept>
#if defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h>
#endif

class GSPresentationEnvironment
{
public:
    GSPresentationEnvironment() : m_mxcsr(_mm_getcsr()), m_errno(errno)
    {
        if (std::fegetenv(&m_saved) != 0)
            throw std::runtime_error("Cannot capture GS presentation floating-point environment");
        if (std::fesetenv(FE_DFL_ENV) != 0)
        {
            (void)std::fesetenv(&m_saved);
            _mm_setcsr(m_mxcsr);
            errno = m_errno;
            throw std::runtime_error("Cannot select GS presentation floating-point environment");
        }
        _mm_setcsr(0x1F80u);
    }

    ~GSPresentationEnvironment() noexcept
    {
        (void)std::fesetenv(&m_saved);
        _mm_setcsr(m_mxcsr);
        errno = m_errno;
    }

    GSPresentationEnvironment(const GSPresentationEnvironment &) = delete;
    GSPresentationEnvironment &operator=(const GSPresentationEnvironment &) = delete;

private:
    std::fenv_t m_saved{};
    unsigned m_mxcsr;
    int m_errno;
};
