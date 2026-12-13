#include "ps2_iop_host.h"
#include "ps2_mc_readonly.h"
#include "ps2_spu2_pcm_output.h"
#include "../../../ps2xIOP/src/emulator/services/iop_reboot.h"
#include "ps2_sif_smflag.h"

#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "ps2x/iop/research_failure.h"
#include "Kernel/Stubs/SIF.h"
#include "runtime/ps2_memory.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "Kernel/Syscalls/Common.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

#if !defined(_WIN32)
#include <sys/types.h>
#endif

void PS2IopHostAdapter::attachIopRebootState(ps2x::iop::detail::IopRebootState &state)
{
    if (m_rebootState && m_rebootState != &state)
        throw std::logic_error("IOP reboot peer already belongs to another emulator");
    m_rebootState = &state;
}

void PS2IopHostAdapter::detachIopRebootState(ps2x::iop::detail::IopRebootState &state) noexcept
{
    if (m_rebootState == &state)
        m_rebootState = nullptr;
}

void PS2IopHostAdapter::observeSifRegisterClear(uint32_t reg, uint32_t value)
{
    using namespace ps2x::iop::detail;
    if (!m_rebootState || m_rebootState->phase() != IopRebootPhase::Accepted ||
        !m_rebootState->request())
        return;
    if (reg != 4u && reg != 0x80000002u && reg != 0x80000000u)
        return;
    const auto &request = *m_rebootState->request();
    m_rebootState->observePostacceptClear(m_rebootState->generation(), request.ticket, reg, value);
}

PS2IopHostAdapter::CallScope::CallScope(PS2IopHostAdapter &owner, R5900Context *context, uint8_t *rdram)
    : m_lock(owner.m_callMutex),
      m_owner(&owner),
      m_previousContext(owner.m_activeContext),
      m_previousRdram(owner.m_activeRdram),
      m_previousToken(owner.m_activeToken)
{
    m_token = owner.m_nextToken++;
    if (m_token == 0)
    {
        m_token = owner.m_nextToken++;
    }
    owner.m_activeContext = context;
    owner.m_activeRdram = rdram;
    owner.m_activeToken = m_token;
}

PS2IopHostAdapter::CallScope::~CallScope()
{
    release();
}

PS2IopHostAdapter::CallScope::CallScope(CallScope &&other) noexcept
    : m_lock(std::move(other.m_lock)),
      m_owner(std::exchange(other.m_owner, nullptr)),
      m_previousContext(other.m_previousContext),
      m_previousRdram(other.m_previousRdram),
      m_previousToken(other.m_previousToken),
      m_token(other.m_token)
{
}

PS2IopHostAdapter::CallScope &PS2IopHostAdapter::CallScope::operator=(CallScope &&other) noexcept
{
    if (this != &other)
    {
        release();
        m_lock = std::move(other.m_lock);
        m_owner = std::exchange(other.m_owner, nullptr);
        m_previousContext = other.m_previousContext;
        m_previousRdram = other.m_previousRdram;
        m_previousToken = other.m_previousToken;
        m_token = other.m_token;
    }
    return *this;
}

void PS2IopHostAdapter::CallScope::release()
{
    if (m_owner)
    {
        m_owner->m_activeContext = m_previousContext;
        m_owner->m_activeRdram = m_previousRdram;
        m_owner->m_activeToken = m_previousToken;
        m_owner = nullptr;
    }
}

