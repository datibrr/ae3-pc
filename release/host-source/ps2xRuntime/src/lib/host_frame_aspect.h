#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>

namespace ae3::host
{
enum class FrameAspect { Standard, Wide, Hold };

// One EE/VBlank writer and one display reader. A slot carries both the field
// and its mode in a single word, so a wrapped slot cannot match a late frame.
class FrameAspectHistory
{
public:
    void observe(uint64_t field, uint32_t wide, uint32_t refresh) noexcept
    {
        if (field == 0u || field > (std::numeric_limits<uint64_t>::max() >> 2u))
            return;
        uint64_t mode = Unknown;
        if (wide <= 1u && refresh <= 3u)
            mode = refresh != 0u ? Refreshing : wide != 0u ? Widescreen : Standard;
        m_samples[field % m_samples.size()].store((field << 2u) | mode, std::memory_order_release);
        m_latest.store(field, std::memory_order_release);
    }

    [[nodiscard]] FrameAspect forCopiedFrame(uint64_t requested, uint64_t guestField) const noexcept
    {
        if (requested == 0u || requested > guestField)
            return FrameAspect::Standard;
        // A synchronous GS latch can become visible just before the EE hook.
        if (requested == guestField && requested > m_latest.load(std::memory_order_acquire))
            return FrameAspect::Hold;
        const uint64_t sample = m_samples[requested % m_samples.size()].load(std::memory_order_acquire);
        if ((sample >> 2u) != requested)
            return FrameAspect::Standard;

        switch (sample & 3u)
        {
        case Widescreen: return FrameAspect::Wide;
        case Refreshing: return FrameAspect::Hold;
        default: return FrameAspect::Standard;
        }
    }

private:
    static constexpr uint64_t Unknown = 0u;
    static constexpr uint64_t Standard = 1u;
    static constexpr uint64_t Widescreen = 2u;
    static constexpr uint64_t Refreshing = 3u;
    std::array<std::atomic<uint64_t>, 64> m_samples{};
    std::atomic<uint64_t> m_latest{0u};
};
}
