// C entry points of the shadow-run engine as a DLL.
// The runtime loads this module at run time (ae3_microvu_api.h); it never links
// against PCSX2 code. MXCSR is saved and restored around every call, because
// microVU's dispatcher leaves the EE value of its own configuration behind.
#include "ae3_microvu_engine.h"
#include <xmmintrin.h>

extern "C" int ae3mv_initialize(int timedXgkick)
{
	const unsigned int saved = _mm_getcsr();
	const bool ok = ae3MicroVuInitialize(timedXgkick != 0);
	_mm_setcsr(saved);
	return ok ? 1 : 0;
}

extern "C" int ae3mv_run(const Ae3MicroVuState* entry, const uint8_t* code,
	uint64_t codeGeneration, const uint8_t* data, uint32_t budget, Ae3MicroVuResult* result)
{
	const unsigned int saved = _mm_getcsr();
	const bool ok = ae3MicroVuRun(*entry, code, codeGeneration, data, budget, *result);
	_mm_setcsr(saved);
	return ok ? 1 : 0;
}

extern "C" uint32_t ae3mv_store_block(const Ae3MicroVuResult* result, const Ae3MicroVuStore* store)
{
	return static_cast<uint32_t>(ae3MicroVuStoreBlock(*result, *store));
}

extern "C" uint32_t ae3mv_abi_version()
{
	// Changes whenever Ae3MicroVuState, Ae3MicroVuResult or Ae3MicroVuStore change.
	return 0x20261112u + static_cast<uint32_t>(sizeof(Ae3MicroVuState) + sizeof(Ae3MicroVuResult) * 3u +
		sizeof(Ae3MicroVuStore) * 7u);
}

#include "ae3_microvu_final_v1.h"
uint32_t ae3MicroVuRunFinalV1(const Ae3MicroVuState&, const uint8_t*, uint64_t,
    const uint8_t*, uint32_t, uint32_t, Ae3MicroVuDescribeV1, void*, Ae3MicroVuFinalResultV1&);

extern "C" uint32_t ae3mv_final_v1_version()
{
    return kAe3MicroVuFinalV1 + sizeof(Ae3MicroVuBlockV1) + sizeof(Ae3MicroVuFinalResultV1) * 3u;
}

extern "C" uint32_t ae3mv_run_final_v1(const Ae3MicroVuState* entry,
    const uint8_t* code, uint64_t generation, const uint8_t* data, uint32_t budget,
    uint32_t halts, Ae3MicroVuDescribeV1 describe, void* context, Ae3MicroVuFinalResultV1* result)
{
    const unsigned int saved = _mm_getcsr();
    const uint32_t status = ae3MicroVuRunFinalV1(*entry, code, generation, data, budget,
        halts, describe, context, *result);
    _mm_setcsr(saved);
    return status;
}

uint32_t ae3MicroVuRunFinalDirtyV1(const Ae3MicroVuState&, const uint8_t*, uint64_t,
    const uint8_t*, uint32_t, uint32_t, Ae3MicroVuDescribeV1, void*, Ae3MicroVuFinalResultV1&,
    uint64_t, uint64_t, uint64_t*);

extern "C" uint32_t ae3mv_run_final_dirty_v1(const Ae3MicroVuState* entry,
    const uint8_t* code, uint64_t generation, const uint8_t* data, uint32_t budget,
    uint32_t halts, Ae3MicroVuDescribeV1 describe, void* context, Ae3MicroVuFinalResultV1* result,
    uint64_t previousEpoch, uint64_t dirtyMask, uint64_t* returnedEpoch)
{
    const unsigned int saved = _mm_getcsr();
    const uint32_t status = ae3MicroVuRunFinalDirtyV1(*entry, code, generation, data, budget,
        halts, describe, context, *result, previousEpoch, dirtyMask, returnedEpoch);
    _mm_setcsr(saved);
    return status;
}
