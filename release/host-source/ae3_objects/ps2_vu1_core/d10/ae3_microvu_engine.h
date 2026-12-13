// Shadow-run interface to the PCSX2 VU1 recompiler (CLAUDE2, 11.11.2026).
// This header names no PCSX2 type, so the port's runtime can include it.
// One VU1 program runs from a start state to its E-bit in private storage;
// nothing outside the result is touched. Not thread-safe: one owner thread.
#pragma once
#include <cstddef>
#include <cstdint>

struct Ae3MicroVuState
{
	uint32_t vf[32][4]; // raw IEEE words, VF0 included
	int32_t vi[16];
	uint32_t acc[4];
	uint32_t q, p, i, r;
	uint32_t pc;     // byte address in micro memory
	uint32_t mac, clip;
	uint32_t status; // normal 12-bit layout (Z S U O I D + sticky)
	uint32_t top, itop;
};

struct Ae3MicroVuPacketView
{
	const uint8_t* bytes; // valid until the next run
	uint32_t size;
};

struct Ae3MicroVuResult
{
	bool ended;               // E-bit reached within the budget
	uint32_t microVuCycles;   // microVU's own count; NOT our guest duration
	Ae3MicroVuState end;
	const uint8_t* data;      // 16 KiB VU data after the run (private copy)
	const Ae3MicroVuPacketView* packets; // PATH1 packets in submit order
	size_t packetCount;
	// One entry per executed block: bits 0..15 start PC (bytes), bits 16..31 pair count.
	const uint32_t* blockTrace;
	size_t blockCount;
	// Raw qword address operand of every executed XGKICK, in order. kickCount above 4096 or
	// different from packetCount means the caller must discard the result.
	const uint32_t* kickAddresses;
	uint32_t kickCount;
	// Last executed delayed VI writer (IADDIU, ISUBIU, IADDI, IADD, ISUB, IAND, IOR, LQI, LQD, SQI,
	// SQD, MTIR with a target other than VI0): register and its 16-bit value before that write.
	// Register 0 means the program executed none.
	uint32_t lastDelayedViRegister;
	uint32_t lastDelayedViOldValue;
	// Every executed VU memory store (SQ, SQI, SQD, ISW, ISWR), in order.
	const struct Ae3MicroVuStore* stores;
	size_t storeCount;
	// Target of the last TAKEN branch (B, BAL, JR, JALR, taken IBxx), derived from the executed
	// pair order and the code: our interpreter keeps it in state.branchTarget.
	//   0 = no branch taken (caller keeps the entry value), 1 = branchTarget valid,
	//   2 = cannot be decided (conditional branch to pc+16, branch in a delay slot, program ended
	//       before the target pair) -> the caller must discard the result.
	uint32_t branchTargetState;
	uint32_t branchTarget;
	// MXCSR of the VU1 code at exit. Exception bits OE (8) or UE (16) mean an FMAC result may have
	// overflowed or underflowed; microVU then lacks the O/U flags that our interpreter sets
	// (status, MAC, accOverflow) -> the caller must discard the result.
	uint32_t exitMxcsr;
};

struct Ae3MicroVuStore
{
	uint32_t offset;      // byte offset in VU data as microVU addressed it
	uint16_t pairPc;      // byte PC of the storing pair
	uint16_t lanes;       // x = 8 ... w = 1
	uint64_t traceCursor; // raw cursor; the engine converts it to block index in blockIndex()
};

// Index of the executed block (into blockTrace) that issued the store.
size_t ae3MicroVuStoreBlock(const Ae3MicroVuResult& result, const Ae3MicroVuStore& store);

// Reserves the code cache and resets the recompiler. False if the host lacks what microVU needs.
bool ae3MicroVuInitialize(bool timedXgkick);
void ae3MicroVuShutdown();

// Runs one program. code/data are 16 KiB each and are only read. codeGeneration must change
// whenever the micro memory changed since the previous call (MPG); the translated blocks are
// dropped then. budget bounds microVU cycles; a program that does not end leaves ended=false
// and the caller must discard the result and use the interpreter.
bool ae3MicroVuRun(const Ae3MicroVuState& entry, const uint8_t* code, uint64_t codeGeneration,
	const uint8_t* data, uint32_t budget, Ae3MicroVuResult& result);
