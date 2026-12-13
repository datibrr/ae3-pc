#pragma once
// SOL3 26.11.2026: Runner-Seite der PATH1-Arena (Arena v2, CLAUDE1 79becfa/72abbc5).
// Der Core übergibt bestätigte Ringbereiche über ps2xGsSubmitPath1Owned und setzt nach dem
// letzten Paket eines Starts ps2xGsSubmitPath1ReleaseMark. Das Token gilt nur während der
// synchronen Übergabe genau eines Pakets auf dem Spielthread.
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace gs_path1_arena
{
    struct Token
    {
        const uint8_t* packet = nullptr; // vom Core besessener Ringbereich dieses Pakets
        uint32_t packetSize = 0u;
        uint32_t borrowed = 0u;          // ohne Kopie eingereihte Fragmente
    };

    inline thread_local Token* current = nullptr;

    // Ganzzahladressen: erst begin <= addr <= end, dann size <= end - addr (kein Unterlauf,
    // keine Zeigerdifferenz über fremde Objekte).
    inline bool inRange(const uint8_t* begin, const uint8_t* end, const uint8_t* data, size_t size)
    {
        const uintptr_t low = reinterpret_cast<uintptr_t>(begin), high = reinterpret_cast<uintptr_t>(end);
        const uintptr_t address = reinterpret_cast<uintptr_t>(data);
        return low <= address && address <= high && size <= high - address;
    }

    // Nur ein ungeteiltes Paket (genau ein finales Fragment über den ganzen Bereich) wird geliehen.
    inline bool borrowable(const Token* token, const uint8_t* data, uint32_t size, bool final)
    {
        return token && final && data == token->packet && size == token->packetSize &&
               inRange(token->packet, token->packet + token->packetSize, data, size);
    }

    // PS2Memory::submitGifPacket ohne sofortigen Drain blendet das Token aus: der Arbiter
    // behält dann seinen Queue-Pfad (Kopie), der Worker leiht nichts.
    struct Suspend
    {
        Token* saved = current;
        Suspend() { current = nullptr; }
        ~Suspend() { current = saved; }
    };

    // Vom Raw-GIF-Worker registriert (höchstens einer je Prozess); nimmt Freigabemarken in FIFO an.
    struct MarkQueue
    {
        virtual void queuePath1Mark(uint64_t mark) = 0;
    protected:
        ~MarkQueue() = default;
    };
    inline std::atomic<MarkQueue*> markQueue{nullptr};
}
