// Shadow-run engine: private VU1 register file, memory and PATH1 sink around
// the unmodified-but-traced microVU copy. See ae3_microvu_engine.h.
#include "PrecompiledHeader.h"
#include "Common.h"
#include "VUmicro.h"
#include "Vif.h"
#include "Gif_Unit.h"
#include "ae3_microvu_host.h"
extern size_t g_ae3PacketCount; // stubs.cpp: valid prefix of g_ae3Packets
struct Ae3ArenaPacket { uint64_t offset; uint32_t size; uint32_t cycle; };
bool ae3ArenaUsesArena();
void ae3ArenaBeginRun();
void ae3ArenaMarkAdmissible();
bool ae3ArenaAttached();
const uint8_t* ae3ArenaAt(uint64_t offset);
extern std::vector<Ae3ArenaPacket> g_ae3ArenaPackets;
#include "ae3_microvu_engine.h"
#include <bit>
#include <cstring>
#include <limits>
#include <cstdio>
#include <vector>
#include <deque>
#include "ae3_microvu_final_v1.h"

bool ae3MicroVuPrepareCodeMemory();
extern recMicroVU1 CpuMicroVU1;
extern u32 g_ae3RejectLateDivFlags;
u32 g_ae3RejectFpOperand = 0;
u32 g_ae3RejectStoreForm = 0;

// Cursor of the block trace; the traced microVU copy appends through it.
u32* g_ae3TraceCursor = nullptr;
// Last delayed VI writer of the run: [0] value before the write, [1] register (0 = none).
u32 g_ae3OldVi[2] = {0u, 0u};
// Raw qword address operand of every executed XGKICK, in order.
u32 g_ae3KickAddress[4096];
u32 g_ae3KickCount = 0u;

namespace
{
	constexpr uint64_t allInputChunks = std::numeric_limits<uint64_t>::max();
	constexpr unsigned inputChunkBytes = 256u;
	// Both counters belong to the existing serialized private VU1 engine.
	// A saturated sequence cannot mint or accept another reuse token.
	uint64_t privateAttemptEpoch = 0u;
	uint64_t reusableInputEpoch = 0u;
	alignas(16) u8 vuMem[0x4000];
	static_assert(sizeof(vuMem) == 64u * inputChunkBytes);
	alignas(16) u8 vuMicro[0x4000];
	std::vector<u32> traceBuffer;
	std::vector<Ae3MicroVuStore> storeBuffer;
}

// Cursor of the store records and base of VU1 data; the traced microVU copy uses both.
u8* g_ae3StoreCursor = nullptr;
u8* g_ae3MemBase = vuMem;
// MXCSR stored by the dispatcher when VU1 code exits.
u32 g_ae3ExitMxcsr = 0u;

namespace
{
	// Branch kind of the lower word at pc: 0 none, 1 PC-relative unconditional (B, BAL),
	// 2 register jump (JR, JALR), 3 conditional (IBEQ, IBNE, IBLTZ, IBGTZ, IBLEZ, IBGEZ).
	int branchKind(const u8* code, u32 pc, u32& relativeTarget)
	{
		u32 lower, upper;
		std::memcpy(&lower, code + pc, 4);
		std::memcpy(&upper, code + pc + 4, 4);
		if (upper & 0x80000000u)
			return 0; // I bit: the lower word is an immediate
		const u32 op = lower >> 25;
		const s32 imm = static_cast<s32>(lower << 21) >> 21; // signed 11 bits
		relativeTarget = static_cast<u32>(static_cast<s32>(pc) + 8 + imm * 8) & 0x3fffu;
		if (op == 0x20u || op == 0x21u)
			return 1;
		if (op == 0x24u || op == 0x25u)
			return 2;
		if (op == 0x28u || op == 0x29u || (op >= 0x2cu && op <= 0x2fu))
			return 3;
		return 0;
	}

	// Mirrors the branch cases of our interpreter's lower decoder (ps2_vu1_lower.cpp): every taken
	// branch writes branchTarget, a not-taken conditional branch leaves it unchanged.
	// Decision for one executed branch pair: 0 not taken (look further back), 1 taken with
	// target, 2 undecidable. next1/next2 are the following executed pairs (-1 = none).
	u32 decideBranch(const u8* code, u32 pc, int kind, u32 relative, s32 next1, s32 next2, u32& target)
	{
		u32 dummy = 0u;
		// A branch in the delay slot, or a program that ends before the branch resolves, is
		// left to the interpreter; only B/BAL with a plain delay slot are still certain.
		if (next1 < 0 || branchKind(code, static_cast<u32>(next1), dummy))
			return 2u;
		if (next2 < 0)
		{
			target = relative;
			return kind == 1 ? 1u : 2u;
		}
		const u32 next = static_cast<u32>(next2);
		const u32 fallThrough = (pc + 16u) & 0x3fffu;
		if (kind == 1)
		{
			target = relative;
			return next == relative ? 1u : 2u;
		}
		if (kind == 2)
		{
			target = next;
			return 1u;
		}
		if (relative == fallThrough)
			return 2u; // taken and not taken look the same
		if (next == relative)
		{
			target = relative;
			return 1u;
		}
		return next == fallThrough ? 0u : 2u;
	}

