#include "../detached_vif1/d1_vif_prefix.h"
#include "research/ae3_frame_costs.h"
// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include <cstring>
#include <algorithm>
#include <limits>
#include <sstream>
#include "ps2x/iop/research_failure.h"
#include "research_vif1_suspend_owner.h"
#if defined(PS2X_VU1_DIRTY_WRITE_MASK)
#include "vu1_dirty_write_mask.h"
#endif

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>

namespace
{
    template <unsigned Components>
    void unpackMasked32Mode0(const uint8_t *source, uint8_t *vuData, uint32_t destVec,
        uint32_t count, const VIFRegisters &regs)
    {
        static_assert(Components == 2u || Components == 3u);
        static_assert(PS2_VU1_DATA_SIZE == 1024u * 16u);

        // With CL == WL == 1 the mask row and COL index stay at zero.
        const uint32_t mask = regs.mask;
        const __m128i selectors = _mm_set_epi32((mask >> 6u) & 3u, (mask >> 4u) & 3u,
                                              (mask >> 2u) & 3u, mask & 3u);
        const __m128i sourceLanes = _mm_set_epi32(0, Components == 3u ? -1 : 0, -1, -1);
        const __m128i sourceMask = _mm_and_si128(sourceLanes, _mm_cmpeq_epi32(selectors, _mm_setzero_si128()));
        const __m128i rowMask = _mm_cmpeq_epi32(selectors, _mm_set1_epi32(1));
        const __m128i colMask = _mm_cmpeq_epi32(selectors, _mm_set1_epi32(2));
        const __m128i writeMask = _mm_or_si128(sourceMask, _mm_or_si128(rowMask, colMask));

        const __m128i row = _mm_loadu_si128(reinterpret_cast<const __m128i *>(regs.row));
        int32_t columnValue;
        std::memcpy(&columnValue, &regs.col[0], sizeof(columnValue));
        const __m128i column = _mm_set1_epi32(columnValue);
        const __m128i constantLanes = _mm_or_si128(_mm_and_si128(rowMask, row), _mm_and_si128(colMask, column));

        for (uint32_t index = 0u; index < count; ++index)
        {
            auto *dest = reinterpret_cast<__m128i *>(vuData + destVec * 16u);
            const __m128i previous = _mm_loadu_si128(dest);
            __m128i input = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(source));
            if constexpr (Components == 3u)
            {
                int32_t z;
                // A V3 source occupies exactly 12 bytes, including on the last vector.
                std::memcpy(&z, source + 8u, sizeof(z));
                input = _mm_unpacklo_epi64(input, _mm_cvtsi32_si128(z));
            }
            const __m128i retained = _mm_andnot_si128(writeMask, previous);
            const __m128i replacement = _mm_or_si128(constantLanes, _mm_and_si128(sourceMask, input));
            _mm_storeu_si128(dest, _mm_or_si128(retained, replacement));
            source += Components * sizeof(uint32_t);
            destVec = (destVec + 1u) & 0x3ffu;
        }
    }
}
#endif


// Private CPP-only diagnostic; no class-layout or public-header change.
void ps2xResearchG4Observe(const void *, const char *, uint64_t, uint64_t, uint64_t, uint64_t,
                         const uint8_t *, uint32_t) noexcept;

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::DmaVif);
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        if (ps2x::iop::research::strictUnimplemented && (opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2u) & 3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 3u);
            if (vl != 0u)
            {
                std::ostringstream message;
                message << "VIF0 unsupported UNPACK command=0x" << std::hex << cmd
                        << " opcode=0x" << static_cast<uint32_t>(opcode)
                        << " vn=" << std::dec << static_cast<uint32_t>(vn)
                        << " vl=" << static_cast<uint32_t>(vl)
                        << " num=" << static_cast<uint32_t>(num)
                        << " imm=0x" << std::hex << imm
                        << " byte_offset=0x" << (pos - 4u);
                throw ps2x::iop::research::UnimplementedService(message.str());
            }
        }

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                    markVU0CodeModified();
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            if (ps2x::iop::research::strictUnimplemented)
            {
                const auto channel = m_ioRegisters.find(0x10008000u);
                const uint32_t chcr = channel == m_ioRegisters.end() ? 0u : channel->second;
                std::ostringstream message;
                message << "VIF0 unsupported command=0x" << std::hex << cmd
                        << " opcode=0x" << static_cast<uint32_t>(opcode)
                        << " channel=0x10008000 chcr=0x" << chcr
                        << " byte_offset=0x" << (pos - 4u)
                        << " pc=unavailable(memory-route)";
                throw ps2x::iop::research::UnimplementedService(message.str());
            }
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

