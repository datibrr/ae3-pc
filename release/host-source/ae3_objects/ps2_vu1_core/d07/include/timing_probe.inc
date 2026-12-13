namespace timing = ps2x::vu1::timing;
if (useFinal && usedMulSecondary)
{
    auto& state = fallbackTiming.emplace();
    state.cycle = m_cycle;
    state.sequence = m_nextWriteSequence;
    state.efuResourceReady = m_efuResourceReady;
    static_assert(sizeof(state.vfReady) == sizeof(m_vfReady));
    static_assert(sizeof(state.vfLatest) == sizeof(m_vfLatestWrite));
    static_assert(sizeof(state.viReady) == sizeof(m_viReady));
    static_assert(sizeof(state.viLatest) == sizeof(m_viLatestWrite));
    static_assert(sizeof(state.accReady) == sizeof(m_accReady));
    static_assert(sizeof(state.accLatest) == sizeof(m_accLatestWrite));
    std::memcpy(state.vfReady, m_vfReady.data(), sizeof(state.vfReady));
    std::memcpy(state.vfLatest, m_vfLatestWrite.data(), sizeof(state.vfLatest));
    std::memcpy(state.viReady, m_viReady.data(), sizeof(state.viReady));
    std::memcpy(state.viLatest, m_viLatestWrite.data(), sizeof(state.viLatest));
    std::memcpy(state.accReady, m_accReady.data(), sizeof(state.accReady));
    std::memcpy(state.accLatest, m_accLatestWrite.data(), sizeof(state.accLatest));

    std::vector<timing::Run> runs;
    runs.reserve(result.blockCount);
    for (size_t index = 0; index < result.blockCount; ++index)
        runs.push_back({static_cast<uint16_t>(result.blockTrace[index]),
                        static_cast<uint16_t>(result.blockTrace[index] >> 16u)});
    std::vector<uint32_t> packetBytes;
    packetBytes.reserve(result.packetCount);
    for (size_t index = 0; index < result.packetCount; ++index)
        packetBytes.push_back(result.packets[index].size);
    std::vector<timing::Kick> kicks(result.packetCount);
    std::vector<uint64_t> pairIssues;
    pairIssues.reserve(static_cast<size_t>(finalResult.summary.pairs));
    std::vector<size_t> firstPair;
    firstPair.reserve(runs.size());
    size_t pair = 0;
    for (const auto& run : runs)
    {
        firstPair.push_back(pair);
        pair += run.pairs;
    }
    struct CompatibilityTimingCache
    {
        std::array<uint8_t, 16384u> code{};
        std::optional<timing::ReplayCache> replay;
    };
    static thread_local CompatibilityTimingCache cached;
    if (!cached.replay || std::memcmp(cached.code.data(), vuCode, codeSize) != 0)
    {
        std::memcpy(cached.code.data(), vuCode, codeSize);
        cached.replay.emplace(32u);
    }
    // The exact microcode image protects the decode key even across a reset
    // or a different PS2Memory that reused this generation number.
    const auto outcome = cached.replay->replay(state, runs.data(), static_cast<uint32_t>(runs.size()),
        packetBytes.data(), static_cast<uint32_t>(packetBytes.size()), kicks.data(), codeSize, 0u,
        [&](uint32_t pc) { return timing::fromDecoded(decodeInstructionPair(vuCode, pc)); },
        [&](uint64_t, uint32_t, uint64_t issue) { pairIssues.push_back(issue); });
    if (!outcome.complete)
        fail("native timing comparison could not replay the executed trace");

    for (size_t index = 0; index < result.storeCount; ++index)
    {
        const auto& store = result.stores[index];
        const uint32_t block = ae3::microvu::mulSecondary().storeBlock(&result, &store);
        if (block >= runs.size())
            fail("compatibility timing store block outside the executed trace");
        const uint32_t offset = (store.pairPc + codeSize - runs[block].pc) & (codeSize - 1u);
        if ((offset & 7u) != 0u || offset / 8u >= runs[block].pairs)
            fail("compatibility timing store pair outside the executed block");
        const uint64_t issue = pairIssues[firstPair[block] + offset / 8u];
        for (size_t packet = 0; packet < kicks.size(); ++packet)
        {
            const uint32_t source = (result.kickAddresses[packet] & (dataSize / 16u - 1u)) * 16u;
            if (timing::storeChangesPacket(issue, store.offset, kicks[packet].issueCycle, source,
                                          packetBytes[packet], dataSize))
                reject("store changes a pending compatibility PATH1 packet");
        }
    }
    if (fixtureWitness)
    {
        std::fprintf(stderr, "[madd-timing:cache] hits=%llu misses=%llu bypasses=%llu\n",
                     static_cast<unsigned long long>(cached.replay->hits()),
                     static_cast<unsigned long long>(cached.replay->misses()),
                     static_cast<unsigned long long>(cached.replay->bypasses()));
        std::fprintf(stderr, "[madd-timing] raw=%u pipeline=%llu end=%llu sequence=%llu\n",
                     result.microVuCycles, static_cast<unsigned long long>(outcome.pipelineEndCycle - m_cycle),
                     static_cast<unsigned long long>(outcome.endCycle - m_cycle),
                     static_cast<unsigned long long>(state.sequence));
        for (size_t packet = 0; packet < kicks.size(); ++packet)
            std::fprintf(stderr, "[madd-timing:kick] issue=%llu submit=%llu bytes=%u\n",
                         static_cast<unsigned long long>(kicks[packet].issueCycle - m_cycle),
                         static_cast<unsigned long long>(kicks[packet].submitCycle - m_cycle),
                         packetBytes[packet]);
    }
}
