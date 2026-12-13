#pragma once

#include "ps2_iop_host.h"
#include "ps2_research_pad_mailbox.h"
#include "guest_pad_plan.h"
#include "runtime/ps2_pad.h"
#include "../../../ps2xIOP/src/emulator/core/iop_sio2.h"

#include <array>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <cstdint>
#include <mutex>

// Private host profile: one keyboard/gamepad-0 pad on port 0, slot 0;
// port 1 is absent. Raylib queries run only on the window owner thread.
class PS2Sio2HostAdapter final : public PS2IopHostAdapter,
                               public ps2x::iop::detail::IopSio2PadHost
{
public:
    PS2Sio2HostAdapter(PS2Runtime &runtime, PSPadBackend &pad,
                       const std::atomic<uint64_t> &guestVsyncTick)
        : PS2IopHostAdapter(runtime), m_pad(pad), m_guestVsyncTick(guestVsyncTick)
    {
    }

    // Private research input only: up to 16 sorted, non-overlapping windows
    // in PAL guest ticks: start:hold[:hex-mask][,...], with exclusive ends.
    // A missing mask retains Cross; explicit masks may use a 0x prefix.
    // A null specification preserves normal host input. Parse before GameThread.
    void configureResearchCrossWindow(const char *specification, bool pal50)
    {
        std::lock_guard<std::mutex> lock(m_sampleMutex);
        m_crossWindowEnabled = false;
        m_crossWindowCount = 0u;
        m_controlledButtonMask = 0u;
        m_maskedPulseLogging = false;
        m_crossWindowPhase = -1;
        if (!specification)
            return;

        const char *end = specification + std::strlen(specification);
        const char *cursor = specification;
        std::array<CrossWindow, kMaxCrossWindows> windows{};
        size_t count = 0u;
        uint16_t controlledMask = 0u;
        bool maskedLogging = false;
        do
        {
            if (count == windows.size())
                throw std::runtime_error("PS2X_RESEARCH_CROSS_WINDOW supports at most 16 pulses");
            uint64_t start = 0u, hold = 0u;
            const auto first = std::from_chars(cursor, end, start, 10);
            if (first.ec != std::errc{} || first.ptr == end || *first.ptr != ':')
                throw std::runtime_error("PS2X_RESEARCH_CROSS_WINDOW requires start:hold[,start:hold...] decimal PAL ticks");
            const auto second = std::from_chars(first.ptr + 1, end, hold, 10);
            if (second.ec != std::errc{} || (second.ptr != end && *second.ptr != ',' && *second.ptr != ':') ||
                start == 0u || hold == 0u || start > std::numeric_limits<uint64_t>::max() - hold)
                throw std::runtime_error("PS2X_RESEARCH_CROSS_WINDOW has invalid, zero or overflowing start:hold ticks");
            if (count != 0u && start < windows[count - 1u].end)
                throw std::runtime_error("PS2X_RESEARCH_CROSS_WINDOW pulses must be sorted and non-overlapping");
            cursor = second.ptr;
            uint32_t mask = kCrossButtonMask;
            if (cursor != end && *cursor == ':')
            {
                ++cursor;
                if (end - cursor >= 2 && cursor[0] == '0' && (cursor[1] == 'x' || cursor[1] == 'X'))
                    cursor += 2;
                const auto third = std::from_chars(cursor, end, mask, 16);
                if (third.ec != std::errc{} || mask == 0u || mask > 0xFFFFu ||
                    (third.ptr != end && *third.ptr != ','))
                    throw std::runtime_error("PS2X_RESEARCH_CROSS_WINDOW requires a positive 16-bit hexadecimal button mask");
                cursor = third.ptr;
                maskedLogging = true;
            }
            const auto buttons = static_cast<uint16_t>(mask);
            windows[count++] = CrossWindow{start, start + hold, buttons};
            controlledMask |= buttons;
            if (cursor != end)
            {
                ++cursor;
                if (cursor == end)
                    throw std::runtime_error("PS2X_RESEARCH_CROSS_WINDOW has a trailing separator");
            }
        } while (cursor != end);
        if (!pal50)
            throw std::runtime_error("PS2X_RESEARCH_CROSS_WINDOW requires the PAL50 guest profile");

        m_crossWindows = windows;
        m_crossWindowCount = count;
        m_controlledButtonMask = controlledMask;
        m_maskedPulseLogging = maskedLogging;
        m_crossWindowEnabled = true;
        for (size_t index = 0u; index < count; ++index)
        {
            if (maskedLogging)
                std::fprintf(stderr, "[research-pad-cross] configured start=%llu end=%llu (exclusive) PAL50 mask=0x%04x\n",
                             static_cast<unsigned long long>(windows[index].start),
                             static_cast<unsigned long long>(windows[index].end),
                             static_cast<unsigned>(windows[index].buttons));
            else
                std::fprintf(stderr, "[research-pad-cross] configured start=%llu end=%llu (exclusive) PAL50\n",
                             static_cast<unsigned long long>(windows[index].start),
                             static_cast<unsigned long long>(windows[index].end));
        }
    }

    // Configure only before GameThread; hostRoot is the existing private mount.
    void configureResearchPadMailbox(const char *flag, const std::filesystem::path &hostRoot, bool pal50)
    {
        std::lock_guard<std::mutex> lock(m_sampleMutex);
        m_padMailbox.configure(flag, hostRoot, pal50);
    }

    // Load one immutable tape before GameThread. Only the explicit private
    // handoff can change the port-0 input source after the final tape row.
    void configureResearchGuestPadPlan(const char *flag, const std::filesystem::path &hostRoot, bool pal50)
    {
        std::lock_guard<std::mutex> lock(m_sampleMutex);
        m_guestPadPlan = ae3::research::GuestPadPlan{};
        m_guestPadSamples.clear();
        m_recordLivePad = false;
        m_livePadSamples.clear();
        m_livePadTruncated = false;
        const char *capture = std::getenv("PS2X_RESEARCH_PAD_CAPTURE_LIVE");
        if (capture && std::strcmp(capture, "1") == 0)
        {
            try
            {
                if (!pal50 || hostRoot.empty() || !hostRoot.is_absolute())
                    throw std::runtime_error("PAL50 and an absolute private hostRoot are required");
                m_livePadSamples.reserve(kMaximumGuestPadSamples);
                m_recordLivePad = true;
            }
            catch (const std::exception &error)
            {
                std::fprintf(stderr, "[research-pad-live] capture unavailable: %s\n", error.what());
            }
        }
        m_firstMailboxTick = 0u;
        const char *handoff = std::getenv("PS2X_RESEARCH_PAD_MAILBOX_AFTER_PLAN_TICK");
        if (!flag || std::strcmp(flag, "1") != 0)
        {
            if (handoff)
                throw std::runtime_error("Research pad handoff requires a sealed pad plan");
            return;
        }
        if (!pal50 || hostRoot.empty() || !hostRoot.is_absolute())
            throw std::runtime_error("PS2X_RESEARCH_PAD_PLAN requires PAL50 and an absolute private hostRoot");
        if (m_crossWindowEnabled || (m_padMailbox.enabled() && !handoff))
            throw std::runtime_error("PS2X_RESEARCH_PAD_PLAN cannot share input with mailbox or cross windows");
        if (handoff && !m_padMailbox.enabled())
            throw std::runtime_error("Research pad handoff requires the mailbox");
        const auto path = hostRoot / "research_pad_plan.txt";
        std::error_code error;
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error)) || error)
            throw std::runtime_error("Research pad plan must be a regular non-symlink file");
        std::ifstream input(path, std::ios::binary);
        std::string text(ae3::research::GuestPadPlan::maximumBytes + 1u, '\0');
        if (!input)
            throw std::runtime_error("Cannot open research pad plan");
        input.read(text.data(), static_cast<std::streamsize>(text.size()));
        if (input.bad())
            throw std::runtime_error("Cannot read research pad plan");
        text.resize(static_cast<size_t>(input.gcount()));
        m_guestPadPlan = ae3::research::GuestPadPlan::parse(text);
        if (handoff)
        {
            const char *end = handoff + std::strlen(handoff);
            uint64_t firstTick = 0u;
            const auto parsed = std::from_chars(handoff, end, firstTick, 10);
            if (parsed.ec != std::errc{} || parsed.ptr != end ||
                firstTick <= m_guestPadPlan.rows().back().tick)
                throw std::runtime_error("Research pad handoff tick must follow the final pad plan row");
            m_firstMailboxTick = firstTick;
            std::fprintf(stderr, "[research-pad-handoff] configured first_mailbox_tick=%llu\n",
                         static_cast<unsigned long long>(firstTick));
        }
        m_guestPadSamples.reserve(kMaximumGuestPadSamples);
        std::fprintf(stderr, "[research-pad-plan] configured rows=%zu final_neutral_tick=%llu\n",
            m_guestPadPlan.rows().size(), static_cast<unsigned long long>(m_guestPadPlan.rows().back().tick));
    }

    // Called only after the guest executor has joined. No file I/O while
    // sampling input: preserve the ordered samples actually consumed by SIO2.
    void exportResearchGuestPadSamples(const std::filesystem::path &hostRoot) const
    {
        std::lock_guard<std::mutex> lock(m_sampleMutex);
        if (m_guestPadPlan.enabled())
        {
            writeResearchPadSamples(hostRoot / "research_pad_samples.csv", m_guestPadSamples);
            std::fprintf(stderr, "[research-pad-plan] exported consumed_samples=%zu\n", m_guestPadSamples.size());
        }
        if (m_recordLivePad)
        {
            try
            {
                writeResearchPadSamples(hostRoot / "research_live_pad_samples.csv", m_livePadSamples);
                std::fprintf(stderr, "[research-pad-live] exported consumed_samples=%zu truncated=%u\n",
                             m_livePadSamples.size(), static_cast<unsigned>(m_livePadTruncated));
            }
            catch (const std::exception &error)
            {
                std::fprintf(stderr, "[research-pad-live] export failed: %s\n", error.what());
            }
        }
    }

    void publishHostInput(bool acceptLiveInput = true)
    {
        std::array<uint8_t, 32> data{};
        ps2x::iop::detail::IopSio2PadSample sample{};
        const bool valid = !acceptLiveInput || m_pad.readState(0, 0, data.data(), data.size());
        if (!acceptLiveInput)
        {
            // Release all host input without disconnecting the guest pad.
            sample.connected = true;
            sample.buttons = 0xffffu;
            sample.axes.fill(128u);
        }
        else if (valid)
        {
            // Only host button/axis values cross this boundary. SDK record
            // markers are not SIO2 command responses or device mode state.
            sample.connected = true;
            sample.buttons = static_cast<uint16_t>(data[2] | (data[3] << 8u));
            for (size_t index = 0; index < sample.axes.size(); ++index)
                sample.axes[index] = data[4u + index];

            // This host profile has digital buttons, not pressure hardware.
            // Bus order: Right Left Up Down Triangle Circle Cross Square
            // L1 R1 L2 R2. Pressures derive from actual sampled button bits.
            for (size_t index = 0; index < sample.pressures.size(); ++index)
                sample.pressures[index] = (sample.buttons & kPressureMasks[index]) == 0u ? 255u : 0u;
        }

        std::lock_guard<std::mutex> lock(m_sampleMutex);
        m_sample = sample;
        m_sampleValid = valid;
    }

    bool sampleSio2Pad(uint32_t port, ps2x::iop::detail::IopSio2PadSample &sample) const override
    {
        std::lock_guard<std::mutex> lock(m_sampleMutex);
        const bool handoffPort = port == 0u && m_firstMailboxTick != 0u;
        const uint64_t handoffTick = handoffPort ? m_guestVsyncTick.load(std::memory_order_acquire) : 0u;
        const bool afterHandoff = handoffPort && handoffTick >= m_firstMailboxTick;
        if (m_guestPadPlan.enabled() && !afterHandoff)
        {
            if (port > 1u)
                return false;
            const uint64_t tick = handoffPort ? handoffTick : m_guestVsyncTick.load(std::memory_order_acquire);
            sample = ps2x::iop::detail::IopSio2PadSample{};
            if (port == 0u)
            {
                const auto &state = m_guestPadPlan.at(tick);
                sample.connected = true;
                sample.buttons = static_cast<uint16_t>(~state.buttons);
                sample.axes = state.axes;
                for (size_t index = 0; index < kPressureMasks.size(); ++index)
                    sample.pressures[index] = (state.buttons & kPressureMasks[index]) != 0u ? 255u : 0u;
            }
            if (m_guestPadSamples.size() == kMaximumGuestPadSamples)
                throw std::runtime_error("Research pad sample limit exceeded; measurement is incomplete");
            m_guestPadSamples.push_back(GuestPadSample{tick, port, sample});
            return true;
        }
        if (port == 0u && m_padMailbox.enabled())
            m_padMailbox.poll(afterHandoff ? handoffTick : m_guestVsyncTick.load(std::memory_order_acquire),
                              afterHandoff);
        if (!m_sampleValid || port > 1u)
            return false;
        sample = port == 0u ? m_sample : ps2x::iop::detail::IopSio2PadSample{};
        if (afterHandoff && !m_padMailbox.controlsButtons())
        {
            sample.buttons = 0xFFFFu;
            sample.axes = {128u, 128u, 128u, 128u};
            sample.pressures.fill(0u);
        }
        if (port == 0u && sample.connected && m_padMailbox.controlsButtons())
        {
            const uint16_t activeMask = m_padMailbox.activeMask();
            sample.buttons = static_cast<uint16_t>(~activeMask);
            if (m_padMailbox.controlsAxes())
                sample.axes = m_padMailbox.activeAxes();
            for (size_t index = 0u; index < kPressureMasks.size(); ++index)
                sample.pressures[index] = (activeMask & kPressureMasks[index]) != 0u ? 255u : 0u;
        }
        else if (port == 0u && sample.connected && m_crossWindowEnabled)
        {
            // This atomic is published by the guest scheduler at VBlankStart.
            // Sampling here avoids losing the window to host redraw cadence.
            const uint64_t tick = m_guestVsyncTick.load(std::memory_order_acquire);
            size_t index = 0u;
            while (index < m_crossWindowCount && tick >= m_crossWindows[index].end)
                ++index;
            const bool pressed = index < m_crossWindowCount && tick >= m_crossWindows[index].start;
            const uint16_t activeMask = pressed ? m_crossWindows[index].buttons : 0u;
            // Release every controlled bit first, including bits belonging to
            // another pulse; leave all other host buttons and axes unchanged.
            sample.buttons = static_cast<uint16_t>((sample.buttons | m_controlledButtonMask) & ~activeMask);
            for (size_t pressure = 0u; pressure < kPressureMasks.size(); ++pressure)
                if ((m_controlledButtonMask & kPressureMasks[pressure]) != 0u)
                    sample.pressures[pressure] = (activeMask & kPressureMasks[pressure]) != 0u ? 255u : 0u;

            const int phase = static_cast<int>(index * 2u + (pressed ? 1u : 0u));
            if (phase != m_crossWindowPhase)
            {
                m_crossWindowPhase = phase;
                const char *phaseName = phase == 0 ? "released-before" : (pressed ? "pressed" :
                    (index == m_crossWindowCount ? "released-after" : "released-between"));
                if (m_maskedPulseLogging)
                    std::fprintf(stderr, "[research-pad-cross] sample tick=%llu phase=%s mask=0x%04x\n",
                                 static_cast<unsigned long long>(tick), phaseName, static_cast<unsigned>(activeMask));
                else
                    std::fprintf(stderr, "[research-pad-cross] sample tick=%llu phase=%s\n",
                                 static_cast<unsigned long long>(tick), phaseName);
            }
        }
        if (m_recordLivePad)
        {
            if (m_livePadSamples.size() < kMaximumGuestPadSamples)
            {
                const uint64_t tick = handoffPort ? handoffTick : m_guestVsyncTick.load(std::memory_order_acquire);
                m_livePadSamples.push_back(GuestPadSample{tick, port, sample});
            }
            else
                m_livePadTruncated = true;
        }
        return true;
    }