namespace
{
    struct DetachedVifPrefix
    {
        PS2Memory& memory;
        VIFRegisters& registers;
        d1_batch::StartMscal start;
        void* startOwner;
        bool finalDbf;
    };

    thread_local DetachedVifPrefix* detachedVifPrefix = nullptr;

    class DetachedVifScope
    {
    public:
        explicit DetachedVifScope(DetachedVifPrefix& prefix)
        {
            if (detachedVifPrefix)
                throw std::logic_error("Nested detached VIF1 prefix");
            detachedVifPrefix = &prefix;
        }

        ~DetachedVifScope() { detachedVifPrefix = nullptr; }
        DetachedVifScope(const DetachedVifScope&) = delete;
        DetachedVifScope& operator=(const DetachedVifScope&) = delete;
    };
}

bool ps2xD1PrefixOwnsCurrentGsPacket() noexcept
{
    return detachedVifPrefix != nullptr;
}

void d1_batch::runVifPrefix(PS2Memory& memory, const uint8_t* bytes, uint32_t size,
                            VIFRegisters& registers, bool finalDbf,
                            StartMscal start, void* startOwner)
{
    if (!bytes || size == 0u || !start)
        throw std::logic_error("Invalid detached VIF1 prefix");
    DetachedVifPrefix prefix{memory, registers, start, startOwner, finalDbf};
    const DetachedVifScope scope(prefix);
    memory.processVIF1Data(bytes, size);
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (const auto* prefix = detachedVifPrefix)
    {
        if (&prefix->memory != this || !m_gifArbiter)
            throw std::logic_error("Detached VIF1 prefix has the wrong memory or GIF owner");
        const uint32_t consumed = consumeVif1Data(data, sizeBytes);
        if (consumed != sizeBytes || m_gifArbiter->hasPending(GifPathId::Path1)
            || m_gifArbiter->hasPending(GifPathId::Path2))
            throw ps2x::iop::research::UnimplementedService("Detached VIF1 prefix did not reach FLUSH");
        if (((prefix->registers.stat & (1u << 7)) != 0u) != prefix->finalDbf)
            throw ps2x::iop::research::UnimplementedService("Detached VIF1 final DBF disagreed with admission");
        prefix->registers.code = 0u; // Last of the six NOPs in the admitted tail.
        prefix->registers.num = 0u;
        return;
    }
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::DmaVif);
    if (sizeBytes == 0u)
        return;
    if (!data || m_vif1Processing)
        throw std::logic_error("Invalid or reentrant VIF1 input");
    if (m_vif1InputOffset != 0u)
    {
        m_vif1Input.erase(m_vif1Input.begin(), m_vif1Input.begin() + m_vif1InputOffset);
        m_vif1InputOffset = 0u;
    }
    if (sizeBytes > std::numeric_limits<uint32_t>::max() - m_vif1Input.size())
        throw std::length_error("VIF1 prepared input exceeds 32-bit range");
    m_vif1Input.insert(m_vif1Input.end(), data, data + sizeBytes);
    const uintptr_t observed = reinterpret_cast<uintptr_t>(data);
    const uintptr_t ram = reinterpret_cast<uintptr_t>(m_rdram);
    const uintptr_t scratch = reinterpret_cast<uintptr_t>(m_scratchpad);
    const bool inRam = m_rdram && observed >= ram && sizeBytes <= PS2_RAM_SIZE && observed - ram <= PS2_RAM_SIZE - sizeBytes;
    const bool inScratch = m_scratchpad && observed >= scratch && sizeBytes <= PS2_SCRATCHPAD_SIZE && observed - scratch <= PS2_SCRATCHPAD_SIZE - sizeBytes;
    ps2xResearchG4Observe(this, "vif_input", inRam ? 1u : inScratch ? 2u : 0u,
                         inRam ? observed - ram : inScratch ? observed - scratch : 0u,
                         m_vif1Input.size() - sizeBytes, 0u, data, sizeBytes);
    resumeVif1();
}