PS2IopHostAdapter::PS2IopHostAdapter(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

bool PS2IopHostAdapter::submitSpu2Pcm(
    std::span<const ps2x::iop::detail::IopSpu2PcmHost::Frame> frames, unsigned rate)
{
    if (!m_spu2PcmOutput)
        m_spu2PcmOutput = std::make_unique<ps2x::host::Spu2PcmOutput>();
    return m_spu2PcmOutput->submit(frames, rate);
}

PS2IopHostAdapter::~PS2IopHostAdapter()
{
    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    for (auto &[handle, file] : m_hostFiles)
    {
        (void)handle;
        if (file.stream)
        {
            std::fclose(file.stream);
        }
    }
    m_hostFiles.clear();
}

void PS2IopHostAdapter::configureColdIopBoot(std::string_view profile, std::string_view modulePath)
{
    if (profile.empty() || profile == "disabled")
    {
        m_coldIopModulePath.clear();
        m_coldIopCdvdBoot = false;
        return;
    }
    const bool cdvdBoot = profile == "sces-53642-disc-fileio-0212-cdvd-0226";
    if ((profile != "sces-53642-disc-fileio-0212-heap" && !cdvdBoot) ||
        !modulePath.starts_with("host:") || modulePath.size() <= 5u)
        throw std::invalid_argument("Unsupported cold IOP profile or prepared VFS image path");
    m_coldIopModulePath.assign(modulePath);
    m_coldIopCdvdBoot = cdvdBoot;
}

void PS2IopHostAdapter::startConfiguredColdIopBoot()
{
    if (m_coldIopModulePath.empty())
        return;
    const auto before = m_runtime.iopDebugSnapshot();
    if (before.emulatorLoadedModules != 0u)
        throw ps2x::iop::research::UnimplementedService("Cold IOP profile requires a fresh real IOP reset");
    // Existing VFS and physical IRX loader. No temporary writes over the game
    // ELF and no ROM metadata fallback. Worker registration happens normally.
    const auto result = m_runtime.loadIopModule(m_coldIopModulePath);
    const auto after = m_runtime.iopDebugSnapshot();
    if (!result.handled || result.moduleId <= 0 || result.startResult != 0 ||
        after.emulatorLoadedModules != 1u || after.emulatorThreads < 2u ||
        after.emulatorInstructions <= before.emulatorInstructions)
        throw ps2x::iop::research::UnimplementedService("Cold IOP profile physical FILEIO entry did not complete");
    log(ps2x::iop::LogLevel::Info, "[IOP:cold-profile] DiscFILEIO0212 entry complete; RPC readiness remains actual registry state");

    if (m_coldIopCdvdBoot)
    {
        const auto cdvdResult = m_runtime.loadIopModule("host:ioprp_table_index_12.elf");
        const auto afterCdvd = m_runtime.iopDebugSnapshot();
        if (!cdvdResult.handled || cdvdResult.moduleId <= 0 || cdvdResult.startResult != 0 ||
            afterCdvd.emulatorLoadedModules != 2u ||
            afterCdvd.emulatorInstructions <= after.emulatorInstructions)
            throw ps2x::iop::research::UnimplementedService("Cold IOP profile physical CDVDFSV entry did not complete");
        log(ps2x::iop::LogLevel::Info, "[IOP:cold-profile] DiscCDVDFSV0226 entry complete; RPC readiness remains actual registry state");
    }
}

PS2IopHostAdapter::CallScope PS2IopHostAdapter::enterCall(R5900Context *context, uint8_t *rdram)
{
    return CallScope(*this, context, rdram);
}

bool PS2IopHostAdapter::guestRange(uint32_t address, size_t size, uint8_t *&begin) const
{
    begin = nullptr;
    uint8_t *const rdram = m_activeRdram
                               ? m_activeRdram
                               : m_runtime.memory().getRDRAM();
    if (!rdram)
    {
        return false;
    }
    if (size == 0)
    {
        begin = getMemPtr(rdram, address);
        return begin != nullptr;
    }
    if (size - 1 > std::numeric_limits<uint32_t>::max() - address)
    {
        return false;
    }
    uint8_t *const first = getMemPtr(rdram, address);
    uint8_t *const last = getMemPtr(rdram, address + static_cast<uint32_t>(size - 1));
    if (!first || !last || last < first || static_cast<size_t>(last - first) != size - 1)
    {
        return false;
    }
    begin = first;
    return true;
}

bool PS2IopHostAdapter::readGuest(uint32_t address, void *destination, size_t size) const
{
    if (!destination && size != 0)
    {
        return false;
    }
    uint8_t *source = nullptr;
    if (!guestRange(address, size, source))
    {
        return false;
    }
    if (size != 0)
    {
        std::memcpy(destination, source, size);
    }
    return true;
}

bool PS2IopHostAdapter::writeGuest(uint32_t address, const void *source, size_t size)
{
    if (!source && size != 0)
    {
        return false;
    }
    uint8_t *destination = nullptr;
    if (!guestRange(address, size, destination))
    {
        return false;
    }
    if (size != 0)
    {
        // These adapter writes commit IOP transfer payloads directly to EE RAM.
        // A held global suspend needs a deferred owner, never a partial copy.
        if (ps2x::iop::research::strictUnimplemented &&
            (m_runtime.memory().readIORegister(0x1000F520u) & 0x10000u) != 0u)
            throw ps2x::iop::research::UnimplementedService(
                "IOP-to-EE payload while DMAC suspended requires deferred transfer owner");
        uint8_t *const rdram = m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM();
        ps2TraceGuestRangeWrite(rdram, address, static_cast<uint32_t>(size), "IopHost::writeGuest", nullptr);
        std::memcpy(destination, source, size);
    }
    return true;
}

bool PS2IopHostAdapter::zeroGuest(uint32_t address, size_t size)
{
    uint8_t *destination = nullptr;
    if (!guestRange(address, size, destination))
    {
        return false;
    }
    if (size != 0)
    {
        // These adapter writes commit IOP transfer payloads directly to EE RAM.
        // A held global suspend needs a deferred owner, never a partial copy.
        if (ps2x::iop::research::strictUnimplemented &&
            (m_runtime.memory().readIORegister(0x1000F520u) & 0x10000u) != 0u)
            throw ps2x::iop::research::UnimplementedService(
                "IOP-to-EE payload while DMAC suspended requires deferred transfer owner");
        uint8_t *const rdram = m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM();
        ps2TraceGuestRangeWrite(rdram, address, static_cast<uint32_t>(size), "IopHost::zeroGuest", nullptr);
        std::memset(destination, 0, size);
    }
    return true;
}

bool PS2IopHostAdapter::normalizeGuestAddress(uint32_t address, uint32_t &normalized) const
{
    bool scratchpad = false;
    if (!ps2ResolveGuestPointer(address, normalized, scratchpad) || scratchpad)
    {
        normalized = 0;
        return false;
    }
    return true;
}

bool PS2IopHostAdapter::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_runtime.readIopMemory(address, destination, size);
}

