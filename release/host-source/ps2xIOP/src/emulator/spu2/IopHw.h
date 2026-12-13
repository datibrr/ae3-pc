#pragma once
#include "component_state.h"
#define HW_DMA4_MADR (componentDma[0].madr)
#define HW_DMA4_TADR (componentDma[0].tadr)
#define HW_DMA4_CHCR (componentDma[0].chcr)
#define HW_DMA7_MADR (componentDma[1].madr)
#define HW_DMA7_TADR (componentDma[1].tadr)
#define HW_DMA7_CHCR (componentDma[1].chcr)
#define iopPhysMem(address) componentIopRam(address)

// Retain the fraction of the pinned normal-DMA progress policy at the real bus
// owner. Called exactly where the original core commits MADR, never on readback.
inline u32 componentDmaMadrAdvance(unsigned core, u32 cycles)
{
    const u32 accumulated = cycles + componentMadrHalfCycle[core];
    componentMadrHalfCycle[core] = static_cast<u8>(accumulated & 1u);
    return accumulated / 2u;
}
