#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
namespace ae3::spu2_component {
using PcmFrame = std::array<float, 2>;
struct Host {
    void* opaque = nullptr;
    void (*irq)(void*, unsigned, uint64_t) = nullptr;
    void (*pcm)(void*, float, float, unsigned) = nullptr;
    size_t (*drainPcm)(void*, std::span<PcmFrame>) = nullptr;
};
struct DmaSnapshot { uint32_t madr, bcr, chcr, tadr; };
// One original global SPU2 instance. Caller keeps RAM/callbacks alive until close.
void open(std::span<uint8_t> iopRam, Host host, uint64_t initialCycle);
void close();
// Same owner thread/lifetime as device; never advances guest time.
size_t drainPcm(std::span<PcmFrame> destination);
void advanceTo(uint64_t iopCycle);
uint64_t nextDeadline();
uint16_t read16(uint32_t physicalAddress, uint64_t iopCycle);
void write16(uint32_t physicalAddress, uint16_t value, uint64_t iopCycle);
void startDma(unsigned core, uint32_t madr, uint32_t bcr, uint32_t chcr, uint64_t iopCycle);
DmaSnapshot dma(unsigned core);
uint32_t readDma32(uint32_t physicalAddress, uint64_t iopCycle);
void writeDma32(uint32_t physicalAddress, uint32_t value, uint64_t iopCycle);
}
