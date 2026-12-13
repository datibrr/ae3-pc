#pragma once
#pragma push_macro("EXCEPTION_BREAKPOINT")
#undef EXCEPTION_BREAKPOINT
#include "ps2_runtime.h"
#pragma pop_macro("EXCEPTION_BREAKPOINT")
#include <cerrno>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "ps2_vu1_host_fp.h"

namespace ps2x::research::vu0::hotblocks
{
    inline void prepareCounters();
    inline bool enabled()
    {
        static const bool value = [] {
            const uint32_t mxcsr = _mm_getcsr();
            const DWORD lastError = GetLastError();
            const int savedErrno = errno;
            vu1::hostfp::Preserve fp;
            const char *setting = std::getenv("PS2X_RESEARCH_VU0_HOT_BLOCKS_1");
            const bool valid = !setting || std::strcmp(setting, "0") == 0 || std::strcmp(setting, "1") == 0;
            const bool selected = setting && std::strcmp(setting, "1") == 0;
            if (selected) prepareCounters();
            // Guard only this once-resolved flag, never replace the original run() FP scope.
            if (!fp.restore()) std::terminate();
            _mm_setcsr(mxcsr); errno = savedErrno; SetLastError(lastError);
            if (!valid) throw std::runtime_error("PS2X_RESEARCH_VU0_HOT_BLOCKS_1 must be 0 or 1");
            return selected;
        }();
        return value;
    }

    struct Counts
    {
        uint64_t admitted[3]{}, endDelay[3]{};
        ~Counts()
        {
            std::fprintf(stderr, "[vu0-hot-blocks] admitted=%llu,%llu,%llu end_delay_issued=%llu,%llu,%llu\n",
                static_cast<unsigned long long>(admitted[0]), static_cast<unsigned long long>(admitted[1]),
                static_cast<unsigned long long>(admitted[2]), static_cast<unsigned long long>(endDelay[0]),
                static_cast<unsigned long long>(endDelay[1]), static_cast<unsigned long long>(endDelay[2]));
        }
    };
    inline Counts &counts() { static Counts value; return value; }
    inline void prepareCounters() { (void)counts(); }
    inline void entered(unsigned program) { ++counts().admitted[program]; }
    inline void endDelayIssued(unsigned program) { ++counts().endDelay[program]; }

    // Separate default-off switch for the 04b0 straight body. Resolved once, like enabled().
    inline bool straight04b0()
    {
        static const bool value = [] {
            const uint32_t mxcsr = _mm_getcsr();
            const DWORD lastError = GetLastError();
            const int savedErrno = errno;
            vu1::hostfp::Preserve fp;
            const char *setting = std::getenv("PS2X_RESEARCH_VU0_HOT04B0_STRAIGHT_1");
            const bool valid = !setting || std::strcmp(setting, "0") == 0 || std::strcmp(setting, "1") == 0;
            const bool selected = setting && std::strcmp(setting, "1") == 0;
            if (!fp.restore()) std::terminate();
            _mm_setcsr(mxcsr); errno = savedErrno; SetLastError(lastError);
            if (!valid) throw std::runtime_error("PS2X_RESEARCH_VU0_HOT04B0_STRAIGHT_1 must be 0 or 1");
            return selected;
        }();
        return value;
    }

    inline bool scheduled00f0()
    {
        static const bool value = [] {
            const uint32_t mxcsr = _mm_getcsr();
            const DWORD lastError = GetLastError();
            const int savedErrno = errno;
            vu1::hostfp::Preserve fp;
            const char *setting = std::getenv("PS2X_RESEARCH_VU0_HOT00F0_SCHEDULED_1");
            const bool valid = !setting || std::strcmp(setting, "0") == 0 || std::strcmp(setting, "1") == 0;
            const bool selected = setting && std::strcmp(setting, "1") == 0;
            if (!fp.restore()) std::terminate();
            _mm_setcsr(mxcsr); errno = savedErrno; SetLastError(lastError);
            if (!valid) throw std::runtime_error("PS2X_RESEARCH_VU0_HOT00F0_SCHEDULED_1 must be 0 or 1");
            return selected;
        }();
        return value;
    }
}
