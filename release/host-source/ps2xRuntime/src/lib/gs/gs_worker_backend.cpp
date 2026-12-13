#include "research/ae3_frame_costs.h"
#include "gs_privileged_snapshot.h"
#include "gs_worker_backend.h"
#include "gs_nocard_trace.h"
#if __has_include("gs_pixel_witness.h")
#include "gs_pixel_witness.h"
#define GS_WORKER_PIXEL_WITNESS 1
#endif
#include "ps2x/iop/research_failure.h"
#include <cerrno>
#include <cfenv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <float.h>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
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
        std::fenv_t floating{};
        unsigned mxcsr = 0u;
        int error = 0;
        explicit HostEnvironment(bool capture = true)
        {
            if (!capture) return;
            mxcsr = _mm_getcsr();
            error = errno;
            if (std::fegetenv(&floating) != 0)
            {
                errno = error;
                throw std::runtime_error("GS worker: cannot capture floating-point environment");
            }
            errno = error;
        }
        void restore() const noexcept
        {
            (void)std::fesetenv(&floating);
            _mm_setcsr(mxcsr);
            errno = error;
        }
        void requireMaskedExceptions() const
        {
            // Moving a synchronous hardware FP trap to another thread is not
            // an admitted research contract. Preserve RC/DAZ/FTZ per command.
            const unsigned control = _control87(0u, 0u);
            if ((mxcsr & 0x1F80u) != 0x1F80u || (control & _MCW_EM) != _MCW_EM)
                throw std::runtime_error("GS worker: unmasked host FP exceptions unsupported");
        }
    };

    struct HostScope
    {
        HostEnvironment saved;
        ~HostScope() { saved.restore(); }
    };

    class GSWorkerBackend final : public GSRasterBackend, public GSPrivilegedSnapshotSink
    {
        struct Command
        {
            HostEnvironment environment{false};
            gs_nocard_trace::Context trace{};
#if defined(GS_WORKER_PIXEL_WITNESS)
            gs_pixel_witness::Current witness{};
#endif
            std::function<void(GSRasterBackend &)> run;
            uint64_t costFrame = ae3_frame_costs::noFrame;
            bool costFieldEnd = false;
            uint64_t sequence = 0u;
            size_t uploadBytes = 0u;
        };

    public:
        GSWorkerBackend(std::unique_ptr<GSRasterBackend> backend, size_t commands, size_t bytes)
             : m_backend(std::move(backend)), m_maxCommands(commands), m_maxUploadBytes(bytes),
              m_wantsPrivilegedSnapshots([&] {
                  const auto* sink=dynamic_cast<const GSPrivilegedSnapshotSink*>(m_backend.get());
                  return sink && sink->wantsPrivilegedSnapshots();
              }())
        {
            if (!m_backend || commands == 0u || bytes == 0u)
                throw std::invalid_argument("GS worker: invalid backend or queue limit");
            m_costBuffer = ae3_frame_costs::prepareWorkerBuffer();
            m_thread = std::thread([this] { work(); });
        }
        ~GSWorkerBackend() override
        {
            const HostScope caller;
            stopAndJoin();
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
        void Initialize(uint8_t *vram, uint32_t size) override
        { invoke([=](auto &b) { b.Initialize(vram, size); }, true); }
        void Reset() override { invoke([](auto &b) { b.Reset(); }, true); }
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
            enqueue([=] {
                ae3_frame_costs::Scope copyScope(ae3_frame_costs::Leaf::InstrumentedCopy);
                std::vector<uint8_t> copy;
                if (size != 0u) copy.assign(data, data + size);
                return [copy = std::move(copy), size](auto &b) { b.UploadImage(copy.data(), size); };
            }, false, size, caller.saved);
        }
        void Flush() override { invoke([](auto &b) { b.Flush(); }, true); }
        void TextureFlush() override { invoke([](auto &b) { b.TextureFlush(); }, false); }
        void Sync(GSSyncReason reason) override
        { invoke([reason](auto &b) { b.Sync(reason); }, true); }
        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            PresentationFrame frame;
            invoke([&frame, request](auto &b) { frame = b.Present(request); }, true, true);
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
            std::lock_guard<std::mutex> lock(m_mutex);
            rethrowFailure();
        }

    private:
        template <typename Function>
        void invoke(Function function, bool wait, bool fieldEnd = false) const
        {
            const HostScope caller;
            enqueue([&] { return std::move(function); }, wait, 0u, caller.saved, fieldEnd);
        }

        template <typename Builder>
        void enqueue(Builder builder, bool wait, size_t uploadBytes, const HostEnvironment &environment, bool fieldEnd = false) const
        {
            environment.requireMaskedExceptions();
            if (uploadBytes > m_maxUploadBytes)
                throw std::length_error("GS worker: upload exceeds bounded queue capacity");
            std::lock_guard<std::mutex> producer(m_producerMutex);
            std::unique_lock<std::mutex> lock(m_mutex);
            {
                ae3_frame_costs::Scope waitScope(ae3_frame_costs::Leaf::GsQueueWait);
                m_changed.wait(lock, [&] { return m_failure || m_stopping ||
                    (m_outstanding < m_maxCommands && uploadBytes <= m_maxUploadBytes - m_uploadBytes); });
            }
            rethrowFailure();
            if (m_stopping) throw std::runtime_error("GS worker: backend already closed");
            Command command;
            command.environment = environment;
            command.trace = gs_nocard_trace::current;
#if defined(GS_WORKER_PIXEL_WITNESS)
            command.witness = gs_pixel_witness::current;
#endif
            command.costFrame = ae3_frame_costs::currentFrame();
            command.costFieldEnd = fieldEnd;
            command.run = builder();
            command.sequence = m_submitted + 1u;
            command.uploadBytes = uploadBytes;
            m_queue.push_back(std::move(command));
            const uint64_t sequence = ++m_submitted;
            ++m_outstanding;
            m_uploadBytes += uploadBytes;
            m_changed.notify_all();
            if (wait)
            {
                {
                    ae3_frame_costs::Scope waitScope(ae3_frame_costs::Leaf::GsCompletionWait);
                    m_changed.wait(lock, [&] { return m_failure || m_completed >= sequence; });
                }
                rethrowFailure();
            }
        }

        void rethrowFailure() const
        {
            if (m_failure)
            {
                m_failureObserved = true;
                std::rethrow_exception(m_failure);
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
                        std::lock_guard<std::mutex> lock(self.m_mutex);
                        if (!self.m_failure) self.m_failure=std::current_exception();
                        self.m_changed.notify_all();
                    }
                    self.m_backend.reset();
                }
            } cleanup{*this};
            if (m_costBuffer) ae3_frame_costs::attach(*m_costBuffer);
            struct DetachCosts { ~DetachCosts() { ae3_frame_costs::detach(); } } detachCosts;
