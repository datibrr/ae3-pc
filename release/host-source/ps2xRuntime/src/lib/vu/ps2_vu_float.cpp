// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-FileCopyrightText: 2026 yaps2 Dev Team
// SPDX-License-Identifier: GPL-3.0-or-later
// VU MIN/MAX and RNG rules adapted from ARMSX2/ARMSX2
// 2d73c39f03e8ab515c36f4a9b0f91f0db79ca0e7, pcsx2/VUops.cpp.
// Conversion bit rules: Sony VU User's Manual v6 pp.27,77-84.
// RNEXT advances R even with Ft=VF0/dest0, per the unconditional R=next(R)
// operation on manual p.187; the donor's Ft0 early return is not retained.
#include "ps2_runtime.h"
#include <bit>
#include <cstdint>
#include <cstring>
#include <stdexcept>

uint32_t Ps2VuFloatMinMax(uint32_t a, uint32_t b, bool minimum)
{
    const bool oppositeSigns = ((a ^ b) & 0x80000000u) != 0u;
    const bool less = oppositeSigns ? (a & 0x80000000u) != 0u
        : (a & 0x80000000u) ? a > b : a < b;
    return minimum ? (less ? a : b) : (less ? b : a);
}

namespace
{
void requireVuFraction(uint32_t shift)
{
    if (shift != 0u && shift != 4u && shift != 12u && shift != 15u)
        throw std::runtime_error("unsupported VU conversion fraction");
}
}

uint32_t Ps2VuItof(uint32_t word, uint32_t shift)
{
    requireVuFraction(shift);
    const uint32_t sign = word & 0x80000000u;
    const uint32_t magnitude = sign ? 0u - word : word;
    if (magnitude == 0u)
        return 0u;
    const uint32_t highest = 31u - static_cast<uint32_t>(std::countl_zero(magnitude));
    const uint32_t significand = highest > 23u ? magnitude >> (highest - 23u) : magnitude << (23u - highest);
    return sign | ((highest + 127u - shift) << 23) | (significand & 0x007FFFFFu);
}

uint32_t Ps2VuFtoi(uint32_t word, uint32_t shift)
{
    requireVuFraction(shift);
    const int exponent = static_cast<int>((word >> 23) & 0xFFu) - 127 + static_cast<int>(shift);
    if (exponent < 0)
        return 0u;
    const bool negative = (word & 0x80000000u) != 0u;
    if (exponent >= 31)
        return negative ? 0x80000000u : 0x7FFFFFFFu;
    const uint32_t significand = 0x00800000u | (word & 0x007FFFFFu);
    const uint32_t magnitude = exponent > 23 ? significand << (exponent - 23) : significand >> (23 - exponent);
    return negative ? 0u - magnitude : magnitude;
}

uint32_t Ps2VuRandomInit(uint32_t source)
{
    return 0x3F800000u | (source & 0x007FFFFFu);
}

uint32_t Ps2VuRandomNext(uint32_t r)
{
    const uint32_t feedback = ((r >> 4) ^ (r >> 22)) & 1u;
    return Ps2VuRandomInit((r << 1) | feedback);
}

uint32_t Ps2VuRandomXor(uint32_t r, uint32_t source)
{
    return Ps2VuRandomInit(r ^ source);
}

namespace
{
void vuReadWords(const R5900Context* ctx, uint32_t index, uint32_t (&words)[4])
{
    if (index == 0u)
    {
        words[0] = words[1] = words[2] = 0u;
        words[3] = 0x3F800000u;
    }
    else
        std::memcpy(words, &ctx->vu0_vf[index], sizeof(words));
}

void vuWriteWords(R5900Context* ctx, uint32_t index, uint32_t mask, const uint32_t (&words)[4])
{
    if (index == 0u)
        return;
    uint32_t previous[4];
    std::memcpy(previous, &ctx->vu0_vf[index], sizeof(previous));
    for (unsigned lane = 0; lane < 4; ++lane)
        if (mask & (8u >> lane))
            previous[lane] = words[lane];
    std::memcpy(&ctx->vu0_vf[index], previous, sizeof(previous));
}

void vuWriteRandom(R5900Context* ctx, uint32_t word)
{
    const uint32_t replicated[4] = {word, word, word, word};
    std::memcpy(&ctx->vu0_r, replicated, sizeof(replicated));
}
}

// Macro-only decode adapter. The six pure word functions above are shared
// with UnitVU0's micro implementation. No flags, PC, ACC or host FP changes.
void Ps2Vu0FloatOp(R5900Context* ctx, uint32_t instruction)
{
    if ((instruction & 0xFE000000u) != 0x4A000000u)
        throw std::runtime_error("Ps2Vu0FloatOp: unsupported COP2 format");
    const uint32_t function = instruction & 63u;
    const uint32_t special2 = instruction & 0x7FFu;
    const uint32_t fs = (instruction >> 11) & 31u;
    const uint32_t ft = (instruction >> 16) & 31u;
    const uint32_t fd = (instruction >> 6) & 31u;
    const uint32_t mask = (instruction >> 21) & 15u;
    uint32_t a[4], b[4], result[4];
    vuReadWords(ctx, fs, a);
    vuReadWords(ctx, ft, b);

    if ((function >= 0x10u && function <= 0x17u) || function == 0x1Du ||
        function == 0x1Fu || function == 0x2Bu || function == 0x2Fu)
    {
        const bool minimum = (function >= 0x14u && function <= 0x17u) || function == 0x1Fu || function == 0x2Fu;
        uint32_t immediate;
        std::memcpy(&immediate, &ctx->vu0_i, sizeof(immediate));
        for (unsigned lane = 0; lane < 4; ++lane)
        {
            const uint32_t rhs = function <= 0x17u ? b[function & 3u]
                : (function == 0x1Du || function == 0x1Fu) ? immediate : b[lane];
            result[lane] = Ps2VuFloatMinMax(a[lane], rhs, minimum);
        }
        vuWriteWords(ctx, fd, mask, result);
        return;
    }
    if ((special2 >= 0x13Cu && special2 <= 0x13Fu) || (special2 >= 0x17Cu && special2 <= 0x17Fu))
    {
        constexpr uint32_t shifts[4] = {0u,4u,12u,15u};
        const uint32_t shift = shifts[special2 & 3u];
        for (unsigned lane = 0; lane < 4; ++lane)
            result[lane] = special2 < 0x17Cu ? Ps2VuItof(a[lane], shift) : Ps2VuFtoi(a[lane], shift);
        vuWriteWords(ctx, ft, mask, result);
        return;
    }
    if (special2 >= 0x43Cu && special2 <= 0x43Fu)
    {
        uint32_t random;
        std::memcpy(&random, &ctx->vu0_r, sizeof(random));
        const uint32_t operation = special2 & 3u;
        if (operation >= 2u)
        {
            const uint32_t source = a[(instruction >> 21) & 3u];
            vuWriteRandom(ctx, operation == 2u ? Ps2VuRandomInit(source) : Ps2VuRandomXor(random, source));
            return;
        }
        if (operation == 0u)
        {
            random = Ps2VuRandomNext(random);
            vuWriteRandom(ctx, random);
        }
        else
            random = Ps2VuRandomInit(random);
        for (unsigned lane = 0; lane < 4; ++lane)
            result[lane] = random;
        vuWriteWords(ctx, ft, mask, result);
        return;
    }
    throw std::runtime_error("Ps2Vu0FloatOp: unsupported VU consumer");
}
