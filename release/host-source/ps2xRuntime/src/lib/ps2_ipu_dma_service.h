// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside Memory.cpp's anonymous namespace. No independent register bank.
ps2x::ipu::BdecAdapter::OutputDmaView ipuOutputDmaView(const PS2Memory &memory)
{
    const auto channel = memory.m_ioRegisters.find(0x1000B000u);
    const auto qwc = memory.m_ioRegisters.find(0x1000B020u);
    return {channel != memory.m_ioRegisters.end() && (channel->second & 0x100u) != 0u,
            qwc == memory.m_ioRegisters.end() ? 0u : qwc->second};
}

uint32_t validateIpuOutputDma(PS2Memory &memory, uint32_t chcr, uint32_t madr, uint32_t qwc)
{
    const bool scratchpad = (madr & 0x80000000u) != 0u;
    const uint32_t physical = scratchpad ? madr & 0x3FF0u : madr & 0x1FFFFFFFu;
    const uint64_t limit = scratchpad ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
    if (chcr != 0x100u || qwc == 0u || qwc > 0xFFFFu || (madr & 0xFu) != 0u ||
        !(scratchpad ? memory.m_scratchpad : memory.getRDRAM()) || uint64_t(physical) + uint64_t(qwc) * 16u > limit)
    {
        std::ostringstream message;
        message << "Strict research: unsupported IPU output normal DMA chcr=0x" << std::hex << chcr
                << " madr=0x" << madr << " qwc=0x" << qwc;
        throw ps2x::iop::research::UnimplementedService(message.str());
    }
    return physical;
}

bool ipuDmaEnabled(const PS2Memory &memory)
{
    const auto control = memory.m_ioRegisters.find(0x1000E000u);
    const auto enable = memory.m_ioRegisters.find(0x1000F520u);
    return control != memory.m_ioRegisters.end() && (control->second & 1u) != 0u &&
           (enable == memory.m_ioRegisters.end() || (enable->second & 0x10000u) == 0u);
}

uint32_t drainIpuOutputDma(PS2Memory &memory, ps2x::ipu::BdecAdapter &adapter)
{
    const auto view = ipuOutputDmaView(memory);
    if (!view.active) return 0u;
    uint32_t &madr = memory.m_ioRegisters.at(0x1000B010u);
    uint32_t &qwc = memory.m_ioRegisters.at(0x1000B020u);
    (void)validateIpuOutputDma(memory, memory.m_ioRegisters.at(0x1000B000u), madr, qwc);
    if (!ipuDmaEnabled(memory)) return 0u;
    uint32_t transferred = 0u;
    std::array<uint8_t,16> bytes{};
    while (qwc != 0u && adapter.peekOutputQword(bytes))
    {
        // Full destination validation precedes the first peek/commit. memcpy cannot
        // reenter Memory, raise MMIO, or silently discard an output Qword.
        // DMAC bit31 selects Scratch[addr&3ff0], not the RDRAM alias at that offset.
        uint8_t *destination = (madr & 0x80000000u) != 0u
                                  ? memory.m_scratchpad + (madr & 0x3FF0u)
                                  : memory.getRDRAM() + (madr & 0x1FFFFFFFu);
        std::memcpy(destination, bytes.data(), bytes.size());
        adapter.commitOutputQword();
        madr += 16u;
        --qwc;
        ++transferred;
    }
    if (qwc == 0u) memory.completeDmacChannel(0x1000B000u, 3u);
    return transferred;
}

void serviceIpuInputDma(PS2Memory &memory)
{
    feedIpuInputDma(memory);
    auto &state = *memory.m_ipuState;
    auto *adapter = state.existingBdecAdapter();
    if (!adapter) return;
    for (;;)
    {
        const auto before = state.snapshot();
        const uint32_t outputBefore = adapter->outputQwords();
        const uint32_t dmaQwcBefore = ipuOutputDmaView(memory).qwc;
        const auto positionsBefore = adapter->resumePositions();
        const bool wasActive = adapter->active();
        (void)drainIpuOutputDma(memory, *adapter);
        if (adapter->active()) (void)adapter->progress(state.eeCycle(), ipuOutputDmaView(memory));
        feedIpuInputDma(memory);
        (void)drainIpuOutputDma(memory, *adapter);
        flushIpuInterrupt(memory, state); // INTC8 is independent of DMAC3.
        if (!adapter->active() || (adapter->hasProcessingDeadline() && state.eeCycle() < adapter->processingDeadline()))
            return;
        const auto after = state.snapshot();
        if (before.bitPointer == after.bitPointer && before.inputQwords == after.inputQwords &&
            outputBefore == adapter->outputQwords() && positionsBefore == adapter->resumePositions() &&
            dmaQwcBefore == ipuOutputDmaView(memory).qwc &&
            wasActive == adapter->active())
            return; // Real input/output stall; a later eligible event resumes it.
    }
}
