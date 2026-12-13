#pragma once

#include "runtime/gs/gs_frontend.h"

struct GsTransferBinding
{
    GS& gs;

    void operator()(const uint8_t* bytes, uint32_t size) const
    {
        gs.processGIFPacket(bytes, size);
    }
};
