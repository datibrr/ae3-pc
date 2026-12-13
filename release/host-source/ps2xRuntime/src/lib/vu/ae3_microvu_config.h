// Build configuration of the microVU shadow diagnostic / adapter (CLAUDE2, 12.11.2026).
// Compile-time only: the guest harness passes no environment. Two builds differ in
// this file alone. The engine DLL stays local (microVU is GPL-3.0-or-later).
#pragma once
#include "ae3_module_path.h"
#define AE3_MICROVU_DLL_NAME L"ae3_microvu.dll"
#define AE3_MICROVU_DLL_PATH ae3::modulePathText(AE3_MICROVU_DLL_NAME)
#define AE3_MICROVU_DLL_WPATH ae3::modulePathW(AE3_MICROVU_DLL_NAME)
#define AE3_MICROVU_DLL_BYTES 436736u
#define AE3_MICROVU_DLL_SHA256 "bf6793b7d599191fddfeea234034baa57ff47851bd9316fb7ab065ca66efe8da"
// 0: diagnostic, the interpreter runs every program. 1: adapter replays programs
// whose prediction passed every start check.
#define AE3_MICROVU_ADAPTER_BUILD 1
// Production: retain acceptance checks and fail-loud paths.
#define AE3_MICROVU_DIAGNOSTICS 0
