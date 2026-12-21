#include "d1_worker_overlap.h"
#include "d1_batch_shape_flusha.h"
#include "../ee_tail1/d1_batch_tail.h"
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include "research/ae3_frame_costs.h"
#include "gs_path1_arena_token.h"
#include "runtime/ps2_memory.h"
#include "ps2_ipu_init_state.h"
#include "ps2_ipu_bdec_adapter.h"
#include "ps2_sif_smflag.h"
#include "runtime/ps2_hardware_route.h"
#include "runtime/ps2_address.h"
#include "gs_transfer_binding.h"
#include "ps2_log.h"
#include "ps2x/iop/research_failure.h"
#include "research_vif1_suspend_owner.h"
#if defined(PS2X_VU1_DIRTY_WRITE_MASK)
#include "vu1_dirty_write_mask.h"
#endif
#include <sstream>
#include "ps2x/guest_timing.h"
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <vector>
#include <array>
#include <set>
#include <cstdio>
#include <cstdlib>


// Private CPP-only diagnostic; no class-layout or public-header change.
bool ps2xResearchG4Enabled() noexcept;
void ps2xResearchG4Observe(const void *, const char *, uint64_t, uint64_t, uint64_t, uint64_t,
                         const uint8_t *, uint32_t) noexcept;

// Passive research hook for reads of VU1 DATA from outside the VU1 (EE loads of every
// width, raw research dumps); no class-layout or public-header change. Unset by default.
// It only fires for the PS2Memory instance the VU1 owner bound at a program start, BEFORE
// the bytes are read, and may throw ps2x::iop::research::UnimplementedService to refuse.
// source: 0 = EE load, 1 = raw research dump.
namespace ps2x::research
{
    void (*vu1DataReadHook)(uint32_t source, uint32_t offset, uint32_t bytes) = nullptr;
    const PS2Memory *vu1DataReadOwner = nullptr;
}

namespace
{
    using DmaControlState = std::array<uint32_t, 4>;

    struct DmaVisitedTable
    {
        std::vector<DmaControlState> slots;
        uint32_t generation = 0u;
    };

    thread_local DmaVisitedTable dmaVisitedScratch;
    thread_local DmaVisitedTable dmaVisitedLargeScratch;

    class DmaVisitedStates
    {
        // Store a generation in the otherwise unused high bits of ASP.
        static constexpr uint32_t aspMask = 3u;
        static constexpr uint32_t generationMask = ~aspMask;
        static constexpr DmaControlState emptyState{0u, UINT32_MAX, 0u, 0u};
        static constexpr size_t initialSlots = 32u;
        static constexpr size_t maxRetainedSlots = 1024u;
        static constexpr size_t maxLargeRetainedSlots = 65536u;
        static constexpr size_t probeLimit = 64u;

        std::array<DmaControlState, 8> shortChain_;
        size_t used_ = 0u;
        DmaVisitedTable table_;
        // A crafted collision cluster cannot turn the entire walk quadratic.
        std::set<DmaControlState> overflow_;

        static uint64_t hash(const DmaControlState &state) noexcept
        {
            return uint64_t(state[0]) * 0x9e3779b185ebca87ULL +
                                   uint64_t(state[2]) * 0xc2b2ae3d27d4eb4fULL +
                                   uint64_t(state[3]) * 0x165667b19e3779f9ULL + (state[1] & aspMask);
        }

        bool occupied(const DmaControlState &slot) const noexcept
        {
            return (slot[1] & generationMask) == table_.generation;
        }

        static void advanceGeneration(DmaVisitedTable &table) noexcept
        {
            table.generation += 4u;
            if (table.generation == generationMask)
            {
                std::fill(table.slots.begin(), table.slots.end(), emptyState);
                table.generation = 4u;
            }
        }

        static DmaControlState *findSlot(std::vector<DmaControlState> &slots,
                                         const DmaControlState &state) noexcept
        {
            // Both the live table and a borrowed table accept tagged keys.
            const uint32_t generation = state[1] & generationMask;
            const size_t mask = slots.size() - 1u;
            const uint64_t mixed = hash(state);
            size_t index = static_cast<size_t>(mixed ^ (mixed >> 32u)) & mask;
            // Odd steps visit the entire power-of-two table. A shared home
            // bucket need not imply the same probe sequence.
            const size_t step = static_cast<size_t>(mixed >> 32u) | 1u;
            for (size_t probe = 0u; probe < std::min(probeLimit, slots.size()); ++probe)
            {
                auto &slot = slots[index];
                if ((slot[1] & generationMask) != generation || slot == state)
                    return &slot;
                index = (index + step) & mask;
            }
            return nullptr;
        }

        void addKnownNew(std::vector<DmaControlState> &slots, const DmaControlState &state)
        {
            if (auto *slot = findSlot(slots, state))
                *slot = state;
            else
                overflow_.insert(state);
        }

        void grow()
        {
            auto &slots = table_.slots;
            if (slots.size() == maxRetainedSlots && !dmaVisitedLargeScratch.slots.empty() &&
                overflow_.empty())
            {
                DmaVisitedTable larger;
                std::swap(larger, dmaVisitedLargeScratch);
                advanceGeneration(larger);
                std::set<DmaControlState> overflow;
                for (const auto &entry : slots)
                {
                    if (!occupied(entry))
                        continue;
                    DmaControlState tagged = entry;
                    tagged[1] = (tagged[1] & aspMask) | larger.generation;
                    if (auto *slot = findSlot(larger.slots, tagged))
                        *slot = tagged;
                    else
                        overflow.insert(tagged);
                }
                // A throwing insertion leaves the original walk intact. Never
                // retag a live overflow tree from an earlier collision cluster.
                std::swap(table_, larger);
                overflow_.swap(overflow);
                return;
            }

            std::vector<DmaControlState> larger(slots.size() * 2u, emptyState);
            for (const auto &entry : slots)
            {
                if (occupied(entry))
                    addKnownNew(larger, entry);
            }
            slots.swap(larger);
        }

    public:
        ~DmaVisitedStates()
        {
            // A nested DMA walk gets its own table. Keep the larger of the
            // completed tables, subject to the per-thread retention limit.
            const size_t size = table_.slots.size();
            if (size <= maxRetainedSlots && size > dmaVisitedScratch.slots.size())
                std::swap(table_, dmaVisitedScratch);
            else if (size > maxRetainedSlots && size <= maxLargeRetainedSlots &&
                     size > dmaVisitedLargeScratch.slots.size())
                std::swap(table_, dmaVisitedLargeScratch);
        }

        bool add(const DmaControlState &state)
        {
            auto &slots = table_.slots;
            if (slots.empty())
            {
                const auto end = shortChain_.begin() + used_;
                if (std::find(shortChain_.begin(), end, state) != end)
                    return false;
                if (used_ < shortChain_.size())
                {
                    shortChain_[used_++] = state;
                    return true;
                }
                std::swap(table_, dmaVisitedScratch);
                if (slots.empty())
                    slots.resize(initialSlots, emptyState);
                advanceGeneration(table_);
                for (const auto &entry : shortChain_)
                {
                    DmaControlState tagged = entry;
                    tagged[1] |= table_.generation;
                    addKnownNew(slots, tagged);
                }
            }
            else if (used_ == slots.size() / 2u)
                grow();

            DmaControlState tagged = state;
            tagged[1] |= table_.generation;
            auto *slot = findSlot(slots, tagged);
            if ((slot && occupied(*slot)) ||
                (!overflow_.empty() && overflow_.contains(tagged)))
                return false;
            if (slot)
                *slot = tagged;
            else
                overflow_.insert(tagged);
            ++used_;
            return true;
        }
    };

    class Vif1DmaVisitedStates
    {
    public:
        explicit Vif1DmaVisitedStates(bool enabled, uint32_t rdramBytes) noexcept
            : compactAllowed_(enabled), rdramBytes_(rdramBytes)
        {
        }

        bool add(const DmaControlState &state)
        {
            if (!compactAllowed_)
                return scalar_.add(state);
            if (state[1] == 0u)
            {
                inContext_ = false;
                return addRootTag(state);
            }
            const uint32_t tag = state[0];
            const uint32_t asr0 = state[2];
            if (state[1] != 1u || state[3] != 0u || ((tag | asr0) & 15u) != 0u ||
                tag >= rdramBytes_ || asr0 >= rdramBytes_)
                return addAfterMaterializing(state);

            if (!inContext_ || history_.back().asr0 != asr0)
            {
                if (!beginContext(asr0, tag))
                    return addAfterMaterializing(state);
            }
            auto &context = history_.back();
            const uint32_t offset = tag - context.firstTag;
            if (offset >= 64u * 16u)
            {
                if (tag < context.firstTag)
                    return addAfterMaterializing(state);
                try
                {
                    history_.push_back({asr0, tag, 1u});
                    return true;
                }
                catch (const std::bad_alloc &)
                {
                    return addAfterMaterializing(state);
                }
            }
            const uint64_t bit = uint64_t{1} << (offset / 16u);
            if ((context.tags & bit) != 0u)
                return false;
            if (context.tags >= bit)
                return addAfterMaterializing(state);
            context.tags |= bit;
            return true;
        }

    private:
        // Each raw, aligned address has one bit. Root tags and return addresses
        // use separate maps, with storage only for pages touched by this walk.
        static constexpr uint32_t pageBytes = 512u * 1024u;
        using AddressPage = std::array<uint64_t, pageBytes / (16u * 64u)>;
        using AddressPages = std::vector<std::unique_ptr<AddressPage>>;

        uint64_t &addressWord(AddressPages &pages, uint32_t address)
        {
            if (pages.empty())
                pages.resize((rdramBytes_ - 1u) / pageBytes + 1u);
            auto &page = pages[address / pageBytes];
            if (!page)
                page = std::make_unique<AddressPage>();
            return (*page)[(address % pageBytes) / (16u * 64u)];
        }

        static uint64_t addressBit(uint32_t address) noexcept
        {
            return uint64_t{1} << ((address / 16u) % 64u);
        }

        struct ReturnContext
        {
            uint32_t asr0;
            uint32_t firstTag;
            uint64_t tags;
        };

