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
#include <cstring>
struct Ae3ArenaPacket { uint64_t offset; uint32_t size; uint32_t cycle; };
bool ae3ArenaUsesArena();
void ae3ArenaBeginRun();
void ae3ArenaMarkAdmissible();
bool ae3ArenaAttached();
const uint8_t* ae3ArenaAt(uint64_t offset);
extern std::vector<Ae3ArenaPacket> g_ae3ArenaPackets;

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
// Entries [0, g_ae3PacketCount) belong to the current run. Later entries are
// left over from earlier runs and only keep their byte capacity for reuse.
// PATH1 output arena v2 (prototype). The caller owns a ring; offsets are monotonic.
// [tail, head) is committed and owned by the consumer. A start writes [head, cursor). The DLL never
// commits: the core calls commit after its own admission or discard after a core fallback.
// A packet that does not fit moves the running start to the engine buffer (no refusal).
namespace
{
	uint8_t* ae3ArenaBase = nullptr;
	uint64_t ae3ArenaBytes = 0, ae3ArenaHead = 0, ae3ArenaTail = 0, ae3ArenaCursor = 0;
	bool ae3ArenaSpilled = false, ae3ArenaAdmissible = false;
	uint64_t ae3ArenaWraps = 0, ae3ArenaSpills = 0, ae3ArenaOtherPaths = 0, ae3ArenaCommits = 0, ae3ArenaDiscards = 0;
}
std::vector<Ae3ArenaPacket> g_ae3ArenaPackets; // current start, PATH1 only, submit order

extern "C" __declspec(dllexport) int ae3mv_arena_attach(uint8_t* base, uint64_t bytes)
{
	if ((base == nullptr) != (bytes == 0) || (bytes & 15u) != 0)
		return 0;
	ae3ArenaBase = base;
	ae3ArenaBytes = bytes;
	ae3ArenaHead = ae3ArenaTail = ae3ArenaCursor = 0;
	ae3ArenaSpilled = ae3ArenaAdmissible = false;
	ae3ArenaWraps = ae3ArenaSpills = ae3ArenaOtherPaths = ae3ArenaCommits = ae3ArenaDiscards = 0;
	g_ae3ArenaPackets.clear();
	return 1;
}

extern "C" __declspec(dllexport) int ae3mv_arena_release(uint64_t upTo)
{
	if (upTo < ae3ArenaTail || upTo > ae3ArenaHead)
		return 0; // a completion mark may never pass uncommitted bytes
	ae3ArenaTail = upTo;
	return 1;
}

// 1: committed (head advanced past this start), 2: start used the engine buffer, 0: nothing admissible.
extern "C" __declspec(dllexport) int ae3mv_arena_commit()
{
	if (!ae3ArenaAdmissible)
		return 0;
	ae3ArenaAdmissible = false;
	if (ae3ArenaSpilled)
		return 2;
	ae3ArenaHead = ae3ArenaCursor;
	ae3ArenaCommits++;
	return 1;
}

extern "C" __declspec(dllexport) int ae3mv_arena_discard()
{
	if (!ae3ArenaAdmissible)
		return 0;
	ae3ArenaAdmissible = false;
	ae3ArenaCursor = ae3ArenaHead;
	ae3ArenaDiscards++;
	return 1;
}

extern "C" __declspec(dllexport) void ae3mv_arena_state(uint64_t* out)
{
	out[0] = ae3ArenaHead; out[1] = ae3ArenaTail; out[2] = ae3ArenaWraps; out[3] = ae3ArenaSpills;
	out[4] = ae3ArenaOtherPaths; out[5] = ae3ArenaCommits; out[6] = ae3ArenaDiscards; out[7] = ae3ArenaAdmissible;
}

bool ae3ArenaAttached() { return ae3ArenaBase != nullptr; }
bool ae3ArenaUsesArena() { return ae3ArenaBase != nullptr && !ae3ArenaSpilled; }
const uint8_t* ae3ArenaAt(uint64_t offset) { return ae3ArenaBase + offset % ae3ArenaBytes; }
void ae3ArenaMarkAdmissible() { ae3ArenaAdmissible = true; }

void ae3ArenaBeginRun()
{
	ae3ArenaCursor = ae3ArenaHead; // bytes of an uncommitted earlier start are dropped here
	ae3ArenaSpilled = false;
	ae3ArenaAdmissible = false;
	g_ae3ArenaPackets.clear();
}
std::vector<Ae3MicroVuPacket> g_ae3Packets;
size_t g_ae3PacketCount = 0;

static void ae3AppendEnginePacket(int path, unsigned cycle, const u8* begin, uint32_t size)
{
	if (g_ae3PacketCount == g_ae3Packets.size())
		g_ae3Packets.emplace_back();
	Ae3MicroVuPacket& packet = g_ae3Packets[g_ae3PacketCount++];
	packet.path = path;
	packet.vuCycle = cycle;
	packet.bytes.assign(begin, begin + size);
}

// Returns false when the packet does not fit; the caller then moves the whole start to the engine buffer.
static bool ae3ArenaPlace(const u8* bytes, uint32_t size, unsigned cycle)
{
	uint64_t at = ae3ArenaCursor;
	const uint64_t inRing = at % ae3ArenaBytes;
	if (inRing + size > ae3ArenaBytes)
		at += ae3ArenaBytes - inRing; // a packet is never split by the ring end
	if (size > ae3ArenaBytes || at + size - ae3ArenaTail > ae3ArenaBytes)
		return false;
	if (at != ae3ArenaCursor)
		ae3ArenaWraps++;
	std::memcpy(ae3ArenaBase + at % ae3ArenaBytes, bytes, size);
	g_ae3ArenaPackets.push_back({at, size, cycle});
	ae3ArenaCursor = at + size;
	return true;
}

static void ae3ArenaSpill()
{
	for (const Ae3ArenaPacket& packet : g_ae3ArenaPackets)
		ae3AppendEnginePacket(0, packet.cycle, ae3ArenaAt(packet.offset), packet.size);
	g_ae3ArenaPackets.clear();
	ae3ArenaCursor = ae3ArenaHead;
	ae3ArenaSpilled = true;
	ae3ArenaSpills++;
}
void Gif_AddCompletedGSPacket(GS_Packet& gsPack, GIF_PATH path)
{
	const u8* begin = gifUnit.gifPath[path].buffer + gsPack.offset;
	if (ae3ArenaUsesArena())
	{
		if (path != GIF_PATH_1)
		{
			ae3ArenaOtherPaths++; // never exported; the engine buffer path ignores them as well
			return;
		}
		if (ae3ArenaPlace(begin, gsPack.size, vuRegs[1].cycle))
			return;
		ae3ArenaSpill(); // ring pressure: same packets, engine buffer, no refusal
	}
	ae3AppendEnginePacket(static_cast<int>(path), vuRegs[1].cycle, begin, gsPack.size);
}
void Gif_AddGSPacketMTVU(GS_Packet&, GIF_PATH) {}
void Gif_AddBlankGSPacket(u32, GIF_PATH) {}
void Gif_MTGS_Wait(bool) {}
void Gif_FinishIRQ() {}
bool Gif_HandlerAD(u8*) { return false; }
bool Gif_HandlerAD_MTVU(u8*) { return false; }
void gifCheckPathStatus(bool) {}
void hwIntcIrq(int) {}
