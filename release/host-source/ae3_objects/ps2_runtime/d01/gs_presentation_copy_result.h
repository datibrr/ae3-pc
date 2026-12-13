#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later

class GS;

// Meaning of a false copy result on the thread that made the copy.
namespace gs_presentation_copy_result
{
    enum class Status { Blank, Unchanged };

    struct Result
    {
        const GS *owner = nullptr;
        Status status = Status::Blank;
    };
    inline thread_local Result latest{};

    inline void begin(const GS *owner) noexcept { latest = {owner, Status::Blank}; }
    inline void unchanged(const GS *owner) noexcept { latest = {owner, Status::Unchanged}; }

    inline Status statusFor(const GS *owner) noexcept
    {
        return latest.owner == owner ? latest.status : Status::Blank;
    }
}
