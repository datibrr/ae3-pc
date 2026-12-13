// Result cache for the VU1 timing replay (CLAUDE1, 12.11.2026; draft, not part of the runtime).
//
// Why it is exact: replay() reads start Ready fields only through max(cycle, ready).
// If every start Ready field (VF/VI/ACC) and efuResourceReady is <= the start
// cycle ("clean start" - always true after execute()'s resetScheduler() and after
// a completed program, whose last commit is at its completion cycle), the start
// values never change an issue cycle. The outcome is then a function of
// (pair runs, packet sizes, code) only, relative to the start cycle and the start
// write sequence. LatestWrite fields are only overwritten.
//
// The cache replays once from a canonical start (cycle C0, sequence S0, all Ready
// and LatestWrite zero). A field that is still zero afterwards was not written and
// keeps the caller's start value; every other field is C0/S0-relative and shifted.
// A start that is not clean bypasses the cache and calls replay() directly.
#pragma once

#include "ps2_vu1_timing_replay.h"

#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

namespace ps2x::vu1::timing
{
    class ReplayCache
    {
    public:
        explicit ReplayCache(size_t capacity = 256u) : m_capacity(capacity) {}

        uint64_t hits() const { return m_hits; }
        uint64_t misses() const { return m_misses; }
        uint64_t bypasses() const { return m_bypasses; }

        // Shift-invariant end-state change of one cached replay: exactly the fields apply()
        // shifts (canonical != 0), each as an offset with apply()'s unsigned modular arithmetic
        // (start + (canonical - base)). Fields not listed keep the caller's values.
        struct Delta
        {
            enum Kind : uint8_t { VfReady, VfLatest, ViReady, ViLatest, AccReady, AccLatest, EfuReady };
            struct Field { Kind kind; uint8_t index; uint64_t offset; }; // VF index = reg * 4 + lane
            std::vector<Field> fields;
            uint64_t sequenceOffset = 0;   // end.sequence - kBaseSequence
            std::vector<Kick> kickOffsets; // canonical - kBaseCycle
            Result result;                 // endCycle as offset
        };

        // apply() without the per-pair issue loop: same kicks, fields, sequence and result.
        static Result applyDelta(const Delta &delta, State &state, Kick *kickTimes)
        {
            const uint64_t cycle = state.cycle, sequence = state.sequence;
            for (size_t k = 0; kickTimes && k < delta.kickOffsets.size(); ++k)
                kickTimes[k] = Kick{cycle + delta.kickOffsets[k].issueCycle, cycle + delta.kickOffsets[k].submitCycle};
            for (const Delta::Field &field : delta.fields)
            {
                switch (field.kind)
                {
                case Delta::VfReady: state.vfReady[field.index >> 2][field.index & 3u] = cycle + field.offset; break;
                case Delta::VfLatest: state.vfLatest[field.index >> 2][field.index & 3u] = sequence + field.offset; break;
                case Delta::ViReady: state.viReady[field.index] = cycle + field.offset; break;
                case Delta::ViLatest: state.viLatest[field.index] = sequence + field.offset; break;
                case Delta::AccReady: state.accReady[field.index] = cycle + field.offset; break;
                case Delta::AccLatest: state.accLatest[field.index] = sequence + field.offset; break;
                case Delta::EfuReady: state.efuResourceReady = cycle + field.offset; break;
                }
            }
            state.sequence = sequence + delta.sequenceOffset;
            Result result = delta.result;
            result.endCycle = cycle + delta.result.endCycle;
            result.pipelineEndCycle = cycle + delta.result.pipelineEndCycle;
            state.cycle = result.endCycle;
            return result;
        }

        static bool cleanStart(const State &state)
        {
            if (state.efuResourceReady > state.cycle)
                return false;
            for (const auto &reg : state.vfReady)
                for (uint64_t ready : reg)
                    if (ready > state.cycle)
                        return false;
            for (uint64_t ready : state.viReady)
                if (ready > state.cycle)
                    return false;
            for (uint64_t ready : state.accReady)
                if (ready > state.cycle)
                    return false;
            return true;
        }

