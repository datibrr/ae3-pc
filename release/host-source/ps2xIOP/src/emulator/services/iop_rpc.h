#pragma once

#include "ps2x/iop/iop_types.h"
#include "ps2x/iop/research_failure.h"
#include "iop_reboot.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <unordered_map>

namespace ps2x::research { class ObservationWriter; }

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;
    class IopMemory;

    enum class IopModuleStartState : uint8_t
    {
        Loaded,
        Starting,
        Resident,
        NonResident,
        Failed,
    };

    struct RpcHandlerSource
    {
        int moduleId = 0;
        uint64_t generation = 0u;
        uint64_t inputBytes = 0u;
        std::array<uint8_t, 32> inputSha256{};
        uint32_t function = 0u;
        uint32_t gp = 0u;
        IopModuleStartState registrationState = IopModuleStartState::Loaded;
    };

    class IopGuestExecutor
    {
    public:
        virtual ~IopGuestExecutor() = default;

        [[nodiscard]] virtual bool ownsGuestFunction(uint32_t address) const noexcept
        {
            (void)address;
            return false;
        }

        [[nodiscard]] virtual std::optional<RpcHandlerSource> captureRpcHandlerSource(uint32_t address,
                                                                                         uint32_t gp) const noexcept
        {
            (void)address;
            (void)gp;
            return std::nullopt;
        }
        [[nodiscard]] virtual bool validateRpcHandlerSource(const RpcHandlerSource &source,
            const std::array<uint8_t, 32> &expectedInputSha256) const noexcept
        {
            (void)source;
            (void)expectedInputSha256;
            return false;
        }

        [[nodiscard]] virtual uint64_t enqueueRegisteredRpcCall(uint32_t queue, uint32_t function,
            uint32_t fno, uint32_t buffer, uint32_t bytes, uint32_t gp)
        {
            throw research::UnimplementedService("SIF queue: executor has no real kernel worker backend");
        }

        [[nodiscard]] virtual uint32_t executeGuestFunction(uint32_t address,
                                                            uint32_t a0,
                                                            uint32_t a1,
                                                            uint32_t a2,
                                                            uint32_t a3,
                                                            uint32_t gp) = 0;
        [[nodiscard]] virtual uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                                      uint32_t a0,
                                                                      uint32_t a1,
                                                                      uint32_t a2,
                                                                      uint32_t a3,
                                                                      uint32_t gp,
                                                                      uint32_t instructionBudget)
        {
            return executeGuestFunction(address, a0, a1, a2, a3, gp);
        }
        [[nodiscard]] virtual uint32_t executeGuestInterruptFunctionWithBudget(uint32_t address,
            uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t gp, uint32_t instructionBudget)
        {
            throw research::UnimplementedService("IOP guest interrupt: executor has no IRQ-context backend");
        }
    };

    class IopRpcBridge
    {
    public:
        IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel, IopRebootState &reboot);

        struct SendCompletion
        {
            uint32_t function = 0u;
            uint32_t argument = 0u;
            uint32_t gp = 0u;
            uint32_t dmaId = 0u;
        };

        ~IopRpcBridge();

        void reset();
        [[nodiscard]] std::optional<SendCompletion> takeSendCompletion() noexcept;
        [[nodiscard]] bool dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu,
                                                const IopGuestExecutor *executor = nullptr);
        [[nodiscard]] bool dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu,
                                                const IopGuestExecutor *executor = nullptr);
        [[nodiscard]] bool retrySifInitImport(const IopCpuState &cpu) const noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request, IopGuestExecutor &executor);
        void onSifTransfer(const SifTransfer &transfer, IopGuestExecutor &executor);
        void removeServersInRange(uint32_t base, uint32_t size);
        [[nodiscard]] bool hasPendingCalls() const noexcept { return !m_pendingRawCalls.empty(); }
        void requirePendingBudget(uint64_t currentCycle, uint64_t generation) const;
        [[nodiscard]] uint64_t nextPendingDeadline(uint64_t fallback) const noexcept;
        [[nodiscard]] std::string pendingCallDescription(uint32_t queue) const;
        void completeQueuedCall(uint32_t queue, IopCpuState &cpu, IopGuestExecutor &executor);

        [[nodiscard]] bool hasServer(uint32_t sid) const noexcept;
        [[nodiscard]] std::optional<RpcHandlerSource> serverSource(uint32_t sid) const noexcept;
        [[nodiscard]] bool hasSourceBoundServer(uint32_t sid, const std::array<uint8_t, 32> &expectedInputSha256,
                                                const IopGuestExecutor &executor) const noexcept;
        [[nodiscard]] size_t serverCount() const noexcept { return m_servers.size(); }
        void writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const;

    private:
        void deliverRawReply(const std::array<uint32_t, 16> &request, uint32_t outputBytes);
        [[nodiscard]] uint32_t sendCommandWithCallback(IopCpuState &cpu, const IopGuestExecutor *executor);
        [[nodiscard]] bool dispatchSifInit(uint16_t ordinal, IopCpuState &cpu);
        struct InitCall
        {
            uint16_t ordinal = 0u;
            uint32_t stack = 0u;
            bool waiting800 = false;
        };
        std::unordered_map<int, InitCall> m_initCalls;
        uint64_t m_initGeneration = 0u;
        bool m_rpcInitialized = false;
        int m_rpcEventFlag = 0;
        bool m_bootstrapPhase1 = false;

        struct RpcServer
        {
            uint32_t sid = 0;
            uint32_t serverData = 0;
            uint32_t function = 0;
            uint32_t gp = 0;
            uint32_t buffer = 0;
            uint32_t callback = 0;
            uint32_t callbackBuffer = 0;
            uint32_t queue = 0;
            uint64_t generation = 0u;
            std::optional<RpcHandlerSource> source;
        };

        struct PendingRawCall
        {
            RpcServer server;
            std::array<uint32_t, 16> request{};
            uint32_t receiveAddress = 0u;
            // Immutable ranges admitted from the Original EE read-only request.
            uint32_t memoryCardDataAddress = 0u;
            uint32_t memoryCardDataBytes = 0u;
            uint32_t memoryCardAlignmentAddress = 0u;
            uint32_t auxiliaryDataAddress = 0u;
            uint32_t auxiliaryDmaId = 0u;
            bool auxiliaryDmaPolled = false;
            uint64_t deadline = 0u;
            std::string description;
        };
        std::unordered_map<uint32_t, PendingRawCall> m_pendingRawCalls;
        IopHost &m_host;
        IopMemory &m_memory;
        IopKernel &m_kernel;
        IopRebootState &m_reboot;
        std::unordered_map<uint32_t, RpcServer> m_servers;
        std::array<std::array<uint32_t, 16>, 32> m_rpcReplyPool{};
        std::array<std::array<uint32_t, 16>, 32> m_rpcIndexedReplyPool{};
        uint32_t m_rpcReplyCursor = 0u;
        uint32_t m_nextDmaId = 1u;
        uint32_t m_getOtherPacket = 0u,m_getOtherId = 1u;
        std::array<uint32_t, 32> m_iopSregs{};
        bool m_sifInitialized = false;
        uint32_t m_commandBuffer = 0u;
        uint32_t m_userCommandBuffer = 0u;
        uint32_t m_userCommandCount = 0u;
        uint32_t m_userCommandPacket = 0u;
        bool m_userCommandActive = false;
        uint32_t m_eeCommandBuffer = 0u;
        bool m_bootstrapAcknowledged = false;
        std::optional<SendCompletion> m_sendCompletion;
        struct PeerReceipt
        {
            uint32_t address = 0u;
            uint32_t size = 0u;
            std::array<uint8_t, 112> bytes{};
        };
        std::optional<PeerReceipt> m_peerReceipt;
        [[nodiscard]] bool deliverRawCommandWithReceipt(const void *packet, size_t size);
        std::unordered_set<uint32_t> m_committedDmaIds;
    };
}
