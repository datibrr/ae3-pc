#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

// Private PAL research input; contains no SDK, device-mode or guest-memory API.
class PS2ResearchPadMailbox
{
public:
    void configure(const char *flag, const std::filesystem::path &hostRoot, bool pal50,
                   std::FILE *output = stderr)
    {
        *this = PS2ResearchPadMailbox{};
        m_output = output;
        if (!flag || std::strcmp(flag, "1") != 0)
            return;
        if (!pal50 || hostRoot.empty() || !hostRoot.is_absolute())
            throw std::runtime_error("PS2X_RESEARCH_PAD_MAILBOX requires PAL50 and an absolute private hostRoot");
        m_path = hostRoot / "research_pad.txt";
        m_enabled = true;
    }

    void poll(uint64_t tick, bool requireFirstSequenceOne = false)
    {
        if (!m_enabled || (m_havePollTick && tick == m_lastPollTick))
            return;
        m_havePollTick = true;
        m_lastPollTick = tick;
        if (m_holding && tick >= m_endTick)
            release(tick, "expired");

        std::error_code error;
        const auto status = std::filesystem::symlink_status(m_path, error);
        if (error == std::errc::no_such_file_or_directory ||
            (!error && status.type() == std::filesystem::file_type::not_found))
            return;
        if (error || !std::filesystem::is_regular_file(status))
        {
            reject(tick, "request_not_regular_or_unreadable", {});
            return;
        }

        // One bounded binary read; never follow a request-supplied path.
        std::array<char, kMaximumBytes + 1u> bytes{};
        std::ifstream input(m_path, std::ios::binary);
        if (!input)
        {
            reject(tick, "request_open_failed", {});
            return;
        }
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        const auto count = static_cast<size_t>(input.gcount());
        const std::string_view text(bytes.data(), count);
        if (input.bad() || count > kMaximumBytes)
        {
            reject(tick, input.bad() ? "request_read_failed" : "request_too_large",
                   text.substr(0u, kLegacyMaximumBytes + 1u));
            return;
        }
        Request request{};
        if (!parse(text, request))
        {
            reject(tick, text.size() > kLegacyMaximumBytes && !request.extended
                       ? "request_too_large" : "invalid_seq_hold_mask",
                   text.size() > kLegacyMaximumBytes && !request.extended
                       ? text.substr(0u, kLegacyMaximumBytes + 1u) : text);
            return;
        }
        if (requireFirstSequenceOne && !m_controlled && request.seq != 1u)
        {
            reject(tick, "handoff_first_sequence_must_be_one", text);
            return;
        }
        if (m_controlled && request.seq < m_sequence)
        {
            reject(tick, "sequence_regressed", text);
            return;
        }
        if (m_controlled && request.seq == m_sequence)
            return; // In particular, do not extend an existing hold.
        if (request.hold > std::numeric_limits<uint64_t>::max() - tick)
        {
            reject(tick, "tick_end_overflow", text);
            return;
        }

        m_lastRejection.clear();
        if (m_holding)
            release(tick, request.hold == 0u ? "explicit" : "superseded");
        m_controlled = true;
        m_sequence = request.seq;
        m_endTick = tick + request.hold;
        m_mask = request.mask;
        m_holding = request.hold != 0u;
        m_controlsAxes = m_controlsAxes || request.extended;
        m_axes = request.axes;
        if (request.extended)
            std::fprintf(m_output,
                "[research-pad-mailbox] accepted seq=%llu tick=%llu end=%llu mask=0x%04x rx=%u ry=%u lx=%u ly=%u\n",
                static_cast<unsigned long long>(m_sequence),
                static_cast<unsigned long long>(tick),
                static_cast<unsigned long long>(m_endTick), static_cast<unsigned>(m_mask),
                static_cast<unsigned>(m_axes[0]), static_cast<unsigned>(m_axes[1]),
                static_cast<unsigned>(m_axes[2]), static_cast<unsigned>(m_axes[3]));
        else
            std::fprintf(m_output,
                "[research-pad-mailbox] accepted seq=%llu tick=%llu end=%llu mask=0x%04x\n",
                static_cast<unsigned long long>(m_sequence),
                static_cast<unsigned long long>(tick),
                static_cast<unsigned long long>(m_endTick), static_cast<unsigned>(m_mask));
        if (!m_holding)
            release(tick, "explicit"); // A release request itself is acknowledged.
        std::fflush(m_output);
    }