#if defined(_WIN32)
            (void)SetThreadDescription(GetCurrentThread(), L"GSWorker");
#endif
            for (;;)
            {
                Command command;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_changed.wait(lock, [&] { return m_stopping || !m_queue.empty(); });
                    if (m_queue.empty()) return;
                    command = std::move(m_queue.front());
                    m_queue.pop_front();
                }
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
                    command.run(*m_backend);
                    // Release owned upload storage before returning its byte
                    // reservation to producers, including on backpressure.
                    command.run = {};
                }
                catch (...)
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_failure = std::current_exception();
                    m_queue.clear(); // Terminal failure cancels later calls; none execute out of order.
                    m_outstanding = m_uploadBytes = 0u;
                    m_changed.notify_all();
                    return;
                }
                if (command.costFieldEnd && command.costFrame != ae3_frame_costs::noFrame)
                    ae3_frame_costs::endFrame(true);
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_completed = command.sequence;
                    --m_outstanding;
                    m_uploadBytes -= command.uploadBytes;
                    m_changed.notify_all();
                }
            }
        }

        void stopAndJoin() noexcept
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stopping = true;
                m_changed.notify_all();
            }
            if (m_thread.joinable()) m_thread.join();
            if (m_costBuffer) m_costBuffer->joined.store(true, std::memory_order_release);
        }

        std::unique_ptr<GSRasterBackend> m_backend;
        const size_t m_maxCommands, m_maxUploadBytes;
        const bool m_wantsPrivilegedSnapshots;
        mutable std::mutex m_producerMutex, m_mutex;
        mutable std::condition_variable m_changed;
        mutable std::deque<Command> m_queue;
        mutable uint64_t m_submitted = 0u, m_completed = 0u;
        mutable size_t m_outstanding = 0u, m_uploadBytes = 0u;
        mutable bool m_stopping = false, m_failureObserved = false;
        mutable std::exception_ptr m_failure;
        std::shared_ptr<ae3_frame_costs::Buffer> m_costBuffer;
        std::thread m_thread;
    };
}

std::unique_ptr<GSRasterBackend> makeGsWorkerBackend(std::unique_ptr<GSRasterBackend> backend,
                                                  size_t maxCommands, size_t maxUploadBytes)
{
    const HostScope caller;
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
