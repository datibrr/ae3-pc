#pragma once
#include "../spu2/iop_spu2_pcm_fifo.h"
#include "ps2x/iop/research_failure.h"
#include <span>

namespace ps2x::iop::detail
{
    // Private optional capability. A true result transfers the complete copied
    // block to an independently owned output queue; false/throw transfers none.
    class IopSpu2PcmHost
    {
    public:
        using Frame = IopSpu2PcmFifo::Frame;
        virtual ~IopSpu2PcmHost() = default;
        [[nodiscard]] virtual bool submitSpu2Pcm(std::span<const Frame> frames, unsigned rate) = 0;
    };

    // IOP-owner thread only. The audio callback never touches this FIFO/RAM.
    // Peek before admission, commit only the complete accepted prefix. Neither
    // refusal nor an exception removes frames or advances guest/device time.
    inline size_t drainSpu2PcmToHost(IopSpu2PcmFifo &fifo, IopSpu2PcmHost &host,
                                   std::span<IopSpu2PcmFifo::Frame> scratch,
                                   unsigned blockLimit)
    {
        size_t accepted = 0u;
        for (unsigned block = 0u; block < blockLimit; ++block)
        {
            const size_t count = fifo.peek(scratch);
            if (count == 0u || !host.submitSpu2Pcm({scratch.data(), count}, 48000u))
                break;
            if (!fifo.consume(count))
                throw research::UnimplementedService("SPU2 PCM: FIFO changed during host admission");
            accepted += count;
        }
        return accepted;
    }
}