bool PS2IopHostAdapter::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_runtime.writeIopMemory(address, source, size);
}

bool PS2IopHostAdapter::zeroIopMemory(uint32_t address, size_t size)
{
    return m_runtime.zeroIopMemory(address, size);
}

bool PS2IopHostAdapter::normalizeIopAddress(uint32_t address, uint32_t &normalized) const
{
    if (!m_runtime.isIopMemoryRange(address, 0u))
    {
        normalized = 0u;
        return false;
    }
    normalized = address & 0x1FFFFFFFu;
    return true;
}

uint32_t PS2IopHostAdapter::allocateIopHandle(ps2x::iop::IopHandleKind kind)
{
    uint8_t *const rdram = m_activeRdram
                               ? m_activeRdram
                               : m_runtime.memory().getRDRAM();
    if (!rdram)
    {
        return 0;
    }
    return kind == ps2x::iop::IopHandleKind::RpcPacket
               ? rpcAllocPacketAddr(rdram)
               : rpcAllocServerAddr(rdram);
}

uint32_t PS2IopHostAdapter::allocateGuest(uint32_t size, uint32_t alignment)
{
    return m_runtime.guestMalloc(size, alignment);
}

void PS2IopHostAdapter::freeGuest(uint32_t address)
{
    m_runtime.guestFree(address);
}

void PS2IopHostAdapter::audioCommand(uint32_t sid,
                                     uint32_t function,
                                     ps2x::iop::GuestBuffer send,
                                     ps2x::iop::GuestBuffer receive)
{
    uint8_t *sendPointer = nullptr;
    uint8_t *receivePointer = nullptr;
    if (send.address && !guestRange(send.address, send.size, sendPointer))
    {
        sendPointer = nullptr;
    }
    if (receive.address && !guestRange(receive.address, receive.size, receivePointer))
    {
        receivePointer = nullptr;
    }
    m_runtime.audioBackend().onSoundCommand(sid,
                                            function,
                                            sendPointer,
                                            send.size,
                                            receivePointer,
                                            receive.size);
}

namespace
{
    // Host paths cross the IopHost string interface in UTF-8.
    std::string hostPathUtf8(const std::filesystem::path &path)
    {
        const auto text = path.u8string();
        return {reinterpret_cast<const char *>(text.data()), text.size()};
    }
}

