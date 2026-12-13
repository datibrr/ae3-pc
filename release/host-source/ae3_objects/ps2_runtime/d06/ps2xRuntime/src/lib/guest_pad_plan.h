#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

namespace ae3::research
{
// A research input tape, loaded before the guest starts. Each row takes effect
// at its inclusive PAL VSync tick and remains active until the following row.
// All buttons and both sticks belong to the tape, including neutral periods.
// Wire axes are right X/Y, then left X/Y; button bits are active-high here.
class GuestPadPlan
{
public:
    struct State
    {
        uint64_t tick = 0;
        uint16_t buttons = 0;
        std::array<uint8_t, 4> axes{128, 128, 128, 128};

        bool neutral() const noexcept
        {
            return buttons == 0 && axes == std::array<uint8_t, 4>{128, 128, 128, 128};
        }
    };

    static constexpr size_t maximumBytes = 1024 * 1024;
    static constexpr size_t maximumRows = 16384;

    // Format: AE3_PAD_PLAN_V1 followed by rows "tick hhhh rx ry lx ly".
    // First row must be neutral at tick 0; last row must release all input.
    // Require a final newline so a partial/truncated input cannot be accepted.
    static GuestPadPlan parse(std::string_view text)
    {
        if (text.empty() || text.size() > maximumBytes || text.back() != '\n')
            throw std::invalid_argument("Pad plan is empty, too large or lacks its final newline");

        GuestPadPlan plan;
        size_t lineNumber = 0;
        while (!text.empty())
        {
            const size_t end = text.find('\n');
            auto line = text.substr(0, end);
            text.remove_prefix(end + 1);
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            if (lineNumber++ == 0)
            {
                if (line != "AE3_PAD_PLAN_V1")
                    throw std::invalid_argument("Unsupported pad plan header");
                continue;
            }
            if (line.empty() || plan.m_rows.size() == maximumRows)
                throw std::invalid_argument("Pad plan has an empty row or too many rows");

            const char *cursor = line.data();
            const char *limit = cursor + line.size();
            auto number = [&](uint64_t maximum, int base, bool last, size_t width = 0) {
                uint64_t value = 0;
                const char *start = cursor;
                const auto result = std::from_chars(cursor, limit, value, base);
                if (result.ec != std::errc{} || value > maximum ||
                    (width != 0 && static_cast<size_t>(result.ptr - start) != width) ||
                    (last ? result.ptr != limit : (result.ptr == limit || *result.ptr != ' ')))
                    throw std::invalid_argument("Invalid pad plan number or separator");
                cursor = result.ptr + (last ? 0 : 1);
                return value;
            };

            State row;
            row.tick = number(UINT64_MAX, 10, false);
            row.buttons = static_cast<uint16_t>(number(0xffff, 16, false, 4));
            for (size_t index = 0; index < row.axes.size(); ++index)
                row.axes[index] = static_cast<uint8_t>(number(255, 10, index == row.axes.size() - 1));
            if (!plan.m_rows.empty() && row.tick <= plan.m_rows.back().tick)
                throw std::invalid_argument("Pad plan ticks must be strictly increasing");
            plan.m_rows.push_back(row);
        }
        if (plan.m_rows.size() < 2 || plan.m_rows.front().tick != 0 ||
            !plan.m_rows.front().neutral() || !plan.m_rows.back().neutral())
            throw std::invalid_argument("Pad plan needs neutral tick 0 and a final neutral release");
        return plan;
    }

    bool enabled() const noexcept { return !m_rows.empty(); }
    const std::vector<State> &rows() const noexcept { return m_rows; }

    const State &at(uint64_t tick) const
    {
        if (!enabled())
            throw std::logic_error("Pad plan has not been configured");
        const auto next = std::upper_bound(m_rows.begin(), m_rows.end(), tick,
            [](uint64_t value, const State &row) { return value < row.tick; });
        return *(next - 1);
    }

private:
    std::vector<State> m_rows;
};
} // namespace ae3::research
