// Optional B-only result. Existing shadow ABI and all live-state ownership stay unchanged.
#pragma once
#include "ae3_microvu_engine.h"

constexpr uint32_t kAe3MicroVuFinalV1 = 0x20261114u;

struct Ae3MicroVuBlockV1
{
    uint32_t packed = 0u;
    uint16_t writtenVi = 0u;
    uint8_t writtenAcc = 0u;
    uint8_t lastDelayedReg = 0u;
    uint32_t lastViPair[16]{};
    uint8_t lastViLatency[16]{};
    uint32_t lastDelayedPair = 0u;
    uint32_t lastDelayedPriorPair = 0u;
    uint8_t lastDelayedPriorLatency = 0u;
    uint8_t lastDelayedHadPriorLocal = 0u;
    uint8_t finalPairDelaysBranch = 0u;
    uint8_t hasI = 0u;
    uint32_t lastILiteral = 0u;
    uint32_t firstReserved = UINT32_MAX;
    uint32_t firstD = UINT32_MAX;
    uint32_t firstT = UINT32_MAX;
    uint32_t firstMultipleVi = UINT32_MAX;
    uint32_t firstEfu = UINT32_MAX;
};

// Called only while translating a block; the engine copies the result into
// stable, private storage before embedding its address in generated code.
using Ae3MicroVuDescribeV1 = uint32_t (*)(void*, const uint8_t*, uint32_t, uint32_t, Ae3MicroVuBlockV1*);

struct Ae3MicroVuFinalSummaryV1
{
    uint64_t pairs = 0u;
    uint64_t blocks = 0u;
    uint16_t writtenVi = 0u;
    uint8_t writtenAcc = 0u;
    uint8_t lastDelayedReg = 0u;
    uint8_t lastDelayedWrittenBefore = 0u;
    uint8_t lastDelayedPriorCommitted = 0u;
    uint8_t finalPairDelaysBranch = 0u;
    uint8_t hasI = 0u;
    uint32_t lastILiteral = 0u;
    uint32_t faultKind = UINT32_MAX; // same-pair order: reserved, D/T, multiple VI, EFU
};

struct Ae3MicroVuFinalResultV1
{
    Ae3MicroVuResult shadow{};
    Ae3MicroVuFinalSummaryV1 summary{};
    uint32_t version = kAe3MicroVuFinalV1;
    uint32_t status = 0u; // 0 compatibility refusal; 1 composed; 2 unsupported -> old B; 3 integrity failure
    uint32_t reason = 0u; // 1 descriptor unavailable; 2 descriptor limit; 3 band mismatch; 4 invalid descriptor
    uint64_t descriptorsBuilt = 0u;
};

using Ae3MicroVuRunFinalV1 = uint32_t (*)(const Ae3MicroVuState*, const uint8_t*, uint64_t,
    const uint8_t*, uint32_t, uint32_t, Ae3MicroVuDescribeV1, void*, Ae3MicroVuFinalResultV1*);