void PS2Memory::resumeVif1()
{
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::DmaVif);
    constexpr uint32_t interruptStall = 1u << 10; // VIS.
    if (m_vif1Processing || (vif1_regs.stat & interruptStall) != 0u)
        return;
    if (ps2x::iop::research::strictUnimplemented && m_vif1DmaAwaitingCompletion)
    {
        // This queue contains prepared DMA bytes beyond the current VIF wait,
        // not just the hardware FIFO. Keep its owner/offset/STR intact while
        // DMAC is held. Already running VU/PATH1 work remains independent.
        const auto control = m_ioRegisters.find(0x1000E000u);
        const auto enable = m_ioRegisters.find(0x1000F520u);
        if ((control != m_ioRegisters.end() && (control->second & 1u) == 0u) ||
            (enable != m_ioRegisters.end() && (enable->second & 0x10000u) != 0u))
        {
        research_vif1_suspend::Head head;
        if (m_vif1InputOffset <= m_vif1Input.size())
        {
            head.bytes = static_cast<uint32_t>(m_vif1Input.size() - m_vif1InputOffset);
            if (head.bytes >= 4u)
                std::memcpy(&head.word, m_vif1Input.data() + m_vif1InputOffset, sizeof(head.word));
        }
        head.stat = vif1_regs.stat;
        head.vuBusy = m_vu1BusyCallback && m_vu1BusyCallback();
        head.path1 = m_gifArbiter && m_gifArbiter->hasPending(GifPathId::Path1);
        head.path2 = m_gifArbiter && m_gifArbiter->hasPending(GifPathId::Path2);
        head.path3 = !m_pendingGifTransfers.empty() || !m_path3MaskedFifo.empty() ||
            (m_gifArbiter && m_gifArbiter->hasPending(GifPathId::Path3));
        research_vif1_suspend::observe(false, head);
            return;
        }
    }
    m_vif1Processing = true;
    try
    {
        m_vif1Waiting = false;
        vif1_regs.stat &= ~0x0Cu; // VEW/VGW are supplied by the actual wait condition.
        const uint32_t available = static_cast<uint32_t>(pendingVif1Bytes());
        if (available != 0u)
            m_vif1InputOffset += consumeVif1Data(m_vif1Input.data() + m_vif1InputOffset, available);
        if (m_vif1InputOffset == m_vif1Input.size())
        {
            m_vif1Input.clear();
            m_vif1InputOffset = 0u;
        }
        if (m_vif1DmaAwaitingCompletion && m_vif1Input.empty())
        {
            m_vif1DmaAwaitingCompletion = false;
            m_ioRegisters[0x10009020u] = 0u;
            completeDmacChannel(0x10009000u, 1u);
        }
    }
    catch (...)
    {
        m_vif1Processing = false;
        throw;
    }
    m_vif1Processing = false;
}

