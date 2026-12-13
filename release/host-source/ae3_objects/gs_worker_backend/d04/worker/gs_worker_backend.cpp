#include "research/ae3_frame_costs.h"
#include "gs_deferred_presentation.h"
#include "gs_pipelined_presentation.h"
#include "gs_privileged_snapshot.h"
#include "gs_synchronized_presentation.h"
#include "gs_worker_backend.h"
#include "gs_raw_gif_sink.h"
#include "gs_path1_arena_token.h"
#include "ps2_vu1_path1_release.h"
#include "gs_nocard_trace.h"
#if __has_include("gs_pixel_witness.h")
#include "gs_pixel_witness.h"
#define GS_WORKER_PIXEL_WITNESS 1
#endif
#include "ps2x/iop/research_failure.h"
#include <array>
#include <atomic>
#include <cerrno>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <float.h>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h>
#endif

namespace
{
    struct HostEnvironment
    {
#if !(defined(_WIN32) && defined(_M_X64) && !defined(USE_SSE2NEON))
        std::fenv_t floating{};
#endif
        unsigned mxcsr = 0u;
        int error = 0;
        explicit HostEnvironment(bool capture = true)
        {
            if (!capture) return;
            mxcsr = _mm_getcsr();
            error = errno;
#if !(defined(_WIN32) && defined(_M_X64) && !defined(USE_SSE2NEON))
            if (std::fegetenv(&floating) != 0)
            {
                errno = error;
                throw std::runtime_error("GS worker: cannot capture floating-point environment");
            }
            errno = error;
#endif
        }
        void restore() const noexcept
        {
#if !(defined(_WIN32) && defined(_M_X64) && !defined(USE_SSE2NEON))
            (void)std::fesetenv(&floating);
#endif
            _mm_setcsr(mxcsr);
            errno = error;
        }
        void requireMaskedExceptions() const
        {
            // Moving a synchronous hardware FP trap to another thread is not
            // an admitted research contract. Preserve RC/DAZ/FTZ per command.
#if defined(_WIN32) && defined(_M_X64) && !defined(USE_SSE2NEON)
            // The Windows x64 CRT reads and restores the same MXCSR state.
            if ((mxcsr & 0x1F80u) != 0x1F80u)
#else
            const unsigned control = _control87(0u, 0u);
            if ((mxcsr & 0x1F80u) != 0x1F80u || (control & _MCW_EM) != _MCW_EM)
#endif
                throw std::runtime_error("GS worker: unmasked host FP exceptions unsupported");
        }
    };

    struct HostScope
    {
        HostEnvironment saved;
        ~HostScope() { saved.restore(); }
    };