std::string PS2IopHostAdapter::hostPath(ps2x::iop::HostPathKind kind) const
{
    const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
    switch (kind)
    {
    case ps2x::iop::HostPathKind::CdRoot:
        return hostPathUtf8(paths.cdRoot);
    case ps2x::iop::HostPathKind::CdImage:
        return hostPathUtf8(paths.cdImage);
    case ps2x::iop::HostPathKind::HostRoot:
        return hostPathUtf8(paths.hostRoot);
    case ps2x::iop::HostPathKind::MemoryCardRoot:
        return hostPathUtf8(paths.mcRoot);
    case ps2x::iop::HostPathKind::ElfDirectory:
    default:
        return hostPathUtf8(paths.elfDirectory);
    }
}

std::string PS2IopHostAdapter::translateGuestPath(std::string_view path) const
{
    const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
    const PS2VfsMounts mounts{paths.hostRoot, paths.cdRoot, paths.mcRoot};
    std::filesystem::path hostPath;
    if (!m_runtime.vfs().resolveHostPath(path, mounts, hostPath))
        return {};
    return hostPathUtf8(hostPath);
}

uint64_t PS2IopHostAdapter::openHostFile(std::string_view path)
{
    if (path.empty())
    {
        return 0u;
    }

    std::filesystem::path hostPath;
    try
    {
        hostPath = std::filesystem::u8path(path);
    }
    catch (const std::filesystem::filesystem_error &)
    {
        return 0u;
    }
#if defined(_WIN32)
    std::FILE *stream = ::_wfopen(hostPath.c_str(), L"rb");
#else
    std::FILE *stream = std::fopen(hostPath.c_str(), "rb");
#endif
    if (!stream)
    {
        return 0u;
    }

    std::error_code error;
    const uint64_t size = std::filesystem::file_size(hostPath, error);
    if (error)
    {
        std::fclose(stream);
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    uint64_t handle = m_nextHostFileHandle++;
    if (handle == 0u)
    {
        handle = m_nextHostFileHandle++;
    }
    m_hostFiles.emplace(handle, HostFile{stream, size});
    return handle;
}

bool PS2IopHostAdapter::hostFileSize(uint64_t handle, uint64_t &size) const
{
    size = 0u;
    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    const auto it = m_hostFiles.find(handle);
    if (it == m_hostFiles.end() || !it->second.stream)
    {
        return false;
    }
    size = it->second.size;
    return true;
}

bool PS2IopHostAdapter::readHostFile(uint64_t handle,
                                     uint64_t offset,
                                     void *destination,
                                     size_t size,
                                     size_t &bytesRead)
{
    bytesRead = 0u;
    if (!destination && size != 0u)
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    const auto it = m_hostFiles.find(handle);
    if (it == m_hostFiles.end() || !it->second.stream)
    {
        return false;
    }

#if defined(_WIN32)
    if (offset > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        _fseeki64(it->second.stream, static_cast<int64_t>(offset), SEEK_SET) != 0)
#else
    if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
        fseeko(it->second.stream, static_cast<off_t>(offset), SEEK_SET) != 0)
#endif
    {
        return false;
    }

    bytesRead = size == 0u
                    ? 0u
                    : std::fread(destination, 1u, size, it->second.stream);
    if (bytesRead < size && std::ferror(it->second.stream))
    {
        std::clearerr(it->second.stream);
        return false;
    }
    return true;
}

void PS2IopHostAdapter::closeHostFile(uint64_t handle)
{
    std::FILE *stream = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_hostFileMutex);
        const auto it = m_hostFiles.find(handle);
        if (it == m_hostFiles.end())
        {
            return;
        }
        stream = it->second.stream;
        m_hostFiles.erase(it);
    }
    if (stream)
    {
        std::fclose(stream);
    }
}

bool PS2IopHostAdapter::sio2MemoryCardAbsent(uint32_t port, uint32_t slot) const
{
#if defined(PS2X_RESEARCH_PRIVATE_IO)
    // Serial media presence is independent of the legacy host-directory API.
    // This bounded research profile represents two empty physical slots.
    const char *profile = std::getenv("PS2X_RESEARCH_MC_MEDIA");
    if (profile == nullptr)
        return false;
    if (std::strcmp(profile, "readonly-raw8") == 0 || std::strcmp(profile, "write-test-raw8") == 0)
    {
        (void)sio2MemoryCardImage(0u, 0u); // Validate the explicit copy even if port1 is queried first.
        return port == 1u && slot == 0u;
    }
    if (std::strcmp(profile, "absent") != 0)
        throw ps2x::iop::research::UnimplementedService("IOP MC: unsupported explicit serial media profile");
    return port < 2u && slot == 0u;
#else
    return false;
#endif
}

