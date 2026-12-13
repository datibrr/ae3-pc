#pragma once

// Private experiment only. No PS2Runtime/PS2Memory or generated-EE layout change.
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <utility>

namespace ae3::research
{
    class Vu1GifOwner final
    {
    public:
        // Captured by the EE producer, never read from EeScheduler on the worker.
        // These are diagnostic/ordering values, not a worker clock or a budget.
        struct GuestStamp
        {
            uint64_t eeCycle = 0u;
            uint32_t eePc = 0u;
            uint32_t fbrst = 0u;
        };

        struct ProgramStart
        {
            uint32_t pc = 0u;
            uint32_t top = 0u;
            uint32_t itop = 0u;
            bool resume = false;
        };

        enum class Kind { VifData, VifResume, Program, GifData, GifDrain, FlushMasked, VifRegister, Control, VifDmaEnd, VuMemory, VuControl, PublishPrefix, ExportObservation };
        enum class Boundary
        {
            VuMemory, VifRegister, VuRegister, Fbrst, DmaState,
            GifRegister, GsReadback, GsFinishCsr, Presentation, Observation, Reset, Shutdown
        };

        struct Command
        {
            Kind kind = Kind::VifResume;
            GuestStamp stamp;
            uint64_t sequence = 0u;
            std::vector<uint8_t> bytes; // No pointer to RDRAM, DMA tags, or caller stack.
            ProgramStart program;
            uint8_t gifPath = 0u;
            bool directHl = false;
            bool drainImmediately = true;
            bool code = false;
            bool pendingPath3 = false;
            uint32_t address = 0u;
            uint32_t value = 0u;
        };

        // Called only on this owner's one worker. Nested MSCAL/MSCNT and PATH1
        // callbacks execute inline there, before the next external FIFO entry.
        // The bound native device state must outlive close()/the owner.
        using Execute = std::function<void(Command &)>;

        Vu1GifOwner(Execute execute, size_t maxCommands = 256u, size_t maxBytes = 32u * 1024u * 1024u);
        ~Vu1GifOwner();
        Vu1GifOwner(const Vu1GifOwner &) = delete;
        Vu1GifOwner &operator=(const Vu1GifOwner &) = delete;

        void vifData(GuestStamp stamp, const uint8_t *bytes, size_t size);
        void vifResume(GuestStamp stamp);
        void program(GuestStamp stamp, ProgramStart start);
        void gifData(GuestStamp stamp, uint8_t path, const uint8_t *bytes, size_t size, bool directHl = false);
        void gifDrain(GuestStamp stamp);

        // The EE never polls host completion to decide guest busy/ready status.
        // A fence joins the FIFO prefix, but advances no guest clock. After a
        // fence the sole EE producer may access device state until its next submit.
        void fence(Boundary boundary);
        void close();
        uint64_t native(Command command) { return submit(std::move(command)); }
        void fenceThrough(uint64_t sequence);

        bool isWorkerThread() const noexcept;
        const GuestStamp &currentStamp() const; // Only valid inside Execute.

    private:
        uint64_t submit(Command command);
        void checkProducer() const;
        void run() noexcept;
        void join() noexcept;
        void rethrowFailure();

        Execute m_execute;
        const size_t m_maxCommands;
        const size_t m_maxBytes;
        const std::thread::id m_producer;
        std::mutex m_mutex;
        std::condition_variable m_changed;
        std::deque<Command> m_queue;
        size_t m_outstandingCommands = 0u;
        size_t m_outstandingBytes = 0u;
        uint64_t m_submitted = 0u;
        uint64_t m_completed = 0u;
        uint64_t m_lastEeCycle = 0u;
        bool m_closing = false;
        bool m_failureObserved = false;
        std::exception_ptr m_failure;
        std::thread m_worker;
        static thread_local const Vu1GifOwner *s_owner;
        static thread_local const Command *s_command;
    };

}
