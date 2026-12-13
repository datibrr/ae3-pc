#pragma once

// Private diagnostic sidecar: no GS object field, public ABI or device call.
// Publication and rememberCopied are called only while the caller owns its
// existing GS presentation mutex. A different GS owner fails closed.
#if !defined(PS2X_RESEARCH_PRESENTATION_PROVENANCE_1) || PS2X_RESEARCH_PRESENTATION_PROVENANCE_1 != 1
#error Presentation provenance requires the explicit private CPP diagnostic
#endif
#include <cstdint>
#include <limits>
#include <mutex>
#include <ostream>

namespace gs_presentation_provenance
{
    struct Token
    {
        const void *owner = nullptr;
        uint64_t requestTick = 0u;
        uint64_t sequence = 0u;
        bool valid = false;
    };
    inline std::mutex mutex;
    inline Token latched{};
    inline uint64_t sequence = 0u;
    inline thread_local Token copied{};

    inline void publish(const void *owner, uint64_t requestTick, bool valid)
    {
        const std::lock_guard lock(mutex);
        if (sequence == std::numeric_limits<uint64_t>::max())
        {
            latched = {}; // Never wrap/reuse a publication identity.
            return;
        }
        latched = {owner, requestTick, ++sequence, valid};
    }

    inline void invalidate(const void *owner)
    {
        const std::lock_guard lock(mutex);
        if (latched.owner == owner) latched.valid = false;
    }

    inline void clearCopied() noexcept { copied = {}; }

    inline void rememberCopied(const void *owner)
    {
        const std::lock_guard lock(mutex);
        copied = latched.owner == owner ? latched : Token{};
    }

    inline Token copiedFor(const void *owner) noexcept
    {
        return copied.owner == owner ? copied : Token{};
    }

    // This identifies the completed GS scanout request, not an inferred
    // animation frame. No pointer/address is written to the metadata.
    inline void writeJson(std::ostream &output, const Token &token)
    {
        output << ",\"frame_tick_known\":" << (token.valid ? "true" : "false")
               << ",\"frame_tick_meaning\":\"completed_GS_presentation_request\""
               << ",\"copied_binding_known\":" << (token.valid ? "true" : "false")
               << ",\"presentation_request_tick\":";
        if (token.valid) output << token.requestTick; else output << "null";
        output << ",\"latch_sequence\":";
        if (token.valid) output << token.sequence; else output << "null";
    }
}
