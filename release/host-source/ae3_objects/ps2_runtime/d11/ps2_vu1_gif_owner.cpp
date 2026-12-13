#include "ps2_vu1_gif_owner.h"
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ae3::research
{
    thread_local const Vu1GifOwner *Vu1GifOwner::s_owner = nullptr;
    thread_local const Vu1GifOwner::Command *Vu1GifOwner::s_command = nullptr;

    Vu1GifOwner::Vu1GifOwner(Execute execute, size_t maxCommands, size_t maxBytes)
        : m_execute(std::move(execute)), m_maxCommands(maxCommands), m_maxBytes(maxBytes),
          m_producer(std::this_thread::get_id())
    {
        if (!m_execute || maxCommands == 0u || maxBytes == 0u)
            throw std::invalid_argument("VU1/VIF/GIF owner requires a handler and positive queue bounds");
        m_worker = std::thread([this] { run(); });
    }

    Vu1GifOwner::~Vu1GifOwner()
    {
        join();
        // A device failure must be surfaced by fence()/close(), never lost at
        // teardown. Destruction during an already propagated exception is safe.
        if (m_failure && !m_failureObserved && std::uncaught_exceptions() == 0)
            std::terminate();
    }

    void Vu1GifOwner::checkProducer() const
    {
        if (std::this_thread::get_id() != m_producer)
            throw std::logic_error("VU1/VIF/GIF FIFO has exactly one EE producer; nested device work stays inline");
    }

    void Vu1GifOwner::vifData(GuestStamp stamp, const uint8_t *bytes, size_t size)
    {
        checkProducer();
        if (size == 0u) return;
        if (!bytes || size > m_maxBytes)
            throw std::invalid_argument("VU1/VIF/GIF input is null or exceeds the bounded owned queue");
        Command command;
        command.kind = Kind::VifData;
        command.stamp = stamp;
        command.bytes.assign(bytes, bytes + size);
        submit(std::move(command));
    }

    void Vu1GifOwner::vifResume(GuestStamp stamp)
    {
        Command command;
        command.kind = Kind::VifResume;
        command.stamp = stamp;
        submit(std::move(command));
    }

    void Vu1GifOwner::program(GuestStamp stamp, ProgramStart start)
    {
        Command command;
        command.kind = Kind::Program;
        command.stamp = stamp;
        command.program = start;
        submit(std::move(command));
    }

    void Vu1GifOwner::gifData(GuestStamp stamp, uint8_t path, const uint8_t *bytes, size_t size, bool directHl)
    {
        checkProducer();
        if (path < 1u || path > 3u || (directHl && path != 2u) ||
            !bytes || size == 0u || (size & 15u) != 0u || size > m_maxBytes)
            throw std::invalid_argument("VU1/VIF/GIF external packet has invalid path, mode, or owned size");
        Command command;
        command.kind = Kind::GifData;
        command.stamp = stamp;
        command.gifPath = path;
        command.directHl = directHl;
        command.bytes.assign(bytes, bytes + size);
        submit(std::move(command));
    }

    void Vu1GifOwner::gifDrain(GuestStamp stamp)
    {
        Command command;
        command.kind = Kind::GifDrain;
        command.stamp = stamp;
        submit(std::move(command));
    }

    uint64_t Vu1GifOwner::submit(Command command)
    {
        checkProducer();
        if (command.bytes.size() > m_maxBytes)
            throw std::length_error("VU1/VIF/GIF command exceeds owned queue capacity");
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_closing)
            throw std::logic_error("VU1/VIF/GIF submit after shutdown");
        if (command.stamp.eeCycle < m_lastEeCycle || m_submitted == std::numeric_limits<uint64_t>::max())
            throw std::logic_error("VU1/VIF/GIF guest order regressed or FIFO sequence overflowed");
        // Capacity includes the command executing on the worker. Backpressure
        // is only a host wait, just like fence; it never invents guest cycles.
        m_changed.wait(lock, [&] {
            return m_failure || (m_outstandingCommands < m_maxCommands &&
                command.bytes.size() <= m_maxBytes - m_outstandingBytes);
        });
        if (m_failure) rethrowFailure();
        command.sequence = m_submitted + 1u;
        const size_t bytes = command.bytes.size();
        const uint64_t cycle = command.stamp.eeCycle;
        m_queue.push_back(std::move(command));
        ++m_submitted;
        m_lastEeCycle = cycle;
        m_outstandingBytes += bytes;
        ++m_outstandingCommands;
        const uint64_t sequence = m_submitted;
        lock.unlock();
        m_changed.notify_all();
        return sequence;
    }

    void Vu1GifOwner::rethrowFailure()
    {
        m_failureObserved = true; // Called under m_mutex; the original type survives.
        std::rethrow_exception(m_failure);
    }

    void Vu1GifOwner::fence(Boundary boundary)
    {
        checkProducer();
        (void)boundary; // Names the required call-site contract, never a timing rule.
        std::unique_lock<std::mutex> lock(m_mutex);
        const uint64_t through = m_submitted;
        m_changed.wait(lock, [&] { return m_failure || m_completed == through; });
        if (m_failure) rethrowFailure();
    }

    void Vu1GifOwner::fenceThrough(uint64_t sequence)
    {
        checkProducer();
        std::unique_lock<std::mutex> lock(m_mutex);
        if (sequence > m_submitted) throw std::logic_error("VU1/GIF fence exceeds submitted FIFO prefix");
        m_changed.wait(lock, [&] { return m_failure || m_completed >= sequence; });
        if (m_failure) rethrowFailure();
    }

    void Vu1GifOwner::close()
    {
        checkProducer();
        // Join even if a strict device error is about to be rethrown.
        join();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_failure) rethrowFailure();
    }

    void Vu1GifOwner::join() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_closing = true;
        }
        m_changed.notify_all();
        if (m_worker.joinable()) m_worker.join();
    }

    void Vu1GifOwner::run() noexcept
    {
        s_owner = this;
        for (;;)
        {
            Command command;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_changed.wait(lock, [&] { return m_closing || !m_queue.empty(); });
                if (m_queue.empty()) break;
                command = std::move(m_queue.front());
                m_queue.pop_front();
            }
            s_command = &command;
            const auto completedSequence = command.sequence;
            const auto completedBytes = command.bytes.size();
            try
            {
                m_execute(command);
            }
            catch (...)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_failure = std::current_exception(); // First failing FIFO command.
                m_queue.clear(); // No later command may run after a strict failure.
                m_changed.notify_all();
                break;
            }
            s_command = nullptr;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_completed = completedSequence;
                --m_outstandingCommands;
                m_outstandingBytes -= completedBytes;
            }
            m_changed.notify_all();
        }
        s_command = nullptr;
        s_owner = nullptr;
    }

    bool Vu1GifOwner::isWorkerThread() const noexcept
    {
        return s_owner == this;
    }

    const Vu1GifOwner::GuestStamp &Vu1GifOwner::currentStamp() const
    {
        if (!isWorkerThread() || !s_command)
            throw std::logic_error("VU1/VIF/GIF guest stamp requested outside owned worker execution");
        return s_command->stamp;
    }

}