        bool beginContext(uint32_t asr0, uint32_t firstTag)
        {
            try
            {
                auto &word = addressWord(returnPages_, asr0);
                const uint64_t bit = addressBit(asr0);
                if ((word & bit) != 0u)
                    return false;
                history_.push_back({asr0, firstTag, 0u});
                word |= bit;
                inContext_ = true;
                return true;
            }
            catch (const std::bad_alloc &)
            {
                // Let the existing visitor handle resource pressure.
                return false;
            }
        }

        bool addRootTag(const DmaControlState &state)
        {
            const uint32_t tag = state[0];
            if ((tag & 15u) != 0u || tag >= rdramBytes_ || state[2] != 0u || state[3] != 0u)
                return addAfterMaterializing(state);
            try
            {
                auto &word = addressWord(rootPages_, tag);
                const uint64_t bit = addressBit(tag);
                if ((word & bit) != 0u)
                    return false;
                word |= bit;
                return true;
            }
            catch (const std::bad_alloc &)
            {
                return addAfterMaterializing(state);
            }
        }

        bool addAfterMaterializing(const DmaControlState &state)
        {
            compactAllowed_ = false;
            // The compact keys are disjoint from the scalar history. Restore
            // every accepted key, then apply the original test to this key.
            for (const auto &context : history_)
            {
                uint64_t tags = context.tags;
                while (tags != 0u)
                {
                    const auto index = static_cast<uint32_t>(std::countr_zero(tags));
                    scalar_.add({context.firstTag + index * 16u, 1u, context.asr0, 0u});
                    tags &= tags - 1u;
                }
            }
            // Empty return stacks are disjoint from the compact CALL contexts.
            for (size_t pageIndex = 0; pageIndex < rootPages_.size(); ++pageIndex)
            {
                if (!rootPages_[pageIndex])
                    continue;
                const uint32_t base = static_cast<uint32_t>(pageIndex) * pageBytes;
                const auto &page = *rootPages_[pageIndex];
                for (size_t wordIndex = 0; wordIndex < page.size(); ++wordIndex)
                {
                    uint64_t tags = page[wordIndex];
                    while (tags != 0u)
                    {
                        const uint32_t index = static_cast<uint32_t>(wordIndex * 64u + std::countr_zero(tags));
                        scalar_.add({base + index * 16u, 0u, 0u, 0u});
                        tags &= tags - 1u;
                    }
                }
            }
            rootPages_.clear();
            history_.clear();
            returnPages_.clear();
            return scalar_.add(state);
        }

        DmaVisitedStates scalar_;
        bool compactAllowed_;
        bool inContext_ = false;
        uint32_t rdramBytes_;
        std::vector<ReturnContext> history_;
        AddressPages returnPages_;
        AddressPages rootPages_;
    };

    // Holds spare capacity, never guest data referenced by a transfer. Each
    // executor reuses only the buffers it has already finished delivering.
    thread_local std::vector<uint8_t> vif1ChainScratch;
    constexpr size_t kVif1ChainScratchLimit = 8u * 1024u * 1024u;

    inline void reportVu1DataRead(const PS2Memory &memory, bool vu1Data, uint32_t offset, uint32_t bytes)
    {
        if (vu1Data && ps2x::research::vu1DataReadHook && ps2x::research::vu1DataReadOwner == &memory)
            ps2x::research::vu1DataReadHook(0u, offset, bytes);
    }

    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline uint32_t canonicalGsAddress(uint32_t address)
    {
        const uint32_t physical = Ps2DirectMappedPhysicalAddress(address);
        return Ps2IsKseg01Address(address) && isGsPrivReg(physical) ? physical : address;
    }

    void writeGsImr(PS2Memory &memory, uint64_t value)
    {
        GSRegisters &gs = memory.gs();
        const uint32_t pending = static_cast<uint32_t>(gs.csr.load(std::memory_order_acquire)) & 0x1Fu;
        const uint32_t unmasked = static_cast<uint32_t>((gs.imr & ~value) >> 8u) & 0x1Fu;
        if ((pending & unmasked) != 0u)
            memory.m_ioRegisters[0x1000F000u] |= 1u;
        gs.imr = (value & 0x1F00ull) | 0x6000ull;
    }

    bool isIpuWordRegister(uint32_t address, bool write)
    {
        return address == 0x10002000u || address == 0x10002010u ||
               (!write && (address == 0x10002004u || address == 0x10002020u ||
                           address == 0x10002030u || address == 0x10002034u));
    }

    void flushIpuInterrupt(PS2Memory &memory, ps2x::ipu::InitState &state)
    {
        if (state.consumeInterrupt())
            memory.m_ioRegisters[0x1000F000u] |= 1u << 8u;
    }

    uint32_t validateIpuInputDma(PS2Memory &memory, uint32_t chcr, uint32_t madr, uint32_t qwc)
    {
        const uint32_t physical = madr & 0x1FFFFFFFu;
        if (chcr != 0x101u || qwc == 0u || qwc > 0xFFFFu || (madr & 0x8000000Fu) != 0u ||
            !memory.getRDRAM() || static_cast<uint64_t>(physical) + static_cast<uint64_t>(qwc) * 16u > PS2_RAM_SIZE)
        {
            std::ostringstream message;
            message << "Strict research: unsupported IPU input DMA normal transfer chcr=0x" << std::hex << chcr
                    << " madr=0x" << madr << " qwc=0x" << qwc;
            throw ps2x::iop::research::UnimplementedService(message.str());
        }
        return physical;
    }

    uint32_t validateIpuOutputDma(PS2Memory &, uint32_t, uint32_t, uint32_t);

    void requireOwnedIpuDma(PS2Memory &memory)
    {
        const auto output = memory.m_ioRegisters.find(0x1000B000u);
        if (output != memory.m_ioRegisters.end() && (output->second & 0x100u) != 0u)
            (void)validateIpuOutputDma(memory, output->second, memory.m_ioRegisters.at(0x1000B010u), memory.m_ioRegisters.at(0x1000B020u));
        const auto input = memory.m_ioRegisters.find(0x1000B400u);
        if (input != memory.m_ioRegisters.end() && (input->second & 0x100u) != 0u)
            (void)validateIpuInputDma(memory, input->second, memory.m_ioRegisters.at(0x1000B410u), memory.m_ioRegisters.at(0x1000B420u));
    }

    void feedIpuInputDma(PS2Memory &memory)
    {
        const auto channel = memory.m_ioRegisters.find(0x1000B400u);
        if (channel == memory.m_ioRegisters.end() || (channel->second & 0x100u) == 0u)
            return;
        uint32_t &madr = memory.m_ioRegisters.at(0x1000B410u);
        uint32_t &qwc = memory.m_ioRegisters.at(0x1000B420u);
        (void)validateIpuInputDma(memory, channel->second, madr, qwc);
        const auto control = memory.m_ioRegisters.find(0x1000E000u);
        const auto enable = memory.m_ioRegisters.find(0x1000F520u);
        if (control == memory.m_ioRegisters.end() || (control->second & 1u) == 0u ||
            (enable != memory.m_ioRegisters.end() && (enable->second & 0x10000u) != 0u))
            return;
        auto &state = *memory.m_ipuState;
        while (qwc != 0u && state.inputDataRequested() && state.inputQwordCapacity() != 0u)
        {
            const uint32_t physical = madr & 0x1FFFFFFFu;
            state.pushInputQword(memory.getRDRAM() + physical);
            madr += 16u;
            --qwc;
            flushIpuInterrupt(memory, state);
        }
        if (qwc == 0u)
            memory.completeDmacChannel(0x1000B400u, 4u);
    }

    #include "ps2_ipu_dma_service.h"

