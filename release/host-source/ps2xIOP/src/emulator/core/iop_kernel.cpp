#include "iop_kernel.h"

#include "iop_memory.h"
#include "iop_research_cpu.h"
#include "ps2x/iop/research_failure.h"
#include "../iop_emulator_const.h"

#include <algorithm>
#include <array>
#include <limits>
#include <sstream>
#include <utility>

namespace ps2x::iop::detail
{
    void IopKernel::writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const
    {
        const std::string key(prefix);
        const auto sequence = [&](const std::string &name, const auto &values) {
            writer.value(name + ".count", values.size());
            size_t index = 0u;
            for (const auto value : values)
                writer.scalar(name + "." + std::to_string(index++), value);
        };
        writer.value(key + ".schema", 1u);
        writer.value(key + ".currentThreadId", m_currentThread ? m_currentThread->id : 0);
#define IOP_KERNEL_FIELD(name) writer.scalar(key + "." #name, m_##name)
        IOP_KERNEL_FIELD(preemptFrontThread); IOP_KERNEL_FIELD(irqReschedule);
        IOP_KERNEL_FIELD(nextThreadId); IOP_KERNEL_FIELD(nextSemaphoreId);
        IOP_KERNEL_FIELD(nextEventFlagId); IOP_KERNEL_FIELD(nextMailboxId);
        IOP_KERNEL_FIELD(systemEventFlagId); IOP_KERNEL_FIELD(generation);
        IOP_KERNEL_FIELD(cleanupMayBeNeeded); IOP_KERNEL_FIELD(wakeCacheValid);
        if (m_wakeCacheValid) IOP_KERNEL_FIELD(nextWake);
#undef IOP_KERNEL_FIELD
        writer.value(key + ".threads.count", m_threads.size());
        for (const auto &[id, thread] : m_threads)
        {
            const std::string item = key + ".threads." + std::to_string(id);
#define IOP_THREAD_FIELD(name) writer.scalar(item + "." #name, thread.name)
            IOP_THREAD_FIELD(id); IOP_THREAD_FIELD(state); IOP_THREAD_FIELD(entry);
            IOP_THREAD_FIELD(stackBase); IOP_THREAD_FIELD(stackSize);
            IOP_THREAD_FIELD(priority); IOP_THREAD_FIELD(initialPriority);
            IOP_THREAD_FIELD(option); IOP_THREAD_FIELD(attr); IOP_THREAD_FIELD(createGp);
            IOP_THREAD_FIELD(nativeService); IOP_THREAD_FIELD(wakeCycle); IOP_THREAD_FIELD(waitId);
            IOP_THREAD_FIELD(waitBits); IOP_THREAD_FIELD(waitMode); IOP_THREAD_FIELD(waitResultAddress);
            IOP_THREAD_FIELD(wakeupCount);
#undef IOP_THREAD_FIELD
            writeResearchIopCpu(writer, item + ".cpu", thread.cpu);
        }
        writer.value(key + ".readyQueues.count", m_readyQueues.size());
        for (const auto &[priority, queue] : m_readyQueues)
            sequence(key + ".readyQueues." + std::to_string(priority), queue);
        writer.value(key + ".semaphores.count", m_semaphores.size());
        for (const auto &[id, semaphore] : m_semaphores)
        {
            const std::string item = key + ".semaphores." + std::to_string(id);
#define IOP_SEMAPHORE_FIELD(name) writer.scalar(item + "." #name, semaphore.name)
            IOP_SEMAPHORE_FIELD(id); IOP_SEMAPHORE_FIELD(attr); IOP_SEMAPHORE_FIELD(option);
            IOP_SEMAPHORE_FIELD(current); IOP_SEMAPHORE_FIELD(maximum);
#undef IOP_SEMAPHORE_FIELD
            sequence(item + ".waiters", semaphore.waiters);
        }
        writer.value(key + ".eventFlags.count", m_eventFlags.size());
        for (const auto &[id, event] : m_eventFlags)
        {
            const std::string item = key + ".eventFlags." + std::to_string(id);
            writer.scalar(item + ".id", event.id); writer.scalar(item + ".bits", event.bits);
            writer.scalar(item + ".attr", event.attr); writer.scalar(item + ".option", event.option);
        }
        writer.value(key + ".mailboxes.count", m_mailboxes.size());
        for (const auto &[id, mailbox] : m_mailboxes)
        {
            const std::string item = key + ".mailboxes." + std::to_string(id);
            writer.scalar(item + ".id", mailbox.id); writer.scalar(item + ".attr", mailbox.attr);
            writer.scalar(item + ".option", mailbox.option);
            sequence(item + ".messages", mailbox.messages); sequence(item + ".waiters", mailbox.waiters);
        }
        writer.value(key + ".rpcQueues.count", m_rpcQueues.size());
        for (const auto &[address, queue] : m_rpcQueues)
        {
            const std::string item = key + ".rpcQueues." + std::to_string(address);
            writer.scalar(item + ".threadId", queue.threadId); writer.scalar(item + ".generation", queue.generation);
            writer.scalar(item + ".sleeping", queue.sleeping); writer.scalar(item + ".active", queue.active);
            writer.scalar(item + ".instructionsLeft", queue.instructionsLeft); writer.scalar(item + ".deadline", queue.deadline);
            if (queue.sleeping || queue.active)
                writeResearchIopCpu(writer, item + ".parked", queue.parked);
        }
        writer.value(key + ".alarm.present", m_alarm.has_value());
        if (m_alarm)
        {
#define IOP_ALARM_FIELD(name) writer.scalar(key + ".alarm." #name, m_alarm->name)
            IOP_ALARM_FIELD(generation); IOP_ALARM_FIELD(createdCycle); IOP_ALARM_FIELD(deadline);
            IOP_ALARM_FIELD(function); IOP_ALARM_FIELD(argument); IOP_ALARM_FIELD(gp);
            IOP_ALARM_FIELD(interruptCallbackBound);
#undef IOP_ALARM_FIELD
        }
    }

    // Private bridge to the owning Impl measurement context, no public header.
    bool iopThreadScanMeasurementActive() noexcept;
    void iopMeasureReadyScan(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) noexcept;
    void iopMeasureWakeScan(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) noexcept;
    void iopMeasureCleanupScan(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) noexcept;
    namespace
    {
        struct IopThreadScanProbe
        {
            using Commit = void (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) noexcept;
            Commit commit;
            bool enabled = iopThreadScanMeasurementActive();
            uint64_t examined = 0u, ready = 0u, blocked = 0u, other = 0u, candidates = 0u;
            explicit IopThreadScanProbe(Commit function) noexcept : commit(function) {}
            ~IopThreadScanProbe() { if (enabled) commit(examined, ready, blocked, other, candidates); }
            void inspect(const IopThread &thread) noexcept
            {
                if (!enabled)
                    return;
                ++examined;
                switch (thread.state)
                {
                case IopThreadState::Ready: ++ready; break;
                case IopThreadState::Sleep: case IopThreadState::Delay:
                case IopThreadState::Semaphore: case IopThreadState::EventFlag:
                case IopThreadState::Suspended: case IopThreadState::Mailbox:
                    ++blocked; break;
                default: ++other; break; // Dormant, Running, Dead.
                }
            }
            void queueCandidate() noexcept { if (enabled) ++candidates; }
        };
    }


