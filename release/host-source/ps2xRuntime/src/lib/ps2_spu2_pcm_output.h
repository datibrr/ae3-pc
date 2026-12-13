#pragma once

#include "host_field_pause.h"
#include "ps2_host_backend.h"
#include "../../../ps2xIOP/src/emulator/core/iop_spu2_pcm_host.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <span>
#include <thread>

namespace ps2x::host
{
    // One IOP producer, one existing Raylib audio callback consumer. Full writes
    // refuse without mutation. Underrun silence belongs only to the host clock;
    // every submitted guest frame remains ordered and is consumed exactly once.
    class Spu2PcmQueue
    {
    public:
        using Frame = ps2x::iop::detail::IopSpu2PcmFifo::Frame;
        static constexpr size_t CapacityFrames = 4096u;
        static_assert(std::atomic<uint64_t>::is_always_lock_free);

        [[nodiscard]] bool submit(std::span<const Frame> frames) noexcept
        {
            const uint64_t write = m_write.load(std::memory_order_relaxed);
            const uint64_t read = m_read.load(std::memory_order_acquire);
            if (frames.size() > CapacityFrames - static_cast<size_t>(write - read))
                return false;
            for (size_t i = 0u; i < frames.size(); ++i)
                m_frames[(write + i) % CapacityFrames] = frames[i];
            m_write.store(write + frames.size(), std::memory_order_release);
            return true;
        }

        size_t render(float *output, unsigned frameCount) noexcept
        {
            if (ae3::host::fieldPcmPaused.load(std::memory_order_acquire))
            {
                std::fill_n(output, static_cast<size_t>(frameCount) * 2u, 0.0f);
                return 0u;
            }
            const uint64_t read = m_read.load(std::memory_order_relaxed);
            const uint64_t write = m_write.load(std::memory_order_acquire);
            const size_t count = std::min<size_t>(static_cast<size_t>(write - read), frameCount);
            for (size_t i = 0u; i < count; ++i)
            {
                const auto &frame = m_frames[(read + i) % CapacityFrames];
                output[i * 2u] = frame[0];
                output[i * 2u + 1u] = frame[1];
            }
            std::fill(output + count * 2u, output + static_cast<size_t>(frameCount) * 2u, 0.0f);
            m_read.store(read + count, std::memory_order_release);
            m_silence.fetch_add(frameCount - count, std::memory_order_relaxed);
            return count;
        }
        [[nodiscard]] uint64_t submitted() const noexcept { return m_write.load(std::memory_order_acquire); }
        [[nodiscard]] uint64_t consumed() const noexcept { return m_read.load(std::memory_order_acquire); }
        [[nodiscard]] uint64_t silence() const noexcept { return m_silence.load(std::memory_order_relaxed); }

    private:
        std::array<Frame, CapacityFrames> m_frames{};
        std::atomic<uint64_t> m_write{0u}, m_read{0u}, m_silence{0u};
    };

    class Spu2PcmOutput
    {
    public:
        using Frame = Spu2PcmQueue::Frame;
        Spu2PcmOutput() = default;
        Spu2PcmOutput(const Spu2PcmOutput &) = delete;
        Spu2PcmOutput &operator=(const Spu2PcmOutput &) = delete;
        ~Spu2PcmOutput() { close(); }

        [[nodiscard]] bool submit(std::span<const Frame> frames, unsigned rate)
        {
            using Error = ps2x::iop::research::UnimplementedService;
            if (rate != 48000u || frames.size() > Spu2PcmQueue::CapacityFrames)
                throw Error("SPU2 PCM: unsupported rate or output block");
            if (frames.empty())
                return true;
            ensureStream();
            if (s_callbackFault.load(std::memory_order_acquire))
                throw Error("SPU2 PCM: audio callback lost its live owner");
            if (!m_queue.submit(frames))
                return false;
            if (!m_started)
            {
                // Publish owned input before the first real callback can run.
                PlayAudioStream(m_stream);
                m_started = true;
            }
            return true;
        }