	// Walks the executed pairs backwards to the last branch that decides branchTarget; a
	// not-taken conditional branch leaves it unchanged, so the walk continues past it.
	void deriveBranchTarget(const u8* code, const u32* trace, size_t blocks, u32& state, u32& target)
	{
		state = 0u;
		target = 0u;
		s32 next1 = -1, next2 = -1;
		for (size_t block = blocks; block-- > 0;)
		{
			const u32 start = trace[block] & 0xffffu;
			for (u32 index = trace[block] >> 16; index-- > 0;)
			{
				const u32 pc = (start + 8u * index) & 0x3fffu;
				u32 relative = 0u;
				const int kind = branchKind(code, pc, relative);
				if (kind)
				{
					const u32 decision = decideBranch(code, pc, kind, relative, next1, next2, target);
					if (decision)
					{
						state = decision;
						return;
					}
				}
				next2 = next1;
				next1 = static_cast<s32>(pc);
			}
		}
	}
}

namespace
{
	std::vector<Ae3MicroVuPacketView> packetViews;
	bool initialized = false;
	bool haveCode = false;
	struct LateDivRefusals
	{
		u64 count = 0;
		void record(u32 pc)
		{
			++count;
			if (count == 1)
				std::fprintf(stderr, "[microvu-compat] refused_late_div_flags=1 first_pc=%04x reason=DIV_status_visible_before_emitted_flag_instance\n", pc);
		}
		~LateDivRefusals()
		{
			if (count)
				std::fprintf(stderr, "[microvu-compat] exit refused_late_div_flags=%llu\n", static_cast<unsigned long long>(count));
		}
	} lateDivRefusals;
	struct FpRefusals
	{
		u64 operands = 0, boundary = 0, negativeEsqrt = 0, overflow = 0;
		void record(u32 marker, bool overflowed)
		{
			if (marker & 0x20000u) ++negativeEsqrt;
			else if (marker & 0x10000u) ++boundary;
			else if (marker) ++operands;
			else if (overflowed) ++overflow;
			if (operands + boundary + negativeEsqrt + overflow == 1)
				std::fprintf(stderr, "[microvu-compat] refused_fp=1 first_pc=%04x reason=%s\n",
					marker ? (marker & 0xffffu) - 1u : 0u,
					(marker & 0x20000u) ? "unsupported_negative_ESQRT_operand" :
					(marker & 0x10000u) ? "ambiguous_arithmetic_max_result" : marker ?
					"executed_arithmetic_E255_operand" : "host_arithmetic_overflow");
		}
		~FpRefusals()
		{
			if (operands + boundary + negativeEsqrt + overflow)
				std::fprintf(stderr, "[microvu-compat] exit refused_fp=%llu operand=%llu boundary=%llu negative_esqrt=%llu overflow=%llu\n",
					static_cast<unsigned long long>(operands + boundary + negativeEsqrt + overflow),
					static_cast<unsigned long long>(operands), static_cast<unsigned long long>(boundary), static_cast<unsigned long long>(negativeEsqrt),
					static_cast<unsigned long long>(overflow));
		}
	} fpRefusals;
	struct StoreFormRefusals
	{
		u64 emptyMask = 0, constantSqd = 0;
		void record(u32 marker)
		{
			if (marker & 0x20000u) ++constantSqd; else ++emptyMask;
			if (emptyMask + constantSqd == 1)
				std::fprintf(stderr, "[microvu-compat] refused_store_form=1 first_pc=%04x reason=%s\n",
					(marker & 0xffffu) - 1u, (marker & 0x20000u) ? "unsupported_SQD_VI0" : "unsupported_empty_SQ_mask");
		}
		~StoreFormRefusals()
		{
			if (emptyMask + constantSqd)
				std::fprintf(stderr, "[microvu-compat] exit refused_store_form=%llu empty_mask=%llu constant_sqd=%llu\n",
					static_cast<unsigned long long>(emptyMask + constantSqd),
					static_cast<unsigned long long>(emptyMask), static_cast<unsigned long long>(constantSqd));
		}
	} storeFormRefusals;
	u64 loadedGeneration = 0;

