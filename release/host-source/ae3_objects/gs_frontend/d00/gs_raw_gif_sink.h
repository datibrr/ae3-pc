#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Private opt-in capability. No public GS or GSRasterBackend layout changes.
#include "runtime/gs/gs_backend.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

inline bool gsRawGifRequested() noexcept
{
    // The child environment is fixed before startup. Never query it per packet.
    static const bool enabled = [] {
        const char* value = std::getenv("PS2X_RESEARCH_GS_RAW_GIF");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}

class GSRawGifSink
{
public:
    virtual ~GSRawGifSink() = default;
    virtual bool rawGifEnabled() const noexcept = 0;
    virtual void submitRawGif(const uint8_t* data, uint32_t size, bool final) = 0;
    virtual void observeRawTransfer(const GSTransferCommand& command) = 0;
    virtual void observeRawImage(uint32_t size) = 0;
};

inline std::atomic<uint64_t> gsRawGifBindingRevision{1u};

inline void gsInvalidateRawGifBinding() noexcept
{
    gsRawGifBindingRevision.fetch_add(1u, std::memory_order_relaxed);
}

inline GSRawGifSink* gsRawGifSink(GSRasterBackend* backend) noexcept
{
    if (!gsRawGifRequested()) return nullptr;
    // GS is embedded in PS2Runtime. Cache the capability without changing that
    // public layout. Construction/rebinding invalidates other threads' caches
    // too, so allocator address reuse cannot resurrect a destroyed sink.
    struct Binding
    {
        uint64_t revision = 0u;
        GSRasterBackend* backend = nullptr;
        GSRawGifSink* sink = nullptr;
    };
    static thread_local Binding binding;
    const uint64_t revision = gsRawGifBindingRevision.load(std::memory_order_relaxed);
    if (binding.revision != revision || binding.backend != backend)
    {
        auto* sink = dynamic_cast<GSRawGifSink*>(backend);
        binding = {revision, backend, sink && sink->rawGifEnabled() ? sink : nullptr};
    }
    return binding.sink;
}

inline void gsValidateCompleteRawGif(const uint8_t* data, uint32_t size)
{
    if (!data || size == 0u || (size & 15u) != 0u || size > 16u * 1024u * 1024u)
        throw std::runtime_error("GS raw: callback must contain bounded complete quadwords");
    uint64_t offset = 0u;
    while (offset < size)
    {
        if (size - offset < 16u)
            throw std::runtime_error("GS raw: truncated callback tag");
        uint64_t tag = 0u;
        std::memcpy(&tag, data + offset, sizeof(tag));
        offset += 16u;
        const uint64_t loops = tag & 0x7fffu;
        const uint32_t format = static_cast<uint32_t>((tag >> 58u) & 3u);
        if (((tag >> 46u) & 1u) != 0u && (loops == 0u || format != 0u))
            throw std::runtime_error("GS raw: inactive PRE differs in the old CPU shadow");
        uint64_t registers = (tag >> 60u) & 15u;
        if (registers == 0u) registers = 16u;
        uint64_t payload = 0u;
        if (format == 0u) payload = loops * registers * 16u;
        else if (format == 1u) payload = (loops * registers * 8u + 15u) & ~uint64_t{15};
        else if (format == 2u) payload = loops * 16u;
        else throw std::runtime_error("GS raw: IMAGE2 is not handled by the CPU shadow decoder");
        if (payload > size - offset)
            throw std::runtime_error("GS raw: incomplete external callback payload");
        if (format == 0u)
        {
            uint64_t descriptors = 0u;
            std::memcpy(&descriptors, data + offset - 8u, sizeof(descriptors));
            // Only active descriptor nibbles can name an A+D address.
            auto activeDescriptors = descriptors;
            bool hasAddressDescriptor = false;
            for (uint64_t lane = 0u; lane < registers; ++lane, activeDescriptors >>= 4u)
            {
                if ((activeDescriptors & 15u) == 14u)
                {
                    hasAddressDescriptor = true;
                    break;
                }
            }
            if (hasAddressDescriptor)
            {
                for (uint64_t word = 0u; word < loops * registers; ++word)
                    if (((descriptors >> ((word % registers) * 4u)) & 15u) == 14u)
                    {
                        uint64_t address = 0u;
                        std::memcpy(&address, data + offset + word * 16u + 8u, sizeof(address));
                        if ((address & 0x80u) != 0u)
                            throw std::runtime_error("GS raw: aliased A+D address lacks CPU-shadow parity");
                    }
            }
        }
        offset += payload;
    }
}

// The original CPU parser remains authoritative for its register, primitive,
// transfer and presentation shadows. Only owned raw prefixes reach the DLL.
class GSRawGifPacketScope
{
    GSRawGifSink& m_sink;
    const uint8_t* m_data;
    uint32_t m_size;
    uint32_t m_flushed = 0u;
    const void* m_owner;
    GSRawGifPacketScope* m_previous;
    inline static thread_local GSRawGifPacketScope* s_current = nullptr;

public:
    GSRawGifPacketScope(GSRawGifSink& sink, const void* owner, const uint8_t* data, uint32_t size)
        : m_sink(sink), m_data(data), m_size(size), m_owner(owner), m_previous(s_current)
    {
        // This must happen before PRE or any CPU shadow mutation.
        gsValidateCompleteRawGif(data, size);
        for (auto* current = s_current; current; current = current->m_previous)
            if (current->m_owner == owner)
                throw std::runtime_error("GS raw: reentrant packet for the same frontend");
        s_current = this;
    }
    GSRawGifPacketScope(const GSRawGifPacketScope&) = delete;
    ~GSRawGifPacketScope() { s_current = m_previous; }
    void flushThrough(uint32_t end)
    {
        if (end < m_flushed || end > m_size || (end & 15u) != 0u)
            throw std::logic_error("GS raw: invalid internal prefix boundary");
        if (end != m_flushed)
        {
            m_sink.submitRawGif(m_data + m_flushed, end - m_flushed, end == m_size);
            m_flushed = end;
        }
    }
    void beforeRegister(uint8_t reg, uint32_t end)
    {
        // Include the command itself, but no following quad, before CPU Sync
        // publishes SIGNAL/FINISH or BeginTransfer obtains local-to-host bytes.
        if (reg == GS_REG_SIGNAL || reg == GS_REG_FINISH || reg == GS_REG_LABEL ||
            reg == GS_REG_TRXDIR || reg == GS_REG_HWREG)
            flushThrough(end);
    }
    void finish() { flushThrough(m_size); }
};