    class GSWorkerBackend final : public GSRasterBackend, public GSPrivilegedSnapshotSink, public GSRawGifSink,
                                  public GSSynchronizedPresentationSink,
                                  public GSDeferredPresentationSink, public gs_path1_arena::MarkQueue
    {
        // Each counter has one publisher and one waiter. The producer mutex
        // also serializes callers while they wait for capacity or completion.
        static constexpr uint64_t waitingBit = uint64_t{1} << 62;
        static constexpr uint64_t terminalBit = uint64_t{1} << 63;
        static constexpr uint64_t sequenceMask = waitingBit - 1;

        // Returns whether a waiter was actually notified.
        static bool publish(std::atomic<uint64_t>& counter, uint64_t value) noexcept
        {
            if (!(counter.exchange(value, std::memory_order_release) & waitingBit))
                return false;
            counter.notify_one();
            return true;
        }

        // Publishes without waking. A waiter's bit stays in the counter, so the
        // next regular publish still sees it and delivers the postponed wake.
        static bool publishQuiet(std::atomic<uint64_t>& counter, uint64_t value) noexcept
        {
            uint64_t current = counter.load(std::memory_order_relaxed);
            while (!counter.compare_exchange_weak(current, value | (current & waitingBit),
                       std::memory_order_release, std::memory_order_relaxed))
            {
            }
            return (current & waitingBit) != 0u;
        }

        // Startup choice, resolved once. 1 keeps the previous wake per raw fragment.
        static uint32_t rawWakeBatch()
        {
            const char* value = std::getenv("PS2X_RESEARCH_GS_RAW_WAKE_BATCH");
            if (!value || !*value)
                return 1u;
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(value, &end, 10);
            if (*end != '\0' || parsed == 0u || parsed > 4096u)
                throw std::invalid_argument("GS worker: PS2X_RESEARCH_GS_RAW_WAKE_BATCH must be 1..4096");
            return static_cast<uint32_t>(parsed);
        }

        // Startup choice, resolved once: print the three producer counters at destruction.
        static bool rawWakeCountRequested() noexcept
        {
            const char* value = std::getenv("PS2X_RESEARCH_GS_RAW_WAKE_COUNT");
            return value && value[0] == '1' && value[1] == '\0';
        }

        static void waitForChange(std::atomic<uint64_t>& counter, uint64_t observed) noexcept
        {
            if (!(observed & waitingBit))
            {
                if (!counter.compare_exchange_strong(observed, observed | waitingBit,
                        std::memory_order_acq_rel, std::memory_order_acquire))
                    return;
                observed |= waitingBit;
            }
            counter.wait(observed, std::memory_order_acquire);
        }

        const bool m_rawGif = gsRawGifRequested();
        GSRawGifSink* m_rawSink = nullptr;
        struct Command
        {
            HostEnvironment environment{false};
            gs_nocard_trace::Context trace{};
#if defined(GS_WORKER_PIXEL_WITNESS)
            gs_pixel_witness::Current witness{};
#endif
            std::function<void(GSRasterBackend &)> run;
            std::array<uint8_t, 128> smallRaw;
            std::vector<uint8_t> largeRaw;
            uint32_t rawSize = 0u;
            bool rawFinal = false;
            const uint8_t* borrowedRaw = nullptr; // Core-Ringbereich, gehalten bis zur nächsten Marke
            bool hasPath1Mark = false;            // Freigabemarke statt Arbeit
            uint64_t path1Mark = 0u;
            uint64_t costFrame = ae3_frame_costs::noFrame;
            bool costFieldEnd = false;
            size_t uploadBytes = 0u;

            void clearPayload() noexcept
            {
                if (rawSize > smallRaw.size() && !borrowedRaw)
                    std::vector<uint8_t>().swap(largeRaw);
                rawSize = 0u;
                borrowedRaw = nullptr;
                hasPath1Mark = false;
                run = {};
            }
        };

    public:
        GSWorkerBackend(std::unique_ptr<GSRasterBackend> backend, size_t commands, size_t bytes)
             : m_backend(std::move(backend)), m_maxCommands(commands), m_maxUploadBytes(bytes),
              m_wantsPrivilegedSnapshots([&] {
                  const auto* sink=dynamic_cast<const GSPrivilegedSnapshotSink*>(m_backend.get());
                  return sink && sink->wantsPrivilegedSnapshots();
              }()),
              m_synchronizedPresentation([&] {
                  auto* sink = dynamic_cast<GSSynchronizedPresentationSink*>(m_backend.get());
                  return sink && sink->supportsSynchronizedPresentation() ? sink : nullptr;
              }()),
              m_pipelinedPresentation([&] {
                  auto* sink = dynamic_cast<GSPipelinedPresentationSink*>(m_backend.get());
                  return m_synchronizedPresentation && sink && sink->supportsPipelinedPresentation() ? sink : nullptr;
              }())
        {
            if (!m_backend || commands == 0u || bytes == 0u)
                throw std::invalid_argument("GS worker: invalid backend or queue limit");
            if (m_rawGif)
            {
                auto* sink = dynamic_cast<GSRawGifSink*>(m_backend.get());
                m_rawSink = sink && sink->rawGifEnabled() ? sink : nullptr;
                if (!m_rawSink) throw std::runtime_error("GS raw: worker requires a raw-capable hardware backend");
            }
            m_queue.resize(m_maxCommands);
            m_costBuffer = ae3_frame_costs::prepareWorkerBuffer();
            m_thread = std::thread([this] { work(); });
            if (m_rawGif)
            {
                gs_path1_arena::MarkQueue* expected = nullptr;
                if (!gs_path1_arena::markQueue.compare_exchange_strong(expected, this))
                    throw std::logic_error("GS raw: second PATH1 arena worker");
            }
        }
        ~GSWorkerBackend() override
        {
            const HostScope caller;
            gs_path1_arena::MarkQueue* self = this; // vor dem Join: keine neuen Marken mehr
            gs_path1_arena::markQueue.compare_exchange_strong(self, nullptr);
            stopAndJoin();
            if (m_deferredSubmitted)
                std::fprintf(stderr, "[gs-deferred-present] submitted=%llu taken=%llu\n",
                             static_cast<unsigned long long>(m_deferredSubmitted),
                             static_cast<unsigned long long>(m_deferredTaken));
            if (m_rawWakeCount)
                std::fprintf(stderr, "[gs-raw-wake] batch=%u quiet=%llu regular=%llu ready_notifies=%llu\n",
                    m_rawWakeBatch, static_cast<unsigned long long>(m_quietPublishes),
                    static_cast<unsigned long long>(m_regularPublishes),
                    static_cast<unsigned long long>(m_readyNotifies));
            // Destructors cannot throw. Preserve an otherwise unobserved
            // failure on the destroying executor's existing strict channel.
            if (m_failure && !m_failureObserved)
            {
                try { std::rethrow_exception(m_failure); }
                catch (...) { ps2x::iop::research::deferCurrentFailure(); }
                std::fputs("[GS worker] unobserved shutdown failure deferred\n", stderr);
            }
        }


        bool wantsPrivilegedSnapshots() const noexcept override
        {
            return m_wantsPrivilegedSnapshots;
        }
        void preparePrivilegedSnapshot(const GSPrivilegedSnapshot& snapshot) override
        {
            // Owned scalars are queued before the existing blocking Present.
            // The worker never dereferences live EE/GS register storage.
            invoke([snapshot](auto& backend) {
                auto* sink=dynamic_cast<GSPrivilegedSnapshotSink*>(&backend);
                if (!sink || !sink->wantsPrivilegedSnapshots())
                    throw std::logic_error("GS worker lost privileged snapshot sink");
                sink->preparePrivilegedSnapshot(snapshot);
            },false);
        }
        bool rawGifEnabled() const noexcept override { return m_rawGif; }
        void submitRawGif(const uint8_t* data, uint32_t size, bool final) override
        {
            const HostScope caller;
            if (!m_rawGif || !data || !size || (size & 15u) != 0u)
                throw std::invalid_argument("GS raw: invalid worker fragment");
            // Arena: nur ein ungeteiltes Core-Paket ohne Kopie; geteilte Pakete (SIGNAL/FINISH/
            // LABEL/TRXDIR/HWREG/IMAGE) und alle anderen Quellen nehmen die Kopie.
            gs_path1_arena::Token* const token = gs_path1_arena::current;
            if (gs_path1_arena::borrowable(token, data, size, final))
            {
                enqueue([=](Command &command) {
                    command.borrowedRaw = data;
                    command.rawSize = size;
                    command.rawFinal = final;
                }, false, size, caller.saved);
                ++token->borrowed;
                return;
            }
            // Same reservation, ownership, FP, failure and FIFO contract as UploadImage.
            enqueue([=](Command &command) {
                ae3_frame_costs::Scope copyScope(ae3_frame_costs::Leaf::InstrumentedCopy);
                if (size <= command.smallRaw.size())
                    std::memcpy(command.smallRaw.data(), data, size);
                else
                    command.largeRaw.assign(data, data + size);
                command.rawSize = size;
                command.rawFinal = final;
            }, false, size, caller.saved);
        }
        void queuePath1Mark(uint64_t mark) override
        {
            const HostScope caller;
            enqueue([=](Command &command) {
                command.hasPath1Mark = true;
                command.path1Mark = mark;
            }, false, 0u, caller.saved);
        }
        void observeRawTransfer(const GSTransferCommand& command) override
        {
            invoke([command, sink = m_rawSink](auto&) {
                sink->observeRawTransfer(command);
            }, false);
        }
        void observeRawImage(uint32_t size) override
        {
            invoke([size, sink = m_rawSink](auto&) {
                sink->observeRawImage(size);
            }, false);
        }
        void Initialize(uint8_t *vram, uint32_t size) override
        { invoke([=](auto &b) { b.Initialize(vram, size); }, true); }
        void Reset() override
        {
            invoke([this](auto &b) {
                completeDeferredFrame(true);
                b.Reset();
            }, true);
        }
        void Submit(const GSPrimitiveBatch &batch) override
        { invoke([batch](auto &b) { b.Submit(batch); }, false); }
        void LoadClut(const GSTex0Reg &tex, const GSTexClutReg &clut) override
        { invoke([=](auto &b) { b.LoadClut(tex, clut); }, false); }
        void BeginTransfer(const GSTransferCommand &command) override
        { invoke([command](auto &b) { b.BeginTransfer(command); }, false); }
        void UploadImage(const uint8_t *data, uint32_t size) override
        {
            const HostScope caller;
            if (size != 0u && !data)
                throw std::invalid_argument("GS worker: null upload source");
            // Source spans are owned before returning. Account reservations
            // before allocating/copying, including the in-flight command.
            enqueue([=](Command &command) {
                ae3_frame_costs::Scope copyScope(ae3_frame_costs::Leaf::InstrumentedCopy);
                std::vector<uint8_t> copy;
                if (size != 0u) copy.assign(data, data + size);
                command.run = [copy = std::move(copy), size](auto &b) { b.UploadImage(copy.data(), size); };
            }, false, size, caller.saved);
        }
        void Flush() override { invoke([](auto &b) { b.Flush(); }, true); }
        void TextureFlush() override { invoke([](auto &b) { b.TextureFlush(); }, false); }
        void Sync(GSSyncReason reason) override
        { invoke([reason](auto &b) { b.Sync(reason); }, true); }
        bool supportsSynchronizedPresentation() const noexcept override
        {
            return m_synchronizedPresentation != nullptr;
        }
        PresentationFrame presentSynchronized(const GSPresentationRequest& request,
                                               const GSPrivilegedSnapshot& snapshot) override
        {
            auto* const sink = m_synchronizedPresentation;
            if (!sink)
                throw std::logic_error("GS worker lacks synchronized presentation");
            PresentationFrame frame;
            invoke([this, &frame, request, snapshot, sink](auto&) {
                completeDeferredFrame(true);
                frame = sink->presentSynchronized(request, snapshot);
            }, true, true);
            return frame;
        }
        void enqueueSynchronized(const GSPresentationRequest& request,
                                 const GSPrivilegedSnapshot& snapshot) override
        {
            auto* const sink = m_synchronizedPresentation;
            if (!sink)
                throw std::logic_error("GS worker lacks synchronized presentation");
            const HostScope caller;
            enqueue<true>([&](Command& command) {
                if (m_pipelinedPresentation)
                {
                    m_deferredReady.store(false, std::memory_order_relaxed);
                    m_deferredEnvironment = caller.saved;
                    command.run = [this, snapshot](auto&) {
                        m_deferredFrame = {};
                        m_deferredDownloadPending =
                            m_pipelinedPresentation->beginPipelinedPresentation(m_deferredRequest, snapshot);
                        if (!m_deferredDownloadPending)
                            m_deferredReady.store(true, std::memory_order_release);
                    };
                }
                else
                {
                    command.run = [this, snapshot, sink](auto&) {
                        m_deferredFrame = sink->presentSynchronized(m_deferredRequest, snapshot);
                    };
                }
                m_deferredRequest = request;
            }, false, 0u, caller.saved, true);
        }

        bool takeCompletedSynchronized(GSPresentationRequest& request, PresentationFrame& frame,
                                       bool wait) override
        {
            const HostScope caller;
            std::lock_guard<std::mutex> producer(m_producerMutex);
            const uint64_t sequence = m_deferredSequence;
            if (sequence == 0u)
                return false;
            if (wait)
            {
                if (m_pipelinedPresentation && !m_deferredReady.load(std::memory_order_acquire))
                {
                    caller.saved.requireMaskedExceptions();
                    const auto complete = [this](Command& command) {
                        command.run = [this](auto&) { completeDeferredFrame(true); };
                    };
                    // Already holding the producer lock. A regular FIFO command
                    // wakes the worker even if the preceding raw batch was quiet.
                    enqueueLocked(complete, true, 0u, caller.saved, false);
                }
                else
                    waitUntilRetired(sequence);
            }
            else
            {
                const uint64_t retired = m_retired.load(std::memory_order_acquire);
                checkFailure(retired);
                if ((retired & sequenceMask) < sequence)
                    return false;
            }

            // In pipeline mode FIFO retirement certifies staging submission
            // only. Acquire the separate publication before touching pixels.
            if (m_pipelinedPresentation && !m_deferredReady.load(std::memory_order_acquire))
            {
                if (wait)
                    throw std::logic_error("GS worker: blocking presentation did not complete");
                return false;
            }
            request = m_deferredRequest;
            frame = std::move(m_deferredFrame);
            m_deferredSequence = 0u;
            ++m_deferredTaken;
            return true;
        }

        bool visitCompletedSynchronized(void* context, CompletedVisitor visitor) const override
        {
            if (!visitor)
                return false;
            const std::unique_lock<std::mutex> producer(m_producerMutex, std::try_to_lock);
            if (!producer.owns_lock() || m_deferredSequence == 0u)
                return false;
            const uint64_t retired = m_retired.load(std::memory_order_acquire);
            if ((retired & terminalBit) != 0u || (retired & sequenceMask) < m_deferredSequence)
                return false;
            if (m_pipelinedPresentation && !m_deferredReady.load(std::memory_order_acquire))
                return false;

            visitor(context, m_deferredRequest, m_deferredFrame);
            return true;
        }

        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            PresentationFrame frame;
            invoke([this, &frame, request](auto &b) {
                completeDeferredFrame(true);
                frame = b.Present(request);
            }, true, true);
            return frame;
        }
        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            bool cleared = false;
            invoke([&cleared, context, rgba](auto &b) { cleared = b.ClearFramebuffer(context, rgba); }, true);
            return cleared;
        }
        uint32_t ConsumeLocalToHostBytes(uint8_t *data, uint32_t size) override
        {
            uint32_t count = 0u;
            invoke([&count, data, size](auto &b) { count = b.ConsumeLocalToHostBytes(data, size); }, true);
            return count;
        }
        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            uint32_t result = 0u;
            invoke([&result, psm, base, bw, x, y](auto &b) { result = b.ReadVram(psm, base, bw, x, y); }, true);
            return result;
        }
        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        { invoke([=](auto &b) { b.WriteVram(psm, base, bw, x, y, value); }, false); }
        void SnapshotVram(std::vector<uint8_t> &out) const override
        { invoke([&out](auto &b) { b.SnapshotVram(out); }, true); }
        GSTransferSnapshot GetTransferSnapshot() const override
        {
            GSTransferSnapshot snapshot{};
            invoke([&snapshot](auto &b) { snapshot = b.GetTransferSnapshot(); }, true);
            return snapshot;
        }
        void close()
        {
            const HostScope caller;
            std::lock_guard<std::mutex> producer(m_producerMutex);
            stopAndJoin();
            checkFailure(m_retired.load(std::memory_order_acquire));
        }

    private:
        template <typename Function>
        void invoke(Function function, bool wait, bool fieldEnd = false) const
        {
            const HostScope caller;
            enqueue([&](Command &command) { command.run = std::move(function); }, wait, 0u, caller.saved, fieldEnd);
        }

        template <bool deferredPresentation = false, typename Builder>
        void enqueue(Builder builder, bool wait, size_t uploadBytes, const HostEnvironment &environment, bool fieldEnd = false) const
        {
            environment.requireMaskedExceptions();
            if (uploadBytes > m_maxUploadBytes)
                throw std::length_error("GS worker: upload exceeds bounded queue capacity");
            std::lock_guard<std::mutex> producer(m_producerMutex);
            enqueueLocked<deferredPresentation>(builder, wait, uploadBytes, environment, fieldEnd);
        }

        template <bool deferredPresentation = false, typename Builder>
        void enqueueLocked(Builder& builder, bool wait, size_t uploadBytes,
                           const HostEnvironment &environment, bool fieldEnd) const
        {
            if (m_ready.load(std::memory_order_relaxed) & terminalBit)
            {
                checkFailure(m_retired.load(std::memory_order_acquire));
                throw std::runtime_error("GS worker: backend already closed");
            }
            if constexpr (deferredPresentation)
            {
                checkFailure(m_retired.load(std::memory_order_acquire));
                if (m_deferredSequence != 0u)
                    throw std::logic_error("GS worker: deferred presentation is still pending");
            }
            if (m_submitted == sequenceMask)
                throw std::overflow_error("GS worker: command sequence exhausted");
            for (;;)
            {
                const uint64_t retired = m_retired.load(std::memory_order_acquire);
                checkFailure(retired);
                // Completed commands have released their payload before
                // publishing retirement. Seeing later byte retirements is safe.
                const size_t reserved = m_submittedBytes - m_retiredBytes.load(std::memory_order_relaxed);
                if (m_submitted - (retired & sequenceMask) < m_maxCommands &&
                    uploadBytes <= m_maxUploadBytes - reserved)
                    break;
                // A full queue may hold quietly published raw work. Wake the
                // worker first; otherwise both sides would wait for each other.
                // Only quiet publications leave m_rawSinceWake nonzero.
                if (m_rawSinceWake != 0u)
                {
                    ++m_regularPublishes;
                    m_readyNotifies += publish(m_ready, m_submitted) ? 1u : 0u;
                    m_rawSinceWake = 0u;
                }
                ae3_frame_costs::Scope waitScope(ae3_frame_costs::Leaf::GsQueueWait);
                waitForChange(m_retired, retired);
            }
            // Acquiring retirement above gives the producer ownership of this slot.
            // Build the payload in place, before publishing the next sequence.
            Command &command = m_queue[m_writeIndex];
            command.environment = environment;
            command.trace = gs_nocard_trace::current;
#if defined(GS_WORKER_PIXEL_WITNESS)
            command.witness = gs_pixel_witness::current;
#endif
            command.costFrame = ae3_frame_costs::currentFrame();
            command.costFieldEnd = fieldEnd;
            builder(command);
            command.uploadBytes = uploadBytes;
            if (++m_writeIndex == m_queue.size())
                m_writeIndex = 0u;
            m_submittedBytes += uploadBytes;
            const uint64_t sequence = ++m_submitted;
            if constexpr (deferredPresentation)
            {
                m_deferredSequence = sequence;
                ++m_deferredSubmitted;
            }
            // Only a raw fragment without a fence may postpone the wake. Every
            // other command, including Present/Sync/Flush/readbacks, wakes as before.
            if (command.rawSize != 0u && !wait && ++m_rawSinceWake < m_rawWakeBatch)
            {
                (void)publishQuiet(m_ready, sequence);
                ++m_quietPublishes;
            }
            else
            {
                ++m_regularPublishes;
                m_readyNotifies += publish(m_ready, sequence) ? 1u : 0u;
                m_rawSinceWake = 0u;
            }
            if (wait)
                waitUntilRetired(sequence);
        }

        void waitUntilRetired(uint64_t sequence) const
        {
            ae3_frame_costs::Scope waitScope(ae3_frame_costs::Leaf::GsCompletionWait);
            for (;;)
            {
                const uint64_t retired = m_retired.load(std::memory_order_acquire);
                checkFailure(retired);
                if ((retired & sequenceMask) >= sequence)
                    return;
                waitForChange(m_retired, retired);
            }
        }

        void checkFailure(uint64_t retired) const
        {
            if (retired & terminalBit)
            {
                m_failureObserved = true;
                std::rethrow_exception(m_failure);
            }
        }

        void publishFailure() noexcept
        {
            // The worker is the only writer. A producer reads the exception
            // after acquiring the terminal publication, and stops submitting.
            if (!m_failure)
            {
                m_failure = std::current_exception();
                publish(m_retired, terminalBit);
            }
        }

        // Only the worker calls this, whether polling or taking a fence.
        void completeDeferredFrame(bool wait)
        {
            if (!m_deferredDownloadPending)
                return;

            const HostScope worker;
            m_deferredEnvironment.restore();
            if (!m_pipelinedPresentation->completePipelinedPresentation(m_deferredFrame, wait))
            {
                if (wait)
                    throw std::logic_error("GS worker: pipelined sink refused blocking completion");
                return;
            }
            m_deferredDownloadPending = false;
            m_deferredReady.store(true, std::memory_order_release);
        }

        bool serviceDeferredFrame(bool wait) noexcept
        {
            try
            {
                completeDeferredFrame(wait);
                return true;
            }
            catch (...)
            {
                publishFailure();
                return false;
            }
        }

        void work() noexcept
        {
            struct CleanupBackend
            {
                GSWorkerBackend& self;
                ~CleanupBackend()
                {
                    // Device and core destruction belongs to their creating
                    // worker, including initialization/command failure paths.
                    try
                    {
                        if (auto* sink=dynamic_cast<GSPrivilegedSnapshotSink*>(self.m_backend.get()))
                            sink->closeOwnedBackend();
                    }
                    catch (...)
                    {
                        self.publishFailure();
                    }
                    self.m_backend.reset();
                }
            } cleanup{*this};
            if (m_costBuffer) ae3_frame_costs::attach(*m_costBuffer);
            struct DetachCosts { ~DetachCosts() { ae3_frame_costs::detach(); } } detachCosts;
#if defined(_WIN32)
            (void)SetThreadDescription(GetCurrentThread(), L"GSWorker");
#endif
            constexpr uint64_t presentationPollMask = 255u;
            uint64_t completed = 0u;
            uint64_t lastIdlePresentationPoll = 0u;
            size_t readIndex = 0u;
            size_t retiredBytes = 0u;
            for (;;)
            {
                const uint64_t ready = m_ready.load(std::memory_order_acquire);
                if ((ready & sequenceMask) == completed)
                {
                    if (ready & terminalBit)
                    {
                        if (m_deferredDownloadPending)
                            (void)serviceDeferredFrame(true);
                        return;
                    }
                    if (m_deferredDownloadPending && lastIdlePresentationPoll != completed)
                    {
                        lastIdlePresentationPoll = completed;
                        if (!serviceDeferredFrame(false))
                            return;
                    }
                    // Sleep after at most one poll at this sequence. A caller
                    // that needs the frame submits a regular completion command.
                    waitForChange(m_ready, ready);
                    continue;
                }
                Command& command = m_queue[readIndex];
                ae3_frame_costs::workerCommandBegin(command.costFrame);
                try
                {
                    ae3_frame_costs::Scope workScope(ae3_frame_costs::Leaf::GsWorker);
                    const HostScope worker;
                    command.environment.restore();
                    const auto previousTrace = gs_nocard_trace::current;
                    struct RestoreTrace
                    {
                        gs_nocard_trace::Context previous;
                        ~RestoreTrace() { gs_nocard_trace::current = previous; }
                    } trace{previousTrace};
                    gs_nocard_trace::current = command.trace;
#if defined(GS_WORKER_PIXEL_WITNESS)
                    struct RestoreWitness
                    {
                        gs_pixel_witness::Current previous = gs_pixel_witness::current;
                        ~RestoreWitness() { gs_pixel_witness::current = previous; }
                    } witness;
                    gs_pixel_witness::current = command.witness;
#endif
                    if (command.hasPath1Mark)
                        ps2xPath1ArenaPublishRelease(command.path1Mark); // alle früheren verbraucht
                    else if (command.rawSize != 0u)
                    {
                        const uint8_t *data = command.borrowedRaw ? command.borrowedRaw
                            : command.rawSize <= command.smallRaw.size()
                            ? command.smallRaw.data() : command.largeRaw.data();
                        m_rawSink->submitRawGif(data, command.rawSize, command.rawFinal);
                    }
                    else
                        command.run(*m_backend);
                    // Release owned upload storage before returning its byte
                    // reservation to producers, including on backpressure.
                    command.clearPayload();
                }
                catch (...)
                {
                    command.clearPayload();
                    publishFailure();
                    return;
                }
                if (command.costFieldEnd && command.costFrame != ae3_frame_costs::noFrame)
                    ae3_frame_costs::endFrame(true);
                retiredBytes += command.uploadBytes;
                if (++readIndex == m_queue.size())
                    readIndex = 0u;
                m_retiredBytes.store(retiredBytes, std::memory_order_relaxed);
                publish(m_retired, ++completed);
                if (m_deferredDownloadPending && (completed & presentationPollMask) == 0u &&
                    !serviceDeferredFrame(false))
                    return;
            }
        }

        void stopAndJoin() noexcept
        {
            publish(m_ready, m_submitted | terminalBit);
            if (m_thread.joinable()) m_thread.join();
            // After joining, the producer owns all canceled commands too.
            // Failed commands never publish retirement or execute their successors.
            // Verworfene Arena-Bereiche gelten als verbraucht: höchste verworfene Marke veröffentlichen.
            uint64_t droppedMark = 0u;
            for (Command& command : m_queue)
            {
                if (command.hasPath1Mark && command.path1Mark > droppedMark)
                    droppedMark = command.path1Mark;
                command.clearPayload();
            }
            if (droppedMark)
                ps2xPath1ArenaPublishRelease(droppedMark);
            if (m_costBuffer) m_costBuffer->joined.store(true, std::memory_order_release);
        }

        std::unique_ptr<GSRasterBackend> m_backend;
        const size_t m_maxCommands, m_maxUploadBytes;
        const bool m_wantsPrivilegedSnapshots;
        GSSynchronizedPresentationSink* const m_synchronizedPresentation;
        GSPipelinedPresentationSink* const m_pipelinedPresentation;
        mutable std::mutex m_producerMutex;
        mutable std::vector<Command> m_queue;
        mutable uint64_t m_submitted = 0u;
        // The producer owns the ticket identity. The worker owns the pending
        // GPU download. Frame readiness is distinct from FIFO retirement.
        mutable uint64_t m_deferredSequence = 0u, m_deferredSubmitted = 0u;
        uint64_t m_deferredTaken = 0u;
        GSPresentationRequest m_deferredRequest{};
        PresentationFrame m_deferredFrame{};
        HostEnvironment m_deferredEnvironment{false};
        bool m_deferredDownloadPending = false;
        std::atomic<bool> m_deferredReady{false};
        mutable size_t m_writeIndex = 0u, m_submittedBytes = 0u;
        const uint32_t m_rawWakeBatch = rawWakeBatch();
        mutable uint32_t m_rawSinceWake = 0u;
        // Producer-only counters, changed under m_producerMutex; terminal publish excluded.
        const bool m_rawWakeCount = rawWakeCountRequested();
        mutable uint64_t m_quietPublishes = 0u, m_regularPublishes = 0u, m_readyNotifies = 0u;
        alignas(64) mutable std::atomic<uint64_t> m_ready{0u};
        alignas(64) mutable std::atomic<uint64_t> m_retired{0u};
        std::atomic<size_t> m_retiredBytes{0u};
        mutable bool m_failureObserved = false;
        std::exception_ptr m_failure;
        std::shared_ptr<ae3_frame_costs::Buffer> m_costBuffer;
        std::thread m_thread;
    };
}