	// Same mapping as microVU's own mVUallocSFLAGd (left shifts): Z/S -> 0x1800,
	// ZS/SS -> 0x18, U/O/I/D and their sticky bits -> 0x3cf0000.
	u32 denormalizeStatus(u32 status)
	{
		return ((status >> 3) & 0x18u) | ((status << 11) & 0x1800u) | ((status << 14) & 0x3cf0000u);
	}

	void loadEntry(const Ae3MicroVuState& entry, const u8* data, uint64_t dirtyMask)
	{
		g_ae3RejectLateDivFlags = 0; // every private run, including after refusal
		g_ae3RejectFpOperand = 0;
		g_ae3RejectStoreForm = 0;
		VURegs& vu = vuRegs[1];
		std::memset(&vu, 0, sizeof(vu));
		vu.Mem = vuMem;
		vu.Micro = vuMicro;
		vu.idx = 1;
		if (dirtyMask == allInputChunks)
		{
			std::memcpy(vu.Mem, data, 0x4000);
		}
		else
		{
			while (dirtyMask != 0u)
			{
				const unsigned first = static_cast<unsigned>(std::countr_zero(dirtyMask));
				const unsigned count = static_cast<unsigned>(std::countr_one(dirtyMask >> first));
				const unsigned offset = first * inputChunkBytes;
				std::memcpy(vu.Mem + offset, data + offset, count * inputChunkBytes);
				const unsigned end = first + count;
				if (end == 64u)
					break;
				dirtyMask &= allInputChunks << end;
			}
		}
		std::memcpy(vu.VF, entry.vf, sizeof(entry.vf));
		for (int index = 0; index < 16; ++index)
			vu.VI[index].UL = static_cast<u32>(entry.vi[index]) & 0xffffu;
		std::memcpy(&vu.ACC, entry.acc, sizeof(entry.acc));
		vu.VI[REG_Q].UL = entry.q;
		vu.VI[REG_P].UL = entry.p;
		vu.VI[REG_I].UL = entry.i;
		vu.VI[REG_R].UL = entry.r;
		vu.q.UL = entry.q;
		vu.p.UL = entry.p;
		vu.VI[REG_MAC_FLAG].UL = entry.mac;
		vu.VI[REG_CLIP_FLAG].UL = entry.clip;
		vu.VI[REG_STATUS_FLAG].UL = entry.status;
		vu.macflag = entry.mac;
		vu.clipflag = entry.clip;
		vu.statusflag = entry.status;
		for (int lane = 0; lane < 4; ++lane)
		{
			vu.micro_macflags[lane] = entry.mac;
			vu.micro_clipflags[lane] = entry.clip;
			vu.micro_statusflags[lane] = denormalizeStatus(entry.status);
		}
		vu.VI[REG_TPC].UL = entry.pc >> 3;
		vif1Regs.top = entry.top;
		vif1Regs.itop = entry.itop;
		vuRegs[0].VI[REG_VPU_STAT].UL = 0x100;
		g_ae3PacketCount = 0;
		ae3ArenaBeginRun();
		g_ae3TraceCursor = traceBuffer.data();
		g_ae3StoreCursor = reinterpret_cast<u8*>(storeBuffer.data());
		g_ae3OldVi[0] = g_ae3OldVi[1] = 0u;
		g_ae3KickCount = 0u;
	}

	void readEnd(Ae3MicroVuState& end)
	{
		const VURegs& vu = vuRegs[1];
		std::memcpy(end.vf, vu.VF, sizeof(end.vf));
		for (int index = 0; index < 16; ++index)
			end.vi[index] = static_cast<s32>(vu.VI[index].UL);
		std::memcpy(end.acc, &vu.ACC, sizeof(end.acc));
		end.q = vu.VI[REG_Q].UL;
		end.p = vu.VI[REG_P].UL;
		end.i = vu.VI[REG_I].UL;
		end.r = vu.VI[REG_R].UL;
		end.pc = vu.VI[REG_TPC].UL << 3;
		end.mac = vu.VI[REG_MAC_FLAG].UL;
		end.clip = vu.VI[REG_CLIP_FLAG].UL;
		end.status = vu.VI[REG_STATUS_FLAG].UL;
		end.top = vif1Regs.top;
		end.itop = vif1Regs.itop;
	}
}

#include "final_engine.inc"

