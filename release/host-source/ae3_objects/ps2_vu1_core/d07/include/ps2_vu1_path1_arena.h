// Core binding of the microVU PATH1 output arena v2 (CLAUDE1, 26.11.2026). Compiled only with
// PS2X_VU1_PATH1_ARENA. Contract and DLL pin: ae3_microvu_arena_v2.h (sha fa47e9df...).
//
// Ownership: the core owns one ring for the whole process. It is attached once and never re-attached,
// so a VU1 reset or a refused program can never invalidate ranges the GS worker still holds.
// A start that the core admits is committed at the PATH1 hand-over point; every other exit (admission
// refusal, strict failure, exception) discards it through Path1ArenaAdmission's destructor.
// The DLL is single-threaded: the worker only publishes release marks into an atomic; the game thread
// passes the latest mark to ae3mv_arena_release before the next program.
//
// Runner side (SOL3) provides the two hooks below:
//   ps2xGsSubmitPath1Owned: queue a ring range without copying, in submit order. Return false when the
//     packet cannot be consumed directly (split, not directly consumable); the core then copies it.
//   ps2xGsSubmitPath1ReleaseMark: queue a marker after the last packet of a start. When the worker has
//     finished every earlier item, it calls ps2xPath1ArenaPublishRelease(mark). Reset, Close or a queue
//     flush that drops items must still publish the highest dropped mark, in order.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
// releasedMark and ps2xPath1ArenaPublishRelease have exactly one source shared with the GS worker
// (SOL3, path1_arena_runner_sol3/b, sha a7c18cfb...); the worker cannot include this DLL-bound header.
#include "ps2_vu1_path1_release.h"

// Included at file scope of ps2_vu1_core.cpp after ae3_microvu_api.h (which provides LoadLibraryA,
// GetProcAddress and AE3_MICROVU_DLL_PATH); ps2_vu1_time_model_b.inc is included inside a function.
class PS2Memory;
bool ps2xGsSubmitPath1Owned(PS2Memory* memory, const uint8_t* bytes, uint32_t size);   // runner (SOL3)
void ps2xGsSubmitPath1ReleaseMark(PS2Memory* memory, uint64_t mark);                 // runner (SOL3)

namespace ps2x::research::vu1::path1_arena
{
    constexpr uint64_t kRingBytes = 1u << 20; // larger than any observed start (3,120 bytes); pressure only spills

    struct Api
    {
        int (*attach)(uint8_t*, uint64_t) = nullptr;
        int (*commit)() = nullptr;
        int (*discard)() = nullptr;
        int (*release)(uint64_t) = nullptr;
        void (*state)(uint64_t*) = nullptr;
        bool enabled = false;
    };

    // Resolves the arena exports from the pinned engine module and attaches the ring once.
    // A DLL without the exports keeps the copying path unchanged.
    inline Api& api()
    {
        static Api resolved = [] {
            Api a;
            if (!ae3::microvu::api().available())
                return a;
            auto* module = LoadLibraryW(AE3_MICROVU_DLL_WPATH);
            if (!module)
                return a;
            a.attach = reinterpret_cast<int (*)(uint8_t*, uint64_t)>(GetProcAddress(module, "ae3mv_arena_attach"));
            a.commit = reinterpret_cast<int (*)()>(GetProcAddress(module, "ae3mv_arena_commit"));
            a.discard = reinterpret_cast<int (*)()>(GetProcAddress(module, "ae3mv_arena_discard"));
            a.release = reinterpret_cast<int (*)(uint64_t)>(GetProcAddress(module, "ae3mv_arena_release"));
            a.state = reinterpret_cast<void (*)(uint64_t*)>(GetProcAddress(module, "ae3mv_arena_state"));
            if (!a.attach || !a.commit || !a.discard || !a.release || !a.state)
                return a;
            alignas(64) static uint8_t ring[kRingBytes];
            a.enabled = a.attach(ring, kRingBytes) == 1;
            return a;
        }();
        return resolved;
    }

    inline uint64_t head()
    {
        uint64_t s[8]{};
        api().state(s);
        return s[0];
    }

    // Game thread, before an engine call: hand the worker's latest completion mark to the DLL.
    inline bool applyReleaseMark()
    {
        Api& a = api();
        if (!a.enabled)
            return true;
        const uint64_t mark = releasedMark.load(std::memory_order_acquire);
        uint64_t s[8]{};
        a.state(s);
        return mark <= s[1] || a.release(mark) == 1; // a mark never passes head
    }

    // Discards an admissible start on every exit that does not reach the PATH1 hand-over point.
    struct Admission
    {
        bool decided = false;
        int commit()
        {
            decided = true;
            Api& a = api();
            return a.enabled ? a.commit() : 0;
        }
        ~Admission()
        {
            if (!decided && api().enabled)
                api().discard();
        }
    };
}