    bool enabled() const noexcept { return m_enabled; }
    bool controlsButtons() const noexcept { return m_controlled; }
    uint16_t activeMask() const noexcept { return m_mask; }
    // Like button ownership, axis ownership lasts until configure/reset after
    // its first extended request. Expiry/release must not expose held host axes.
    bool controlsAxes() const noexcept { return m_controlsAxes; }
    const std::array<uint8_t, 4> &activeAxes() const noexcept { return m_axes; }

private:
    static constexpr std::array<uint8_t, 4> kCenteredAxes{128u, 128u, 128u, 128u};
    struct Request
    {
        uint64_t seq = 0u;
        uint64_t hold = 0u;
        uint16_t mask = 0u;
        std::array<uint8_t, 4> axes = kCenteredAxes;
        bool extended = false;
    };
    static constexpr size_t kLegacyMaximumBytes = 30u;
    static constexpr size_t kMaximumBytes = 46u;

    static bool parse(std::string_view text, Request &request) noexcept
    {
        if (text.empty() || text.back() != '\n')
            return false;
        const char *cursor = text.data(), *end = cursor + text.size() - 1u;
        const auto sequence = std::from_chars(cursor, end, request.seq, 10);
        if (sequence.ec != std::errc{} || sequence.ptr == end || *sequence.ptr != ' ')
            return false;
        const auto hold = std::from_chars(sequence.ptr + 1u, end, request.hold, 10);
        if (hold.ec != std::errc{} || hold.ptr == end || *hold.ptr != ' ')
            return false;
        cursor = hold.ptr + 1u;
        if (end - cursor < 4)
            return false;
        uint32_t mask = 0u;
        const char *maskEnd = cursor + 4;
        const auto buttons = std::from_chars(cursor, maskEnd, mask, 16);
        if (buttons.ec != std::errc{} || buttons.ptr != maskEnd || mask > 0xffffu)
            return false;
        request.mask = static_cast<uint16_t>(mask);
        if (maskEnd == end)
        {
            // Preserve the complete original three-field protocol, including
            // its byte bound, release rule and physical-axis passthrough.
            return text.size() <= kLegacyMaximumBytes &&
                (mask == 0u ? request.hold == 0u : request.hold >= 1u && request.hold <= 120u);
        }
        request.extended = true;
        cursor = maskEnd;
        for (size_t index = 0u; index < request.axes.size(); ++index)
        {
            if (cursor == end || *cursor != ' ')
                return false;
            uint32_t axis = 0u;
            const auto value = std::from_chars(cursor + 1u, end, axis, 10);
            if (value.ec != std::errc{} || axis > 255u)
                return false;
            request.axes[index] = static_cast<uint8_t>(axis);
            cursor = value.ptr;
        }
        if (cursor != end)
            return false;
        // A zero hold is an explicit fully centered release. Positive holds
        // may contain axes alone, buttons plus axes, or a centered neutral pad.
        return request.hold == 0u
            ? request.mask == 0u && request.axes == kCenteredAxes
            : request.hold <= 120u;
    }

    void release(uint64_t tick, const char *reason)
    {
        m_mask = 0u;
        m_holding = false;
        m_axes = kCenteredAxes;
        std::fprintf(m_output,
            "[research-pad-mailbox] released seq=%llu tick=%llu end=%llu mask=0x0000 reason=%s\n",
            static_cast<unsigned long long>(m_sequence),
            static_cast<unsigned long long>(tick),
            static_cast<unsigned long long>(m_endTick), reason);
    }

    void reject(uint64_t tick, const char *reason, std::string_view bytes)
    {
        std::string signature(reason);
        signature.append(bytes);
        if (signature == m_lastRejection)
            return;
        m_lastRejection = std::move(signature);
        std::fprintf(m_output, "[research-pad-mailbox] rejected tick=%llu reason=%s\n",
                     static_cast<unsigned long long>(tick), reason);
        std::fflush(m_output);
    }

    bool m_enabled = false;
    bool m_controlled = false;
    bool m_holding = false;
    bool m_controlsAxes = false;
    bool m_havePollTick = false;
    uint64_t m_lastPollTick = 0u;
    uint64_t m_sequence = 0u;
    uint64_t m_endTick = 0u;
    uint16_t m_mask = 0u;
    std::array<uint8_t, 4> m_axes = kCenteredAxes;
    std::filesystem::path m_path;
    std::string m_lastRejection;
    std::FILE *m_output = stderr;
};

