// SPDX-License-Identifier: GPL-3.0-or-later
// Private per-InitState BDEC adapter; Memory owns all DMA registers and RAM commits.
#pragma once
#include "ps2_ipu_init_state.h"
#include "bdec_import.h"
#include <algorithm>
#include <limits>
#include <optional>
#include <sstream>
#include <string>

namespace ps2x::ipu
{
    class BdecAdapter final : private bdec_import::Port
    {
    public:
        // A borrowed observation of the actual DMA3 owner, never a second bank.
        struct OutputDmaView { bool active; uint32_t qwc; };
        enum class Progress { Idle, Waiting, Completed };

        explicit BdecAdapter(InitState &state) : m_state(state) { m_kernel.emplace(static_cast<bdec_import::Port &>(*this)); }
        BdecAdapter(const BdecAdapter &) = delete;
        BdecAdapter &operator=(const BdecAdapter &) = delete;

        void begin(uint32_t command, uint64_t eeCycle, OutputDmaView dma)
        {
            const uint32_t opcode = command >> 28u;
            if ((opcode != 1u && opcode != 2u) || m_active || m_state.m_pending != InitState::Pending::None)
                fail("invalid IDEC/BDEC admission or active command replacement");
            m_now = eeCycle;
            m_dma = dma;
            m_command = command;
            m_state.m_lastOpcode = opcode;
            if (opcode == 1u)
                m_state.m_control = (m_state.m_control & ~0x07000000u) | 0x01000000u; // IDEC sets PCT=I_TYPE.
            m_state.m_control = (m_state.m_control & ~0x0000C000u) | 0x80000000u;
            m_state.m_topBusy = 0x80000000u; // Original IDEC/BDEC use SetTopBusy, not SetDataBusy.
            m_fillFailed = false;
            m_kernel->begin(command);
            m_active = true;
            scheduleProcessing(64u); // Original BDEC admission queues its first work.
        }

        Progress progress(uint64_t eeCycle, OutputDmaView dma)
        {
            if (!m_active) return Progress::Idle;
            if (eeCycle < m_now) fail("EE cycle moved backwards");
            m_now = eeCycle;
            m_dma = dma;
            if (m_hasDeadline && eeCycle < m_deadline) return Progress::Waiting;
            m_hasDeadline = false;
            m_fillFailed = false;
            bool complete = false;
            try { complete = m_kernel->progress(); }
            catch (const std::logic_error &error)
            {
                throw ps2x::iop::research::UnimplementedService(std::string("IPU BDEC decoder: ") + error.what());
            }
            if (!complete) return Progress::Waiting;
            m_active = false;
            m_state.m_topBusy = 0u;
            m_state.m_commandBusy = 0u;
            m_state.m_control &= ~0x80000000u;
            m_state.m_interrupt = true;
            return Progress::Completed;
        }

        // Memory validates the entire next DMA3 destination before this peek.
        // Only after a successful RAM write may it commit and update MADR/QWC.
        bool peekOutputQword(std::array<uint8_t,16> &bytes) const noexcept
        {
            if (m_outputCount == 0u) return false;
            bytes = m_output[m_read];
            return true;
        }
        void commitOutputQword()
        {
            if (m_outputCount == 0u) fail("output commit without a preceding available Qword");
            m_read = (m_read + 1u) % m_output.size();
            --m_outputCount;
            publishOutputCount();
        }
        uint32_t outputQwords() const noexcept { return static_cast<uint32_t>(m_outputCount); }
        bool active() const noexcept { return m_active; }
        bool inputStalled() const noexcept { return m_fillFailed; }
        bool hasProcessingDeadline() const noexcept { return m_hasDeadline; }
        uint64_t processingDeadline() const noexcept { return m_deadline; }
        const std::array<int,6> &resumePositions() const noexcept { return m_kernel->resumePositions(); }
        const bdec_import::decoder_t &decoderState() const noexcept { return m_kernel->decoderState(); }

        // Active cancellation is deliberately unsupported until separately bound
        // to a real DMA/decoder contract. Reject BEFORE touching either owner.
        void bclr(uint32_t command, OutputDmaView dma)
        {
            if ((command >> 28u) != 0u || m_active || dma.active)
                fail("BCLR with active BDEC/DMA3 is not established");
            m_state.issueCommand(command); // Retains output FIFO, IQ and DC predictors.
        }
        void writeControl(uint32_t value, OutputDmaView dma)
        {
            if ((value & 0x40000000u) != 0u && (m_active || dma.active))
                fail("soft reset with active BDEC/DMA3 is not established");
            m_state.writeControl(value);
            if ((value & 0x40000000u) != 0u)
            {
                m_output = {};
                m_read = m_write = m_outputCount = 0u;
                publishOutputCount();
                m_hasDeadline = false;
                // Do not recreate Kernel: original soft reset retains decoder/DC state.
            }
        }
        void resetCold()
        {
            if (m_state.existingBdecAdapter() == this)
                fail("owned adapter cold reset requires the whole Memory owner");
            m_kernel.reset();
            m_state.reset();
            m_output = {};
            m_read = m_write = m_outputCount = 0u;
            m_active = m_hasDeadline = m_fillFailed = false;
            m_now = m_deadline = 0u;
            m_command = 0u;
            m_kernel.emplace(static_cast<bdec_import::Port &>(*this));
        }