std::span<const uint8_t> PS2IopHostAdapter::sio2MemoryCardImage(uint32_t port, uint32_t slot) const
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    const char *profile = std::getenv("PS2X_RESEARCH_MC_MEDIA");
    if (profile && std::strcmp(profile, "write-test-raw8") == 0)
    {
        std::call_once(m_writeTestCardOnce, [this] {
            m_writeTestCard = std::make_unique<ps2x::iop::detail::WriteTestMemoryCard>(PS2Runtime::getIoPaths().hostRoot);
        });
        if (port == 0u && slot == 0u) return m_writeTestCard->image();
    }
    if (profile && std::strcmp(profile, "readonly-raw8") == 0)
    {
        std::call_once(m_readOnlyCardOnce, [this] {
            m_readOnlyCard = ps2x::iop::detail::loadReadOnlyMemoryCard(PS2Runtime::getIoPaths().hostRoot);
        });
        if (port == 0u && slot == 0u) return m_readOnlyCard;
    }
#else
    (void)port;(void)slot;
#endif
    return {};
}

bool PS2IopHostAdapter::sio2MemoryCardWritable(uint32_t port, uint32_t slot) const
{
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    const char *profile = std::getenv("PS2X_RESEARCH_MC_MEDIA");
    if (profile && std::strcmp(profile, "write-test-raw8") == 0)
    { (void)sio2MemoryCardImage(port, slot);return port == 0u && slot == 0u && m_writeTestCard != nullptr; }
#else
    (void)port;(void)slot;
#endif
    return false;
}

void PS2IopHostAdapter::sio2MemoryCardProgram(uint32_t port, uint32_t slot, uint32_t address, std::span<const uint8_t> data)
{
    if (!sio2MemoryCardWritable(port, slot))
        throw ps2x::iop::research::UnimplementedService("MC program outside explicit work profile");
    m_writeTestCard->program(address, data);
}

void PS2IopHostAdapter::sio2MemoryCardErase(uint32_t port, uint32_t slot, uint32_t address)
{
    if (!sio2MemoryCardWritable(port, slot))
        throw ps2x::iop::research::UnimplementedService("MC erase outside explicit work profile");
    m_writeTestCard->erase(address);
}

int32_t PS2IopHostAdapter::memoryCard(const ps2x::iop::MemoryCardRequest &request)
{
    if (request.operation == ps2x::iop::MemoryCardOperation::PersistRaw)
    {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
        if (sio2MemoryCardWritable(request.arguments[0], request.arguments[1]))
        {
            m_writeTestCard->persist();
            return 0;
        }
#endif
        throw ps2x::iop::research::UnimplementedService("MC persistence outside explicit work profile");
    }
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    const char *media = std::getenv("PS2X_RESEARCH_MC_MEDIA");
    if (media && (std::strcmp(media, "readonly-raw8") == 0 || std::strcmp(media, "write-test-raw8") == 0))
        throw ps2x::iop::research::UnimplementedService("IOP MC raw-readonly: legacy host-directory HLE is forbidden");
#endif
    using Handler = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    Handler handler = nullptr;
    switch (request.operation)
    {
    case ps2x::iop::MemoryCardOperation::Init:
        handler = ps2_stubs::sceMcInit;
        break;
    case ps2x::iop::MemoryCardOperation::GetInfo:
        handler = ps2_stubs::sceMcGetInfo;
        break;
    case ps2x::iop::MemoryCardOperation::Open:
        handler = ps2_stubs::sceMcOpen;
        break;
    case ps2x::iop::MemoryCardOperation::Close:
        handler = ps2_stubs::sceMcClose;
        break;
    case ps2x::iop::MemoryCardOperation::Seek:
        handler = ps2_stubs::sceMcSeek;
        break;
    case ps2x::iop::MemoryCardOperation::Read:
        handler = ps2_stubs::sceMcRead;
        break;
    case ps2x::iop::MemoryCardOperation::Write:
        handler = ps2_stubs::sceMcWrite;
        break;
    case ps2x::iop::MemoryCardOperation::Flush:
        handler = ps2_stubs::sceMcFlush;
        break;
    case ps2x::iop::MemoryCardOperation::Chdir:
        handler = ps2_stubs::sceMcChdir;
        break;
    case ps2x::iop::MemoryCardOperation::GetDir:
        handler = ps2_stubs::sceMcGetDir;
        break;
    case ps2x::iop::MemoryCardOperation::SetFileInfo:
        handler = ps2_stubs::sceMcSetFileInfo;
        break;
    case ps2x::iop::MemoryCardOperation::Delete:
        handler = ps2_stubs::sceMcDelete;
        break;
    case ps2x::iop::MemoryCardOperation::Format:
        handler = ps2_stubs::sceMcFormat;
        break;
    case ps2x::iop::MemoryCardOperation::Unformat:
        handler = ps2_stubs::sceMcUnformat;
        break;
    case ps2x::iop::MemoryCardOperation::Mkdir:
        handler = ps2_stubs::sceMcMkdir;
        break;
    }
    if (!handler)
    {
        return -1;
    }

    R5900Context context{};
    for (size_t i = 0; i < 4u; ++i)
    {
        setRegU32(&context, static_cast<int>(4 + i), request.arguments[i]);
    }

    // EE n32 ABI: the fifth argument travels in $t0, matching the sceMc* stubs.
    setRegU32(&context, 8, request.arguments[4]);

    handler(m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM(),
            &context,
            &m_runtime);
    return ps2_stubs::getMemoryCardDebugSnapshot().lastResult;
}

