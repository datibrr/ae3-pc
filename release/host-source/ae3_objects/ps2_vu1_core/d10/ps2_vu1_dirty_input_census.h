#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "vu1_dirty_write_mask.h"

namespace research_vu_time_model_b
{
    class DirtyInputCensus
    {
    public:
        static constexpr size_t chunkBytes = 256u;
        static constexpr size_t chunkCount = 64u;

        struct Owner
        {
            const void *interpreter = nullptr;
            const void *memory = nullptr;
            const uint8_t *data = nullptr;
            uint64_t codeGeneration = 0u;
        };

        struct Totals
        {
            uint64_t starts = 0u;
            uint64_t accepted = 0u;
            uint64_t engineRefusals = 0u;
            uint64_t callerRefusals = 0u;
            uint64_t oldBRetries = 0u;
            uint64_t ownerChanges = 0u;
            uint64_t generationChanges = 0u;
            uint64_t sampled = 0u;
            uint64_t skippedOwner = 0u;
            uint64_t skippedGeneration = 0u;
            uint64_t skippedNoCommit = 0u;
            uint64_t missingPairs = 0u;
            uint64_t missingBlocks = 0u;
            std::array<uint64_t, chunkCount + 1u> chunks{};
            std::array<uint64_t, chunkCount + 1u> runs{};
            std::array<uint64_t, chunkCount + 1u> markedChunks{};
            std::array<uint64_t, chunkCount + 1u> markedRuns{};
        };

        explicit DirtyInputCensus(uint64_t period = 127u) noexcept : m_period(period ? period : 127u) {}
        const Totals &totals() const noexcept { return m_totals; }

        void begin(Owner owner) noexcept
        {
            const bool sameOwner = m_owner.interpreter == owner.interpreter &&
                m_owner.memory == owner.memory && m_owner.data == owner.data;
            const bool sameGeneration = m_owner.codeGeneration == owner.codeGeneration;
            const bool hadOwner = m_totals.starts != 0u;
            ++m_totals.starts;
            if (hadOwner && !sameOwner)
                ++m_totals.ownerChanges;
            else if (hadOwner && !sameGeneration)
                ++m_totals.generationChanges;

            if (m_totals.starts % m_period == 0u)
            {
                if (hadOwner && !sameOwner)
                    ++m_totals.skippedOwner;
                else if (hadOwner && !sameGeneration)
                    ++m_totals.skippedGeneration;
                else if (!m_snapshotValid || !m_previousAccepted)
                    ++m_totals.skippedNoCommit;
                else
                    compare(owner);
            }

            m_owner = owner;
            m_snapshotValid = false;
            m_previousAccepted = false;
            m_engineRefused = false;
        }

        void engineRefused() noexcept { m_engineRefused = true; }
        void oldBRetry() noexcept { ++m_totals.oldBRetries; }

        void reject() noexcept
        {
            ++(m_engineRefused ? m_totals.engineRefusals : m_totals.callerRefusals);
            m_snapshotValid = false;
        }

        void rememberCommit(const uint8_t *physical) noexcept
        {
            ps2x::research::vu1::resetVu1WriteMask(m_owner.memory, physical);
            if ((m_totals.starts + 1u) % m_period == 0u)
            {
                std::memcpy(m_snapshot.data(), physical, m_snapshot.size());
                m_snapshotValid = true;
            }
        }

        void accepted() noexcept
        {
            ++m_totals.accepted;
            m_previousAccepted = true;
        }

    private:
        void compare(Owner owner) noexcept
        {
            uint64_t actual = 0u;
            const uint64_t marked = ps2x::research::vu1::currentVu1WriteMask(owner.memory, owner.data);
            size_t dirtyChunks = 0u;
            size_t dirtyRuns = 0u;
            bool previousDirty = false;
            for (size_t chunk = 0u; chunk < chunkCount; ++chunk)
            {
                const size_t offset = chunk * chunkBytes;
                const bool dirty = std::memcmp(m_snapshot.data() + offset,
                    owner.data + offset, chunkBytes) != 0;
                if (dirty)
                {
                    actual |= uint64_t{1} << chunk;
                    ++dirtyChunks;
                    if (!previousDirty)
                        ++dirtyRuns;
                }
                previousDirty = dirty;
            }

            ++m_totals.sampled;
            ++m_totals.chunks[dirtyChunks];
            ++m_totals.runs[dirtyRuns];
            ++m_totals.markedChunks[std::popcount(marked)];
            ++m_totals.markedRuns[std::popcount(marked & ~(marked << 1u))];
            const uint64_t missing = actual & ~marked;
            m_totals.missingPairs += missing != 0u;
            m_totals.missingBlocks += std::popcount(missing);
        }

        const uint64_t m_period;
        Owner m_owner;
        Totals m_totals;
        std::array<uint8_t, chunkBytes * chunkCount> m_snapshot{};
        bool m_snapshotValid = false;
        bool m_previousAccepted = false;
        bool m_engineRefused = false;
    };
}
