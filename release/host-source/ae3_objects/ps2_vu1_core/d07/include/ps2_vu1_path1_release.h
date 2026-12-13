#pragma once
// SOL3 26.11.2026: gemeinsame Freigabemarke der PATH1-Arena, ohne DLL-/Windows-Abhängigkeit.
// Der GS-Worker veröffentlicht, der Core (ps2_vu1_path1_arena.h, CLAUDE1 72abbc5) liest sie
// im Spielthread vor dem nächsten Programm. Vorschlag: der Core-Header bindet diese Datei ein,
// statt releasedMark und ps2xPath1ArenaPublishRelease selbst zu definieren (eine Definition).
#include <atomic>
#include <cstdint>

namespace ps2x::research::vu1::path1_arena
{
    inline std::atomic<uint64_t> releasedMark{0u};
}

// GS-Worker-Thread, nachdem alle früheren Einträge verbraucht oder verworfen sind. Monoton.
inline void ps2xPath1ArenaPublishRelease(uint64_t mark)
{
    auto& released = ps2x::research::vu1::path1_arena::releasedMark;
    uint64_t current = released.load(std::memory_order_relaxed);
    while (mark > current && !released.compare_exchange_weak(current, mark, std::memory_order_release,
                                                             std::memory_order_relaxed))
    {
    }
}
