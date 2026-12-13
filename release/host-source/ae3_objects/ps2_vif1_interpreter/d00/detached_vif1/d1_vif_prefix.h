#pragma once

#include "runtime/ps2_memory.h"

namespace d1_batch
{
    using StartMscal = void (*)(void* owner, uint32_t pc, uint32_t top, uint32_t itop);

    // Only for a shape-checked prefix with a serialized VU1/GIF owner.
    // The supplied start callback returns after the VU1 program ends.
    void runVifPrefix(PS2Memory& memory, const uint8_t* bytes, uint32_t size,
                     VIFRegisters& workerRegisters, bool finalDbf,
                     StartMscal start, void* startOwner);
}