    bool isIpuDmaRegister(uint32_t address)
    {
        switch (address)
        {
        // The SDK resets the common channel-layout words on both IPU banks.
        // Dormant TADR/ASR/SADR slots are full32 backing latches in the pinned
        // dmacWrite32/default hwWrite32/read32 route, not SPR address registers.
        // Accepting these latches does not implement any additional DMA mode.
        case 0x1000B000u: case 0x1000B010u: case 0x1000B020u: case 0x1000B030u:
        case 0x1000B040u: case 0x1000B050u: case 0x1000B080u:
        case 0x1000B400u: case 0x1000B410u: case 0x1000B420u: case 0x1000B430u:
        case 0x1000B440u: case 0x1000B450u: case 0x1000B480u:
            return true;
        default:
            return false;
        }
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Bounded GS soft-reset register contract (PCSX2 GS.cpp/GS.h).
    // vsyncTick is a host scheduler counter, not a privileged GS register.
    bool applyCsrCommand(GSRegisters &gs, uint32_t value)
    {
        if ((value & 0x100u) != 0u && ps2x::iop::research::strictUnimplemented)
            throw ps2x::iop::research::UnimplementedService(
                "Strict research: unsupported GS CSR FLUSH FIFO suspend/resume command");
        if ((value & 0x200u) == 0u)
            return false;
        gs.pmode = gs.smode1 = gs.smode2 = gs.srfsh = 0u;
        gs.synch1 = gs.synch2 = gs.syncv = 0u;
        gs.dispfb1 = gs.display1 = gs.dispfb2 = gs.display2 = 0u;
        gs.extbuf = gs.extdata = gs.extwrite = gs.bgcolor = 0u;
        gs.imr = 0x7F00u;
        gs.busdir = gs.siglblid = 0u;
        gs.csr.store(0x551B4000ull, std::memory_order_release);
        return true;
    }

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..4 of the low dword (GS event flags) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(GSRegisters &gs, uint32_t off, uint32_t value)
    {
        if (off == 0u && applyCsrCommand(gs, value))
            return;
        std::atomic<uint64_t> &csr = gs.csr;
        constexpr uint32_t kW1cMask = 0x1Fu;
        constexpr uint32_t kReadOnlyMask = 0xFFFFF000u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & (kW1cMask | kReadOnlyMask)) |
                                     (value & ~(kW1cMask | kReadOnlyMask));
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..4 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(GSRegisters &gs, uint64_t value)
    {
        if (applyCsrCommand(gs, static_cast<uint32_t>(value)))
            return;
        std::atomic<uint64_t> &csr = gs.csr;
        constexpr uint64_t kW1cMask = 0x1Full;
        constexpr uint64_t kReadOnlyMask = 0xFFFFF000ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & (kW1cMask | kReadOnlyMask)) |
                      (value & ~(kW1cMask | kReadOnlyMask));
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = ps2x::timing::kEeClockHz;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        ps2x::timing::kHlineClockHz,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFFFu);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

namespace
{
    // Unordered-map references survive insertion and rehash. Only the
    // register-map reset or owner destruction invalidates this cached node.
    std::atomic<uint64_t> gifStatMapGeneration{0};
    struct TimerGifStatSlot
    {
        const PS2Memory* owner = nullptr;
        uint64_t generation = 0u;
        uint32_t* value = nullptr;
    };
    thread_local TimerGifStatSlot timerGifStatSlot;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr),
      m_ipuState(std::make_unique<ps2x::ipu::InitState>())
{
    ps2SetScratchpadHostPtr(nullptr);
}

PS2Memory::~PS2Memory()
{
    gifStatMapGeneration.fetch_add(1u, std::memory_order_relaxed);
    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
#if defined(PS2X_VU1_DIRTY_COPY)
        ps2x::research::vu1::invalidateVu1WriteMask(this, m_vu1Data);
#endif
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
#if defined(PS2X_VU1_DIRTY_COPY)
        ps2x::research::vu1::invalidateVu1WriteMask(this, m_vu1Data);
#endif
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1Input.clear();
    m_vif1InputOffset = 0u;
    m_vif1Waiting = false;
    m_vif1Processing = false;
    m_vif1DmaAwaitingCompletion = false;
    m_vif1PendingPath2DirectHl = false;
    ps2xResearchG4Observe(this, "vif_reset", 0u, 0u, 0u, 0u, nullptr, 0u);
    resetEeTimers();

    try
    {
        // Allocate main RAM
        m_rdram = new uint8_t[ramSize];
        std::memset(m_rdram, 0, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, 0});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        gifStatMapGeneration.fetch_add(1u, std::memory_order_relaxed);
        m_ioRegisters.clear();
        // The private owner is the sole IPU register/FIFO/table state.
        m_ipuState->reset(); // Cold reset; no device completion interrupt.
        // DMAC reset state, independent of an IPU decoder/transfer owner.
        for (const uint32_t address : {0x1000B000u, 0x1000B010u, 0x1000B020u, 0x1000B030u,
                                       0x1000B040u, 0x1000B050u, 0x1000B080u,
                                       0x1000B400u, 0x1000B410u, 0x1000B420u, 0x1000B430u,
                                       0x1000B440u, 0x1000B450u, 0x1000B480u})
            m_ioRegisters[address] = 0u;
        m_ioRegisters[0x1000F520u] = 0x1201u; // D_ENABLER
        m_ioRegisters[0x1000F590u] = 0x1201u; // D_ENABLEW mirrors the same latch

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
}

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }

    constexpr uint32_t kGifStat = 0x10003020u;
    constexpr uint32_t kGifFqcMask = 0x1F000000u;
    auto& slot = timerGifStatSlot;
    const uint64_t generation = gifStatMapGeneration.load(std::memory_order_relaxed);
    if (slot.owner != this || slot.generation != generation || !slot.value)
    {
        const auto entry = m_ioRegisters.find(kGifStat);
        slot = {this, generation, entry != m_ioRegisters.end() ? &entry->second : nullptr};
    }
    if (slot.value)
        *slot.value &= ~kGifFqcMask;

    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        // Between register writes, keep the fractional phase and whole
        // quiet ticks together until the next match or wrap. Neither flags
        // nor interrupt state can change before that instant. The horizon
        // already subtracts clockRemainder in these same numerator units.
        if (eeCycles < kEeClockHz)
        {
            const uint64_t phase = eeCycles * clockHz + timer.clockRemainder;
            const uint32_t next = timer.count < timer.compare ? timer.compare : 0x10000u;
            if (phase < (next - timer.count) * kEeClockHz)
            {
                timer.clockRemainder = phase;
                continue;
            }
        }
        const uint64_t wholeSeconds = eeCycles / kEeClockHz;
        const uint64_t remainingCycles = eeCycles % kEeClockHz;
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    const uint8_t* ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code);
    if (!ptr)
        ptr = mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
    if (ptr)
        d1_batch::finishPrefix(d1_batch::Fence::VuMemory);
    return ptr;
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if ((entry.entryLo0 & 0x2u) != 0u)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.entryHi & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = ((entry.entryLo0 >> 6) & 0x000FFFFFu) << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &entryHi, uint32_t &entryLo0, uint32_t &entryLo1, uint32_t &mask) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    entryHi = entry.entryHi;
    entryLo0 = entry.entryLo0;
    entryLo1 = entry.entryLo1;
    mask = entry.mask;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t entryHi, uint32_t entryLo0, uint32_t entryLo1, uint32_t mask)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    // EE Core v6: one tag/ASID and two independent page halves. The stored
    // global bit is the AND of both input G bits, returned in both Los by TLBR.
    const uint32_t global = entryLo0 & entryLo1 & 0x1u;
    TLBEntry &entry = m_tlbEntries[index];
    entry.mask = (entryLo0 & 0x80000000u) != 0u ? 0u : mask & 0x01FFE000u;
    entry.entryHi = entryHi & 0xFFFFE0FFu & ~entry.mask;
    entry.entryLo0 = (entryLo0 & 0x83FFFFFEu) | global;
    entry.entryLo1 = (entryLo1 & 0x03FFFFFEu) | global;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t entryHi) const
{
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        const uint32_t compareMask = ~(entry.mask | 0x1FFFu);
        const bool global = (entry.entryLo0 & entry.entryLo1 & 0x1u) != 0u;
        const bool asidMatches = (entryHi & 0xFFu) == (entry.entryHi & 0xFFu);
        // TLBP compares the pair tag even when neither half is valid.
        if ((global || asidMatches) &&
            (entryHi & compareMask) == (entry.entryHi & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

static __declspec(noinline) void validateDeviceRoute(
    PS2Memory &memory, uint32_t address, uint32_t physical, uint32_t widthBits, bool write, uint32_t pc)
{
    if (physical < 0x1000F234u && static_cast<uint64_t>(physical) + widthBits / 8u > 0x1000F230u &&
        (physical != 0x1000F230u || widthBits != 32u))
        throw ps2x::iop::research::UnimplementedService("SIF SMFLAG: unsupported EE access width or alignment");
    // Expose the initialization owner's exact register and input routes.
    // Other widths/offsets, output FIFO and unimplemented commands stay strict.
    const uint64_t ipuEnd = static_cast<uint64_t>(physical) + widthBits / 8u;
    if ((physical < 0x10003000u && ipuEnd > 0x10002000u) ||
        (physical < 0x10008000u && ipuEnd > 0x10007000u))
    {
        if ((widthBits == 32u && isIpuWordRegister(physical, write)) ||
            (widthBits == 64u && (physical == 0x10002000u || (!write && physical == 0x10002030u))) ||
            (widthBits == 128u && write && physical == 0x10007010u))
            return;
        std::ostringstream message;
        message << "Strict research: unimplemented EE IPU register/FIFO access direction=" << (write ? "write" : "read")
                << " width=" << std::dec << widthBits << " pc=0x" << std::hex << pc
                << " address=0x" << address << " physical=0x" << physical;
        throw ps2x::iop::research::UnimplementedService(message.str());
    }
    const uint64_t accessEnd = static_cast<uint64_t>(physical) + widthBits / 8u;
    if ((physical < 0x1000B100u && accessEnd > 0x1000B000u) ||
        (physical < 0x1000B500u && accessEnd > 0x1000B400u))
    {
        // Only word registers of the dormant IPU DMA banks are modeled.
        // In particular, reads never clear STR or complete a transfer.
        if (widthBits == 32u && isIpuDmaRegister(physical))
            return;
        std::ostringstream message;
        message << "Strict research: unsupported EE IPU DMA register access direction=" << (write ? "write" : "read")
                << " width=" << std::dec << widthBits << " pc=0x" << std::hex << pc
                << " address=0x" << address << " physical=0x" << physical;
        throw ps2x::iop::research::UnimplementedService(message.str());
    }
    if ((physical < 0x1000F524u && accessEnd > 0x1000F520u) ||
        (physical < 0x1000F594u && accessEnd > 0x1000F590u))
    {
        if (widthBits != 32u || physical != (write ? 0x1000F590u : 0x1000F520u))
            throw ps2x::iop::research::UnimplementedService("DMAC enable latch: unsupported width, alignment or direction");
    }
    if (physical == ps2x::sif::kSmflagAddress ||
        physical == (write ? 0x1000F590u : 0x1000F520u))
        return;
    if (!write)
    {
        // These exact legacy read paths returned a constant or consumed STR
        // without a device transfer. Stored values do not establish a route.
        const uint64_t end = static_cast<uint64_t>(physical) + widthBits / 8u;
        bool unsupportedDmaPoll = false;
        for (uint64_t word = physical & ~3u; word < end; word += 4u)
        {
            if (word >= 0x10008000u && word < 0x1000F000u && (word & 0xFFu) == 0u &&
                word != 0x10008000u && word != 0x10009000u && word != 0x1000A000u &&
                word != 0x1000C000u && word != 0x1000D000u && word != 0x1000D400u && word != 0x1000E000u)
                unsupportedDmaPoll = true;
        }
        if ((physical < 0x10000300u && end > 0x10000200u) || unsupportedDmaPoll)
        {
            std::ostringstream message;
            message << "Strict research: unsupported EE "
                    << (unsupportedDmaPoll ? "DMA poll without transfer owner" : "constant-zero register read")
                    << " direction=read width=" << std::dec << widthBits << " pc=0x" << std::hex << pc
                    << " address=0x" << address << " physical=0x" << physical;
            throw ps2x::iop::research::UnimplementedService(message.str());
        }
    }
    if (physical < PS2_RAM_SIZE)
        return;
    if (isIoRegister(physical))
    {
        // Admit existing device register routes, not the whole 64KiB aperture
        // or arbitrary entries in m_ioRegisters. This runs before subword RMW,
        // DMA counters, FIFO service, or the generic write-map insertion.
        bool known = false;
        if (widthBits == 128u && write &&
            (physical == 0x10004000u || physical == 0x10005000u))
            known = true; // Actual write128 VIF FIFO consumers.
        if ((widthBits == 8u || widthBits == 16u || widthBits == 32u) &&
            (physical & (widthBits / 8u - 1u)) == 0u &&
            (physical & 3u) + widthBits / 8u <= 4u)
        {
            const uint32_t registerAddress = physical & ~3u;
            size_t timerIndex = 0u;
            uint32_t timerOffset = 0u;
            known = decodeEeTimerRegister(registerAddress, timerIndex, timerOffset);
            // Existing GIF latches/status and INTC owners. Other named GIF
            // registers have no implemented owner and are not inferred here.
            switch (registerAddress)
            {
            case 0x10003000u: case 0x10003010u: case 0x10003020u:
            case 0x1000E000u: case 0x1000E010u: case 0x1000E020u:
            case 0x1000E030u: case 0x1000E040u: case 0x1000E050u: case 0x1000E060u:
            case 0x1000F000u: case 0x1000F010u:
                known = true;
                break;
            default: break;
            }
            // Existing VIF0 register-file latches, at exact named slots from
            // the pinned EE register map; preserve their current behavior.
            // VIF1 uses its explicit switch. Holes in either page stay fatal.
            const uint32_t vifOffset = registerAddress & 0x3FFu;
            if (registerAddress >= 0x10003800u && registerAddress < 0x10003A00u)
                known = (vifOffset <= 0x90u && (vifOffset & 15u) == 0u) ||
                        vifOffset == 0xD0u || vifOffset == 0xE0u ||
                        (vifOffset >= 0x100u && vifOffset <= 0x170u && (vifOffset & 15u) == 0u);
            if (registerAddress >= 0x10003C00u && registerAddress < 0x10003D00u)
                known = vifOffset <= 0xE0u && (vifOffset & 15u) == 0u;
            // These exact DMA bank words already have transfer/reset owners.
            // Preserve the reviewed neutral SDK ASR/SADR reset slots too.
            const uint32_t bank = registerAddress & ~0xFFu;
            const uint32_t offset = registerAddress & 0xFFu;
            const bool dmaBank = bank == 0x10008000u || bank == 0x10009000u ||
                bank == 0x1000A000u || bank == 0x1000C000u || bank == 0x1000C400u ||
                bank == 0x1000C800u || bank == 0x1000D000u || bank == 0x1000D400u;
            if (dmaBank && ((offset <= 0x50u && (offset & 15u) == 0u) || offset == 0x80u))
                known = true;
        }
        if (known)
            return;
        std::ostringstream message;
        message << "Strict research: unowned EE MMIO register route direction=" << (write ? "write" : "read")
                << " width=" << std::dec << widthBits << " pc=0x" << std::hex << pc
                << " address=0x" << address << " physical=0x" << physical;
        throw ps2x::iop::research::UnimplementedService(message.str());
    }
    uint32_t offset = 0u;
    uint32_t limit = 0u;
    if (memory.mapVuMemory(physical, widthBits / 8u, offset, limit))
        return;
    if (isGsPrivReg(physical))
    {
        const uint32_t regOffset = (physical - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        const uint32_t bytes = widthBits / 8u;
        // Scalar GS handlers exist only for read/write32 and read/write64.
        // Subword memory methods otherwise fall through to a zero read or
        // dropped write; reject before either route, preserving the EE PC.
        if ((widthBits == 32u || widthBits == 64u) && bytes != 0u && (physical & 7u) + bytes <= 8u &&
            (regOffset == kGsCsrRegOffset || gsRegPtr(memory.gs(), physical)))
            return;
    }
    std::ostringstream message;
    message << "Strict research: unrouted EE hardware access direction=" << (write ? "write" : "read")
            << " width=" << std::dec << widthBits << " pc=0x" << std::hex << pc
            << " address=0x" << address << " physical=0x" << physical;
    throw ps2x::iop::research::UnimplementedService(message.str());
}
void ps2x::research::validateHardwareRoute(PS2Memory &memory, uint32_t address, uint32_t widthBits, bool write, uint32_t pc)
{
    if (!ps2x::iop::research::strictUnimplemented)
        return;
    if (memory.isScratchpad(address))
        return;
    const uint32_t physical = memory.translateAddress(address);
    // A native-width main RAM access cannot overlap any tracked device aperture.
    // The subsequent typed load/store still checks the backing-memory bounds.
    static_assert(PS2_RAM_SIZE <= 0x10000000u - 16u);
    if (physical < PS2_RAM_SIZE && widthBits <= 128u)
        return;
    // Exact 32-bit read routes for D1_CHCR, DMAC_STAT and INTC_MASK.
    // The device handler still performs the read and all synchronization.
    if (!write && widthBits == 32u &&
        (physical == 0x10009000u || physical == 0x1000E010u || physical == 0x1000F010u))
        return;
    validateDeviceRoute(memory, address, physical, widthBits, write, pc);
}

uint8_t PS2Memory::read8(uint32_t address)
{
    ps2x::research::validateHardwareRoute(*this, address, 8u, false);
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        reportVu1DataRead(*this, vuMem == m_vu1Data, vuOffset, sizeof(uint8_t));
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    ps2x::research::validateHardwareRoute(*this, address, 16u, false);
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        reportVu1DataRead(*this, vuMem == m_vu1Data, vuOffset, sizeof(uint16_t));
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    ps2x::research::validateHardwareRoute(*this, address, 32u, false);
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    address = canonicalGsAddress(address);
    if (isGsPrivReg(address))
    {
        d1_batch::finishPrefix(d1_batch::Fence::GsRead);
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset || regOff == 0x1010u)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        reportVu1DataRead(*this, vuMem == m_vu1Data, vuOffset, sizeof(uint32_t));
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    ps2x::research::validateHardwareRoute(*this, address, 64u, false);
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    address = canonicalGsAddress(address);
    if (isGsPrivReg(address))
    {
        d1_batch::finishPrefix(d1_batch::Fence::GsRead);
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset || regOff == 0x1010u)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr >= 0x10002000u && physAddr < 0x10003000u)
    {
        if (physAddr != 0x10002000u && physAddr != 0x10002030u)
            throw ps2x::iop::research::UnimplementedService("IPU unsupported 64-bit register read");
        const uint32_t lo = readIORegister(physAddr);
        const uint32_t hi = readIORegister(physAddr + 4u);
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32u);
    }

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        reportVu1DataRead(*this, vuMem == m_vu1Data, vuOffset, sizeof(uint64_t));
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    ps2x::research::validateHardwareRoute(*this, address, 128u, false);
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        reportVu1DataRead(*this, vuMem == m_vu1Data, vuOffset, sizeof(__m128i));
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    ps2x::research::validateHardwareRoute(*this, address, 8u, true);
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
#if defined(PS2X_VU1_DIRTY_WRITE_MASK)
            else if (vuMem == m_vu1Data)
                ps2x::research::vu1::markVu1Bytes(this, m_vu1Data, vuOffset, sizeof(uint8_t));
#endif
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    ps2x::research::validateHardwareRoute(*this, address, 16u, true);
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
#if defined(PS2X_VU1_DIRTY_WRITE_MASK)
            else if (vuMem == m_vu1Data)
                ps2x::research::vu1::markVu1Bytes(this, m_vu1Data, vuOffset, sizeof(uint16_t));
#endif
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    ps2x::research::validateHardwareRoute(*this, address, 32u, true);
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    address = canonicalGsAddress(address);
    if (isGsPrivReg(address))
    {
        d1_batch::finishPrefix(d1_batch::Fence::GsWrite);
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..4 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs, off, value);
        }
        else if (regOff == 0x1010u)
        {
            if (off == 0u)
                writeGsImr(*this, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
#if defined(PS2X_VU1_DIRTY_WRITE_MASK)
            else if (vuMem == m_vu1Data)
                ps2x::research::vu1::markVu1Bytes(this, m_vu1Data, vuOffset, sizeof(uint32_t));
#endif
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    ps2x::research::validateHardwareRoute(*this, address, 64u, true);
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    address = canonicalGsAddress(address);
    if (isGsPrivReg(address))
    {
        d1_batch::finishPrefix(d1_batch::Fence::GsWrite);
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..4 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs, value);
        }
        else if (regOff == 0x1010u)
        {
            writeGsImr(*this, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr >= 0x10002000u && physAddr < 0x10003000u)
    {
        if (physAddr != 0x10002000u)
            throw ps2x::iop::research::UnimplementedService("IPU unsupported 64-bit register write");
        // The hardware command write consumes low32, not a second BUSY write.
        writeIORegister(physAddr, static_cast<uint32_t>(value));
        return;
    }

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
#if defined(PS2X_VU1_DIRTY_WRITE_MASK)
            else if (vuMem == m_vu1Data)
                ps2x::research::vu1::markVu1Bytes(this, m_vu1Data, vuOffset, sizeof(uint64_t));
#endif
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    ps2x::research::validateHardwareRoute(*this, address, 128u, true);
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10007010u)
    {
        requireOwnedIpuDma(*this);
        alignas(16) uint8_t bytes[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(bytes), value);
        m_ipuState->pushInputQword(bytes);
        serviceIpuInputDma(*this);
        flushIpuInterrupt(*this, *m_ipuState);
        return;
    }

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        d1_batch::finishPrefix(d1_batch::Fence::VifInput);
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
#if defined(PS2X_VU1_DIRTY_WRITE_MASK)
            else if (vuMem == m_vu1Data)
                ps2x::research::vu1::markVu1Bytes(this, m_vu1Data, vuOffset, sizeof(__m128i));
#endif
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    if ((address >= 0x10003C00u && address < 0x10003E00u
         && !(address == 0x10003C10u && value == 0x8u))
        || address == 0x1000E000u || address == 0x1000F590u)
        d1_batch::finishPrefix(d1_batch::Fence::VifRegister);
    else if ((address >= 0x10003000u && address < 0x10003800u)
             || address == 0x10009000u || address == 0x1000A000u)
        d1_batch::finishPrefix(d1_batch::Fence::GifDma);
    ps2x::research::validateHardwareRoute(*this, address, 32u, true);
    if (address == ps2x::sif::kSmflagAddress)
    {
        (void)ps2x::sif::clearEeSmflag(*this, value);
        return true;
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        EeTimer &timer = m_eeTimers[timerIndex];
        // Apply all quiet ticks under the old mode and comparison value.
        timer.count += static_cast<uint32_t>(timer.clockRemainder / kEeClockHz);
        timer.clockRemainder %= kEeClockHz;
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (ps2x::iop::research::strictUnimplemented && isIpuDmaRegister(address))
    {
        const uint32_t channelBase = address & ~0xFFu;
        const uint32_t current = m_ioRegisters[channelBase];
        if (channelBase == 0x1000B400u)
        {
            if ((current & 0x100u) != 0u)
            {
                (void)validateIpuInputDma(*this, current, m_ioRegisters.at(0x1000B410u), m_ioRegisters.at(0x1000B420u));
                if (address == channelBase && (value & 0x100u) == 0u)
                {
                    m_ioRegisters[channelBase] = current & ~0x100u; // Force stop, no completion.
                    return true;
                }
                throw ps2x::iop::research::UnimplementedService("IPU input DMA active register rewrite is unsupported");
            }
            if (address == channelBase && (value & 0x100u) != 0u)
            {
                (void)validateIpuInputDma(*this, value, m_ioRegisters.at(0x1000B410u), m_ioRegisters.at(0x1000B420u));
                m_ioRegisters[channelBase] = value;
                m_dmaStartCount.fetch_add(1u, std::memory_order_relaxed);
                serviceIpuInputDma(*this);
                return true;
            }
            m_ioRegisters[address] = (address & 0xFFu) == 0x20u ? value & 0xFFFFu : value;
            return true;
        }
        if (channelBase == 0x1000B000u)
        {
            if ((current & 0x100u) != 0u)
                throw ps2x::iop::research::UnimplementedService("IPU output active DMA mutation/cancel is not established");
            if (address == channelBase && (value & 0x100u) != 0u)
            {
                (void)validateIpuOutputDma(*this, value, m_ioRegisters.at(channelBase + 0x10u), m_ioRegisters.at(channelBase + 0x20u));
                m_ioRegisters[channelBase] = value;
                m_dmaStartCount.fetch_add(1u, std::memory_order_relaxed);
                serviceIpuInputDma(*this);
                return true;
            }
        }
        if ((current & 0x100u) != 0u || ((address & 0xFFu) == 0u && (value & 0x100u) != 0u))
        {
            // Reject before CHCR, counters, memory, D_STAT or IRQ publication.
            // Neither QWC zero nor a disabled/suspended DMAC supplies an owner.
            std::ostringstream message;
            message << "Strict research: IPU DMA transfer without owner channel=0x" << std::hex << channelBase
                    << " register=0x" << address << " value=0x" << value << " chcr=0x" << current
                    << " madr=0x" << m_ioRegisters[channelBase + 0x10u]
                    << " qwc=0x" << m_ioRegisters[channelBase + 0x20u];
            if (channelBase == 0x1000B400u)
                message << " tadr=0x" << m_ioRegisters[channelBase + 0x30u];
            throw ps2x::iop::research::UnimplementedService(message.str());
        }
        m_ioRegisters[address] = (address & 0xFFu) == 0x20u ? value & 0xFFFFu : value;
        return true;
    }
    if (ps2x::iop::research::strictUnimplemented && address == 0x1000F590u)
    {
        if ((value & 0x10000u) != 0u)
        {
            const auto stored = [this](uint32_t reg)
            {
                const auto entry = m_ioRegisters.find(reg);
                return entry != m_ioRegisters.end() ? entry->second : 0u;
            };
            bool unsupported = false;
            std::ostringstream banks;
            banks << std::hex;
            for (const uint32_t channel : {0x10008000u, 0x10009000u, 0x1000A000u, 0x1000B000u, 0x1000B400u,
                                           0x1000C000u, 0x1000C400u, 0x1000C800u, 0x1000D000u, 0x1000D400u})
            {
                const uint32_t chcr = stored(channel);
                const uint32_t madr = stored(channel + 0x10u);
                const uint32_t qwc = stored(channel + 0x20u);
                const bool active = (chcr & 0x100u) != 0u;
                const char *owner = "inactive";
                if (active)
                {
                    // SifSetDChain arms a destination-chain receiver. With no
                    // incoming tag/QWC it waits, retaining STR; QWC0 is not END.
                    if (channel == 0x1000C000u && (chcr & 0x1FFu) == 0x184u && qwc == 0u)
                        owner = "sif0_armed_receive";
                    else if (channel == 0x10009000u && (chcr & 0x1FFu) == 0x145u && qwc == 0u &&
                             m_vif1DmaAwaitingCompletion && m_pendingVif1Transfers.empty() &&
                             m_vif1InputOffset < m_vif1Input.size() && m_vif1Waiting && !m_vif1Processing)
                        // A prepared source chain still owns these unconsumed
                        // bytes while VIF waits for VU/GIF. QWC0 alone is not END.
                        owner = "vif1_prepared_chain_wait";
                    else if (channel == 0x1000B400u && chcr == 0x101u && qwc > 0u && qwc <= 0xFFFFu &&
                             (madr & 0x8000000Fu) == 0u && m_rdram &&
                             uint64_t(madr & 0x1FFFFFFFu) + uint64_t(qwc) * 16u <= PS2_RAM_SIZE)
                        owner = "ipu_input_normal";
                    else if (channel == 0x1000B000u)
                    {
                        (void)validateIpuOutputDma(*this, chcr, madr, qwc);
                        owner = (madr & 0x80000000u) != 0u ? "ipu_output_scratchpad" : "ipu_output_ram";
                    }
                    else
                    {
                        // Other active modes/owners are deliberately not
                        // inferred from STR, zero QWC or a pending vector.
                        owner = channel == 0x10008000u ? "unsupported_vif0_suspend" :
                                channel == 0x10009000u ? "unsupported_vif1_suspend" :
                                channel == 0x1000A000u ? "unsupported_gif_suspend" :
                                channel == 0x1000B000u ? "unsupported_ipu_output" :
                                channel == 0x1000B400u ? "unsupported_ipu_input" :
                                channel == 0x1000C000u ? "unsupported_sif0_receive" :
                                channel == 0x1000C400u ? "unsupported_sif1_suspend" :
                                channel == 0x1000C800u ? "unsupported_sif2_suspend" :
                                "unsupported_scratchpad_suspend";
                        unsupported = true;
                    }
                }
                banks << " [channel=0x" << channel << " chcr=0x" << chcr << " madr=0x" << madr
                      << " qwc=0x" << qwc << " active=" << active << " owner=" << owner << ']';
            }
            if (unsupported)
                throw ps2x::iop::research::UnimplementedService(
                    "DMAC suspend while a transfer is active requires an owner" + banks.str());
            if ((stored(0x10009000u) & 0x100u) != 0u && m_vif1DmaAwaitingCompletion)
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
                research_vif1_suspend::observe(true, head);
            }
            // Process-wide, opt-in observation only; never device state.
            static std::atomic<bool> traced{false};
            const char *trace = std::getenv("PS2X_DMAC_SUSPEND_TRACE");
            if (trace && std::strcmp(trace, "1") == 0 && !traced.exchange(true, std::memory_order_relaxed))
                std::fprintf(stderr, "[DMAC suspend] value=0x%x%s\n", value, banks.str().c_str());
        }
        const auto input = m_ioRegisters.find(0x1000B400u);
        if (input != m_ioRegisters.end() && (input->second & 0x100u) != 0u)
            (void)validateIpuInputDma(*this, input->second, m_ioRegisters.at(0x1000B410u), m_ioRegisters.at(0x1000B420u));
        m_ioRegisters[0x1000F520u] = value;
        m_ioRegisters[address] = value;
        serviceIpuInputDma(*this);
        return true;
    }
    if (ps2x::iop::research::strictUnimplemented && address >= 0x10008000u && address < 0x1000E000u &&
        (address & 0xFFu) == 0u && (value & 0x100u) != 0u && (m_ioRegisters[0x1000F520u] & 0x10000u) != 0u)
        throw ps2x::iop::research::UnimplementedService("DMA start while DMAC is suspended requires an owner");

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs, off, value);
        }
        else if (regOff == 0x1010u)
        {
            if (off == 0u)
                writeGsImr(*this, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000u && address < 0x10003000u)
    {
        if (!isIpuWordRegister(address, true))
            throw ps2x::iop::research::UnimplementedService("IPU unsupported word register write");
        try
        {
            requireOwnedIpuDma(*this);
            if (ipuOutputDmaView(*this).active &&
                ((address == 0x10002010u && (value & 0x40000000u) != 0u) ||
                 (address == 0x10002000u && (value >> 28u) == 0u)))
                throw ps2x::iop::research::UnimplementedService("IPU BCLR/reset with active DMA3 is not established");
            if (address == 0x10002010u)
            {
                if (auto *adapter = m_ipuState->existingBdecAdapter())
                    adapter->writeControl(value, ipuOutputDmaView(*this));
                else m_ipuState->writeControl(value);
            }
            else if ((value >> 28u) == 1u || (value >> 28u) == 2u)
                m_ipuState->bdecAdapter().begin(value, m_ipuState->eeCycle(), ipuOutputDmaView(*this));
            else if ((value >> 28u) == 0u && m_ipuState->existingBdecAdapter())
                m_ipuState->existingBdecAdapter()->bclr(value, ipuOutputDmaView(*this));
            else m_ipuState->issueCommand(value);
        }
        catch (const ps2x::iop::research::UnimplementedService &error)
        {
            std::ostringstream message;
            message << error.what() << " IPU MMIO write address=0x" << std::hex << address
                    << " value=0x" << value;
            if (address == 0x10002000u)
                message << " opcode=0x" << (value >> 28u);
            throw ps2x::iop::research::UnimplementedService(message.str());
        }
        serviceIpuInputDma(*this);
        flushIpuInterrupt(*this, *m_ipuState);
        return true;
    }

    if (address == 0x1000E010u)
    {
        // Original kernel (0x800004c0 reads status 0..15; 0x8000de3c writes 0xe000 W1C and toggles the masks 0x3ff and 0x6000 << 16):
        // status bits 0..9, 13, 14, 15 are W1C, mask bits 16..25, 29, 30 toggle on write-one. No other bit exists, bit 31 is no register bit.
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t status = (current & 0xE3FFu) & ~(value & 0xE3FFu);
        const uint32_t mask = ((current >> 16) & 0x63FFu) ^ ((value >> 16) & 0x63FFu);
        m_ioRegisters[address] = status | (mask << 16);
        return true;
    }

    if (address == 0x1000F000u) // I_STAT: write-one-to-clear raw pending bits.
    {
        m_ioRegisters[address] &= ~value;
        return true;
    }
    if (address == 0x1000F010u) // I_MASK: write-one toggles supported mask bits.
    {
        m_ioRegisters[address] = m_ioRegisters[address] ^ (value & 0xFFFFu);
        return true;
    }

    if (ps2x::iop::research::strictUnimplemented &&
        (address == 0x1000D000u || address == 0x1000D400u) && (value & 0x100u) != 0u)
    {
        // No deferred SPR owner exists: validate before publishing STR. The
        // synchronous owner copies every payload byte before completing once.
        if (tryProcessScratchpadDma(address, value))
        {
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }

    m_ioRegisters[address] = value;
    if (ps2x::iop::research::strictUnimplemented && address == 0x1000E000u)
    {
        serviceIpuInputDma(*this);
        return true;
    }

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C00u: // VIF1_STAT: CPU writes only the FIFO direction.
            vif1_regs.stat = (vif1_regs.stat & ~(1u << 23)) | (value & (1u << 23));
            break;
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1Input.clear();
                m_vif1InputOffset = 0u;
                m_vif1Waiting = false;
                m_vif1DmaAwaitingCompletion = false;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C20u: // VIF1_ERR
            vif1_regs.err = value;
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::DmaVif);
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t requestedMode = (value >> 2u) & 0x3u;
            const bool vifOrGifChannel = channelBase == 0x10008000u ||
                                         channelBase == 0x10009000u || channelBase == 0x1000A000u;
            if (ps2x::iop::research::strictUnimplemented && vifOrGifChannel && requestedMode >= 2u)
            {
                // QWC zero does not make an unimplemented transfer mode supported.
                // Reject before queueing payload or declaring channel completion.
                std::ostringstream message;
                message << "Unsupported DMA mode channel=0x" << std::hex << channelBase
                        << " chcr=0x" << value << " mode=" << requestedMode
                        << " qwc=0x" << m_ioRegisters[channelBase + 0x20u]
                        << " opcode=n/a(dma-mode) pc=unavailable(memory-route)";
                throw ps2x::iop::research::UnimplementedService(message.str());
            }
            const uint32_t madr = m_ioRegisters[channelBase + 0x10];
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
            if (channelBase == 0x10009000u)
            {
                const auto observedTadr = m_ioRegisters.find(channelBase + 0x30u);
                ps2xResearchG4Observe(this, "vif_dma_start", dmaStartCount(),
                                     uint64_t(static_cast<uint32_t>(value)) | (observedTadr != m_ioRegisters.end() ? 1ull << 32u : 0u), madr,
                                     (uint64_t(qwc) << 32u) | (observedTadr != m_ioRegisters.end() ? static_cast<uint32_t>(observedTadr->second) : 0u), nullptr, 0u);
            }

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                    {
                        m_pendingVif1Transfers.push_back(pt);
                        ps2xResearchG4Observe(this, "vif_dma_queue", dmaStartCount(), srcAddr, qwCount, scratch, nullptr, 0u);
                    }
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    if (channelBase == 0x10009000u && (chcr & 1u) == 0u)
                    {
                        const auto* binding = m_gifPacketCallback.target<GsTransferBinding>();
                        if (!binding || !(vif1_regs.stat & (1u << 23)) || !(gs().busdir & 1u))
                            throw ps2x::iop::research::UnimplementedService(
                                "D1 GS readback requires a GS FIFO, VIF1 FDR and GS BUSDIR");

                        const bool scratch = (madr & 0x80000000u) != 0u;
                        const uint32_t offset = scratch ? madr & (PS2_SCRATCHPAD_SIZE - 1u) : madr;
                        const uint64_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        const uint64_t byteCount = uint64_t(qwc) * 16u;
                        if ((offset & 15u) != 0u || offset >= limit || byteCount > limit - offset)
                            throw ps2x::iop::research::UnimplementedService(
                                "D1 GS readback destination is outside aligned guest memory");

                        uint8_t* destination = (scratch ? m_scratchpad : m_rdram) + offset;
                        if (!binding->gs.readLocalToHostExact(destination, static_cast<uint32_t>(byteCount)))
                            throw ps2x::iop::research::UnimplementedService(
                                "D1 GS readback FIFO lacks a complete local-to-host transfer");

                        m_ioRegisters[channelBase + 0x10u] = madr + static_cast<uint32_t>(byteCount);
                        m_ioRegisters[channelBase + 0x20u] = 0u;
                        completeDmacChannel(channelBase, 1u);
                    }
                    else
                    {
                        enqueueTransfer(madr, qwc);
                    }
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = m_ioRegisters[channelBase + 0x30];
                    uint32_t asr0 = m_ioRegisters[channelBase + 0x40];
                    uint32_t asr1 = m_ioRegisters[channelBase + 0x50];
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    const bool observeVif1 = channelBase == 0x10009000u && ps2xResearchG4Enabled();
                    // These are explicit host preparation budgets, not guest END tags.
                    // An exhausted budget must never publish a successful chain prefix.
                    constexpr uint32_t kMaxChainTags = 1u << 20;
                    constexpr size_t kMaxChainBytes = 128u * 1024u * 1024u;
                    uint32_t tagsProcessed = 0u;
                    std::vector<uint8_t> chainBuf;
                    Vif1DmaVisitedStates visited(channelBase == 0x10009000u, PS2_RAM_SIZE);
                    const bool retainStorage = channelBase == 0x10009000u;
                    if (retainStorage)
                        chainBuf.swap(vif1ChainScratch);
                    size_t chainBytes = 0;
                    auto appendChainBytes = [&](const uint8_t* source, size_t count)
                    {
                        const size_t end = chainBytes + count;
                        if (retainStorage)
                        {
                            // Recycled storage remains initialized. Only the
                            // bytes written in this chain are published below.
                            if (end > chainBuf.size())
                                chainBuf.resize(end);
                            std::memcpy(chainBuf.data() + chainBytes, source, count);
                        }
                        else
                        {
                            chainBuf.insert(chainBuf.end(), source, source + count);
                        }
                        chainBytes = end;
                    };
                    auto failChain = [&](const char *reason)
                    {
                        std::ostringstream message;
                        message << "DMA chain preparation: " << reason
                                << " channel=0x" << std::hex << channelBase
                                << " tadr=0x" << tagAddr << " asp=" << asp
                                << " asr0=0x" << asr0 << " asr1=0x" << asr1
                                << std::dec << " tags=" << tagsProcessed << " bytes=" << chainBytes;
                        throw ps2x::iop::research::UnimplementedService(message.str());
                    };
                    if (asp > 2u)
                        failChain("invalid return-stack depth");

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        if (qwCount == 0u)
                            return;
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        if (bytes64 > kMaxChainBytes - chainBytes)
                            failChain("host byte budget exhausted");
                        uint32_t bytes = static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        try
                        {
                            src = translateAddress(srcAddr);
                        }
                        catch (const std::exception &)
                        {
                            failChain("unmapped payload address");
                        }
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        if (!base2 || src >= maxSz2)
                            failChain("payload address outside backing memory");

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            if (observeVif1)
                                ps2xResearchG4Observe(this, "vif_chain_chunk", dmaStartCount(), srcAddr, chainBytes,
                                                     (uint64_t(scratch) << 32u) | src, base2 + src, chunk);
                            appendChainBytes(base2 + src, chunk);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    const bool isVifChannel =
                        channelBase == 0x10009000u || channelBase == 0x10008000u;
                    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;

                    // The complete control state must repeat before a walk is cyclic.
                    // The same subroutine with another active return stack is legal.
                    for (;;)
                    {
                        if (tagsProcessed == kMaxChainTags)
                            failChain("host tag budget exhausted");
                        const std::array<uint32_t, 4> state{
                            tagAddr, asp, asp > 0u ? asr0 : 0u, asp > 1u ? asr1 : 0u};
                        if (!visited.add(state))
                            failChain("repeated control state");
                        if ((tagAddr & 15u) != 0u)
                            failChain("unaligned tag address");
                        const uint32_t currentTagAddr = tagAddr;
                        const bool tagInSPR = isScratchpad(tagAddr);
                        uint32_t physTag = 0;
                        try
                        {
                            physTag = translateAddress(tagAddr);
                        }
                        catch (const std::exception &)
                        {
                            failChain("unmapped tag address");
                        }
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (!tagBase || physTag > tagMax - 16u)
                            failChain("tag outside backing memory");

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        uint32_t addr = static_cast<uint32_t>((tag >> 32) & 0x7FFFFFFF);
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                                else
                                {
                                    failChain("CALL return-stack overflow");
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }

                        if (observeVif1)
                            ps2xResearchG4Observe(this, "vif_dma_tag", dmaStartCount(), currentTagAddr, chainBytes, dataAddr, tp, 16u);
                        if (transferTagData)
                        {
                            if (chainBytes > kMaxChainBytes - 8u)
                                failChain("host byte budget exhausted");

                            // TTE uses the upper half of the already validated DMA tag.
                            if (observeVif1)
                                ps2xResearchG4Observe(this, "vif_tte_chunk", dmaStartCount(), currentTagAddr + 8u,
                                                     chainBytes, (uint64_t(tagInSPR) << 32u) | (physTag + 8u),
                                                     tp + 8u, 8u);
                            appendChainBytes(tp + 8u, 8u);
                        }

                        if (hasPayload)
                            appendData(dataAddr, tagQwc);
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                            break;
                    }

                    if (retainStorage)
                        chainBuf.resize(chainBytes);

                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    if (!chainBuf.empty())
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            m_pendingVif1Transfers.push_back(std::move(pt));
                            const auto &observed = m_pendingVif1Transfers.back().chainData;
                            ps2xResearchG4Observe(this, "vif_dma_chain_queue", dmaStartCount(), 0u, observed.size(), 0u,
                                                 observed.data(), static_cast<uint32_t>(observed.size()));
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::DmaVif);
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const auto reg = [&](uint32_t offset) -> uint32_t {
        const auto it = m_ioRegisters.find(channelBase + offset);
        return it == m_ioRegisters.end() ? 0u : static_cast<uint32_t>(it->second);
    };
    const auto reject = [&](const char *reason) -> bool {
        if (ps2x::iop::research::strictUnimplemented)
        {
            std::ostringstream message;
            message << "SPR DMA " << reason << " channel=0x" << std::hex << channelBase
                    << " chcr=0x" << chcr << " madr=0x" << reg(0x10u)
                    << " qwc=0x" << reg(0x20u) << " tadr=0x" << reg(0x30u)
                    << " sadr=0x" << reg(0x80u);
            throw ps2x::iop::research::UnimplementedService(message.str());
        }
        return false;
    };
    const uint32_t mode = (chcr >> 2u) & 3u;
    if (mode != 0u && mode != 1u)
        return reject("unsupported mode without transfer owner");
    const auto control = m_ioRegisters.find(0x1000E000u);
    const auto enable = m_ioRegisters.find(0x1000F520u);
    if ((control != m_ioRegisters.end() && (control->second & 1u) == 0u) ||
        (enable != m_ioRegisters.end() && (enable->second & 0x10000u) != 0u))
        return reject("disabled/suspended admission has no deferred owner");
    if (ps2x::iop::research::strictUnimplemented && (reg(0u) & 0x100u) != 0u)
        return reject("active restart has no retained owner");

    struct Payload { uint32_t offset; uint32_t bytes; uint32_t scratchOffset; };
    std::vector<Payload> payloads;
    uint32_t finalMadr = reg(0x10u) & 0x7FFFFFF0u;
    uint32_t finalTadr = reg(0x30u);
    uint32_t finalChcr = chcr;
    const uint32_t originalSadr = reg(0x80u) & 0x3FF0u;
    uint64_t totalBytes = 0u;
    const auto appendPayload = [&](uint32_t madr, uint32_t qwc) -> bool {
        const uint32_t bytes = qwc * 16u;
        uint32_t offset = 0u;
        if (bytes != 0u)
        {
            // VU memory and SPR-addressed source tags require separate owners.
            if ((madr & 0x8000000Fu) != 0u)
                return reject("unsupported or unaligned payload address");
            try { offset = translateAddress(madr); }
            catch (const std::exception &) { return reject("invalid payload address"); }
            if (offset > PS2_RAM_SIZE || bytes > PS2_RAM_SIZE - offset)
                return reject("payload exceeds RDRAM");
        }
        totalBytes += bytes;
        if (totalBytes > 128ull * 1024ull * 1024ull)
            return reject("host payload budget exhausted before termination");
        payloads.push_back({offset, bytes, 0u});
        finalMadr = madr + bytes;
        return true;
    };

    if (mode == 0u)
    {
        const uint32_t qwc = reg(0x20u) & 0xFFFFu;
        if (qwc == 0u)
            return reject("normal zero-QWC underflow is not modeled");
        if (!appendPayload(finalMadr, qwc))
            return false;
    }
    else if (channelBase == kSprFromChannel)
    {
        if ((chcr & 0x40u) != 0u || (reg(0x20u) & 0xFFFFu) != 0u)
            return reject("destination-chain TTE or nonzero initial QWC is not modeled");
        const auto dmacReg = [&](uint32_t address) -> uint32_t {
            const auto it = m_ioRegisters.find(address);
            return it == m_ioRegisters.end() ? 0u : static_cast<uint32_t>(it->second);
        };
        if ((dmacReg(0x1000E000u) & 0x3Cu) != 0u ||
            dmacReg(0x1000E040u) != 0u || dmacReg(0x1000E050u) != 0u)
            return reject("destination-chain MFIFO/stall-control requires a separate owner");

        // Destination tags live in SPR at SADR, not in RAM at TADR. Their
        // ADDR is the RAM destination; the payload follows the 16-byte tag.
        std::array<bool, PS2_SCRATCHPAD_SIZE / 16u> visited{};
        uint32_t cursor = originalSadr;
        for (;;)
        {
            if (visited[cursor / 16u])
                return reject("destination-chain repeats a scratchpad tag before termination");
            visited[cursor / 16u] = true;
            uint32_t tag[4];
            std::memcpy(tag, m_scratchpad + cursor, sizeof(tag));
            const uint32_t id = (tag[0] >> 28u) & 7u;
            if (id != 0u && id != 1u && id != 7u)
                return reject("unsupported destination-chain tag (only CNTS/CNT/END owned)");
            cursor = (cursor + 16u) & (PS2_SCRATCHPAD_SIZE - 1u);
            if (!appendPayload(tag[1], tag[0] & 0xFFFFu))
                return false;
            payloads.back().scratchOffset = cursor;
            cursor = (cursor + payloads.back().bytes) & (PS2_SCRATCHPAD_SIZE - 1u);
            finalChcr = (chcr & 0xFFFFu) | (tag[0] & 0xFFFF0000u);
            // CNTS (id0) continues; it is not source-chain REFE. STS/MFIFO
            // are excluded above. TIE finishes only after this real payload.
            if (id == 7u || ((chcr & 0x80u) != 0u && (tag[0] & 0x80000000u) != 0u))
                break;
        }
    }
    else
    {
        if ((chcr & 0x40u) != 0u || (reg(0x20u) & 0xFFFFu) != 0u)
            return reject("chain TTE or nonzero initial QWC is not modeled");
        bool terminated = false;
        for (uint32_t tags = 0u; tags < 65536u; ++tags)
        {
            if ((finalTadr & 0x8000000Fu) != 0u)
                return reject("unsupported or unaligned tag address");
            uint32_t offset = 0u;
            try { offset = translateAddress(finalTadr); }
            catch (const std::exception &) { return reject("invalid tag address"); }
            if (offset > PS2_RAM_SIZE - 16u)
                return reject("tag exceeds RDRAM");
            uint32_t tag[4];
            std::memcpy(tag, m_rdram + offset, sizeof(tag));
            const uint32_t id = (tag[0] >> 28u) & 7u;
            if (id != 0u && id != 3u)
                return reject("unsupported source-chain tag (only REF/REFE owned)");
            if (!appendPayload(tag[1], tag[0] & 0xFFFFu))
                return false;
            finalChcr = (chcr & 0xFFFFu) | (tag[0] & 0xFFFF0000u);
            finalTadr += 16u; // REF and REFE both advance before payload completion.
            if (id == 0u || ((chcr & 0x80u) != 0u && (tag[0] & 0x80000000u) != 0u))
            {
                terminated = true;
                break;
            }
        }
        if (!terminated)
            return reject("host tag budget exhausted before termination");
    }

    // Preflight above is read-only. Invalid/unsupported chains cannot publish a
    // successful prefix, STR, register progress, payload or completion interrupt.
    m_ioRegisters[channelBase] = finalChcr;
    const bool fromScratchpad = channelBase == kSprFromChannel;
    uint32_t scratchOffset = originalSadr;
    for (const auto &payload : payloads)
    {
        if (mode == 1u && fromScratchpad)
            scratchOffset = payload.scratchOffset; // Skip each SPR destination tag.
        uint32_t copied = 0u;
        while (copied < payload.bytes)
        {
            const uint32_t chunk = std::min(payload.bytes - copied, PS2_SCRATCHPAD_SIZE - scratchOffset);
            if (fromScratchpad)
            {
                std::memcpy(m_rdram + payload.offset + copied, m_scratchpad + scratchOffset, chunk);
                markModified(payload.offset + copied, chunk);
            }
            else
                std::memcpy(m_scratchpad + scratchOffset, m_rdram + payload.offset + copied, chunk);
            copied += chunk;
            scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
        }
    }
    m_ioRegisters[channelBase + 0x10u] = finalMadr;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = scratchOffset;
    if (mode == 1u)
        m_ioRegisters[channelBase + 0x30u] = finalTadr;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    (void)kDStat;
    queueCompletedDmacCause(cause); // latches the D_STAT status bit
}