bool ae3MicroVuInitialize(bool timedXgkick)
{
	if (initialized)
		return true;
	if (!ae3MicroVuPrepareCodeMemory())
		return false;
	reusableInputEpoch = 0u;
	x86caps.Identify();
	x86caps.SIMD_EstablishMXCSRmask();
	vuRegs[1].Mem = vuMem;
	vuRegs[1].Micro = vuMicro;
	EmuConfig.Cpu.Recompiler.EnableVU1 = true;
	EmuConfig.Cpu.Recompiler.vu1Overflow = true;
	EmuConfig.Gamefixes.XgKickHack = timedXgkick;
	CpuMicroVU1.Reserve();
	CpuMicroVU1.Reset();
	initialized = true;
	haveCode = false;
	return true;
}

void ae3MicroVuShutdown()
{
	if (!initialized)
		return;
	reusableInputEpoch = 0u;
	CpuMicroVU1.Shutdown();
	initialized = false;
}

static bool runPrivate(const Ae3MicroVuState& entry, const uint8_t* code, uint64_t codeGeneration,
	const uint8_t* data, uint32_t budget, Ae3MicroVuResult& result, bool finalMode,
	Ae3MicroVuDescribeV1 describe, void* context, uint64_t previousEpoch = 0u,
	uint64_t dirtyMask = allInputChunks, uint64_t* attemptedEpoch = nullptr)
{
	const bool reuseInput = previousEpoch != 0u && previousEpoch == reusableInputEpoch;
	reusableInputEpoch = 0u;
	if (privateAttemptEpoch != std::numeric_limits<uint64_t>::max())
		++privateAttemptEpoch;
	const bool epochAvailable = privateAttemptEpoch != std::numeric_limits<uint64_t>::max();
	if (attemptedEpoch)
		*attemptedEpoch = epochAvailable ? privateAttemptEpoch : 0u;

	if (!initialized || !code || !data || (entry.pc & 7u) != 0u || entry.pc >= 0x4000u)
		return false;
	setFinalMode(finalMode, describe);
	finalDescribeContext = context;
	if (!haveCode || codeGeneration != loadedGeneration)
	{
		std::memcpy(vuMicro, code, 0x4000);
		CpuMicroVU1.Clear(0, 0x4000);
		haveCode = true;
		loadedGeneration = codeGeneration;
	}
	// Every block costs at least one cycle, so the budget bounds the trace length.
	if (traceBuffer.size() < static_cast<size_t>(budget) + 4096u)
		traceBuffer.resize(static_cast<size_t>(budget) + 4096u);
	// At most one store per pair and every pair costs at least one cycle.
	if (storeBuffer.size() < static_cast<size_t>(budget) + 4096u)
		storeBuffer.resize(static_cast<size_t>(budget) + 4096u);
	if (finalMode)
	{
		if (finalTrace.size() < static_cast<size_t>(budget) + 4096u)
			finalTrace.resize(static_cast<size_t>(budget) + 4096u);
		g_ae3FinalTraceCursor = finalTrace.data();
	}
	loadEntry(entry, data, reuseInput && epochAvailable ? dirtyMask : allInputChunks);
	CpuMicroVU1.SetStartPC(vuRegs[1].VI[REG_TPC].UL << 3);
	CpuMicroVU1.Execute(budget);
	if (g_ae3RejectStoreForm != 0)
	{
		storeFormRefusals.record(g_ae3RejectStoreForm);
		return false; // unchanged caller state: no private result is admitted
	}
	if (g_ae3RejectLateDivFlags != 0)
	{
		lateDivRefusals.record(g_ae3RejectLateDivFlags - 1u);
		return false; // private shadow only: caller uses its unchanged VU1 interpreter
	}
	if (g_ae3RejectFpOperand != 0 || (g_ae3ExitMxcsr & 8u) != 0)
	{
		fpRefusals.record(g_ae3RejectFpOperand, (g_ae3ExitMxcsr & 8u) != 0);
		return false; // Unsupported private prediction; no result is admitted.
	}

	result.ended = (vuRegs[0].VI[REG_VPU_STAT].UL & 0x100u) == 0u;
	result.microVuCycles = vuRegs[1].cycle;
	readEnd(result.end);
	result.data = vuMem;
	packetViews.clear();
	if (ae3ArenaUsesArena())
		for (const Ae3ArenaPacket& packet : g_ae3ArenaPackets)
			packetViews.push_back({ae3ArenaAt(packet.offset), packet.size});
	else
	for (size_t index = 0; index < g_ae3PacketCount; ++index)
	{
		const Ae3MicroVuPacket& packet = g_ae3Packets[index];
		if (packet.path == 0)
			packetViews.push_back({packet.bytes.data(), static_cast<uint32_t>(packet.bytes.size())});
	}
	result.packets = packetViews.data();
	result.packetCount = packetViews.size();
	result.blockTrace = traceBuffer.data();
	result.blockCount = static_cast<size_t>(g_ae3TraceCursor - traceBuffer.data());
	result.kickAddresses = g_ae3KickAddress;
	result.kickCount = g_ae3KickCount;
	result.lastDelayedViRegister = g_ae3OldVi[1];
	result.lastDelayedViOldValue = g_ae3OldVi[0] & 0xffffu;
	result.stores = storeBuffer.data();
	result.storeCount = static_cast<size_t>(
		(g_ae3StoreCursor - reinterpret_cast<u8*>(storeBuffer.data())) / sizeof(Ae3MicroVuStore));
	deriveBranchTarget(code, result.blockTrace, result.blockCount, result.branchTargetState, result.branchTarget);
	result.exitMxcsr = g_ae3ExitMxcsr;
	return true;
}

