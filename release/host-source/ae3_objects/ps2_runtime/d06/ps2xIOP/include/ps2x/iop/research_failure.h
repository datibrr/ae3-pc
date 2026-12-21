#pragma once

#include <exception>
#include <optional>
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
    // Nur belegt, wenn tatsächlich eine Ausnahme vorliegt: has_value() == static_cast<bool>(*deferredFailure).
    inline thread_local std::optional<std::exception_ptr> deferredFailure;

    inline void deferCurrentFailure() noexcept
    {
        if (!deferredFailure.has_value())
        {
            if (std::exception_ptr current = std::current_exception())
                deferredFailure.emplace(std::move(current));
        }
    }

    inline bool hasDeferredFailure() noexcept
    {
        return deferredFailure.has_value();
    }

    inline void rethrowDeferredFailure()
    {
        if (deferredFailure.has_value())
        {
            std::exception_ptr failure = std::move(*deferredFailure);
            deferredFailure.reset(); // exakt vor dem Rethrow leeren
            std::rethrow_exception(std::move(failure));
        }
    }
}