void PS2Memory::processPendingTransfers()
{
    d1_batch::finishPrefix(d1_batch::Fence::NextTransfer);
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::DmaVif);
    if (ps2x::iop::research::strictUnimplemented)
    {
        const auto control = m_ioRegisters.find(0x1000E000u);
        const auto enable = m_ioRegisters.find(0x1000F520u);
        if ((control != m_ioRegisters.end() && (control->second & 1u) == 0u) ||
            (enable != m_ioRegisters.end() && (enable->second & 0x10000u) != 0u))
            return; // Retain queued DMA bytes/STR; no feed or completion.
        serviceIpuInputDma(*this);
    }
    const bool hadGif = !m_pendingGifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
    }

    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingGifTransfers.clear();

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif0Transfers.clear();

    bool hadVif1 = !m_pendingVif1Transfers.empty();
    bool workerHasPrefix = false;
    // Preset for chains with VIF1 MPG (Halloween C): resolved once at process start, off by default.
    static const bool d1MpgPreset = [] {
        const char* value = std::getenv("PS2X_RESEARCH_D1_MPG");
        return value != nullptr && std::string_view(value) == "1";
    }();
    static const bool d1FlushaPreset = [] {
        const char* value = std::getenv("PS2X_RESEARCH_D1_FLUSHA");
        return value != nullptr && std::string_view(value) == "1";
    }();
    static const bool traceFilmAdmission = [] {
        const auto *flag = std::getenv("PS2X_RESEARCH_D1_FILM_ADMISSION");
        return flag && std::string_view(flag) == "1";
    }();
    static const bool allowPath2LocalCopy = [] {
        const auto *flag = std::getenv("PS2X_RESEARCH_D1_PATH2_LOCAL_COPY");
        return flag && std::string_view(flag) == "1";
    }();
    static const bool allowFilmContext2 = [] {
        const auto *flag = std::getenv("PS2X_RESEARCH_D1_FILM_CONTEXT2");
        return flag && std::string_view(flag) == "1";
    }();
    for (auto &p : m_pendingVif1Transfers)
    {
        ps2xResearchG4Observe(this, "vif_dma_delivery", 0u, p.srcAddr, p.qwc, p.fromScratchpad,
                             p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        const uint64_t field = gs().vsyncTick.load(std::memory_order_relaxed);
        const bool traceFilmField = traceFilmAdmission &&
            ((field >= 600u && field < 1465u) || (field >= 3800u && field < 4230u));
        const char *rejection = "precondition";
        unsigned shapeReason = 0u;
        d1_batch::GifRegisterRejection gifRejection{};
        // This test admits only the Woods input and device state already checked.
        if (d1_batch::windowEnabled(field) && !hadGif && !hadVif0 && m_pendingVif1Transfers.size() == 1u
            && m_vif1Input.empty() && !m_vif1Processing && !m_vif1Waiting && !m_vif1DmaAwaitingCompletion
            && !m_path3Masked && m_path3MaskedFifo.empty() && m_gifArbiter && m_vu1MscalCallback
            && !m_gifArbiter->hasPending(GifPathId::Path1) && !m_gifArbiter->hasPending(GifPathId::Path2)
            && !m_gifArbiter->hasPending(GifPathId::Path3))
        {
            rejection = "tail";
            // The master-enable/hold check at the top of this function has passed.
            const d1_batch::TailState state{vif1_regs.stat, vif1_regs.err, m_ioRegisters.at(0x10009000u),
                                            true, true, true};
            if (d1_batch::hasImmediateTail(state))
            {
                const auto shape = d1_batch::inspect(p.chainData, (state.stat & d1_batch::kVifDbf) != 0u, d1MpgPreset, d1FlushaPreset, traceFilmField ? &gifRejection : nullptr, allowFilmContext2, allowPath2LocalCopy);
                shapeReason = static_cast<unsigned>(shape.reject);
                rejection = "shape";
                if (shape.reject == d1_batch::Reject::None)
                {
                    rejection = "owner";
                    if (d1_batch::tryOfferPrefix(*this, p.chainData, static_cast<uint32_t>(shape.prefixBytes),
                                                 vif1_regs, shape.finalDbf, field))
                    {
                        const auto tail = d1_batch::tailRegisters(state, shape.finalDbf, m_ioRegisters[0x1000F000u]);
                        vif1_regs.stat = tail.stat;
                        vif1_regs.mark = tail.mark;
                        vif1_regs.code = tail.code;
                        vif1_regs.num = tail.num;
                        m_ioRegisters[0x1000F000u] = tail.intcStat;
                        m_ioRegisters[0x10009020u] = 0u;
                        completeDmacChannel(0x10009000u, 1u);
                        hadVif1 = false;
                        workerHasPrefix = true;
                        continue;
                    }
                }
            }
        }
        if (traceFilmField)
        {
            const unsigned paths = m_gifArbiter ?
                unsigned(m_gifArbiter->hasPending(GifPathId::Path1)) |
                (unsigned(m_gifArbiter->hasPending(GifPathId::Path2)) << 1u) |
                (unsigned(m_gifArbiter->hasPending(GifPathId::Path3)) << 2u) : 0u;
            std::fprintf(stderr,
                "[d1-film-admission] field=%llu reason=%s shape=%u bytes=%zu qwc=%u "
                "other_dma=%u n=%zu vif_busy=%u path3_masked=%u paths=%u stat=%08x err=%08x\n",
                static_cast<unsigned long long>(field), rejection, shapeReason, p.chainData.size(), p.qwc,
                unsigned(hadGif) | (unsigned(hadVif0) << 1u), m_pendingVif1Transfers.size(),
                unsigned(!m_vif1Input.empty() || m_vif1Processing || m_vif1Waiting || m_vif1DmaAwaitingCompletion),
                unsigned(m_path3Masked || !m_path3MaskedFifo.empty()), paths, vif1_regs.stat, vif1_regs.err);
            if (shapeReason == unsigned(d1_batch::Reject::GifRegister))
                std::fprintf(stderr, "[d1-film-register] field=%llu addr=%02x value=%016llx setup=%u armed=%u\n",
                    static_cast<unsigned long long>(field), unsigned(gifRejection.address),
                    static_cast<unsigned long long>(gifRejection.value), gifRejection.setup, unsigned(gifRejection.armed));
        }
        if (!p.chainData.empty())
        {
            processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    // Preserve the queue and its bytes on exceptions; recycle only after
    // successful delivery. The VIF parser already owns its separate input.
    for (auto& transfer : m_pendingVif1Transfers)
    {
        const size_t capacity = transfer.chainData.capacity();
        if (capacity <= kVif1ChainScratchLimit && capacity > vif1ChainScratch.capacity())
        {
            vif1ChainScratch.swap(transfer.chainData);
        }
    }
    m_pendingVif1Transfers.clear();
    if (hadVif1)
        ps2xResearchG4Observe(this, "vif_dma_batch_end", 0u, 0u, 0u, 0u, nullptr, 0u);

    if (m_gifArbiter && !workerHasPrefix)
        m_gifArbiter->drain();

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << channelBit);
        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
    }
    if (hadVif1)
    {
        m_vif1DmaAwaitingCompletion = true;
        resumeVif1();
    }
}

