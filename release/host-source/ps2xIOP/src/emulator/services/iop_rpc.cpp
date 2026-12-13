#include "iop_rpc.h"

#include "../core/iop_cpu.h"
#include "../core/iop_sio2.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "../core/iop_sif_smflag.h"
#include "../core/iop_sif_command_receive_host.h"
#include "../iop_emulator_const.h"
#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/research_failure.h"
#include "ps2x/research_observation.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <sstream>
#include <type_traits>
#include <vector>

namespace ps2x::iop::detail
{
    void IopRpcBridge::writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const
    {
        const std::string key(prefix);
        const auto keys = [](const auto &items) {
            using Key = typename std::decay_t<decltype(items)>::key_type;
            std::vector<Key> result;
            result.reserve(items.size());
            for (const auto &[id, item] : items) result.push_back(id);
            std::sort(result.begin(), result.end());
            return result;
        };
        const auto source = [&](const std::string &item, const RpcHandlerSource &value) {
            writer.scalar(item + ".moduleId", value.moduleId);
            writer.scalar(item + ".generation", value.generation);
            writer.scalar(item + ".inputBytes", value.inputBytes);
            writer.bytes(item + ".inputSha256", value.inputSha256.data(), value.inputSha256.size());
            writer.scalar(item + ".function", value.function); writer.scalar(item + ".gp", value.gp);
            writer.scalar(item + ".registrationState", value.registrationState);
        };
        const auto server = [&](const std::string &item, const RpcServer &value) {
#define IOP_SERVER_FIELD(name) writer.scalar(item + "." #name, value.name)
            IOP_SERVER_FIELD(sid); IOP_SERVER_FIELD(serverData); IOP_SERVER_FIELD(function);
            IOP_SERVER_FIELD(gp); IOP_SERVER_FIELD(buffer); IOP_SERVER_FIELD(callback);
            IOP_SERVER_FIELD(callbackBuffer); IOP_SERVER_FIELD(queue); IOP_SERVER_FIELD(generation);
#undef IOP_SERVER_FIELD
            writer.value(item + ".source.present", value.source.has_value());
            if (value.source) source(item + ".source", *value.source);
        };
        writer.value(key + ".schema", 1u);
#define IOP_RPC_FIELD(name) writer.scalar(key + "." #name, m_##name)
        IOP_RPC_FIELD(initGeneration); IOP_RPC_FIELD(rpcInitialized); IOP_RPC_FIELD(rpcEventFlag);
        IOP_RPC_FIELD(bootstrapPhase1); IOP_RPC_FIELD(rpcReplyCursor); IOP_RPC_FIELD(nextDmaId);
        IOP_RPC_FIELD(getOtherPacket); IOP_RPC_FIELD(getOtherId); IOP_RPC_FIELD(sifInitialized);
        IOP_RPC_FIELD(commandBuffer); IOP_RPC_FIELD(userCommandBuffer); IOP_RPC_FIELD(userCommandCount);
        IOP_RPC_FIELD(userCommandPacket); IOP_RPC_FIELD(userCommandActive); IOP_RPC_FIELD(eeCommandBuffer);
        IOP_RPC_FIELD(bootstrapAcknowledged);
#undef IOP_RPC_FIELD
        writer.value(key + ".initCalls.count", m_initCalls.size());
        for (const auto id : keys(m_initCalls))
        {
            const auto &call = m_initCalls.at(id);
            const std::string item = key + ".initCalls." + std::to_string(id);
            writer.scalar(item + ".ordinal", call.ordinal); writer.scalar(item + ".stack", call.stack);
            writer.scalar(item + ".waiting800", call.waiting800);
        }
        writer.value(key + ".servers.count", m_servers.size());
        for (const auto id : keys(m_servers))
            server(key + ".servers." + std::to_string(id), m_servers.at(id));
        writer.value(key + ".pendingRawCalls.count", m_pendingRawCalls.size());
        for (const auto id : keys(m_pendingRawCalls))
        {
            const auto &call = m_pendingRawCalls.at(id);
            const std::string item = key + ".pendingRawCalls." + std::to_string(id);
            server(item + ".server", call.server);
            for (size_t index = 0u; index < call.request.size(); ++index)
                writer.scalar(item + ".request." + std::to_string(index), call.request[index]);
#define IOP_RAW_CALL_FIELD(name) writer.scalar(item + "." #name, call.name)
            IOP_RAW_CALL_FIELD(receiveAddress); IOP_RAW_CALL_FIELD(memoryCardDataAddress);
            IOP_RAW_CALL_FIELD(memoryCardDataBytes); IOP_RAW_CALL_FIELD(memoryCardAlignmentAddress);
            IOP_RAW_CALL_FIELD(auxiliaryDataAddress); IOP_RAW_CALL_FIELD(auxiliaryDmaId);
            IOP_RAW_CALL_FIELD(auxiliaryDmaPolled); IOP_RAW_CALL_FIELD(deadline);
#undef IOP_RAW_CALL_FIELD
            // description is diagnostic prose, not pending guest state.
        }
        for (size_t slot = 0u; slot < m_rpcReplyPool.size(); ++slot)
            for (size_t word = 0u; word < m_rpcReplyPool[slot].size(); ++word)
            {
                const std::string suffix = "." + std::to_string(slot) + "." + std::to_string(word);
                writer.scalar(key + ".rpcReplyPool" + suffix, m_rpcReplyPool[slot][word]);
                writer.scalar(key + ".rpcIndexedReplyPool" + suffix, m_rpcIndexedReplyPool[slot][word]);
            }
        for (size_t index = 0u; index < m_iopSregs.size(); ++index)
            writer.scalar(key + ".iopSregs." + std::to_string(index), m_iopSregs[index]);
        writer.value(key + ".sendCompletion.present", m_sendCompletion.has_value());
        if (m_sendCompletion)
        {
            writer.scalar(key + ".sendCompletion.function", m_sendCompletion->function);
            writer.scalar(key + ".sendCompletion.argument", m_sendCompletion->argument);
            writer.scalar(key + ".sendCompletion.gp", m_sendCompletion->gp);
            writer.scalar(key + ".sendCompletion.dmaId", m_sendCompletion->dmaId);
        }
        writer.value(key + ".peerReceipt.present", m_peerReceipt.has_value());
        if (m_peerReceipt)
        {
            if (m_peerReceipt->size > m_peerReceipt->bytes.size())
                throw std::logic_error("IOP observation: peer receipt exceeds stored bytes");
            writer.scalar(key + ".peerReceipt.address", m_peerReceipt->address);
            writer.scalar(key + ".peerReceipt.size", m_peerReceipt->size);
            writer.bytes(key + ".peerReceipt.bytes", m_peerReceipt->bytes.data(), m_peerReceipt->size);
        }
        const std::vector<uint32_t> committed = [&] {
            std::vector<uint32_t> result(m_committedDmaIds.begin(), m_committedDmaIds.end());
            std::sort(result.begin(), result.end());
            return result;
        }();
        writer.value(key + ".committedDmaIds.count", committed.size());
        for (size_t index = 0u; index < committed.size(); ++index)
            writer.scalar(key + ".committedDmaIds." + std::to_string(index), committed[index]);
    }

    namespace
    {
        std::array<uint32_t, 2> directReplyBuffers(IopHost &host,
            const std::array<uint32_t, 16> &request, uint32_t commandBuffer, uint32_t receiveBytes = 448u)
        {
            uint32_t receive = 0u, completion = 0u;
            const auto valid = [](uint32_t raw, uint32_t physical, uint32_t bytes) {
                constexpr uint32_t eeRamBytes = 32u * 1024u * 1024u;
                return physical == (raw & 0x1FFFFFFFu) && physical != 0u &&
                    (physical & 63u) == 0u && physical < eeRamBytes && bytes <= eeRamBytes - physical;
            };
            if ((receiveBytes != 144u && receiveBytes != 448u) ||
                !host.normalizeGuestAddress(request[10], receive) ||
                !host.normalizeGuestAddress(request[5], completion) ||
                !valid(request[10], receive, receiveBytes) || !valid(request[5], completion, 64u) ||
                !valid(commandBuffer, commandBuffer, 128u))
                throw research::UnimplementedService("SIF direct reply: folded, unaligned or non-RAM EE buffer");
            const uint64_t receiveEnd = static_cast<uint64_t>(receive) + receiveBytes;
            const uint64_t completionEnd = static_cast<uint64_t>(completion) + 64u;
            const uint64_t commandEnd = static_cast<uint64_t>(commandBuffer) + 128u;
            if ((receive < completionEnd && completion < receiveEnd) ||
                (receive < commandEnd && commandBuffer < receiveEnd) ||
                (completion < commandEnd && commandBuffer < completionEnd))
                throw research::UnimplementedService("SIF direct reply: overlapping EE reply, completion or command buffers");
            return {receive, completion};
        }

        uint32_t mcGetInfoDataBuffer(IopHost &host, IopMemory &memory,
                                    uint32_t buffer, uint32_t receive, uint32_t commandBuffer)
        {
            std::array<uint32_t, 12> words{};
            uint32_t destination = 0u;
            constexpr uint32_t bytes = 192u;
            constexpr uint32_t eeRamBytes = 32u * 1024u * 1024u;
            if (!memory.readRam(buffer, words.data(), sizeof(words)) ||
                words[1] > 1u || words[2] != 0u ||
                words[3] > 1u || words[4] > 1u || words[5] > 1u ||
                !host.normalizeGuestAddress(words[7], destination) || destination == 0u ||
                destination != (words[7] & 0x1FFFFFFFu) || (destination & 63u) != 0u ||
                destination >= eeRamBytes || bytes > eeRamBytes - destination)
                throw research::UnimplementedService("SIF MC GetInfo: unsupported output flags or physical192B target");
            const uint64_t end = static_cast<uint64_t>(destination) + bytes;
            if ((destination < static_cast<uint64_t>(receive) + 4u && receive < end) ||
                (destination < static_cast<uint64_t>(commandBuffer) + 128u && commandBuffer < end))
                throw research::UnimplementedService("SIF MC GetInfo: overlapping auxiliary/result/command buffers");
            std::array<uint8_t, bytes> probe{};
            if (!host.readGuest(destination, probe.data(), probe.size()))
                throw research::UnimplementedService("SIF MC GetInfo: inaccessible192B target");
            return destination;
        }

        // Original EE413a80/413be0/413e30/4143d0, SCES-53642.
        // Admit only the read-only methods and tested bounded request sizes.
        // Original MCSERV/MCMAN still parse paths, FAT and file data themselves.
        struct McReadBuffers
        {
            uint32_t data = 0u, bytes = 0u, alignment = 0u;
        };

        McReadBuffers mcReadBuffers(IopHost &host, IopMemory &memory,
            uint32_t fno, uint32_t buffer, uint32_t receive, uint32_t commandBuffer, bool writable = false)
        {
            std::array<uint32_t, 261> words{};
            const uint32_t inputBytes = (fno == 2u || fno == 13u) ? 1044u : 48u;
            if (!memory.readRam(buffer, words.data(), inputBytes))
                throw research::UnimplementedService("SIF MC read: inaccessible Original request");
            const auto target = [&](uint32_t raw, uint32_t bytes, uint32_t alignment) {
                uint32_t physical = 0u;
                constexpr uint32_t ramBytes = 32u * 1024u * 1024u;
                if (!host.normalizeGuestAddress(raw, physical) || physical == 0u ||
                    physical != (raw & 0x1FFFFFFFu) || (physical & (alignment - 1u)) != 0u ||
                    physical >= ramBytes || bytes > ramBytes - physical)
                    throw research::UnimplementedService("SIF MC read: unsupported physical EE output");
                const uint64_t end = static_cast<uint64_t>(physical) + bytes;
                if ((physical < static_cast<uint64_t>(receive) + 4u && receive < end) ||
                    (physical < static_cast<uint64_t>(commandBuffer) + 128u && commandBuffer < end))
                    throw research::UnimplementedService("SIF MC read: overlapping output/result/command buffers");
                std::vector<uint8_t> probe(bytes);
                if (!host.readGuest(physical, probe.data(), probe.size()))
                    throw research::UnimplementedService("SIF MC read: inaccessible EE output");
                return physical;
            };
            McReadBuffers result;
            if (fno == 2u || fno == 13u)
            {
                const char *path = reinterpret_cast<const char *>(words.data()) + 20u;
                if (words[0] > 1u || words[1] != 0u ||
                    std::find(path, path + 1024u, '\0') == path + 1024u || path[0] == '\0' ||
                    (fno == 2u ? (words[2] != 1u && !(writable && words[2] == 0x202u)) : (words[2] > 1u || words[3] == 0u || words[3] > 10u)))
                    throw research::UnimplementedService("SIF MC read: unsupported port/slot/path/open flags/directory bound");
                if (fno == 13u)
                {
                    result.bytes = words[3] * 64u;
                    result.data = target(words[4], result.bytes, 64u);
                }
            }
            else if (fno == 3u || fno == 5u)
            {
                if (static_cast<int32_t>(words[0]) < 0)
                    throw research::UnimplementedService("SIF MC read: unsupported descriptor");
                if (fno == 5u)
                {
                    if (words[3] == 0u || words[3] > 10240u)
                        throw research::UnimplementedService("SIF MC read: unsupported read length");
                    result.bytes = words[3];
                    result.data = target(words[6], result.bytes, 1u);
                    result.alignment = target(words[7], 192u, 64u);
                    if (result.data < static_cast<uint64_t>(result.alignment) + 192u &&
                        result.alignment < static_cast<uint64_t>(result.data) + result.bytes)
                        throw research::UnimplementedService("SIF MC read: overlapping data/alignment buffers");
                }
            }
            else throw research::UnimplementedService("SIF MC read: unsupported method");
            return result;
        }
    }