private:
    static constexpr uint16_t kCrossButtonMask = 0x4000u;
    static constexpr std::array<uint16_t, 12> kPressureMasks{
        0x0020u, 0x0080u, 0x0010u, 0x0040u,
        0x1000u, 0x2000u, kCrossButtonMask, 0x8000u,
        0x0400u, 0x0800u, 0x0100u, 0x0200u};
    PSPadBackend &m_pad;
    const std::atomic<uint64_t> &m_guestVsyncTick;
    bool m_crossWindowEnabled = false;
    uint16_t m_controlledButtonMask = 0u;
    bool m_maskedPulseLogging = false;
    struct CrossWindow
    {
        uint64_t start = 0u, end = 0u;
        uint16_t buttons = kCrossButtonMask;
    };
    static constexpr size_t kMaxCrossWindows = 16u;
    std::array<CrossWindow, kMaxCrossWindows> m_crossWindows{};
    size_t m_crossWindowCount = 0u;
    mutable int m_crossWindowPhase = -1;
    mutable PS2ResearchPadMailbox m_padMailbox;
    static constexpr size_t kMaximumGuestPadSamples = 262144u;
    struct GuestPadSample
    {
        uint64_t tick;
        uint32_t port;
        ps2x::iop::detail::IopSio2PadSample sample;
    };
    static void writeResearchPadSamples(const std::filesystem::path &path,
                                        const std::vector<GuestPadSample> &samples)
    {
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        if ((error && error != std::errc::no_such_file_or_directory) ||
            (!error && status.type() != std::filesystem::file_type::not_found))
            throw std::runtime_error("Research pad sample export entry exists or is unreadable");
        std::ofstream output(path, std::ios::binary);
        if (!output)
            throw std::runtime_error("Cannot open research pad sample export");
        output << "ordinal,tick,port,connected,buttons_active_low,rx,ry,lx,ly";
        for (size_t index = 0; index < kPressureMasks.size(); ++index)
            output << ",pressure" << index;
        output << '\n';
        size_t ordinal = 0;
        for (const auto &record : samples)
        {
            output << ordinal++ << ',' << record.tick << ',' << record.port << ','
                   << static_cast<unsigned>(record.sample.connected) << ','
                   << record.sample.buttons;
            for (auto axis : record.sample.axes)
                output << ',' << static_cast<unsigned>(axis);
            for (auto pressure : record.sample.pressures)
                output << ',' << static_cast<unsigned>(pressure);
            output << '\n';
        }
        output.flush();
        if (!output)
            throw std::runtime_error("Cannot finish research pad sample export");
        output.close();
        if (!output)
            throw std::runtime_error("Cannot close research pad sample export");
    }

    bool m_recordLivePad = false;
    mutable bool m_livePadTruncated = false;
    mutable std::vector<GuestPadSample> m_livePadSamples;
    ae3::research::GuestPadPlan m_guestPadPlan;
    uint64_t m_firstMailboxTick = 0u;
    mutable std::vector<GuestPadSample> m_guestPadSamples;
    mutable std::mutex m_sampleMutex;
    ps2x::iop::detail::IopSio2PadSample m_sample{};
    bool m_sampleValid = false;
};