        // Same contract as replay(); codeGeneration must change whenever the code changes.
        template <class Decode, class OnIssue>
        Result replay(State &state, const Run *runs, uint32_t runCount,
                      const uint32_t *kickBytes, uint32_t kickCount, Kick *kickTimes,
                      uint32_t codeSize, uint64_t codeGeneration, Decode &&decode, OnIssue &&onIssue,
                      std::shared_ptr<const Delta> *deltaOut = nullptr)
        {
            if (!cleanStart(state))
            {
                ++m_bypasses;
                return timing::replay(state, runs, runCount, kickBytes, kickCount, kickTimes, codeSize, decode, onIssue);
            }
            const uint64_t key = hash(runs, runCount, kickBytes, kickCount, codeGeneration, codeSize);
            Entry *entry = find(key, runs, runCount, kickBytes, kickCount, codeGeneration, codeSize);
            if (!entry)
            {
                ++m_misses;
                if (m_entries.size() >= m_capacity)
                    m_entries.clear();
                Entry fresh;
                fresh.runs.assign(runs, runs + runCount);
                fresh.kickBytes.assign(kickBytes, kickBytes + kickCount);
                fresh.codeGeneration = codeGeneration;
                fresh.codeSize = codeSize;
                fresh.state.cycle = kBaseCycle;
                fresh.state.sequence = kBaseSequence;
                fresh.kicks.resize(kickCount);
                fresh.result = timing::replay(fresh.state, runs, runCount, kickBytes, kickCount, fresh.kicks.data(),
                                              codeSize, decode, [&](uint64_t, uint32_t, uint64_t cycle) {
                                                  fresh.issueOffsets.push_back(static_cast<uint32_t>(cycle - kBaseCycle));
                                              });
                // An incomplete replay may have stopped before the last run. Its issue
                // offsets cannot be applied to every input pair. Keep the direct replay's
                // partial-state and callback contract, and never cache failed inputs.
                if (!fresh.result.complete)
                    return timing::replay(state, runs, runCount, kickBytes, kickCount, kickTimes,
                                          codeSize, decode, onIssue);
                entry = &m_entries.emplace(key, std::move(fresh))->second;
                entry->delta = makeDelta(*entry);
            }
            else
                ++m_hits;
            if (deltaOut)
                *deltaOut = entry->delta;
            return apply(*entry, state, kickTimes, codeSize, onIssue);
        }

    private:
        static constexpr uint64_t kBaseCycle = uint64_t(1) << 40;
        static constexpr uint64_t kBaseSequence = uint64_t(1) << 40;

        struct Entry
        {
            std::vector<Run> runs;
            std::vector<uint32_t> kickBytes;
            uint64_t codeGeneration = 0;
            uint32_t codeSize = 0;
            State state;                          // canonical end state
            std::vector<Kick> kicks;              // canonical cycles
            std::vector<uint32_t> issueOffsets;   // per pair, relative to kBaseCycle
            Result result;
            std::shared_ptr<const Delta> delta;   // compact form of state/kicks/result above
        };

