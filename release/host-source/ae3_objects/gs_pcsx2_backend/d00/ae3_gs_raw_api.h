#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Optional private module entry. The original gs_module_api.h is unchanged.
#include "gs_module_api.h"

enum
{
    AE3_GS_RAW_FINAL = 1u,
    AE3_GS_RAW_PREVIEW = 2u
};

typedef struct Ae3GsRawProgress
{
    uint32_t loops_remaining;
    uint32_t registers_per_loop;
    uint32_t register_index;
    uint32_t format;
    // Qword offset in THIS call, or UINT32_MAX. Preview before splitting at
    // SIGNAL/FINISH/LABEL or local-to-host TRXDIR; this entry does not publish
    // CPU GS registers or maintain the runtime wrapper's transfer/FIFO state.
    uint32_t first_boundary_qword;
    uint32_t boundary_count;
} Ae3GsRawProgress;

// Same Qword granularity as GSState::Transfer<3>. Tags are atomic 16-byte
// values; payloads may span calls. Non-Qword byte fragments are refused.
// FINAL requires the end of a tag payload. PREVIEW validates a copy of the
// actual current path and never calls Transfer or changes output GS state.
// Failure before Transfer leaves both GS and *progress unchanged. A renderer
// or device error AFTER Transfer starts is not a transaction rollback claim.
// The first committed raw call selects exclusive raw mode until reset/seed.
// Legacy ae3_gs_gif/image and committed raw calls cannot be mixed. PREVIEW
// selects no mode, and a legacy-selected mode refuses even a raw PREVIEW.
AE3_GS_API int ae3_gs_raw_stream(const uint8_t* bytes,uint32_t count,
                              uint32_t flags,Ae3GsRawProgress* progress);

#if defined(__cplusplus)
static_assert(sizeof(Ae3GsRawProgress)==24);
#endif