void d1_batch::recyclePrefixBuffer(std::vector<uint8_t>& bytes) noexcept
{
    if (bytes.capacity() <= kVif1ChainScratchLimit && bytes.capacity() > vif1ChainScratch.capacity())
    {
        vif1ChainScratch.swap(bytes);
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    // A completion latches its D_STAT status bit; it stays pending there until the kernel contract delivers it (unmasked, interrupts enabled)
    // or the guest acknowledges it with a W1C write.
    if (cause < 16u && ((0xE3FFu >> cause) & 1u) != 0u)
        m_ioRegisters[0x1000E010u] |= 1u << cause;
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    return causes;
}

void PS2Memory::discardCompletedDmacCauses()
{
    // Same queue state afterwards as an ignored consume, but the capacity stays
    // with the queue, so later completions do not allocate again.
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.clear();
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;

    if (pathId == GifPathId::Path3)
    {
        // A later PATH3 producer must follow the detached VIF1 prefix.
        d1_batch::finishPrefix(d1_batch::Fence::GifDma);
        if (m_path3Masked)
        {
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (m_gifArbiter)
    {
        // PATH1-Arena: der Arbiter-Direktweg gilt nur mit sofortigem Drain.
        if (pathId == GifPathId::Path1 && !drainImmediately && gs_path1_arena::current)
        {
            const gs_path1_arena::Suspend queued;
            m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
        }
        else
            m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    }
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::DmaVif);
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::DmaVif);
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    if (isGsPrivReg(address))
        d1_batch::finishPrefix(d1_batch::Fence::GsRead);
    ps2x::research::validateHardwareRoute(*this, address, 32u, false);
    if (address >= 0x10002000u && address < 0x10003000u)
    {
        if (!isIpuWordRegister(address, false))
            throw ps2x::iop::research::UnimplementedService("IPU unsupported word register read");
        serviceIpuInputDma(*this);
        const uint32_t result = m_ipuState->readWord(address);
        serviceIpuInputDma(*this);
        flushIpuInterrupt(*this, *m_ipuState);
        return result;
    }
    if (ps2x::iop::research::strictUnimplemented && isIpuDmaRegister(address))
    {
        // Only transfer-state polls may service the owned input path.
        // Ancillary TADR/ASR/SADR reads are plain, non-destructive latches.
        // A full FIFO retains STR/QWC and creates no completion on a read.
        if (((address & ~0xFFu) == 0x1000B400u || (address & ~0xFFu) == 0x1000B000u) && (address & 0xFFu) <= 0x20u)
            serviceIpuInputDma(*this);
        const auto current = m_ioRegisters.find(address);
        return current == m_ioRegisters.end() ? 0u : current->second;
    }
    switch (address)
    {
    case ps2x::sif::kSmflagAddress: return ps2x::sif::readSmflag(*this);
    case 0x10003C00u: return vif1_regs.stat;
    case 0x10003C20u: return vif1_regs.err;
    case 0x10003C30u: return vif1_regs.mark;
    default: break;
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count + static_cast<uint32_t>(timer.clockRemainder / kEeClockHz);
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset || regOff == 0x1010u)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        d1_batch::finishPrefix(d1_batch::Fence::GifState);
        uint32_t stat = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t mode = m_ioRegisters.count(0x10003010u) ? m_ioRegisters[0x10003010u] : 0u;
        const uint32_t ctrl = m_ioRegisters.count(0x10003000u) ? m_ioRegisters[0x10003000u] : 0u;

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address == 0x1000C000u ||
            (ps2x::iop::research::strictUnimplemented &&
             (address == 0x1000D000u || address == 0x1000D400u || address == 0x1000E000u)))
        {
            // SIF0 receive, actual scratchpad DMA channels and D_CTRL keep their
            // owned state. Querying these registers creates no completion.
            const auto current = m_ioRegisters.find(address);
            return current == m_ioRegisters.end() ? 0u : current->second;
        }
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            // In Strict mode these owned channels complete only in the actual
            // transfer path. Polling a failed or pending transfer is not completion.
            const bool strictOwnedChannel = ps2x::iop::research::strictUnimplemented &&
                                            (address == 0x10008000u || address == 0x1000A000u);
            if ((address & 0xFF) == 0x00 && address != 0x10009000u && !strictOwnedChannel)
            {
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {

            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}

// Private CPP linkage; no public Memory or game-context layout change.
void ps2xIpuSetEeCycle(PS2Memory &memory, uint64_t cycle) noexcept
{
    memory.m_ipuState->setEeCycle(cycle);
}
uint64_t ps2xIpuCyclesUntilEvent(const PS2Memory &memory, uint64_t cycle) noexcept
{
    const auto *adapter = memory.m_ipuState->existingBdecAdapter();
    if (!adapter || !adapter->active() || !adapter->hasProcessingDeadline())
        return std::numeric_limits<uint64_t>::max();
    return adapter->processingDeadline() > cycle ? adapter->processingDeadline() - cycle : 0u;
}
void ps2xServiceIpu(PS2Memory &memory)
{
    serviceIpuInputDma(memory);
}