    IopRpcBridge::IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel, IopRebootState &reboot)
        : m_host(host), m_memory(memory), m_kernel(kernel), m_reboot(reboot)
    {
        if (auto *flags = dynamic_cast<IopSifSmflagHost *>(&host))
        {
            if (!m_memory.attachSifSmflag(flags))
                throw research::UnimplementedService("SIF SMFLAG: conflicting IOP owner");
        }
    }

    IopRpcBridge::~IopRpcBridge()
    {
        m_memory.detachSifSmflag(dynamic_cast<IopSifSmflagHost *>(&m_host));
    }

    void IopRpcBridge::reset()
    {
        m_servers.clear();
        m_pendingRawCalls.clear();
        m_rpcReplyPool = {};
        m_rpcIndexedReplyPool = {};
        m_rpcReplyCursor = 0u;
        m_sendCompletion.reset();
        m_committedDmaIds.clear();
        m_nextDmaId = 1u;
        m_getOtherPacket = 0u;
        m_getOtherId = 1u;
        m_iopSregs = {};
        m_sifInitialized = false;
        m_userCommandBuffer = 0u;
        m_userCommandCount = 0u;
        m_userCommandPacket = 0u;
        m_userCommandActive = false;
        m_peerReceipt.reset();
        m_eeCommandBuffer = 0u;
        m_bootstrapAcknowledged = false;
        m_bootstrapPhase1 = false;
        m_initCalls.clear();
        m_initGeneration = m_kernel.generation();
        m_rpcInitialized = false;
        m_rpcEventFlag = 0;
        m_commandBuffer = m_memory.allocate(128u, 16u);
        if (m_commandBuffer == 0u || !m_memory.zeroRam(m_commandBuffer, 128u) ||
            !m_host.publishSifCommandBuffer(m_commandBuffer))
        {
            m_commandBuffer = 0u;
            if constexpr (research::strictUnimplemented)
                throw research::UnimplementedService("SIF CMD2 bootstrap: command buffer publication unavailable");
        }
    }

    std::optional<IopRpcBridge::SendCompletion> IopRpcBridge::takeSendCompletion() noexcept
    {
        std::optional<SendCompletion> result = m_sendCompletion;
        m_sendCompletion.reset();
        return result;
    }

    bool IopRpcBridge::dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu,
                                                    const IopGuestExecutor *executor)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // sceSifDma2Init
        case 5: // sceSifInit
            m_sifInitialized = true;
            setV0(0u);
            return true;
        case 24: // Original SIFMAN24: write mask, return stable SMFLAG readback.
            m_memory.write32(0x1D000030u, cpu.gpr[4]);
            setV0(m_memory.read32(0x1D000030u));
            return true;
        case 7: // sceSifSetDma
        {
            constexpr uint32_t kDescriptorSize = 16u;
            constexpr uint32_t kMaxDescriptors = 32u;
            const uint32_t descriptorAddress = cpu.gpr[4];
            const uint32_t descriptorCount = cpu.gpr[5];
            PendingRawCall *mcInfo = nullptr;
            const auto activeQueue = m_kernel.activeRpcQueue(cpu);
            if (activeQueue)
            {
                const auto call = m_pendingRawCalls.find(*activeQueue);
                if (call != m_pendingRawCalls.end() && call->second.server.sid == 0x80000400u &&
                    call->second.request[8] == 1u)
                    mcInfo = &call->second;
            }
            if (mcInfo)
            {
                constexpr std::array<uint8_t, 32> originalMcserv{
                    0x50,0x06,0xb0,0xdd,0x65,0x0f,0xa4,0x16,0xd0,0x3a,0x55,0x9b,0xc8,0xe3,0xba,0xe8,
                    0xa7,0xae,0x95,0xbe,0x81,0xf3,0xe4,0xf3,0xfd,0x9b,0xd5,0x24,0xfa,0x27,0xe0,0x00};
                m_kernel.requireCurrentStack(cpu, 0u, 168u);
                const auto *owner = m_kernel.currentThread();
                const uint32_t sp = IopMemory::physicalAddress(cpu.gpr[29]);
                if (executor == nullptr || !m_kernel.isCurrentThreadCpu(cpu) ||
                    mcInfo->server.generation != m_kernel.generation() ||
                    !hasSourceBoundServer(mcInfo->server.sid, originalMcserv, *executor) ||
                    cpu.gpr[28] != mcInfo->server.gp || m_memory.interruptControl() != 0u ||
                    mcInfo->auxiliaryDmaId != 0u || descriptorCount != 1u ||
                    IopMemory::physicalAddress(descriptorAddress) != sp + 0xD0u ||
                    static_cast<uint64_t>(sp) + 248u > static_cast<uint64_t>(owner->stackBase) + owner->stackSize)
                    throw research::UnimplementedService("SIF MC GetInfo: auxiliary DMA lacks original source/owner/frame contract");
            }
            if (descriptorAddress == 0u || descriptorCount == 0u || descriptorCount > kMaxDescriptors)
            {
                setV0(0u);
                return true;
            }

            struct PendingTransfer
            {
                uint32_t source = 0u;
                uint32_t destination = 0u;
                uint32_t size = 0u;
            };

            std::array<uint32_t, kMaxDescriptors * 4u> descriptorWords{};
            const size_t descriptorBytes = static_cast<size_t>(descriptorCount) * kDescriptorSize;
            if (!m_memory.readRam(descriptorAddress, descriptorWords.data(), descriptorBytes))
            {
                setV0(0u);
                return true;
            }

            if (mcInfo &&
                (IopMemory::physicalAddress(descriptorWords[0]) != IopMemory::physicalAddress(cpu.gpr[29]) + 16u ||
                 (descriptorWords[1] & 0x1FFFFFFFu) != mcInfo->auxiliaryDataAddress ||
                 descriptorWords[2] != 192u || descriptorWords[3] != 0u ||
                 mcGetInfoDataBuffer(m_host, m_memory, mcInfo->server.buffer,
                     mcInfo->receiveAddress, m_eeCommandBuffer) != mcInfo->auxiliaryDataAddress))
                throw research::UnimplementedService("SIF MC GetInfo: original192B DMA descriptor/target changed");

            std::optional<McReadBuffers> mcRead;
            if (activeQueue)
            {
                const auto call = m_pendingRawCalls.find(*activeQueue);
                if (call != m_pendingRawCalls.end() && call->second.server.sid == 0x80000400u &&
                    (call->second.request[8] == 13u || call->second.request[8] == 5u))
                {
                    constexpr std::array<uint8_t, 32> originalMcserv{
                        0x50,0x06,0xb0,0xdd,0x65,0x0f,0xa4,0x16,0xd0,0x3a,0x55,0x9b,0xc8,0xe3,0xba,0xe8,
                        0xa7,0xae,0x95,0xbe,0x81,0xf3,0xe4,0xf3,0xfd,0x9b,0xd5,0x24,0xfa,0x27,0xe0,0x00};
                    if (executor == nullptr || !m_kernel.isCurrentThreadCpu(cpu) ||
                        cpu.gpr[28] != call->second.server.gp ||
                        !hasSourceBoundServer(call->second.server.sid, originalMcserv, *executor))
                        throw research::UnimplementedService("SIF MC read: DMA lacks Original source/owner/GP");
                    // GetDir mutates its request buffer while enumerating.
                    // Keep the admitted EE ranges from enqueue, not that cursor.
                    mcRead = McReadBuffers{call->second.memoryCardDataAddress,
                        call->second.memoryCardDataBytes, call->second.memoryCardAlignmentAddress};
                }
            }
            std::array<PendingTransfer, kMaxDescriptors> pending{};
            uint32_t pendingCount = 0u;
            uint32_t largestTransfer = 0u;
            for (uint32_t i = 0u; i < descriptorCount; ++i)
            {
                const uint32_t source = descriptorWords[i * 4u + 0u];
                // SIFMAN emits an EE DMA-tag destination, not an EE CPU virtual address.
                const uint32_t destination = descriptorWords[i * 4u + 1u] & 0x1FFFFFFFu;
                const int32_t signedSize = static_cast<int32_t>(descriptorWords[i * 4u + 2u]);
                if (signedSize <= 0)
                    continue;

                const uint32_t size = static_cast<uint32_t>(signedSize);
                if (mcRead)
                {
                    const auto contained = [&](uint32_t start, uint32_t bytes) {
                        return start != 0u && destination >= start &&
                            static_cast<uint64_t>(destination) + size <= static_cast<uint64_t>(start) + bytes;
                    };
                    if (descriptorWords[i * 4u + 3u] != 0u ||
                        (!contained(mcRead->data, mcRead->bytes) && !contained(mcRead->alignment, 192u)))
                        throw research::UnimplementedService("SIF MC read: DMA outside admitted Original output");
                }
                if (!m_memory.ownsRamRange(source, size))
                {
                    setV0(0u);
                    return true;
                }
                for (const auto &[queue, call] : m_pendingRawCalls)
                {
                    const auto overlaps = [&](uint32_t start, uint32_t bytes) {
                        return start != 0u && destination < static_cast<uint64_t>(start) + bytes &&
                            start < static_cast<uint64_t>(destination) + size;
                    };
                    if ((overlaps(call.memoryCardDataAddress, call.memoryCardDataBytes) ||
                         overlaps(call.memoryCardAlignmentAddress, 192u)) &&
                        (!activeQueue || *activeQueue != queue || !mcRead))
                        throw research::UnimplementedService("SIF MC read: foreign DMA overlaps pending output");
                    if (call.auxiliaryDataAddress == 0u)
                        continue;
                    const uint64_t end = static_cast<uint64_t>(destination) + size;
                    if (destination < static_cast<uint64_t>(call.auxiliaryDataAddress) + 192u &&
                        call.auxiliaryDataAddress < end && (!activeQueue || *activeQueue != queue || &call != mcInfo))
                        throw research::UnimplementedService("SIF MC GetInfo: foreign DMA overlaps pending auxiliary output");
                }
                pending[pendingCount++] = {source, destination, size};
                largestTransfer = std::max(largestTransfer, size);
            }

            // IOP-side sceSifSetDma sends IOP RAM to the EE. Validate all EE
            // destinations before committing any write so a bad chain cannot
            // partially update guest memory, but maybe we could skip this check if we trust the EE-side SIF driver to validate the chain ?!
            // TODO check later
            std::vector<uint8_t> scratch(largestTransfer);
            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                uint32_t normalizedDestination = 0u;
                if (!m_host.normalizeGuestAddress(transfer.destination, normalizedDestination) ||
                    normalizedDestination != transfer.destination ||
                    !m_host.readGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    if constexpr (research::strictUnimplemented)
                    {
                        std::ostringstream message;
                        message << "SIF DMA: invalid physical EE destination=0x" << std::hex
                                << transfer.destination << " size=0x" << transfer.size;
                        throw research::UnimplementedService(message.str());
                    }
                    setV0(0u);
                    return true;
                }
            }

            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_memory.readRam(transfer.source, scratch.data(), transfer.size) || !m_host.writeGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t dmaId = m_nextDmaId++;
            m_committedDmaIds.insert(dmaId);
            if (mcInfo)
                mcInfo->auxiliaryDmaId = dmaId;
            if constexpr (research::strictUnimplemented)
            {
                for (uint32_t i = 0u; i < pendingCount; ++i)
                {
                    const PendingTransfer &transfer = pending[i];
                    std::ostringstream detail;
                    detail << "SIF DMA committed id=0x" << std::hex << dmaId
                           << " source=0x" << transfer.source
                           << " destination=0x" << transfer.destination
                           << " bytes=0x" << transfer.size;
                    m_host.log(LogLevel::Debug, detail.str());
                }
            }
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            {
                m_nextDmaId = 1u;
        m_getOtherPacket = 0u;
        m_getOtherId = 1u;
            }
            setV0(dmaId);
            return true;
        }
        case 32: // Original SIFMAN0101: bounded dbcSignalData2 completion.
        {
            constexpr uint32_t kDescriptorOffset = 0x2730u;
            constexpr uint32_t kCallbackOffset = 0x2F4u;
            constexpr uint32_t kRecordBytes = 128u;
            constexpr uint32_t kEeRamBytes = 32u * 1024u * 1024u;
            const uint32_t descriptor = cpu.gpr[4];
            const uint32_t callback = cpu.gpr[6];
            // The import owner/version/context are checked by Impl before entry.
            if (descriptor < kDescriptorOffset || descriptor >= IopMemory::RamSize ||
                cpu.gpr[5] != 1u || cpu.gpr[7] != 0u || m_sendCompletion ||
                m_kernel.currentThreadId() == 0 || m_memory.interruptControl() != 0u)
                throw research::UnimplementedService("sifman32: unsupported DBC call or pending completion");
            const uint32_t base = descriptor - kDescriptorOffset;
            const uint32_t port = cpu.gpr[16]; // Original dbcman31c saved handle-to-port result.
            const uint32_t index = cpu.gpr[18]; // Original dbcman31c saved the selected buffer index.
            if (base > IopMemory::RamSize - 0x2D80u || port >= 16u || index >= 2u ||
                callback != base + kCallbackOffset || cpu.gpr[31] != base + 0x3D8u ||
                !m_memory.ownsRamRange(base, 0x2D80u))
                throw research::UnimplementedService("sifman32: unsupported DBC owner or buffer selection");
            // Keep the original relocated callback; it reads its own semaphore
            // and invokes the real thsemap7 import. No host-side semaphore signal.
            const uint32_t semaphoreAddress = base + 0x2770u;
            const std::array<uint32_t, 10> expectedCallback{
                0x3C040000u | ((semaphoreAddress + 0x8000u) >> 16u),
                0x8C840000u | (semaphoreAddress & 0xFFFFu),
                0x27BDFFE8u, 0xAFBF0010u,
                0x0C000000u | ((base + 0x2288u) >> 2u), 0u,
                0x8FBF0010u, 0u, 0x03E00008u, 0x27BD0018u};
            std::array<uint32_t, 10> callbackWords{};
            if (!m_memory.readRam(callback, callbackWords.data(), sizeof(callbackWords)) ||
                callbackWords != expectedCallback ||
                static_cast<int32_t>(m_memory.read32(semaphoreAddress)) <= 0)
                throw research::UnimplementedService("sifman32: DBC callback or semaphore unavailable");
            std::array<uint32_t, 4> words{};
            if (!m_memory.readRam(descriptor, words.data(), sizeof(words)) ||
                words[0] == 0u || words[0] > IopMemory::RamSize - kRecordBytes ||
                !m_memory.ownsRamRange(words[0], kRecordBytes) ||
                words[2] != kRecordBytes || words[3] != 0u)
                throw research::UnimplementedService("sifman32: unsupported DBC data descriptor");
            const uint32_t record = base + 0x2A40u + port * 48u;
            const uint32_t destination = words[1] & 0x1FFFFFFFu;
            uint32_t normalized = 0u;
            if (static_cast<int32_t>(m_memory.read32(record)) <= 0 ||
                words[1] != m_memory.read32(record + 0x28u + index * 4u) ||
                destination == 0u || (destination & 63u) != 0u || destination >= kEeRamBytes ||
                kRecordBytes > kEeRamBytes - destination ||
                !m_host.normalizeGuestAddress(words[1], normalized) || normalized != destination)
                throw research::UnimplementedService("sifman32: invalid registered physical EE buffer");
            // Reuse the existing IOP-to-EE transfer, all destination probes, ID
            // allocation and committed-ID tracking. Publish completion only after
            // that complete copy succeeds; never inject an EE event or UI state.
            if (!dispatchSifManImport(7u, cpu) || cpu.gpr[2] == 0u)
                throw research::UnimplementedService("sifman32: DBC data copy did not commit");
            // Original INTRMANI DMA trampoline supplies this GP, not caller GP.
            m_sendCompletion = SendCompletion{callback, 0u, 0xFFFF0000u, cpu.gpr[2]};
            return true;
        }
        case 8: // sceSifDmaStat
        {
            const auto queue = m_kernel.activeRpcQueue(cpu);
            if (queue)
            {
                const auto call = m_pendingRawCalls.find(*queue);
                if (call != m_pendingRawCalls.end() && call->second.auxiliaryDataAddress != 0u)
                {
                    if (!m_kernel.isCurrentThreadCpu(cpu) || call->second.auxiliaryDmaId == 0u ||
                        cpu.gpr[4] != call->second.auxiliaryDmaId || !m_committedDmaIds.contains(cpu.gpr[4]))
                        throw research::UnimplementedService("SIF MC GetInfo: poll has no actual committed auxiliary DMA");
                    call->second.auxiliaryDmaPolled = true;
                }
            }
            if constexpr (research::strictUnimplemented)
            {
                // FSV initializes its previous-transfer slot to zero. All
                // supported L1 copies commit synchronously before an ID is
                // returned, so that empty slot has no active DMA to wait for.
                // Unknown positive IDs still require an actual provider.
                if (cpu.gpr[4] != 0u && !m_committedDmaIds.contains(cpu.gpr[4]))
                {
                    std::ostringstream detail;
                    detail << "SIF DmaStat: unknown transfer ID=0x" << std::hex << cpu.gpr[4]
                           << " pc=0x" << cpu.pc << " ra=0x" << cpu.gpr[31];
                    throw research::UnimplementedService(detail.str());
                }
            }
            setV0(0xFFFFFFFFu);
            return true;
        }
        case 29: // sceSifCheckInit
            setV0(m_sifInitialized ? 1u : 0u);
            return true;
        default:
            if constexpr (research::strictUnimplemented)
                return false;
            setV0(0u);
            return true;
        }
    }

    bool IopRpcBridge::dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu,
                                             const IopGuestExecutor *executor)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // Original InitCmd: producer followed by a real event wait.
        case 14: // Original InitRpc: wait100, owned setup/SREG0, wait800.
            return dispatchSifInit(ordinal, cpu);
        case 5:
        case 9:
        case 11:
        case 15:
        case 16:
            setV0(0);
            return true;
        case 8: // Original330: replace user handlers, return the old pointer.
        {
            const uint32_t buffer = cpu.gpr[4];
            const uint32_t count = cpu.gpr[5];
            constexpr uint32_t kHandlerSize = 12u;
            if ((count != 0u && (buffer == 0u || count > IopMemory::RamSize / kHandlerSize ||
                                !m_memory.ownsRamRange(buffer, count * kHandlerSize))) ||
                (count == 0u && buffer != 0u))
                throw research::UnimplementedService("sifcmd8: user handler buffer is not an owned table");
            const uint32_t previous = m_userCommandBuffer;
            m_userCommandBuffer = buffer;
            m_userCommandCount = count;
            setV0(previous);
            return true;
        }
        case 10: // Original360: register a user handler in Set8's table.
        {
            const uint32_t command = cpu.gpr[4];
            const uint32_t function = cpu.gpr[5];
            if ((command & 0x80000000u) != 0u || command >= m_userCommandCount ||
                m_userCommandBuffer == 0u)
                throw research::UnimplementedService("sifcmd10: unsupported system command or absent user slot");
            const uint64_t slot = static_cast<uint64_t>(m_userCommandBuffer) + command * uint64_t{12u};
            if (slot > std::numeric_limits<uint32_t>::max() ||
                !m_memory.ownsRamRange(static_cast<uint32_t>(slot), 12u) ||
                (function != 0u && ((function & 3u) != 0u || !m_memory.ownsRamRange(function, 4u))))
                throw research::UnimplementedService("sifcmd10: unowned user slot or handler");
            const uint32_t address = static_cast<uint32_t>(slot);
            m_memory.write32(address, function);
            m_memory.write32(address + 4u, cpu.gpr[6]);
            setV0(address); // Original returns the selected entry, not zero.
            return true;
        }
        case 6: // Original28: read the IOP endpoint's SREG word.
        case 7: // Original40: store and return the supplied value.
        {
            const uint32_t index = cpu.gpr[4];
            if (index >= m_iopSregs.size())
                throw research::UnimplementedService("sifcmd6/7: SREG index outside original32-word table");
            if (ordinal == 7u)
                m_iopSregs[index] = cpu.gpr[5];
            setV0(m_iopSregs[index]);
            return true;
        }
        case 28: // sceSifSendCmd with IOP completion callback
            setV0(sendCommandWithCallback(cpu, executor));
            return true;
        case 12: // sceSifSendCmd
        case 13: // isceSifSendCmd
        {
            constexpr uint32_t kHeaderSize = 16u;
            constexpr uint32_t kMaxPacketSize = 112u;
            const uint32_t commandId = cpu.gpr[4];
            const uint32_t packetAddress = cpu.gpr[5];
            const uint32_t packetSize = cpu.gpr[6];
            const uint32_t extraSource = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            if (commandId == 0x80000011u)
            {
                // FILEIO0212 helper0528 sends original worker completion bytes.
                // The original EE SDK handler copies results and signals its semaphore.
                constexpr uint32_t kCapacity = 1088u;
                const auto server = m_servers.find(0x80000001u);
                if (ordinal != 13u || packetSize != 16u || !m_sifInitialized ||
                    !m_rpcInitialized || !m_bootstrapAcknowledged || !m_bootstrapPhase1 ||
                    m_eeCommandBuffer == 0u || m_initGeneration != m_kernel.generation() ||
                    m_reboot.phase() != IopRebootPhase::Running || m_kernel.currentThreadId() == 0 ||
                    server == m_servers.end() || server->second.function < 0x1E68u)
                    throw research::UnimplementedService("FILEIO CMD11: unavailable live server, worker or generation");
                const uint32_t base = IopMemory::physicalAddress(server->second.function) - 0x1E68u;
                const uint32_t stack = IopMemory::physicalAddress(stackPointer);
                const auto stackOwner = m_memory.allocationContaining(stack);
                if (base > IopMemory::RamSize - 0x4280u ||
                    !m_memory.ownsRamRange(base, 0x4280u) || cpu.gpr[28] != server->second.gp ||
                    server->second.serverData != base + 0x3358u || server->second.buffer != base + 0x33A0u ||
                    IopMemory::physicalAddress(cpu.gpr[31]) != base + 0x59Cu ||
                    m_memory.read32(base + 0x528u) != 0x27BDFFC0u ||
                    m_memory.read32(base + 0x574u) != 0x24060010u ||
                    m_memory.read32(base + 0x59Cu) != 0x00408021u ||
                    m_memory.read32(base + 0x323Cu) != 0x30303033u ||
                    !stackOwner || stack > IopMemory::RamSize - 64u ||
                    static_cast<uint64_t>(stack) + 64u > static_cast<uint64_t>(stackOwner->address) + stackOwner->size ||
                    !m_memory.ownsRamRange(stack, 64u) ||
                    IopMemory::physicalAddress(packetAddress) != stack + 24u)
                    throw research::UnimplementedService("FILEIO CMD11: original helper, GP, stack or module owner mismatch");

                std::array<uint32_t, 4> packet{};
                if (!m_memory.readRam(packetAddress, packet.data(), sizeof(packet)))
                    throw research::UnimplementedService("FILEIO CMD11: unavailable original packet");
                const uint32_t index = packet[3];
                const uint32_t destination = m_memory.read32(stack + 16u);
                const uint32_t bytes = m_memory.read32(stack + 20u);
                const uint32_t source = IopMemory::physicalAddress(extraSource);
                if (index > 1u || index != m_memory.read32(base + 0x324Cu) ||
                    destination != m_memory.read32(base + 0x32F0u + index * 4u) ||
                    (bytes != 32u && bytes != 164u) || bytes > kCapacity ||
                    source < stackOwner->address || source > IopMemory::RamSize - bytes ||
                    static_cast<uint64_t>(source) + bytes > static_cast<uint64_t>(stackOwner->address) + stackOwner->size ||
                    !m_memory.ownsRamRange(extraSource, bytes))
                    throw research::UnimplementedService("FILEIO CMD11: invalid slot, registered target or owned payload extent");

                // Probe complete capacities without altering them. These are two
                // original F255 pointers, not inferred packet lengths or host buffers.
                const auto eeRange = [&](uint32_t address, uint32_t count)
                {
                    uint32_t physical = 0u;
                    std::array<uint8_t, kCapacity> probe{};
                    if (count == 0u || count > probe.size() ||
                        !m_host.normalizeGuestAddress(address, physical) || physical == 0u ||
                        physical != (address & 0x1FFFFFFFu) ||
                        physical > std::numeric_limits<uint32_t>::max() - count ||
                        !m_host.readGuest(address, probe.data(), count))
                        throw research::UnimplementedService("FILEIO CMD11: invalid EE data range");
                    return physical;
                };
                const auto overlap = [](uint32_t a, uint32_t sizeA, uint32_t b, uint32_t sizeB)
                {
                    return static_cast<uint64_t>(a) < static_cast<uint64_t>(b) + sizeB &&
                           static_cast<uint64_t>(b) < static_cast<uint64_t>(a) + sizeA;
                };
                const uint32_t buffer0 = eeRange(m_memory.read32(base + 0x32F0u), kCapacity);
                const uint32_t buffer1 = eeRange(m_memory.read32(base + 0x32F4u), kCapacity);
                const uint32_t peer = eeRange(m_eeCommandBuffer, 128u);
                if ((buffer0 & 63u) != 0u || (buffer1 & 63u) != 0u ||
                    overlap(buffer0, kCapacity, buffer1, kCapacity) ||
                    overlap(buffer0, kCapacity, peer, 128u) || overlap(buffer1, kCapacity, peer, 128u))
                    throw research::UnimplementedService("FILEIO CMD11: overlapping or unaligned EE buffers");

                std::array<uint32_t, 41> payload{};
                if (!m_memory.readRam(extraSource, payload.data(), bytes))
                    throw research::UnimplementedService("FILEIO CMD11: failed original completion read");
                const uint32_t operation = payload[1];
                const uint32_t caller = IopMemory::physicalAddress(m_memory.read32(stack + 60u));
                const bool open = operation == 0u && bytes == 32u && caller == base + 0x6A0u;
                const bool close = operation == 1u && bytes == 32u && caller == base + 0x734u;
                const bool read = operation == 2u && bytes == 164u && caller == base + 0xADCu;
                if ((!open && !close && !read) || source != stack + (read ? 96u : 80u) ||
                    payload[0] > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) ||
                    payload[3] != 4u)
                    throw research::UnimplementedService("FILEIO CMD11: unsupported original completion family or result size");
                const uint32_t result = eeRange(payload[2], 4u);
                if ((result & 3u) != 0u || overlap(result, 4u, peer, 128u) ||
                    overlap(result, 4u, buffer0, kCapacity) || overlap(result, 4u, buffer1, kCapacity))
                    throw research::UnimplementedService("FILEIO CMD11: invalid EE result word");
                if (read)
                {
                    // Original Read completion carries two bounded edge fragments;
                    // the SDK, not this bridge, copies them to their EE destinations.
                    for (unsigned edge = 0; edge < 2u; ++edge)
                    {
                        const uint32_t count = payload[5u + edge];
                        if (count > 64u)
                            throw research::UnimplementedService("FILEIO CMD11: Read edge exceeds original64B field");
                        if (count != 0u)
                        {
                            const uint32_t target = eeRange(payload[7u + edge], count);
                            if (overlap(target, count, peer, 128u) || overlap(target, count, result, 4u) ||
                                overlap(target, count, buffer0, kCapacity) || overlap(target, count, buffer1, kCapacity))
                                throw research::UnimplementedService("FILEIO CMD11: invalid Read edge destination");
                        }
                    }
                }
                packet[0] = packetSize | (bytes << 8u);
                packet[1] = destination;
                packet[2] = commandId;
                if (!m_memory.writeRam(packetAddress, packet.data(), 12u))
                    throw research::UnimplementedService("FILEIO CMD11: failed original header write");
                std::array<uint8_t, 128> peerProbe{};
                if (!m_host.readGuest(m_eeCommandBuffer, peerProbe.data(), peerProbe.size()))
                    throw research::UnimplementedService("FILEIO CMD11: missing receive peer");
                if (peerProbe[0] != 0u)
                {
                    setV0(0u); // Original0528 retries; do not accept a DMA ID.
                    return true;
                }
                // Preserve every original completion byte, including fd/error and
                // Read fragments. Data precedes the raw SIF0 packet and DMAC IRQ5.
                if (!m_host.writeGuest(destination, payload.data(), bytes))
                    throw research::UnimplementedService("FILEIO CMD11: completion data copy failed");
                if (!deliverRawCommandWithReceipt(packet.data(), sizeof(packet)))
                {
                    setV0(0u); // No packet/IRQ committed; original helper retries.
                    return true;
                }
                const uint32_t dmaId = m_nextDmaId++;
                m_committedDmaIds.insert(dmaId);
                if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                    m_nextDmaId = 1u;
        m_getOtherPacket = 0u;
        m_getOtherId = 1u;
                setV0(dmaId);
                return true;
            }
            if (commandId == 0x80000013u)
            {
                // Existing FILEIO0212 ready notification from original2298.
                // Keep this known boot dependency off the generic HLE fallback.
                const uint32_t caller = IopMemory::physicalAddress(cpu.gpr[31]);
                const uint32_t stack = IopMemory::physicalAddress(stackPointer);
                const uint32_t base = caller >= 0x2350u ? caller - 0x2350u : IopMemory::RamSize;
                const auto owner = m_memory.allocationContaining(stack);
                if (ordinal != 12u || packetSize != 16u || extraSource != 0u ||
                    !m_sifInitialized || !m_rpcInitialized || !m_bootstrapAcknowledged || !m_bootstrapPhase1 ||
                    m_eeCommandBuffer == 0u || m_initGeneration != m_kernel.generation() ||
                    m_reboot.phase() != IopRebootPhase::Running || m_kernel.currentThreadId() == 0 ||
                    base > IopMemory::RamSize - 0x4280u || !m_memory.ownsRamRange(base, 0x4280u) ||
                    m_memory.read32(base + 0x2298u) != 0x27BDFFC0u ||
                    m_memory.read32(base + 0x2334u) != 0x34840013u ||
                    m_memory.read32(base + 0x2350u) != 0x00408021u ||
                    m_memory.read32(base + 0x323Cu) != 0x30303033u ||
                    !owner || stack > IopMemory::RamSize - 64u ||
                    static_cast<uint64_t>(stack) + 64u > static_cast<uint64_t>(owner->address) + owner->size ||
                    !m_memory.ownsRamRange(stack, 64u) ||
                    IopMemory::physicalAddress(packetAddress) != stack + 24u ||
                    m_memory.read32(stack + 16u) != 0u || m_memory.read32(stack + 20u) != 0u)
                    throw research::UnimplementedService("FILEIO CMD13: invalid original ready owner, caller or packet");
                std::array<uint32_t, 4> packet{};
                if (!m_memory.readRam(packetAddress, packet.data(), sizeof(packet)))
                    throw research::UnimplementedService("FILEIO CMD13: unavailable original ready packet");
                packet[0] = 16u;
                packet[1] = 0u;
                packet[2] = commandId;
                if (!m_memory.writeRam(packetAddress, packet.data(), 12u))
                    throw research::UnimplementedService("FILEIO CMD13: failed original header write");
                if (!deliverRawCommandWithReceipt(packet.data(), sizeof(packet)))
                {
                    setV0(0u);
                    return true;
                }
                const uint32_t dmaId = m_nextDmaId++;
                m_committedDmaIds.insert(dmaId);
                if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                    m_nextDmaId = 1u;
        m_getOtherPacket = 0u;
        m_getOtherId = 1u;
                setV0(dmaId);
                return true;
            }
            if (commandId == 0x80000001u)
            {
                // Original file3 sends its actual ring pointer (30), then its
                // acknowledgement (31), to the opposite EE SREG endpoint.
                if (ordinal != 12u || packetSize != 24u || extraSource != 0u ||
                    packetAddress == 0u || !m_memory.ownsRamRange(packetAddress, 24u) ||
                    stackPointer > std::numeric_limits<uint32_t>::max() - 24u ||
                    !m_memory.ownsRamRange(stackPointer + 16u, 8u) ||
                    m_memory.read32(stackPointer + 16u) != 0u ||
                    m_memory.read32(stackPointer + 20u) != 0u ||
                    !m_bootstrapAcknowledged || !m_bootstrapPhase1 || m_eeCommandBuffer == 0u ||
                    m_initGeneration != m_kernel.generation())
                    throw research::UnimplementedService("sifcmd12: unsupported file3 SREG response shape or peer");
                std::array<uint32_t, 6> packet{};
                if (!m_memory.readRam(packetAddress, packet.data(), sizeof(packet)) ||
                    (packet[4] != 30u && packet[4] != 31u))
                    throw research::UnimplementedService("sifcmd12: unsupported file3 SREG response index");
                packet[0] = 24u;
                packet[1] = 0u;
                packet[2] = commandId;
                // Original420 updates the caller's first12 bytes before DMA.
                // Value/option words remain caller-owned; no readiness seed.
                if (!m_memory.writeRam(packetAddress, packet.data(), 12u))
                    throw research::UnimplementedService("sifcmd12: failed original packet-header write");
                if (!deliverRawCommandWithReceipt(packet.data(), sizeof(packet)))
                {
                    // A busy/unarmed receive DMA has not accepted this packet.
                    // Original file3 retries after vblank0101 export4; no completion ID.
                    setV0(0u);
                    return true;
                }
                const uint32_t dmaId = m_nextDmaId++;
                m_committedDmaIds.insert(dmaId);
                if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                    m_nextDmaId = 1u;
        m_getOtherPacket = 0u;
        m_getOtherId = 1u;
                setV0(dmaId);
                return true;
            }
            if constexpr (research::strictUnimplemented)
                throw research::UnimplementedService("sifcmd12/13: unknown original command form; no HLE completion substitute");
            const uint32_t extraDestination = m_memory.read32(stackPointer + 16u);
            const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stackPointer + 20u));

            if (packetAddress == 0u || packetSize < kHeaderSize || packetSize > kMaxPacketSize ||
                !m_memory.ownsRamRange(packetAddress, packetSize))
            {
                setV0(0u);
                return true;
            }

            std::array<uint8_t, kMaxPacketSize> packet{};
            if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            {
                setV0(0u);
                return true;
            }

            uint32_t extraSize = 0u;
            if (signedExtraSize > 0)
            {
                extraSize = static_cast<uint32_t>(signedExtraSize);
                if (extraSource == 0u || extraDestination == 0u ||
                    !m_memory.ownsRamRange(extraSource, extraSize) ||
                    !m_host.writeGuest(extraDestination, m_memory.ram().data() + IopMemory::physicalAddress(extraSource), extraSize))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t sizeWord = packetSize | (extraSize << 8u);
            std::memcpy(packet.data() + 0u, &sizeWord, sizeof(sizeWord));
            std::memcpy(packet.data() + 4u, &extraDestination, sizeof(extraDestination));
            std::memcpy(packet.data() + 8u, &commandId, sizeof(commandId));

            if (!m_host.sendSifCommand(commandId, packet.data(), packetSize))
            {
                // A command without an EE handler is still a completed DMA on  real hardware. Only malformed packets fail above.
            }

            const uint32_t dmaId = m_nextDmaId++;
            m_committedDmaIds.insert(dmaId);
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                m_nextDmaId = 1u;
        m_getOtherPacket = 0u;
        m_getOtherId = 1u;
            setV0(dmaId);
            return true;
        }
        case 17: // sceSifRegisterRpc
        {
            RpcServer server;
            server.serverData = cpu.gpr[4];
            server.sid = cpu.gpr[5];
            server.function = cpu.gpr[6];
            server.gp = cpu.gpr[28];
            server.buffer = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            server.callback = m_memory.read32(stackPointer + 16u);
            server.callbackBuffer = m_memory.read32(stackPointer + 20u);
            server.queue = m_memory.read32(stackPointer + 24u);
            server.generation = m_kernel.generation();
            if (executor != nullptr)
                server.source = executor->captureRpcHandlerSource(server.function, server.gp);
            m_servers[server.sid] = server;
            if (server.serverData != 0u)
            {
                if (!m_memory.ownsRamRange(server.serverData, 68u))
                    throw research::UnimplementedService("SIF queue: original server descriptor outside owned RAM");
                m_memory.write32(server.serverData + 0u, server.sid);
                m_memory.write32(server.serverData + 4u, server.function);
                m_memory.write32(server.serverData + 8u, server.buffer);
                m_memory.write32(server.serverData + 16u, server.callback);
                m_memory.write32(server.serverData + 20u, server.callbackBuffer);
                m_memory.write32(server.serverData + 56u, 0u);
                m_memory.write32(server.serverData + 60u, 0u);
                m_memory.write32(server.serverData + 64u, server.queue);
            }
            setV0(server.serverData);
            return true;
        }
        case 18:
            setV0(0);
            return true;
        case 19: // SetRpcQueue
            m_kernel.registerRpcQueue(cpu.gpr[4], static_cast<int>(cpu.gpr[5]), cpu);
            setV0(0u); // Original final CpuResumeIntr18 returns0, not Q.
            return true;
        case 20:
        case 21:
            setV0(0);
            return true;
        case 22: // RpcLoop
            m_kernel.parkRpcQueue(cpu.gpr[4], cpu);
            setV0(0);
            return true;
        case 23: // sceSifGetOtherData: bound Original MCSERV Write, blocking mode0.
        {
            const auto queue = m_kernel.activeRpcQueue(cpu);
            const auto call = queue ? m_pendingRawCalls.find(*queue) : m_pendingRawCalls.end();
            constexpr std::array<uint8_t, 32> originalMcserv{
                0x50,0x06,0xb0,0xdd,0x65,0x0f,0xa4,0x16,0xd0,0x3a,0x55,0x9b,0xc8,0xe3,0xba,0xe8,
                0xa7,0xae,0x95,0xbe,0x81,0xf3,0xe4,0xf3,0xfd,0x9b,0xd5,0x24,0xfa,0x27,0xe0,0x00};
            const auto *cardHost = dynamic_cast<IopSio2MemoryCardHost *>(&m_host);
            const auto *owner = m_kernel.currentThread();
            const uint32_t rd = IopMemory::physicalAddress(cpu.gpr[4]);
            const uint32_t destination = IopMemory::physicalAddress(cpu.gpr[6]);
            const uint32_t bytes = cpu.gpr[7];uint32_t source = 0u;
            m_kernel.requireCurrentStack(cpu, 0u, 168u);
            if (executor == nullptr || !m_kernel.isCurrentThreadCpu(cpu) || !owner ||
                call == m_pendingRawCalls.end() || call->second.server.sid != 0x80000400u || call->second.request[8] != 6u ||
                cpu.gpr[28] != call->second.server.gp || !hasSourceBoundServer(0x80000400u, originalMcserv, *executor) ||
                !cardHost || !cardHost->sio2MemoryCardWritable(0u, 0u) || m_memory.read32(cpu.gpr[29]+16u) != 0u ||
                !m_host.normalizeGuestAddress(cpu.gpr[5], source) || source != (cpu.gpr[5] & 0x1FFFFFFFu) ||
                bytes == 0u || bytes > 8192u || (source & 15u) != 0u ||
                source < call->second.memoryCardDataAddress ||
                static_cast<uint64_t>(source)+bytes > static_cast<uint64_t>(call->second.memoryCardDataAddress)+call->second.memoryCardDataBytes ||
                destination != call->second.server.function-0x324u+0x12B0u || !m_memory.ownsRamRange(destination, bytes) ||
                rd < owner->stackBase || static_cast<uint64_t>(rd)+28u > static_cast<uint64_t>(owner->stackBase)+owner->stackSize)
                throw research::UnimplementedService("SIF GetOtherData23: unsupported Original MC Write owner/source/range/mode");
            std::vector<uint8_t> data(bytes);
            if (!m_host.readGuest(source, data.data(), data.size()))
                throw research::UnimplementedService("SIF GetOtherData23: EE source unavailable");
            if (m_getOtherPacket == 0u)
                m_getOtherPacket = m_memory.allocate(64u, 16u);
            if (m_getOtherPacket == 0u)
                throw research::UnimplementedService("SIF GetOtherData23: owned platform packet unavailable");
            ++m_getOtherId;
            std::array<uint32_t, 16> packet{};
            packet[0]=64u;packet[2]=0x8000000Cu;packet[4]=6u;packet[5]=m_getOtherPacket;
            packet[6]=m_getOtherId;packet[7]=rd;packet[8]=source;packet[9]=destination;packet[10]=bytes;
            if (!m_memory.writeRam(destination, data.data(), data.size()) ||
                !m_memory.writeRam(m_getOtherPacket, packet.data(), sizeof(packet)))
                throw research::UnimplementedService("SIF GetOtherData23: actual transfer did not commit");
            // Original SIFCMD1.01 1d728/1d520 and pinned SDK: completed
            // blocking request frees packet, clears hdr.pkt_addr; rpc_id and
            // semaphore bit0 remain. Other ReceiveData words are untouched.
            m_memory.write32(rd, 0u);m_memory.write32(rd+4u, m_getOtherId);m_memory.write32(rd+8u, 0u);
            m_memory.write32(m_getOtherPacket+16u, 0u);m_memory.write32(m_getOtherPacket+24u, 0u);
            std::ostringstream detail;
            detail << "[SIF-GETOTHER23] source=0x" << std::hex << source << " destination=0x" << destination
                   << " bytes=0x" << bytes << " rd=0x" << rd << " rpc_id=" << m_getOtherId;
            m_host.log(LogLevel::Debug, detail.str());
            setV0(0u);return true;
        }
        case 24: // RemoveRpc
        {
            const uint32_t serverData = cpu.gpr[4];
            for (auto server = m_servers.begin(); server != m_servers.end(); ++server)
            {
                if (server->second.serverData == serverData)
                {
                    m_servers.erase(server);
                    break;
                }
            }
            setV0(0);
            return true;
        }
        case 25:
        case 26:
        case 27:
        case 29:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    bool IopRpcBridge::retrySifInitImport(const IopCpuState &cpu) const noexcept
    {
        return cpu.yielded && m_initCalls.contains(m_kernel.currentThreadId());
    }

    bool IopRpcBridge::dispatchSifInit(uint16_t ordinal, IopCpuState &cpu)
    {
        const int thread = m_kernel.currentThreadId();
        const int event = m_kernel.systemEventFlagId();
        if (event == 0 || m_initGeneration != m_kernel.generation())
            throw research::UnimplementedService("SIF init: missing system event or generation reset");
        if (thread == 0)
        {
            // Direct Init4 and a later Init14 may only observe completed
            // original waits. A new RPC setup still requires a real worker.
            const bool existingRpc = ordinal == 14u && m_sifInitialized && m_rpcInitialized &&
                                     m_rpcEventFlag > 0 && m_bootstrapAcknowledged &&
                                     m_bootstrapPhase1 && m_eeCommandBuffer != 0u;
            const uint32_t frame = ordinal == 14u ? 88u : 24u;
            if ((ordinal != 4u && !existingRpc) || cpu.gpr[29] < frame ||
                !m_memory.ownsRamRange(cpu.gpr[29] - frame, frame))
            {
                std::ostringstream detail;
                detail << "SIF init: unsupported threadless caller or stack ordinal=" << ordinal
                       << " pc=0x" << std::hex << cpu.pc << " ra=0x" << cpu.gpr[31]
                       << " sp=0x" << cpu.gpr[29] << " gp=0x" << cpu.gpr[28]
                       << " cmd_initialized=" << m_sifInitialized
                       << " rpc_initialized=" << m_rpcInitialized
                       << " event=0x" << event;
                throw research::UnimplementedService(detail.str());
            }
            m_memory.write32(0x1D000030u, 0x20000u);
            cpu.gpr[4] = static_cast<uint32_t>(event);
            cpu.gpr[5] = 0x100u;
            cpu.gpr[6] = 0u;
            cpu.gpr[7] = 0u;
            (void)m_kernel.dispatchEventImport(11u, cpu);
            if (static_cast<int32_t>(cpu.gpr[2]) < 0 || cpu.yielded)
                throw research::UnimplementedService("SIF Init4: threadless caller still requires event100");
            if (ordinal == 14u)
            {
                // Original14 skips setup on reentry, but still waits for800.
                cpu.gpr[4] = static_cast<uint32_t>(event);
                cpu.gpr[5] = 0x800u;
                cpu.gpr[6] = 0u;
                cpu.gpr[7] = 0u;
                (void)m_kernel.dispatchEventImport(11u, cpu);
                if (static_cast<int32_t>(cpu.gpr[2]) < 0 || cpu.yielded)
                    throw research::UnimplementedService("SIF Init14: threadless caller still requires event800");
            }
            return true;
        }
        auto found = m_initCalls.find(thread);
        if (found == m_initCalls.end())
        {
            const uint32_t frame = ordinal == 14u ? 64u : 24u;
            if (cpu.gpr[29] < frame || !m_memory.ownsRamRange(cpu.gpr[29] - frame, frame))
                throw research::UnimplementedService("SIF init: original caller stack is not owned");
            found = m_initCalls.emplace(thread, InitCall{ordinal, cpu.gpr[29], false}).first;
            m_memory.write32(0x1D000030u, 0x20000u);
        }
        if (found->second.ordinal != ordinal)
            throw research::UnimplementedService("SIF init: mismatched suspended import");
        if (!found->second.waiting800)
        {
            cpu.gpr[4] = static_cast<uint32_t>(event);
            cpu.gpr[5] = 0x100u;
            cpu.gpr[6] = 0u;
            cpu.gpr[7] = 0u;
            (void)m_kernel.dispatchEventImport(10u, cpu);
            if (cpu.yielded)
                return true;
            if (static_cast<int32_t>(cpu.gpr[2]) < 0 || ordinal == 4u)
            {
                m_initCalls.erase(thread);
                return true;
            }
            if (!m_rpcInitialized)
            {
                // Original14 leaves this private stack option word untouched.
                // Keep its actual value; only the system event has option0.
                const uint32_t option = m_memory.read32(found->second.stack - 36u);
                m_rpcEventFlag = m_kernel.createInternalEventFlag(2u, option, 0u);
                if (m_rpcEventFlag <= 0 || m_eeCommandBuffer == 0u)
                    throw research::UnimplementedService("SIF init: RPC event or EE peer unavailable");
                m_rpcInitialized = true;
                const std::array<uint32_t, 6> ack{24u, 0u, 0x80000001u, 0u, 0u, 1u};
                if (!deliverRawCommandWithReceipt(ack.data(), sizeof(ack)))
                    throw research::UnimplementedService("SIF init: original SREG0 packet delivery unavailable");
                m_bootstrapAcknowledged = true;
            }
            found = m_initCalls.find(thread);
            if (found == m_initCalls.end() || m_initGeneration != m_kernel.generation())
                throw research::UnimplementedService("SIF init: generation changed during peer delivery");
            found->second.waiting800 = true;
        }
        cpu.gpr[4] = static_cast<uint32_t>(event);
        cpu.gpr[5] = 0x800u;
        cpu.gpr[6] = 0u;
        cpu.gpr[7] = 0u;
        (void)m_kernel.dispatchEventImport(10u, cpu);
        if (!cpu.yielded)
            m_initCalls.erase(thread);
        return true;
    }

    bool IopRpcBridge::deliverRawCommandWithReceipt(const void *packet, size_t size)
    {
        if (!packet || size < 16u || size > 112u)
            throw research::UnimplementedService("SIF receipt: invalid packet bounds");
        if (m_peerReceipt && m_peerReceipt->address != m_eeCommandBuffer)
            m_peerReceipt.reset();
        PeerReceipt receipt;
        receipt.address = m_eeCommandBuffer;
        receipt.size = static_cast<uint32_t>(size);
        std::memcpy(receipt.bytes.data(), packet, size);
        if (!m_host.deliverRawSifCommand(m_eeCommandBuffer, packet, size))
            return false;
        // Receipt exists only for bytes that the real transport committed.
        m_peerReceipt = receipt;
        return true;
    }

    uint32_t IopRpcBridge::sendCommandWithCallback(IopCpuState &cpu, const IopGuestExecutor *executor)
    {
        constexpr uint32_t kMaxPacketSize = 112u;
        const uint32_t packetAddress = cpu.gpr[5];
        const uint32_t packetSize = cpu.gpr[6];
        const uint32_t stack = cpu.gpr[29];
        std::array<uint8_t, 128> peer{};
        bool peerReadable = false;
        const auto fail = [&](const char *guard)
        {
            // Failure-only bounded RAM reads. Never read an MMIO register, drain
            // a peer, consume a callback, or turn a rejected send into success.
            std::ostringstream out;
            out << "sifcmd28: guard=" << guard << std::hex
                << " command=0x" << cpu.gpr[4] << " packet=0x" << packetAddress
                << " bytes=0x" << packetSize << " extra_source=0x" << cpu.gpr[7]
                << " stack=0x" << stack << " ra=0x" << cpu.gpr[31]
                << " gp=0x" << cpu.gpr[28] << " ee_peer=0x" << m_eeCommandBuffer
                << " bootstrap_ack=" << m_bootstrapAcknowledged
                << " phase1=" << m_bootstrapPhase1
                << " pending_completion=" << static_cast<bool>(m_sendCompletion);
            if (m_sendCompletion)
                out << " pending_callback=0x" << m_sendCompletion->function
                    << " pending_argument=0x" << m_sendCompletion->argument
                    << " pending_dma=0x" << m_sendCompletion->dmaId;
            std::array<uint32_t, 4> arguments{};
            const bool argumentsReadable = stack <= 0xFFFFFFFFu - 32u &&
                m_memory.ownsRamRange(stack + 16u, sizeof(arguments)) &&
                m_memory.readRam(stack + 16u, arguments.data(), sizeof(arguments));
            out << " stack_args_readable=" << argumentsReadable << " stack_args=[";
            if (argumentsReadable)
                for (size_t i = 0u; i < arguments.size(); ++i)
                    out << (i != 0u ? ",0x" : "0x") << arguments[i];
            out << "] packet_words=[";
            const uint32_t bytes = std::min(packetSize, kMaxPacketSize);
            std::array<uint8_t, kMaxPacketSize> words{};
            const bool packetReadable = packetAddress != 0u && bytes != 0u &&
                m_memory.ownsRamRange(packetAddress, bytes) &&
                m_memory.readRam(packetAddress, words.data(), bytes);
            if (packetReadable)
                for (uint32_t i = 0u; i + 4u <= bytes; i += 4u)
                {
                    uint32_t word = 0u;
                    std::memcpy(&word, words.data() + i, sizeof(word));
                    out << (i != 0u ? ",0x" : "0x") << word;
                }
            out << "] packet_readable=" << packetReadable
                << " packet_dump_bytes=0x" << (packetReadable ? bytes : 0u)
                << " peer_readable=" << peerReadable;
            if (peerReadable)
            {
                uint32_t peerWord = 0u;
                std::memcpy(&peerWord, peer.data(), sizeof(peerWord));
                out << " peer_w0=0x" << peerWord;
            }
            throw research::UnimplementedService(out.str());
        };
        if (packetAddress == 0u) fail("packet_null");
        if (packetSize < 16u || packetSize > kMaxPacketSize) fail("packet_size");
        if (!m_memory.ownsRamRange(packetAddress, packetSize)) fail("packet_unowned");
        if (stack > 0xFFFFFFFFu - 32u) fail("stack_wrap");
        if (!m_memory.ownsRamRange(stack + 16u, 16u)) fail("stack_args_unowned");
        if (m_sendCompletion) fail("completion_pending");
        if (!m_bootstrapAcknowledged) fail("bootstrap_unacknowledged");
        if (!m_bootstrapPhase1) fail("bootstrap_phase1_missing");
        if (m_eeCommandBuffer == 0u) fail("peer_unconfigured");
        const uint32_t extraSource = cpu.gpr[7];
        const uint32_t extraDestination = m_memory.read32(stack + 16u);
        const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stack + 20u));
        const uint32_t callback = m_memory.read32(stack + 24u);
        const uint32_t callbackArgument = m_memory.read32(stack + 28u);
        if (signedExtraSize < 0 || signedExtraSize > 0x00FFFFFF) fail("extra_size");
        if (callback == 0u) fail("callback_null");
        if ((callback & 3u) != 0u) fail("callback_unaligned");
        if (!m_memory.ownsRamRange(callback, 4u)) fail("callback_unowned");
        const uint32_t extraSize = static_cast<uint32_t>(signedExtraSize);
        peerReadable = m_host.readGuest(m_eeCommandBuffer, peer.data(), peer.size());
        if (!peerReadable) fail("peer_unreadable");
        std::vector<uint8_t> extra(extraSize);
        if (extraSize != 0u && (extraSource == 0u || extraDestination == 0u ||
            !m_memory.ownsRamRange(extraSource, extra.size())))
            fail("extra_source_or_destination");
        if (extraSize != 0u)
        {
            std::vector<uint8_t> destinationProbe(extraSize);
            if (!m_host.readGuest(extraDestination, destinationProbe.data(), destinationProbe.size()))
                fail("extra_destination_unreadable");
            uint32_t physicalDestination = 0u;
            if (!m_host.normalizeGuestAddress(extraDestination, physicalDestination) ||
                (physicalDestination < m_eeCommandBuffer + 128u &&
                 m_eeCommandBuffer < physicalDestination + extraSize))
                fail("extra_destination_overlap_or_alias");
        }
        std::array<uint8_t, kMaxPacketSize> packet{};
        if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            fail("packet_read_failed");
        // Every original packet/callback/attached range has been validated.
        // Do not update the caller's header or any EE byte before admission.
        const auto *receiveHost = dynamic_cast<const IopSifCommandReceiveHost *>(&m_host);
        if (!receiveHost) fail("receive_capability_missing");
        const auto receive = receiveHost->sifCommandReceiveState();
        if (receive.qwc != 0u) fail("receive_qwc_nonzero");
        if ((receive.control & 1u) == 0u || (receive.enable & 0x10000u) != 0u)
            fail("receive_dma_disabled_or_suspended");
        const bool armed = receive.chcr == 0x184u;
        const bool stopped = receive.chcr == 0x84u || receive.chcr == 0u;
        if (!armed && !stopped) fail("receive_chcr_unknown");
        if (peer[0] != 0u || !armed)
        {
            // The actual FILE3 stream and directory workers share this
            // source-bound sender and its original zero-result retry.
            constexpr std::array<uint8_t, 32> file3Hash{
                0xbb,0x12,0x8f,0xe8,0x47,0x17,0x47,0xb6,0xb1,0xce,0x69,0x47,0xac,0xb7,0x51,0xad,
                0xa0,0xc2,0x87,0x6a,0xf0,0xb6,0xc5,0x56,0x20,0x05,0xf8,0x41,0xae,0x8f,0x35,0x17};
            const auto source = executor ? executor->captureRpcHandlerSource(callback, cpu.gpr[28]) : std::nullopt;
            const uint32_t base = callback >= 0x88u ? callback - 0x88u : IopMemory::RamSize;
            if (!source || !executor->validateRpcHandlerSource(*source, file3Hash) ||
                callbackArgument != 0u || base > IopMemory::RamSize - 0x3DC0u ||
                cpu.pc != base + 0x3710u || cpu.gpr[31] != base + 0x158u ||
                packetAddress != base + 0x3D50u || cpu.gpr[4] != 1u || packetSize != 48u)
                fail("backpressure_sender_unbound");
            std::array<uint32_t, 12> outgoing{};
            std::memcpy(outgoing.data(), packet.data(), sizeof(outgoing));
            uint32_t peerPhysical = 0u;
            if (!stopped || !m_peerReceipt || m_peerReceipt->address != m_eeCommandBuffer ||
                m_peerReceipt->size < 16u || m_peerReceipt->size > kMaxPacketSize ||
                !m_host.normalizeGuestAddress(m_eeCommandBuffer, peerPhysical) ||
                peerPhysical != (m_eeCommandBuffer & 0x1FFFFFFFu) ||
                peerPhysical > 32u * 1024u * 1024u - 128u ||
                receive.madr != peerPhysical + ((m_peerReceipt->size + 15u) & ~15u) ||
                outgoing[3] != 0u || outgoing[4] != 32u ||
                (outgoing[5] != 7u && outgoing[5] != 10u) ||
                outgoing[6] == 0u || outgoing[10] > 1u || outgoing[11] != 0u)
                fail("backpressure_receipt_or_channel_missing");
            const auto &receipt = *m_peerReceipt;
            if ((peer[0] != 0u && peer[0] != receipt.bytes[0]) ||
                !std::equal(peer.begin() + 1u, peer.begin() + receipt.size,
                            receipt.bytes.begin() + 1u))
                fail("backpressure_peer_differs_from_receipt");
            // Original FILE3+15c retries the same send when SIFMAN cannot
            // accept it. No accepted ID, callback, packet or data mutation.
            return 0u;
        }
        const uint32_t sizeWord = packetSize | (extraSize << 8u);
        const uint32_t commandId = cpu.gpr[4];
        std::memcpy(packet.data(), &sizeWord, 4u);
        const uint32_t destinationWord = extraSize != 0u ? extraDestination : 0u;
        std::memcpy(packet.data() + 4u, &destinationWord, 4u);
        std::memcpy(packet.data() + 8u, &commandId, 4u);
        // Original SIFCMD420/4bc updates the caller's packet header before DMA.
        // Read attached source after that update to retain an alias with this header.
        if (!m_memory.writeRam(packetAddress, packet.data(), 12u) ||
            (extraSize != 0u && !m_memory.readRam(extraSource, extra.data(), extra.size())))
            fail("header_write_or_extra_read_failed");
        // Attached data and then the packet become visible before either completion.
        // A transport failure is diagnostic; never return an accepted ID in that case.
        if (extraSize != 0u && !m_host.writeGuest(extraDestination, extra.data(), extra.size()))
            fail("extra_write_failed");
        if (!deliverRawCommandWithReceipt(packet.data(), packetSize))
            throw research::UnimplementedService("sifcmd28: raw command delivery unavailable or busy");
        const uint32_t dmaId = m_nextDmaId++;
        if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            m_nextDmaId = 1u;
        m_getOtherPacket = 0u;
        m_getOtherId = 1u;
        m_committedDmaIds.insert(dmaId);
        m_sendCompletion = SendCompletion{callback, callbackArgument, cpu.gpr[28], dmaId};
        return dmaId;
    }

    RpcResult IopRpcBridge::handleRpc(const RpcRequest &request, IopGuestExecutor &executor)
    {
        RpcResult result{};
        const auto serverIt = m_servers.find(request.sid);
        if (serverIt == m_servers.end() || serverIt->second.function == 0u)
            return result;

        RpcServer &server = serverIt->second;
        if (request.send.size != 0u && server.buffer != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.send.size, IopMemory::RamSize - std::min(server.buffer, IopMemory::RamSize));
            if (copySize != 0u)
            {
                std::vector<uint8_t> payload(copySize);
                if (m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    (void)m_memory.writeRam(server.buffer, payload.data(), payload.size());
            }
        }

        uint32_t returnPointer = executor.executeGuestFunction(server.function,
                                                               request.function,
                                                               server.buffer,
                                                               request.send.size,
                                                               0u,
                                                               server.gp);
        if (returnPointer == 0u)
            returnPointer = server.buffer;
        if (request.receive.address != 0u && request.receive.size != 0u && returnPointer != 0u)
        {
            const uint32_t physical = IopMemory::physicalAddress(returnPointer);
            if (physical < IopMemory::RamSize)
            {
                const uint32_t copySize = std::min<uint32_t>(request.receive.size, IopMemory::RamSize - physical);
                (void)m_host.writeGuest(request.receive.address, m_memory.ram().data() + physical, copySize);
                if (copySize < request.receive.size)
                    (void)m_host.zeroGuest(request.receive.address + copySize, request.receive.size - copySize);
            }
        }

        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    void IopRpcBridge::onSifTransfer(const SifTransfer &transfer, IopGuestExecutor &executor)
    {
        if (transfer.kind != SifTransferKind::SetDma || transfer.phase != SifTransferPhase::AfterCopy)
            return;
        // Data DMA must not be interpreted by examining arbitrary payload bytes.
        if (transfer.attributes != 0x44u)
        {
            if (m_commandBuffer != 0u && IopMemory::physicalAddress(transfer.destinationAddress) == m_commandBuffer)
                throw research::UnimplementedService("SIF CMD2 bootstrap: wrong command DMA attributes");
            return;
        }
        const auto fail = [this, &transfer]()
        {
            std::ostringstream detail;
            detail << "SIF command bootstrap: unsupported packet, phase, address or size"
                   << " kind=" << static_cast<uint32_t>(transfer.kind)
                   << " phase=" << static_cast<uint32_t>(transfer.phase)
                   << " size=" << transfer.size
                   << " attr=0x" << std::hex << transfer.attributes
                   << " source=0x" << transfer.sourceAddress
                   << " destination=0x" << transfer.destinationAddress
                   << " command_buffer=0x" << m_commandBuffer
                   << " bootstrap_ack=" << m_bootstrapAcknowledged;
            const uint32_t physical = IopMemory::physicalAddress(transfer.destinationAddress);
            std::array<uint32_t, 16> header{};
            const uint32_t headerBytes = std::min<uint32_t>(transfer.size, static_cast<uint32_t>(sizeof(header)));
            const bool headerReadable = headerBytes != 0u &&
                m_memory.readRam(physical, header.data(), headerBytes);
            detail << " header_readable=" << headerReadable;
            if (headerReadable)
            {
                for (uint32_t i = 0u; i < headerBytes / sizeof(uint32_t); ++i)
                    detail << " w" << std::dec << i << "=0x" << std::hex << header[i];
                if (headerBytes >= 12u)
                    detail << " command=0x" << std::hex << header[2];
                if (headerBytes >= 24u && header[2] == 0x80000003u)
                {
                    detail << " arglen=" << std::dec << header[4]
                           << " mode=0x" << std::hex << header[5];
                    std::array<uint8_t, 80> arguments{};
                    const uint32_t argumentBytes = std::min<uint32_t>(header[4],
                        std::min<uint32_t>(static_cast<uint32_t>(arguments.size()), transfer.size - 24u));
                    const bool argumentsReadable = argumentBytes == 0u ||
                        m_memory.readRam(physical + 24u, arguments.data(), argumentBytes);
                    detail << " args_readable=" << argumentsReadable;
                    if (argumentsReadable)
                    {
                        constexpr char digits[] = "0123456789abcdef";
                        detail << " args_hex=";
                        for (uint32_t i = 0u; i < argumentBytes; ++i)
                            detail << digits[arguments[i] >> 4u] << digits[arguments[i] & 15u];
                    }
                }
            }
            throw research::UnimplementedService(detail.str());
        };
        if (m_commandBuffer != 0u && IopMemory::physicalAddress(transfer.destinationAddress) == m_commandBuffer &&
            transfer.size == 104u)
        {
            std::array<uint8_t, 104> packet{};
            if (!m_bootstrapAcknowledged || !m_memory.readRam(m_commandBuffer, packet.data(), packet.size()))
                throw IopRebootDiagnostic(IopRebootError::InvalidPacket, "CMD3 requires an established owned command buffer");
            m_reboot.admit(packet);
            return;
        }
        if (m_commandBuffer != 0u && IopMemory::physicalAddress(transfer.destinationAddress) == m_commandBuffer &&
            m_reboot.phase() != IopRebootPhase::Running)
            throw IopRebootDiagnostic(IopRebootError::MissingProvider, "reboot pending; old RPC/bootstrap generation retired",
                                      m_reboot.request().value_or(IopRebootRequest{}));
        if (m_commandBuffer != 0u && IopMemory::physicalAddress(transfer.destinationAddress) == m_commandBuffer &&
            transfer.size == 16u)
        {
            std::array<uint32_t, 4> packet{};
            if (!m_memory.readRam(m_commandBuffer, packet.data(), sizeof(packet)))
                fail();
            if (packet[2] == 1u)
            {
                // Only the evidenced file3 ring notification, not a general user dispatcher.
                if (!m_bootstrapAcknowledged || !m_bootstrapPhase1 || m_eeCommandBuffer == 0u ||
                    m_initGeneration != m_kernel.generation() || m_userCommandActive ||
                    (packet[0] & 0xFFu) != sizeof(packet) || m_userCommandCount <= 1u ||
                    m_userCommandBuffer == 0u)
                    throw research::UnimplementedService("SIF user1: unsupported packet, table or generation");
                const uint64_t slot = static_cast<uint64_t>(m_userCommandBuffer) + 12u;
                if (slot > std::numeric_limits<uint32_t>::max() ||
                    !m_memory.ownsRamRange(static_cast<uint32_t>(slot), 12u))
                    throw research::UnimplementedService("SIF user1: unowned handler slot");
                const uint32_t function = m_memory.read32(static_cast<uint32_t>(slot));
                const uint32_t argument = m_memory.read32(static_cast<uint32_t>(slot) + 4u);
                const auto owner = m_memory.allocationContaining(argument);
                if (function == 0u || (function & 3u) != 0u || !executor.ownsGuestFunction(function) ||
                    argument == 0u || argument > IopMemory::RamSize - 1080u || !owner ||
                    static_cast<uint64_t>(argument) + 1080u > static_cast<uint64_t>(owner->address) + owner->size ||
                    !m_memory.ownsRamRange(argument, 1080u))
                    throw research::UnimplementedService("SIF user1: unavailable live file3 handler or owner");
                const uint32_t ringBase = argument + 1080u;
                const uint32_t producer = m_memory.read32(argument);
                const uint32_t ringEnd = m_memory.read32(argument + 8u);
                const uint32_t bytes = packet[0] >> 8u;
                if (ringEnd <= ringBase || static_cast<uint64_t>(ringEnd) >
                        static_cast<uint64_t>(owner->address) + owner->size ||
                    producer < ringBase || producer >= ringEnd || packet[1] != producer ||
                    bytes == 0u || bytes > ringEnd - producer ||
                    !m_memory.ownsRamRange(ringBase, ringEnd - ringBase))
                    throw research::UnimplementedService("SIF user1: unsupported contiguous file3 ring data");
                // This bridge-owned guest copy survives the nested call and is reused until reset.
                // No per-packet heap growth and no dependence on the unused table word at +8.
                if (m_userCommandPacket == 0u)
                    m_userCommandPacket = m_memory.allocate(sizeof(packet), 16u);
                if (m_userCommandPacket == 0u || !m_memory.ownsRamRange(m_userCommandPacket, sizeof(packet)))
                    throw research::UnimplementedService("SIF user1: guest packet copy unavailable");
                m_memory.write8(m_commandBuffer, 0u);
                packet[0] &= 0xFFFFFF00u; // Original IRQ acknowledges before its complete header copy.
                if (!m_memory.writeRam(m_userCommandPacket, packet.data(), sizeof(packet)))
                    throw research::UnimplementedService("SIF user1: guest packet copy failed");
                if (bytes >= 24u)
                {
                    const uint32_t recordSize = m_memory.read32(producer);
                    const uint32_t opcode = m_memory.read32(producer + 4u);
                    std::fprintf(stderr,
                        "[file3-ring:first-record] address=0x%x size=%u opcode=%u word20=0x%x request=0x%x result=0x%x serial=0x%x",
                        producer, recordSize, opcode, m_memory.read32(producer + 20u),
                        m_memory.read32(producer + 8u), m_memory.read32(producer + 16u),
                        m_memory.read32(producer + 12u));
                    std::array<uint8_t, 80> record{};
                    if (bytes >= record.size() && recordSize == record.size() &&
                        m_memory.readRam(producer, record.data(), record.size()))
                    {
                        std::fprintf(stderr, " record_hex=");
                        for (const auto value : record)
                            std::fprintf(stderr, "%02x", static_cast<unsigned>(value));
                        if (opcode == 9u || opcode == 11u)
                        {
                            if (opcode == 9u)
                                std::fprintf(stderr, " stat_flags=0x%x", m_memory.read32(producer + 20u));
                            else
                                std::fprintf(stderr, " file_offset=%u length=%u open_flags=0x%x option=%u",
                                    m_memory.read32(producer + 20u), m_memory.read32(producer + 24u),
                                    m_memory.read16(producer + 28u), m_memory.read8(producer + 30u));
                            std::fprintf(stderr, " path_hex=");
                            for (size_t at = opcode == 9u ? 24u : 32u;
                                 at < record.size() && record[at] != 0u; ++at)
                                std::fprintf(stderr, "%02x", static_cast<unsigned>(record[at]));
                        }
                    }
                    std::fprintf(stderr, "\n");
                }
                m_userCommandActive = true;
                try
                {
                    // Original INTRMANI DMA IRQ GP; file3 performs its own real thsemap7 signal.
                    // The original dispatcher ignores hook v0 and emits no RPC_END.
                    (void)executor.executeGuestInterruptFunctionWithBudget(function, m_userCommandPacket,
                        argument, 0u, 0u, 0xFFFF0000u, 1024u);
                }
                catch (...)
                {
                    m_userCommandActive = false;
                    throw;
                }
                m_userCommandActive = false;
                std::fprintf(stderr,
                    "[sif-user1:hook-return] function=0x%x owner=0x%x bytes=%u producer_before=0x%x producer_after=0x%x\n",
                    function, argument, bytes, producer, m_memory.read32(argument));
                return;
            }
        }
        if (m_commandBuffer != 0u && IopMemory::physicalAddress(transfer.destinationAddress) == m_commandBuffer &&
            transfer.size == 24u)
        {
            std::array<uint32_t, 6> packet{};
            if (!m_bootstrapAcknowledged || !m_bootstrapPhase1 ||
                m_initGeneration != m_kernel.generation() ||
                !m_memory.readRam(m_commandBuffer, packet.data(), sizeof(packet)) ||
                packet[0] != 24u || packet[1] != 0u || packet[2] != 0x80000001u ||
                packet[4] >= m_iopSregs.size())
                throw research::UnimplementedService("SIF CMD1: unsupported IOP SREG packet or generation");
            // Original IRQ clears the receive length before its CMD1 handler
            // writes the copied packet's value into the IOP SREG array.
            m_memory.write8(m_commandBuffer, 0u);
            m_iopSregs[packet[4]] = packet[5];
            return;
        }
        if (m_commandBuffer != 0u && IopMemory::physicalAddress(transfer.destinationAddress) == m_commandBuffer &&
            transfer.size == 64u && m_bootstrapAcknowledged && m_bootstrapPhase1)
        {
            std::array<uint32_t, 16> request{};
            if (!m_memory.readRam(m_commandBuffer, request.data(), sizeof(request)))
                fail();
            uint32_t returnPointer = 0u;
            uint32_t outputBytes = 0u;
            const RpcServer *boundServer = nullptr;
            if (request[2] == 0x80000009u)
            {
                if (request[0] != 64u || request[1] != 0u || request[3] != 0u)
                    fail();
            }
            else if (request[2] == 0x8000000Au)
            {
                // Only the evidenced heap, LOADFILE, CD, MC and DBC forms here.
                // Attached request data was committed by the preceding DMA.
                for (const auto &[sid, server] : m_servers)
                    if (server.serverData == request[13])
                        boundServer = &server;
                const bool heapAllocate = boundServer && boundServer->sid == 0x80000003u &&
                    request[0] == 0x440u && request[1] == boundServer->buffer && request[8] == 1u && request[9] == 4u;
                const bool heapFree = boundServer && boundServer->sid == 0x80000003u &&
                    request[0] == 0x440u && request[1] == boundServer->buffer && request[8] == 2u && request[9] == 4u;
                const bool heapAllocateMode = boundServer && boundServer->sid == 0x80000003u &&
                    request[0] == 0xC40u && request[1] == boundServer->buffer && request[8] == 4u && request[9] == 12u;
                // Original LOADFILE0202 returns its actual four-byte version tag.
                // The zero-send original EE command has no attached destination.
                const bool loadFileVersion = boundServer && boundServer->sid == 0x80000006u &&
                    request[0] == 64u && request[1] == 0u && request[8] == 255u && request[9] == 0u;
                const bool loadFileBuffer = boundServer && boundServer->sid == 0x80000006u &&
                    request[0] == 0x20040u && request[1] == boundServer->buffer && request[8] == 6u && request[9] == 512u;
                const bool cdvdInit = boundServer && boundServer->sid == 0x80000592u &&
                    request[0] == 0x440u && request[1] == boundServer->buffer && request[8] == 0u && request[9] == 4u;
                const bool cdvdReady = boundServer && boundServer->sid == 0x8000059Cu &&
                    request[0] == 0x440u && request[1] == boundServer->buffer && request[8] == 0u && request[9] == 4u;
                const bool cdvdSetMode = boundServer && boundServer->sid == 0x80000593u &&
                    request[0] == 0x440u && request[1] == boundServer->buffer && request[8] == 34u && request[9] == 4u;
                const bool cdvdQuery14 = boundServer && boundServer->sid == 0x80000595u &&
                    request[0] == 64u && request[1] == 0u && request[8] == 14u && request[9] == 0u;
                const bool cdvdStandby = boundServer && boundServer->sid == 0x80000595u &&
                    request[0] == 64u && request[1] == 0u && request[8] == 6u && request[9] == 0u;
                const bool cdvdError = boundServer && boundServer->sid == 0x80000593u &&
                    request[0] == 64u && request[1] == 0u && request[8] == 4u && request[9] == 0u;
                const bool cdvdLayerSearch = boundServer && boundServer->sid == 0x80000597u &&
                    request[0] == 0x12C40u && request[1] == boundServer->buffer && request[8] == 0u && request[9] == 300u;
                const bool cdvdReadEe = boundServer && boundServer->sid == 0x80000595u &&
                    request[0] == 0x1840u && request[1] == boundServer->buffer && request[8] == 1u && request[9] == 24u;
                const bool cdvdReadIop = boundServer && boundServer->sid == 0x80000595u &&
                    request[0] == 0x1840u && request[1] == boundServer->buffer && request[8] == 13u && request[9] == 24u;
                // FILEIO0212 persists both request words and returns its original8B protocol response.
                const bool fileIoHandshake = boundServer && boundServer->sid == 0x80000001u &&
                    request[0] == 0x840u && request[1] == boundServer->buffer &&
                    request[8] == 255u && request[9] == 8u;
                // Original EE43b128/43b3b8/43b770: the RPC returns only an ACK.
                // Original FILEIO workers deliver results through CMD80000011.
                const bool fileIoOpen = boundServer && boundServer->sid == 0x80000001u &&
                    request[0] == 0x41840u && request[1] == boundServer->buffer &&
                    request[8] == 0u && request[9] == 1048u;
                const bool fileIoClose = boundServer && boundServer->sid == 0x80000001u &&
                    request[0] == 0x1440u && request[1] == boundServer->buffer &&
                    request[8] == 1u && request[9] == 20u;
                const bool fileIoRead = boundServer && boundServer->sid == 0x80000001u &&
                    request[0] == 0x2040u && request[1] == boundServer->buffer &&
                    request[8] == 2u && request[9] == 32u;
                const bool memoryCardInit = boundServer && boundServer->sid == 0x80000400u &&
                    request[0] == 0x3040u && request[1] == boundServer->buffer && request[8] == 254u && request[9] == 48u;
                const bool memoryCardGetInfo = boundServer && boundServer->sid == 0x80000400u &&
                    request[0] == 0x3040u && request[1] == boundServer->buffer && request[8] == 1u && request[9] == 48u;
                auto *cardHost = dynamic_cast<IopSio2MemoryCardHost *>(&m_host);
                const bool memoryCardWritable = cardHost && cardHost->sio2MemoryCardWritable(0u, 0u);
                const bool memoryCardWrite = memoryCardWritable && boundServer && boundServer->sid == 0x80000400u &&
                    request[1] == boundServer->buffer && request[8] == 6u && request[0] == 0x3040u && request[9] == 48u;
                const bool memoryCardRead = boundServer && boundServer->sid == 0x80000400u &&
                    request[1] == boundServer->buffer &&
                    (((request[8] == 2u || request[8] == 13u) && request[0] == 0x41440u && request[9] == 1044u) ||
                     ((request[8] == 3u || request[8] == 5u) && request[0] == 0x3040u && request[9] == 48u));
                // Exact non-default cases of original DBC0310 table2560.
                // Every corresponding original EE wrapper requests144/144 bytes.
                // 1318 stays strict until its outlying IOP/EE result ABI is resolved.
                constexpr std::array<uint32_t, 11> dbcFunctions{
                    0x80001301u, 0x80001302u, 0x80001303u, 0x80001304u,
                    0x80001315u, 0x80001316u, 0x80001317u,
                    0x80001319u, 0x8000131Au, 0x8000131Du, 0x80001363u};
                const bool dbcMethod = boundServer && boundServer->sid == 0x80001300u &&
                    request[0] == 0x9040u && request[1] == boundServer->buffer &&
                    request[9] == 144u &&
                    std::find(dbcFunctions.begin(), dbcFunctions.end(), request[8]) != dbcFunctions.end();
                // Original EE407d28 alternates two SendData2 clients and FNO0/1.
                // DBC0310 worker1f28..1f78 registers both at handler1b70.
                // The original handler and driver still compute every result.
                const bool dbcData2 = boundServer &&
                    ((boundServer->sid == 0x8000131Eu && request[8] == 0u) ||
                     (boundServer->sid == 0x8000131Fu && request[8] == 1u)) &&
                    request[0] == 0x9040u && request[1] == boundServer->buffer && request[9] == 144u;
                // Original SG2 FNO0 consumes up to 1024 FIFO records and returns
                // rpc_return 400B plus its adjacent adpstm 48B, using NOWAIT DMA.
                const bool sg2Commands = boundServer && boundServer->sid == 0x11223344u &&
                    request[8] == 0u && request[9] <= 16384u && (request[9] & 15u) == 0u &&
                    request[0] == (64u | (request[9] << 8u)) &&
                    request[1] == (request[9] != 0u ? boundServer->buffer : 0u);
                // sceSifSendCmd preserves the caller-owned header option.
                // Original EE438fb0 preserves header.opt at +12; IOP1264
                // does not read it for RPC_CALL. Start83 SG2 and manual125
                // heap F1 reuse a packet with opt1. It is not reply mode (+48).
                // Keep admission bounded to those observed method forms.
                if (request[3] != 0u && !((sg2Commands || heapAllocate) && request[3] == 1u))
                    fail();
                uint32_t expectedReceive = 4u;
                if (cdvdStandby || cdvdReadEe || cdvdReadIop)
                    expectedReceive = 0u;
                else if (cdvdInit)
                    expectedReceive = 16u;
                else if (memoryCardInit)
                    expectedReceive = 12u;
                else if (dbcMethod || dbcData2)
                    expectedReceive = 144u;
                else if (loadFileBuffer || fileIoHandshake)
                    expectedReceive = 8u;
                else if (sg2Commands)
                    expectedReceive = 448u;
                if (!boundServer || boundServer->function == 0u || boundServer->buffer == 0u ||
                    (!heapAllocate && !heapFree && !heapAllocateMode && !loadFileVersion &&
                     !loadFileBuffer && !cdvdInit && !cdvdReady && !cdvdSetMode &&
                     !cdvdQuery14 && !cdvdStandby && !cdvdError && !cdvdLayerSearch &&
                     !cdvdReadEe && !cdvdReadIop && !fileIoHandshake &&
                     !fileIoOpen && !fileIoClose && !fileIoRead && !memoryCardInit && !memoryCardGetInfo && !memoryCardRead && !memoryCardWrite && !dbcMethod && !dbcData2 && !sg2Commands) ||
                    request[11] != expectedReceive || request[12] != ((sg2Commands || dbcData2) ? 0u : 1u))
                {
                    std::ostringstream detail;
                    detail << "SIF raw call: unsupported server, function, size or reply mode";
                    if (boundServer)
                        detail << " sid=0x" << std::hex << boundServer->sid;
                    else
                        detail << " sid=unbound";
                    detail << " fno=" << std::dec << request[8]
                           << " send=" << request[9] << " recv=" << request[11]
                           << " replymode=" << request[12]
                           << " server=0x" << std::hex << request[13]
                           << " buffer=0x" << request[1]
                           << " header=0x" << request[0];
                    throw research::UnimplementedService(detail.str());
                }
                std::ostringstream rpcContext;
                rpcContext << "sid=0x" << std::hex << boundServer->sid
                           << " fno=0x" << request[8] << " handler=0x" << boundServer->function
                           << " gp=0x" << boundServer->gp << " server=0x" << boundServer->serverData
                           << " queue=0x" << boundServer->queue << " buffer=0x" << boundServer->buffer
                           << " send=" << std::dec << request[9] << " recv=" << request[11]
                           << " replymode=" << request[12] << " generation=" << m_kernel.generation();
                const std::string rpcDescription = rpcContext.str();
                m_host.log(LogLevel::Debug, "[SIF-RPC:begin] " + rpcDescription);
                if (cdvdReadIop)
                {
                    std::array<uint32_t, 6> read{};
                    if (!m_memory.readRam(boundServer->buffer, read.data(), sizeof(read)))
                        throw research::UnimplementedService("SIF NCMD13: unreadable request buffer");
                    const uint32_t destination = IopMemory::physicalAddress(read[2]);
                    const auto allocation = m_memory.allocationContaining(destination);
                    const uint64_t bytes = static_cast<uint64_t>(read[1]) * 2048u;
                    uint32_t statusAddress = 0u;
                    uint32_t statusProbe = 0u;
                    if (read[1] == 0u || bytes > IopMemory::RamSize ||
                        (read[3] & 0x00FFFFFFu) != 0x100u || !allocation ||
                        static_cast<uint64_t>(destination) + bytes >
                            static_cast<uint64_t>(allocation->address) + allocation->size ||
                        !m_host.normalizeGuestAddress(read[5], statusAddress) || statusAddress == 0u ||
                        statusAddress != (read[5] & 0x1FFFFFFFu) ||
                        !m_host.readGuest(statusAddress, &statusProbe, sizeof(statusProbe)))
                    {
                        std::ostringstream detail;
                        detail << "SIF NCMD13: unsupported read lsn=0x" << std::hex << read[0]
                               << " sectors=0x" << read[1] << " destination=0x" << read[2]
                               << " mode=0x" << read[3] << " status=0x" << read[5];
                        throw research::UnimplementedService(detail.str());
                    }
                }
                if (heapAllocateMode)
                {
                    // Original FILEIO25cc forwards {size, mode, address} to
                    // SYSMEM4. Bound mode0 to the existing L1 pool; the real
                    // allocator still decides placement and out-of-memory.
                    // The separately evidenced mode1 form stays unchanged.
                    std::array<uint32_t, 3> allocation{};
                    if (!m_memory.readRam(boundServer->buffer, allocation.data(), sizeof(allocation)))
                        throw research::UnimplementedService("SIF heap F4: unreadable request buffer");
                    constexpr std::array<uint8_t, 32> originalFileio{
                        0x27,0x0c,0x64,0x08,0x79,0x4d,0x78,0x17,0xc5,0xe0,0x16,0xdc,0x7f,0x0f,0xba,0x6d,
                        0xf4,0xe9,0x3d,0xb6,0xcb,0x31,0x05,0x8d,0xec,0x48,0x0f,0xd8,0x27,0x0c,0xdb,0x42};
                    if (!hasSourceBoundServer(boundServer->sid, originalFileio, executor))
                        throw research::UnimplementedService("SIF heap F4: Original FILEIO hash/text/GP/start binding unavailable");
                    constexpr uint32_t poolBytes = IopMemory::HeapLimit - IopMemory::HeapBase;
                    const uint64_t roundedBytes = (static_cast<uint64_t>(allocation[0]) + 255u) & ~uint64_t{255u};
                    const bool lowAllocation = allocation[1] == 0u && allocation[0] != 0u &&
                        allocation[0] <= IopMemory::RamSize && roundedBytes <= poolBytes;
                    const bool moduleBuffer = allocation[0] == 0x19000u && allocation[1] == 1u;
                    if ((!lowAllocation && !moduleBuffer) || allocation[2] != 0u)
                    {
                        std::ostringstream detail;
                        detail << "SIF heap F4: unsupported allocation size=0x" << std::hex
                               << allocation[0] << " mode=0x" << allocation[1]
                               << " address=0x" << allocation[2];
                        throw research::UnimplementedService(detail.str());
                    }
                }
                uint32_t receiveAddress = 0u;
                std::array<uint8_t, 448> receiveProbe{};
                if (sg2Commands || dbcData2)
                {
                    const auto buffers = directReplyBuffers(m_host, request, m_eeCommandBuffer, expectedReceive);
                    std::array<uint8_t, 64> completionProbe{};
                    if (!m_memory.ownsRamRange(boundServer->buffer, request[9]) ||
                        !m_host.readGuest(buffers[1], completionProbe.data(), completionProbe.size()))
                        throw research::UnimplementedService("SIF SG2: unavailable request or completion range");
                }
                if (expectedReceive > receiveProbe.size() || (expectedReceive != 0u &&
                    (!m_host.normalizeGuestAddress(request[10], receiveAddress) || receiveAddress == 0u ||
                     !m_host.readGuest(receiveAddress, receiveProbe.data(), expectedReceive))))
                    throw research::UnimplementedService("SIF raw call: invalid EE receive buffer");
                // This is a bounded synchronous call, not execution on the
                // server queue's resumable worker CPU. Do not let unsupported
                // thread or MMIO contracts fall through to older null paths.
                if (m_initGeneration != m_kernel.generation() || boundServer->callback != 0u ||
                    boundServer->callbackBuffer != 0u || (boundServer->function & 3u) != 0u ||
                    !executor.ownsGuestFunction(boundServer->function))
                    throw research::UnimplementedService("SIF raw direct call: stale generation, callback or handler owner");
                // First source policy only: the already admitted Original
                // DBC provider. This adds no FNO and keeps the1318 hold intact.
                if (boundServer->sid == 0x80001300u || dbcData2)
                {
                    constexpr std::array<uint8_t, 32> originalDbc{
                        0x60,0xbf,0xea,0x7d,0x08,0x77,0xdf,0x3a,0xf3,0x70,0x67,0x66,0x66,0xe5,0xf1,0x04,
                        0x3b,0x6e,0x71,0x72,0x3f,0xab,0x94,0xcd,0xff,0x79,0x0c,0x19,0xe7,0x5e,0x12,0xe7};
                    if (!hasSourceBoundServer(boundServer->sid, originalDbc, executor))
                        throw research::UnimplementedService("SIF raw direct call: DBC Original hash/text/GP/start binding unavailable");
                }
                if (boundServer->sid == 0x80000006u || memoryCardInit || memoryCardGetInfo || memoryCardRead || memoryCardWrite || sg2Commands || dbcData2)
                {
                    // Existing admitted LOADFILE/MC Init/GetInfo and bounded SG2 forms only. Bind the backend to
                    // the original provider, not merely SID/name or a FNO wildcard.
                    constexpr std::array<uint8_t, 32> originalLoadfile{
                        0x79,0xdb,0xd7,0x99,0x42,0xcb,0x24,0x1a,0xf3,0x11,0x6b,0x9f,0xfe,0xc4,0x25,0x42,
                        0x0c,0xdf,0xdd,0xf3,0x52,0x9b,0x52,0xe8,0xad,0x3f,0xf3,0x80,0x5a,0x32,0xf7,0xa1};
                    constexpr std::array<uint8_t, 32> originalMcserv{
                        0x50,0x06,0xb0,0xdd,0x65,0x0f,0xa4,0x16,0xd0,0x3a,0x55,0x9b,0xc8,0xe3,0xba,0xe8,
                        0xa7,0xae,0x95,0xbe,0x81,0xf3,0xe4,0xf3,0xfd,0x9b,0xd5,0x24,0xfa,0x27,0xe0,0x00};
                    constexpr std::array<uint8_t, 32> originalSg2{
                        0x05,0xb8,0x4e,0xe4,0x44,0xc7,0x13,0x99,0xcc,0x86,0x13,0xe3,0x26,0x02,0x12,0xc9,
                        0x95,0x19,0xc1,0x0e,0xdb,0xa1,0x0c,0x9a,0xc5,0xfc,0xdd,0xa1,0x76,0xa6,0x23,0x67};
                    constexpr std::array<uint8_t, 32> originalDbc{
                        0x60,0xbf,0xea,0x7d,0x08,0x77,0xdf,0x3a,0xf3,0x70,0x67,0x66,0x66,0xe5,0xf1,0x04,
                        0x3b,0x6e,0x71,0x72,0x3f,0xab,0x94,0xcd,0xff,0x79,0x0c,0x19,0xe7,0x5e,0x12,0xe7};
                    const auto &originalSource = dbcData2 ? originalDbc : (sg2Commands ? originalSg2 : ((memoryCardInit || memoryCardGetInfo || memoryCardRead || memoryCardWrite) ? originalMcserv : originalLoadfile));
                    if (!hasSourceBoundServer(boundServer->sid, originalSource, executor) ||
                        boundServer->queue == 0u || m_pendingRawCalls.contains(boundServer->queue))
                        throw research::UnimplementedService("SIF queue: Original source/queue binding unavailable or busy");
                    uint32_t writeAddress = 0u,writeBytes = 0u;
                    if (memoryCardWrite)
                    {
                        std::array<uint32_t, 12> write{};
                        uint32_t physical = 0u;
                        if (!m_memory.readRam(boundServer->buffer, write.data(), sizeof(write)) ||
                            static_cast<int32_t>(write[0]) < 0 || write[3] == 0u || write[3] > 10240u ||
                            write[5] != 0u || !m_host.normalizeGuestAddress(write[6], physical) || physical == 0u ||
                            physical != (write[6] & 0x1FFFFFFFu) || (physical & 15u) != 0u ||
                            physical >= 32u*1024u*1024u || write[3] > 32u*1024u*1024u - physical)
                            throw research::UnimplementedService("SIF MC write: unsupported bounded aligned Original source request");
                        std::vector<uint8_t> probe(write[3]);
                        if (!m_host.readGuest(physical, probe.data(), probe.size()))
                            throw research::UnimplementedService("SIF MC write: inaccessible EE source");
                        writeAddress = physical;writeBytes = write[3];
                    }
                    auto readBuffers = memoryCardRead ?
                        mcReadBuffers(m_host, m_memory, request[8], boundServer->buffer,
                            receiveAddress, m_eeCommandBuffer, memoryCardWritable) : McReadBuffers{};
                    if (memoryCardWrite) { readBuffers.data=writeAddress;readBuffers.bytes=writeBytes; }
                    PendingRawCall pending;
                    pending.memoryCardDataAddress = readBuffers.data;
                    pending.memoryCardDataBytes = readBuffers.bytes;
                    pending.memoryCardAlignmentAddress = readBuffers.alignment;
                    pending.server = *boundServer;
                    pending.request = request;
                    pending.receiveAddress = receiveAddress;
                    if (memoryCardGetInfo)
                        pending.auxiliaryDataAddress = mcGetInfoDataBuffer(m_host, m_memory,
                            boundServer->buffer, receiveAddress, m_eeCommandBuffer);
                    pending.description = rpcDescription;
                    pending.deadline = std::numeric_limits<uint64_t>::max();
                    auto [inserted, ok] = m_pendingRawCalls.emplace(boundServer->queue, std::move(pending));
                    try
                    {
                        inserted->second.deadline = executor.enqueueRegisteredRpcCall(boundServer->queue,
                            boundServer->function, request[8], boundServer->buffer, request[9], boundServer->gp);
                    }
                    catch (const research::UnimplementedService &failure)
                    {
                        m_pendingRawCalls.erase(inserted);
                        throw research::UnimplementedService("SIF raw RPC failure " + rpcDescription + " cause=" + failure.what());
                    }
                    if (sg2Commands && request[9] == 288u && m_memory.read32(boundServer->buffer) == 17u)
                    {
                        std::array<uint8_t, 288> batch{};
                        if (!m_memory.readRam(boundServer->buffer, batch.data(), batch.size()))
                            throw research::UnimplementedService("SIF SG2: unreadable init-batch diagnostic");
                        constexpr char hex[] = "0123456789abcdef";
                        std::ostringstream detail;
                        detail << "[SG2:init-batch] bytes=288 hex=";
                        for (const uint8_t byte : batch)
                            detail << hex[byte >> 4u] << hex[byte & 15u];
                        m_host.log(LogLevel::Debug, detail.str());
                    }
                    return; // No result data/RPC_END until the scheduled real return.
                }
                {
                    const IopMemory::RawRpcCallGuard context{m_memory};
                    try
                    {
                        returnPointer = executor.executeGuestFunctionWithBudget(boundServer->function,
                            request[8], boundServer->buffer, request[9], 0u, boundServer->gp, 100000u);
                    }
                    catch (const research::UnimplementedService &failure)
                    {
                        throw research::UnimplementedService("SIF raw RPC failure " + rpcDescription +
                            " cause=" + failure.what());
                    }
                }
                // Original1880 does not substitute the request buffer on null.
                outputBytes = returnPointer != 0u ? request[11] : 0u;
                if (outputBytes != 0u)
                {
                    std::array<uint8_t, 144> output{};
                    if (!m_memory.readRam(returnPointer, output.data(), outputBytes) ||
                        !m_host.writeGuest(receiveAddress, output.data(), outputBytes))
                        throw research::UnimplementedService("SIF raw call: return data copy failed");
                }
            }
            else if (request[2] == 0x8000000Cu)
            {
                // Original SIFCMD d18 replies with attached IOP data, then RPC_END.
                // The original EE handler owns the caller record and semaphore.
                const uint32_t size = request[10];
                uint32_t destination = 0u;
                if (request[0] != 64u || request[1] != 0u || size == 0u ||
                    size > IopMemory::RamSize || m_initGeneration != m_kernel.generation() ||
                    !m_memory.ownsRamRange(request[8], size) ||
                    !m_host.normalizeGuestAddress(request[9], destination) || destination == 0u ||
                    destination != (request[9] & 0x1FFFFFFFu) ||
                    destination > std::numeric_limits<uint32_t>::max() - size ||
                    (destination < m_eeCommandBuffer + 128u && m_eeCommandBuffer < destination + size))
                    throw research::UnimplementedService("SIF GetOtherData: unsupported packet or data range");
                std::vector<uint8_t> data(size);
                std::array<uint8_t, 128> peer{};
                if (!m_host.readGuest(destination, data.data(), data.size()) ||
                    !m_host.readGuest(m_eeCommandBuffer, peer.data(), peer.size()) || peer[0] != 0u ||
                    !m_memory.readRam(request[8], data.data(), data.size()))
                    throw research::UnimplementedService("SIF GetOtherData: unavailable data range or reply peer");
                if (!m_host.writeGuest(destination, data.data(), data.size()))
                    throw research::UnimplementedService("SIF GetOtherData: attached data copy failed");
                outputBytes = size;
            }
            else
                fail();
            deliverRawReply(request, outputBytes);
            return;
        }
        if (m_commandBuffer == 0u || IopMemory::physicalAddress(transfer.destinationAddress) != m_commandBuffer ||
            (transfer.size != 16u && transfer.size != 20u))
            fail();
        std::array<uint32_t, 5> words{};
        if (!m_memory.readRam(m_commandBuffer, words.data(), transfer.size) ||
            words[0] != transfer.size || words[1] != 0u || words[2] != 0x80000002u)
            fail();
        if (words[3] == 0u && transfer.size == 20u && !m_bootstrapAcknowledged)
        {
            uint32_t peer = 0u;
            std::array<uint8_t, 128> probe{};
            if (!m_host.normalizeGuestAddress(words[4], peer) || (peer & 15u) != 0u || peer == 0u ||
                !m_host.readGuest(peer, probe.data(), probe.size()))
                fail();
            if (m_initGeneration != m_kernel.generation() || m_kernel.systemEventFlagId() == 0)
                throw research::UnimplementedService("SIF CMD2: missing current system event");
            m_peerReceipt.reset();
            m_eeCommandBuffer = peer;
            m_memory.write8(m_commandBuffer, 0u);
            m_memory.write32(0x1D000020u, 0x20000u);
            if (!m_kernel.setInternalEventFlag(m_kernel.systemEventFlagId(), 0x100u))
                throw research::UnimplementedService("SIF CMD2: system event100 unavailable");
            return;
        }
        if (words[3] != 1u || transfer.size != 16u || m_eeCommandBuffer == 0u || m_bootstrapPhase1)
            fail();
        if (m_initGeneration != m_kernel.generation() || m_kernel.systemEventFlagId() == 0)
            throw research::UnimplementedService("SIF CMD2: missing current system event");
        m_memory.write8(m_commandBuffer, 0u);
        m_bootstrapPhase1 = true;
        if (!m_kernel.setInternalEventFlag(m_kernel.systemEventFlagId(), 0x800u))
            throw research::UnimplementedService("SIF CMD2: system event800 unavailable");
    }


    void IopRpcBridge::deliverRawReply(const std::array<uint32_t, 16> &request, uint32_t outputBytes)
    {
    // Original1880/d18/ba4 select a separate indexed pool for flags bit2.
    // Out-of-range/negative indices fall back to generalb54's ring.
    // Bind always uses that general ring. Preserve untouched bytes.
    std::array<uint32_t, 16> *replyPacket = nullptr;
    const uint32_t requestIndex = request[4] >> 16u;
    if ((request[2] == 0x8000000Au || request[2] == 0x8000000Cu) &&
        (request[4] & 4u) != 0u && requestIndex < 32u)
        replyPacket = &m_rpcIndexedReplyPool[requestIndex];
    else
    {
        const uint32_t slot = m_rpcReplyCursor % 32u;
        m_rpcReplyCursor = slot + 1u;
        replyPacket = &m_rpcReplyPool[slot];
    }
    auto &reply = *replyPacket;
    if (request[2] == 0x8000000Au && request[12] == 0u)
    {
        // Source-bound queued SG2/DBC only. Original SIFCMD191c..19d4 sends
        // the payload first, then this pooled record to requestSelf; no RPC_END.
        const auto buffers = directReplyBuffers(m_host, request, m_eeCommandBuffer, request[11]);
        reply[7] = request[7];
        reply[8] = request[2];
        reply[4] = 0u;
        reply[6] = 0u;
        if (!m_host.writeGuest(buffers[1], reply.data(), sizeof(reply)))
            throw research::UnimplementedService("SIF direct reply: completion copy failed");
        return;
    }
    reply[0] = 64u | (outputBytes << 8u);
    reply[1] = outputBytes != 0u ? (request[2] == 0x8000000Cu ? request[9] : request[10]) : 0u;
    reply[2] = 0x80000008u;
    reply[7] = request[7];
    reply[8] = request[2];
    if (request[2] == 0x80000009u)
    {
        reply[5] = request[5];
        reply[9] = 0u;
        reply[10] = 0u;
        const auto server = m_servers.find(request[8]);
        if (server != m_servers.end() && server->second.function != 0u)
        {
            reply[9] = server->second.serverData;
            reply[10] = server->second.buffer;
        }
    }
    if (request[2] == 0x8000000Cu)
    {
        // Original d64/d74/d80/d8c/d98 preserve these request fields.
        reply[5] = request[5];
        reply[9] = request[8];
        reply[10] = request[9];
        reply[11] = request[10];
    }
    if (!deliverRawCommandWithReceipt(reply.data(), sizeof(reply)))
        throw research::UnimplementedService("SIF raw RPC: reply receive unavailable or EE buffer busy");
    }

    void IopRpcBridge::requirePendingBudget(uint64_t currentCycle, uint64_t generation) const
    {
        for (const auto &[queue, call] : m_pendingRawCalls)
            if (call.server.generation != generation || currentCycle >= call.deadline)
                throw research::UnimplementedService("SIF queued RPC stale/cycle budget: " + call.description);
    }

    uint64_t IopRpcBridge::nextPendingDeadline(uint64_t fallback) const noexcept
    {
        for (const auto &[queue, call] : m_pendingRawCalls)
            fallback = std::min(fallback, call.deadline);
        return fallback;
    }

    std::string IopRpcBridge::pendingCallDescription(uint32_t queue) const
    {
        const auto call = m_pendingRawCalls.find(queue);
        return call != m_pendingRawCalls.end() ? call->second.description : "queue has no pending RPC";
    }

    void IopRpcBridge::completeQueuedCall(uint32_t queue, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        const auto found = m_pendingRawCalls.find(queue);
        if (found == m_pendingRawCalls.end())
            throw research::UnimplementedService("SIF queue: unrequested completion");
        const PendingRawCall &call = found->second;
        const auto actualQueue = m_kernel.activeRpcQueue(cpu);
        if (!actualQueue || *actualQueue != queue || !m_kernel.isCurrentThreadCpu(cpu) ||
            cpu.pc != kRpcReturnSentinel || cpu.exception || cpu.gpr[28] != call.server.gp)
            throw research::UnimplementedService("SIF queued RPC completion has no actual owner return: " + call.description);
        m_kernel.requireCurrentStack(cpu, 0u, 168u);
        const uint32_t returnPointer = cpu.gpr[2];
        constexpr std::array<uint8_t, 32> originalLoadfile{
            0x79,0xdb,0xd7,0x99,0x42,0xcb,0x24,0x1a,0xf3,0x11,0x6b,0x9f,0xfe,0xc4,0x25,0x42,
            0x0c,0xdf,0xdd,0xf3,0x52,0x9b,0x52,0xe8,0xad,0x3f,0xf3,0x80,0x5a,0x32,0xf7,0xa1};
        constexpr std::array<uint8_t, 32> originalMcserv{
            0x50,0x06,0xb0,0xdd,0x65,0x0f,0xa4,0x16,0xd0,0x3a,0x55,0x9b,0xc8,0xe3,0xba,0xe8,
            0xa7,0xae,0x95,0xbe,0x81,0xf3,0xe4,0xf3,0xfd,0x9b,0xd5,0x24,0xfa,0x27,0xe0,0x00};
        constexpr std::array<uint8_t, 32> originalSg2{
            0x05,0xb8,0x4e,0xe4,0x44,0xc7,0x13,0x99,0xcc,0x86,0x13,0xe3,0x26,0x02,0x12,0xc9,
            0x95,0x19,0xc1,0x0e,0xdb,0xa1,0x0c,0x9a,0xc5,0xfc,0xdd,0xa1,0x76,0xa6,0x23,0x67};
        constexpr std::array<uint8_t, 32> originalDbc{
            0x60,0xbf,0xea,0x7d,0x08,0x77,0xdf,0x3a,0xf3,0x70,0x67,0x66,0x66,0xe5,0xf1,0x04,
            0x3b,0x6e,0x71,0x72,0x3f,0xab,0x94,0xcd,0xff,0x79,0x0c,0x19,0xe7,0x5e,0x12,0xe7};
        const bool sg2Commands = call.server.sid == 0x11223344u && call.request[8] == 0u;
        const bool dbcData2 = (call.server.sid == 0x8000131Eu && call.request[8] == 0u) ||
                              (call.server.sid == 0x8000131Fu && call.request[8] == 1u);
        const auto *originalSource = dbcData2 ? &originalDbc : (sg2Commands ? &originalSg2 : (call.server.sid == 0x80000006u ? &originalLoadfile :
            (call.server.sid == 0x80000400u && (call.request[8] == 254u || call.request[8] == 1u || call.request[8] == 2u ||
                call.request[8] == 3u || call.request[8] == 5u || call.request[8] == 6u || call.request[8] == 13u) ? &originalMcserv : nullptr)));
        const auto server = m_servers.find(call.server.sid);
        if (m_initGeneration != m_kernel.generation() || call.server.generation != m_kernel.generation() ||
            server == m_servers.end() || server->second.queue != queue ||
            server->second.function != call.server.function || server->second.gp != call.server.gp ||
            originalSource == nullptr || !hasSourceBoundServer(call.server.sid, *originalSource, executor))
            throw research::UnimplementedService("SIF queued RPC return has stale/foreign source: " + call.description);
        if (call.server.sid == 0x80000400u && call.request[8] == 1u &&
            (call.auxiliaryDataAddress == 0u || call.auxiliaryDmaId == 0u || !call.auxiliaryDmaPolled ||
             !m_committedDmaIds.contains(call.auxiliaryDmaId) ||
             mcGetInfoDataBuffer(m_host, m_memory, call.server.buffer,
                 call.receiveAddress, m_eeCommandBuffer) != call.auxiliaryDataAddress))
            throw research::UnimplementedService("SIF MC GetInfo: handler returned without committed/polled192B data");
        if (sg2Commands || dbcData2)
        {
            if (returnPointer == 0u)
                throw research::UnimplementedService("SIF direct reply: original handler returned no payload");
            const auto buffers = directReplyBuffers(m_host, call.request, m_eeCommandBuffer, call.request[11]);
            std::array<uint8_t, 64> probe{};
            if (buffers[0] != call.receiveAddress || !m_host.readGuest(buffers[1], probe.data(), probe.size()))
                throw research::UnimplementedService("SIF direct reply: completion range changed before original return");
        }
        const uint32_t outputBytes = returnPointer != 0u ? call.request[11] : 0u;
        if (outputBytes != 0u)
        {
            uint32_t receive = 0u;
            std::array<uint8_t, 448> bytes{};
            if (outputBytes > bytes.size() || (returnPointer & 3u) != 0u ||
                !m_memory.ownsRamRange(returnPointer, outputBytes) ||
                !m_memory.readRam(returnPointer, bytes.data(), outputBytes) ||
                !m_host.normalizeGuestAddress(call.request[10], receive) || receive != call.receiveAddress ||
                !m_host.readGuest(receive, bytes.data(), outputBytes) ||
                !m_memory.readRam(returnPointer, bytes.data(), outputBytes) ||
                !m_host.writeGuest(receive, bytes.data(), outputBytes))
                throw research::UnimplementedService("SIF queued RPC original return copy failed: " + call.description);
        }
        deliverRawReply(call.request, outputBytes);
        m_pendingRawCalls.erase(found);
    }

    void IopRpcBridge::removeServersInRange(uint32_t base, uint32_t size)
    {
        for (auto server = m_servers.begin(); server != m_servers.end();)
        {
            const uint32_t function = IopMemory::physicalAddress(server->second.function);
            if (function >= base && function < base + size)
                server = m_servers.erase(server);
            else
                ++server;
        }
    }

    std::optional<RpcHandlerSource> IopRpcBridge::serverSource(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() ? server->second.source : std::nullopt;
    }

    bool IopRpcBridge::hasSourceBoundServer(uint32_t sid,
        const std::array<uint8_t, 32> &expectedInputSha256, const IopGuestExecutor &executor) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() && server->second.generation == m_kernel.generation() &&
            server->second.source && server->second.source->function == server->second.function &&
            server->second.source->gp == server->second.gp &&
            executor.validateRpcHandlerSource(*server->second.source, expectedInputSha256);
    }

    bool IopRpcBridge::hasServer(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() && server->second.function != 0u;
    }
}
