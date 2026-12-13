#include "runtime/gs/ps2_gif_arbiter.h"
#include "gs_path1_arena_token.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace
{
    thread_local bool s_dispatchesPath2 = false;

    class PacketDispatch
    {
    public:
        explicit PacketDispatch(bool path2) noexcept : m_previous(s_dispatchesPath2)
        {
            s_dispatchesPath2 = path2;
        }
        ~PacketDispatch() { s_dispatchesPath2 = m_previous; }
        PacketDispatch(const PacketDispatch&) = delete;
        PacketDispatch& operator=(const PacketDispatch&) = delete;

    private:
        bool m_previous;
    };

    struct GifPrefix
    {
        size_t completeBytes;
        size_t missingBytes;
    };

    GifPrefix completeGifPrefix(const std::vector<uint8_t> &data)
    {
        size_t offset = 0u;
        while (offset < data.size())
        {
            const size_t available = data.size() - offset;
            if (available < 16u)
                return {offset, 16u - available};

            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data.data() + offset, sizeof(tagLo));
            const size_t nloop = static_cast<size_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58u) & 3u);
            const size_t encodedNreg = static_cast<size_t>((tagLo >> 60u) & 15u);
            const size_t nreg = encodedNreg == 0u ? 16u : encodedNreg;
            size_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
                payloadBytes = nloop * nreg * 16u;
            else if (flg == 1u) // REGLIST, padded to a quadword
                payloadBytes = (nloop * nreg * 8u + 15u) & ~size_t(15u);
            else if (flg == 2u) // IMAGE
                payloadBytes = nloop * 16u;
            else
                throw std::runtime_error("PATH2 GIF unsupported format=3");

            const size_t packetBytes = 16u + payloadBytes;
            if (packetBytes > available)
                return {offset, packetBytes - available};
            offset += packetBytes;
        }
        return {offset, 0u};
    }
}

bool ps2xGifArbiterDispatchesPath2() noexcept
{
    return s_dispatchesPath2;
}

GifArbiter::GifArbiter(ProcessPacketFn processFn)
    : m_processFn(std::move(processFn))
{
}

bool GifArbiter::isImagePacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return false;

    uint64_t tagLo = 0;
    std::memcpy(&tagLo, data, sizeof(tagLo));
    const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
    return flg == 2u;
}

void GifArbiter::submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl)
{
    if (!data || sizeBytes < 16 || !m_processFn)
        return;

    // Bestätigte PATH1-Arenapakete: PATH1 hat die höchste Priorität und wird vom
    // anschließenden drain() ohnehin zuerst und vollständig verarbeitet. Ohne
    // wartendes PATH1-Paket ist die direkte Verarbeitung dieselbe Reihenfolge,
    // nur ohne Warteschlangenkopie; andere Pfade bleiben für drain() in der Queue.
    if (pathId == GifPathId::Path1 && gs_path1_arena::current && !hasPending(GifPathId::Path1))
    {
        const PacketDispatch dispatch(false);
        m_processFn(data, sizeBytes);
        return;
    }

    // Only actual PATH2 payloads may complete a pending GIF tag. Keep the
    // original tag and bytes; following VIFcodes never enter this queue.
    if (pathId == GifPathId::Path2)
    {
        auto pending = std::find_if(m_queue.rbegin(), m_queue.rend(),
                                   [](const GifArbiterPacket &packet)
                                   { return packet.pathId == GifPathId::Path2; });
        if (pending != m_queue.rend())
        {
            const GifPrefix prefix = completeGifPrefix(pending->data);
            if (prefix.missingBytes != 0u)
            {
                const uint32_t appendBytes = static_cast<uint32_t>(
                    std::min<size_t>(prefix.missingBytes, sizeBytes));
                pending->data.insert(pending->data.end(), data, data + appendBytes);
                data += appendBytes;
                sizeBytes -= appendBytes;
                if (sizeBytes == 0u)
                    return;
                // A new tag uses this DIRECT's arbitration mode. The tag just
                // completed above retains its opening DIRECT/DIRECTHL mode.
            }
        }
    }

    GifArbiterPacket pkt;
    pkt.pathId = pathId;
    pkt.path2DirectHl = (pathId == GifPathId::Path2) && path2DirectHl;
    pkt.path3Image = (pathId == GifPathId::Path3) && isImagePacket(data, sizeBytes);
    pkt.data.resize(sizeBytes);
    std::memcpy(pkt.data.data(), data, sizeBytes);
    m_queue.push_back(std::move(pkt));
}

bool GifArbiter::hasPending(GifPathId pathId) const
{
    return std::any_of(m_queue.begin(), m_queue.end(),
                       [pathId](const GifArbiterPacket &packet) { return packet.pathId == pathId; });
}

void GifArbiter::drain()
{
    if (!m_processFn)
        return;

    // Consider only the first queued packet of each path. Comparing arbitrary
    // packets cannot preserve FIFO when DIRECTHL and DIRECT modes are mixed.
    for (;;)
    {
        const size_t absent = m_queue.size();
        size_t heads[3] = {absent, absent, absent};
        for (size_t i = 0u; i < m_queue.size(); ++i)
        {
            if (m_queue[i].data.empty())
                continue;
            const size_t path = pathPriority(m_queue[i].pathId) - 1u;
            if (heads[path] == absent)
                heads[path] = i;
        }

        size_t readyBytes[3] = {0u, 0u, 0u};
        for (size_t path = 0u; path < 3u; ++path)
        {
            if (heads[path] == absent)
                continue;
            const auto &packet = m_queue[heads[path]];
            readyBytes[path] = path == 1u
                                  ? completeGifPrefix(packet.data).completeBytes
                                  : packet.data.size();
        }

        size_t selectedPath = 3u;
        if (readyBytes[0] != 0u)
            selectedPath = 0u;
        else if (readyBytes[1] != 0u)
        {
            selectedPath = 1u;
            if (readyBytes[2] != 0u && m_queue[heads[1]].path2DirectHl &&
                m_queue[heads[2]].path3Image)
                selectedPath = 2u;
        }
        else if (readyBytes[2] != 0u)
            selectedPath = 2u;

        if (selectedPath == 3u)
            break;

        auto &packet = m_queue[heads[selectedPath]];
        const size_t bytes = readyBytes[selectedPath];
        {
            const PacketDispatch dispatch(packet.pathId == GifPathId::Path2);
            m_processFn(packet.data.data(), static_cast<uint32_t>(bytes));
        }
        packet.data.erase(packet.data.begin(), packet.data.begin() + bytes);
    }
    m_queue.erase(std::remove_if(m_queue.begin(), m_queue.end(),
                                 [](const GifArbiterPacket &packet) { return packet.data.empty(); }),
                  m_queue.end());
}

uint8_t GifArbiter::pathPriority(GifPathId id)
{
    return static_cast<uint8_t>(id);
}
