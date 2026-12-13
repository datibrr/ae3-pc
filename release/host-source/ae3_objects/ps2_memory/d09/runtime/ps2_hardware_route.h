#pragma once

#include <cstdint>

class PS2Memory;

namespace ps2x::research
{
    // Strict routing policy; no guest-visible class or device semantics change.
    // Direct memory callers without an EE context report PC zero.
    void validateHardwareRoute(PS2Memory &memory, uint32_t address, uint32_t widthBits,
                               bool write, uint32_t pc = 0u);
}
