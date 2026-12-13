#include "research/ae3_frame_costs.h"
// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include <cstring>
#include <algorithm>
#include <limits>
#include <sstream>
#include "ps2x/iop/research_failure.h"
#include "research_vif1_suspend_owner.h"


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

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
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
    if (m_vif1Processing)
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

        if (ps2x::iop::research::strictUnimplemented && (opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2u) & 3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 3u);
            if (vl == 3u && vn != 3u)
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
        }

        const bool waitsForVu = opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA ||
                                opcode == VIF_MSCAL || opcode == VIF_MSCALF || opcode == VIF_MSCNT || opcode == VIF_MPG;
        const bool waitsForGif12 = opcode == VIF_FLUSH || opcode == VIF_FLUSHA || opcode == VIF_MSCALF;
        const bool vuWait = waitsForVu && m_vu1BusyCallback && m_vu1BusyCallback();
        const bool gifWait = (waitsForGif12 && m_gifArbiter &&
                              (m_gifArbiter->hasPending(GifPathId::Path1) || m_gifArbiter->hasPending(GifPathId::Path2))) ||
                             (opcode == VIF_FLUSHA &&
                              ((!m_pendingGifTransfers.empty()) || !m_path3MaskedFifo.empty() ||
                               (m_gifArbiter && m_gifArbiter->hasPending(GifPathId::Path3))));
        if (vuWait || gifWait)
        {
            m_vif1Waiting = true;
            if (vuWait)
                vif1_regs.stat |= 1u << 2; // VEW
            if (gifWait)
                vif1_regs.stat |= 1u << 3; // VGW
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
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint32_t vn = (opcode >> 2u) & 3u;
            const uint32_t vl = opcode & 3u;
            const uint32_t bits = vl == 0u ? 32u : vl == 1u ? 16u : vl == 2u ? 8u : (vn == 3u ? 4u : 16u);
            const uint32_t vectorBytes = (vl == 3u && vn == 3u) ? 2u : ((vn + 1u) * bits + 7u) / 8u;
            uint32_t count = num == 0u ? 256u : static_cast<uint32_t>(num);
            const uint32_t cl = vif1_regs.cycle & 0xFFu;
            const uint32_t wl = std::max<uint32_t>(1u, (vif1_regs.cycle >> 8u) & 0xFFu);
            if (cl < wl)
                count = (count / wl) * cl + std::min<uint32_t>(count % wl, cl);
            payloadBytes = (count * vectorBytes + 3u) & ~3u;
        }
        if (payloadBytes > sizeBytes - pos)
            return pos - 4u;

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq && opcode != VIF_MARK && (vif1_regs.err & 1u) == 0u)
            vif1_regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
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
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            if (irq && (vif1_regs.err & 1u) == 0u) // ERR.MII suppresses I-bit IRQs.
            {
                if ((vif1_regs.stat & (1u << 13)) == 0u) // ER1
                    vif1_regs.stat |= (1u << 11); // INT
                // Latch after MARK/MRK commit, independently of I_MASK.
                // MARK is exempt from the persistent VIS interrupt stall.
                m_ioRegisters[0x1000F000u] |= 1u << 5;
            }
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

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
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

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
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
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
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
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
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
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

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (m_vu1Data && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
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
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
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

            if (pos > sizeBytes)
                break;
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