size_t ae3MicroVuStoreBlock(const Ae3MicroVuResult& result, const Ae3MicroVuStore& store)
{
	// The block entry is appended at block start, so the cursor already points past it.
	const auto base = reinterpret_cast<uint64_t>(result.blockTrace);
	return static_cast<size_t>((store.traceCursor - base) / sizeof(uint32_t)) - 1u;
}

bool ae3MicroVuRun(const Ae3MicroVuState& entry, const uint8_t* code, uint64_t codeGeneration,
    const uint8_t* data, uint32_t budget, Ae3MicroVuResult& result)
{
    const bool admitted = runPrivate(entry, code, codeGeneration, data, budget, result, false, nullptr, nullptr);
    if (admitted && ae3ArenaAttached())
        ae3ArenaMarkAdmissible(); // the core commits or discards after its own admission
    return admitted;
}

static uint32_t runFinal(const Ae3MicroVuState& entry, const uint8_t* code, uint64_t codeGeneration,
    const uint8_t* data, uint32_t budget, uint32_t enabledHalts, Ae3MicroVuDescribeV1 describe,
    void* context, Ae3MicroVuFinalResultV1& result, uint64_t previousEpoch, uint64_t dirtyMask,
    uint64_t* returnedEpoch)
{
    if (returnedEpoch)
        *returnedEpoch = 0u;
    result = {};
    if (!describe || (enabledHalts & ~3u) != 0u)
    {
        reusableInputEpoch = 0u;
        result.status = 2u; result.reason = 1u;
        return result.status;
    }
    uint64_t attemptedEpoch = 0u;
    if (!runPrivate(entry, code, codeGeneration, data, budget, result.shadow, true, describe, context,
            returnedEpoch ? previousEpoch : 0u, dirtyMask, returnedEpoch ? &attemptedEpoch : nullptr))
        return result.status;
    result.descriptorsBuilt = finalDescriptors.size();
    composeFinal(result, enabledHalts);
    if (result.status == 1u && ae3ArenaAttached())
        ae3ArenaMarkAdmissible(); // only an admitted Final1 result may be committed
    if (result.status == 1u && returnedEpoch && attemptedEpoch != 0u && attemptedEpoch == privateAttemptEpoch)
    {
        reusableInputEpoch = attemptedEpoch;
        *returnedEpoch = attemptedEpoch;
    }
    return result.status;
}

uint32_t ae3MicroVuRunFinalV1(const Ae3MicroVuState& entry, const uint8_t* code, uint64_t codeGeneration,
    const uint8_t* data, uint32_t budget, uint32_t enabledHalts, Ae3MicroVuDescribeV1 describe,
    void* context, Ae3MicroVuFinalResultV1& result)
{
    return runFinal(entry, code, codeGeneration, data, budget, enabledHalts, describe, context,
        result, 0u, allInputChunks, nullptr);
}

uint32_t ae3MicroVuRunFinalDirtyV1(const Ae3MicroVuState& entry, const uint8_t* code, uint64_t codeGeneration,
    const uint8_t* data, uint32_t budget, uint32_t enabledHalts, Ae3MicroVuDescribeV1 describe,
    void* context, Ae3MicroVuFinalResultV1& result, uint64_t previousEpoch, uint64_t dirtyMask,
    uint64_t* returnedEpoch)
{
    return runFinal(entry, code, codeGeneration, data, budget, enabledHalts, describe, context,
        result, previousEpoch, dirtyMask, returnedEpoch);
}
