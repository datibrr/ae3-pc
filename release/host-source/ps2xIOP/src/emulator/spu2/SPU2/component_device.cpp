// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// Component host bridge, no guest readback or completion substitution.
#include "../component_pch.h"
#include "component_device.h"
#include "defs.h"
#include "spu2.h"
#include "../component_state.h"
#include "../common/Assertions.h"
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>

ComponentClock psxRegs;
ComponentCounter psxCounters[8];
s32 psxNextDeltaCounter = INT32_MAX;
u64 psxNextStartCounter = 0;
std::array<ComponentDma, 2> componentDma{};
std::array<u8, 2> componentMadrHalfCycle{};
u64 lClocks = 0;
const StereoOut32 StereoOut32::Empty(0, 0);
float DCFilterIn[2]{}, DCFilterOut[2]{};

namespace {
std::span<uint8_t> iop;
ae3::spu2_component::Host owner;
bool active = false;
void requireOwner() { if (!active) throw std::logic_error("SPU2 component has no live owner"); }
void signal(unsigned irq) { requireOwner(); owner.irq(owner.opaque, irq, psxRegs.cycle); }
}

void pxOnAssertFail(const char*, int, const char*, const char* message) { throw std::runtime_error(message); }
void* componentIopRam(u32 address) {
    requireOwner();
    if (address >= iop.size()) throw std::out_of_range("SPU2 retained DMA pointer outside IOP RAM");
    return iop.data() + address;
}
void spu2DMA4Irq() {
    requireOwner(); SPU2interruptDMA4();
    componentMadrHalfCycle[0] = 0;
    if (componentDma[0].chcr & 0x01000000u) { componentDma[0].chcr &= ~0x01000000u; signal(36); }
}
void spu2DMA7Irq() {
    requireOwner(); SPU2interruptDMA7();
    componentMadrHalfCycle[1] = 0;
    if (componentDma[1].chcr & 0x01000000u) { componentDma[1].chcr &= ~0x01000000u; signal(40); }
}
void spu2Irq() { signal(9); }
bool SPU2::IsRunningPSXMode() { return false; } // Explicit PS2-only component profile.

void componentResetTransientState();

