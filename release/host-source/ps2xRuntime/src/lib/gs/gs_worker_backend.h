#pragma once

// Private L1 factory. No game header, GS member, or backend vtable changes.
#include "runtime/gs/gs_backend.h"
#include <cstddef>
#include <memory>

std::unique_ptr<GSRasterBackend> makeGsWorkerBackend(std::unique_ptr<GSRasterBackend> backend,
                                                  size_t maxCommands = 256u,
                                                  size_t maxUploadBytes = 32u * 1024u * 1024u);
std::unique_ptr<GSRasterBackend> maybeUseGsWorkerBackend(std::unique_ptr<GSRasterBackend> backend);
// Explicit private shutdown fence for isolated probes; destructor also joins.
void closeGsWorkerBackend(GSRasterBackend &backend);
