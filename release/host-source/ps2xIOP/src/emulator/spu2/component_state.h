#pragma once
#include "common/Pcsx2Defs.h"
#include <array>
// Exact clock/counter field types from pinned R3000A.h/IopCounters.h, not a VM.
struct ComponentClock { u64 cycle = 0; };
struct ComponentCounter { u64 startCycle = 0; s32 deltaCycles = 0; };
struct ComponentDma { u32 madr = 0, bcr = 0, chcr = 0, tadr = 0; };
extern ComponentClock psxRegs;
extern ComponentCounter psxCounters[8];
extern s32 psxNextDeltaCounter;
extern u64 psxNextStartCounter;
extern std::array<ComponentDma, 2> componentDma;
extern std::array<u8, 2> componentMadrHalfCycle;
void* componentIopRam(u32 address);