namespace ae3::spu2_component {
void open(std::span<uint8_t> ram, Host host, uint64_t now) {
    if (active || ram.size() != 0x200000u || !host.irq || !host.pcm)
        throw std::invalid_argument("SPU2 requires one stable2MiB IOP RAM owner and real IRQ/PCM sinks");
#if defined(_MSC_VER) && defined(_M_X64)
    int features[4]{};
    __cpuid(features, 1);
    if ((features[2] & (1 << 19)) == 0)
        throw std::runtime_error("SPU2 component requires SSE4.1");
#endif
    iop = ram; owner = host; active = true;
    psxRegs.cycle = now; lClocks = now; psxNextStartCounter = now; psxNextDeltaCounter = INT32_MAX;
    for (auto& counter : psxCounters) { counter.startCycle = now; counter.deltaCycles = INT32_MAX; }
    componentDma = {};
    componentMadrHalfCycle = {};
    // Fresh device lifetime after IOP reset. No retained guest pointers, IRQs,
    // decoded cache entries or previous-device mixer history cross this owner.
    componentResetTransientState();
    Cores[0] = V_Core{}; Cores[1] = V_Core{};
    memset(pcm_cache_data, 0, sizeof(pcm_cache_data));
    InputPos = 0; OutPos = 0; Cycles = 0; PlayMode = 0;
    Spdif = {};
    spu2Mix = MULTI_ISA_SELECT(spu2Mix);
    ReverbDownsample = MULTI_ISA_SELECT(ReverbDownsample);
    ReverbUpsample = MULTI_ISA_SELECT(ReverbUpsample);
    memset(spu2regs, 0, 0x010000);
    memset(_spu2mem, 0, 0x200000);
    memset(_spu2mem + 0x2800, 7, 0x10);
    memset(_spu2mem + 0xe870, 7, 0x10);
    memset(DCFilterIn, 0, sizeof(DCFilterIn)); memset(DCFilterOut, 0, sizeof(DCFilterOut));
    Spdif.Info = 0;
    Cores[0].Init(0); Cores[1].Init(1);
}
void close() { requireOwner(); active = false; iop = {}; owner = {}; }
void advanceTo(uint64_t now) {
    requireOwner();
    if (now < psxRegs.cycle) throw std::invalid_argument("SPU2 guest clock moved backwards");
    // Let the original device process every real sample/DMA deadline, including
    // a read DMA's final deferred stage, before advancing past that event.
    while (psxRegs.cycle < now) {
        uint64_t next = std::min(now, nextDeadline());
        if (next <= psxRegs.cycle) next = psxRegs.cycle + 1u;
        psxRegs.cycle = next; TimeUpdate(next);
    }
}
uint64_t nextDeadline() {
    requireOwner();
    uint64_t next = lClocks + 768u;
    for (const auto& core : Cores) if (core.DMAICounter > 0)
        next = std::min(next, core.LastClock + static_cast<uint64_t>(core.DMAICounter));
    return next;
}
uint16_t read16(uint32_t address, uint64_t now) {
    if (address < 0x1f900000u || address >= 0x1f900800u || (address & 1u))
        throw std::invalid_argument("SPU2 component unsupported register address/width");
    if ((address & ~0x400u) == 0x1f9001acu)
        throw std::logic_error("pinned FIFO-read branch is unresolved, no invented readback");
    advanceTo(now); return SPU2read(address);
}
void write16(uint32_t address, uint16_t value, uint64_t now) {
    if (address < 0x1f900000u || address >= 0x1f900800u || (address & 1u))
        throw std::invalid_argument("SPU2 component unsupported register address/width");
    advanceTo(now); SPU2write(address, value);
}
void startDma(unsigned core, uint32_t madr, uint32_t bcr, uint32_t chcr, uint64_t now) {
    requireOwner();
    const uint64_t bytes = static_cast<uint64_t>(bcr & 0xffffu) * (bcr >> 16u) * 4u;
    if (core > 1u || (madr & 1u) || bytes == 0 || madr > iop.size() || bytes > iop.size() - madr ||
        (chcr != 0x01000201u && chcr != 0x01000200u))
        throw std::invalid_argument("SPU2 component unsupported DMA shape/range");
    advanceTo(now);
    if (componentDma[core].chcr & 0x01000000u) throw std::logic_error("SPU2 DMA already active");
    componentDma[core] = {madr, bcr, chcr, madr};
    componentMadrHalfCycle[core] = 0;
    auto* pointer = reinterpret_cast<u16*>(iop.data() + madr);
    const u32 halfwords = static_cast<u32>(bytes / 2u);
    if (core == 0 && (chcr & 1u)) SPU2writeDMA4Mem(pointer, halfwords);
    else if (core == 0) SPU2readDMA4Mem(pointer, halfwords);
    else if (chcr & 1u) SPU2writeDMA7Mem(pointer, halfwords);
    else SPU2readDMA7Mem(pointer, halfwords);
}
size_t drainPcm(std::span<PcmFrame> destination) {
    requireOwner();
    if (!owner.drainPcm) throw std::logic_error("SPU2 PCM drain owner missing");
    return owner.drainPcm(owner.opaque, destination);
}
namespace {
std::pair<unsigned, unsigned> dmaAddress(uint32_t address) {
    const unsigned core = address >= 0x1f801500u ? 1u : 0u;
    const uint32_t base = core ? 0x1f801500u : 0x1f8010c0u;
    if (address < base || address > base + 12u || (address & 3u))
        throw std::invalid_argument("SPU2 DMA register aperture/alignment");
    return {core, address - base};
}
}
uint32_t readDma32(uint32_t address, uint64_t now) {
    advanceTo(now);
    const auto [core, offset] = dmaAddress(address);
    const auto& state = componentDma[core];
    switch (offset) {
    case 0: return state.madr;
    case 4: return state.bcr;
    case 8: return state.chcr;
    case 12: return state.tadr;
    default: throw std::logic_error("SPU2 DMA offset");
    }
}
void writeDma32(uint32_t address, uint32_t value, uint64_t now) {
    advanceTo(now);
    const auto [core, offset] = dmaAddress(address);
    auto& state = componentDma[core];
    if (state.chcr & 0x01000000u)
        throw std::logic_error("SPU2 DMA active register rewrite/cancel is unresolved");
    switch (offset) {
    case 0: state.madr = value; break;
    case 4: state.bcr = value; break;
    case 8:
        if (value & 0x01000000u) startDma(core, state.madr, state.bcr, value, now);
        else state.chcr = value;
        break;
    case 12: state.tadr = value; break;
    default: throw std::logic_error("SPU2 DMA offset");
    }
}
DmaSnapshot dma(unsigned core) {
    requireOwner(); if (core > 1u) throw std::invalid_argument("SPU2 core");
    const auto& value = componentDma[core]; return {value.madr, value.bcr, value.chcr, value.tadr};
}
}

static void DCFilter(float *input)
{
	// A simple DC blocking high-pass filter
	// Implementation from http://peabody.sapp.org/class/dmp2/lab/dcblock/
	float output[2];
	output[0] = (input[0] - DCFilterIn[0] + ((0.995f * DCFilterOut[0])));
	output[1] = (input[1] - DCFilterIn[1] + ((0.995f * DCFilterOut[1])));

	DCFilterIn[0] = input[0];
	DCFilterIn[1] = input[1];
	DCFilterOut[0] = output[0];
	DCFilterOut[1] = output[1];

	input[0] = output[0];
	input[1] = output[1];
}

void spu2Output(StereoOut32 out) {
    requireOwner();
    float frame[2] = {static_cast<float>(clamp_mix(out.Left)) / INT16_MAX,
                      static_cast<float>(clamp_mix(out.Right)) / INT16_MAX};
    DCFilter(frame);
    owner.pcm(owner.opaque, frame[0], frame[1], 48000);
}