bool PS2IopHostAdapter::hasGuestFunction(uint32_t address) const
{
    return m_runtime.hasFunction(address);
}

bool PS2IopHostAdapter::invokeGuestFunction(uint64_t callToken,
                                            uint32_t address,
                                            uint32_t a0,
                                            uint32_t a1,
                                            uint32_t a2,
                                            uint32_t a3,
                                            uint32_t *resultAddress)
{
    (void)callToken;
    (void)address;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    if (resultAddress)
    {
        *resultAddress = 0u;
    }
    return false;
}

bool PS2IopHostAdapter::sendSifCommand(uint32_t commandId,
                                       const void *packet,
                                       size_t packetSize)
{
    uint8_t *const rdram = m_activeRdram
                               ? m_activeRdram
                               : m_runtime.memory().getRDRAM();
    return ps2_stubs::dispatchSifCommand(rdram,
                                         &m_runtime,
                                         commandId,
                                         packet,
                                         packetSize);
}

bool PS2IopHostAdapter::publishSifCommandBuffer(uint32_t address)
{
    return ps2_stubs::publishSifCommandBuffer(address);
}

ps2x::iop::detail::IopSifCommandReceiveState PS2IopHostAdapter::sifCommandReceiveState() const
{
    // Stored register reads only: no DMA service, interrupt drain or FIFO poll.
    auto &memory = m_runtime.memory();
    return {memory.readIORegister(0x1000C000u), memory.readIORegister(0x1000C010u),
            memory.readIORegister(0x1000C020u), memory.readIORegister(0x1000E000u),
            memory.readIORegister(0x1000F520u)};
}

bool PS2IopHostAdapter::deliverRawSifCommand(uint32_t address, const void *packet, size_t size)
{
    uint8_t *const rdram = m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM();
    return ps2_stubs::deliverRawSifCommand(rdram, &m_runtime, address, packet, size);
}

void PS2IopHostAdapter::log(ps2x::iop::LogLevel level, std::string_view message)
{
    const char *prefix = "[ps2xIOP]";
    if (level == ps2x::iop::LogLevel::Warning)
    {
        prefix = "[ps2xIOP:warning]";
    }
    else if (level == ps2x::iop::LogLevel::Error)
    {
        prefix = "[ps2xIOP:error]";
    }
    std::cerr << prefix << ' ' << message << std::endl;
}

uint32_t PS2IopHostAdapter::readSifSmflag() const
{
    return ps2x::sif::readSmflag(m_runtime.memory());
}

uint32_t PS2IopHostAdapter::setSifSmflag(uint32_t mask)
{
    return ps2x::sif::setIopSmflag(m_runtime.memory(), mask);
}

void PS2IopHostAdapter::resetSifSmflag()
{
    ps2x::sif::resetSmflag(m_runtime.memory());
}
