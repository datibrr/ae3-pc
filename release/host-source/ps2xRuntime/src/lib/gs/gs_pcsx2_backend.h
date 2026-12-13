#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/gs/gs_backend.h"
#include <memory>

// Private, research-only opt-in. The returned hardware backend always uses the
// existing worker: creation, commands and destruction share one owning thread.
struct GSRegisters;
std::unique_ptr<GSRasterBackend> maybeUsePcsx2GsBackend(std::unique_ptr<GSRasterBackend> backend,const GSRegisters* registers=nullptr);
