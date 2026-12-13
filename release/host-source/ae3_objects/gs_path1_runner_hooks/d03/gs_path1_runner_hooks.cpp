// SOL3 26.11.2026: Runner-Hook der PATH1-Arena (Schnittstelle ps2_vu1_path1_arena.h, CLAUDE1 72abbc5).
// true: das Paket wurde in Übergabereihenfolge verarbeitet - ungeteilt ohne Kopie vom Raw-GIF-Worker
// geliehen, geteilt (SIGNAL/FINISH/LABEL/TRXDIR/HWREG/IMAGE) vom Frontend in die bisherigen
// Kopierfragmente zerlegt. false: nichts verarbeitet (kein Raw-Worker); der Core kopiert dann über
// submitGifPacket. Ein Paket wird also nie doppelt verarbeitet. Freigabe erst nach der Marke
// (ps2xGsSubmitPath1ReleaseMark im GS-Worker).
#include "gs_path1_arena_token.h"
#include "runtime/ps2_memory.h"
#include <stdexcept>

bool ps2xGsSubmitPath1Owned(PS2Memory* memory, const uint8_t* bytes, uint32_t size)
{
    if (!memory || !gs_path1_arena::markQueue.load(std::memory_order_acquire))
        return false;
    if (gs_path1_arena::current)
        throw std::logic_error("GS raw: nested PATH1 arena hand-over");
    gs_path1_arena::Token token;
    token.packet = bytes;
    token.packetSize = size;
    gs_path1_arena::current = &token;
    struct Restore { ~Restore() { gs_path1_arena::current = nullptr; } } restore;
    memory->submitGifPacket(GifPathId::Path1, bytes, size); // sofortiger Drain (Standard)
    return true;
}
