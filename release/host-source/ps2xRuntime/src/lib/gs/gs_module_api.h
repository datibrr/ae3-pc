#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Private module ABI; no PCSX2 or runtime C++ types cross the DLL boundary.
#include <stdint.h>
#if defined(__cplusplus)
#define AE3_GS_C extern "C"
#else
#define AE3_GS_C
#endif
#if defined(AE3_GS_MODULE_BUILD)
#define AE3_GS_API AE3_GS_C __declspec(dllexport)
#else
#define AE3_GS_API AE3_GS_C
#endif
AE3_GS_API const char* ae3_gs_error(void);
AE3_GS_API int ae3_gs_create(const char* resource_root, const char* scratch_root);
AE3_GS_API int ae3_gs_close(void);
AE3_GS_API int ae3_gs_reset(void);
AE3_GS_API int ae3_gs_seed(const uint8_t* vram,uint32_t vram_bytes,const uint8_t* clut,uint32_t clut_bytes,const uint8_t* cbp,uint32_t cbp_bytes);
AE3_GS_API int ae3_gs_gif(const uint8_t* packets,uint32_t bytes,uint32_t explicit_clut);
AE3_GS_API int ae3_gs_image(const uint8_t* bytes,uint32_t count);
AE3_GS_API int ae3_gs_write_pixel(uint32_t psm,uint32_t base,uint32_t bw,uint32_t x,uint32_t y,uint32_t value);
AE3_GS_API int ae3_gs_read_pixel(uint32_t psm,uint32_t base,uint32_t bw,uint32_t x,uint32_t y,uint32_t* value);
AE3_GS_API int ae3_gs_device_info(uint32_t* vendor,uint32_t* device,uint32_t* software,char* name,uint32_t name_capacity);
AE3_GS_API int ae3_gs_flush(void);
AE3_GS_API int ae3_gs_finish(void);
AE3_GS_API int ae3_gs_snapshot(uint8_t* vram,uint32_t bytes);
AE3_GS_API int ae3_gs_fifo(uint8_t* bytes,uint32_t count);
AE3_GS_API int ae3_gs_set_pcrtc(uint64_t pmode,uint64_t smode2,uint64_t dispfb1,uint64_t display1,uint64_t dispfb2,uint64_t display2,uint64_t bgcolor);
// Field order follows GSRegisters except vsyncTick: PMODE,SMODE1,SMODE2,
// SRFSH,SYNCH1,SYNCH2,SYNCV,DISPFB1,DISPLAY1,DISPFB2,DISPLAY2,EXTBUF,
// EXTDATA,EXTWRITE,BGCOLOR,CSR,IMR,BUSDIR,SIGLBLID. Plain scalar values only.
AE3_GS_API int ae3_gs_crt_hint(uint32_t known,uint32_t mode,uint32_t interlaced,uint32_t frame_mode);
AE3_GS_API int ae3_gs_privileged(const uint64_t* values,uint32_t count);
// Explicit frame result: 0 error; 1 composed output; 2 original VSync blank
// (`!Merge` or no Current texture). BLANK carries no synthetic/CPU surface.
enum { AE3_GS_FRAME_BLANK=2 };
AE3_GS_API int ae3_gs_frame(uint32_t field);
// rgba=null/capacity=0 queries exact composed size without allocating/copying.
AE3_GS_API int ae3_gs_presentation(uint8_t* rgba,uint32_t capacity,uint32_t* width,uint32_t* height);
AE3_GS_API int ae3_gs_clut_state(uint8_t* clut,uint32_t clut_bytes,uint8_t* cbp,uint32_t cbp_bytes);
// Research-only observations used to prove that a download reads GPU targets.
AE3_GS_API int ae3_gs_cpu_word(uint32_t byte_offset,uint32_t* value);
AE3_GS_API int ae3_gs_research_counters(uint64_t* draw_calls,uint64_t* readbacks);
