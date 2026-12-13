if (fallbackTiming)
{
    const auto& state = *fallbackTiming;
    m_cycle = state.cycle;
    m_nextWriteSequence = state.sequence;
    m_efuResourceReady = state.efuResourceReady;
    std::memcpy(m_vfReady.data(), state.vfReady, sizeof(state.vfReady));
    std::memcpy(m_vfLatestWrite.data(), state.vfLatest, sizeof(state.vfLatest));
    std::memcpy(m_viReady.data(), state.viReady, sizeof(state.viReady));
    std::memcpy(m_viLatestWrite.data(), state.viLatest, sizeof(state.viLatest));
    std::memcpy(m_accReady.data(), state.accReady, sizeof(state.accReady));
    std::memcpy(m_accLatestWrite.data(), state.accLatest, sizeof(state.accLatest));
}
