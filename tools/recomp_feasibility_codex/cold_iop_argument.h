// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <string_view>

namespace ae3::research
{
    inline constexpr std::string_view kColdIopProfile = "sces-53642-disc-fileio-0212-heap";
    inline constexpr std::string_view kColdIopModule = "host:ioprp_table_index_10.elf";
    inline constexpr std::string_view kColdIopCdvdProfile = "sces-53642-disc-fileio-0212-cdvd-0226";
    inline constexpr std::string_view kColdIopCdvdModule = "host:ioprp_table_index_12.elf";

    inline bool validColdIopModuleArgument(std::string_view value) noexcept
    {
        return value == kColdIopModule;
    }
}