uint32_t PS2Memory::consumeVif1Data(const uint8_t *data, uint32_t sizeBytes)
{
    const auto* prefix = detachedVifPrefix;
    auto& registers = prefix ? prefix->registers : vif1_regs;
    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        if ((opcode & 0x60u) == 0x60u)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            if (ps2x::iop::research::strictUnimplemented && vl == 3u && vn != 3u)
            {
                std::ostringstream message;
                message << "VIF1 unsupported UNPACK command=0x" << std::hex << cmd
                        << " opcode=0x" << static_cast<uint32_t>(opcode)
                        << " vn=" << std::dec << static_cast<uint32_t>(vn)
                        << " vl=" << static_cast<uint32_t>(vl)
                        << " num=" << static_cast<uint32_t>(num)
                        << " imm=0x" << std::hex << imm
                        << " byte_offset=0x" << (pos - 4u);
                throw ps2x::iop::research::UnimplementedService(message.str());
            }
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = registers.cycle & 0xFFu;
            uint32_t wl = (registers.cycle >> 8) & 0xFFu;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            if (totalBytes > sizeBytes - pos)
                return pos - 4u;

            // UNPACK has payload but does not wait on a VU or GIF owner.
            registers.code = cmd;
            registers.num = num;
            if (irq && (registers.err & 1u) == 0u)
                registers.stat |= (1u << 11);

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (registers.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (m_vu1Data)
            {
#if defined(PS2X_VU1_DIRTY_WRITE_MASK)
                // The command may write even when a fill cycle consumes no source.
                ps2x::research::vu1::markVu1Unpack(this, m_vu1Data, vuAddr,
                    writeVectorCount, cl, wl);
#endif
                const uint8_t *srcBase = data + pos;
#if defined(_M_X64) || defined(__SSE2__)
                if (opcode == 0x7cu && cl == 0u && writeVectorCount <= wl &&
                    (registers.mask == 0x55555555u || registers.mask == 0xaaaaaaaau))
                {
                    // A source-free cycle with a uniform mask uses only ROW or COL.
                    // There is no column reset before the last write in this packet.
                    const bool useRow = registers.mask == 0x55555555u;
                    const __m128i tail = useRow
                        ? _mm_loadu_si128(reinterpret_cast<const __m128i *>(registers.row))
                        : _mm_set1_epi32(static_cast<int32_t>(registers.col[3]));
                    const uint32_t head = useRow ? 0u : std::min(writeVectorCount, 3u);
                    for (uint32_t index = 0u; index < head; ++index)
                    {
                        auto *dest = reinterpret_cast<__m128i *>(m_vu1Data + ((vuAddr + index) & 0x3ffu) * 16u);
                        _mm_storeu_si128(dest, _mm_set1_epi32(static_cast<int32_t>(registers.col[index])));
                    }
                    for (uint32_t index = head; index < writeVectorCount; ++index)
                    {
                        auto *dest = reinterpret_cast<__m128i *>(m_vu1Data + ((vuAddr + index) & 0x3ffu) * 16u);
                        _mm_storeu_si128(dest, tail);
                    }
                    continue;
                }
                if (maskEnable && cl == 1u && wl == 1u && vl == 0u && (vn == 1u || vn == 2u)
                    && (registers.mode & 3u) == 0u)
                {
                    if (vn == 1u)
                        unpackMasked32Mode0<2u>(srcBase, m_vu1Data, vuAddr, writeVectorCount, registers);
                    else
                        unpackMasked32Mode0<3u>(srcBase, m_vu1Data, vuAddr, writeVectorCount, registers);
                    pos += totalBytes;
                    continue;
                }
#endif
                if (!maskEnable && cl == 1u && wl == 1u && (registers.mode & 3u) == 0u
                    && ((vn == 3u && vl == 0u) || (vn == 1u && vl == 1u)))
                {
                    // The normal pending-input path owns a separate byte buffer.
                    // Keep the ordered general decoder if a direct caller overlaps VU data.
                    const auto sourceAddress = reinterpret_cast<uintptr_t>(srcBase);
                    const auto vuAddress = reinterpret_cast<uintptr_t>(m_vu1Data);
                    const bool separateInput = sourceAddress >= vuAddress
                        ? sourceAddress - vuAddress >= PS2_VU1_DATA_SIZE
                        : vuAddress - sourceAddress >= totalBytes;
                    if (separateInput)
                    {
                        static_assert(PS2_VU1_DATA_SIZE == 1024u * 16u);
                        if (vn == 3u)
                        {
                            const uint32_t first = std::min(writeVectorCount, 1024u - vuAddr);
                            std::memcpy(m_vu1Data + vuAddr * 16u, srcBase, first * 16u);
                            if (first != writeVectorCount)
                                std::memcpy(m_vu1Data, srcBase + first * 16u, (writeVectorCount - first) * 16u);
                        }
                        else
                        {
                            const uint32_t signBit = zeroExtend ? 0u : 0x8000u;
                            for (uint32_t index = 0u; index < writeVectorCount; ++index)
                            {
                                uint16_t packed[2];
                                std::memcpy(packed, srcBase + index * sizeof(packed), sizeof(packed));
                                // Extend only X and Y. Lanes Z and W retain their old values.
                                const uint32_t unpacked[2] = {
                                    (uint32_t(packed[0]) ^ signBit) - signBit,
                                    (uint32_t(packed[1]) ^ signBit) - signBit,
                                };
                                const uint32_t dest = (vuAddr + index) & 0x3ffu;
                                std::memcpy(m_vu1Data + dest * 16u, unpacked, sizeof(unpacked));
                            }
                        }
                        pos += totalBytes;
                        continue;
                    }
                }
                uint32_t srcIndex = 0u;
                uint32_t nextDest = vuAddr;
                uint32_t cyclePos = 0u;
                const bool fill = cl < wl;
                const uint32_t skip = fill ? 0u : cl - wl;
                const uint32_t mode = registers.mode & 3u;
                const bool addRow = (vl != 3u || vn != 3u) && (mode == 1u || mode == 2u);
                const bool updateRow = addRow && mode == 2u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const bool sourceAvailable = !fill || cyclePos < cl;
                    const uint32_t maskCycle = std::min(cyclePos, 3u);
                    const uint32_t destOff = nextDest * 16u;
                    ++nextDest;
                    // Advance even when the current write is skipped or takes the raw fallback.
                    if (++cyclePos == wl)
                    {
                        cyclePos = 0u;
                        nextDest += skip;
                    }
                    nextDest &= 0x3ffu;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: packed color-like format in a single 16-bit value.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = packed & 0x1Fu;
                        decompressed[1] = (packed >> 5) & 0x1Fu;
                        decompressed[2] = (packed >> 10) & 0x1Fu;
                        decompressed[3] = (packed >> 15) & 0x01u;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (registers.mode == 0u || registers.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    if (decoded && handledFormat && !maskEnable && !addRow)
                    {
                        // The decoder already preserved lanes absent from the source format.
                        std::memcpy(m_vu1Data + destOff, decompressed, sizeof(decompressed));
                        continue;
                    }

                    uint32_t selectors = maskEnable ? registers.mask >> (maskCycle * 8u) : 0u;
                    for (uint32_t field = 0u; field < 4u; ++field, selectors >>= 2u)
                    {
                        uint32_t maskSpec = selectors & 3u;

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (addRow)
                                {
                                    writeVal = writeVal + registers.row[field];
                                    if (updateRow)
                                        registers.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = registers.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = registers.col[maskCycle];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            pos += totalBytes;

            continue;
        }

        const bool waitsForVu = opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA ||
                                opcode == VIF_MSCAL || opcode == VIF_MSCALF || opcode == VIF_MSCNT || opcode == VIF_MPG;
        const bool waitsForGif12 = opcode == VIF_FLUSH || opcode == VIF_FLUSHA || opcode == VIF_MSCALF;
        const bool vuWait = waitsForVu && !prefix && m_vu1BusyCallback && m_vu1BusyCallback();
        const bool gifWait = (waitsForGif12 && m_gifArbiter &&
                              (m_gifArbiter->hasPending(GifPathId::Path1) || m_gifArbiter->hasPending(GifPathId::Path2))) ||
                             // Admission and the EE fence keep PATH3 idle in a detached prefix.
                             // Only the serial VIF path reads the EE-owned queues.
                             (opcode == VIF_FLUSHA && !prefix &&
                              ((!m_pendingGifTransfers.empty()) || !m_path3MaskedFifo.empty() ||
                               (m_gifArbiter && m_gifArbiter->hasPending(GifPathId::Path3))));
        if (vuWait || gifWait)
        {
            if (prefix)
                throw ps2x::iop::research::UnimplementedService("Detached VIF1 prefix stalled");
            m_vif1Waiting = true;
            if (vuWait)
                registers.stat |= 1u << 2; // VEW
            if (gifWait)
                registers.stat |= 1u << 3; // VGW
            return pos - 4u; // Keep the complete waiting command and its payload.
        }

        uint32_t payloadBytes = 0u;
        if (opcode == VIF_STMASK)
            payloadBytes = 4u;
        else if (opcode == VIF_STROW || opcode == VIF_STCOL)
            payloadBytes = 16u;
        else if (opcode == VIF_MPG)
            payloadBytes = (num == 0u ? 256u : static_cast<uint32_t>(num)) * 8u;
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
            payloadBytes = (imm == 0u ? 65536u : static_cast<uint32_t>(imm)) * 16u;
        if (payloadBytes > sizeBytes - pos)
            return pos - 4u;

        // Track most-recent command for VIFn_CODE emulation.
        registers.code = cmd;
        registers.num = num;
        if (irq && opcode != VIF_MARK && (registers.err & 1u) == 0u)
            registers.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            registers.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            registers.ofst = imm & 0x3FFu;
            registers.tops = registers.base & 0x3FFu;
            registers.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            registers.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            registers.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            registers.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            registers.mark = imm;
            registers.stat |= (1u << 6); // MRK
            if (irq && (registers.err & 1u) == 0u) // ERR.MII suppresses I-bit IRQs.
            {
                if ((registers.stat & (1u << 13)) == 0u) // ER1
                    registers.stat |= (1u << 11); // INT
                // Latch after MARK/MRK commit, independently of I_MASK.
                // MARK is exempt from the persistent VIS interrupt stall.
                m_ioRegisters[0x1000F000u] |= 1u << 5;
            }
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            if (irq && (registers.err & 1u) == 0u)
            {
                // The FLUSH wait has resolved. Latch the EE interrupt and
                // leave subsequent commands queued until VIF1_FBRST.STC.
                registers.stat |= 1u << 10; // VIS.
                m_ioRegisters[0x1000F000u] |= 1u << 5;
                return pos;
            }
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = registers.tops & 0x3FFu;
            const uint32_t runItop = registers.itops & 0x3FFu;
            registers.top = runTop;
            registers.itop = runItop;

            const bool dbf = (registers.stat & (1u << 7)) != 0u;
            if (dbf)
                registers.tops = registers.base & 0x3FFu;
            else
                registers.tops = (registers.base + registers.ofst) & 0x3FFu;
            registers.stat ^= (1u << 7); // toggle DBF

            if (prefix)
            {
                prefix->start(prefix->startOwner, startPC, runTop, runItop);
                continue;
            }
            if (ps2x::iop::research::strictUnimplemented && (!m_vu1MscalCallback || !m_vu1BusyCallback))
                throw ps2x::iop::research::UnimplementedService("VIF1 MSCAL without a bound VU1 execution owner");
            if (m_vu1MscalCallback)
            {
                ps2xResearchG4Observe(this, "vif_start_request", cmd, (uint64_t(runTop) << 32u) | runItop,
                                     sizeBytes, pos - 4u, nullptr, 0u);
                m_vu1MscalCallback(startPC, runTop, runItop);
            }
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = registers.tops & 0x3FFu;
            const uint32_t runItop = registers.itops & 0x3FFu;
            registers.top = runTop;
            registers.itop = runItop;

            const bool dbf = (registers.stat & (1u << 7)) != 0u;
            if (dbf)
                registers.tops = registers.base & 0x3FFu;
            else
                registers.tops = (registers.base + registers.ofst) & 0x3FFu;
            registers.stat ^= (1u << 7); // toggle DBF

            if (ps2x::iop::research::strictUnimplemented && (!m_vu1MscntCallback || !m_vu1BusyCallback))
                throw ps2x::iop::research::UnimplementedService("VIF1 MSCNT without a bound VU1 execution owner");
            if (m_vu1MscntCallback)
            {
                ps2xResearchG4Observe(this, "vif_start_request", cmd, (uint64_t(runTop) << 32u) | runItop,
                                     sizeBytes, pos - 4u, nullptr, 0u);
                m_vu1MscntCallback(runTop, runItop);
            }
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            registers.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(registers.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(registers.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (m_vu1Code && destAddr < PS2_VU1_CODE_SIZE && mpgBytes > 0)
            {
                uint32_t copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU1_CODE_SIZE)
                    copyBytes = PS2_VU1_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);
                    markVU1CodeModified();
                    ps2xResearchG4Observe(this, "vif_mpg_committed", cmd, destAddr, sizeBytes, pos - 4u,
                                         data + pos, copyBytes);
                }
            }
            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (qwCount > availableQw)
                qwCount = availableQw;

            if (qwCount > 0)
            {
                const bool directHl = (opcode == VIF_DIRECTHL);
                // GIF continuation is assembled from DIRECT payloads by the arbiter.
                submitGifPacket(GifPathId::Path2, data + pos, qwCount * 16, true, directHl);

            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else
        {
            if (ps2x::iop::research::strictUnimplemented)
            {
                std::ostringstream message;
                message << "VIF1 unsupported command=0x" << std::hex << cmd;
                throw ps2x::iop::research::UnimplementedService(message.str());
            }
            continue;
        }
    }
    return pos;
}

