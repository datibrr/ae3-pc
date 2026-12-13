#pragma once

#include "runtime/ps2_memory.h"

namespace ps2x::sif
{
    inline constexpr uint32_t kSmflagAddress = 0x1000F230u;

    // The existing per-memory EE register owns SMFLAG. Guest execution and IOP
    // device delivery are serialized by the Runtime; there is no second map.
    inline uint32_t readSmflag(const PS2Memory &memory)
    {
        const auto value = memory.m_ioRegisters.find(kSmflagAddress);
        return value == memory.m_ioRegisters.end() ? 0u : value->second;
    }

    inline uint32_t setIopSmflag(PS2Memory &memory, uint32_t mask)
    {
        return memory.m_ioRegisters[kSmflagAddress] |= mask;
    }

    inline uint32_t clearEeSmflag(PS2Memory &memory, uint32_t mask)
    {
        return memory.m_ioRegisters[kSmflagAddress] &= ~mask;
    }

    inline void resetSmflag(PS2Memory &memory)
    {
        memory.m_ioRegisters.erase(kSmflagAddress);
    }
}
