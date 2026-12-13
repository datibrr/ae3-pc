#pragma once

#include "iop_cpu.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string_view>

namespace ps2x::research { class ObservationWriter; }

namespace ps2x::iop::detail
{
    class IopMemory;

    enum class IopThreadState : uint8_t
    {
        Dormant,
        Ready,
        Running,
        Sleep,
        Delay,
        Semaphore,
        EventFlag,
        Suspended,
        Dead,
        Mailbox,
    };

    struct IopThread
    {
        int id = 0;
        IopThreadState state = IopThreadState::Dormant;
        IopCpuState cpu;
        uint32_t entry = 0;
        uint32_t stackBase = 0;
        uint32_t stackSize = 0;
        uint32_t priority = 0x40;
        uint32_t initialPriority = 0x40;
        uint32_t option = 0;
        uint32_t attr = 0;
        uint32_t createGp = 0;
        bool nativeService = false;
        uint64_t wakeCycle = 0;
        int waitId = 0;
        uint32_t waitBits = 0;
        uint32_t waitMode = 0;
        uint32_t waitResultAddress = 0;
        int wakeupCount = 0;
    };

    class IopKernel
    {
    public:
        explicit IopKernel(IopMemory &memory) noexcept;

        struct Alarm
        {
            uint64_t generation = 0u;
            uint64_t createdCycle = 0u;
            uint64_t deadline = 0u;
            uint32_t function = 0u;
            uint32_t argument = 0u;
            uint32_t gp = 0u;
            bool interruptCallbackBound = false;
        };

        void reset();
        void requireNoExpiredAlarm(uint64_t currentCycle) const;
        void bindAlarmInterruptCallback(uint32_t function, uint32_t argument);
        [[nodiscard]] std::optional<Alarm> takeDueBoundAlarm(uint64_t currentCycle);
        [[nodiscard]] uint64_t nextAlarmCycle(uint64_t fallback) const noexcept;
        [[nodiscard]] const std::optional<Alarm> &alarm() const noexcept { return m_alarm; }
        [[nodiscard]] int systemEventFlagId() const noexcept
        {
            return m_eventFlags.contains(m_systemEventFlagId) ? m_systemEventFlagId : 0;
        }
        [[nodiscard]] uint64_t generation() const noexcept { return m_generation; }
        [[nodiscard]] int currentThreadId() const noexcept
        {
            return m_currentThread != nullptr ? m_currentThread->id : 0;
        }

        [[nodiscard]] bool dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);
        [[nodiscard]] bool dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu, bool interruptContext = false);
        [[nodiscard]] bool dispatchEventImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchMailboxImport(uint16_t ordinal, IopCpuState &cpu);

        [[nodiscard]] int createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits);
        [[nodiscard]] bool setInternalEventFlag(int id, uint32_t bits);

        // Queue ownership is established by the actual running registrant,
        // then parked by that same CPU at RpcLoop. It is never an ID override.
        void registerRpcQueue(uint32_t queue, int threadId, IopCpuState &cpu);
        void parkRpcQueue(uint32_t queue, IopCpuState &cpu);
        void enqueueRpcCall(uint32_t queue, uint32_t function, uint32_t fno,
                            uint32_t buffer, uint32_t bytes, uint32_t gp,
                            uint32_t instructionBudget, uint64_t deadline);
        [[nodiscard]] std::optional<uint32_t> activeRpcQueue(const IopCpuState &cpu) const;
        void accountRpcInstruction(const IopCpuState &cpu, uint64_t currentCycle);
        void finishRpcCall(uint32_t queue, IopCpuState &cpu);
        [[nodiscard]] bool isCurrentThreadCpu(const IopCpuState &cpu) const noexcept;
        [[nodiscard]] IopThread *currentThread() noexcept { return m_currentThread; }
        [[nodiscard]] const IopThread *threadStateForNative(int id) const noexcept;
        void markNativeServiceThread(int id);
        void requireCurrentStack(const IopCpuState &cpu, uint32_t frameBytes, uint32_t minimumMargin) const;
        void irqExitCheckpoint(IopCpuState &cpu);
        void sleepCurrent(IopCpuState &cpu);
        void delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu);

        [[nodiscard]] IopThread *beginNextReady(uint64_t currentCycle);
        [[nodiscard]] uint64_t nextWakeCycle(uint64_t fallback) const;
        // Read the actual ready queue and existing validated wake cache.
        // An invalid cache, stale ready entry or owner conservatively rejects.
        [[nodiscard]] bool idleBefore(uint64_t cycle) const noexcept
        {
            return m_currentThread == nullptr && m_readyQueues.empty() &&
                   m_wakeCacheValid && m_nextWake > cycle;
        }
        void endTimeslice(IopThread &thread, uint32_t returnSentinel);
        void cleanupDeadThreads();
        void terminateThreadsInRange(uint32_t base, uint32_t size);

        [[nodiscard]] size_t threadCount() const noexcept { return m_threads.size(); }
        void writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const;

    private:
        struct Semaphore
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            int current = 0;
            int maximum = 1;
            std::deque<int> waiters;
        };

        struct RpcQueue
        {
            int threadId = 0;
            uint64_t generation = 0u;
            IopCpuState parked;
            bool sleeping = false;
            bool active = false;
            uint32_t instructionsLeft = 0u;
            uint64_t deadline = 0u;
        };

        struct EventFlag
        {
            int id = 0;
            uint32_t bits = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
        };

        struct Mailbox
        {
            int id = 0;
            uint32_t attr = 0u;
            uint32_t option = 0u;
            std::deque<uint32_t> messages;
            std::deque<int> waiters;
        };

        void setThreadState(IopThread &thread, IopThreadState state) noexcept;
        void makeReady(IopThread &thread, bool front = false);
        void removeReady(int id);
        void preemptCurrent(IopCpuState &cpu);
        void requireRawRpcThreadOwner(const IopCpuState &cpu, const char *operation) const;
        void removeMailboxWaiter(int threadId);
        [[nodiscard]] bool referThreadStatus(int id, uint32_t outputAddress);
        [[nodiscard]] static bool eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode);
        void wakeEventWaiters(EventFlag &event);

        // Bounded source-approved CDVDFSV timeout. Its due callback/IRQ
        // contract remains strict; registration and cancellation are real state.
        std::optional<Alarm> m_alarm;
        IopMemory &m_memory;
        std::map<int, IopThread> m_threads;
        std::map<uint32_t, std::deque<int>> m_readyQueues;
        int m_preemptFrontThread = 0;
        bool m_irqReschedule = false;
        std::map<int, Semaphore> m_semaphores;
        std::map<uint32_t, RpcQueue> m_rpcQueues;
        std::map<int, EventFlag> m_eventFlags;
        uint32_t m_nextThreadId = 1;
        uint32_t m_nextSemaphoreId = 1;
        uint32_t m_nextEventFlagId = 1;
        int m_systemEventFlagId = 0;
        uint64_t m_generation = 0u;
        IopThread *m_currentThread = nullptr;
        std::map<int, Mailbox> m_mailboxes;
        uint32_t m_nextMailboxId = 1u;
        // Absolute minimum Delay deadline; fallback arguments never enter this cache.
        mutable bool m_wakeCacheValid = false;
        mutable uint64_t m_nextWake = 0u;
        // Set only through the central Dead transition. A full cleanup or
        // reset clears this instance-owned conservative work marker.
        bool m_cleanupMayBeNeeded = false;
    };
}
