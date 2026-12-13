// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "iop_sio2.h"
#include <cstdio>

namespace ps2x::iop::detail
{
    // Private diagnostics. Metadata is an observation of the active IOP CPU;
    // pc/ra/s0 are not asserted to be a reconstructed driver identity.
    struct IopSio2WireContext
    {
        uint64_t cycle = 0u;
        int owner = 0;
        uint32_t pc = 0u, ra = 0u, sp = 0u, a0 = 0u, s0 = 0u;
        bool cpuKnown = false, irqContext = false;
    };

    struct IopSio2WireTrace
    {
        static constexpr uint32_t kLimit = 4096u;
        bool enabled = false;
        uint64_t epoch = 0u, dropped = 0u;
        uint32_t records = 0u, imports = 0u;
        uint64_t importsDropped = 0u;

        void finish(const char *reason, const IopSio2WireContext &context) const noexcept
        {
            if (!enabled) return;
            std::fprintf(stderr, "[iop:sio2-wire] event=summary reason=%s epoch=%llu records=%u dropped=%llu cycle=%llu owner=%d imports=%u imports_dropped=%llu\n",
                reason, static_cast<unsigned long long>(epoch), records,
                static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(context.cycle), context.owner, imports, static_cast<unsigned long long>(importsDropped));
        }

        void reset(const IopSio2WireContext &context) noexcept
        {
            if (!enabled) return;
            finish("reset", context);
            ++epoch; records = 0u; dropped = 0u; imports = 0u; importsDropped = 0u;
        }

        void emitImport(uint16_t ordinal, uint16_t version, const IopSio2WireContext &context) noexcept
        {
            if (!enabled) return;
            if (imports == kLimit)
            {
                if (importsDropped++ == 0u)
                    std::fprintf(stderr, "[iop:sio2-wire] event=import_limit epoch=%llu imports=%u\n",
                        static_cast<unsigned long long>(epoch), imports);
                return;
            }
            ++imports;
            std::fprintf(stderr,
                "[iop:sio2-wire] event=import epoch=%llu import=%u ordinal=%u version=0x%x cycle=%llu owner=%d cpu_known=%u"
                " irq_context=%u pc=0x%x ra=0x%x sp=0x%x a0=0x%x s0=0x%x\n",
                static_cast<unsigned long long>(epoch), imports, ordinal, version,
                static_cast<unsigned long long>(context.cycle), context.owner, context.cpuKnown ? 1u : 0u,
                context.irqContext ? 1u : 0u, context.pc, context.ra, context.sp, context.a0, context.s0);
        }

        void emit(const IopSio2::WireEvent &event, const IopSio2WireContext &context) noexcept
        {
            if (!enabled) return;
            if (records == kLimit)
            {
                if (dropped++ == 0u)
                    std::fprintf(stderr, "[iop:sio2-wire] event=limit epoch=%llu records=%u\n",
                        static_cast<unsigned long long>(epoch), records);
                return;
            }
            ++records;
            const auto hex = [](const auto &bytes, size_t count, char *out) noexcept
            {
                constexpr char digits[] = "0123456789abcdef";
                for (size_t i = 0u; i < count; ++i)
                { out[2u*i] = digits[bytes[i] >> 4u]; out[2u*i+1u] = digits[bytes[i] & 15u]; }
                out[2u*count] = '\0';
            };
            char tx[43], rx[43], before[17], after[17];
            hex(event.tx, std::min<size_t>(event.length, event.tx.size()), tx);
            hex(event.rx, std::min(event.replyBytes, event.rx.size()), rx);
            hex(event.before, event.before.size(), before); hex(event.after, event.after.size(), after);
            std::fprintf(stderr,
                "[iop:sio2-wire] event=packet epoch=%llu record=%u cycle=%llu owner=%d cpu_known=%u irq_context=%u"
                " pc=0x%x ra=0x%x sp=0x%x a0=0x%x s0=0x%x port=%u descriptor_index=%u send3=0x%x send1=0x%x send2=0x%x ctrl=0x%x"
                " length=%u failed=%u tx=%s rx=%s rx_bytes=%llu recv1=0x%x fifo_before=%llu fifo_after=%llu before=%s after=%s\n",
                static_cast<unsigned long long>(epoch), records, static_cast<unsigned long long>(context.cycle), context.owner,
                context.cpuKnown ? 1u : 0u, context.irqContext ? 1u : 0u, context.pc, context.ra, context.sp, context.a0, context.s0,
                event.descriptor & 1u, event.index, event.descriptor, event.send1, event.send2, event.ctrl,
                event.length, event.failed ? 1u : 0u, tx, rx, static_cast<unsigned long long>(event.replyBytes), event.recv1,
                static_cast<unsigned long long>(event.fifoBefore), static_cast<unsigned long long>(event.fifoAfter), before, after);
        }
    };
}
