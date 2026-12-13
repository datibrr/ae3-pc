#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>

namespace ps2x::iop::detail
{
    // Single IOP-owner thread. Draining never advances guest/device time.
    // Exactly32MiB of fixed PCM storage; no allocation, loss or overwrite on push.
    class IopSpu2PcmFifo
    {
    public:
        using Frame = std::array<float, 2>;
        static constexpr size_t CapacityBytes = 32u * 1024u * 1024u;
        static constexpr size_t CapacityFrames = CapacityBytes / sizeof(Frame);
        static_assert(sizeof(Frame) == 8u);

        IopSpu2PcmFifo() : m_frames(std::make_unique<Frame[]>(CapacityFrames)) {}
        void reset() noexcept { m_head = 0u; m_count = 0u; }
        [[nodiscard]] size_t size() const noexcept { return m_count; }
        void push(Frame frame, uint64_t cycle)
        {
            if (m_count == CapacityFrames)
                throw std::overflow_error("PCM FIFO full bytes=33554432 frames=" + std::to_string(m_count) +
                                          " IOPcycle=" + std::to_string(cycle) + "; drain consumer required");
            m_frames[(m_head + m_count) % CapacityFrames] = frame;
            ++m_count;
        }
        size_t peek(std::span<Frame> destination) const noexcept
        {
            const size_t count = std::min(m_count, destination.size());
            for (size_t index = 0; index < count; ++index)
                destination[index] = m_frames[(m_head + index) % CapacityFrames];
            return count;
        }
        [[nodiscard]] bool consume(size_t count) noexcept
        {
            if (count > m_count)
                return false;
            m_head = (m_head + count) % CapacityFrames;
            m_count -= count;
            return true;
        }
        size_t drain(std::span<Frame> destination) noexcept
        {
            const size_t count = peek(destination);
            (void)consume(count);
            return count;
        }
    private:
        std::unique_ptr<Frame[]> m_frames;
        size_t m_head = 0u;
        size_t m_count = 0u;
    };
}
