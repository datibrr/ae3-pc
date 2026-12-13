#include "iop_cdvd.h"

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/ps2_path.h"
#include "ps2x/iop/research_failure.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kSectorSize = 2048u;
        constexpr uint32_t kPrimaryVolumeDescriptorLsn = 16u;
        constexpr uint32_t kVolumeDescriptorTerminatorLsn = 17u;
        constexpr uint32_t kFirstDirectoryLsn = 20u;
        constexpr uint32_t kCdvdErrorNone = 0u;
        constexpr uint32_t kCdvdErrorRead = 0x30u;
        constexpr uint32_t kCdvdTypePs2Dvd = 0x14u;
        constexpr uint32_t kCdvdReadyComplete = 2u;
        constexpr uint32_t kCdvdStatusPause = 0x0Au;
        constexpr uint32_t kCdvdInitExit = 5u;
        constexpr uint32_t kCdvdCallbackRead = 1u;
        constexpr uint32_t kCdvdCallbackSeek = 4u;
        constexpr uint32_t kCdvdCallbackStandby = 5u;
        constexpr uint32_t kCdvdInterruptReadyBits = 0x29u;
        constexpr uint32_t kEventFlagMulti = 2u;
        constexpr uint32_t kCdvdStreamTimeout = 5000u;
        constexpr uint32_t kCdvdSyncTimeout = 15000u;
        constexpr uint32_t kCdvdmanVersion = 0x0226u;

        std::array<uint8_t, 8> readVirtualRtc()
        {
            // SCMD08: stat, second, minute, hour, pad, day, month, year (BCD).
            // PCSX2 da6bae1050 CDVD.cpp supplies console RTC in GMT+9.
            std::array<uint8_t, 8> result{};
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            if (const char *configured = std::getenv("PS2X_RESEARCH_CDVD_RTC_BCD"))
            {
                if (std::strlen(configured) != 16u)
                    throw research::UnimplementedService("CDVD RTC: malformed explicit8B sample");
                const auto digit = [](char c) -> uint8_t {
                    if (c < '0' || c > '9') throw research::UnimplementedService("CDVD RTC: non-BCD sample");
                    return static_cast<uint8_t>(c - '0');
                };
                for (unsigned i = 0u; i < result.size(); ++i)
                    result[i] = (digit(configured[i*2u]) << 4u) | digit(configured[i*2u+1u]);
            }
            else
#endif
            {
                const std::time_t rtc = std::time(nullptr) + 9*60*60;
                std::tm tm{};
#if defined(_WIN32)
                if (gmtime_s(&tm, &rtc) != 0)
#else
                if (gmtime_r(&rtc, &tm) == nullptr)
#endif
                    throw research::UnimplementedService("CDVD RTC: host UTC sample unavailable");
                if (tm.tm_year < 100 || tm.tm_year > 199)
                    throw research::UnimplementedService("CDVD RTC: host sample outside2000..2099");
                const auto bcd = [](int value) { return static_cast<uint8_t>((value/10)*16 + value%10); };
                result = {0u,bcd(tm.tm_sec),bcd(tm.tm_min),bcd(tm.tm_hour),0u,bcd(tm.tm_mday),bcd(tm.tm_mon+1),bcd(tm.tm_year-100)};
            }
            const auto value = [&](unsigned i) { return (result[i] >> 4u)*10u + (result[i] & 15u); };
            const auto month = value(6u),day = value(5u),year = value(7u);
            constexpr std::array<uint8_t, 12> days{31,28,31,30,31,30,31,31,30,31,30,31};
            if (result[0] != 0u || result[4] != 0u || value(1u) > 59u || value(2u) > 59u || value(3u) > 23u ||
                month == 0u || month > 12u || day == 0u || day > (month == 2u && year%4u == 0u ? 29u : days[month-1u]))
                throw research::UnimplementedService("CDVD RTC: invalid explicit calendar/sample status");
            return result;
        }

        uint32_t alignSectors(uint64_t bytes)
        {
            return static_cast<uint32_t>((bytes + kSectorSize - 1u) / kSectorSize);
        }

        void writeLe16(uint8_t *destination, uint16_t value)
        {
            destination[0] = static_cast<uint8_t>(value);
            destination[1] = static_cast<uint8_t>(value >> 8u);
        }

        void writeBe16(uint8_t *destination, uint16_t value)
        {
            destination[0] = static_cast<uint8_t>(value >> 8u);
            destination[1] = static_cast<uint8_t>(value);
        }

        void writeLe32(uint8_t *destination, uint32_t value)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
                destination[i] = static_cast<uint8_t>(value >> (i * 8u));
        }

        void writeBe32(uint8_t *destination, uint32_t value)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
                destination[i] = static_cast<uint8_t>(value >> ((3u - i) * 8u));
        }

        void writeBoth16(uint8_t *destination, uint16_t value)
        {
            writeLe16(destination, value);
            writeBe16(destination + 2u, value);
        }

        void writeBoth32(uint8_t *destination, uint32_t value)
        {
            writeLe32(destination, value);
            writeBe32(destination + 4u, value);
        }

        std::string isoName(const std::filesystem::path &path, bool directory)
        {
            std::string name = path.filename().string();
            for (char &character : name)
            {
                const unsigned char byte = static_cast<unsigned char>(character);
                character = byte < 0x80u ? static_cast<char>(std::toupper(byte)) : '_';
            }
            if (name.size() > 200u)
                name.resize(200u);
            if (!directory && name.find(';') == std::string::npos)
                name += ";1";
            return name;
        }

        size_t directoryRecordSize(size_t identifierSize)
        {
            const size_t unpadded = 33u + identifierSize;
            return unpadded + (unpadded & 1u);
        }

        uint32_t directoryBytesFor(const std::vector<size_t> &identifierSizes)
        {
            uint64_t cursor = 0u;
            for (const size_t identifierSize : identifierSizes)
            {
                const uint64_t recordSize = directoryRecordSize(identifierSize);
                const uint64_t sectorOffset = cursor % kSectorSize;
                if (sectorOffset + recordSize > kSectorSize)
                    cursor += kSectorSize - sectorOffset;
                cursor += recordSize;
            }
            return static_cast<uint32_t>(std::max<uint64_t>(kSectorSize, alignSectors(cursor) * kSectorSize));
        }

        std::string normalizedIsoComponent(std::string_view value)
        {
            std::string result(value);
            const size_t semicolon = result.rfind(';');
            if (semicolon != std::string::npos && semicolon + 1u < result.size() &&
                std::all_of(result.begin() + static_cast<std::ptrdiff_t>(semicolon + 1u), result.end(),
                            [](unsigned char ch)
                            { return std::isdigit(ch) != 0; }))
            {
                result.resize(semicolon);
            }
            std::transform(result.begin(), result.end(), result.begin(),
                           [](unsigned char ch)
                           { return static_cast<char>(std::toupper(ch)); });
            return result;
        }

        size_t writeDirectoryRecord(uint8_t *destination,
                                    uint32_t lsn,
                                    uint32_t size,
                                    bool directory,
                                    const uint8_t *identifier,
                                    size_t identifierSize)
        {
            const size_t recordSize = directoryRecordSize(identifierSize);
            std::memset(destination, 0, recordSize);
            destination[0] = static_cast<uint8_t>(recordSize);
            writeBoth32(destination + 2u, lsn);
            writeBoth32(destination + 10u, size);
            destination[25] = directory ? 2u : 0u;
            writeBoth16(destination + 28u, 1u);
            destination[32] = static_cast<uint8_t>(identifierSize);
            std::memcpy(destination + 33u, identifier, identifierSize);
            return recordSize;
        }
    }

    class IopCdvd::Impl
    {
    public:
        struct Callback
        {
            uint32_t address = 0u;
            uint32_t gp = 0u;
        };

        struct IsoNode
        {
            std::filesystem::path hostPath;
            std::string identifier;
            size_t parent = 0u;
            bool directory = false;
            uint32_t lsn = 0u;
            uint32_t size = 0u;
            uint32_t sectors = 0u;
            uint64_t handle = 0u;
            std::vector<size_t> children;
        };

        Impl(IopHost &hostRef, IopMemory &memoryRef, IopKernel &kernelRef, IopCdvd *ownerRef)
            : host(hostRef), memory(memoryRef), kernel(kernelRef), owner(ownerRef)
        {
        }

        ~Impl()
        {
            memory.detachCdvdDevice(owner);
            closeFiles();
        }

        void reset()
        {
            closeFiles();
            callback = {};
            initialized = false;
            mediaValidated = false;
            validatedCdRoot.clear();
            mediaMode = 0u;
            currentLsn = 0u;
            lastError = kCdvdErrorNone;
            streamFlag = 0u;
            lastReadTimeout = 0u;
            interruptEventFlagId = 0;
            sharedWorkspace = 0u;
            sharedControl = 0u;
            readEventFlagId = 0;
            ncmdEventFlagId = 0;
            ncmdFunction = 0u;
            virtualIsoBuilt = false;
            virtualIsoValid = false;
            completionCallback.reset();
            chunkCompletionCallback.reset();
            nodes.clear();
            metadataSectors.clear();
            imageHandle = 0u;
        }

        uint8_t readRegister8(uint32_t address)
        {
            if (address != 0x1F402005u && address != 0x1F40200Fu)
                throw research::UnimplementedService("CDVD L1: unsupported byte register");
            if (!initialized)
                throw research::UnimplementedService("CDVD L1: register read before supported driver initialization");
            validateVirtualDvd();
            if (address == 0x1F40200Fu)
                return static_cast<uint8_t>(kCdvdTypePs2Dvd);
            if (address != 0x1F402005u)
                throw research::UnimplementedService("CDVD L1: unsupported byte register");
            if (sharedControl == 0u || !memory.ownsRamRange(sharedControl, 256u))
                throw research::UnimplementedService("CDVD L1: shared control unavailable after memory reset");
            // SC(-3) and the original Ready handler observe the same driver word.
            // Only the proven idle state is supported here. Active NCMD timing
            // requires the original command/interrupt continuation contract.
            if (memory.read32(sharedControl + 0x10u) != 0u)
                throw research::UnimplementedService("CDVD L1: active NCMD register state is not modeled");
            return 0x40u;
        }

        bool dispatchImport(uint16_t ordinal, IopCpuState &cpu)
        {
            const uint32_t a0 = cpu.gpr[4];
            const uint32_t a1 = cpu.gpr[5];
            const uint32_t a2 = cpu.gpr[6];

            switch (ordinal)
            {
            case 4: // sceCdInit
                initialized = a0 != kCdvdInitExit;
                if (initialized)
                {
                    ensureSharedState();
                    callback = {};
                    completionCallback.reset();
                    chunkCompletionCallback.reset();
                }
                lastError = kCdvdErrorNone;
                cpu.gpr[2] = 1u;
                return true;

            case 5: // sceCdStandby
            {
                // The virtual DVD has no spindle latency. Accept only an
                // initialized, readable, idle medium and complete real device
                // state before the original NCMD handler enters Sync(4).
                (void)readRegister8(0x1F402005u);
                if (memory.read32(sharedControl + 4u) == 0u || completionCallback)
                    throw research::UnimplementedService("CDVDMAN Standby: pending command or callback");
                const int flag = ensureInterruptEventFlag();
                if (flag <= 0)
                    throw research::UnimplementedService("CDVDMAN Standby: interrupt event unavailable");
                IopCpuState event{};
                event.gpr[4] = static_cast<uint32_t>(flag);
                event.gpr[5] = ~1u;
                (void)kernel.dispatchEventImport(8u, event);
                if (event.gpr[2] != 0u)
                    throw research::UnimplementedService("CDVDMAN Standby: interrupt event owner lost");
                memory.write8(sharedControl, 2u); // Original DVD NCMD opcode.
                memory.write8(sharedControl + 1u, 0u);
                memory.write32(sharedControl + 4u, 0u);
                lastError = kCdvdErrorNone;
                // No sector transfer is required by this zero-parameter command.
                memory.write32(sharedControl + 4u, 1u);
                signalCommandComplete();
                if (callback.address != 0u)
                    completionCallback = CompletionCallback{callback.address, callback.gp, kCdvdCallbackStandby};
                cpu.gpr[2] = 1u;
                return true;
            }

            case 6: // sceCdRead
                if (readSectors(a0, a1, a2))
                {
                    signalCommandComplete();
                    if (callback.address != 0u)
                    {
                        completionCallback = CompletionCallback{
                            callback.address,
                            callback.gp,
                            kCdvdCallbackRead,
                        };
                    }
                    cpu.gpr[2] = 1u;
                }
                else
                    cpu.gpr[2] = 0u;
                return true;

            case 7: // sceCdSeek
                currentLsn = a0;
                lastError = kCdvdErrorNone;
                signalCommandComplete();
                if (callback.address != 0u)
                {
                    completionCallback = CompletionCallback{
                        callback.address,
                        callback.gp,
                        kCdvdCallbackSeek,
                    };
                }
                cpu.gpr[2] = 1u;
                return true;

            case 24: // sceCdReadClock, SDK export24 / SCMD08 eight-byte result.
            {
                if (!memory.ownsRamRange(a0, 8u))
                    throw research::UnimplementedService("CDVD RTC: destination outside owned IOP RAM");
                const auto rtc = readVirtualRtc();
                if (!memory.writeRam(a0, rtc.data(), rtc.size()))
                    throw research::UnimplementedService("CDVD RTC: eight-byte result copy failed");
                cpu.gpr[2] = 1u;
                return true;
            }

            case 8: // sceCdGetError
                cpu.gpr[2] = lastError;
                return true;

            case 10: // sceCdSearchFile
                cpu.gpr[2] = searchFile(a0, a1) ? 1u : 0u;
                return true;

            case 84: // Original 300-byte Search597 request uses LayerSearchFile.
                if (a2 != 0u)
                    throw research::UnimplementedService("CDVDMAN84: only the evidenced layer0 native disc profile is supported");
                if (!host.hostPath(HostPathKind::CdImage).empty())
                    throw research::UnimplementedService("CDVDMAN84: physical image search requires its own ISO metadata provider");
                if (a1 == 0u || memory.read8(a1) != '\\')
                {
                    cpu.gpr[2] = 0u; // Original search requires a root-relative backslash path.
                    return true;
                }
                cpu.gpr[2] = searchFile(a0, a1) ? 1u : 0u;
                return true;

            case 11: // sceCdSync
                if (a0 == 32u)
                {
                    if (!initialized || sharedControl == 0u)
                        throw research::UnimplementedService("CDVDMAN Sync(32): device state unavailable");
                    const int flag = ensureInterruptEventFlag();
                    IopCpuState event{};
                    event.gpr[4] = static_cast<uint32_t>(flag);
                    event.gpr[5] = 0x21u;
                    event.gpr[6] = 1u; // Original OR, without CLEAR.
                    (void)kernel.dispatchEventImport(11u, event);
                    if (flag <= 0 || event.gpr[2] != 0u)
                        throw research::UnimplementedService("CDVDMAN Sync(32): IRQ wait requires guest continuation");
                    // The successful OR poll is exactly the already-satisfied
                    // original WaitEventFlag: no CLEAR and no output pointer.
                    // No guest/IRQ execution occurs between these host calls.
                    // A missing event remains fatal above; do not fabricate a
                    // resumable kernel CPU for the local argument snapshot.
                    event.gpr[5] = 0x20u;
                    event.gpr[6] = 0u;
                    (void)kernel.dispatchEventImport(11u, event);
                    if (event.gpr[2] != 0u &&
                        (lastError == 0u || !kernel.setInternalEventFlag(flag, 0x20u)))
                        throw research::UnimplementedService("CDVDMAN Sync(32): chunk completion still pending");
                    cpu.gpr[2] = 0u;
                    return true;
                }
                if (a0 == 1u)
                {
                    if (!initialized || sharedControl == 0u || !memory.ownsRamRange(sharedControl, 256u))
                        throw research::UnimplementedService("CDVDMAN Sync(1): command state unavailable");
                    cpu.gpr[2] = memory.read32(sharedControl + 4u) == 0u ||
                        memory.read32(sharedControl + 0x10u) != 0u ? 1u : 0u;
                    return true;
                }
                if (a0 != 0u && a0 != 3u && a0 != 4u && a0 != 5u && research::strictUnimplemented)
                    throw research::UnimplementedService("CDVDMAN Sync: unsupported mode=" + std::to_string(a0));
                if (a0 == 0u || a0 == 3u || a0 == 4u || a0 == 5u)
                {
                    if (!initialized || sharedControl == 0u || !memory.ownsRamRange(sharedControl, 256u))
                        throw research::UnimplementedService("CDVDMAN Sync(4): command state unavailable");
                    if (memory.read32(sharedControl + 4u) == 0u ||
                        (a0 != 5u && memory.read32(sharedControl + 0x10u) != 0u))
                        throw research::UnimplementedService("CDVDMAN Sync: pending command requires guest event wait");
                }
                cpu.gpr[2] = 0u;
                return true;

            case 12: // sceCdGetDiskType
                cpu.gpr[2] = kCdvdTypePs2Dvd;
                return true;

            case 13: // sceCdDiskReady
                cpu.gpr[2] = kCdvdReadyComplete;
                return true;

            case 28: // sceCdStatus
                cpu.gpr[2] = kCdvdStatusPause;
                return true;

            case 37: // sceCdCallback
            {
                const uint32_t previous = callback.address;
                callback = {a0, cpu.gpr[28]};
                cpu.gpr[2] = previous;
                return true;
            }

            case 47: // Original export returns the shared IOP read workspace.
                ensureSharedState();
                cpu.gpr[2] = sharedWorkspace;
                return true;

            case 50: // sceCdSC
            {
                const int32_t code = static_cast<int32_t>(a0);
                switch (code)
                {
                case -4:
                    // Pinned CDVDMAN 0x4fa8 reads the zero-initialized
                    // word at 0xdbf4; this module has no setter. It
                    // neither reads nor writes the supplied pointer.
                    cpu.gpr[2] = 0u;
                    return true;
                case -25:
                    ensureSharedState();
                    cpu.gpr[2] = static_cast<uint32_t>(readEventFlagId);
                    return true;
                case -14:
                    if (!memory.ownsRamRange(a1, sizeof(uint32_t)))
                        return false;
                    ensureSharedState();
                    memory.write32(a1, sharedControl);
                    cpu.gpr[2] = 0xFFu;
                    return true;
                case -22:
                    // Original 0x44a0 reports whether DVD layer information
                    // is available. Our generated native ISO has one layer;
                    // validate that actual mounted medium before success.
                    (void)readRegister8(0x1F40200Fu);
                    cpu.gpr[2] = 1u;
                    return true;
                case -23:
                    // The same native single-layer profile has an identity
                    // LSN map. Physical-image/layer-offset models stay strict.
                    if (!memory.ownsRamRange(a1, sizeof(uint32_t)))
                        throw research::UnimplementedService("CDVDMAN SC(-23): invalid LSN word");
                    (void)readRegister8(0x1F40200Fu);
                    cpu.gpr[2] = memory.read32(a1);
                    return true;
                case -18:
                    lastReadTimeout = a1 != 0u ? memory.read32(a1) : 0u;
                    cpu.gpr[2] = 0u;
                    return true;
                case -17:
                    cpu.gpr[2] = kCdvdStreamTimeout;
                    return true;
                case -15:
                    cpu.gpr[2] = kCdvdSyncTimeout;
                    return true;
                case -12:
                {
                    // Original SC(-12) tests TYPE against the current Mmode.
                    const uint32_t type = readRegister8(0x1F40200Fu);
                    const uint32_t requiredMode = type == kCdvdTypePs2Dvd ? 2u :
                        ((type >= 0x10u && type <= 0x13u) || type == 0xFDu) ? 1u : 0u;
                    cpu.gpr[2] = requiredMode != 0u &&
                        (mediaMode == requiredMode || mediaMode == 0xFFu) ? 1u : 0u;
                    return true;
                }
                case -10:
                {
                    if ((a1 & 3u) != 0u || !memory.ownsRamRange(a1, sizeof(uint32_t)))
                        throw research::UnimplementedService("CDVDMAN SC(-10): invalid NCMD function word");
                    if (!initialized)
                        throw research::UnimplementedService("CDVDMAN SC(-10): driver not initialized");
                    ensureSharedState();
                    const uint32_t function = memory.read32(a1);
                    if (function != 0u)
                    {
                        IopCpuState event{};
                        event.gpr[4] = static_cast<uint32_t>(ncmdEventFlagId);
                        event.gpr[5] = 1u;
                        // Poll AND|CLEAR acquires an already-available NCMD
                        // event atomically, with the exact original Wait result.
                        // Missing bits do not clear or enqueue anything and
                        // still require a real worker continuation.
                        event.gpr[6] = 0x10u;
                        (void)kernel.dispatchEventImport(11u, event);
                        if (event.gpr[2] != 0u)
                            throw research::UnimplementedService("CDVDMAN SC(-10): contended NCMD requires guest wait continuation");
                    }
                    else if (!kernel.setInternalEventFlag(ncmdEventFlagId, 1u))
                        throw research::UnimplementedService("CDVDMAN SC(-10): NCMD event owner lost");
                    ncmdFunction = function;
                    cpu.gpr[2] = ncmdFunction;
                    return true;
                }
                case -11:
                    cpu.gpr[2] = static_cast<uint32_t>(ensureInterruptEventFlag());
                    return true;
                case -9:
                    cpu.gpr[2] = kCdvdmanVersion;
                    return true;
                case -3:
                    ensureSharedState();
                    cpu.gpr[2] = memory.read32(sharedControl + 0x10u);
                    return true;
                case -2:
                    lastError = a1 != 0u ? memory.read8(a1) : kCdvdErrorNone;
                    cpu.gpr[2] = lastError;
                    return true;
                case -1:
                case 0:
                case 1:
                case 2:
                    if (a1 != 0u)
                        memory.write32(a1, lastError & 0xFFu);
                    if (code != -1)
                        streamFlag = static_cast<uint32_t>(code);
                    cpu.gpr[2] = streamFlag;
                    return true;
                default:
                    if (research::strictUnimplemented)
                        throw research::UnimplementedService("CDVDMAN SC: unsupported control=" + std::to_string(code));
                    // Preserve the existing permissive policy outside strict mode.
                    cpu.gpr[2] = 0u;
                    return true;
                }
            }

            case 63: // Original DVD raw-sector read export.
            {
                uint32_t extra[2]{};
                if (!memory.readRam(cpu.gpr[29] + 16u, extra, sizeof(extra)) ||
                    cpu.gpr[29] > 0xFFFFFFFFu - 24u)
                    throw research::UnimplementedService("CDVDMAN63: invalid extra argument frame");
                const bool chunk = extra[0] == 1u && extra[1] != 0u && a1 == 1u &&
                    (extra[1] & 3u) == 0u && memory.ownsRamRange(extra[1], 40u);
                if (!chunk && (extra[0] != 0u || extra[1] != 0u))
                    throw research::UnimplementedService("CDVDMAN63: unsupported sectors/chunk/callback=" +
                        std::to_string(a1) + "/" + std::to_string(extra[0]) + "/" + std::to_string(extra[1]));
                uint8_t mode[3]{};
                if (ncmdFunction != 1u || a1 == 0u || !memory.readRam(cpu.gpr[7], mode, sizeof(mode)) ||
                    mode[0] != 0u || mode[1] != 1u || mode[2] != 0u ||
                    (mediaMode != 2u && mediaMode != 0xFFu) ||
                    static_cast<uint64_t>(a0) + a1 + 0x30000u > 0x1000000ull)
                    throw research::UnimplementedService("CDVDMAN63: unsupported native DVD/NCMD1 read form");
                (void)readRegister8(0x1F402005u);
                const uint64_t bytes = static_cast<uint64_t>(a1) * 2064u;
                if (bytes > IopMemory::RamSize || !memory.ownsRamRange(a2, static_cast<size_t>(bytes)) ||
                    memory.read32(sharedControl + 4u) == 0u || completionCallback || chunkCompletionCallback)
                    throw research::UnimplementedService("CDVDMAN63: invalid buffer or pending command");
                const int flag = ensureInterruptEventFlag();
                IopCpuState event{};
                event.gpr[4] = static_cast<uint32_t>(flag);
                event.gpr[5] = ~1u;
                (void)kernel.dispatchEventImport(8u, event);
                if (flag <= 0 || event.gpr[2] != 0u)
                    throw research::UnimplementedService("CDVDMAN63: interrupt event unavailable");
                memory.write8(sharedControl, 8u);
                memory.write32(sharedControl + 4u, 0u);
                const bool completed = readSectors(a0, a1, a2, 2064u);
                memory.write8(sharedControl + 1u, static_cast<uint8_t>(lastError));
                memory.write32(sharedControl + 4u, 1u);
                signalCommandComplete();
                if (completed && chunk)
                    chunkCompletionCallback = CompletionCallback{extra[1], cpu.gpr[28], 0u, true};
                if (completed && callback.address != 0u)
                    completionCallback = CompletionCallback{callback.address, callback.gp, kCdvdCallbackRead};
                cpu.gpr[2] = completed ? 1u : 0u;
                return true;
            }

            case 114: // Original801c: read2 wrapper with internal extra args0.
            {
                uint8_t mode[3]{};
                const uint64_t bytes = static_cast<uint64_t>(a1) * kSectorSize;
                const uint32_t destination = IopMemory::physicalAddress(a2);
                const auto allocation = memory.allocationContaining(destination);
                if (ncmdFunction != 13u || a1 == 0u || a1 > 0xFFFFFFFFu - a0 ||
                    !memory.ownsRamRange(cpu.gpr[7], sizeof(mode)) ||
                    !memory.readRam(cpu.gpr[7], mode, sizeof(mode)) ||
                    mode[0] != 0u || mode[1] != 1u || mode[2] != 0u ||
                    (mediaMode != 2u && mediaMode != 0xFFu) ||
                    !allocation || bytes > IopMemory::RamSize ||
                    static_cast<uint64_t>(destination) + bytes >
                        static_cast<uint64_t>(allocation->address) + allocation->size ||
                    !memory.ownsRamRange(a2, static_cast<size_t>(bytes)))
                    throw research::UnimplementedService("CDVDMAN114: unsupported NCMD13 mode or held IOP destination");
                // Validate the same native DVD/LSN owner used by Search84.
                // This does not route through ordinary6 or acquire its wrapper event.
                (void)readRegister8(0x1F402005u);
                if (memory.read32(sharedControl + 4u) == 0u || completionCallback)
                    throw research::UnimplementedService("CDVDMAN114: pending command or Read1 callback");
                const int flag = ensureInterruptEventFlag();
                IopCpuState event{};
                event.gpr[4] = static_cast<uint32_t>(flag);
                event.gpr[5] = ~1u;
                (void)kernel.dispatchEventImport(8u, event);
                if (flag <= 0 || event.gpr[2] != 0u)
                    throw research::UnimplementedService("CDVDMAN114: interrupt event owner unavailable");
                memory.write8(sharedControl, 8u); // Actual DVD NCMD opcode.
                memory.write8(sharedControl + 1u, 0u);
                memory.write32(sharedControl + 4u, 0u);
                memory.write32(sharedControl + 0x10u, 1u);
                currentLsn = a0;
                // Stage real2048-byte payloads and commit the held range once.
                // An I/O failure stops strictly; its recovery ABI is not inferred.
                if (!readSectors(a0, a1, a2))
                    throw research::UnimplementedService("CDVDMAN114: native sector read failed before completion");
                memory.write8(sharedControl + 1u, static_cast<uint8_t>(lastError));
                memory.write32(sharedControl + 0x10u, 0u);
                memory.write32(sharedControl + 4u, 1u);
                signalCommandComplete();
                // Original4210..424c maps internal DVD reason14 to user Read1.
                // The existing emulator queue preserves the registered function/GP.
                if (callback.address != 0u)
                    completionCallback = CompletionCallback{callback.address, callback.gp, kCdvdCallbackRead};
                cpu.gpr[2] = 1u;
                return true;
            }

            case 75: // sceCdMmode
                mediaMode = a0;
                cpu.gpr[2] = 1u;
                return true;

            default:
                return false;
            }
        }

        std::optional<CompletionCallback> takeCompletionCallback() noexcept
        {
            if (chunkCompletionCallback)
            {
                const auto result = chunkCompletionCallback;
                chunkCompletionCallback.reset();
                return result;
            }
            std::optional<CompletionCallback> result = completionCallback;
            completionCallback.reset();
            return result;
        }

    private:
        void validateVirtualDvd()
        {
            if (!host.hostPath(HostPathKind::CdImage).empty())
                throw research::UnimplementedService("CDVD L1: raw-image media type model is not verified");
            const std::string root = host.hostPath(HostPathKind::CdRoot);
            if (mediaValidated)
            {
                if (root != validatedCdRoot)
                    throw research::UnimplementedService("CDVD L1: media mount changed without device reset");
                return;
            }
            if (!buildVirtualIso())
                throw research::UnimplementedService("CDVD L1: no supported virtual DVD medium");
            // CdRoot is the configured virtual PS2-DVD backend. Establish that
            // its namespace contains genuinely readable media bytes, using the
            // same host interface as sector reads, before publishing idle state.
            for (const IsoNode &node : nodes)
            {
                if (node.directory || node.size == 0u)
                    continue;
                const uint64_t handle = host.openHostFile(node.hostPath.string());
                if (handle == 0u)
                    continue;
                uint8_t byte = 0u;
                size_t count = 0u;
                const bool readable = host.readHostFile(handle, 0u, &byte, 1u, count) && count == 1u;
                host.closeHostFile(handle);
                if (readable)
                {
                    validatedCdRoot = root;
                    mediaValidated = true;
                    return;
                }
            }
            throw research::UnimplementedService("CDVD L1: configured virtual DVD has no readable bytes");
        }

        void ensureSharedState()
        {
            if (sharedWorkspace != 0u)
                return;
            // Preserve the original BSS interval [0x10b40, 0x1afd0)
            // and separate 256-byte control block. Later sector protocols
            // still require their own bounds and completion validation.
            const uint32_t workspace = memory.allocate(0xA490u, 64u);
            const uint32_t control = memory.allocate(256u, 16u);
            if (workspace == 0u || control == 0u)
                throw research::UnimplementedService("CDVDMAN: shared IOP RAM allocation failed");
            memory.zeroRam(workspace, 0xA490u);
            memory.zeroRam(control, 256u);
            // Original CDVDMAN init+b0..128 on zero-filled BSS.
            memory.write32(control + 4u, 1u);
            memory.write8(control + 0x58u, 1u);
            memory.write8(control + 0x8Du, 0xFFu);
            // Separate from SC(-11): init+154 creates bits0, then+1dc sets1.
            const int flag = kernel.createInternalEventFlag(kEventFlagMulti, 0u, 0u);
            if (flag <= 0 || !kernel.setInternalEventFlag(flag, 1u))
                throw research::UnimplementedService("CDVDMAN: read event initialization failed");
            // Original init creates a separate NCMD serialization event,
            // then publishes bit1. It is neither the IRQ nor read event.
            const int ncmdFlag = kernel.createInternalEventFlag(kEventFlagMulti, 0u, 0u);
            if (ncmdFlag <= 0 || !kernel.setInternalEventFlag(ncmdFlag, 1u))
                throw research::UnimplementedService("CDVDMAN: NCMD event initialization failed");
            ncmdEventFlagId = ncmdFlag;
            sharedWorkspace = workspace;
            sharedControl = control;
            readEventFlagId = flag;
        }

        int ensureInterruptEventFlag()
        {
            if (interruptEventFlagId == 0)
            {
                interruptEventFlagId = kernel.createInternalEventFlag(
                    kEventFlagMulti, 0u, kCdvdInterruptReadyBits);
            }
            return interruptEventFlagId;
        }

        void signalCommandComplete()
        {
            if (interruptEventFlagId != 0)
                (void)kernel.setInternalEventFlag(interruptEventFlagId, kCdvdInterruptReadyBits);
        }

        void closeFiles()
        {
            if (imageHandle != 0u)
                host.closeHostFile(imageHandle);
            imageHandle = 0u;
            for (IsoNode &node : nodes)
            {
                if (node.handle != 0u)
                    host.closeHostFile(node.handle);
                node.handle = 0u;
            }
        }

        bool addDirectory(size_t parent, const std::filesystem::path &path)
        {
            std::error_code error;
            std::vector<std::filesystem::directory_entry> entries;
            for (
                std::filesystem::directory_iterator iterator(path, std::filesystem::directory_options::skip_permission_denied, error),
                end;
                !error && iterator != end;
                iterator.increment(error))
            {
                const std::filesystem::directory_entry &entry = *iterator;
                if (entry.is_symlink(error))
                {
                    error.clear();
                    continue;
                }
                error.clear();
                if (entry.is_directory(error) || entry.is_regular_file(error))
                    entries.push_back(entry);
                error.clear();
            }

            std::sort(entries.begin(), entries.end(),
                      [](const auto &lhs, const auto &rhs)
                      {
                          return isoName(lhs.path(), lhs.is_directory()) < isoName(rhs.path(), rhs.is_directory());
                      });

            for (const auto &entry : entries)
            {
                error.clear();
                const bool directory = entry.is_directory(error);
                if (error)
                    continue;
                IsoNode node;
                node.hostPath = entry.path();
                node.identifier = isoName(entry.path(), directory);
                node.parent = parent;
                node.directory = directory;
                if (!directory)
                {
                    const uint64_t fileSize = entry.file_size(error);
                    if (error)
                        continue;
                    node.size = static_cast<uint32_t>(std::min<uint64_t>(fileSize, std::numeric_limits<uint32_t>::max()));
                }
                const size_t index = nodes.size();
                nodes.push_back(std::move(node));
                nodes[parent].children.push_back(index);
                if (directory && !addDirectory(index, entry.path()))
                    return false;
            }
            return true;
        }

        bool buildVirtualIso()
        {
            if (virtualIsoBuilt)
                return virtualIsoValid;
            virtualIsoBuilt = true;

            const std::string rootValue = host.hostPath(HostPathKind::CdRoot);
            if (rootValue.empty())
                return false;
            const std::filesystem::path rootPath(rootValue);
            std::error_code error;
            if (!std::filesystem::is_directory(rootPath, error) || error)
                return false;

            nodes.clear();
            IsoNode root;
            root.hostPath = rootPath;
            root.identifier.clear();
            root.parent = 0u;
            root.directory = true;
            nodes.push_back(std::move(root));
            if (!addDirectory(0u, rootPath))
                return false;

            for (IsoNode &node : nodes)
            {
                if (!node.directory)
                    continue;
                std::vector<size_t> identifierSizes = {1u, 1u};
                identifierSizes.reserve(node.children.size() + 2u);
                for (const size_t child : node.children)
                    identifierSizes.push_back(nodes[child].identifier.size());
                node.size = directoryBytesFor(identifierSizes);
                node.sectors = node.size / kSectorSize;
            }

            uint32_t cursor = kFirstDirectoryLsn;
            for (IsoNode &node : nodes)
            {
                if (!node.directory)
                    continue;
                node.lsn = cursor;
                cursor += node.sectors;
            }
            for (IsoNode &node : nodes)
            {
                if (node.directory)
                    continue;
                node.lsn = cursor;
                node.sectors = alignSectors(node.size);
                cursor += node.sectors;
            }
            volumeSectors = std::max<uint32_t>(cursor, 32u);

            std::array<uint8_t, kSectorSize> primary{};
            primary[0] = 1u;
            std::memcpy(primary.data() + 1u, "CD001", 5u);
            primary[6] = 1u;
            std::memset(primary.data() + 8u, ' ', 32u);
            std::memcpy(primary.data() + 8u, "PS2XRECOMP", 10u);
            std::memset(primary.data() + 40u, ' ', 32u);
            std::memcpy(primary.data() + 40u, "PS2X VIRTUAL DISC", 17u);
            writeBoth32(primary.data() + 80u, volumeSectors);
            writeBoth16(primary.data() + 120u, 1u);
            writeBoth16(primary.data() + 124u, 1u);
            writeBoth16(primary.data() + 128u, static_cast<uint16_t>(kSectorSize));
            const uint8_t rootIdentifier = 0u;
            (void)writeDirectoryRecord(primary.data() + 156u, nodes[0].lsn, nodes[0].size, true, &rootIdentifier, 1u);
            primary[881] = 1u;
            metadataSectors[kPrimaryVolumeDescriptorLsn] = primary;

            std::array<uint8_t, kSectorSize> terminator{};
            terminator[0] = 255u;
            std::memcpy(terminator.data() + 1u, "CD001", 5u);
            terminator[6] = 1u;
            metadataSectors[kVolumeDescriptorTerminatorLsn] = terminator;

            for (size_t nodeIndex = 0u; nodeIndex < nodes.size(); ++nodeIndex)
            {
                const IsoNode &node = nodes[nodeIndex];
                if (!node.directory)
                    continue;
                std::vector<uint8_t> bytes(node.size, 0u);
                size_t offset = 0u;
                const auto appendRecord = [&](const IsoNode &entry, const uint8_t *identifier, size_t identifierSize)
                {
                    const size_t recordSize = directoryRecordSize(identifierSize);
                    const size_t sectorOffset = offset % kSectorSize;
                    if (sectorOffset + recordSize > kSectorSize)
                        offset += kSectorSize - sectorOffset;
                    offset += writeDirectoryRecord(bytes.data() + offset,
                                                   entry.lsn,
                                                   entry.size,
                                                   entry.directory,
                                                   identifier,
                                                   identifierSize);
                };
                const uint8_t selfIdentifier = 0u;
                const uint8_t parentIdentifier = 1u;
                appendRecord(node, &selfIdentifier, 1u);
                appendRecord(nodes[node.parent], &parentIdentifier, 1u);
                for (const size_t childIndex : node.children)
                {
                    const IsoNode &child = nodes[childIndex];
                    appendRecord(child, reinterpret_cast<const uint8_t *>(child.identifier.data()), child.identifier.size());
                }
                for (uint32_t sector = 0u; sector < node.sectors; ++sector)
                {
                    std::array<uint8_t, kSectorSize> contents{};
                    std::memcpy(contents.data(), bytes.data() + sector * kSectorSize, kSectorSize);
                    metadataSectors[node.lsn + sector] = contents;
                }
            }

            virtualIsoValid = true;
            return true;
        }

        IsoNode *findVirtualIsoNode(std::string_view guestPath)
        {
            if (!buildVirtualIso())
                return nullptr;

            const ParsedPs2Path parsed = parsePs2Path(guestPath);
            if (!parsed || parsed.device != Ps2PathDevice::Cdrom)
                return nullptr;

            size_t current = 0u;
            size_t begin = 0u;
            while (begin <= parsed.path.size())
            {
                const size_t end = parsed.path.find('/', begin);
                const size_t length = (end == std::string::npos) ? parsed.path.size() - begin : end - begin;
                const std::string_view component(parsed.path.data() + begin, length);
                begin = (end == std::string::npos) ? parsed.path.size() + 1u : end + 1u;

                if (component.empty() || component == ".")
                    continue;
                if (component == "..")
                    return nullptr;

                const std::string wanted = normalizedIsoComponent(component);
                const auto child = std::find_if(nodes[current].children.begin(), nodes[current].children.end(),
                                                [&](size_t childIndex)
                                                {
                                                    return normalizedIsoComponent(nodes[childIndex].identifier) == wanted;
                                                });
                if (child == nodes[current].children.end())
                    return nullptr;
                current = *child;
            }
            return &nodes[current];
        }

        bool searchFile(uint32_t resultAddress, uint32_t nameAddress)
        {
            if (resultAddress == 0u || nameAddress == 0u)
                return false;

            const std::string guestPath = memory.readString(nameAddress, 1024u);
            IsoNode *node = findVirtualIsoNode(guestPath);
            if (!node)
                return false;

            // Original10 tail-calls84(layer0); both copy36 bytes from the
            // directory cache: lsn, size, name[16], date[8], ISO flags word.
            if (!memory.ownsRamRange(resultAddress, 36u))
                throw research::UnimplementedService("CDVDMAN Search: result is not an owned36-byte IOP range");
            std::array<uint8_t, 36u> result{};
            writeLe32(result.data(), node->lsn);
            writeLe32(result.data() + 4u, node->size);
            // Preserve the actual generated ISO identifier, including ;1.
            std::memcpy(result.data() + 8u, node->identifier.data(), std::min<size_t>(16u, node->identifier.size()));
            // writeDirectoryRecord emits zero ISO timestamp bytes. The original
            // cache reverses second..month and adds1900 to the ISO year byte;
            // this is coherent native-ISO metadata, not an original-disc date.
            writeLe16(result.data() + 30u, 1900u);
            writeLe32(result.data() + 32u, node->directory ? 2u : 0u);
            return memory.writeRam(resultAddress, result.data(), result.size());
        }

        IsoNode *fileForSector(uint32_t lsn)
        {
            for (IsoNode &node : nodes)
            {
                if (!node.directory && lsn >= node.lsn && lsn < node.lsn + node.sectors)
                    return &node;
            }
            return nullptr;
        }

        bool readVirtualSector(uint32_t lsn, uint8_t *destination)
        {
            const auto metadata = metadataSectors.find(lsn);
            if (metadata != metadataSectors.end())
            {
                std::memcpy(destination, metadata->second.data(), kSectorSize);
                return true;
            }

            IsoNode *node = fileForSector(lsn);
            if (!node)
            {
                std::memset(destination, 0, kSectorSize);
                return lsn < volumeSectors;
            }
            if (node->handle == 0u)
                node->handle = host.openHostFile(node->hostPath.string());
            if (node->handle == 0u)
                return false;

            std::memset(destination, 0, kSectorSize);
            const uint64_t offset = static_cast<uint64_t>(lsn - node->lsn) * kSectorSize;
            const size_t wanted = static_cast<size_t>(std::min<uint64_t>(kSectorSize, static_cast<uint64_t>(node->size) - offset));
            size_t bytesRead = 0u;
            return host.readHostFile(node->handle, offset, destination, wanted, bytesRead) && bytesRead == wanted;
        }

        bool readSectors(uint32_t lsn, uint32_t sectors, uint32_t destination, uint32_t outputSectorBytes = kSectorSize)
        {
            if (sectors == 0u)
            {
                lastError = kCdvdErrorNone;
                return true;
            }
            if (outputSectorBytes != kSectorSize && outputSectorBytes != 2064u)
                throw research::UnimplementedService("CDVD read: unsupported output sector layout");
            const uint64_t byteCount64 = static_cast<uint64_t>(sectors) * kSectorSize;
            const uint64_t outputBytes = static_cast<uint64_t>(sectors) * outputSectorBytes;
            if (outputBytes > IopMemory::RamSize || !memory.ownsRamRange(destination, static_cast<size_t>(outputBytes)))
            {
                lastError = kCdvdErrorRead;
                return false;
            }
            const size_t byteCount = static_cast<size_t>(byteCount64);
            std::vector<uint8_t> bytes(byteCount, 0u);

            bool read = false;
            const std::string imagePath = host.hostPath(HostPathKind::CdImage);
            if (!imagePath.empty())
            {
                if (imageHandle == 0u)
                    imageHandle = host.openHostFile(imagePath);
                if (imageHandle != 0u)
                {
                    size_t bytesRead = 0u;
                    read = host.readHostFile(imageHandle,
                                             static_cast<uint64_t>(lsn) * kSectorSize,
                                             bytes.data(),
                                             byteCount,
                                             bytesRead) &&
                           bytesRead == byteCount;
                }
            }

            if (!read && buildVirtualIso())
            {
                read = true;
                for (uint32_t sector = 0u; sector < sectors; ++sector)
                {
                    if (!readVirtualSector(lsn + sector, bytes.data() + static_cast<size_t>(sector) * kSectorSize))
                    {
                        read = false;
                        break;
                    }
                }
            }

            if (read && outputSectorBytes == 2064u)
            {
                // Plain native single-layer DVD envelope. Physical integrity
                // and protection fields are outside this bounded media profile.
                std::vector<uint8_t> raw(static_cast<size_t>(outputBytes), 0u);
                for (uint32_t sector = 0u; sector < sectors; ++sector)
                {
                    uint8_t *record = raw.data() + static_cast<size_t>(sector) * 2064u;
                    const uint32_t id = lsn + sector + 0x30000u;
                    record[0] = 0x20u;
                    record[1] = static_cast<uint8_t>(id >> 16u);
                    record[2] = static_cast<uint8_t>(id >> 8u);
                    record[3] = static_cast<uint8_t>(id);
                    std::memcpy(record + 12u, bytes.data() + static_cast<size_t>(sector) * kSectorSize, kSectorSize);
                }
                bytes = std::move(raw);
            }
            if (!read || !memory.writeRam(destination, bytes.data(), bytes.size()))
            {
                lastError = kCdvdErrorRead;
                return false;
            }
            lastError = kCdvdErrorNone;
            return true;
        }

        IopHost &host;
        IopMemory &memory;
        IopKernel &kernel;
        IopCdvd *owner;
        bool mediaValidated = false;
        std::string validatedCdRoot;
        Callback callback;
        std::optional<CompletionCallback> completionCallback;
        std::optional<CompletionCallback> chunkCompletionCallback;
        bool initialized = false;
        uint32_t mediaMode = 0u;
        uint32_t currentLsn = 0u;
        uint32_t lastError = kCdvdErrorNone;
        uint32_t streamFlag = 0u;
        uint32_t lastReadTimeout = 0u;
        int interruptEventFlagId = 0;
        uint32_t sharedWorkspace = 0u;
        uint32_t sharedControl = 0u;
        int readEventFlagId = 0;
        int ncmdEventFlagId = 0;
        uint32_t ncmdFunction = 0u;
        uint64_t imageHandle = 0u;
        bool virtualIsoBuilt = false;
        bool virtualIsoValid = false;
        uint32_t volumeSectors = 0u;
        std::vector<IsoNode> nodes;
        std::unordered_map<uint32_t, std::array<uint8_t, kSectorSize>> metadataSectors;
    };

    IopCdvd::IopCdvd(IopHost &host, IopMemory &memory, IopKernel &kernel)
        : m_impl(std::make_unique<Impl>(host, memory, kernel, this))
    {
        if (!memory.attachCdvdDevice(this))
            throw research::UnimplementedService("CDVD L1: memory already owns another device binding");
    }

    IopCdvd::~IopCdvd() = default;

    void IopCdvd::reset() noexcept
    {
        m_impl->reset();
    }

    uint8_t IopCdvd::readRegister8(uint32_t address)
    {
        return m_impl->readRegister8(address);
    }

    bool IopCdvd::dispatchImport(uint16_t ordinal, IopCpuState &cpu)
    {
        return m_impl->dispatchImport(ordinal, cpu);
    }

    std::optional<IopCdvd::CompletionCallback> IopCdvd::takeCompletionCallback() noexcept
    {
        return m_impl->takeCompletionCallback();
    }
}
