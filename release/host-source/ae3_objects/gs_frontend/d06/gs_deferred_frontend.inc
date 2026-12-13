// The trial only overlaps ordinary fields between the three replay checkpoints.
    struct DeferredPresentWindow
    {
        uint64_t first = 0u, step = 0u, last = 0u;

        bool includes(uint64_t tick) const noexcept
        {
            return step && first < tick && tick < last && (tick - first) % step;
        }
    };

    const DeferredPresentWindow &deferredPresentWindow() noexcept
    {
        static const auto window = []() noexcept {
            DeferredPresentWindow out{};
            const char *text = std::getenv("PS2X_RESEARCH_DEFERRED_GS_PRESENT");
            if (!text)
                return out;
            for (const char *name : {"PS2X_RESEARCH_FRAME_TICKS", "PS2X_RESEARCH_WARM_FRAME",
                                     "PS2X_RESEARCH_GS_NOCARD_SNAPSHOT", "PS2X_RESEARCH_GS_PIXEL_WITNESS"})
            {
                const char *value = std::getenv(name);
                if (value && *value && std::strcmp(value, "0") != 0)
                    return DeferredPresentWindow{};
            }
            const char *end = text + std::strlen(text);
            const auto first = std::from_chars(text, end, out.first);
            if (first.ec != std::errc{} || first.ptr == end || *first.ptr != ':')
                return DeferredPresentWindow{};
            const auto step = std::from_chars(first.ptr + 1, end, out.step);
            if (step.ec != std::errc{} || step.ptr == end || *step.ptr != ':')
                return DeferredPresentWindow{};
            const auto last = std::from_chars(step.ptr + 1, end, out.last);
            if (last.ec != std::errc{} || last.ptr != end || !out.first || !out.step ||
                out.last <= out.first || (out.last - out.first) / 2 != out.step ||
                (out.last - out.first) % 2)
                return DeferredPresentWindow{};
            return out;
        }();
        return window;
    }

    using PresentToken = gs_presentation_provenance::Token;
    // This diagnostic sidecar has the same one-GS ownership as `latched`.
    // A pending ticket and the reusable CPU cache keep distinct identities.
    PresentToken s_deferredPresentToken{};
    thread_local PresentToken s_lastAsyncCopy{};

    void reserveDeferredToken(const GS *gs, uint64_t tick)
    {
        using namespace gs_presentation_provenance;
        const std::lock_guard lock(mutex);
        if (sequence == UINT64_MAX)
            throw std::overflow_error("GS deferred present: frame identity exhausted");
        s_deferredPresentToken = {gs, tick, ++sequence, true};
    }

    PresentToken deferredToken(const GS *gs, uint64_t tick)
    {
        const std::lock_guard lock(gs_presentation_provenance::mutex);
        if (s_deferredPresentToken.owner != gs || s_deferredPresentToken.requestTick != tick)
            throw std::logic_error("GS deferred present: completed ticket has no matching field");
        return s_deferredPresentToken;
    }

    void invalidateDeferredToken(const GS *gs)
    {
        const std::lock_guard lock(gs_presentation_provenance::mutex);
        if (s_deferredPresentToken.owner == gs)
            s_deferredPresentToken = {};
    }

    void clearHostPresentationIdentity(const GS *gs)
    {
        if (!deferredPresentWindow().step)
        {
            gs_presentation_provenance::invalidate(gs);
            return;
        }
        // A reset is missing scanout. An older published blank has a real
        // sequence and can be superseded just like an older published image.
        using namespace gs_presentation_provenance;
        const std::lock_guard lock(mutex);
        if (latched.owner == gs)
            latched = {};
    }

    bool olderThanLastPreview(const GS *gs, const PresentToken &token) noexcept
    {
        return token.owner == gs && s_lastAsyncCopy.owner == gs &&
               token.sequence < s_lastAsyncCopy.sequence;
    }
