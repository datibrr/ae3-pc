#pragma once

#include <exception>
#include <stdexcept>
#include <utility>

#ifndef PS2X_STRICT_UNIMPLEMENTED
#define PS2X_STRICT_UNIMPLEMENTED 0
#endif

namespace ps2x::iop::research
{
    // Opt-in research policy; the default keeps the upstream fallback behavior.
    inline constexpr bool strictUnimplemented = PS2X_STRICT_UNIMPLEMENTED != 0;

    class UnimplementedService final : public std::runtime_error
    {
    public:
        using std::runtime_error::runtime_error;
    };

    // IOP cycle accounting is noexcept. Preserve its first strict failure on
    // the EE executor until the outer, throwing run boundary can report it.
    inline thread_local std::exception_ptr deferredFailure;

    inline void deferCurrentFailure() noexcept
    {
        if (!deferredFailure)
            deferredFailure = std::current_exception();
    }

    inline bool hasDeferredFailure() noexcept
    {
        return static_cast<bool>(deferredFailure);
    }

    inline void rethrowDeferredFailure()
    {
        if (auto failure = std::exchange(deferredFailure, {}))
            std::rethrow_exception(failure);
    }
}