        static std::shared_ptr<const Delta> makeDelta(const Entry &entry)
        {
            auto delta = std::make_shared<Delta>();
            const State &end = entry.state;
            const auto add = [&](Delta::Kind kind, uint32_t index, uint64_t canonical, uint64_t base) {
                if (canonical != 0u)
                    delta->fields.push_back(Delta::Field{kind, static_cast<uint8_t>(index), canonical - base});
            };
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    add(Delta::VfReady, reg * 4u + lane, end.vfReady[reg][lane], kBaseCycle);
                    add(Delta::VfLatest, reg * 4u + lane, end.vfLatest[reg][lane], kBaseSequence);
                }
            for (uint32_t reg = 0; reg < 16u; ++reg)
            {
                add(Delta::ViReady, reg, end.viReady[reg], kBaseCycle);
                add(Delta::ViLatest, reg, end.viLatest[reg], kBaseSequence);
            }
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                add(Delta::AccReady, lane, end.accReady[lane], kBaseCycle);
                add(Delta::AccLatest, lane, end.accLatest[lane], kBaseSequence);
            }
            add(Delta::EfuReady, 0u, end.efuResourceReady, kBaseCycle);
            delta->sequenceOffset = end.sequence - kBaseSequence;
            for (const Kick &kick : entry.kicks)
                delta->kickOffsets.push_back(Kick{kick.issueCycle - kBaseCycle, kick.submitCycle - kBaseCycle});
            delta->result = entry.result;
            delta->result.endCycle = entry.result.endCycle - kBaseCycle;
            delta->result.pipelineEndCycle = entry.result.pipelineEndCycle - kBaseCycle;
            return delta;
        }

        static uint64_t mix(uint64_t hash, uint64_t value)
        {
            hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
            return hash;
        }

        static uint64_t hash(const Run *runs, uint32_t runCount, const uint32_t *kickBytes, uint32_t kickCount,
                             uint64_t codeGeneration, uint32_t codeSize)
        {
            uint64_t value = mix(mix(mix(0, codeGeneration), codeSize), runCount);
            for (uint32_t i = 0; i < runCount; ++i)
                value = mix(value, (uint64_t(runs[i].pc) << 16) | runs[i].pairs);
            value = mix(value, kickCount);
            for (uint32_t i = 0; i < kickCount; ++i)
                value = mix(value, kickBytes[i]);
            return value;
        }

        Entry *find(uint64_t key, const Run *runs, uint32_t runCount, const uint32_t *kickBytes, uint32_t kickCount,
                    uint64_t codeGeneration, uint32_t codeSize)
        {
            auto range = m_entries.equal_range(key);
            for (auto it = range.first; it != range.second; ++it)
            {
                Entry &entry = it->second;
                if (entry.codeGeneration != codeGeneration || entry.codeSize != codeSize ||
                    entry.runs.size() != runCount || entry.kickBytes.size() != kickCount)
                    continue;
                bool same = true;
                for (uint32_t i = 0; i < runCount && same; ++i)
                    same = entry.runs[i].pc == runs[i].pc && entry.runs[i].pairs == runs[i].pairs;
                if (same && kickCount != 0u)
                    same = std::memcmp(entry.kickBytes.data(), kickBytes, kickCount * sizeof(uint32_t)) == 0;
                if (same)
                    return &entry;
            }
            return nullptr;
        }

        template <class OnIssue>
        static Result apply(const Entry &entry, State &state, Kick *kickTimes, uint32_t codeSize, OnIssue &&onIssue)
        {
            const uint64_t cycle = state.cycle, sequence = state.sequence;
            const auto shiftCycle = [&](uint64_t canonical, uint64_t keep) {
                return canonical != 0u ? cycle + (canonical - kBaseCycle) : keep;
            };
            const auto shiftSequence = [&](uint64_t canonical, uint64_t keep) {
                return canonical != 0u ? sequence + (canonical - kBaseSequence) : keep;
            };
            // Issue cycles in executed order, with the pair's pc.
            uint64_t index = 0;
            for (const Run &run : entry.runs)
            {
                uint32_t pc = run.pc;
                for (uint32_t n = 0; n < run.pairs; ++n, ++index)
                {
                    onIssue(index, pc, cycle + entry.issueOffsets[index]);
                    pc = pc + 8u >= codeSize ? 0u : pc + 8u;
                }
            }
            for (size_t k = 0; kickTimes && k < entry.kicks.size(); ++k)
                kickTimes[k] = Kick{cycle + (entry.kicks[k].issueCycle - kBaseCycle),
                                    cycle + (entry.kicks[k].submitCycle - kBaseCycle)};
            const State &end = entry.state;
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t lane = 0; lane < 4u; ++lane)
                {
                    state.vfReady[reg][lane] = shiftCycle(end.vfReady[reg][lane], state.vfReady[reg][lane]);
                    state.vfLatest[reg][lane] = shiftSequence(end.vfLatest[reg][lane], state.vfLatest[reg][lane]);
                }
            for (uint32_t reg = 0; reg < 16u; ++reg)
            {
                state.viReady[reg] = shiftCycle(end.viReady[reg], state.viReady[reg]);
                state.viLatest[reg] = shiftSequence(end.viLatest[reg], state.viLatest[reg]);
            }
            for (uint32_t lane = 0; lane < 4u; ++lane)
            {
                state.accReady[lane] = shiftCycle(end.accReady[lane], state.accReady[lane]);
                state.accLatest[lane] = shiftSequence(end.accLatest[lane], state.accLatest[lane]);
            }
            state.efuResourceReady = shiftCycle(end.efuResourceReady, state.efuResourceReady);
            state.sequence = sequence + (end.sequence - kBaseSequence);
            Result result = entry.result;
            result.endCycle = cycle + (entry.result.endCycle - kBaseCycle);
            result.pipelineEndCycle = cycle + (entry.result.pipelineEndCycle - kBaseCycle);
            state.cycle = result.endCycle;
            return result;
        }

        size_t m_capacity;
        std::unordered_multimap<uint64_t, Entry> m_entries;
        uint64_t m_hits = 0, m_misses = 0, m_bypasses = 0;
    };
}