    private:
        [[noreturn]] static void fail(const char *reason)
        {
            throw ps2x::iop::research::UnimplementedService(std::string("IPU BDEC adapter: ") + reason);
        }
        bool fillInput(uint32_t bits) override
        {
            if (bits == 0u || bits > 32u) fail("unsupported bit-buffer request");
            const bool available = m_state.fillBuffer(bits);
            if (!available) m_fillFailed = true;
            return available;
        }
        uint32_t peekInput(uint32_t bits) const override
        {
            if (bits == 0u || bits > 32u || m_state.m_internalCount * 128u < m_state.m_bitPosition + bits)
            {
                std::ostringstream message;
                message << "IPU BDEC adapter: peek beyond existing internal bits bits=" << bits
                        << " byte_offset=" << m_state.m_bitPosition / 8u
                        << " bit_position=" << m_state.m_bitPosition
                        << " internal_qwords=" << m_state.m_internalCount
                        << " internal_bits=" << m_state.m_internalCount * 128u
                        << " available_bits=" << (m_state.m_internalCount * 128u >= m_state.m_bitPosition ? m_state.m_internalCount * 128u - m_state.m_bitPosition : 0u)
                        << " input_qwords=" << m_state.m_inputCount
                        << " fifo_read=" << m_state.m_readPosition << " fifo_write=" << m_state.m_writePosition
                        << " bdec_command=0x" << std::hex << m_command
                        << " cmd_data=0x" << m_state.m_commandData << " ctrl=0x" << m_state.m_control;
                message << " resume=" << std::dec;
                for (int position : m_kernel->resumePositions()) message << position << ',';
                throw ps2x::iop::research::UnimplementedService(message.str());
            }
            return m_state.peekBits(bits);
        }
        void advanceInput(uint32_t bits) override { m_state.advance(bits); }
        void alignInputByte() override
        {
            m_state.m_bitPosition = (m_state.m_bitPosition + 7u) & ~7u;
            m_state.advance(0u);
        }
        uint32_t controlWord() const override { return m_state.m_control; }
        const std::array<uint8_t,64> &intraQuantization() const override { return m_state.m_intra; }
        const std::array<uint8_t,64> &nonIntraQuantization() const override { return m_state.m_nonIntra; }
        const std::array<uint16_t,2> &thresholds() const override { return m_state.thresholds(); }
        bool outputDmaActive() const override { return m_dma.active; }
        uint32_t outputDmaQwc() const override { return m_dma.qwc; }
        uint32_t outputFifoQwords() const override { return static_cast<uint32_t>(m_outputCount); }
        uint32_t writeOutputQwords(const uint32_t *words, uint32_t qwords) override
        {
            if (!words || qwords == 0u) fail("invalid decoded output span");
            const size_t accepted = std::min<size_t>(qwords, m_output.size() - m_outputCount);
            const auto *bytes = reinterpret_cast<const uint8_t *>(words);
            for (size_t index = 0u; index < accepted; ++index)
            {
                std::memcpy(m_output[m_write].data(), bytes + index * 16u, 16u);
                m_write = (m_write + 1u) % m_output.size();
            }
            m_outputCount += accepted;
            publishOutputCount();
            return static_cast<uint32_t>(accepted);
        }
        void scheduleProcessing(uint32_t cycles) override
        {
            if (m_now > std::numeric_limits<uint64_t>::max() - cycles) fail("processing deadline overflow");
            m_deadline = m_now + cycles;
            m_hasDeadline = true;
        }
        void setErrorCode(bool value) override { setControlBit(0x4000u, value); }
        void setStartCode(bool value) override { setControlBit(0x8000u, value); }
        void setTop(uint32_t value) override { m_state.m_top = value; }
        void setCodedBlockPattern(uint32_t value) override
        {
            m_state.m_control = (m_state.m_control & ~0x3F00u) | ((value & 63u) << 8u);
        }
        void setControlBit(uint32_t bit, bool value) noexcept
        {
            m_state.m_control = value ? m_state.m_control | bit : m_state.m_control & ~bit;
        }
        void publishOutputCount() noexcept
        {
            m_state.m_control = (m_state.m_control & ~0xF0u) | (static_cast<uint32_t>(m_outputCount) << 4u);
        }

        InitState &m_state;
        std::optional<bdec_import::Kernel> m_kernel;
        std::array<std::array<uint8_t,16>,8> m_output{};
        size_t m_read = 0u, m_write = 0u, m_outputCount = 0u;
        OutputDmaView m_dma{false,0u};
        uint32_t m_command = 0u;
        uint64_t m_now = 0u, m_deadline = 0u;
        bool m_active = false, m_hasDeadline = false, m_fillFailed = false;
    };
}

inline ps2x::ipu::BdecAdapter &ps2x::ipu::InitState::bdecAdapter()
{
    if (!m_bdecAdapter) m_bdecAdapter = std::make_shared<BdecAdapter>(*this);
    return *m_bdecAdapter;
}
