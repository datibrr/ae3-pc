#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace ae3::host
{
inline std::atomic<bool> fieldPcmPaused{false};

class SettingsPadGate
{
public:
    void holdUntilRelease() noexcept { m_waitingForRelease = true; }

    [[nodiscard]] bool allow(bool settingsOpen, bool escapeDown, bool menuKeyDown) noexcept
    {
        if (!escapeDown && !menuKeyDown)
            m_waitingForRelease = false;
        return !settingsOpen && !escapeDown && !m_waitingForRelease;
    }

private:
    bool m_waitingForRelease = false;
};

// Bound for an optional interactive run. The scheduler continues to own the
// existing mutex, wake condition and stop flag.
class FieldPause
{
public:
    using Clock = std::chrono::steady_clock;

    void bind(std::mutex &eventMutex, std::condition_variable &eventReady,
              const std::atomic<bool> &stopping)
    {
        std::lock_guard lock(m_bindingMutex);
        m_eventMutex = &eventMutex;
        m_eventReady = &eventReady;
        m_stopping = &stopping;
    }

    void request(bool pause)
    {
        std::lock_guard binding(m_bindingMutex);
        if (!m_eventMutex)
        {
            // The window can request a pause before the guest starts its run.
            m_requested.store(pause, std::memory_order_release);
            return;
        }
        {
            std::lock_guard lock(*m_eventMutex);
            m_requested.store(pause, std::memory_order_release);
        }
        m_eventReady->notify_all();
    }

    [[nodiscard]] bool paused() const noexcept
    {
        return m_paused.load(std::memory_order_acquire);
    }

    // Called after the complete due batch containing VBlankStart. Only the
    // host deadlines shift, with the existing event mutex held.
    template <class ScheduledEvents>
    Clock::duration waitAtBoundary(ScheduledEvents &deadlines)
    {
        if (!m_requested.load(std::memory_order_acquire))
            return {};

        std::unique_lock lock(*m_eventMutex);
        if (!m_requested.load(std::memory_order_relaxed) || m_stopping->load(std::memory_order_acquire))
            return {};

        const auto started = Clock::now();
        fieldPcmPaused.store(true, std::memory_order_release);
        m_paused.store(true, std::memory_order_release);
        m_eventReady->notify_all();
        m_eventReady->wait(lock, [&] {
            return !m_requested.load(std::memory_order_relaxed) || m_stopping->load(std::memory_order_acquire);
        });
        Clock::duration elapsed{};
        if (!m_stopping->load(std::memory_order_acquire))
        {
            elapsed = Clock::now() - started;
            for (auto &deadline : deadlines)
                deadline.hostDeadline += elapsed;
        }
        fieldPcmPaused.store(false, std::memory_order_release);
        m_paused.store(false, std::memory_order_release);
        return elapsed;
    }

private:
    std::mutex m_bindingMutex;
    std::mutex *m_eventMutex = nullptr;
    std::condition_variable *m_eventReady = nullptr;
    const std::atomic<bool> *m_stopping = nullptr;
    std::atomic<bool> m_requested{false};
    std::atomic<bool> m_paused{false};
};

inline thread_local FieldPause *executorFieldPause = nullptr;

// Updating the predicate under the same mutex closes the stop-versus-wait gap.
inline void requestExecutorStop(std::mutex &eventMutex, std::condition_variable &eventReady,
                                std::atomic<bool> &stopping, std::atomic<bool> &checkpointPending)
{
    {
        std::lock_guard lock(eventMutex);
        stopping.store(true, std::memory_order_release);
        checkpointPending.store(true, std::memory_order_release);
    }
    eventReady.notify_all();
}
}