    namespace
    {
        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            if (alignment <= 1u)
                return value;
            const uint32_t mask = alignment - 1u;
            return (value + mask) & ~mask;
        }
    }

    IopKernel::IopKernel(IopMemory &memory) noexcept
        : m_memory(memory)
    {
    }

    void IopKernel::reset()
    {
        if (m_generation == std::numeric_limits<uint64_t>::max())
            throw research::UnimplementedService("IOP kernel generation exhausted");
        ++m_generation;
        m_alarm.reset();
        m_threads.clear();
        m_cleanupMayBeNeeded = false;
        m_wakeCacheValid = false;
        m_nextWake = 0u;
        m_readyQueues.clear();
        m_preemptFrontThread = 0;
        m_irqReschedule = false;
        m_semaphores.clear();
        m_rpcQueues.clear();
        m_mailboxes.clear();
        m_eventFlags.clear();
        m_nextThreadId = 1;
        m_nextSemaphoreId = 1;
        // Keep event IDs local to this kernel and fresh across reset. An old
        // generation's event handle must not select the new system event.
        m_currentThread = nullptr;
        m_systemEventFlagId = createInternalEventFlag(2u, 0u, 0u);
    }

    void IopKernel::requireNoExpiredAlarm(uint64_t currentCycle) const
    {
        if (!m_alarm)
            return;
        if (m_alarm->generation == m_generation && currentCycle >= m_alarm->createdCycle &&
            (currentCycle < m_alarm->deadline || m_alarm->interruptCallbackBound))
            return;
        std::ostringstream detail;
        detail << "IOP alarm due/stale: callback IRQ continuation is not implemented"
               << " generation=" << m_alarm->generation << " current_generation=" << m_generation
               << " created=" << m_alarm->createdCycle << " deadline=" << m_alarm->deadline
               << " current=" << currentCycle << " callback=0x" << std::hex << m_alarm->function
               << " argument=0x" << m_alarm->argument << " gp=0x" << m_alarm->gp;
        throw research::UnimplementedService(detail.str());
    }

    void IopKernel::bindAlarmInterruptCallback(uint32_t function, uint32_t argument)
    {
        if (!m_alarm || m_alarm->generation != m_generation ||
            m_alarm->function != function || m_alarm->argument != argument)
            throw research::UnimplementedService("IOP alarm: interrupt binding without actual live registration");
        m_alarm->interruptCallbackBound = true;
    }

    std::optional<IopKernel::Alarm> IopKernel::takeDueBoundAlarm(uint64_t currentCycle)
    {
        requireNoExpiredAlarm(currentCycle);
        if (!m_alarm || !m_alarm->interruptCallbackBound || currentCycle < m_alarm->deadline)
            return std::nullopt;
        // Original THREADMAN removes the node before jalr(callback,arg).
        // The admitted MCMAN callback returns0, so it is not rearmed.
        return std::exchange(m_alarm, std::nullopt);
    }

    uint64_t IopKernel::nextAlarmCycle(uint64_t fallback) const noexcept
    {
        return m_alarm ? std::min(fallback, m_alarm->deadline) : fallback;
    }

    void IopKernel::requireRawRpcThreadOwner(const IopCpuState &cpu, const char *operation) const
    {
        if (!m_memory.rawRpcCallActive())
            return;
        if (m_currentThread != nullptr && &cpu == &m_currentThread->cpu &&
            m_currentThread->state == IopThreadState::Running)
            return;
        std::ostringstream detail;
        detail << "SIF raw direct call: " << operation
               << " requires the actual running kernel-thread CPU owner=" << currentThreadId()
               << " pc=0x" << std::hex << cpu.pc << " ra=0x" << cpu.gpr[31];
        throw research::UnimplementedService(detail.str());
    }

    bool IopKernel::dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle)
    {
        // In particular, Cancel must never hide a deadline that has already
        // been crossed by this same global IOP clock.
        requireNoExpiredAlarm(currentCycle);
        if (m_memory.rawRpcCallActive())
        {
            // These older bounded placeholders must not turn a newly reached
            // original RPC path into an apparently successful platform call.
            if (ordinal == 36u || ordinal == 38u)
            {
                std::ostringstream detail;
                detail << "SIF raw direct call: unimplemented thbase operation ordinal=" << ordinal
                       << " pc=0x" << std::hex << cpu.pc << " ra=0x" << cpu.gpr[31]
                       << " a0=0x" << cpu.gpr[4] << " a1=0x" << cpu.gpr[5]
                       << " a2=0x" << cpu.gpr[6] << " a3=0x" << cpu.gpr[7]
                       << " sp=0x" << cpu.gpr[29] << " gp=0x" << cpu.gpr[28];
                throw research::UnimplementedService(detail.str());
            }
            const bool selfOperation = ordinal == 8u || ordinal == 9u || ordinal == 16u ||
                ordinal == 17u || ordinal == 20u || ordinal == 21u || ordinal == 24u || ordinal == 33u;
            const bool implicitSelf = (ordinal == 14u || ordinal == 15u || ordinal == 22u || ordinal == 23u) &&
                cpu.gpr[4] == 0u;
            const bool targetsCurrent = (ordinal == 10u || ordinal == 11u || ordinal == 29u || ordinal == 30u) &&
                currentThreadId() != 0 && cpu.gpr[4] == static_cast<uint32_t>(currentThreadId());
            if (selfOperation || implicitSelf || targetsCurrent)
                requireRawRpcThreadOwner(cpu, "thbase self/blocking operation");
        }
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4: // CreateThread
        {
            const uint32_t descriptor = cpu.gpr[4];
            IopThread thread;
            thread.id = static_cast<int>(m_nextThreadId++);
            thread.attr = m_memory.read32(descriptor + 0u);
            thread.option = m_memory.read32(descriptor + 4u);
            thread.createGp = cpu.gpr[28];
            thread.entry = m_memory.read32(descriptor + 8u);
            thread.stackSize = std::max<uint32_t>(m_memory.read32(descriptor + 12u), 0x100u);
            thread.priority = std::clamp<uint32_t>(m_memory.read32(descriptor + 16u), 1u, 126u);
            thread.initialPriority = thread.priority;
            if (thread.stackSize > IopMemory::RamSize - kStackGuardBytes)
            {
                setV0(-400);
                return true;
            }
            thread.stackBase = m_memory.allocate(thread.stackSize + kStackGuardBytes, 16u);
            if (thread.stackBase == 0u)
            {
                setV0(-400);
                return true;
            }
            // THREADMAN CreateThread dec..e08: TH_NO_FILLSTACK skips
            // the FF fill, which excludes the upper 48 bytes exactly.
            if ((thread.attr & 0x100000u) == 0u)
                for (uint32_t offset = 0u; offset < thread.stackSize - 48u; ++offset)
                    m_memory.write8(thread.stackBase + offset, 0xFFu);
            const int id = thread.id;
            m_threads.emplace(id, std::move(thread));
            setV0(id);
            return true;
        }
        case 5: // DeleteThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            removeMailboxWaiter(id);
            removeReady(id);
            if (it->second.stackBase != 0u)
                (void)m_memory.freeAllocation(it->second.stackBase);
            m_wakeCacheValid = false; // DeleteThread may remove a delayed thread.
            m_threads.erase(it);
            setV0(0);
            return true;
        }
        case 6: // StartThread
        case 7: // StartThreadArgs
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            IopThread &thread = it->second;
            if (thread.state != IopThreadState::Dormant)
            {
                setV0(-414);
                return true;
            }
            // IOPRP THREADMAN thbase6: 10fc..1130 clears exactly the
            // 184-byte saved context, then f98..1050 populates its fields.
            // The guest can read these bytes after entry (SIO2D does).
            // Validate before changing RAM, CPU state, priority or ready order.
            uint32_t contextAddress = 0u;
            if (ordinal == 6u)
            {
                const uint64_t top = static_cast<uint64_t>(thread.stackBase) + (thread.stackSize & ~3u);
                if (thread.stackBase == 0u || (thread.stackBase & 3u) != 0u || thread.stackSize < 184u ||
                    top > IopMemory::RamSize || !m_memory.ownsRamRange(thread.stackBase, thread.stackSize))
                    throw research::UnimplementedService("IOP StartThread6: invalid saved-context stack range");
                contextAddress = static_cast<uint32_t>(top) - 184u;
            }
            IopCpuState initial{};
            initial.pc = thread.entry;
            initial.gpr[4] = cpu.gpr[5];
            initial.gpr[5] = ordinal == 7 ? cpu.gpr[6] : 0u;
            initial.gpr[28] = thread.createGp;
            initial.gpr[29] = ordinal == 6u ? contextAddress + 0x98u :
                alignUp(thread.stackBase + thread.stackSize, 16u) - 32u;
            initial.gpr[30] = initial.gpr[29];
            initial.gpr[31] = kThreadReturnSentinel;
            // Original saved status404|(attr&8) is restored through RFE;
            // the first entry instruction observes401, not saved-frame404.
            const uint32_t savedStatus = 0x404u | (thread.attr & 8u);
            initial.cop0[12] = (savedStatus & ~0x3Fu) | ((savedStatus >> 2u) & 0xFu);
            if (ordinal == 6u)
            {
                std::array<uint32_t, 46> context{};
                context[0] = 0xFFFFFFFEu;
                for (size_t reg = 1u; reg < initial.gpr.size(); ++reg) context[reg] = initial.gpr[reg];
                context[0x88u / 4u] = savedStatus;
                context[0x8Cu / 4u] = initial.pc;
                context[0x90u / 4u] = 1u;
                // Saved RA uses this L1 kernel's existing ExitThread adapter;
                // no guessed address of an unloaded original THREADMAN body.
                if (!m_memory.writeRam(contextAddress, context.data(), sizeof(context)))
                    throw research::UnimplementedService("IOP StartThread6: saved-context write failed");
            }
            thread.priority = thread.initialPriority;
            thread.cpu = initial;
            makeReady(thread);
            if (isCurrentThreadCpu(cpu) && thread.priority < m_currentThread->priority)
                preemptCurrent(cpu);
            setV0(0);
            return true;
        }
        case 8: // ExitThread
        case 9: // ExitDeleteThread
            if (m_currentThread != nullptr)
            {
                setThreadState(*m_currentThread, ordinal == 9 ? IopThreadState::Dead : IopThreadState::Dormant);
                cpu.stopped = true;
                cpu.yielded = true;
            }
            setV0(0);
            return true;
        case 10:
        case 11: // TerminateThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            removeMailboxWaiter(id);
            removeReady(id);
            setThreadState(it->second, IopThreadState::Dormant);
            setV0(0);
            return true;
        }
        case 12: // PAL THREADMAN0101 / IOPRP boot_07 THBASE0102: JR ra; v0 = -1.
        case 13:
            setV0(-1);
            return true;
        case 14:
        case 15:
        {
            int id = static_cast<int>(cpu.gpr[4]);
            if (id == 0 && m_currentThread != nullptr)
                id = m_currentThread->id;
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            it->second.priority = std::clamp<uint32_t>(cpu.gpr[5], 1u, 126u);
            if (it->second.state == IopThreadState::Ready)
                makeReady(it->second);
            if (m_currentThread == &it->second && isCurrentThreadCpu(cpu) && !m_readyQueues.empty() &&
                it->second.priority >= m_readyQueues.begin()->first)
            {
                // Original ChangeThreadPriority requeues current at the tail,
                // including equal priority. This is not preempt-front(5b0).
                m_preemptFrontThread = 0;
                cpu.yielded = true;
            }
            setV0(0);
            return true;
        }
        case 16:
        case 17:
            setV0(0);
            cpu.yielded = true;
            return true;
        case 18:
        case 19:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.state == IopThreadState::Sleep ||
                it->second.state == IopThreadState::Delay ||
                it->second.state == IopThreadState::Semaphore ||
                it->second.state == IopThreadState::EventFlag)
            {
                makeReady(it->second);
            }
            setV0(0);
            return true;
        }
        case 20:
            setV0(m_currentThread != nullptr ? m_currentThread->id : 0);
            return true;
        case 21:
            requireCurrentStack(cpu, 40u, 168u);
            setV0(static_cast<int32_t>(IopMemory::physicalAddress(cpu.gpr[29]) - 40u - m_currentThread->stackBase));
            return true;
        case 22:
        case 23:
            setV0(referThreadStatus(static_cast<int>(cpu.gpr[4]), cpu.gpr[5]) ? 0 : -1);
            return true;
        case 24: // SleepThread
            if (m_currentThread != nullptr)
            {
                if (m_currentThread->wakeupCount > 0)
                    --m_currentThread->wakeupCount;
                else
                    sleepCurrent(cpu);
            }
            setV0(0);
            return true;
        case 25:
        case 26:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.state == IopThreadState::Sleep)
                makeReady(it->second);
            else
                ++it->second.wakeupCount;
            setV0(0);
            return true;
        }
        case 27:
        case 28:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            const int old = it->second.wakeupCount;
            it->second.wakeupCount = 0;
            setV0(old);
            return true;
        }
        case 29:
        case 30: // SuspendThread / iSuspendThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            removeReady(id);
            setThreadState(it->second, IopThreadState::Suspended);
            if (m_currentThread == &it->second)
                cpu.yielded = true;
            setV0(0);
            return true;
        }
        case 31:
        case 32: // ResumeThread / iResumeThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.state == IopThreadState::Suspended)
                makeReady(it->second);
            setV0(0);
            return true;
        }
        case 33: // DelayThread
            if (m_currentThread != nullptr)
            {
                const uint64_t delayCycles = (static_cast<uint64_t>(cpu.gpr[4]) * kIopClockHz + 999'999ull) / 1'000'000ull;
                delayCurrentUntil(currentCycle + std::max<uint64_t>(delayCycles, 1u), cpu);
            }
            setV0(0);
            return true;
        case 34: // GetSystemTime
            m_memory.write32(cpu.gpr[4], static_cast<uint32_t>(currentCycle));
            m_memory.write32(cpu.gpr[4] + 4u, static_cast<uint32_t>(currentCycle >> 32u));
            setV0(0);
            return true;
        case 35: // SetAlarm; Impl admits only separately source-bound CDVD/MC forms.
        {
            const uint32_t clockAddress = cpu.gpr[4];
            const uint32_t function = cpu.gpr[5];
            const auto ownedRange = [&](uint32_t address, uint32_t size) {
                const uint32_t physical = IopMemory::physicalAddress(address);
                return address != 0u && (address == physical || address == (physical | 0x80000000u) ||
                    address == (physical | 0xA0000000u)) && physical < IopMemory::RamSize &&
                    size <= IopMemory::RamSize - physical && m_memory.ownsRamRange(address, size);
            };
            if ((clockAddress & 3u) != 0u || (function & 3u) != 0u ||
                !ownedRange(clockAddress, 8u) || !ownedRange(function, 4u))
                throw research::UnimplementedService("IOP SetAlarm: invalid clock or callback range");
            const uint64_t delay = static_cast<uint64_t>(m_memory.read32(clockAddress)) |
                (static_cast<uint64_t>(m_memory.read32(clockAddress + 4u)) << 32u);
            if (delay == 0u || delay > std::numeric_limits<uint64_t>::max() - currentCycle)
                throw research::UnimplementedService("IOP SetAlarm: unsupported zero/overflow deadline");
            if (m_alarm)
            {
                if (m_alarm->function == function && m_alarm->argument == cpu.gpr[6])
                {
                    setV0(-104); // Original THREADMAN5ff4: duplicate(callback, argument).
                    return true;
                }
                throw research::UnimplementedService("IOP SetAlarm: second independent alarm requires its own capacity contract");
            }
            m_alarm = Alarm{m_generation, currentCycle, currentCycle + delay,
                function, cpu.gpr[6], cpu.gpr[28]};
            setV0(0); // Original60c4, after the actual registration above.
            return true;
        }
        case 37: // CancelAlarm matches callback and argument, not a fabricated ID.
            if (!m_alarm || m_alarm->function != cpu.gpr[4] || m_alarm->argument != cpu.gpr[5])
                setV0(-105); // Original THREADMAN6398: no matching live alarm.
            else
            {
                m_alarm.reset();
                setV0(0); // Original6338, after removal.
            }
            return true;
        case 36:
        case 38:
            throw research::UnimplementedService("IOP interrupt-context alarm contract is not implemented");
        case 39: // USec2SysClock
        {
            const uint64_t cycles = (static_cast<uint64_t>(cpu.gpr[4]) * kIopClockHz) / 1'000'000ull;
            m_memory.write32(cpu.gpr[5], static_cast<uint32_t>(cycles));
            m_memory.write32(cpu.gpr[5] + 4u, static_cast<uint32_t>(cycles >> 32u));
            setV0(0);
            return true;
        }
        case 40:
        {
            const uint64_t cycles = static_cast<uint64_t>(m_memory.read32(cpu.gpr[4])) | (static_cast<uint64_t>(m_memory.read32(cpu.gpr[4] + 4u)) << 32u);
            const uint64_t usec = (cycles * 1'000'000ull) / kIopClockHz;
            if (cpu.gpr[5] != 0u)
                m_memory.write32(cpu.gpr[5], static_cast<uint32_t>(usec / 1'000'000ull));
            if (cpu.gpr[6] != 0u)
                m_memory.write32(cpu.gpr[6], static_cast<uint32_t>(usec % 1'000'000ull));
            setV0(0);
            return true;
        }
        case 41: // Original thbase41 returns the owned system event ID.
            if (systemEventFlagId() == 0)
                return false;
            setV0(m_systemEventFlagId);
            return true;
        default:
            return false;
        }
    }

    bool IopKernel::referThreadStatus(int id, uint32_t outputAddress)
    {
        if (id == 0 && m_currentThread != nullptr)
            id = m_currentThread->id;
        const auto it = m_threads.find(id);
        if (it == m_threads.end() || outputAddress == 0u)
            return false;

        const IopThread &thread = it->second;
        if (thread.nativeService)
            throw research::UnimplementedService("IOP native service: Original guest thread introspection ABI is not represented");
        uint32_t status = 0x10u;
        switch (thread.state)
        {
        case IopThreadState::Running:
            status = 0x01u;
            break;
        case IopThreadState::Ready:
            status = 0x02u;
            break;
        case IopThreadState::Sleep:
        case IopThreadState::Delay:
        case IopThreadState::Semaphore:
        case IopThreadState::EventFlag:
        case IopThreadState::Mailbox:
            status = 0x04u;
            break;
        case IopThreadState::Suspended:
            status = 0x08u;
            break;
        default:
            status = 0x10u;
            break;
        }

        m_memory.write32(outputAddress + 0u, thread.attr);
        m_memory.write32(outputAddress + 4u, thread.option);
        m_memory.write32(outputAddress + 8u, status);
        m_memory.write32(outputAddress + 12u, thread.entry);
        m_memory.write32(outputAddress + 16u, thread.stackBase);
        m_memory.write32(outputAddress + 20u, thread.stackSize);
        m_memory.write32(outputAddress + 24u, thread.cpu.gpr[28]);
        m_memory.write32(outputAddress + 28u, thread.initialPriority);
        m_memory.write32(outputAddress + 32u, thread.priority);
        m_memory.write32(outputAddress + 36u, thread.state == IopThreadState::Sleep ? 1u : thread.state == IopThreadState::Delay   ? 2u
                                                                                       : thread.state == IopThreadState::Semaphore ? 3u
                                                                                       : thread.state == IopThreadState::EventFlag ? 4u
                                                                                       : thread.state == IopThreadState::Mailbox   ? 5u
                                                                                                                                   : 0u);
        m_memory.write32(outputAddress + 40u, static_cast<uint32_t>(thread.waitId));
        m_memory.write32(outputAddress + 44u, static_cast<uint32_t>(thread.wakeupCount));
        return true;
    }

    bool IopKernel::dispatchMailboxImport(uint16_t ordinal, IopCpuState &cpu)
    {
        if (ordinal == 8u)
            requireRawRpcThreadOwner(cpu, "ReceiveMbx");
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };
        switch (ordinal)
        {
        case 4: // Original FILEIO CreateMbx({attr0, option255}).
        {
            const uint32_t descriptor = cpu.gpr[4];
            if ((descriptor & 3u) != 0u || !m_memory.ownsRamRange(descriptor, 8u))
                throw research::UnimplementedService("thmsgbx4: unowned or unaligned descriptor");
            const uint32_t attr = m_memory.read32(descriptor);
            const uint32_t option = m_memory.read32(descriptor + 4u);
            if (attr != 0u || option != 255u)
                throw research::UnimplementedService("thmsgbx4: unsupported original FIFO descriptor");
            if (m_nextMailboxId == 0u || m_nextMailboxId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                throw research::UnimplementedService("thmsgbx4: mailbox handle space exhausted");
            Mailbox mailbox;
            mailbox.id = static_cast<int>(m_nextMailboxId);
            mailbox.attr = attr;
            mailbox.option = option;
            const int id = mailbox.id;
            m_mailboxes.emplace(id, std::move(mailbox));
            ++m_nextMailboxId;
            setV0(id);
            return true;
        }
        case 5: // DeleteMbx; queued messages remain owned by their callers.
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto mailbox = m_mailboxes.find(id);
            if (mailbox == m_mailboxes.end())
            {
                setV0(-410); // KE_UNKNOWN_MBXID.
                return true;
            }
            for (int threadId : mailbox->second.waiters)
            {
                const auto found = m_threads.find(threadId);
                if (found == m_threads.end() || found->second.state != IopThreadState::Mailbox ||
                    found->second.waitId != id)
                    throw research::UnimplementedService("thmsgbx5: stale mailbox waiter");
                IopThread &thread = found->second;
                thread.cpu.gpr[2] = static_cast<uint32_t>(-425); // KE_WAIT_DELETE, never successful Receive.
                thread.waitId = 0;
                thread.waitResultAddress = 0u;
                makeReady(thread);
            }
            m_mailboxes.erase(mailbox);
            setV0(0);
            return true;
        }
        case 6: // SendMbx(id, original message pointer), FIFO attributes only.
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto mailbox = m_mailboxes.find(id);
            if (mailbox == m_mailboxes.end())
            {
                setV0(-410);
                return true;
            }
            const uint32_t message = cpu.gpr[5];
            if (message == 0u || (message & 3u) != 0u || !m_memory.ownsRamRange(message, 8u))
                throw research::UnimplementedService("thmsgbx6: unowned or unaligned message header");
            for (const auto &[mailboxId, queued] : m_mailboxes)
            {
                (void)mailboxId;
                for (uint32_t pending : queued.messages)
                    if (IopMemory::physicalAddress(pending) == IopMemory::physicalAddress(message))
                        throw research::UnimplementedService("thmsgbx6: message already queued");
            }
            if (!mailbox->second.waiters.empty())
            {
                const int threadId = mailbox->second.waiters.front();
                const auto found = m_threads.find(threadId);
                if (found == m_threads.end() || found->second.state != IopThreadState::Mailbox ||
                    found->second.waitId != id || (found->second.waitResultAddress & 3u) != 0u ||
                    !m_memory.ownsRamRange(found->second.waitResultAddress, 4u))
                    throw research::UnimplementedService("thmsgbx6: missing live receiver or output owner");
                IopThread &thread = found->second;
                // Commit the actual message pointer before making the receiver ready.
                m_memory.write32(thread.waitResultAddress, message);
                thread.cpu.gpr[2] = 0u;
                thread.waitId = 0;
                thread.waitResultAddress = 0u;
                mailbox->second.waiters.pop_front();
                makeReady(thread);
            }
            else
            {
                if (mailbox->second.messages.size() >= IopMemory::RamSize / 8u)
                    throw research::UnimplementedService("thmsgbx6: bounded IOP message queue exhausted");
                // The reserved next word is uninitialized in original FILEIO.
                // Native FIFO ownership never interprets it or copies the job.
                mailbox->second.messages.push_back(message);
            }
            setV0(0);
            return true;
        }
        case 8: // ReceiveMbx(outPointer, id), original argument order.
        {
            const uint32_t output = cpu.gpr[4];
            const int id = static_cast<int>(cpu.gpr[5]);
            const auto mailbox = m_mailboxes.find(id);
            if (mailbox == m_mailboxes.end())
            {
                setV0(-410);
                return true;
            }
            if (output == 0u || (output & 3u) != 0u || !m_memory.ownsRamRange(output, 4u))
                throw research::UnimplementedService("thmsgbx8: unowned or unaligned result pointer");
            if (!mailbox->second.messages.empty())
            {
                const uint32_t message = mailbox->second.messages.front();
                if (!m_memory.ownsRamRange(message, 8u))
                    throw research::UnimplementedService("thmsgbx8: queued message owner was released");
                m_memory.write32(output, message);
                mailbox->second.messages.pop_front();
                setV0(0);
                return true;
            }
            if (m_currentThread == nullptr || &cpu != &m_currentThread->cpu ||
                m_currentThread->state != IopThreadState::Running)
                throw research::UnimplementedService("thmsgbx8: empty receive requires the actual running kernel thread");
            mailbox->second.waiters.push_back(m_currentThread->id);
            m_currentThread->waitId = id;
            m_currentThread->waitResultAddress = output;
            setThreadState(*m_currentThread, IopThreadState::Mailbox);
            cpu.yielded = true;
            setV0(0);
            return true;
        }
        default:
            return false;
        }
    }

    void IopKernel::removeMailboxWaiter(int threadId)
    {
        for (auto &[id, mailbox] : m_mailboxes)
        {
            (void)id;
            std::erase(mailbox.waiters, threadId);
        }
    }

    bool IopKernel::dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu, bool interruptContext)
    {
        if ((ordinal == 8u && interruptContext) || (ordinal == 6u && interruptContext) ||
            (ordinal == 7u && !interruptContext))
        {
            cpu.gpr[2] = static_cast<uint32_t>(-100);
            return true;
        }
        if (ordinal == 8u)
        {
            try
            {
                requireRawRpcThreadOwner(cpu, "WaitSema");
                if (m_memory.rawRpcCallActive() || m_currentThread != nullptr)
                    requireCurrentStack(cpu, 48u, 168u);
            }
            catch (const research::UnimplementedService &error)
            {
                const int id = static_cast<int>(cpu.gpr[4]);
                const auto semaphore = m_semaphores.find(id);
                size_t waiters = 0u;
                for (const auto &[threadId, thread] : m_threads)
                {
                    if (thread.state == IopThreadState::Semaphore && thread.waitId == id)
                        ++waiters;
                }
                std::ostringstream detail;
                detail << error.what() << " semaphore=" << id
                       << " exists=" << (semaphore != m_semaphores.end())
                       << " count=" << (semaphore != m_semaphores.end() ? semaphore->second.current : 0)
                       << " maximum=" << (semaphore != m_semaphores.end() ? semaphore->second.maximum : 0)
                       << " waiters=" << waiters << " generation=" << m_generation;
                throw research::UnimplementedService(detail.str());
            }
        }
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4:
        {
            const uint32_t descriptor = cpu.gpr[4];
            Semaphore semaphore;
            semaphore.id = static_cast<int>(m_nextSemaphoreId++);
            semaphore.attr = m_memory.read32(descriptor + 0u);
            semaphore.option = m_memory.read32(descriptor + 4u);
            semaphore.current = static_cast<int>(m_memory.read32(descriptor + 8u));
            semaphore.maximum = std::max(1, static_cast<int>(m_memory.read32(descriptor + 12u)));
            m_semaphores.emplace(semaphore.id, semaphore);
            setV0(semaphore.id);
            return true;
        }
        case 5:
            setV0(m_semaphores.erase(static_cast<int>(cpu.gpr[4])) != 0u ? 0 : -1);
            return true;
        case 6:
        case 7:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(-408);
                return true;
            }
            Semaphore &semaphore = it->second;
            if (!semaphore.waiters.empty())
            {
                const auto waiter = m_threads.find(semaphore.waiters.front());
                if (waiter == m_threads.end() || waiter->second.state != IopThreadState::Semaphore ||
                    waiter->second.waitId != id || semaphore.current != 0)
                    throw research::UnimplementedService("IOP semaphore: stale waiter/count invariant");
                IopThread &thread = waiter->second;
                semaphore.waiters.pop_front();
                makeReady(thread);
                thread.waitId = 0;
                thread.cpu.gpr[2] = 0u;
                // Direct handoff: no transient count increment. Signal6 may
                // preempt for a higher priority waiter; iSignal7 only readies it.
                if (ordinal == 6u && isCurrentThreadCpu(cpu) && thread.priority < m_currentThread->priority)
                    preemptCurrent(cpu);
                if (ordinal == 7u)
                    m_irqReschedule = true;
            }
            else if (semaphore.current >= semaphore.maximum)
            {
                setV0(-420);
                return true;
            }
            else
                ++semaphore.current;
            setV0(0);
            return true;
        }
        case 8:
        case 9:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(ordinal == 8u ? -408 : -1);
                return true;
            }
            if (it->second.current > 0)
            {
                --it->second.current;
                setV0(0);
            }
            else if (ordinal == 9)
                setV0(-419);
            else if (isCurrentThreadCpu(cpu))
            {
                auto &waiters = it->second.waiters;
                if (std::find(waiters.begin(), waiters.end(), m_currentThread->id) != waiters.end())
                    throw research::UnimplementedService("IOP semaphore: duplicate waiter");
                auto position = waiters.end();
                if ((it->second.attr & 1u) != 0u)
                    position = std::find_if(waiters.begin(), waiters.end(), [&](int other) {
                        return static_cast<int32_t>(m_threads.at(other).priority) >
                            static_cast<int32_t>(m_currentThread->priority);
                    });
                waiters.insert(position, m_currentThread->id);
                setThreadState(*m_currentThread, IopThreadState::Semaphore);
                m_currentThread->waitId = id;
                cpu.yielded = true;
                setV0(0);
            }
            else
                throw research::UnimplementedService("IOP semaphore: blocking wait without actual CPU owner");
            return true;
        }
        case 11:
        case 12:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(-1);
                return true;
            }
            const uint32_t outputAddress = cpu.gpr[5];
            if (outputAddress != 0u)
            {
                m_memory.write32(outputAddress + 0u, it->second.attr);
                m_memory.write32(outputAddress + 4u, it->second.option);
                m_memory.write32(outputAddress + 8u, 0u);
                m_memory.write32(outputAddress + 12u, static_cast<uint32_t>(it->second.maximum));
                m_memory.write32(outputAddress + 16u, static_cast<uint32_t>(it->second.current));
                uint32_t waiters = 0u;
                for (const auto &[threadId, thread] : m_threads)
                {
                    if (thread.state == IopThreadState::Semaphore && thread.waitId == id)
                        ++waiters;
                }
                m_memory.write32(outputAddress + 20u, waiters);
            }
            setV0(0);
            return true;
        }
        default:
            return false;
        }
    }

    bool IopKernel::eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode)
    {
        if (bits == 0u)
            return false;
        return (mode & 1u) != 0u ? (event.bits & bits) != 0u : (event.bits & bits) == bits;
    }

    void IopKernel::wakeEventWaiters(EventFlag &event)
    {
        for (auto &[threadId, thread] : m_threads)
        {
            if (thread.state != IopThreadState::EventFlag || thread.waitId != event.id)
                continue;
            if (!eventSatisfied(event, thread.waitBits, thread.waitMode))
                continue;

            if (thread.waitResultAddress != 0u)
                m_memory.write32(thread.waitResultAddress, event.bits);
            thread.cpu.gpr[2] = 0u;
            if ((thread.waitMode & 0x10u) != 0u)
                event.bits = 0u;
            makeReady(thread);
            thread.waitId = 0;
            thread.waitBits = 0;
            thread.waitMode = 0;
            thread.waitResultAddress = 0;
            if (event.bits == 0u)
                break;
        }
    }

    int IopKernel::createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits)
    {
        if (m_nextEventFlagId > static_cast<uint32_t>(std::numeric_limits<int>::max()))
            return -400;
        EventFlag event;
        event.id = static_cast<int>(m_nextEventFlagId++);
        event.attr = attr;
        event.option = option;
        event.bits = bits;
        const int id = event.id;
        m_eventFlags.emplace(id, event);
        return id;
    }

    bool IopKernel::setInternalEventFlag(int id, uint32_t bits)
    {
        const auto event = m_eventFlags.find(id);
        if (event == m_eventFlags.end())
            return false;
        event->second.bits |= bits;
        wakeEventWaiters(event->second);
        return true;
    }

    bool IopKernel::dispatchEventImport(uint16_t ordinal, IopCpuState &cpu)
    {
        if (ordinal == 10u)
        {
            requireRawRpcThreadOwner(cpu, "WaitEventFlag");
            if (m_memory.rawRpcCallActive() || m_currentThread != nullptr)
                requireCurrentStack(cpu, 64u, 168u);
        }
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4:
        {
            const uint32_t descriptor = cpu.gpr[4];
            setV0(createInternalEventFlag(m_memory.read32(descriptor + 0u),
                                          m_memory.read32(descriptor + 4u),
                                          m_memory.read32(descriptor + 8u)));
            return true;
        }
        case 5:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            if (m_eventFlags.erase(id) == 0u)
            {
                setV0(-1);
                return true;
            }
            for (auto &[threadId, thread] : m_threads)
            {
                if (thread.state == IopThreadState::EventFlag && thread.waitId == id)
                {
                    makeReady(thread);
                    thread.waitId = 0;
                    thread.cpu.gpr[2] = static_cast<uint32_t>(-1);
                }
            }
            setV0(0);
            return true;
        }
        case 6:
        case 7:
        {
            if (!setInternalEventFlag(static_cast<int>(cpu.gpr[4]), cpu.gpr[5]))
            {
                setV0(-1);
                return true;
            }
            setV0(0);
            return true;
        }
        case 8:
        case 9:
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            // IOP ClearEventFlag applies a mask: callers pass ~bitsToClear.
            event->second.bits &= cpu.gpr[5];
            setV0(0);
            return true;
        }
        case 10: // WaitEventFlag
        case 11: // PollEventFlag
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            const uint32_t bits = cpu.gpr[5];
            const uint32_t mode = cpu.gpr[6];
            if (eventSatisfied(event->second, bits, mode))
            {
                if (cpu.gpr[7] != 0u)
                    m_memory.write32(cpu.gpr[7], event->second.bits);
                if ((mode & 0x10u) != 0u)
                    event->second.bits = 0u;
                setV0(0);
            }
            else if (ordinal == 11)
                setV0(-418);
            else if (m_currentThread != nullptr)
            {
                setThreadState(*m_currentThread, IopThreadState::EventFlag);
                m_currentThread->waitId = event->second.id;
                m_currentThread->waitBits = bits;
                m_currentThread->waitMode = mode;
                m_currentThread->waitResultAddress = cpu.gpr[7];
                setV0(0);
                cpu.yielded = true;
            }
            else
                setV0(-418);
            return true;
        }
        case 13:
        case 14:
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            if (cpu.gpr[5] != 0u)
            {
                uint32_t waiters = 0u;
                for (const auto &[threadId, thread] : m_threads)
                {
                    if (thread.state == IopThreadState::EventFlag && thread.waitId == event->second.id)
                        ++waiters;
                }
                m_memory.write32(cpu.gpr[5] + 0u, event->second.attr);
                m_memory.write32(cpu.gpr[5] + 4u, event->second.option);
                m_memory.write32(cpu.gpr[5] + 8u, event->second.bits);
                m_memory.write32(cpu.gpr[5] + 12u, event->second.bits);
                m_memory.write32(cpu.gpr[5] + 16u, waiters);
            }
            setV0(0);
            return true;
        }
        default:
            return false;
        }
    }

    bool IopKernel::isCurrentThreadCpu(const IopCpuState &cpu) const noexcept
    {
        return m_currentThread != nullptr && &cpu == &m_currentThread->cpu &&
            m_currentThread->state == IopThreadState::Running;
    }

    const IopThread *IopKernel::threadStateForNative(int id) const noexcept
    {
        const auto thread = m_threads.find(id);
        return thread != m_threads.end() ? &thread->second : nullptr;
    }

    void IopKernel::markNativeServiceThread(int id)
    {
        const auto thread = m_threads.find(id);
        if (thread == m_threads.end() || thread->second.state != IopThreadState::Dormant)
            throw research::UnimplementedService("IOP native service: no newly created Dormant thread");
        thread->second.nativeService = true;
    }

    void IopKernel::requireCurrentStack(const IopCpuState &cpu, uint32_t frameBytes,
                                        uint32_t minimumMargin) const
    {
        const uint32_t sp = IopMemory::physicalAddress(cpu.gpr[29]);
        const auto *owner = m_currentThread;
        const int64_t margin = owner != nullptr ? static_cast<int64_t>(sp) - frameBytes - owner->stackBase : -1;
        if (isCurrentThreadCpu(cpu) && (cpu.gpr[29] & 3u) == 0u &&
            static_cast<uint64_t>(sp) <= static_cast<uint64_t>(owner->stackBase) + owner->stackSize &&
            margin >= minimumMargin && m_memory.ownsRamRange(owner->stackBase, owner->stackSize))
            return;
        std::ostringstream detail;
        detail << "IOP kernel stack: actual CPU/TCB stack contract unavailable owner=" << currentThreadId()
               << " sp=0x" << std::hex << cpu.gpr[29] << " stack=0x" << (owner ? owner->stackBase : 0u)
               << " pc=0x" << cpu.pc << " ra=0x" << cpu.gpr[31] << std::dec
               << " frame=" << frameBytes << " margin=" << margin << " minimum=" << minimumMargin;
        throw research::UnimplementedService(detail.str());
    }

    void IopKernel::registerRpcQueue(uint32_t queue, int threadId, IopCpuState &cpu)
    {
        requireCurrentStack(cpu, 0u, 168u);
        if (threadId <= 0 || threadId != currentThreadId() || (queue & 3u) != 0u ||
            !m_memory.ownsRamRange(queue, 24u) || m_rpcQueues.contains(queue))
            throw research::UnimplementedService("SIF queue: invalid/duplicate queue or actual registering owner");
        for (const auto &[address, existing] : m_rpcQueues)
            if (existing.threadId == threadId)
                throw research::UnimplementedService("SIF queue: one worker registered for multiple queues");
        RpcQueue item;
        item.threadId = threadId;
        item.generation = m_generation;
        m_rpcQueues.emplace(queue, item);
        m_memory.write32(queue, static_cast<uint32_t>(threadId));
        for (uint32_t offset = 4u; offset < 24u; offset += 4u)
            m_memory.write32(queue + offset, 0u);
    }

    void IopKernel::parkRpcQueue(uint32_t queue, IopCpuState &cpu)
    {
        requireCurrentStack(cpu, 24u + 88u, 168u);
        const auto it = m_rpcQueues.find(queue);
        if (it == m_rpcQueues.end() || it->second.generation != m_generation ||
            it->second.threadId != currentThreadId() || it->second.active ||
            m_memory.read32(queue) != static_cast<uint32_t>(currentThreadId()))
            throw research::UnimplementedService("SIF queue: RpcLoop has no matching actual registered owner");
        it->second.parked = cpu;
        it->second.sleeping = true;
        sleepCurrent(cpu);
    }

    void IopKernel::enqueueRpcCall(uint32_t queue, uint32_t function, uint32_t fno,
                                   uint32_t buffer, uint32_t bytes, uint32_t gp,
                                   uint32_t instructionBudget, uint64_t deadline)
    {
        const auto it = m_rpcQueues.find(queue);
        if (it == m_rpcQueues.end())
            throw research::UnimplementedService("SIF queue: unregistered worker");
        RpcQueue &item = it->second;
        const auto thread = m_threads.find(item.threadId);
        if (m_currentThread != nullptr || item.generation != m_generation || !item.sleeping || item.active ||
            thread == m_threads.end() || thread->second.state != IopThreadState::Sleep ||
            item.parked.gpr[28] != gp || (function & 3u) != 0u || instructionBudget == 0u ||
            m_memory.read32(queue) != static_cast<uint32_t>(item.threadId))
            throw research::UnimplementedService("SIF queue: busy/stale/foreign CPU, GP or worker context");
        IopThread &worker = thread->second;
        const uint32_t sp = IopMemory::physicalAddress(item.parked.gpr[29]);
        // Original RpcLoop reserves24 bytes, ExecRequest88. Keep the real
        // worker's stack/GP/a3, never the old detached call-slot stack.
        if (sp < worker.stackBase + 24u + 88u + 216u ||
            static_cast<uint64_t>(sp) > static_cast<uint64_t>(worker.stackBase) + worker.stackSize ||
            !m_memory.ownsRamRange(sp - 112u, 112u))
            throw research::UnimplementedService("SIF queue: original worker stack has no RPC frame/headroom");
        worker.cpu = item.parked;
        worker.cpu.pc = function;
        worker.cpu.gpr[4] = fno;
        worker.cpu.gpr[5] = buffer;
        worker.cpu.gpr[6] = bytes;
        worker.cpu.gpr[29] = item.parked.gpr[29] - 112u;
        worker.cpu.gpr[31] = kRpcReturnSentinel;
        worker.cpu.stopped = false;
        worker.cpu.yielded = false;
        worker.cpu.branchPending = false;
        worker.cpu.pendingLoad = false;
        makeReady(worker);
        item.active = true;
        item.sleeping = false;
        item.instructionsLeft = instructionBudget;
        item.deadline = deadline;
        m_memory.write32(queue + 4u, 1u);
    }

    std::optional<uint32_t> IopKernel::activeRpcQueue(const IopCpuState &cpu) const
    {
        for (const auto &[queue, item] : m_rpcQueues)
        {
            const auto thread = m_threads.find(item.threadId);
            if (item.active && thread != m_threads.end() && &cpu == &thread->second.cpu)
            {
                if (item.generation != m_generation)
                    throw research::UnimplementedService("SIF queue: stale active worker generation");
                return queue;
            }
        }
        return std::nullopt;
    }

    void IopKernel::accountRpcInstruction(const IopCpuState &cpu, uint64_t currentCycle)
    {
        const auto queue = activeRpcQueue(cpu);
        if (!queue)
            return;
        RpcQueue &item = m_rpcQueues.at(*queue);
        if (!isCurrentThreadCpu(cpu) || item.instructionsLeft == 0u || currentCycle >= item.deadline)
            throw research::UnimplementedService("SIF queue: worker CPU ownership or bounded execution budget exhausted");
        --item.instructionsLeft;
    }

    void IopKernel::finishRpcCall(uint32_t queue, IopCpuState &cpu)
    {
        const auto actual = activeRpcQueue(cpu);
        if (!actual || *actual != queue || !isCurrentThreadCpu(cpu) || cpu.pc != kRpcReturnSentinel || cpu.exception)
            throw research::UnimplementedService("SIF queue: completion before actual owner handler return");
        RpcQueue &item = m_rpcQueues.at(queue);
        cpu = item.parked;
        cpu.yielded = true;
        cpu.stopped = false;
        setThreadState(*m_currentThread, IopThreadState::Sleep);
        item.active = false;
        item.sleeping = true;
        m_memory.write32(queue + 4u, 0u);
    }

    void IopKernel::sleepCurrent(IopCpuState &cpu)
    {
        requireRawRpcThreadOwner(cpu, "SleepThread/RpcLoop");
        if (m_currentThread == nullptr)
            return;
        setThreadState(*m_currentThread, IopThreadState::Sleep);
        cpu.yielded = true;
    }

    void IopKernel::delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu)
    {
        requireRawRpcThreadOwner(cpu, "DelayThread");
        if (m_currentThread == nullptr)
            return;
        m_currentThread->wakeCycle = wakeCycle;
        setThreadState(*m_currentThread, IopThreadState::Delay);
        cpu.yielded = true;
    }

    void IopKernel::removeReady(int id)
    {
        for (auto it = m_readyQueues.begin(); it != m_readyQueues.end();)
        {
            std::erase(it->second, id);
            if (it->second.empty())
                it = m_readyQueues.erase(it);
            else
                ++it;
        }
    }

    void IopKernel::setThreadState(IopThread &thread, IopThreadState state) noexcept
    {
        if (thread.state == IopThreadState::Delay || state == IopThreadState::Delay)
            m_wakeCacheValid = false;
        if (state == IopThreadState::Dead)
            m_cleanupMayBeNeeded = true;
        thread.state = state;
    }

    void IopKernel::makeReady(IopThread &thread, bool front)
    {
        removeReady(thread.id);
        setThreadState(thread, IopThreadState::Ready);
        auto &queue = m_readyQueues[thread.priority];
        if (front)
            queue.push_front(thread.id);
        else
            queue.push_back(thread.id);
    }

    void IopKernel::preemptCurrent(IopCpuState &cpu)
    {
        if (!isCurrentThreadCpu(cpu))
            throw research::UnimplementedService("IOP scheduler: preemption has no actual current CPU");
        m_preemptFrontThread = m_currentThread->id;
        cpu.yielded = true;
    }

    void IopKernel::irqExitCheckpoint(IopCpuState &cpu)
    {
        if (!m_irqReschedule || !isCurrentThreadCpu(cpu) || cpu.yielded)
            return;
        m_irqReschedule = false;
        if (!m_readyQueues.empty() && m_readyQueues.begin()->first < m_currentThread->priority)
            preemptCurrent(cpu);
    }

    IopThread *IopKernel::beginNextReady(uint64_t currentCycle)
    {
        if (m_currentThread != nullptr)
            throw research::UnimplementedService("IOP scheduler: selecting over an active CPU owner");
        IopThreadScanProbe scan{iopMeasureReadyScan};
        if (!m_wakeCacheValid || m_nextWake <= currentCycle)
        {
            uint64_t nextWake = std::numeric_limits<uint64_t>::max();
            for (auto &[id, thread] : m_threads)
            {
                scan.inspect(thread);
                if (thread.state != IopThreadState::Delay)
                    continue;
                if (thread.wakeCycle <= currentCycle)
                    makeReady(thread);
                else
                    nextWake = std::min(nextWake, thread.wakeCycle);
            }
            // Preserve the original ID-order wake traversal and queue insertion.
            m_nextWake = nextWake;
            m_wakeCacheValid = true;
        }
        while (!m_readyQueues.empty())
        {
            scan.queueCandidate();
            auto queue = m_readyQueues.begin();
            const uint32_t priority = queue->first;
            const int id = queue->second.front();
            queue->second.pop_front();
            if (queue->second.empty())
                m_readyQueues.erase(queue);
            const auto found = m_threads.find(id);
            if (found == m_threads.end() || found->second.state != IopThreadState::Ready)
                continue;
            IopThread &next = found->second;
            if (next.priority != priority)
                throw research::UnimplementedService("IOP scheduler: stale ready priority");
            m_currentThread = &next;
            m_irqReschedule = false; // Idle/previous IRQ admission selected the highest ready priority.
            setThreadState(next, IopThreadState::Running);
            next.cpu.stopped = false;
            next.cpu.yielded = false;
            return &next;
        }
        return nullptr;
    }

    uint64_t IopKernel::nextWakeCycle(uint64_t fallback) const
    {
        IopThreadScanProbe scan{iopMeasureWakeScan};
        if (!m_wakeCacheValid)
        {
            m_nextWake = std::numeric_limits<uint64_t>::max();
            for (const auto &[id, thread] : m_threads)
            {
                scan.inspect(thread);
                if (thread.state == IopThreadState::Delay)
                    m_nextWake = std::min(m_nextWake, thread.wakeCycle);
            }
            m_wakeCacheValid = true;
        }
        return std::min(fallback, m_nextWake);
    }

    void IopKernel::endTimeslice(IopThread &thread, uint32_t returnSentinel)
    {
        if (thread.state != IopThreadState::Dead && (thread.cpu.pc == returnSentinel || thread.cpu.stopped))
        {
            setThreadState(thread, IopThreadState::Dormant);
            removeReady(thread.id);
        }
        else if (thread.state == IopThreadState::Running)
            // Exhausting a host instruction/accounting budget is not a guest
            // reschedule. Preserve this runner ahead of equal-priority peers.
            makeReady(thread, !thread.cpu.yielded || m_preemptFrontThread == thread.id);
        else if (thread.state != IopThreadState::Ready)
            removeReady(thread.id);
        if (m_preemptFrontThread == thread.id)
            m_preemptFrontThread = 0;
        m_currentThread = nullptr;
        cleanupDeadThreads();
    }

    void IopKernel::cleanupDeadThreads()
    {
        IopThreadScanProbe scan{iopMeasureCleanupScan};
        // False proves there is no Dead entry; true may conservatively scan.
        if (!m_cleanupMayBeNeeded)
            return;
        for (auto thread = m_threads.begin(); thread != m_threads.end();)
        {
            scan.inspect(thread->second);
            if (thread->second.state != IopThreadState::Dead)
            {
                ++thread;
                continue;
            }
            removeMailboxWaiter(thread->first);
            removeReady(thread->first);
            if (thread->second.stackBase != 0u)
                (void)m_memory.freeAllocation(thread->second.stackBase);
            thread = m_threads.erase(thread);
        }
        m_cleanupMayBeNeeded = false;
    }

    void IopKernel::terminateThreadsInRange(uint32_t base, uint32_t size)
    {
        for (auto &[id, thread] : m_threads)
        {
            const uint32_t pc = IopMemory::physicalAddress(thread.cpu.pc);
            if (pc >= base && pc < base + size)
            {
                removeReady(id);
                setThreadState(thread, IopThreadState::Dead);
            }
        }
    }
}
