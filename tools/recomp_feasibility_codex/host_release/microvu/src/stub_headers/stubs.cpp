// Minimal PCSX2 environment for microVU (VU1 only). Everything the EE
// recompiler side would need stays unresolved on purpose (/FORCE:UNRESOLVED):
// those paths belong to COP2 macro mode and are never executed here.
#include "PrecompiledHeader.h"
#include "Common.h"
#include "VUmicro.h"
#include "MTVU.h"
#include "Gif_Unit.h"
#include "R5900.h"
#include "System.h"
#include "ae3_microvu_host.h"

alignas(4096) u8 eeHw[Ps2MemSize::Hardware]; // zero storage; gifUnit's constructor only binds gifRegs
alignas(16) VURegs vuRegs[2];
alignas(16) cpuRegisters cpuRegs;
SSE_MXCSR g_sseMXCSR = {0x1f80}, g_sseVU0MXCSR = {0xffc0}, g_sseVU1MXCSR = {0xffc0};
BaseVUmicroCPU* CpuVU0 = nullptr;
BaseVUmicroCPU* CpuVU1 = nullptr;
// vu1Thread storage lives in config_storage.cpp (no constructor run).
Gif_Unit gifUnit;

void VU_Thread::Open() {}
void VU_Thread::WaitVU() {}
void VU_Thread::Get_MTVUChanges() {}

#include "code_memory.inc"

// PATH1 sink: every completed GS packet is appended to the host capture.
std::vector<Ae3MicroVuPacket> g_ae3Packets;
void Gif_AddCompletedGSPacket(GS_Packet& gsPack, GIF_PATH path)
{
	Ae3MicroVuPacket packet;
	packet.path = static_cast<int>(path);
	packet.vuCycle = vuRegs[1].cycle;
	const u8* begin = gifUnit.gifPath[path].buffer + gsPack.offset;
	packet.bytes.assign(begin, begin + gsPack.size);
	g_ae3Packets.push_back(std::move(packet));
}
void Gif_AddGSPacketMTVU(GS_Packet&, GIF_PATH) {}
void Gif_AddBlankGSPacket(u32, GIF_PATH) {}
void Gif_MTGS_Wait(bool) {}
void Gif_FinishIRQ() {}
bool Gif_HandlerAD(u8*) { return false; }
bool Gif_HandlerAD_MTVU(u8*) { return false; }
void gifCheckPathStatus(bool) {}
void hwIntcIrq(int) {}
