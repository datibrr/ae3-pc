// Private building block (CLAUDE1): the whole VU0 Form13 body (0x88/0xcd0) as one
// SSE2 kernel. Same binary64 arithmetic and rounding as Ps2VuFmacCalculateForm13;
// the caller keeps Ps2VuForm13Rounding active around the call, exactly as today.
#pragma once
#include <array>
#include <cstdint>

struct Form13SimdStep
{
    uint8_t left, right, broadcast, target; // target 0..3 = slot, 4 = ACC
    bool multiplyAdd;
};

struct Form13SimdIo
{
    std::array<uint32_t, 4> slots[4]{};        // A, B, Cn, D: in and out
    const uint32_t (*vf)[4] = nullptr;          // live VF file for every non-slot read
    uint8_t regs[4]{};                          // register numbers of the four slots
    std::array<uint32_t, 4> acc{};              // in and out
    uint8_t accOverflow = 0u;                   // lane bits x=8, y=4, z=2, w=1
    uint32_t mac = 0u, status = 0u;             // in and out
};

// Requires an active Ps2VuForm13Rounding scope. Changes no MXCSR bit itself.
void form13SimdBody(const std::array<Form13SimdStep, 11> &steps, Form13SimdIo &io) noexcept;