std::unique_ptr<GSRasterBackend> makeGsWorkerBackend(std::unique_ptr<GSRasterBackend> backend,
                                                  size_t maxCommands, size_t maxUploadBytes)
{
    const HostScope caller;
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    if (maxCommands == 256u)
    {
        const char* depth = std::getenv("PS2X_RESEARCH_GS_QUEUE_DEPTH1024");
        if (depth && depth[0] == '1' && depth[1] == '\0')
            maxCommands = 1024u;
    }
#endif
    return std::make_unique<GSWorkerBackend>(std::move(backend), maxCommands, maxUploadBytes);
}

std::unique_ptr<GSRasterBackend> maybeUseGsWorkerBackend(std::unique_ptr<GSRasterBackend> backend)
{
    const HostScope caller;
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    const char *flag = std::getenv("PS2X_RESEARCH_GS_WORKER");
    if (flag && flag[0] == '1' && flag[1] == '\0' && !dynamic_cast<GSWorkerBackend *>(backend.get()))
        return makeGsWorkerBackend(std::move(backend));
#endif
    return backend;
}

void closeGsWorkerBackend(GSRasterBackend &backend)
{
    if (auto *worker = dynamic_cast<GSWorkerBackend *>(&backend)) worker->close();
    else backend.Sync(GSSyncReason::Reset);
}

// SOL3 26.11.2026: Runner-Hook der PATH1-Arena (ps2_vu1_path1_arena.h, CLAUDE1 72abbc5);
// ps2xGsSubmitPath1Owned liegt in gs_path1_runner_hooks.cpp (braucht PS2Memory).
class PS2Memory;
// Marke hinter dem letzten Paket eines Starts: im Worker-FIFO; ohne Worker sofort (alles synchron verbraucht).
void ps2xGsSubmitPath1ReleaseMark(PS2Memory*, uint64_t mark)
{
    if (auto* queue = gs_path1_arena::markQueue.load(std::memory_order_acquire))
        queue->queuePath1Mark(mark);
    else
        ps2xPath1ArenaPublishRelease(mark);
}
