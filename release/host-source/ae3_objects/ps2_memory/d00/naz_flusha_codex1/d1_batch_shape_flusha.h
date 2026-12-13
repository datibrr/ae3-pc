#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace d1_batch
{
    // MpgShape is appended so the existing numeric values stay unchanged.
    enum class Reject { None, Size, Tail, Irq, Opcode, UnpackShape, Truncated, GifShape, GifRegister, MpgShape,
                        FlushaShape };

    // VU1 micro memory is 16 KiB; MPG writes NUM 64-bit words at IMM*8.
    constexpr uint32_t kVu1CodeBytes = 16u * 1024u;

    struct Admission
    {
        Reject reject;
        size_t prefixBytes;
        bool finalDbf = false;
    };

    template <typename T>
    T read(const uint8_t* bytes) noexcept
    {
        T word;
        std::memcpy(&word, bytes, sizeof(word));
        return word;
    }

    inline bool capturedDrawRegister(uint8_t address) noexcept
    {
        switch (address)
        {
        case 0x00: case 0x01: case 0x03: case 0x05: case 0x06: case 0x08: case 0x0d:
        case 0x14: case 0x16: case 0x18: case 0x1a: case 0x34: case 0x36: case 0x3f:
        case 0x40: case 0x42: case 0x45: case 0x46: case 0x47: case 0x4a: case 0x4c: case 0x4e:
            return true;
        default:
            return false;
        }
    }

    struct GifRegisterRejection
    {
        uint8_t address = 0xffu;
        uint64_t value = 0u;
        uint32_t setup = 0u;
        bool armed = false;
    };

    // PATH2 can place an IMAGE tag in one DIRECT and its entire payload in
    // later DIRECTs. Track the outstanding quadwords through both cases.
    class Path2Shape
    {
    public:
        Path2Shape(GifRegisterRejection *rejection, bool allowContext2, bool allowLocalCopy) noexcept
            : m_rejection(rejection), m_allowContext2(allowContext2), m_allowLocalCopy(allowLocalCopy) {}

        Reject consume(std::span<const uint8_t> bytes) noexcept
        {
            if (bytes.size() & 15u)
                return Reject::GifShape;
            while (!bytes.empty())
            {
                if (m_pending == 0)
                {
                    const auto tag = read<uint64_t>(bytes.data());
                    m_regs = read<uint64_t>(bytes.data() + 8);
                    bytes = bytes.subspan(16);
                    const auto loops = static_cast<uint32_t>(tag & 0x7fffu);
                    m_atEop = (tag & 0x8000u) != 0;
                    m_mode = static_cast<uint32_t>((tag >> 58) & 3u);
                    m_nreg = static_cast<uint32_t>(tag >> 60);
                    if (m_nreg == 0)
                        m_nreg = 16;
                    m_packetEntry = 0;
                    if (m_mode == 0)
                    {
                        m_pending = loops * m_nreg;
                        m_adMask = 0;
                        for (uint32_t reg = 0; reg < m_nreg; ++reg)
                            if (((m_regs >> (reg * 4)) & 15u) == 14)
                                m_adMask |= 1u << reg;
                    }
                    else if (m_mode == 1)
                    {
                        for (uint32_t reg = 0; loops && reg < m_nreg; ++reg)
                            if (((m_regs >> (reg * 4)) & 15u) == 14)
                                return Reject::GifShape;
                        m_pending = (loops * m_nreg + 1) / 2;
                    }
                    else
                    {
                        if (m_mode != 2 || loops == 0 || (!m_uploadArmed && m_splitQwords == 0))
                            return Reject::GifShape;
                        if (m_splitQwords != 0)
                        {
                            if (loops > m_splitQwords)
                                return Reject::GifShape;
                            m_splitQwords -= loops;
                        }
                        else if (m_destinationPsm == 0x13 && loops == 0x7fff && m_declaredQwords > loops)
                        {
                            // PSMT8 has one transfer byte per pixel. An IMAGE tag with the
                            // maximum NLOOP can leave a bounded continuation of this upload.
                            m_splitQwords = m_declaredQwords - loops;
                        }
                        m_uploadArmed = false;
                        m_pending = loops;
                    }
                }

                const auto count = std::min(m_pending, static_cast<uint32_t>(bytes.size() / 16));
                if (m_mode == 0 && m_adMask)
                {
                    for (uint32_t entry = 0; entry < count; ++entry)
                    {
                        const bool addressAndData = (m_adMask & (1u << m_packetEntry)) != 0;
                        if (++m_packetEntry == m_nreg)
                            m_packetEntry = 0;
                        if (!addressAndData)
                            continue;
                        const auto* pair = bytes.data() + entry * 16;
                        const auto address = pair[8];
                        // These context-2 drawing registers have context-1
                        // counterparts already admitted by the same worker.
                        const bool context2State = address == 0x19u || address == 0x41u ||
                            address == 0x48u || address == 0x4du || address == 0x4fu;
                        if (capturedDrawRegister(address) || (m_allowContext2 && context2State))
                            continue;
                        // Allow only a fully described host-to-local upload.
                        if (address >= 0x50 && address <= 0x52)
                        {
                            if (m_splitQwords != 0)
                                return rejectRegister(pair);
                            m_setup |= 1u << (address - 0x50);
                            const auto value = read<uint64_t>(pair);
                            if (address == 0x50)
                                m_destinationPsm = static_cast<uint32_t>((value >> 56) & 0x3fu);
                            if (address == 0x52)
                            {
                                const auto width = static_cast<uint32_t>(value & 0xfffu);
                                const auto height = static_cast<uint32_t>((value >> 32) & 0xfffu);
                                m_declaredQwords = (width * height + 15u) / 16u;
                            }
                        }
                        else if (address == 0x53)
                        {
                            const auto direction = read<uint64_t>(pair);
                            const bool localCopy = m_allowLocalCopy && direction == 2u;
                            if ((!localCopy && (direction & 3u) != 0u)
                                || m_setup != 7 || m_uploadArmed || (localCopy && m_splitQwords != 0))
                                return rejectRegister(pair);
                            m_setup = 0;
                            m_uploadArmed = !localCopy;
                        }
                        else
                            return rejectRegister(pair);
                    }
                }
                bytes = bytes.subspan(count * 16);
                m_pending -= count;
            }
            return Reject::None;
        }

        bool complete() const noexcept
        {
            return m_pending == 0 && m_atEop && m_setup == 0 && !m_uploadArmed && m_splitQwords == 0;
        }

    private:
        Reject rejectRegister(const uint8_t *pair) noexcept
        {
            if (m_rejection)
                *m_rejection = {pair[8], read<uint64_t>(pair), m_setup, m_uploadArmed};
            return Reject::GifRegister;
        }

        GifRegisterRejection *m_rejection;
        bool m_allowContext2;
        bool m_allowLocalCopy;
        uint32_t m_pending = 0;
        uint32_t m_nreg = 0;
        uint32_t m_mode = 0;
        uint32_t m_packetEntry = 0;
        uint32_t m_adMask = 0;
        uint32_t m_setup = 0;
        uint32_t m_destinationPsm = 0;
        uint32_t m_declaredQwords = 0;
        uint32_t m_splitQwords = 0;
        uint64_t m_regs = 0;
        bool m_atEop = false;
        bool m_uploadArmed = false;
    };

    // allowMpg admits VIF1 MPG only for presets whose chains were compared with the serial path.
    // allowFlusha admits only the exact FLUSHA word 0x13000000 after a complete PATH2 packet (EOP, nothing pending).
    inline Admission inspect(std::span<const uint8_t> chain, bool initialDbf = false, bool allowMpg = false,
                             bool allowFlusha = false,
                             GifRegisterRejection *rejection = nullptr, bool allowContext2 = false, bool allowLocalCopy = false) noexcept
    {
        constexpr size_t tailBytes = 32;
        constexpr size_t maximumBytes = 8u * 1024u * 1024u;
        if (chain.size() <= tailBytes || chain.size() > maximumBytes || (chain.size() & 3u))
            return {Reject::Size, 0};

        const auto prefix = chain.first(chain.size() - tailBytes);
        const auto* tail = chain.data() + prefix.size();
        if (read<uint32_t>(tail) != 0x11000000u || read<uint32_t>(tail + 4) != 0x87002000u
            || std::any_of(tail + 8, tail + tailBytes, [](uint8_t byte) { return byte != 0; }))
            return {Reject::Tail, 0};

        Path2Shape path2(rejection, allowContext2, allowLocalCopy);
        uint32_t cl = 0;
        uint32_t wl = 0;
        bool sawStart = false;
        bool dbf = initialDbf;
        auto remaining = prefix;
        while (!remaining.empty())
        {
            const auto word = read<uint32_t>(remaining.data());
            remaining = remaining.subspan(4);
            if ((word & 0x80000000u) != 0)
                return {Reject::Irq, 0};
            const auto opcode = word >> 24;
            const auto imm = word & 0xffffu;
            uint32_t size = 0;
            switch (opcode)
            {
            case 0x00: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11:
                break;
            case 0x01:
                cl = imm & 0xffu;
                wl = std::max(1u, imm >> 8);
                break;
            case 0x02: // OFFSET restarts the VIF double-buffer sequence.
                dbf = false;
                break;
            case 0x14:
                sawStart = true;
                dbf = !dbf;
                break;
            case 0x20:
                size = 4;
                break;
            case 0x30: case 0x31:
                size = 16;
                break;
            case 0x50:
                size = (imm ? imm : 65536u) * 16;
                break;
            case 0x13:
                // FLUSHA: without the preset the old Opcode rejection and the serial path stay unchanged.
                if (!allowFlusha)
                    return {Reject::Opcode, 0};
                // Exact word only (no IMM/NUM bits) and only at a PATH2 packet boundary, so the detached prefix
                // has no outstanding PATH2 data at this point.
                if (word != 0x13000000u || !path2.complete())
                    return {Reject::FlushaShape, 0};
                break;
            case 0x4a:
            {
                // Without the preset MPG keeps the old Opcode rejection and the serial path.
                if (!allowMpg)
                    return {Reject::Opcode, 0};
                const auto num = (word >> 16) & 0xffu;
                const uint32_t mpgBytes = (num ? num : 256u) * 8u;
                const auto payload = static_cast<size_t>(remaining.data() - prefix.data());
                // Conservative: 64-bit aligned payload, start address inside VU1 micro memory and no
                // wrap or clamp at its end (the serial interpreter would clamp; such chains stay serial).
                const uint64_t start = static_cast<uint64_t>(imm) * 8u;
                if ((payload & 7u) != 0u || start >= kVu1CodeBytes || start + mpgBytes > kVu1CodeBytes)
                    return {Reject::MpgShape, 0};
                size = mpgBytes;
                break;
            }
            default:
            {
                static constexpr uint8_t vectorBytes[] = {4, 2, 1, 0, 8, 4, 2, 0, 12, 6, 3, 0, 16, 8, 4, 2};
                if (opcode < 0x60)
                    return {Reject::Opcode, 0};
                const auto stride = vectorBytes[opcode & 15u];
                if (!wl || !stride)
                    return {Reject::UnpackShape, 0};
                const auto num = (word >> 16) & 0xffu;
                uint32_t count = num ? num : 256u;
                if (cl < wl)
                    count = (count / wl) * cl + std::min(count % wl, cl);
                size = (count * stride + 3u) & ~3u;
                break;
            }
            }
            if (size > remaining.size())
                return {Reject::Truncated, 0};
            if (opcode == 0x50)
            {
                const auto result = path2.consume(remaining.first(size));
                if (result != Reject::None)
                    return {result, 0};
            }
            remaining = remaining.subspan(size);
        }
        if (!sawStart || !path2.complete())
            return {Reject::GifShape, 0};
        return {Reject::None, prefix.size(), dbf};
    }
}
