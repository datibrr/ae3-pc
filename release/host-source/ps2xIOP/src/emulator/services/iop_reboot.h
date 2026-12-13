#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace ps2x::iop::detail
{
    enum class IopRebootError
    {
        InvalidPacket,
        UnsupportedMode,
        UnsupportedArgument,
        DuplicateRequest,
        StaleGeneration,
        NoRequest,
        PostacceptOrder,
        NotQuiescent,
        MissingProvider,
        CounterExhausted,
        ImageUnavailable,
        InvalidImage,
        CryptoUnavailable,
        CallbackContext,
    };

    struct IopRebootRequest
    {
        uint64_t generation = 0u;
        uint64_t ticket = 0u;
        std::array<uint8_t, 104> packet{};
        uint32_t argumentLength = 0u;
        uint32_t mode = 0u;
        std::string argument;
        std::string imagePath;
    };

    class IopRebootDiagnostic final : public std::runtime_error
    {
    public:
        IopRebootDiagnostic(IopRebootError error, const char *reason, const IopRebootRequest &request = {})
            : std::runtime_error(describe(error, reason, request)),
              error(error), request(request)
        {
        }

        const IopRebootError error;
        const IopRebootRequest request;

    private:
        static std::string describe(IopRebootError error, const char *reason, const IopRebootRequest &request)
        {
            std::ostringstream out;
            out << "IOP reboot: " << reason << " error=" << static_cast<unsigned>(error)
                << " generation=" << request.generation << " ticket=" << request.ticket
                << " arglen=" << request.argumentLength << " mode=0x" << std::hex << request.mode
                << " argument_hex=";
            constexpr char digits[] = "0123456789abcdef";
            for (const unsigned char byte : request.argument)
                out << digits[byte >> 4u] << digits[byte & 15u];
            return out.str();
        }
    };

    struct IopRebootActivity
    {
        uint32_t callDepth = 0u;
        uint32_t runDepth = 0u;
        bool activeCpu = false;
        bool servicingDma = false;
        bool servicingCallbacks = false;
        bool bootCallbacks = false;
    };

    enum class IopRebootPhase
    {
        Running,
        Accepted,
        Reserved,
        PreparingProviders,
    };

    // Private L1 admission state. This object owns request bytes across the RAM reset.
    // It neither writes SIF flags nor declares the new boot complete.
    class IopRebootState
    {
    public:
        [[nodiscard]] uint64_t generation() const noexcept { return m_generation; }
        [[nodiscard]] uint64_t nextTicketForResearch() const noexcept { return m_nextTicket; }
        [[nodiscard]] IopRebootPhase phase() const noexcept { return m_phase; }
        [[nodiscard]] const std::optional<IopRebootRequest> &request() const noexcept { return m_request; }
        [[nodiscard]] uint32_t postacceptStage() const noexcept { return m_postacceptStage; }

        void admit(const std::array<uint8_t, 104> &packet)
        {
            IopRebootRequest request;
            request.generation = m_generation;
            request.packet = packet;
            const auto word = [&](size_t offset)
            {
                uint32_t value = 0u;
                std::memcpy(&value, packet.data() + offset, sizeof(value));
                return value;
            };
            request.argumentLength = word(16u);
            request.mode = word(20u);
            const size_t diagnosticLength = std::min<size_t>(request.argumentLength, 80u);
            request.argument.assign(reinterpret_cast<const char *>(packet.data() + 24u), diagnosticLength);
            if (word(0u) != 104u || word(4u) != 0u || word(8u) != 0x80000003u || word(12u) != 0u ||
                request.argumentLength == 0u || request.argumentLength > 79u ||
                request.argument.find('\0') != std::string::npos)
                throw IopRebootDiagnostic(IopRebootError::InvalidPacket, "invalid CMD3 header or argument length", request);
            if (request.mode != 0u)
                throw IopRebootDiagnostic(IopRebootError::UnsupportedMode, "unsupported observed mode", request);
            constexpr char prefix[] = "rom0:UDNL ";
            if (!request.argument.starts_with(prefix))
                throw IopRebootDiagnostic(IopRebootError::UnsupportedArgument, "unsupported observed updater/path", request);
            request.imagePath = request.argument.substr(sizeof(prefix) - 1u);
            if (request.imagePath != "cdrom0:\\IOPRP300.IMG" &&
                request.imagePath != "cdrom0:\\APEESC3\\IOPRP300.IMG")
                throw IopRebootDiagnostic(IopRebootError::UnsupportedArgument, "unsupported observed image path", request);
            if (m_phase != IopRebootPhase::Running || m_request)
                throw IopRebootDiagnostic(IopRebootError::DuplicateRequest, "request already pending or resetting", request);
            if (m_nextTicket == std::numeric_limits<uint64_t>::max())
                throw IopRebootDiagnostic(IopRebootError::CounterExhausted, "ticket space exhausted", request);
            request.ticket = m_nextTicket++;
            m_request = std::move(request);
            m_postacceptStage = 0u;
            m_phase = IopRebootPhase::Accepted;
        }

        // Observation only: the EE/SIF bridge owns all actual register writes.
        void observePostacceptClear(uint64_t generation, uint64_t ticket, uint32_t reg, uint32_t value)
        {
            requireRequest(generation, ticket);
            constexpr std::array<uint32_t, 4> registers{4u, 4u, 0x80000002u, 0x80000000u};
            constexpr std::array<uint32_t, 4> values{0x10000u, 0x20000u, 0u, 0u};
            if (m_phase != IopRebootPhase::Accepted || m_postacceptStage >= registers.size() ||
                reg != registers[m_postacceptStage] || value != values[m_postacceptStage])
                throw IopRebootDiagnostic(IopRebootError::PostacceptOrder, "postaccept clear order/value mismatch", *m_request);
            ++m_postacceptStage;
        }

        [[nodiscard]] IopRebootRequest reserveAtSafePoint(uint64_t generation, uint64_t ticket,
                                                         const IopRebootActivity &activity)
        {
            requireRequest(generation, ticket);
            requireQuiescent(activity);
            if (m_phase != IopRebootPhase::Accepted || m_postacceptStage != 4u)
                throw IopRebootDiagnostic(IopRebootError::PostacceptOrder, "EE postaccept clears not complete", *m_request);
            m_phase = IopRebootPhase::Reserved;
            return *m_request;
        }

        void requireQuiescent(const IopRebootActivity &activity) const
        {
            if (activity.callDepth != 0u || activity.runDepth != 0u || activity.activeCpu ||
                activity.servicingDma || activity.servicingCallbacks || activity.bootCallbacks)
                throw IopRebootDiagnostic(IopRebootError::NotQuiescent, "active IOP call/thread/callback prevents reset",
                                          m_request.value_or(IopRebootRequest{}));
        }

        void onReset()
        {
            if (m_generation == std::numeric_limits<uint64_t>::max())
                throw IopRebootDiagnostic(IopRebootError::CounterExhausted, "generation space exhausted");
            ++m_generation;
            m_postacceptStage = 0u;
            if (m_phase == IopRebootPhase::Reserved)
                m_phase = IopRebootPhase::PreparingProviders;
            else
            {
                m_phase = IopRebootPhase::Running;
                m_request.reset();
            }
        }

        void finishSelectedInitialization(uint64_t generation)
        {
            if (generation != m_generation)
                throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "old selected initialization generation");
            if (m_phase != IopRebootPhase::PreparingProviders || !m_request)
                throw IopRebootDiagnostic(IopRebootError::NoRequest, "no selected initialization to finish");
            // Called only after actual selected entries and registered callbacks return.
            // Hardware flags are produced by the original EESYNC callback, never here.
            m_phase = IopRebootPhase::Running;
            m_request.reset();
        }

        void requireProviderContinuation(uint64_t generation) const
        {
            if (generation != m_generation)
                throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "old provider generation",
                                          m_request.value_or(IopRebootRequest{}));
            if (m_phase != IopRebootPhase::PreparingProviders)
                throw IopRebootDiagnostic(IopRebootError::NoRequest, "no reserved reboot provider batch");
            throw IopRebootDiagnostic(IopRebootError::MissingProvider,
                                      "validated indexed IOPRP image loader not connected; boot incomplete",
                                      m_request.value_or(IopRebootRequest{}));
        }

    private:
        void requireRequest(uint64_t generation, uint64_t ticket) const
        {
            if (generation != m_generation)
                throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "old request generation",
                                          m_request.value_or(IopRebootRequest{}));
            if (!m_request || m_request->ticket != ticket)
                throw IopRebootDiagnostic(IopRebootError::NoRequest, "request ticket unavailable");
        }

        uint64_t m_generation = 0u;
        uint64_t m_nextTicket = 1u;
        IopRebootPhase m_phase = IopRebootPhase::Running;
        std::optional<IopRebootRequest> m_request;
        uint32_t m_postacceptStage = 0u;
    };
}