        void close() noexcept
        {
            if (!m_stream.buffer)
                return;
            if (IsAudioDeviceReady())
            {
                // Bounded host-output shutdown only; never changes a guest
                // clock. Preserve accepted frames until the callback reads them.
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
                while (m_started && consumed() != submitted() && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                // The pinned Raylib mixer invokes callbacks under its audio
                // lock. Stop waits for an in-flight callback, then detaching
                // prevents every future callback before this queue is freed.
                StopAudioStream(m_stream);
                SetAudioStreamCallback(m_stream, nullptr);
                auto *expected = this;
                (void)s_owner.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
                UnloadAudioStream(m_stream);
            }
            else
            {
                auto *expected = this;
                (void)s_owner.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
                std::fprintf(stderr, "[spu2-pcm:close] audio device lifetime ended before output\n");
            }
            std::fprintf(stderr, "[spu2-pcm:close] submitted=%llu consumed=%llu pending=%llu host_silence=%llu\n",
                static_cast<unsigned long long>(submitted()), static_cast<unsigned long long>(consumed()),
                static_cast<unsigned long long>(submitted() - consumed()), static_cast<unsigned long long>(m_queue.silence()));
            m_stream = {};
            m_started = false;
        }
        [[nodiscard]] uint64_t submitted() const noexcept { return m_queue.submitted(); }
        [[nodiscard]] uint64_t consumed() const noexcept { return m_queue.consumed(); }

    private:
        void ensureStream()
        {
            using Error = ps2x::iop::research::UnimplementedService;
            if (m_stream.buffer)
            {
                if (!IsAudioDeviceReady())
                    throw Error("SPU2 PCM: live output device unavailable");
                return;
            }
            if (!IsAudioDeviceReady())
                throw Error("SPU2 PCM: host audio device unavailable");
            AudioStream stream = LoadAudioStream(48000u, 32u, 2u);
            if (!IsAudioStreamValid(stream) || stream.sampleRate != 48000u ||
                stream.sampleSize != 32u || stream.channels != 2u)
            {
                if (stream.buffer)
                    UnloadAudioStream(stream);
                throw Error("SPU2 PCM: float32 stereo output creation failed");
            }
            auto *expected = static_cast<Spu2PcmOutput *>(nullptr);
            if (!s_owner.compare_exchange_strong(expected, this, std::memory_order_acq_rel))
            {
                UnloadAudioStream(stream);
                throw Error("SPU2 PCM: output already has a different live owner");
            }
            s_callbackFault.store(false, std::memory_order_release);
            m_stream = stream;
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            const char *muted = std::getenv("PS2X_RESEARCH_AUDIO_MUTED");
            if (muted && std::strcmp(muted, "1") == 0)
            {
                // Diagnostic loudness only. The existing callback still reads
                // every submitted frame; guest/device timing is unchanged.
                SetAudioStreamVolume(m_stream, 0.0f);
                std::fprintf(stderr, "[spu2-pcm:output] research_muted=1\n");
            }
#endif
            SetAudioStreamCallback(m_stream, &render);
        }
        static void render(void *buffer, unsigned frameCount) noexcept
        {
            auto *owner = s_owner.load(std::memory_order_acquire);
            if (!owner || !buffer)
            {
                // Exceptions cannot cross the C audio callback. Latch a strict
                // producer-side failure; no missing-owner success is reported.
                s_callbackFault.store(true, std::memory_order_release);
                if (buffer)
                    std::fill_n(static_cast<float *>(buffer), static_cast<size_t>(frameCount) * 2u, 0.0f);
                return;
            }
            (void)owner->m_queue.render(static_cast<float *>(buffer), frameCount);
        }
        Spu2PcmQueue m_queue;
        AudioStream m_stream{};
        bool m_started = false;
        inline static std::atomic<Spu2PcmOutput *> s_owner{nullptr};
        inline static std::atomic<bool> s_callbackFault{false};
    };
}
