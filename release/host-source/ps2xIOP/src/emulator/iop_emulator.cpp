#include "iop_emulator.h"
#include "core/iop_research_cpu.h"
#include "ps2x/research_observation.h"
#include "core/iop_sio2_wire_trace.h"
#include "iop_measurement.h"
#include "services/iop_reboot_peer.h"
#include "ps2x/iop/research_failure.h"
#include "imports/iop_cdvd.h"
#include "core/iop_cpu.h"
#include "imports/iop_heaplib.h"
#include "imports/iop_imports.h"
#include "imports/iop_intrman.h"
#include "imports/iop_ioman.h"
#include "core/iop_kernel.h"
#include "imports/iop_loadcore.h"
#include "core/iop_memory.h"
#include "core/iop_spu2_registers.h"
#include "spu2/SPU2/component_device.h"
#include "spu2/iop_spu2_pcm_fifo.h"
#include "core/iop_spu2_pcm_host.h"
#include "services/iop_module_loader.h"
#include "services/iop_rpc.h"
#include "imports/iop_stdio.h"
#include "imports/iop_sysclib.h"
#include "imports/iop_sysmem.h"
#include "imports/iop_timrman.h"
#include "imports/iop_vblank.h"
#include "iop_emulator_const.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <utility>

namespace ps2x::iop::detail
{
    namespace
    {
        // Private counters only; no clocks, locks, allocations or guest state.
        struct IopThreadScanRow
        {
            uint64_t calls = 0u, examined = 0u, ready = 0u, blocked = 0u, other = 0u, queueCandidates = 0u;
            void add(uint64_t count, uint64_t readyCount, uint64_t blockedCount,
                     uint64_t otherCount, uint64_t candidates) noexcept
            {
                ++calls;
                examined += count; ready += readyCount; blocked += blockedCount;
                other += otherCount; queueCandidates += candidates;
            }
        };

        struct IopThreadScanMeasurement
        {
            bool enabled = false;
            uint64_t epoch = 0u, stepCalls = 0u, schedulerIterations = 0u;
            IopThreadScanRow select, wake, cleanup;

            IopThreadScanMeasurement() noexcept
            {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
                const char *flag = std::getenv("PS2X_RESEARCH_MEASURE_IOP_SCANS");
                enabled = flag && std::strcmp(flag, "1") == 0;
#endif
            }

            void finishEpoch(const void *owner, const char *reason, std::FILE *output = stderr) noexcept
            {
                if (!enabled)
                    return;
                if (stepCalls || schedulerIterations || select.calls || wake.calls || cleanup.calls)
                    std::fprintf(output,
                        "[iop:scans] owner=%p epoch=%llu reason=%s step_calls=%llu scheduler_iterations=%llu"
                        " ready_scan_calls=%llu ready_examined=%llu ready_ready=%llu ready_blocked=%llu ready_other=%llu ready_queue_candidates=%llu"
                        " wake_scan_calls=%llu wake_examined=%llu wake_ready=%llu wake_blocked=%llu wake_other=%llu"
                        " cleanup_scan_calls=%llu cleanup_examined=%llu cleanup_ready=%llu cleanup_blocked=%llu cleanup_other=%llu\n",
                        owner, static_cast<unsigned long long>(epoch), reason,
                        static_cast<unsigned long long>(stepCalls), static_cast<unsigned long long>(schedulerIterations),
                        static_cast<unsigned long long>(select.calls), static_cast<unsigned long long>(select.examined),
                        static_cast<unsigned long long>(select.ready), static_cast<unsigned long long>(select.blocked),
                        static_cast<unsigned long long>(select.other), static_cast<unsigned long long>(select.queueCandidates),
                        static_cast<unsigned long long>(wake.calls), static_cast<unsigned long long>(wake.examined),
                        static_cast<unsigned long long>(wake.ready), static_cast<unsigned long long>(wake.blocked),
                        static_cast<unsigned long long>(wake.other),
                        static_cast<unsigned long long>(cleanup.calls), static_cast<unsigned long long>(cleanup.examined),
                        static_cast<unsigned long long>(cleanup.ready), static_cast<unsigned long long>(cleanup.blocked),
                        static_cast<unsigned long long>(cleanup.other));
                ++epoch;
                stepCalls = schedulerIterations = 0u;
                select = {}; wake = {}; cleanup = {};
            }
        };

        // The actual IOP owner is synchronous; summaries occur at quiescence.
        // Nested CPU/callback runs restore the previous owner's context.
        thread_local IopThreadScanMeasurement *activeIopThreadScanMeasurement = nullptr;
        struct IopThreadScanScope
        {
            IopThreadScanMeasurement *previous = nullptr;
            bool changed = false;
            explicit IopThreadScanScope(IopThreadScanMeasurement &measurement) noexcept
            {
                IopThreadScanMeasurement *next = measurement.enabled ? &measurement : nullptr;
                if (activeIopThreadScanMeasurement != next)
                {
                    previous = activeIopThreadScanMeasurement;
                    activeIopThreadScanMeasurement = next;
                    changed = true;
                }
            }
            ~IopThreadScanScope()
            {
                if (changed)
                    activeIopThreadScanMeasurement = previous;
            }
            IopThreadScanScope(const IopThreadScanScope &) = delete;
            IopThreadScanScope &operator=(const IopThreadScanScope &) = delete;
        };
    }

    // CPP-only bridge: kernel headers and all public layouts remain unchanged.
    bool iopThreadScanMeasurementActive() noexcept { return activeIopThreadScanMeasurement != nullptr; }
    void iopMeasureReadyScan(uint64_t examined, uint64_t ready, uint64_t blocked, uint64_t other, uint64_t candidates) noexcept
    {
        if (activeIopThreadScanMeasurement)
            activeIopThreadScanMeasurement->select.add(examined, ready, blocked, other, candidates);
    }
    void iopMeasureWakeScan(uint64_t examined, uint64_t ready, uint64_t blocked, uint64_t other, uint64_t candidates) noexcept
    {
        if (activeIopThreadScanMeasurement)
            activeIopThreadScanMeasurement->wake.add(examined, ready, blocked, other, candidates);
    }
    void iopMeasureCleanupScan(uint64_t examined, uint64_t ready, uint64_t blocked, uint64_t other, uint64_t candidates) noexcept
    {
        if (activeIopThreadScanMeasurement)
            activeIopThreadScanMeasurement->cleanup.add(examined, ready, blocked, other, candidates);
    }


    namespace
    {
        std::array<uint8_t, 32> hashRebootImage(std::span<const uint8_t> bytes, const IopRebootRequest &request)
        {
#if defined(_WIN32)
            struct HashHandles
            {
                // The destructor body destroys the hash before this member is released.
                std::vector<uint8_t> object;
                BCRYPT_ALG_HANDLE algorithm = nullptr;
                BCRYPT_HASH_HANDLE hash = nullptr;
                ~HashHandles()
                {
                    if (hash) BCryptDestroyHash(hash);
                    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0u);
                }
            } handles;
            DWORD objectSize = 0u, resultSize = 0u;
            if (BCryptOpenAlgorithmProvider(&handles.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0u) < 0 ||
                BCryptGetProperty(handles.algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objectSize),
                                  sizeof(objectSize), &resultSize, 0u) < 0 || resultSize != sizeof(objectSize))
                throw IopRebootDiagnostic(IopRebootError::CryptoUnavailable, "Windows SHA256 provider unavailable", request);
            handles.object.resize(objectSize);
            std::array<uint8_t, 32> result{};
            if (BCryptCreateHash(handles.algorithm, &handles.hash, handles.object.data(), objectSize, nullptr, 0u, 0u) < 0 ||
                BCryptHashData(handles.hash, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0u) < 0 ||
                BCryptFinishHash(handles.hash, result.data(), static_cast<ULONG>(result.size()), 0u) < 0)
                throw IopRebootDiagnostic(IopRebootError::CryptoUnavailable, "Windows SHA256 operation failed", request);
            return result;
#else
            (void)bytes;
            throw IopRebootDiagnostic(IopRebootError::CryptoUnavailable, "SHA256 host provider not implemented on this platform", request);
#endif
        }

#if defined(PS2X_RESEARCH_PRIVATE_IO)
        std::string moduleIdentityHex(std::span<const uint8_t> bytes)
        {
            constexpr char digits[] = "0123456789abcdef";
            std::string result(bytes.size() * 2u, '0');
            for (size_t i = 0u; i < bytes.size(); ++i)
            {
                result[2u * i] = digits[bytes[i] >> 4u];
                result[2u * i + 1u] = digits[bytes[i] & 15u];
            }
            return result;
        }
#endif

        IopRebootImage readPinnedRebootImage(IopHost &host, const IopRebootRequest &request)
        {
            const std::string path = host.translateGuestPath(request.imagePath);
            if (path.empty())
                throw IopRebootDiagnostic(IopRebootError::ImageUnavailable, "requested image has no private VFS mapping", request);
            struct FileHandle
            {
                IopHost &host;
                uint64_t value;
                ~FileHandle() { if (value != 0u) host.closeHostFile(value); }
            } file{host, host.openHostFile(path)};
            if (file.value == 0u)
                throw IopRebootDiagnostic(IopRebootError::ImageUnavailable, "requested image cannot be opened", request);
            uint64_t size = 0u;
            if (!host.hostFileSize(file.value, size) || size != 278305u)
                throw IopRebootDiagnostic(IopRebootError::InvalidImage, "requested image size differs from pinned IOPRP300", request);
            IopRebootImage image;
            image.bytes.resize(static_cast<size_t>(size));
            size_t bytesRead = 0u;
            if (!host.readHostFile(file.value, 0u, image.bytes.data(), image.bytes.size(), bytesRead) || bytesRead != image.bytes.size())
                throw IopRebootDiagnostic(IopRebootError::InvalidImage, "requested image read incomplete", request);
            image.sha256 = hashRebootImage(image.bytes, request);
            constexpr std::array<uint8_t, 32> expected{
                0x8e,0x11,0xfc,0x76,0xbb,0xdd,0x57,0x70,0xa4,0x7a,0x56,0x54,0x9d,0x86,0x1c,0x0c,
                0xae,0xbc,0x9f,0x91,0x90,0xa1,0xcf,0x93,0x69,0x90,0xdc,0xff,0x9e,0x5a,0x86,0xc5};
            if (image.sha256 != expected)
                throw IopRebootDiagnostic(IopRebootError::InvalidImage, "requested image SHA256 differs from pinned IOPRP300", request);

            // This fixed image profile has nineteen records, followed by its
            // zero record. Names are bounded diagnostic data, never output paths.
            uint32_t offset = 0u, extCursor = 320u;
            for (uint32_t index = 0u; index < 19u; ++index)
            {
                const uint8_t *entry = image.bytes.data() + index * 16u;
                uint16_t extSize = 0u;
                uint32_t memberSize = 0u;
                std::memcpy(&extSize, entry + 10u, sizeof(extSize));
                std::memcpy(&memberSize, entry + 12u, sizeof(memberSize));
                if (offset > image.bytes.size() || memberSize > image.bytes.size() - offset ||
                    extCursor > 928u || extSize > 928u - extCursor)
                    throw IopRebootDiagnostic(IopRebootError::InvalidImage, "indexed image member/EXTINFO outside owned bytes", request);
                IopRebootImageMember member;
                member.tableIndex = index;
                member.offset = offset;
                member.size = memberSize;
                for (size_t n = 0u; n < 10u && entry[n] != 0u; ++n)
                    member.diagnosticName.push_back(static_cast<char>(entry[n]));
                uint32_t ext = extCursor;
                const uint32_t end = extCursor + extSize;
                while (ext < end)
                {
                    if (end - ext < 4u || image.bytes[ext + 2u] > end - ext - 4u)
                        throw IopRebootDiagnostic(IopRebootError::InvalidImage, "invalid bounded EXTINFO record", request);
                    if (image.bytes[ext + 3u] == 2u)
                        std::memcpy(&member.moduleVersion, image.bytes.data() + ext, sizeof(member.moduleVersion));
                    ext += 4u + image.bytes[ext + 2u];
                }
                image.members.push_back(std::move(member));
                extCursor = end;
                offset = (offset + memberSize + 15u) & ~15u;
            }
            if (extCursor != 928u || image.members[18].offset + image.members[18].size != image.bytes.size())
                throw IopRebootDiagnostic(IopRebootError::InvalidImage, "pinned indexed image layout mismatch", request);
            return image;
        }

        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x2000u;
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr uint64_t kCdvdCompletionCycles = 128u;

        uint32_t physicalAddress(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        int32_t sign16(uint32_t value)
        {
            return static_cast<int16_t>(value & 0xFFFFu);
        }

        bool iequals(std::string_view lhs, std::string_view rhs)
        {
            if (lhs.size() != rhs.size())
                return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))
                    return false;
            }
            return true;
        }

    }

#if defined(PS2X_SOL1_MODULE_ENTRY_PROBE) && PS2X_SOL1_MODULE_ENTRY_PROBE
    // Observation only, supplied by the isolated native fixture; absent normally.
    void sol1ObserveModuleEntry(const IopMemory &, const IopCpuState &);
#endif

    class IopEmulator::Impl final : public IopGuestExecutor, public IopSpu2Registers
    {
    public:
        using CpuState = IopCpuState;

        struct Module
        {
            int id = 0;
            std::string path;
            std::string name;
            uint32_t base = 0;
            uint32_t size = 0;
            uint32_t entry = 0;
            uint32_t gp = 0;
            bool resident = false;
            uint32_t guestInfo = 0u;
            uint64_t loadGeneration = 0u;
            uint64_t inputBytes = 0u;
            std::array<uint8_t, 32> inputSha256{};
            bool relocationsComplete = false;
            IopModuleStartState startState = IopModuleStartState::Loaded;
            std::vector<IopImageRange> loadRanges;
            std::vector<IopImageRange> sectionRanges;
            std::vector<IopImageRange> executableRanges;
        };

        struct GuestCallback
        {
            uint32_t function = 0;
            uint32_t gp = 0;
        };

        struct ScheduledGuestCallback
        {
            uint32_t function = 0u;
            uint32_t gp = 0u;
            uint32_t argument = 0u;
            bool dbcDmaInterrupt = false;
            std::optional<RpcHandlerSource> sifCmdDmaInterruptSource;
            std::optional<RpcHandlerSource> file3CdReadInterruptSource;
            uint32_t researchDbcDmaId = 0u; // CPP-only diagnostic correlation.
        };

        // Private diagnostics only. No public layout or guest-state change.
        struct DbcTraceState
        {
            bool enabled = false;
            uint64_t epoch = 0u;
            uint64_t entries = 0u, commits = 0u, callbacks = 0u;
            uint32_t records = 0u, moduleBase = 0u, moduleBytes = 0u;
            uint32_t deferredId = 0u;
            const char *deferredReason = nullptr;
        } dbcTrace;

        void traceDbc(const char *event, const CpuState *cpu = nullptr, uint32_t dmaId = 0u,
                      std::optional<uint32_t> returned = std::nullopt, const char *reason = "none")
        {
            if (!dbcTrace.enabled)
                return;
            const bool summary = std::strcmp(event, "summary") == 0;
            if (!summary && (dbcTrace.commits < 48u || dbcTrace.records >= 160u))
                return;
            if (!summary)
                ++dbcTrace.records;
            std::fprintf(stderr,
                "[iop:dbc-trace] event=%s reason=%s epoch=%llu record=%u cycle=%llu owner=%d"
                " entries=%llu commits=%llu callbacks=%llu dma=0x%x pending=%llu intr_ctrl=0x%x irq_context=%u"
                " pc=0x%x ra=0x%x sp=0x%x gp=0x%x a0=0x%x a1=0x%x a2=0x%x a3=0x%x"
                " yielded=%u return_known=%u return_raw=0x%x\n",
                event, reason, static_cast<unsigned long long>(dbcTrace.epoch), dbcTrace.records,
                static_cast<unsigned long long>(totalCycles), kernel.currentThreadId(),
                static_cast<unsigned long long>(dbcTrace.entries), static_cast<unsigned long long>(dbcTrace.commits),
                static_cast<unsigned long long>(dbcTrace.callbacks), dmaId,
                static_cast<unsigned long long>(pendingGuestCallbacks.size()), memory.interruptControl(),
                intrman.interruptContextActive() ? 1u : 0u,
                cpu ? cpu->pc : 0u, cpu ? cpu->gpr[31] : 0u, cpu ? cpu->gpr[29] : 0u,
                cpu ? cpu->gpr[28] : 0u, cpu ? cpu->gpr[4] : 0u, cpu ? cpu->gpr[5] : 0u,
                cpu ? cpu->gpr[6] : 0u, cpu ? cpu->gpr[7] : 0u,
                cpu && cpu->yielded ? 1u : 0u, returned.has_value() ? 1u : 0u, returned.value_or(0u));
            if (!summary && dbcTrace.records == 160u)
                std::fprintf(stderr, "[iop:dbc-trace] event=limit epoch=%llu detail_records=160\n",
                    static_cast<unsigned long long>(dbcTrace.epoch));
        }

        void traceDbcDeferred(const char *reason)
        {
            if (!dbcTrace.enabled || dbcTrace.commits < 48u || dbcTrace.records >= 160u)
                return;
            for (const auto &[due, callback] : pendingGuestCallbacks)
            {
                (void)due;
                if (!callback.dbcDmaInterrupt)
                    continue;
                if (dbcTrace.deferredId != callback.researchDbcDmaId || !dbcTrace.deferredReason ||
                    std::strcmp(dbcTrace.deferredReason, reason) != 0)
                {
                    dbcTrace.deferredId = callback.researchDbcDmaId;
                    dbcTrace.deferredReason = reason;
                    traceDbc("callback_deferred", nullptr, callback.researchDbcDmaId, std::nullopt, reason);
                }
                break;
            }
        }

        IopSio2WireTrace sio2WireTrace;

        IopSio2WireContext sio2WireContext(const CpuState *observed = nullptr) const noexcept
        {
            IopSio2WireContext context;
            context.cycle = totalCycles; context.owner = kernel.currentThreadId();
            context.irqContext = intrman.interruptContextActive();
            const auto *cpu = observed ? observed : activeCpu;
            if (cpu)
            {
                context.cpuKnown = true; context.pc = cpu->pc;
                context.ra = cpu->gpr[31]; context.sp = cpu->gpr[29];
                context.a0 = cpu->gpr[4]; context.s0 = cpu->gpr[16];
            }
            return context;
        }

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel, reboot),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              timrman(),
              ioman(memory),
              cpuCore(memory),
              imports(memory),
              loadcore(memory, imports, reboot)
        {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            const char *idleFlag = std::getenv("PS2X_RESEARCH_IOP_IDLE_FASTPATH");
            researchIdleFastpath = idleFlag && std::strcmp(idleFlag, "1") == 0;
            const char *dbcFlag = std::getenv("PS2X_RESEARCH_DBC_TRACE");
            dbcTrace.enabled = dbcFlag && std::strcmp(dbcFlag, "1") == 0;
            const char *wireFlag = std::getenv("PS2X_RESEARCH_SIO2_WIRE_TRACE");
            sio2WireTrace.enabled = wireFlag && std::strcmp(wireFlag, "1") == 0;
            if (sio2WireTrace.enabled)
                memory.sio2().attachWireObserver(this, [](void *owner, const IopSio2::WireEvent &event) noexcept
                {
                    auto &self = *static_cast<Impl *>(owner);
                    self.sio2WireTrace.emit(event, self.sio2WireContext());
                });
#endif
            spu2PcmHost = dynamic_cast<IopSpu2PcmHost *>(&host);
            memory.sio2().attach(dynamic_cast<IopSio2PadHost *>(&host));
            memory.sio2().attachMemoryCard(dynamic_cast<IopSio2MemoryCardHost *>(&host));
            if (!memory.attachSpu2Registers(this))
                throw research::UnimplementedService("SPU2 L1: conflicting IOP bus owner");
            auto *peer = dynamic_cast<IopRebootPeer *>(&host);
            if (peer)
                peer->attachIopRebootState(reboot);
            try
            {
                reset();
            }
            catch (...)
            {
                // Constructor failure does not call ~Impl(). Remove only this
                // new binding; a rejected conflicting attach changes nothing.
                if (peer)
                    peer->detachIopRebootState(reboot);
                if (spu2Open)
                    ae3::spu2_component::close();
                memory.detachSpu2Registers(this);
                throw;
            }
            rebootPeer = peer;
        }

        ~Impl()
        {
            if (researchIdleFastpath)
                std::fprintf(stderr, "[iop:idle-fastpath] reason=destroy hits=%llu cycles=%llu\n",
                    static_cast<unsigned long long>(idleFastpathHits), static_cast<unsigned long long>(idleFastpathCycles));
            sio2WireTrace.finish("destroy", sio2WireContext());
            traceDbc("summary", nullptr, 0u, std::nullopt, "destroy");
            measurement.finishEpoch(this, "destroy", totalCycles, totalInstructions);
            scanMeasurement.finishEpoch(this, "destroy");
            if (spu2Open)
                ae3::spu2_component::close();
            memory.detachSpu2Registers(this);
            if (rebootPeer)
                rebootPeer->detachIopRebootState(reboot);
        }

        IopRebootPeer *rebootPeer = nullptr;

        template <class Action>
        auto accessSpu2(Action &&action) -> decltype(action())
        {
            try
            {
                return action();
            }
            catch (const research::UnimplementedService &)
            {
                throw;
            }
            catch (const std::exception &error)
            {
                throw research::UnimplementedService(std::string("SPU2 L1: ") + error.what());
            }
        }

        void advanceSpu2()
        {
            accessSpu2([&] { ae3::spu2_component::advanceTo(totalCycles); });
        }

        uint16_t readRegister16(uint32_t physical) override
        {
            return accessSpu2([&] { return ae3::spu2_component::read16(physical, totalCycles); });
        }

        void writeRegister16(uint32_t physical, uint16_t value) override
        {
            accessSpu2([&] { ae3::spu2_component::write16(physical, value, totalCycles); });
        }

        uint32_t readDmaRegister32(uint32_t physical) override
        {
            return accessSpu2([&] { return ae3::spu2_component::readDma32(physical, totalCycles); });
        }

        void writeDmaRegister32(uint32_t physical, uint32_t value) override
        {
            // Only real SPU->IOP DMA creates new owned bytes. The hardware writes
            // through the stable span; publish ownership before its real IRQ.
            const unsigned core = physical >= 0x1F801500u ? 1u : 0u;
            const uint32_t chcr = core ? 0x1F801508u : 0x1F8010C8u;
            if (physical == chcr && (value & 0x01000000u) != 0u)
            {
                advanceSpu2();
                const auto state = ae3::spu2_component::dma(core);
                if (state.chcr & 0x01000000u)
                    throw research::UnimplementedService("SPU2 L1: DMA channel still active");
                if ((value & 1u) == 0u)
                {
                    const uint64_t bytes = static_cast<uint64_t>(state.bcr & 0xFFFFu) * (state.bcr >> 16u) * 4u;
                    if (state.madr > IopMemory::RamSize || bytes > IopMemory::RamSize - state.madr)
                        throw research::UnimplementedService("SPU2 L1: DMA destination outside stable IOP RAM");
                    spu2DmaWrites[core] = IopMemory::Allocation{state.madr, static_cast<uint32_t>(bytes)};
                }
                else
                    spu2DmaWrites[core].reset();
            }
            accessSpu2([&] { ae3::spu2_component::writeDma32(physical, value, totalCycles); });
        }

        void queueSpu2Interrupt(unsigned irq, uint64_t cycle)
        {
            if ((irq != 9u && irq != 36u && irq != 40u) || cycle > totalCycles)
                throw research::UnimplementedService("SPU2 L1: invalid device IRQ or guest deadline");
            if (irq == 9u)
                memory.setInterruptStatus(memory.interruptStatus() | (1u << 9u));
            else
            {
                const unsigned core = irq == 36u ? 0u : 1u;
                if (spu2DmaWrites[core])
                {
                    const auto range = *spu2DmaWrites[core];
                    memory.commitSpu2DmaWrite(range.address, range.size);
                    spu2DmaWrites[core].reset();
                }
            }
            // Device callbacks only latch state. They never dispatch guest code.
            pendingSpu2Interrupts.try_emplace(static_cast<int>(irq), cycle);
        }

        void pumpSpu2Pcm()
        {
            if (spu2PcmHost && pendingSpu2Pcm.size() != 0u)
            {
                std::array<IopSpu2PcmFifo::Frame, 256> scratch;
                (void)drainSpu2PcmToHost(pendingSpu2Pcm, *spu2PcmHost, scratch, 4u);
            }
        }

        void acceptSpu2Pcm(float left, float right, unsigned rate)
        {
            if (rate != 48000u)
                throw research::UnimplementedService("SPU2 L1: unexpected PCM sample rate");
            pumpSpu2Pcm();
            pendingSpu2Pcm.push({left, right}, totalCycles);
            pumpSpu2Pcm();
        }

        void servicePendingSpu2Interrupts()
        {
            if (servicingDmaInterrupts || intrman.interruptContextActive() || pendingSpu2Interrupts.empty() || memory.interruptControl() == 0u)
                return;
            struct InterruptGuard
            {
                bool &active;
                explicit InterruptGuard(bool &value) : active(value) { active = true; }
                ~InterruptGuard() { active = false; }
            } guard{servicingDmaInterrupts};
            // Snapshot due lines, then remove each accepted line before dispatch.
            // A new device event during the guest ISR remains queued separately.
            std::vector<int> due;
            for (const auto &[irq, cycle] : pendingSpu2Interrupts)
                if (cycle <= totalCycles)
                    due.push_back(irq);
            for (int irq : due)
            {
                if (memory.interruptControl() == 0u)
                    break;
                if (irq == 9 && (memory.interruptStatus() & (1u << 9u)) == 0u)
                {
                    pendingSpu2Interrupts.erase(irq); // Explicit guest I_STAT acknowledge.
                    continue;
                }
                if (!intrman.interruptReady(irq) ||
                    (irq == 9 && (memory.interruptMask() & (1u << 9u)) == 0u))
                    continue;
                pendingSpu2Interrupts.erase(irq);
                if (irq == 9)
                    memory.setInterruptStatus(memory.interruptStatus() & ~(1u << 9u));
                if (!intrman.dispatchInterrupt(irq, *this))
                    throw research::UnimplementedService("SPU2 L1: ready IRQ lost its original handler");
            }
        }


        [[nodiscard]] IopRebootActivity activity() const noexcept
        {
            return {callDepth, runDepth, activeCpu != nullptr || rpc.hasPendingCalls() || !moduleSubmissions.empty(), servicingDmaInterrupts, servicingGuestCallbacks, loadcore.callbackDispatchActive()};
        }

        void reset()
        {
            // Do not discard a real output backlog at an IOP generation boundary.
            // A missing optional consumer retains the previous strict FIFO profile.
            if (spu2PcmHost && pendingSpu2Pcm.size() != 0u)
            {
                pumpSpu2Pcm();
                if (pendingSpu2Pcm.size() != 0u)
                    throw research::UnimplementedService("SPU2 PCM: reset requires host output drain");
            }
            reboot.requireQuiescent(activity());
            if (researchIdleFastpath)
                std::fprintf(stderr, "[iop:idle-fastpath] reason=reset hits=%llu cycles=%llu\n",
                    static_cast<unsigned long long>(idleFastpathHits), static_cast<unsigned long long>(idleFastpathCycles));
            idleFastpathHits = idleFastpathCycles = 0u;
            traceDbc("summary", nullptr, 0u, std::nullopt, "reset");
            dbcTrace = DbcTraceState{dbcTrace.enabled, dbcTrace.epoch + 1u};
            sio2WireTrace.reset(sio2WireContext());
            if (spu2Open)
            {
                ae3::spu2_component::close();
                spu2Open = false;
            }
            reboot.onReset();
            loadcore.reset();
            rebootImage.reset();
            rebootPreparation = {};
            memory.reset();
            // Fixed executor call slots are a separate L1 owner above the heap.
            // Reset already zeroes these bytes; also record their ownership so
            // strict import stack checks do not depend on previous guest stores.
            if (!memory.zeroRam(kCallStackBase, kCallStackLimit - kCallStackBase))
                throw research::UnimplementedService("IOP reset: private call stack reservation outside RAM");
            kernel.reset();
            moduleStartContinuations.clear();
            secrAuthFrames.clear();
            moduleSubmissions.clear();
            moduleService = {};
            modules.clear();
            imports.reset();
            rpc.reset();
            cdvd.reset();
            file3CdReadRegistration.reset();
            intrman.reset();
            timrman.reset();
            ioman.reset();
            pendingDmaInterrupts.clear();
            mcAlarmSource.reset();
            mcAlarmCallbacks = 0u;
            pendingGuestCallbacks.clear();
            nextModuleId = 1;
            moduleCursor = kModuleLoadBase;
            measurement.finishEpoch(this, "reset", totalCycles, totalInstructions);
            scanMeasurement.finishEpoch(this, "reset");
            totalCycles = 0;
            totalInstructions = 0;
            eeCycleCarry = 0;
            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            callDepth = 0u;
            secrMcCommandHandler = {};
            secrMcDevIdHandler = {};
            checkKelfPathCallback = {};
            pendingSpu2Interrupts.clear();
            pendingSpu2Pcm.reset();
            spu2DmaWrites = {};
            accessSpu2([&] {
                ae3::spu2_component::open(memory.spu2Ram(),
                    {this,
                     [](void *owner, unsigned irq, uint64_t cycle) {
                         static_cast<Impl *>(owner)->queueSpu2Interrupt(irq, cycle);
                     },
                     [](void *owner, float left, float right, unsigned rate) {
                         static_cast<Impl *>(owner)->acceptSpu2Pcm(left, right, rate);
                     },
                     [](void *owner, std::span<ae3::spu2_component::PcmFrame> frames) {
                         return static_cast<Impl *>(owner)->pendingSpu2Pcm.drain(frames);
                     }}, totalCycles);
            });
            spu2Open = true;
        }

        uint8_t read8(uint32_t address) const
        {
            return memory.read8(address);
        }

        uint16_t read16(uint32_t address) const
        {
            return memory.read16(address);
        }

        uint32_t read32(uint32_t address) const
        {
            return memory.read32(address);
        }

        void write8(uint32_t address, uint8_t value)
        {
            memory.write8(address, value);
            schedulePendingDma();
        }

        void write16(uint32_t address, uint16_t value)
        {
            memory.write16(address, value);
            schedulePendingDma();
        }

        void write32(uint32_t address, uint32_t value)
        {
            memory.write32(address, value);
            schedulePendingDma();
        }

        void schedulePendingDma()
        {
            if (const auto dma = memory.takeDmaStart())
                pendingDmaInterrupts[dma->irq] = totalCycles + dma->delayCycles;
        }

        bool readRam(uint32_t address, void *destination, size_t size) const
        {
            return memory.readRam(address, destination, size);
        }

        bool writeRam(uint32_t address, const void *source, size_t size)
        {
            return memory.writeRam(address, source, size);
        }

        bool zeroRam(uint32_t address, size_t size)
        {
            return memory.zeroRam(address, size);
        }

        bool isHardwareAddress(uint32_t phys) const
        {
            return memory.isHardwareAddress(phys);
        }

        uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt)
        {
            return memory.allocate(size, alignment, fixed);
        }

        bool freeAllocation(uint32_t address)
        {
            return memory.freeAllocation(address);
        }

        void log(LogLevel level, std::string_view text)
        {
            host.log(level, text);
        }

        bool checkInterrupt(CpuState &cpu)
        {
            const uint32_t status = cpu.cop0[12];
            if ((status & 1u) == 0u)
                return false;
            if ((status & 0x2u) != 0u)
                return false;
            const bool pending = memory.interruptControl() != 0u && (memory.interruptStatus() & memory.interruptMask()) != 0u;
            if (!pending)
                return false;
            cpu.cop0[13] |= 0x400u;
            cpuCore.raiseException(cpu, 0u, cpu.pc, false);
            return true;
        }

        enum class ImportDisposition
        {
            Handled,
            JumpToGuest,
            SuspendedImport,
            Missing,
        };

        ImportDisposition dispatchImport(const IopImportCall &call, CpuState &cpu)
        {
            // Entry observation only; normal import resolution/guest execution follows.
            if (sio2WireTrace.enabled && iequals(call.library, "sio2man") &&
                (call.ordinal == 51u || call.ordinal == 61u || call.ordinal == 62u || call.ordinal == 63u))
                sio2WireTrace.emitImport(call.ordinal, call.version, sio2WireContext(&cpu));
            const uint32_t a0 = cpu.gpr[4];
            if (dbcTrace.enabled && call.ordinal == 8u && iequals(call.library, "dbcman"))
            {
                ++dbcTrace.entries;
                traceDbc("dbcman8_enter", &cpu);
            }
            auto setV0 = [&](uint32_t value)
            {
                cpu.gpr[2] = value;
            };

            if (iequals(call.library, "sysmem") && sysmem.dispatchImport(call.ordinal, cpu))
            {
                if (call.ordinal == 4u && cpu.gpr[2] == 0u)
                {
                    std::ostringstream detail;
                    detail << "[IOP] SYSMEM allocation failed mode=0x" << std::hex << cpu.gpr[4]
                           << " size=0x" << cpu.gpr[5] << " address=0x" << cpu.gpr[6]
                           << " result=0 pc=0x" << cpu.pc << " ra=0x" << cpu.gpr[31];
                    log(LogLevel::Warning, detail.str());
                }
                return ImportDisposition::Handled;
            }

            if (iequals(call.library, "cdvdman") && cdvd.dispatchImport(call.ordinal, cpu))
            {
                constexpr std::array<uint8_t, 32> originalFile3{
                    0xbb,0x12,0x8f,0xe8,0x47,0x17,0x47,0xb6,0xb1,0xce,0x69,0x47,0xac,0xb7,0x51,0xad,
                    0xa0,0xc2,0x87,0x6a,0xf0,0xb6,0xc5,0x56,0x20,0x05,0xf8,0x41,0xae,0x8f,0x35,0x17};
                if (call.ordinal == 4u || call.ordinal == 37u)
                    file3CdReadRegistration.reset();
                if (call.ordinal == 37u && call.version == 0x0101u && a0 != 0u)
                {
                    const auto source = captureRpcHandlerSource(a0, cpu.gpr[28]);
                    if (source && validateRpcHandlerSource(*source, originalFile3) &&
                        a0 == modules.at(source->moduleId).base + 0xB0u &&
                        cpu.pc == modules.at(source->moduleId).base + 0x35ECu)
                        file3CdReadRegistration = *source;
                }
                while (const auto callback = cdvd.takeCompletionCallback())
                {
                    if (callback->dmaChunk)
                    {
                        if (!ownsGuestFunction(callback->address))
                            throw research::UnimplementedService("CDVDMAN63: chunk callback is not an owned IOP function");
                        const uint32_t result = executeGuestFunctionWithBudget(callback->address,
                            callback->reason, 0u, 0u, 0u, callback->gp, 1024u);
                        if (result != 0u)
                            throw research::UnimplementedService("CDVDMAN63: chunk hook did not return its original zero");
                        continue;
                    }
                    ScheduledGuestCallback completion{callback->address, callback->gp, callback->reason};
                    if (call.ordinal == 6u && call.version == 0x0101u && file3CdReadRegistration &&
                        callback->address == file3CdReadRegistration->function &&
                        callback->gp == file3CdReadRegistration->gp && callback->reason == 1u)
                    {
                        const auto &source = *file3CdReadRegistration;
                        if (!validateRpcHandlerSource(source, originalFile3) ||
                            cpu.pc != modules.at(source.moduleId).base + 0x35D4u)
                            throw research::UnimplementedService("CDVD Read6: stale/foreign File3 callback registration or caller");
                        // CDVDMAN37 exchanges only a pointer. Its IRQ2/35
                        // mode1 dispatcher supplies GP, not the registration.
                        completion.file3CdReadInterruptSource = source;
                        completion.gp = 0xFFFF0000u;
                    }
                    pendingGuestCallbacks.emplace(totalCycles + kCdvdCompletionCycles, std::move(completion));
                }
                return ImportDisposition::Handled;
            }

            if (iequals(call.library, "loadcore") && call.ordinal == 20u && call.version != 0x0103u)
                return ImportDisposition::Missing; // Other versions require their own original contract.
            if (iequals(call.library, "loadcore") && loadcore.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;

            if (iequals(call.library, "thbase") || iequals(call.library, "threadman"))
            {
                if (call.ordinal == 21u && intrman.interruptContextActive() &&
                    (call.version == 0x0101u || call.version == 0x0102u))
                {
                    setV0(0u); // Original CheckThreadStack's explicit IRQ return.
                    return ImportDisposition::Handled;
                }
                if (call.ordinal == 35u || call.ordinal == 37u)
                {
                    if (call.version != 0x0102u)
                        return ImportDisposition::Missing;
                    kernel.requireNoExpiredAlarm(totalCycles);
                    if (intrman.interruptContextActive())
                    {
                        setV0(static_cast<uint32_t>(-100)); // Original35/37 reject interrupt context.
                        return ImportDisposition::Handled;
                    }
                    constexpr std::array<uint8_t, 32> originalCdvdfsv{
                        0x7b,0xf9,0x68,0x2c,0x1a,0xb3,0x6b,0xd0,0x60,0xc6,0x78,0x50,0x80,0xc6,0x52,0x91,
                        0x65,0xd0,0x06,0x41,0x45,0x4d,0x11,0x36,0x6c,0xf9,0xc7,0xeb,0x2d,0xb9,0xb2,0x3f};
                    const uint32_t function = call.ordinal == 35u ? cpu.gpr[5] : cpu.gpr[4];
                    constexpr std::array<uint8_t, 32> originalMcman{
                        0xb4,0xdf,0x40,0x61,0xf8,0xfd,0xc9,0xc7,0xcf,0x06,0xa3,0x29,0xb9,0x62,0x27,0xad,
                        0x6c,0xa6,0x9d,0x00,0x8d,0xf4,0x75,0xc1,0xfc,0x4d,0x3e,0x8d,0x06,0xfe,0x3f,0xa4};
                    constexpr std::array<uint8_t, 32> originalMcserv{
                        0x50,0x06,0xb0,0xdd,0x65,0x0f,0xa4,0x16,0xd0,0x3a,0x55,0x9b,0xc8,0xe3,0xba,0xe8,
                        0xa7,0xae,0x95,0xbe,0x81,0xf3,0xe4,0xf3,0xfd,0x9b,0xd5,0x24,0xfa,0x27,0xe0,0x00};
                    std::optional<RpcHandlerSource> mcSource;
                    if (call.ordinal == 35u)
                        for (const auto &[id, module] : modules)
                        {
                            if (function != module.base + 0x9F84u || module.inputSha256 != originalMcman)
                                continue;
                            mcSource = captureRpcHandlerSource(function, module.gp);
                            if (!mcSource || !validateRpcHandlerSource(*mcSource, originalMcman))
                                throw research::UnimplementedService("IOP MC alarm: original MCMAN callback source unavailable");
                            const auto server = rpc.serverSource(0x80000400u);
                            if (!kernel.isCurrentThreadCpu(cpu) || !kernel.activeRpcQueue(cpu) || !server ||
                                cpu.gpr[28] != server->gp || !rpc.hasSourceBoundServer(0x80000400u, originalMcserv, *this) ||
                                IopMemory::physicalAddress(cpu.pc) != module.base + 0x11B48u ||
                                IopMemory::physicalAddress(cpu.gpr[31]) != module.base + 0xA704u ||
                                cpu.gpr[4] != module.base + 0x13F18u || cpu.gpr[6] != 0u ||
                                !memory.ownsRamRange(cpu.gpr[4], 8u) ||
                                memory.read32(cpu.gpr[4]) != 3686u || memory.read32(cpu.gpr[4] + 4u) != 0u ||
                                memory.read32(module.base + 0x13F10u) == 0u)
                                throw research::UnimplementedService("IOP MC alarm: unsupported original owner/call/100us clock form");
                            if (!kernel.dispatchThreadImport(35u, cpu, totalCycles))
                                return ImportDisposition::Missing;
                            if (cpu.gpr[2] != 0u)
                                throw research::UnimplementedService("IOP MC alarm: original registration did not succeed");
                            kernel.bindAlarmInterruptCallback(function, 0u);
                            mcAlarmSource = mcSource;
                            return ImportDisposition::Handled;
                        }
                    const auto source = captureRpcHandlerSource(function, cpu.gpr[28]);
                    if (!source || !validateRpcHandlerSource(*source, originalCdvdfsv))
                        throw research::UnimplementedService("IOP CDVD alarm: callback source/text/GP binding unavailable");
                    const auto &owner = modules.at(source->moduleId);
                    const uint32_t caller = IopMemory::physicalAddress(cpu.pc);
                    const uint32_t returnPc = IopMemory::physicalAddress(cpu.gpr[31]);
                    if (function != owner.base + 0x920u ||
                        (call.ordinal == 35u && (caller != owner.base + 0x4B58u ||
                         (returnPc != owner.base + 0x1158u && returnPc != owner.base + 0x1BACu) ||
                         cpu.gpr[4] != owner.base + 0x5748u || cpu.gpr[6] != cpu.gpr[4] ||
                         !memory.ownsRamRange(cpu.gpr[4], 8u) ||
                         memory.read32(cpu.gpr[4]) != 552960000u || memory.read32(cpu.gpr[4] + 4u) != 0u)) ||
                        (call.ordinal == 37u && (caller != owner.base + 0x4B60u ||
                         (returnPc != owner.base + 0x18ACu && returnPc != owner.base + 0x1BCCu))))
                        throw research::UnimplementedService("IOP CDVD alarm: unsupported Original call/clock form");
                    const auto previous = kernel.alarm();
                    if (!kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles))
                        return ImportDisposition::Missing;
                    std::ostringstream detail;
                    detail << "[IOP-ALARM] ordinal=" << call.ordinal << " result=" << static_cast<int32_t>(cpu.gpr[2])
                           << " current=" << totalCycles << " generation=" << kernel.generation();
                    const auto &state = kernel.alarm() ? kernel.alarm() : previous;
                    if (state)
                        detail << " created=" << state->createdCycle << " deadline=" << state->deadline
                               << " callback=0x" << std::hex << state->function
                               << " argument=0x" << state->argument << " gp=0x" << state->gp;
                    detail << " active=" << kernel.alarm().has_value();
                    log(LogLevel::Debug, detail.str());
                    return ImportDisposition::Handled;
                }
                return kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thmsgbx"))
            {
                // A loaded physical provider has priority over this bounded L1 path.
                const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
                if (target != 0u)
                {
                    cpu.pc = target;
                    cpu.branchPending = false;
                    return ImportDisposition::JumpToGuest;
                }
                if (call.version != 0x0101u)
                    return ImportDisposition::Missing;
                return kernel.dispatchMailboxImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thsemap"))
            {
                if (memory.rawRpcCallActive() && call.version != 0x0101u)
                    return ImportDisposition::Missing;
                const bool traceSemaphore = dbcTrace.enabled && dbcTrace.moduleBase != 0u &&
                    cpu.pc >= dbcTrace.moduleBase && cpu.pc - dbcTrace.moduleBase < dbcTrace.moduleBytes &&
                    (call.ordinal == 7u || call.ordinal == 8u);
                if (traceSemaphore)
                    traceDbc(call.ordinal == 7u ? "thsemap7_enter" : "thsemap8_enter", &cpu);
                const bool handled = kernel.dispatchSemaphoreImport(call.ordinal, cpu, intrman.interruptContextActive());
                if (traceSemaphore)
                    traceDbc(call.ordinal == 7u ? "thsemap7_return" : "thsemap8_return", &cpu, 0u,
                        handled && !cpu.yielded ? std::optional<uint32_t>{cpu.gpr[2]} : std::nullopt,
                        !handled ? "unhandled" : (cpu.yielded ? "suspended_import" : "handled"));
                return handled ? ImportDisposition::Handled : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thevent"))
            {
                return kernel.dispatchEventImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "sifcmd"))
            {
                if (!rpc.dispatchSifCmdImport(call.ordinal, cpu, this))
                    return ImportDisposition::Missing;
                if (rpc.retrySifInitImport(cpu))
                    return ImportDisposition::SuspendedImport;
                if (const auto completion = rpc.takeSendCompletion())
                {
                    ScheduledGuestCallback callback{completion->function, completion->gp, completion->argument};
                    constexpr std::array<uint8_t, 32> originalFile3{
                        0xbb,0x12,0x8f,0xe8,0x47,0x17,0x47,0xb6,0xb1,0xce,0x69,0x47,0xac,0xb7,0x51,0xad,
                        0xa0,0xc2,0x87,0x6a,0xf0,0xb6,0xc5,0x56,0x20,0x05,0xf8,0x41,0xae,0x8f,0x35,0x17};
                    const auto source = captureRpcHandlerSource(completion->function, completion->gp);
                    if (call.ordinal == 28u && call.version == 0x0101u && source &&
                        validateRpcHandlerSource(*source, originalFile3) && completion->argument == 0u &&
                        completion->function == modules.at(source->moduleId).base + 0x88u &&
                        cpu.pc == modules.at(source->moduleId).base + 0x3710u)
                    {
                        // Original SIFCMD28 -> SIFMAN32 queues {function,arg};
                        // IRQ42/mode1 supplies its GP, not the submission GP.
                        callback.sifCmdDmaInterruptSource = *source;
                        callback.gp = 0xFFFF0000u;
                    }
                    // Causal host policy, not a measured original IRQ42 latency.
                    pendingGuestCallbacks.emplace(totalCycles + 1u,
                        std::move(callback));
                }
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "intrman") && intrman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "secrman"))
            {
                switch (call.ordinal)
                {
                case 4: // SecrSetMcCommandHandler
                    secrMcCommandHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 6: // SecrAuthCard; only the source-bound1.03 card path.
                    if (call.version == 0x0103u) return startSecrAuth(cpu);
                    break;
                case 5: // SecrSetMcDevIDHandler
                    secrMcDevIdHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                default:
                    break;
                }
            }
            if (iequals(call.library, "modload") && call.version == 0x0107u && call.ordinal == 10u)
            {
                std::array<uint8_t, 52> header{};
                if (!memory.readRam(a0, header.data(), header.size()))
                    throw research::UnimplementedService("MODLOAD10: IOP image header outside RAM");
                // Original LOADCORE22 returns unknown for this exact input;
                // MODLOAD2700 propagates -201. Other malformed cases stay strict.
                if (std::all_of(header.begin(), header.end(), [](uint8_t byte) { return byte == 0u; }))
                {
                    setV0(-201);
                    return ImportDisposition::Handled;
                }
                std::vector<uint8_t> image;
                if (!IopModuleLoader::readElfFromIop(memory, a0, image))
                    throw research::UnimplementedService("MODLOAD10: unsupported or malformed IOP ELF image");
                setV0(loadOnlyIopImage(image));
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "modload") && call.version == 0x0107u && call.ordinal == 8u)
            {
                uint32_t resultAddress = 0u;
                // Only the fifth argument is read. The ABI home area below it
                // may legitimately be untouched by the original caller.
                if (!memory.readRam(cpu.gpr[29] + 16u, &resultAddress, sizeof(resultAddress)))
                    throw research::UnimplementedService("MODLOAD8: invalid IOP caller frame");
                if (intrman.interruptContextActive())
                {
                    setV0(-100);
                    return ImportDisposition::Handled;
                }
                return submitNativeModuleStart(cpu, resultAddress);
            }
            if (iequals(call.library, "modload") && call.ordinal == 13u)
            {
                checkKelfPathCallback = {a0, cpu.gpr[28]};
                setV0(0);
                return ImportDisposition::Handled;
            }
            // Bounded FILEIO power-off event query; preserve a real IOMAN provider.
            if (iequals(call.library, "ioman") && call.version == 0x0104u &&
                call.ordinal == 31u && cpu.gpr[5] == 0x4391u &&
                memory.readString(a0, 64u) == "cdrom0:" &&
                imports.resolve(call.library, call.ordinal, call.version) == 0u)
            {
                const uint32_t sp = cpu.gpr[29];
                if (!memory.ownsRamRange(sp, 24u))
                    return ImportDisposition::Missing;
                const uint32_t output = memory.read32(sp + 16u);
                const uint32_t outputSize = memory.read32(sp + 20u);
                if (cpu.gpr[6] != 0u || cpu.gpr[7] != 0u || outputSize != 4u ||
                    !memory.ownsRamRange(output, 4u))
                    return ImportDisposition::Missing;

                CpuState query = cpu;
                query.gpr[4] = static_cast<uint32_t>(-11);
                query.gpr[5] = 0u;
                if (!cdvd.dispatchImport(50u, query) ||
                    static_cast<int32_t>(query.gpr[2]) <= 0)
                    return ImportDisposition::Missing;
                memory.write32(output, query.gpr[2]);
                setV0(0u);
                return ImportDisposition::Handled;
            }
            const bool iomanFileCall = iequals(call.library, "ioman") &&
                (call.ordinal == 4u || call.ordinal == 5u || call.ordinal == 6u || call.ordinal == 8u);
            const bool physicalIomanFileProvider = iomanFileCall &&
                imports.resolve(call.library, call.ordinal, call.version) != 0u;
            if (iomanFileCall && !physicalIomanFileProvider && call.version != 0x0104u)
                return ImportDisposition::Missing;
            if (iequals(call.library, "ioman") && !physicalIomanFileProvider &&
                ioman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sifman"))
            {
                if (call.ordinal == 32u)
                {
                    // Only Dbc_Manager0310's original dbcSignalData2 call.
                    // Other SetDmaIntr users and DBC's second variant stay strict.
                    const uint32_t descriptor = cpu.gpr[4];
                    if (call.version != 0x0101u || descriptor < 0x2730u ||
                        descriptor >= IopMemory::RamSize || intrman.interruptContextActive() ||
                        kernel.currentThreadId() == 0 || memory.interruptControl() != 0u)
                        throw research::UnimplementedService("sifman32: unsupported version or thread/IRQ context");
                    const uint32_t base = descriptor - 0x2730u;
                    const auto owner = std::find_if(modules.begin(), modules.end(),
                        [&](const auto &entry) { return entry.second.base == base; });
                    if (owner == modules.end() || owner->second.size < 0x2D80u ||
                        owner->second.guestInfo == 0u ||
                        memory.read16(owner->second.guestInfo + 8u) != 0x0310u ||
                        memory.readString(memory.read32(owner->second.guestInfo + 4u), 32u) != "Dbc_Manager" ||
                        cpu.pc != base + 0x21F4u || cpu.gpr[31] != base + 0x3D8u ||
                        cpu.gpr[6] != base + 0x2F4u || !ownsGuestFunction(cpu.gpr[6]))
                        throw research::UnimplementedService("sifman32: unavailable original DBC module or caller");
                    if (dbcTrace.enabled)
                    {
                        dbcTrace.moduleBase = base;
                        dbcTrace.moduleBytes = owner->second.size;
                        traceDbc("sifman32_enter", &cpu);
                    }
                    if (!rpc.dispatchSifManImport(call.ordinal, cpu, this))
                        return ImportDisposition::Missing;
                    const auto completion = rpc.takeSendCompletion();
                    if (!completion || completion->dmaId != cpu.gpr[2] ||
                        completion->function != base + 0x2F4u || completion->argument != 0u ||
                        completion->gp != 0xFFFF0000u)
                        throw research::UnimplementedService("sifman32: missing committed DBC completion");
                    if (dbcTrace.enabled)
                    {
                        ++dbcTrace.commits;
                        traceDbc("sifman32_committed", &cpu, completion->dmaId, cpu.gpr[2]);
                    }
                    // Causal host policy; no measured original IRQ42 latency.
                    ScheduledGuestCallback dbcCompletion{completion->function, completion->gp, completion->argument, true};
                    if (dbcTrace.enabled)
                        dbcCompletion.researchDbcDmaId = completion->dmaId;
                    pendingGuestCallbacks.emplace(totalCycles + 1u, std::move(dbcCompletion));
                    traceDbc("callback_queued", &cpu, completion->dmaId);
                    return ImportDisposition::Handled;
                }
                return rpc.dispatchSifManImport(call.ordinal, cpu, this)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "vblank") && vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "timrman") && timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "dmacman"))
            {
                if (call.version == 0x0102u && (call.ordinal == 28u || call.ordinal == 32u) &&
                    (a0 == 11u || a0 == 12u))
                {
                    const uint32_t base = a0 == 11u ? 0x1F801540u : 0x1F801550u;
                    if (call.ordinal == 28u)
                    {
                        kernel.requireCurrentStack(cpu, 16u, 4u);
                        const uint32_t direction = memory.read32(cpu.gpr[29] + 16u);
                        write32(base, cpu.gpr[5] & 0x00FFFFFFu);
                        write32(base + 4u, (cpu.gpr[6] & 0xFFFFu) | (cpu.gpr[7] << 16u));
                        write32(base + 8u, (direction & 1u) | 0x200u |
                            (direction == 0u ? 0x40000000u : 0u));
                        setV0(1u); // Original ROM DMACMAN+db8, setup only.
                    }
                    else
                    {
                        write32(base + 8u, memory.read32(base + 8u) | 0x01000000u);
                        // Original setter leaves the raw KSEG1 CHCR pointer.
                        setV0((base + 8u) | 0xA0000000u);
                    }
                    return ImportDisposition::Handled;
                }
                if (call.version == 0x0102u && (call.ordinal == 33u || call.ordinal == 34u) &&
                    (a0 == 11u || a0 == 12u))
                {
                    // Original DMACMAN: configure PCR2 under Suspend/ResumeIntr.
                    // These setters neither start DMA nor register callbacks.
                    constexpr uint32_t pcr2 = 0x1F801570u;
                    const uint32_t shift = a0 == 11u ? 16u : 20u;
                    const uint32_t interruptControl = memory.interruptControl();
                    memory.setInterruptControl(0u);
                    uint32_t value = memory.read32(pcr2);
                    if (call.ordinal == 33u)
                        value = (value & ~(7u << shift)) | ((cpu.gpr[5] & 7u) << shift);
                    else
                        value |= 8u << shift;
                    memory.write32(pcr2, value);
                    memory.setInterruptControl(interruptControl != 0u ? 1u : 0u);
                    setV0(0u); // Original final ResumeIntr result, after the work.
                    return ImportDisposition::Handled;
                }
                if (!research::strictUnimplemented)
                {
                    setV0(0);
                    return ImportDisposition::Handled;
                }
            }
            if (iequals(call.library, "stdio") && stdio.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sysclib"))
            {
                return sysclib.dispatchImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "heaplib") && heaplib.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
            if (target != 0u)
            {
                cpu.pc = target;
                cpu.branchPending = false;
                return ImportDisposition::JumpToGuest;
            }

            std::ostringstream out;
            out << "[IOP] unhandled import " << call.library << ':' << call.ordinal
                << " version=0x" << std::hex << call.version << " pc=0x" << cpu.pc
                << " a0=0x" << cpu.gpr[4] << " a1=0x" << cpu.gpr[5]
                << " a2=0x" << cpu.gpr[6] << " a3=0x" << cpu.gpr[7]
                << " ra=0x" << cpu.gpr[31];
            log(LogLevel::Warning, out.str());
            if (!research::strictUnimplemented)
                setV0(0);
            return ImportDisposition::Missing;
        }

        // SECRMAN1.03 card authentication ABI. Original-byte/primary contract:
        // private807/source_contract.json. No ROM code or BIOS dependency.
        static constexpr uint32_t kSecrAuthReturn = 0x1FFFFF10u;
        enum class SecrOperation { Card, Read, Write, Mecha };
        enum class SecrMechaResult { Good, Busy, Bad };
        struct SecrStep
        {
            SecrOperation operation;
            uint8_t command, subcommand, buffer;
        };
        inline static constexpr std::array<SecrStep, 34> kSecrSteps{{
            {SecrOperation::Card,0xF3,0,0}, {SecrOperation::Mecha,0x80,0,0},
            {SecrOperation::Card,0xF7,1,0}, {SecrOperation::Card,0xF0,0,0},
            {SecrOperation::Mecha,0x81,0,0}, {SecrOperation::Read,0xF0,1,0},
            {SecrOperation::Read,0xF0,2,1}, {SecrOperation::Mecha,0x82,0,0},
            {SecrOperation::Card,0xF0,3,0}, {SecrOperation::Read,0xF0,4,2},
            {SecrOperation::Mecha,0x83,0,0}, {SecrOperation::Card,0xF0,5,0},
            {SecrOperation::Mecha,0x8F,0,0}, {SecrOperation::Mecha,0x84,0,0},
            {SecrOperation::Mecha,0x85,0,0}, {SecrOperation::Write,0xF0,6,5},
            {SecrOperation::Write,0xF0,7,4}, {SecrOperation::Card,0xF0,8,0},
            {SecrOperation::Card,0xF0,9,0}, {SecrOperation::Card,0xF0,10,0},
            {SecrOperation::Write,0xF0,11,3}, {SecrOperation::Card,0xF0,12,0},
            {SecrOperation::Card,0xF0,13,0}, {SecrOperation::Card,0xF0,14,0},
            {SecrOperation::Read,0xF0,15,6}, {SecrOperation::Card,0xF0,16,0},
            {SecrOperation::Read,0xF0,17,7}, {SecrOperation::Mecha,0x86,0,0},
            {SecrOperation::Card,0xF0,18,0}, {SecrOperation::Read,0xF0,19,8},
            {SecrOperation::Mecha,0x87,0,0}, {SecrOperation::Mecha,0x8F,0,0},
            {SecrOperation::Card,0xF0,20,0}, {SecrOperation::Mecha,0x88,0,0}
        }};
        struct SecrAuthFrame
        {
            uint64_t generation = 0u, deadline = 0u;
            CpuState caller;
            RpcHandlerSource commandSource, deviceSource;
            uint32_t stack = 0u, port = 0u, slot = 0u, cnum = 0u;
            uint32_t instructionsLeft = 200000u;
            size_t step = 0u;
            std::array<std::array<uint8_t, 8>, 9> buffers{};
            SecrStep pending{SecrOperation::Card,0,0,0};
            uint8_t mechaCommand = 0u, mechaReplySize = 0u;
            uint32_t mechaTransport = 1u;
            std::array<uint8_t, 13> mechaReply{};
            bool cardPending = false, delayPending = false;
            bool cleanup = false, cleanupCardDone = false, cleanupMecha = false;
            uint64_t cardCalls = 0u, mechaCalls = 0u, delayCalls = 0u;
        };

        void requireSecrAuthOwner(const CpuState &cpu, const SecrAuthFrame &frame) const
        {
            static constexpr std::array<uint8_t, 32> mcmanSha{
                0xb4,0xdf,0x40,0x61,0xf8,0xfd,0xc9,0xc7,0xcf,0x06,0xa3,0x29,0xb9,0x62,0x27,0xad,
                0x6c,0xa6,0x9d,0x00,0x8d,0xf4,0x75,0xc1,0xfc,0x4d,0x3e,0x8d,0x06,0xfe,0x3f,0xa4};
            if (!kernel.isCurrentThreadCpu(cpu) || frame.generation != kernel.generation() || cpu.exception ||
                !validateRpcHandlerSource(frame.commandSource, mcmanSha) ||
                !validateRpcHandlerSource(frame.deviceSource, mcmanSha) ||
                frame.commandSource.moduleId != frame.deviceSource.moduleId ||
                secrMcCommandHandler.function != frame.commandSource.function ||
                secrMcCommandHandler.gp != frame.commandSource.gp ||
                secrMcDevIdHandler.function != frame.deviceSource.function ||
                secrMcDevIdHandler.gp != frame.deviceSource.gp)
                throw research::UnimplementedService("SECRMAN6: stale/foreign callback or owner context");
        }

        ImportDisposition startSecrAuth(CpuState &cpu)
        {
            if (secrMcCommandHandler.function == 0u)
            {
                cpu.gpr[2] = 0u;
                return ImportDisposition::Handled;
            }
            const auto command = captureRpcHandlerSource(secrMcCommandHandler.function, secrMcCommandHandler.gp);
            const auto device = captureRpcHandlerSource(secrMcDevIdHandler.function, secrMcDevIdHandler.gp);
            const int tid = kernel.currentThreadId();
            if (!command || !device || !kernel.isCurrentThreadCpu(cpu) || intrman.interruptContextActive() ||
                secrAuthFrames.contains(tid) || secrAuthFrames.size() >= 16u)
                throw research::UnimplementedService("SECRMAN6: callback/continuation unavailable");
            const auto &module = modules.at(command->moduleId);
            static constexpr std::array<uint8_t, 32> mcservSha{
                0x50,0x06,0xb0,0xdd,0x65,0x0f,0xa4,0x16,0xd0,0x3a,0x55,0x9b,0xc8,0xe3,0xba,0xe8,
                0xa7,0xae,0x95,0xbe,0x81,0xf3,0xe4,0xf3,0xfd,0x9b,0xd5,0x24,0xfa,0x27,0xe0,0x00};
            const auto server = rpc.serverSource(0x80000400u);
            const bool serverGp = server && kernel.activeRpcQueue(cpu) && cpu.gpr[28] == server->gp &&
                rpc.hasSourceBoundServer(0x80000400u, mcservSha, *this);
            if (cpu.gpr[4] < 2u || cpu.gpr[4] > 3u || cpu.gpr[5] != 0u ||
                cpu.gpr[6] != ((cpu.gpr[4] & 1u) << 3u) + cpu.gpr[5] ||
                command->function != module.base + 0x3ACCu || device->function != module.base + 0x3B04u ||
                (cpu.gpr[28] != module.gp && !serverGp) || cpu.gpr[31] != module.base + 0x3688u ||
                cpu.pc != module.base + 0x11C18u)
                throw research::UnimplementedService("SECRMAN6: unbound Original MCMAN caller/arguments");
            constexpr uint32_t frameBytes = 224u;
            kernel.requireCurrentStack(cpu, frameBytes + 16u, 256u);
            SecrAuthFrame frame;
            frame.generation = kernel.generation(); frame.deadline = totalCycles + 2u * kIopClockHz;
            frame.caller = cpu; frame.commandSource = *command; frame.deviceSource = *device;
            frame.stack = (physicalAddress(cpu.gpr[29]) - frameBytes) & ~15u;
            frame.port = cpu.gpr[4]; frame.slot = cpu.gpr[5]; frame.cnum = cpu.gpr[6];
            requireSecrAuthOwner(cpu, frame);
            if (!memory.zeroRam(frame.stack, frameBytes))
                throw research::UnimplementedService("SECRMAN6: owned temporary frame unavailable");
            secrAuthFrames.emplace(tid, std::move(frame));
            cpu.pc = kSecrAuthReturn; cpu.branchPending = false; cpu.pendingLoad = false;
            return ImportDisposition::JumpToGuest;
        }

        void finishSecrAuth(CpuState &cpu, SecrAuthFrame &frame, uint32_t result)
        {
            requireSecrAuthOwner(cpu, frame);
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            std::ostringstream text;
            text << "[SECRMAN6] return=" << result << " owner=" << kernel.currentThreadId()
                 << " card=" << frame.cardCalls << " scmd=" << frame.mechaCalls
                 << " delays2ms=" << frame.delayCalls;
            log(LogLevel::Info, text.str());
#endif
            const auto cop0 = cpu.cop0; const auto hi = cpu.hi, lo = cpu.lo;
            cpu = frame.caller; cpu.cop0 = cop0; cpu.hi = hi; cpu.lo = lo;
            cpu.gpr[2] = result; cpu.pc = cpu.gpr[31]; cpu.branchPending = false; cpu.pendingLoad = false;
            secrAuthFrames.erase(kernel.currentThreadId());
        }

        void issueSecrCard(CpuState &cpu, SecrAuthFrame &frame, SecrStep operation)
        {
            const bool longPacket = operation.operation == SecrOperation::Read || operation.operation == SecrOperation::Write;
            const uint32_t length = longPacket ? 14u : 5u;
            const uint32_t packet = frame.stack + 16u, tx = frame.stack + 176u, rx = frame.stack + 192u;
            if (!memory.zeroRam(packet, 192u))
                throw research::UnimplementedService("SECRMAN6: transfer frame no longer owned");
            memory.write32(packet + 4u + frame.port * 4u, 0xFF060505u);
            memory.write32(packet + 20u + frame.port * 4u, 0x0003FFFFu);
            memory.write32(packet + 40u, (frame.port & 3u) | (longPacket ? 0x00380E40u : 0x00140540u));
            memory.write32(packet + 108u, length); memory.write32(packet + 112u, length);
            memory.write32(packet + 116u, tx); memory.write32(packet + 120u, rx);
            memory.write8(tx, 0x81u); memory.write8(tx + 1u, operation.command);
            memory.write8(tx + 2u, operation.subcommand);
            if (operation.operation == SecrOperation::Write)
            {
                uint8_t checksum = 0u;
                for (unsigned i = 0u; i < 8u; ++i)
                {
                    const auto value = frame.buffers.at(operation.buffer)[7u-i];
                    memory.write8(tx + 3u + i, value); checksum ^= value;
                }
                memory.write8(tx + 11u, checksum);
            }
            frame.pending = operation; frame.cardPending = true; ++frame.cardCalls;
            cpu.pc = frame.commandSource.function; cpu.gpr[4] = frame.port; cpu.gpr[5] = frame.slot;
            cpu.gpr[6] = packet; cpu.gpr[28] = frame.commandSource.gp;
            cpu.gpr[29] = frame.stack; cpu.gpr[31] = kSecrAuthReturn;
            cpu.branchPending = false; cpu.pendingLoad = false;
        }

        bool completeSecrCard(const CpuState &cpu, SecrAuthFrame &frame)
        {
            const auto operation = frame.pending;
            const uint32_t packet = frame.stack + 16u, rx = frame.stack + 192u;
            if (cpu.gpr[29] != frame.stack || cpu.gpr[28] != frame.commandSource.gp ||
                memory.read32(packet + 116u) != frame.stack + 176u || memory.read32(packet + 120u) != rx)
                throw research::UnimplementedService("SECRMAN6: callback changed transfer ABI/frame");
            bool good = cpu.gpr[2] != 0u && (memory.read32(packet) & 0xE000u) == 0u;
            const bool write = operation.operation == SecrOperation::Write;
            const bool read = operation.operation == SecrOperation::Read;
            good = good && memory.read8(rx + (write ? 12u : 3u)) == 0x2Bu &&
                memory.read8(rx + ((write || read) ? 13u : 4u)) != 0x66u;
            if (read && good)
            {
                uint8_t checksum = 0u;
                for (unsigned i = 0u; i < 8u; ++i) checksum ^= memory.read8(rx + 4u + i);
                good = checksum == memory.read8(rx + 12u);
                if (good)
                    for (unsigned i = 0u; i < 8u; ++i)
                        frame.buffers.at(operation.buffer)[7u-i] = memory.read8(rx + 4u + i);
            }
            frame.cardPending = false;
            return good;
        }

        void issueSecrMecha(CpuState &cpu, SecrAuthFrame &frame, uint8_t command)
        {
            // Primary PCSX2 da6bae1050 CDVD.cpp Card-auth data-mode replies.
            // This virtual device contract does not cover KELF/header mode.
            static constexpr std::array<uint8_t, 12> reply84{
                0x21,0xdc,0x31,0x96,0xce,0x72,0xe0,0xc8,0x69,0xda,0x34,0x9b};
            static constexpr std::array<uint8_t, 12> reply85{
                0xeb,0x01,0xc7,0xa9,0x3f,0x9c,0x5b,0x19,0x31,0xa0,0xb3,0xa3};
            std::array<uint8_t, 16> input{}; uint32_t inputSize = 0u;
            frame.mechaCommand = command; frame.mechaTransport = 1u;
            frame.mechaReply = {}; frame.mechaReplySize = 1u;
            switch (command)
            {
            case 0x80u: case 0x81u: input[0] = static_cast<uint8_t>(frame.cnum); inputSize = 1u; break;
            case 0x82u: case 0x86u:
            {
                const unsigned first = command == 0x82u ? 0u : 6u;
                std::copy(frame.buffers[first].begin(), frame.buffers[first].end(), input.begin());
                std::copy(frame.buffers[first+1u].begin(), frame.buffers[first+1u].end(), input.begin()+8u);
                inputSize = 16u; break;
            }
            case 0x83u: case 0x87u:
            {
                const unsigned buffer = command == 0x83u ? 2u : 8u;
                std::copy(frame.buffers[buffer].begin(), frame.buffers[buffer].end(), input.begin());
                inputSize = 8u; break;
            }
            case 0x84u:
                std::copy(reply84.begin(), reply84.end(), frame.mechaReply.begin()+1u);
                frame.mechaReplySize = 13u; break;
            case 0x85u:
                std::copy(reply85.begin(), reply85.end(), frame.mechaReply.begin()+1u);
                frame.mechaReplySize = 13u; break;
            case 0x88u: case 0x8Fu: break;
            default: throw research::UnimplementedService("SECRMAN6: unsupported virtual Mechacon command");
            }
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            std::ostringstream text;
            text << "[SECRMAN6] scmd=0x" << std::hex << unsigned(command) << " input=";
            for (uint32_t i = 0u; i < inputSize; ++i)
                text << " " << std::hex << unsigned(input[i]);
            text << " status=0 delay_us=2000 owner=" << std::dec << kernel.currentThreadId()
                 << " cycle=" << totalCycles;
            log(LogLevel::Info, text.str());
#endif
            ++frame.mechaCalls; ++frame.delayCalls; frame.delayPending = true;
            cpu.pc = kSecrAuthReturn; cpu.gpr[31] = kSecrAuthReturn;
            cpu.gpr[29] = frame.stack; cpu.gpr[4] = 2000u;
            cpu.branchPending = false; cpu.pendingLoad = false;
            if (!kernel.dispatchThreadImport(33u, cpu, totalCycles) || !cpu.yielded)
                throw research::UnimplementedService("SECRMAN6: real owner DelayThread unavailable");
        }

        static SecrMechaResult completeSecrMecha(SecrAuthFrame &frame)
        {
            if (frame.mechaTransport == 0u) return SecrMechaResult::Bad;
            if (frame.mechaCommand == 0x8Fu && frame.mechaReply[0] == 1u) return SecrMechaResult::Busy;
            if (frame.mechaReply[0] != 0u) return SecrMechaResult::Bad;
            const bool challenge = frame.mechaCommand == 0x84u || frame.mechaCommand == 0x85u;
            if (frame.mechaReplySize != (challenge ? 13u : 1u))
                throw research::UnimplementedService("SECRMAN6: virtual Mechacon reply length");
            if (frame.mechaCommand == 0x84u)
            {
                std::copy_n(frame.mechaReply.begin()+1u, 8u, frame.buffers[3].begin());
                std::copy_n(frame.mechaReply.begin()+9u, 4u, frame.buffers[4].begin());
            }
            if (frame.mechaCommand == 0x85u)
            {
                std::copy_n(frame.mechaReply.begin()+1u, 4u, frame.buffers[4].begin()+4u);
                std::copy_n(frame.mechaReply.begin()+5u, 8u, frame.buffers[5].begin());
            }
            return SecrMechaResult::Good;
        }

        static unsigned secrFailureCleanup(size_t step)
        {
            return step < 2u ? 0u : step < 5u ? 1u : 2u;
        }

        bool failSecrAuthStep(CpuState &cpu, SecrAuthFrame &frame)
        {
            const auto resets = secrFailureCleanup(frame.step);
            if (resets == 0u) { finishSecrAuth(cpu, frame, 0u); return false; }
            frame.cleanup = true; frame.cleanupMecha = resets == 2u;
            return true;
        }

        bool stepSecrAuth(CpuState &cpu)
        {
            const auto found = secrAuthFrames.find(kernel.currentThreadId());
            if (found == secrAuthFrames.end())
                throw research::UnimplementedService("SECRMAN6: foreign return sentinel");
            auto &frame = found->second; requireSecrAuthOwner(cpu, frame);
            if (frame.cardPending)
            {
                const bool good = completeSecrCard(cpu, frame);
                if (frame.cleanup) frame.cleanupCardDone = true;
                else if (good) ++frame.step;
                else if (!failSecrAuthStep(cpu, frame)) return true;
            }
            if (frame.delayPending)
            {
                frame.delayPending = false;
                if (frame.cleanup) { finishSecrAuth(cpu, frame, 0u); return true; }
                const auto result = completeSecrMecha(frame);
                if (result == SecrMechaResult::Good) ++frame.step;
                else if (result == SecrMechaResult::Bad && !failSecrAuthStep(cpu, frame)) return true;
            }
            if (frame.cleanup)
            {
                if (!frame.cleanupCardDone) issueSecrCard(cpu, frame, {SecrOperation::Card,0xF3,0,0});
                else if (frame.cleanupMecha) issueSecrMecha(cpu, frame, 0x80u);
                else finishSecrAuth(cpu, frame, 0u);
            }
            else if (frame.step == kSecrSteps.size()) finishSecrAuth(cpu, frame, 1u);
            else
            {
                const auto operation = kSecrSteps[frame.step];
                if (operation.operation == SecrOperation::Mecha) issueSecrMecha(cpu, frame, operation.command);
                else issueSecrCard(cpu, frame, operation);
            }
            return true;
        }

        bool step(CpuState &cpu)
        {
            if (scanMeasurement.enabled)
                ++scanMeasurement.stepCalls;
            kernel.requireNoExpiredAlarm(totalCycles);
            rpc.requirePendingBudget(totalCycles, kernel.generation());
            kernel.accountRpcInstruction(cpu, totalCycles);
            if (const auto auth = secrAuthFrames.find(kernel.currentThreadId()); auth != secrAuthFrames.end() && kernel.isCurrentThreadCpu(cpu))
            {
                if (totalCycles > auth->second.deadline || auth->second.instructionsLeft == 0u)
                    throw research::UnimplementedService("SECRMAN6: bounded continuation expired");
                --auth->second.instructionsLeft;
            }
            if (cpu.pc == kSecrAuthReturn)
            {
                const bool running = stepSecrAuth(cpu);
                ++totalInstructions; ++totalCycles; advanceSpu2();
                return running;
            }
            accountNativeModuleInstruction(cpu);
            if (moduleService.entry != 0u && (cpu.pc == moduleService.entry || cpu.pc == moduleService.entry + 8u))
                return stepNativeModuleService(cpu);
            if (cpu.pc == kModuleStartReturnSentinel)
            {
                finishModuleStart(cpu);
                return true;
            }
            if (cpu.pc == kRpcReturnSentinel)
            {
                const auto queue = kernel.activeRpcQueue(cpu);
                if (!queue || !kernel.isCurrentThreadCpu(cpu) || cpu.exception ||
                    (moduleStartContinuations.contains(kernel.currentThreadId()) &&
                     !moduleStartContinuations.at(kernel.currentThreadId()).empty()))
                    throw research::UnimplementedService("SIF queue: handler return has foreign CPU or unfinished module entry");
                rpc.completeQueuedCall(*queue, cpu, *this);
                kernel.finishRpcCall(*queue, cpu);
                return false;
            }
            if (cpu.stopped)
                return false;
            if (cpu.pc == kThreadReturnSentinel || cpu.pc == kCallReturnSentinel)
            {
                cpu.stopped = true;
                return false;
            }
            if (physicalAddress(cpu.pc) >= kRamSize)
            {
                std::ostringstream out;
                out << "[IOP] execution outside RAM pc=0x" << std::hex << cpu.pc;
                log(LogLevel::Error, out.str());
                cpu.stopped = true;
                return false;
            }
            if (checkInterrupt(cpu))
                return true;

            if (const auto import = imports.decode(cpu.pc))
            {
                // Preserve the actual import entry ABI before any HLE
                // service changes registers or uses a local argument snapshot.
                const std::array<uint32_t, 8> entry{
                    cpu.pc, cpu.gpr[31], cpu.gpr[4], cpu.gpr[5], cpu.gpr[6], cpu.gpr[7],
                    cpu.gpr[29], cpu.gpr[28]};
                const int entryOwner = kernel.currentThreadId();
                ImportDisposition disposition = ImportDisposition::Missing;
                try
                {
                    disposition = dispatchImport(*import, cpu);
                }
                catch (const research::UnimplementedService &failure)
                {
                    std::ostringstream detail;
                    detail << "IOP import failure library=" << import->library
                           << " ordinal=" << std::dec << import->ordinal
                           << " version=0x" << std::hex << import->version
                           << " pc=0x" << entry[0] << " ra=0x" << entry[1]
                           << " a0=0x" << entry[2] << " a1=0x" << entry[3]
                           << " a2=0x" << entry[4] << " a3=0x" << entry[5]
                           << " sp=0x" << entry[6] << " gp=0x" << entry[7]
                           << " owner=" << std::dec << entryOwner
                           << " cause=" << failure.what();
                    throw research::UnimplementedService(detail.str());
                }
                if (disposition == ImportDisposition::Missing && research::strictUnimplemented)
                {
                    std::ostringstream message;
                    message << "Strict research: unimplemented IOP import library=" << import->library
                            << " ordinal=" << std::dec << import->ordinal
                            << " version=0x" << std::hex << import->version
                            << " pc=0x" << entry[0] << " ra=0x" << entry[1]
                            << " a0=0x" << entry[2] << " a1=0x" << entry[3]
                            << " a2=0x" << entry[4] << " a3=0x" << entry[5]
                            << " sp=0x" << entry[6] << " gp=0x" << entry[7]
                            << " owner=" << std::dec << entryOwner;
                    throw research::UnimplementedService(message.str());
                }
                ++totalInstructions;
                ++totalCycles;
                advanceSpu2();
                if (disposition == ImportDisposition::JumpToGuest || disposition == ImportDisposition::SuspendedImport)
                    return true;
                cpu.pc = cpu.gpr[31];
                cpu.branchPending = false;
                return !cpu.stopped;
            }

            const bool running = cpuCore.executeInstruction(cpu);
            schedulePendingDma();
            ++totalInstructions;
            ++totalCycles;
            advanceSpu2();
            return running;
        }

        uint32_t runCpu(CpuState &cpu, uint32_t instructionBudget)
        {
            const IopThreadScanScope scanScope{scanMeasurement};
            measurement.onCpuRun();
            struct ActiveCpuGuard
            {
                CpuState *&active;
                CpuState *previous;
                ~ActiveCpuGuard() { active = previous; }
            };
            const ActiveCpuGuard activeGuard{activeCpu, activeCpu};
            activeCpu = &cpu;
            // A queued RPC remains a raw contract across every scheduler slice.
            std::optional<IopMemory::RawRpcCallGuard> rawContext;
            const auto queue = kernel.activeRpcQueue(cpu);
            const bool nativeModuleContext = isNativeModuleServiceCpu(cpu);
            if (queue || nativeModuleContext)
                rawContext.emplace(memory);
            const uint64_t start = totalInstructions;
            try
            {
            while (!cpu.stopped && !cpu.yielded && totalInstructions - start < instructionBudget)
            {
                if (!step(cpu))
                    break;
                servicePendingMcAlarm();
                servicePendingSio2Interrupt();
                servicePendingSpu2Interrupts();
                if (!servicingDmaInterrupts && !pendingDmaInterrupts.empty())
                    servicePendingDmaInterrupts();
                if (!servicingGuestCallbacks && !pendingGuestCallbacks.empty())
                    servicePendingGuestCallbacks();
                if (!intrman.interruptContextActive())
                    kernel.irqExitCheckpoint(cpu);
            }
            kernel.requireNoExpiredAlarm(totalCycles);
            return static_cast<uint32_t>(totalInstructions - start);
            }
            catch (const research::UnimplementedService &failure)
            {
                if (queue)
                {
                    const auto frames = moduleStartContinuations.find(kernel.currentThreadId());
                    if (frames != moduleStartContinuations.end())
                        for (const auto &frame : frames->second)
                            if (modules.contains(frame.moduleId))
                                modules.at(frame.moduleId).startState = IopModuleStartState::Failed;
                    throw research::UnimplementedService("SIF queued RPC failure " + rpc.pendingCallDescription(*queue) +
                        " cause=" + failure.what());
                }
                if (nativeModuleContext && moduleService.activeCaller)
                {
                    std::ostringstream detail;
                    detail << "Native MODLOAD service failure "
                           << moduleSubmissions.at(*moduleService.activeCaller).description
                           << " owner=" << kernel.currentThreadId()
                           << " pc=0x" << std::hex << cpu.pc << " ra=0x" << cpu.gpr[31]
                           << " sp=0x" << cpu.gpr[29] << " gp=0x" << cpu.gpr[28]
                           << " a0=0x" << cpu.gpr[4] << " a1=0x" << cpu.gpr[5]
                           << " a2=0x" << cpu.gpr[6] << " a3=0x" << cpu.gpr[7]
                           << " cause=" << failure.what();
                    throw research::UnimplementedService(detail.str());
                }
                throw;
            }
        }

        uint32_t callFunction(uint32_t address,
                              uint32_t a0,
                              uint32_t a1,
                              uint32_t a2,
                              uint32_t a3,
                              uint32_t gp,
                              uint32_t budget = kMaxCallInstructions,
                              uint32_t moduleEntryStack = 0u,
                              bool requireReturn = false)
        {
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            if (depth < kCallStackCapacity)
            {
                const uint32_t stackTop = kCallStackLimit - depth * kCallStackSize;
                cpu.gpr[29] = stackTop - 32u;
            }
            else if (activeCpu && activeCpu->gpr[29] > kCallStackBase + kStackGuardBytes)
            {
                // Extremely deep re-entrancy borrows unused space below the
                // suspended caller's live frame. Stack growth remains away
                // from the caller, so its saved registers stay intact.
                cpu.gpr[29] = (activeCpu->gpr[29] - kStackGuardBytes) & ~15u;
            }
            else
            {
                cpu.gpr[29] = kCallStackBase - 32u;
            }
            if (moduleEntryStack != 0u)
                cpu.gpr[29] = moduleEntryStack;
            cpu.gpr[31] = kCallReturnSentinel;
#if defined(PS2X_SOL1_MODULE_ENTRY_PROBE) && PS2X_SOL1_MODULE_ENTRY_PROBE
            if (moduleEntryStack != 0u)
                sol1ObserveModuleEntry(memory, cpu);
#endif
            runCpu(cpu, budget);
            if (requireReturn && (cpu.pc != kCallReturnSentinel || cpu.exception))
                throw research::UnimplementedService("IOP bounded call: function did not return before yield/budget/exception");
            if (moduleEntryStack != 0u && (cpu.pc != kCallReturnSentinel || cpu.exception))
                throw research::UnimplementedService("MODLOAD8: module entry did not reach its real return sentinel");
            return cpu.gpr[2];
        }

        bool ownsGuestFunction(uint32_t address) const noexcept override
        {
            const uint32_t physical = IopMemory::physicalAddress(address);
            for (const auto &[id, module] : modules)
            {
                (void)id;
                if (physical >= module.base && static_cast<uint64_t>(physical) + 4u <=
                                                static_cast<uint64_t>(module.base) + module.size)
                    return memory.ownsRamRange(address, 4u);
            }
            return false;
        }

        std::optional<RpcHandlerSource> captureRpcHandlerSource(uint32_t address,
                                                                  uint32_t gp) const noexcept override
        {
            const uint32_t physical = IopMemory::physicalAddress(address);
            if ((address & 3u) != 0u || physical > IopMemory::RamSize - 4u ||
                (address != physical && address != (physical | 0x80000000u) &&
                 address != (physical | 0xA0000000u)))
                return std::nullopt;
            for (const auto &[id, module] : modules)
            {
                if (module.loadGeneration != kernel.generation() || !module.relocationsComplete ||
                    module.gp != gp || module.startState == IopModuleStartState::Failed ||
                    module.startState == IopModuleStartState::NonResident)
                    continue;
                for (const auto &range : module.executableRanges)
                    if (physical >= range.address && static_cast<uint64_t>(physical) + 4u <=
                        static_cast<uint64_t>(range.address) + range.size && memory.ownsRamRange(address, 4u))
                    {
                        // A later fixed-address load may overwrite this image.
                        // A source identity must never select an older matching
                        // GP/hash when another live module owns the same bytes.
                        for (const auto &[otherId, other] : modules)
                        {
                            if (otherId == id || other.loadGeneration != kernel.generation())
                                continue;
                            const auto overlaps = [&](const IopImageRange &otherRange) {
                                return static_cast<uint64_t>(physical) <
                                    static_cast<uint64_t>(otherRange.address) + otherRange.size &&
                                    static_cast<uint64_t>(otherRange.address) < static_cast<uint64_t>(physical) + 4u;
                            };
                            if (std::any_of(other.loadRanges.begin(), other.loadRanges.end(), overlaps) ||
                                std::any_of(other.sectionRanges.begin(), other.sectionRanges.end(), overlaps))
                                return std::nullopt;
                        }
                        return RpcHandlerSource{id, module.loadGeneration, module.inputBytes,
                            module.inputSha256, address, gp, module.startState};
                    }
            }
            return std::nullopt;
        }

        bool validateRpcHandlerSource(const RpcHandlerSource &source,
            const std::array<uint8_t, 32> &expectedInputSha256) const noexcept override
        {
            const auto owner = modules.find(source.moduleId);
            if (owner == modules.end() || owner->second.startState != IopModuleStartState::Resident ||
                !owner->second.resident || source.generation != kernel.generation() ||
                source.inputSha256 != expectedInputSha256)
                return false;
            const auto current = captureRpcHandlerSource(source.function, source.gp);
            return current && current->moduleId == source.moduleId && current->generation == source.generation &&
                current->inputBytes == source.inputBytes && current->inputSha256 == source.inputSha256;
        }

        uint64_t enqueueRegisteredRpcCall(uint32_t queue, uint32_t function, uint32_t fno,
                                      uint32_t buffer, uint32_t bytes, uint32_t gp) override
        {
            if (totalCycles > std::numeric_limits<uint64_t>::max() - kIopClockHz)
                throw research::UnimplementedService("SIF queue: research cycle budget overflow");
            // Bounded research limit, not an emulated hardware timer contract.
            // Original GetInfo reads the copied card and scans its FAT; the
            // observed present-card path exceeds the old absent-only100k bound.
            // Only this already admitted, source-bound48B worker gets more
            // instructions. Bounded read-only directory/file methods also exceed100k.
            // Their existing one-second deadline is unchanged.
            constexpr std::array<uint8_t, 32> mcservSha{
                0x50,0x06,0xb0,0xdd,0x65,0x0f,0xa4,0x16,0xd0,0x3a,0x55,0x9b,0xc8,0xe3,0xba,0xe8,
                0xa7,0xae,0x95,0xbe,0x81,0xf3,0xe4,0xf3,0xfd,0x9b,0xd5,0x24,0xfa,0x27,0xe0,0x00};
            const auto server = rpc.serverSource(0x80000400u);
            const bool originalMcRead = (((fno == 1u || fno == 3u || fno == 5u || fno == 6u) && bytes == 48u) ||
                ((fno == 2u || fno == 13u) && bytes == 1044u)) && server &&
                server->function == function && server->gp == gp &&
                rpc.hasSourceBoundServer(0x80000400u, mcservSha, *this);
            const auto *cardHost = dynamic_cast<IopSio2MemoryCardHost *>(&host);
            const bool originalMcWrite = originalMcRead && (fno == 2u || fno == 3u || fno == 6u) &&
                cardHost && cardHost->sio2MemoryCardWritable(0u, 0u);
            kernel.enqueueRpcCall(queue, function, fno, buffer, bytes, gp,
                originalMcWrite ? 8000000u : originalMcRead ? 2000000u : 100000u, totalCycles + kIopClockHz);
            return totalCycles + kIopClockHz;
        }

        bool isNativeModuleServiceCpu(const CpuState &cpu) const noexcept
        {
            return moduleService.threadId != 0 && kernel.currentThreadId() == moduleService.threadId &&
                kernel.isCurrentThreadCpu(cpu);
        }

        void ensureNativeModuleService()
        {
            if (moduleService.threadId != 0)
            {
                if (moduleService.generation != kernel.generation())
                    throw research::UnimplementedService("Native MODLOAD: stale service generation");
                return;
            }
            const auto descriptor = memory.allocate(24u, 16u);
            const auto entry = memory.allocate(16u, 16u);
            if (!descriptor || !entry)
                throw research::UnimplementedService("Native MODLOAD: service allocation failed");
            const std::array<uint32_t, 4> marker{0x0000000Du, 0u, 0x0000000Du, 0u};
            const std::array<uint32_t, 6> thread{0x02000000u, 0u, entry, 0x1000u, 8u, 0u};
            if (!memory.writeRam(entry, marker.data(), sizeof(marker)) || !memory.writeRam(descriptor, thread.data(), sizeof(thread)))
                throw research::UnimplementedService("Native MODLOAD: service descriptor outside RAM");
            // This native dispatch GP/entry is a host-defined L1 ABI, NOT an
            // invented relocated Original-MODLOAD GP/PC. No guest dispatcher
            // executes with it. Only _start uses the original child GP/Info.
            CpuState native{}; native.gpr[4] = descriptor; native.gpr[28] = 0u;
            if (!kernel.dispatchThreadImport(4u, native, totalCycles) || static_cast<int32_t>(native.gpr[2]) <= 0)
                throw research::UnimplementedService("Native MODLOAD: CreateThread failed");
            moduleService.threadId = static_cast<int>(native.gpr[2]);
            kernel.markNativeServiceThread(moduleService.threadId);
            const auto *created = kernel.threadStateForNative(moduleService.threadId);
            std::vector<uint8_t> fill(created->stackSize - 48u, 0xFFu);
            if (!memory.writeRam(created->stackBase, fill.data(), fill.size()))
                throw research::UnimplementedService("Native MODLOAD: original Create stack fill failed");
            moduleService.entry = entry;
            moduleService.generation = kernel.generation();
            const std::array<uint32_t, 4> semaphore{0u, 0u, 1u, 1u};
            if (!memory.writeRam(descriptor, semaphore.data(), sizeof(semaphore)))
                throw research::UnimplementedService("Native MODLOAD: semaphore descriptor unavailable");
            native = {}; native.gpr[4] = descriptor;
            if (!kernel.dispatchSemaphoreImport(4u, native) || static_cast<int32_t>(native.gpr[2]) <= 0)
                throw research::UnimplementedService("Native MODLOAD: CreateSema failed");
            moduleService.semaphore = static_cast<int>(native.gpr[2]);
            moduleService.event = kernel.createInternalEventFlag(0u, 0u, 0u);
            if (moduleService.event <= 0)
                throw research::UnimplementedService("Native MODLOAD: CreateEventFlag failed");
        }

        void accountNativeModuleInstruction(const CpuState &cpu)
        {
            if (!isNativeModuleServiceCpu(cpu))
                return;
            if (moduleService.generation != kernel.generation() || !moduleService.activeCaller ||
                !moduleSubmissions.contains(*moduleService.activeCaller))
                throw research::UnimplementedService("Native MODLOAD: no inherited caller context");
            auto &job = moduleSubmissions.at(*moduleService.activeCaller);
            if (job.generation != kernel.generation() || job.instructionsLeft == 0u ||
                !validateRpcHandlerSource(job.source, job.source.inputSha256))
                throw research::UnimplementedService("Native MODLOAD: stale source/generation or instruction budget: " + job.description);
            const uint32_t pc = physicalAddress(cpu.pc);
            if (cpu.pc != moduleService.entry && cpu.pc != moduleService.entry + 8u &&
                cpu.pc != kModuleStartReturnSentinel && cpu.pc != kThreadReturnSentinel)
            {
                bool executable = false;
                for (const auto &[id, module] : modules)
                    if (module.loadGeneration == kernel.generation() && module.startState != IopModuleStartState::Failed &&
                        module.startState != IopModuleStartState::NonResident)
                        for (const auto &range : module.executableRanges)
                            executable |= (cpu.pc & 3u) == 0u && pc >= range.address &&
                                static_cast<uint64_t>(pc) + 4u <= static_cast<uint64_t>(range.address) + range.size;
                if (!executable || !memory.ownsRamRange(pc, 4u))
                    throw research::UnimplementedService("Native MODLOAD: guest PC left loaded executable text: " + job.description);
            }
            --job.instructionsLeft;
        }

        ImportDisposition submitNativeModuleStart(CpuState &cpu, uint32_t resultAddress)
        {
            if (!kernel.isCurrentThreadCpu(cpu))
                throw research::UnimplementedService("Native MODLOAD: StartModule requires actual kernel caller CPU");
            if (isNativeModuleServiceCpu(cpu))
            {
                // Original e64's real worker-self branch bypasses serialization
                // and event/P1 completion, retaining the outer module GP.
                const size_t depth = moduleStartContinuations[kernel.currentThreadId()].size();
                const auto result = startLoadedIopModule(static_cast<int32_t>(cpu.gpr[4]), cpu.gpr[5], cpu.gpr[6], cpu.gpr[7], resultAddress, &cpu);
                if (moduleStartContinuations[kernel.currentThreadId()].size() != depth)
                    return ImportDisposition::JumpToGuest;
                cpu.gpr[2] = static_cast<uint32_t>(result);
                return ImportDisposition::Handled;
            }
            if (!kernel.activeRpcQueue(cpu))
                throw research::UnimplementedService("Native MODLOAD: no admitted RPC source/budget context for caller");
            ensureNativeModuleService();
            const int caller = kernel.currentThreadId();
            auto found = moduleSubmissions.find(caller);
            if (found == moduleSubmissions.end())
            {
                const auto source = captureRpcHandlerSource(cpu.pc, cpu.gpr[28]);
                if (!source || !validateRpcHandlerSource(*source, source->inputSha256))
                    throw research::UnimplementedService("Native MODLOAD: caller source/GP binding unavailable");
                ModuleSubmission job;
                job.generation = kernel.generation(); job.source = *source;
                job.moduleId = static_cast<int>(cpu.gpr[4]); job.name = cpu.gpr[5];
                job.argumentSize = cpu.gpr[6]; job.arguments = cpu.gpr[7]; job.resultAddress = resultAddress;
                job.command = memory.allocate(64u, 16u);
                if (!job.command || !memory.zeroRam(job.command, 64u))
                    throw research::UnimplementedService("Native MODLOAD: command allocation failed");
                const std::array<uint32_t, 12> command{1u, static_cast<uint32_t>(job.moduleId), 0u, job.name,
                    0u, job.argumentSize, job.arguments, 0u, 0u, job.resultAddress, job.command + 48u,
                    static_cast<uint32_t>(moduleService.event)};
                if (!memory.writeRam(job.command, command.data(), sizeof(command)))
                    throw research::UnimplementedService("Native MODLOAD: command data unavailable");
                const auto queue = kernel.activeRpcQueue(cpu);
                job.description = queue ? rpc.pendingCallDescription(*queue) : "source-bound IOP caller=" + std::to_string(caller);
                found = moduleSubmissions.emplace(caller, std::move(job)).first;
            }
            ModuleSubmission &job = found->second;
            if (job.generation != kernel.generation() || !validateRpcHandlerSource(job.source, job.source.inputSha256))
                throw research::UnimplementedService("Native MODLOAD: stale caller continuation");
            const auto invoke = [&](uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, const auto &dispatch) {
                const std::array<uint32_t, 4> args{cpu.gpr[4], cpu.gpr[5], cpu.gpr[6], cpu.gpr[7]};
                cpu.gpr[4] = a0; cpu.gpr[5] = a1; cpu.gpr[6] = a2; cpu.gpr[7] = a3;
                if (!dispatch())
                    throw research::UnimplementedService("Native MODLOAD: required kernel operation unavailable");
                const auto result = static_cast<int32_t>(cpu.gpr[2]);
                std::copy(args.begin(), args.end(), cpu.gpr.begin() + 4);
                return result;
            };
            if (job.phase == ModuleSubmission::Phase::Lock)
            {
                if (invoke(moduleService.semaphore, 0u, 0u, 0u, [&] { return kernel.dispatchSemaphoreImport(8u, cpu); }) != 0)
                    throw research::UnimplementedService("Native MODLOAD: serialization wait failed");
                job.phase = ModuleSubmission::Phase::Start;
                if (cpu.yielded)
                    return ImportDisposition::SuspendedImport;
            }
            if (job.phase == ModuleSubmission::Phase::Start)
            {
                if (moduleService.activeCaller)
                    throw research::UnimplementedService("Native MODLOAD: serialized worker is already active");
                const auto *worker = kernel.threadStateForNative(moduleService.threadId);
                if (!worker || worker->state != IopThreadState::Dormant || worker->stackSize != 0x1000u)
                    throw research::UnimplementedService("Native MODLOAD: worker is not Dormant with its source stack");
                const uint32_t frame = worker->stackBase + worker->stackSize - 184u;
                if (!memory.zeroRam(frame, 184u))
                    throw research::UnimplementedService("Native MODLOAD: initial frame unavailable");
                memory.write32(frame + 0x10u, job.command);
                memory.write32(frame + 0x70u, 0u); // Native ABI GP, not Original MODLOAD GP.
                memory.write32(frame + 0x74u, worker->stackBase + worker->stackSize - 32u);
                memory.write32(frame + 0x78u, worker->stackBase + worker->stackSize - 32u);
                memory.write32(frame + 0x7Cu, kThreadReturnSentinel);
                memory.write32(frame + 0x88u, 0x404u | (worker->attr & 8u));
                memory.write32(frame + 0x8Cu, moduleService.entry);
                memory.write32(frame + 0x90u, 1u);
                moduleService.activeCaller = caller;
                if (invoke(moduleService.threadId, job.command, 0u, 0u, [&] { return kernel.dispatchThreadImport(6u, cpu, totalCycles); }) != 0)
                    throw research::UnimplementedService("Native MODLOAD: StartThread failed");
                job.phase = ModuleSubmission::Phase::Event;
                // Start(P8) preempts before WaitEvent. The worker may complete
                // and set the event before this caller resumes here.
                return ImportDisposition::SuspendedImport;
            }
            if (job.phase == ModuleSubmission::Phase::Event)
            {
                if (invoke(moduleService.event, 1u, 0x11u, job.command + 52u,
                    [&] { return kernel.dispatchEventImport(10u, cpu); }) != 0)
                    throw research::UnimplementedService("Native MODLOAD: completion event wait failed");
                job.phase = ModuleSubmission::Phase::Release;
#if defined(PS2X_RESEARCH_PRIVATE_IO)
                log(LogLevel::Info, cpu.yielded ? "[IOP-MODLOAD] caller event_wait" : "[IOP-MODLOAD] caller event_ready_clear");
#endif
                if (cpu.yielded)
                    return ImportDisposition::SuspendedImport;
            }
            if (!job.completed || memory.read32(job.command + 52u) != 1u ||
                moduleService.activeCaller != caller)
                throw research::UnimplementedService("Native MODLOAD: premature/spurious completion event");
            const auto *worker = kernel.threadStateForNative(moduleService.threadId);
            if (!worker || worker->state != IopThreadState::Dormant)
                throw research::UnimplementedService("Native MODLOAD: caller resumed before worker returned");
            const uint32_t result = memory.read32(job.command + 48u);
            moduleService.activeCaller.reset();
            if (invoke(moduleService.semaphore, 0u, 0u, 0u, [&] { return kernel.dispatchSemaphoreImport(6u, cpu); }) != 0)
                throw research::UnimplementedService("Native MODLOAD: serialization release failed");
            (void)memory.freeAllocation(job.command);
            moduleSubmissions.erase(found);
            cpu.gpr[2] = result;
            return ImportDisposition::Handled;
        }

        bool stepNativeModuleService(CpuState &cpu)
        {
            if (!isNativeModuleServiceCpu(cpu) || !moduleService.activeCaller ||
                memory.read32(cpu.pc) != 0x0000000Du)
                throw research::UnimplementedService("Native MODLOAD: foreign CPU/native entry marker");
            auto &job = moduleSubmissions.at(*moduleService.activeCaller);
            const std::array<uint32_t, 12> expected{1u, static_cast<uint32_t>(job.moduleId), 0u, job.name,
                0u, job.argumentSize, job.arguments, 0u, 0u, job.resultAddress, job.command + 48u,
                static_cast<uint32_t>(moduleService.event)};
            std::array<uint32_t, 12> command{};
            if (!memory.ownsRamRange(job.command, 64u) || !memory.readRam(job.command, command.data(), sizeof(command)) || command != expected)
                throw research::UnimplementedService("Native MODLOAD: command ownership/content changed");
            if (cpu.pc == moduleService.entry)
            {
                if (cpu.gpr[4] != job.command || cpu.gpr[28] != 0u || kernel.currentThread()->priority != 8u)
                    throw research::UnimplementedService("Native MODLOAD: wrong native dispatch context");
                const auto result = startLoadedIopModule(job.moduleId, job.name, job.argumentSize,
                    job.arguments, job.resultAddress, &cpu);
                if (cpu.gpr[31] != kModuleStartReturnSentinel)
                {
                    cpu.gpr[2] = static_cast<uint32_t>(result);
                    cpu.pc = moduleService.entry + 8u;
                }
                ++totalInstructions; ++totalCycles; advanceSpu2();
                return true;
            }
            if (!job.completionPrioritySet)
            {
                memory.write32(job.command + 48u, cpu.gpr[2]);
                cpu.gpr[4] = 0u; cpu.gpr[5] = 1u;
                if (!kernel.dispatchThreadImport(14u, cpu, totalCycles) || kernel.currentThread()->priority != 1u)
                    throw research::UnimplementedService("Native MODLOAD: priority1 completion unavailable");
                job.completionPrioritySet = true;
                if (cpu.yielded)
                {
                    ++totalInstructions; ++totalCycles; advanceSpu2();
                    return true;
                }
            }
            job.completed = true;
#if defined(PS2X_RESEARCH_PRIVATE_IO)
            std::ostringstream completed;
            completed << "[IOP-MODLOAD] native_complete worker=" << kernel.currentThreadId()
                      << " priority=" << kernel.currentThread()->priority << " caller=" << *moduleService.activeCaller
                      << " generation=" << kernel.generation();
            log(LogLevel::Info, completed.str());
#endif
            if (!kernel.setInternalEventFlag(moduleService.event, 1u))
                throw research::UnimplementedService("Native MODLOAD: completion event disappeared");
            cpu.gpr[2] = 0u;
            cpu.pc = kThreadReturnSentinel;
            cpu.stopped = true;
            ++totalInstructions; ++totalCycles; advanceSpu2();
            return false;
        }

        void finishModuleStart(CpuState &cpu)
        {
            const int tid = kernel.currentThreadId();
            const auto found = moduleStartContinuations.find(tid);
            if (!isNativeModuleServiceCpu(cpu) || cpu.exception ||
                found == moduleStartContinuations.end() || found->second.empty())
                throw research::UnimplementedService("MODLOAD8: return without actual worker continuation");
            auto &frame = found->second.back();
            const auto moduleIt = modules.find(frame.moduleId);
            if (frame.generation != kernel.generation() || moduleIt == modules.end() ||
                moduleIt->second.loadGeneration != frame.generation ||
                moduleIt->second.startState != IopModuleStartState::Starting)
                throw research::UnimplementedService("MODLOAD8: stale/foreign module return continuation");
            Module &module = moduleIt->second;
            if (!frame.priorityReset)
            {
                frame.returned = cpu.gpr[2];
                cpu.gpr[28] = frame.caller.gpr[28];
                const auto a0 = cpu.gpr[4], a1 = cpu.gpr[5];
                cpu.gpr[4] = 0u; cpu.gpr[5] = 8u;
                if (!kernel.dispatchThreadImport(14u, cpu, totalCycles))
                    throw research::UnimplementedService("Native MODLOAD: priority8 restoration unavailable");
                cpu.gpr[4] = a0; cpu.gpr[5] = a1;
                frame.priorityReset = true;
                // Original always calls ChangePriority, even when already8.
                // An equal/higher ready peer runs before raw result/flags.
                if (cpu.yielded)
                    return;
            }
            const uint32_t returned = frame.returned;
            const uint32_t disposition = returned & 3u;
            if (frame.resultAddress != 0u)
            {
                if (!memory.ownsRamRange(frame.resultAddress, 4u))
                    throw research::UnimplementedService("MODLOAD8: original result owner disappeared");
                memory.write32(frame.resultAddress, returned);
            }
            if (disposition != 0u && disposition != 2u)
            {
                module.startState = IopModuleStartState::NonResident;
                throw research::UnimplementedService("MODLOAD8: nonresident cleanup contract not implemented");
            }
            const uint16_t currentFlags = memory.read16(module.guestInfo + 10u) & 0xFFF0u;
            memory.write16(module.guestInfo + 10u, currentFlags | (disposition == 2u ? 0x13u : 3u));
            module.resident = true;
            module.startState = IopModuleStartState::Resident;
#if defined(PS2X_RESEARCH_PRIVATE_IO)
            std::ostringstream message;
            message << "[IOP-MODULE] {\"event\":\"start_return\",\"id\":" << frame.moduleId
                    << ",\"start_result\":" << static_cast<int32_t>(returned)
                    << ",\"provider_return\":" << frame.moduleId << ",\"flags\":"
                    << memory.read16(module.guestInfo + 10u) << ",\"owner\":" << tid << "}";
            log(LogLevel::Info, message.str());
#endif
            cpu = frame.caller;
            cpu.gpr[2] = static_cast<uint32_t>(frame.moduleId);
            cpu.pc = frame.serviceRoot ? moduleService.entry + 8u : cpu.gpr[31];
            cpu.branchPending = false;
            found->second.pop_back();
        }

        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp) override
        {
            return callFunction(address, a0, a1, a2, a3, gp);
        }

        uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                uint32_t a0,
                                                uint32_t a1,
                                                uint32_t a2,
                                                uint32_t a3,
                                                uint32_t gp,
                                                uint32_t instructionBudget) override
        {
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget, 0u, true);
        }

        uint32_t executeGuestInterruptFunctionWithBudget(uint32_t address,
            uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t gp, uint32_t instructionBudget) override
        {
            const IopIntrman::ContextGuard context{intrman};
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget, 0u, true);
        }

        // Not that good to use exception handling for control flow but will do for now
        void servicePendingMcAlarm()
        {
            const auto &pending = kernel.alarm();
            if (!pending || !pending->interruptCallbackBound || totalCycles < pending->deadline ||
                intrman.interruptContextActive() || memory.interruptControl() == 0u)
                return;
            if (!mcAlarmSource || pending->generation != kernel.generation() ||
                pending->function != mcAlarmSource->function || pending->argument != 0u ||
                !validateRpcHandlerSource(*mcAlarmSource, mcAlarmSource->inputSha256))
                throw research::UnimplementedService("IOP MC alarm: stale/foreign due callback");
            const auto alarm = kernel.takeDueBoundAlarm(totalCycles);
            if (!alarm)
                throw research::UnimplementedService("IOP MC alarm: due node disappeared");
            mcAlarmSource.reset();
            // THREADMAN's timer IRQ is registered in INTRMAN mode1. Its full
            // dispatcher does not change GP; the proven mode1 entry uses
            // ffff0000. The MCMAN callback itself performs iSignalSema and
            // returns0; no direct semaphore mutation or RPC completion here.
            const uint32_t result = executeGuestInterruptFunctionWithBudget(alarm->function,
                alarm->argument, 0u, 0u, 0u, 0xFFFF0000u, 256u);
            if (result != 0u)
                throw research::UnimplementedService("IOP MC alarm: unsupported nonzero rearm interval");
            ++mcAlarmCallbacks;
        }

        void servicePendingSio2Interrupt()
        {
            if (!memory.sio2().interruptPending() || servicingDmaInterrupts ||
                intrman.interruptContextActive() || memory.interruptControl() == 0u ||
                !intrman.interruptReady(17) || (memory.interruptMask() & (1u << 17u)) == 0u)
                return;
            // Remove the accepted line before entering the original guest ISR.
            // The ISR, not this device, sets sio2man's EventFlag 0x2000.
            memory.sio2().acknowledgeInterrupt();
            memory.setInterruptStatus(memory.interruptStatus() & ~(1u << 17u));
            if (!intrman.dispatchInterrupt(17, *this))
                throw research::UnimplementedService("SIO2 L1: ready IRQ17 lost original handler");
        }

        void servicePendingDmaInterrupts()
        {
            if (servicingDmaInterrupts || intrman.interruptContextActive() || pendingDmaInterrupts.empty())
                return;

            servicingDmaInterrupts = true;

            std::vector<int> completed;
            for (auto it = pendingDmaInterrupts.begin(); it != pendingDmaInterrupts.end();)
            {
                if (it->second > totalCycles)
                {
                    ++it;
                    continue;
                }
                completed.push_back(it->first);
                it = pendingDmaInterrupts.erase(it);
            }
            try
            {
                for (const int irq : completed)
                {
                    if (irq == 0x10B || irq == 0x10C)
                    {
                        if (intrman.interruptReady(3))
                            throw research::UnimplementedService("SIO2 DMA: active DMA IRQ owner requires DICR2 provider");
                        memory.completeSio2Dma(static_cast<uint32_t>(irq - 0x100));
                    }
                    else
                        (void)intrman.dispatchInterrupt(irq, *this);
                }
            }
            catch (...)
            {
                servicingDmaInterrupts = false;
                throw;
            }
            servicingDmaInterrupts = false;
        }

        void servicePendingGuestCallbacks()
        {
            if (servicingGuestCallbacks || pendingGuestCallbacks.empty() || intrman.interruptContextActive())
            {
                traceDbcDeferred(servicingGuestCallbacks ? "callback_service_active" : "irq_context_active");
                return;
            }

            std::vector<ScheduledGuestCallback> callbacks;
            for (auto it = pendingGuestCallbacks.begin(); it != pendingGuestCallbacks.end();)
            {
                if (it->first > totalCycles)
                {
                    traceDbcDeferred("deadline_not_reached");
                    break;
                }
                // dbcman submits while CpuSuspendIntr is active. Keep its
                // completion queued until the original CpuResumeIntr and never
                // nest it inside another guest interrupt handler.
                if ((it->second.dbcDmaInterrupt || it->second.sifCmdDmaInterruptSource ||
                     it->second.file3CdReadInterruptSource) &&
                    (memory.interruptControl() == 0u || intrman.interruptContextActive()))
                {
                    if (it->second.dbcDmaInterrupt)
                        traceDbcDeferred("interrupt_control_disabled");
                    ++it;
                    continue;
                }
                callbacks.push_back(it->second);
                it = pendingGuestCallbacks.erase(it);
            }
            if (callbacks.empty())
                return;

            servicingGuestCallbacks = true;
            try
            {
                for (const ScheduledGuestCallback &callback : callbacks)
                {
                    if (callback.file3CdReadInterruptSource)
                    {
                        if (memory.interruptControl() == 0u || intrman.interruptContextActive())
                        {
                            pendingGuestCallbacks.emplace(totalCycles, callback);
                            continue;
                        }
                        const auto &source = *callback.file3CdReadInterruptSource;
                        if (callback.function != source.function || callback.argument != 1u || callback.gp != 0xFFFF0000u ||
                            !validateRpcHandlerSource(source, source.inputSha256))
                            throw research::UnimplementedService("CDVD Read6: stale/foreign original File3 IRQ completion");
                        (void)executeGuestInterruptFunctionWithBudget(callback.function,
                            callback.argument, 0u, 0u, 0u, callback.gp, 1024u);
                        continue;
                    }
                    if (callback.sifCmdDmaInterruptSource)
                    {
                        if (memory.interruptControl() == 0u || intrman.interruptContextActive())
                        {
                            pendingGuestCallbacks.emplace(totalCycles, callback);
                            continue;
                        }
                        const auto &source = *callback.sifCmdDmaInterruptSource;
                        if (callback.function != source.function || callback.argument != 0u || callback.gp != 0xFFFF0000u ||
                            !validateRpcHandlerSource(source, source.inputSha256))
                            throw research::UnimplementedService("SIFCMD28: stale/foreign original File3 IRQ42 completion");
                        (void)executeGuestInterruptFunctionWithBudget(callback.function,
                            callback.argument, 0u, 0u, 0u, callback.gp, 1024u);
                        continue;
                    }
                    if (callback.dbcDmaInterrupt)
                    {
                        // An earlier callback in this batch may have changed
                        // interrupt admission since the queue was collected.
                        if (memory.interruptControl() == 0u || intrman.interruptContextActive())
                        {
                            pendingGuestCallbacks.emplace(totalCycles, callback);
                            traceDbc("callback_requeued", nullptr, callback.researchDbcDmaId, std::nullopt,
                                intrman.interruptContextActive() ? "irq_context_active" : "interrupt_control_disabled");
                            continue;
                        }
                        if (!ownsGuestFunction(callback.function))
                            throw research::UnimplementedService("sifman32: original DBC callback no longer owned");
                        traceDbc("callback_enter", nullptr, callback.researchDbcDmaId);
                        const IopIntrman::ContextGuard context{intrman};
                        const uint32_t returned = executeGuestFunctionWithBudget(callback.function,
                            callback.argument, 0u, 0u, 0u, callback.gp, 1024u);
                        if (dbcTrace.enabled)
                            ++dbcTrace.callbacks;
                        traceDbc("callback_return", nullptr, callback.researchDbcDmaId, returned);
                        continue;
                    }
                    if (callback.function != 0u)
                    {
                        (void)callFunction(callback.function,
                                           callback.argument,
                                           0u,
                                           0u,
                                           0u,
                                           callback.gp,
                                           100000u);
                    }
                }
            }
            catch (...)
            {
                servicingGuestCallbacks = false;
                throw;
            }
            servicingGuestCallbacks = false;
        }

        void servicePendingTimers()
        {
            if (servicingDmaInterrupts || intrman.interruptContextActive())
                return;
            struct ServiceGuard
            {
                bool &active;
                explicit ServiceGuard(bool &value) : active(value) { active = true; }
                ~ServiceGuard() { active = false; }
            } service{servicingDmaInterrupts};
            const IopIntrman::ContextGuard context{intrman};
            timrman.serviceDue(totalCycles, *this);
        }

        void runCycles(uint64_t cycles) noexcept
        {
            const IopThreadScanScope scanScope{scanMeasurement};
            measurement.onCycleRun(cycles);
            struct RunDepthGuard
            {
                uint32_t &depth;
                explicit RunDepthGuard(uint32_t &value) : depth(value) { ++depth; }
                ~RunDepthGuard() { --depth; }
            };
            const RunDepthGuard runGuard{runDepth};
            if (research::hasDeferredFailure())
                return;
            try
            {
                const uint64_t target = totalCycles + cycles;
                kernel.requireNoExpiredAlarm(totalCycles);
                rpc.requirePendingBudget(totalCycles, kernel.generation());
                while (totalCycles < target)
                {
                    if (scanMeasurement.enabled)
                        ++scanMeasurement.schedulerIterations;
                    kernel.requireNoExpiredAlarm(totalCycles);
                    rpc.requirePendingBudget(totalCycles, kernel.generation());
                    advanceSpu2();
                    // Only skip services which cannot do work before target.
                    // Every call re-reads live flags; there is no cached idle
                    // decision for EE transfers or nested calls to invalidate.
                    // Keep SPU2 owner/backwards checks above and at the target.
                    if (researchIdleFastpath && runDepth == 1u && callDepth == 0u && activeCpu == nullptr &&
                        !servicingDmaInterrupts && !servicingGuestCallbacks && !intrman.interruptContextActive() &&
                        !memory.rawRpcCallActive() && !loadcore.callbackDispatchActive() &&
                        !moduleService.activeCaller && moduleSubmissions.empty() &&
                        pendingDmaInterrupts.empty() && pendingSpu2Interrupts.empty() && pendingGuestCallbacks.empty() &&
                        !rpc.hasPendingCalls() && !memory.sio2().interruptPending() && memory.interruptControl() != 0u &&
                        kernel.idleBefore(target) &&
                        std::all_of(moduleStartContinuations.begin(), moduleStartContinuations.end(),
                            [](const auto &entry) { return entry.second.empty(); }) &&
                        kernel.nextAlarmCycle(UINT64_MAX) > target && timrman.nextEventCycle(UINT64_MAX) > target &&
                        ae3::spu2_component::nextDeadline() > target)
                    {
                        ++idleFastpathHits;
                        idleFastpathCycles += target - totalCycles;
                        totalCycles = target;
                        advanceSpu2();
                        break; // Preserve the original final alarm/RPC checks.
                    }
                    servicePendingSio2Interrupt();
                    servicePendingSpu2Interrupts();
                    servicePendingDmaInterrupts();
                    servicePendingGuestCallbacks();
                    servicePendingTimers();
                    servicePendingMcAlarm();
                    // Timer callbacks may have made device IRQs due. Deliver at
                    // this boundary, after both the context and service guard exit.
                    servicePendingSio2Interrupt();
                    servicePendingSpu2Interrupts();
                    servicePendingDmaInterrupts();
                    IopThread *next = kernel.beginNextReady(totalCycles);
                    if (!next)
                    {
                        uint64_t nextWake = rpc.nextPendingDeadline(kernel.nextAlarmCycle(kernel.nextWakeCycle(target)));
                        for (const auto &[irq, completionCycle] : pendingDmaInterrupts)
                            nextWake = std::min(nextWake, completionCycle);
                        if (!pendingGuestCallbacks.empty())
                            nextWake = std::min(nextWake, pendingGuestCallbacks.begin()->first);
                        nextWake = timrman.nextEventCycle(nextWake);
                        nextWake = std::min(nextWake, ae3::spu2_component::nextDeadline());
                        totalCycles = std::max(totalCycles + 1u, std::min(target, nextWake));
                        advanceSpu2();
                        continue;
                    }
                    const uint64_t before = totalCycles;
                    runCpu(next->cpu, static_cast<uint32_t>(std::min<uint64_t>(kDefaultSlice, target - totalCycles)));
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (totalCycles == before)
                    {
                        ++totalCycles;
                        advanceSpu2();
                    }
                }
                kernel.requireNoExpiredAlarm(totalCycles);
                rpc.requirePendingBudget(totalCycles, kernel.generation());
            }
            catch (const IopRebootDiagnostic &)
            {
                research::deferCurrentFailure();
            }
            catch (const research::UnimplementedService &)
            {
                research::deferCurrentFailure();
            }
            catch (...)
            {
                // Runtime scheduling must never throw through EeScheduler::accountCycles().
            }
        }

        int32_t loadOnlyIopImage(std::span<const uint8_t> image)
        {
            // Reserve the original 48-byte ModuleInfo immediately before text.
            // Existing cold-profile entry paths are deliberately not repurposed.
            if (moduleCursor > IopMemory::HeapBase - 48u)
                throw research::UnimplementedService("MODLOAD10: module arena exhausted");
            const auto loaded = IopModuleLoader::load(image, memory, moduleCursor + 48u);
            if (!loaded || !loaded.relocationsComplete || loaded.base < moduleCursor + 48u)
                throw research::UnimplementedService("MODLOAD10: unsupported physical load or relocation");
            moduleCursor = loaded.nextModuleCursor;
            Module module;
            module.id = nextModuleId++;
            module.path = "IOP-buffer";
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;
            module.loadGeneration = kernel.generation();
            module.inputBytes = image.size();
            module.inputSha256 = hashRebootImage(image, IopRebootRequest{});
            module.relocationsComplete = loaded.relocationsComplete;
            module.loadRanges = loaded.loadRanges;
            module.sectionRanges = loaded.sectionRanges;
            module.executableRanges = loaded.executableRanges;
            module.guestInfo = loaded.base - 48u;
            if (!memory.zeroRam(module.guestInfo, 48u))
                throw research::UnimplementedService("MODLOAD10: invalid ModuleInfo range");
            if (loaded.imageModuleInfo != 0xFFFFFFFFu)
            {
                if (!memory.ownsRamRange(loaded.imageModuleInfo, 6u))
                    throw research::UnimplementedService("MODLOAD10: invalid relocated image module info");
                memory.write32(module.guestInfo + 4u, memory.read32(loaded.imageModuleInfo));
                memory.write16(module.guestInfo + 8u, memory.read16(loaded.imageModuleInfo + 4u));
            }
            memory.write16(module.guestInfo + 10u, 1u);
            memory.write32(module.guestInfo + 12u, static_cast<uint32_t>(module.id));
            memory.write32(module.guestInfo + 16u, module.entry);
            memory.write32(module.guestInfo + 20u, module.gp);
            memory.write32(module.guestInfo + 24u, module.base);
            memory.write32(module.guestInfo + 28u, loaded.textSize);
            memory.write32(module.guestInfo + 32u, loaded.dataSize);
            memory.write32(module.guestInfo + 36u, loaded.bssSize);
#if defined(PS2X_RESEARCH_PRIVATE_IO)
            const auto &identity = module.inputSha256;
            std::ostringstream identityLog;
            identityLog << "[IOP-MODULE] {\"event\":\"load\",\"id\":" << module.id
                        << ",\"input_bytes\":" << image.size()
                        << ",\"input_sha256\":\"" << moduleIdentityHex(identity) << "\""
                        << ",\"base\":" << module.base << ",\"size\":" << module.size
                        << ",\"entry\":" << module.entry << ",\"gp\":" << module.gp
                        << ",\"module_info\":" << module.guestInfo
                        << ",\"name_ptr\":" << memory.read32(module.guestInfo + 4u)
                        << ",\"version\":" << memory.read16(module.guestInfo + 8u)
                        << ",\"flags\":" << memory.read16(module.guestInfo + 10u) << "}";
            log(LogLevel::Info, identityLog.str());
#endif
            const int32_t id = module.id;
            modules.emplace(id, std::move(module));
            // No entry execution, exports, threads or callbacks here.
            return id;
        }

        int32_t startLoadedIopModule(int32_t id, uint32_t nameAddress, uint32_t argumentSize,
                                     uint32_t argumentAddress, uint32_t resultAddress, CpuState *ownerCpu = nullptr)
        {
            const auto found = modules.find(id);
            if (found == modules.end())
                return -202; // Original BA4 missing-ID path d1c.
            Module &module = found->second;
            if (module.guestInfo == 0u || (memory.read16(module.guestInfo + 10u) & 15u) != 1u)
                return -206; // Original1198 start-state guard.
            const uint32_t entryGp = memory.read32(module.guestInfo + 20u);
            const bool executableEntry = std::any_of(module.executableRanges.begin(), module.executableRanges.end(), [&](const auto &range) {
                return module.entry >= range.address && static_cast<uint64_t>(module.entry) + 4u <=
                    static_cast<uint64_t>(range.address) + range.size;
            });
            if ((module.entry & 3u) != 0u || !executableEntry || module.loadGeneration != kernel.generation() ||
                entryGp != module.gp || memory.read32(module.guestInfo + 16u) != module.entry)
                throw research::UnimplementedService("MODLOAD8: stale, non-text entry or unbound ModuleInfo GP");
            if (argumentSize > 252u || callDepth >= kCallStackCapacity ||
                (resultAddress != 0u && !memory.ownsRamRange(resultAddress, 4u)))
            {
                std::ostringstream detail;
                detail << "MODLOAD8: unsupported arguments, call depth or result range"
                       << " argument_bytes=" << argumentSize << " call_depth=" << callDepth
                       << " result=0x" << std::hex << resultAddress << std::dec
                       << " result_owned=" << (resultAddress == 0u || memory.ownsRamRange(resultAddress, 4u));
                throw research::UnimplementedService(detail.str());
            }
            const std::string name = memory.readString(nameAddress, 256u);
            if (name.size() == 256u || !memory.ownsRamRange(nameAddress, name.size() + 1u))
                throw research::UnimplementedService("MODLOAD8: invalid IOP module name");
            std::vector<uint8_t> arguments(argumentSize);
            if (argumentSize != 0u && (!memory.readRam(argumentAddress, arguments.data(), arguments.size()) || arguments.back() != 0u))
                throw research::UnimplementedService("MODLOAD8: incomplete NUL-separated IOP arguments");
            uint32_t argc = 1u;
            for (uint8_t byte : arguments)
                argc += byte == 0u ? 1u : 0u;
            const uint32_t stringsSize = static_cast<uint32_t>(name.size() + 1u + arguments.size());
            const uint32_t argvSize = (argc + 1u) * 4u;
            const uint32_t frameSize = (stringsSize + argvSize + 47u) & ~15u;
            if (frameSize + 32u > kCallStackSize)
                throw research::UnimplementedService("MODLOAD8: IOP argument frame exceeds call stack");
            if (ownerCpu != nullptr)
                kernel.requireCurrentStack(*ownerCpu, frameSize + 32u + 48u, 168u);
            const uint32_t top = ownerCpu != nullptr ? physicalAddress(ownerCpu->gpr[29]) :
                kCallStackLimit - callDepth * kCallStackSize;
            const uint32_t sp = (top - 32u - frameSize) & ~15u;
            const uint32_t argv = sp + 16u;
            const uint32_t strings = (argv + argvSize + 7u) & ~7u;
            if (!memory.zeroRam(sp, top - 32u - sp) ||
                !memory.writeRam(strings, name.c_str(), name.size() + 1u))
                throw research::UnimplementedService("MODLOAD8: invalid IOP argument stack");
            memory.write32(argv, strings);
            const uint32_t argumentBase = strings + static_cast<uint32_t>(name.size() + 1u);
            if (!arguments.empty() && !memory.writeRam(argumentBase, arguments.data(), arguments.size()))
                throw research::UnimplementedService("MODLOAD8: failed IOP argument copy");
            uint32_t slot = 1u;
            for (uint32_t offset = 0u; offset < argumentSize; ++offset)
                if (offset == 0u || arguments[offset - 1u] == 0u)
                    memory.write32(argv + slot++ * 4u, argumentBase + offset);
            memory.write32(argv + argc * 4u, 0u);
#if defined(PS2X_RESEARCH_PRIVATE_IO)
            std::ostringstream startLog;
            startLog << "[IOP-MODULE] {\"event\":\"start_enter\",\"id\":" << id
                     << ",\"requested_name_hex\":\""
                     << moduleIdentityHex(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(name.data()), name.size()))
                     << "\",\"argument_bytes\":" << argumentSize << ",\"entry\":" << module.entry
                     << ",\"gp\":" << module.gp << ",\"module_info\":" << module.guestInfo << "}";
            log(LogLevel::Info, startLog.str());
#endif
            const uint16_t flags = memory.read16(module.guestInfo + 10u) & 0xFFF0u;
            memory.write16(module.guestInfo + 10u, flags | 2u);
            module.startState = IopModuleStartState::Starting;
            if (ownerCpu != nullptr)
            {
                auto &frames = moduleStartContinuations[kernel.currentThreadId()];
                if (frames.size() >= kCallStackCapacity)
                    throw research::UnimplementedService("MODLOAD8: bounded worker continuation depth exceeded");
                frames.push_back({id, kernel.generation(), *ownerCpu, resultAddress, flags,
                    ownerCpu->pc == moduleService.entry});
                ownerCpu->pc = module.entry;
                ownerCpu->gpr[4] = argc;
                ownerCpu->gpr[5] = argv;
                ownerCpu->gpr[6] = 0u;
                ownerCpu->gpr[7] = module.guestInfo;
                ownerCpu->gpr[28] = entryGp;
                ownerCpu->gpr[29] = sp;
                ownerCpu->gpr[31] = kModuleStartReturnSentinel;
                ownerCpu->branchPending = false;
                ownerCpu->pendingLoad = false;
                return id;
            }
            uint32_t returned = 0u;
            try
            {
                returned = callFunction(module.entry, argc, argv, 0u, module.guestInfo,
                                        module.gp, kMaxCallInstructions, sp);
            }
            catch (...)
            {
                module.startState = IopModuleStartState::Failed;
                throw;
            }
            if (resultAddress != 0u)
                memory.write32(resultAddress, returned);
            const uint32_t disposition = returned & 3u;
            if (disposition != 0u && disposition != 2u)
            {
                module.startState = IopModuleStartState::NonResident;
                throw research::UnimplementedService("MODLOAD8: nonresident cleanup contract not implemented");
            }
            const uint16_t currentFlags = memory.read16(module.guestInfo + 10u) & 0xFFF0u;
            memory.write16(module.guestInfo + 10u, currentFlags | (disposition == 2u ? 0x13u : 3u));
            module.resident = true;
            module.startState = IopModuleStartState::Resident;
#if defined(PS2X_RESEARCH_PRIVATE_IO)
            std::ostringstream returnLog;
            returnLog << "[IOP-MODULE] {\"event\":\"start_return\",\"id\":" << id
                      << ",\"start_result\":" << static_cast<int32_t>(returned)
                      << ",\"provider_return\":" << id << ",\"flags\":"
                      << memory.read16(module.guestInfo + 10u) << "}";
            log(LogLevel::Info, returnLog.str());
#endif
            return id;
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            ModuleLoadResult result{true, -1, -1};
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory, moduleCursor);
            moduleCursor = loaded.nextModuleCursor;
            if (!loaded)
            {
                if (loaded.error == IopImageLoadError::InvalidElf)
                    log(LogLevel::Error, "[IOP] rejected invalid/non-MIPS IRX ELF");
                else if (loaded.error == IopImageLoadError::ArenaExhausted)
                    log(LogLevel::Error, "[IOP] module arena exhausted");
                return result;
            }
            if (!loaded.relocationsComplete)
                log(LogLevel::Warning, "[IOP] one or more IRX relocations were unsupported");

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;
            module.loadGeneration = kernel.generation();
            module.inputBytes = image.size();
            module.inputSha256 = hashRebootImage(image, IopRebootRequest{});
            module.relocationsComplete = loaded.relocationsComplete;
            module.loadRanges = loaded.loadRanges;
            module.sectionRanges = loaded.sectionRanges;
            module.executableRanges = loaded.executableRanges;

            uint32_t args = 0u;
            if (arguments && argumentSize)
            {
                args = allocate(argumentSize + 1u, 16u);
                if (args)
                {
                    writeRam(args, arguments, argumentSize);
                    write8(args + argumentSize, 0u);
                }
            }
            const int id = module.id;
            module.startState = IopModuleStartState::Starting;
            auto &starting = modules.emplace(id, std::move(module)).first->second;
            uint32_t startResult = 0u;
            try
            {
                startResult = callFunction(starting.entry, argumentSize, args, 0u, 0u,
                    starting.gp, kMaxCallInstructions, 0u, true);
            }
            catch (...)
            {
                starting.startState = IopModuleStartState::Failed;
                if (args)
                    freeAllocation(args);
                throw;
            }
            if (args)
                freeAllocation(args);
            starting.resident = startResult == 0u || startResult == 2u;
            starting.startState = starting.resident ? IopModuleStartState::Resident : IopModuleStartState::NonResident;
            result.moduleId = id;
            result.startResult = static_cast<int32_t>(startResult);

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base
                << " start=" << std::dec << result.startResult;
            log(LogLevel::Info, out.str());
            return result;
        }

        ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readWholeHostFile(host, path, image))
            {
                log(LogLevel::Warning, std::string("[IOP] failed to open IRX '") + std::string(path) + "'");
                return {true, -1, -1};
            }
            return loadImage(std::string(path), image, arguments, argumentSize);
        }

        ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readElfFromGuest(host, guestAddress, image))
                return {true, -1, -1};
            std::ostringstream tag;
            tag << "buffer@0x" << std::hex << guestAddress;
            return loadImage(tag.str(), image, arguments, argumentSize);
        }

        bool stopModule(int32_t moduleId, int32_t *result)
        {
            const IopThreadScanScope scanScope{scanMeasurement};
            auto it = modules.find(moduleId);
            if (it == modules.end())
                return false;
            // A removable IRX normally exposes a stop entry through module metadata. We do not guess it; terminate owned execution and release the image cleanly.
            loadcore.requireNoPendingCallbacksInRange(it->second.base, it->second.size);
            kernel.terminateThreadsInRange(it->second.base, it->second.size);
            rpc.removeServersInRange(it->second.base, it->second.size);
            imports.eraseRange(it->second.base, it->second.size);
            modules.erase(it);
            kernel.cleanupDeadThreads();
            if (result)
                *result = 0;
            return true;
        }

        IopHost &host;
        IopMemory memory;
        IopSysmem sysmem;
        IopKernel kernel;
        IopCdvd cdvd;
        IopVblank vblank;
        struct ModuleStartContinuation
        {
            int moduleId;
            uint64_t generation;
            CpuState caller;
            uint32_t resultAddress;
            uint16_t flags;
            bool serviceRoot;
            uint32_t returned = 0u;
            bool priorityReset = false;
        };
        struct ModuleSubmission
        {
            enum class Phase { Lock, Start, Event, Release } phase = Phase::Lock;
            uint64_t generation = 0u;
            RpcHandlerSource source;
            uint32_t command = 0u;
            int moduleId = 0;
            uint32_t name = 0u, argumentSize = 0u, arguments = 0u, resultAddress = 0u;
            uint32_t instructionsLeft = 100000u;
            bool completed = false;
            bool completionPrioritySet = false;
            std::string description;
        };
        struct NativeModuleService
        {
            uint64_t generation = 0u;
            int threadId = 0, semaphore = 0, event = 0;
            uint32_t entry = 0u;
            std::optional<int> activeCaller;
        } moduleService;
        std::map<int, SecrAuthFrame> secrAuthFrames;
        std::map<int, ModuleSubmission> moduleSubmissions;
        std::map<int, std::vector<ModuleStartContinuation>> moduleStartContinuations;
        IopRebootState reboot;
        std::optional<IopRebootImage> rebootImage;
        IopRebootPreparation rebootPreparation;
        IopRpcBridge rpc;
        IopSysclib sysclib;
        IopStdio stdio;
        IopHeaplib heaplib;
        IopIntrman intrman;
        IopTimrman timrman;
        IopIoman ioman;
        IopCpuCore cpuCore;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        std::map<int, uint64_t> pendingDmaInterrupts;
        std::optional<RpcHandlerSource> mcAlarmSource;
        uint64_t mcAlarmCallbacks = 0u;
        std::map<int, uint64_t> pendingSpu2Interrupts;
        std::array<std::optional<IopMemory::Allocation>, 2> spu2DmaWrites;
        IopSpu2PcmFifo pendingSpu2Pcm;
        IopSpu2PcmHost *spu2PcmHost = nullptr;
        bool spu2Open = false;
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        std::optional<RpcHandlerSource> file3CdReadRegistration;
        uint32_t nextModuleId = 1;
        uint32_t moduleCursor = kModuleLoadBase;
        IopMeasurement measurement;
        IopThreadScanMeasurement scanMeasurement;
        bool researchIdleFastpath = false;
        uint64_t idleFastpathHits = 0u, idleFastpathCycles = 0u;
        uint64_t totalCycles = 0;
        uint64_t totalInstructions = 0;
        uint64_t eeCycleCarry = 0;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        uint32_t callDepth = 0u;
        uint32_t runDepth = 0u;
        GuestCallback secrMcCommandHandler;
        GuestCallback secrMcDevIdHandler;
        GuestCallback checkKelfPathCallback;
    };

    IopEmulator::IopEmulator(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopEmulator::~IopEmulator() = default;

    void IopEmulator::writeResearchObservation(ps2x::research::ObservationWriter &writer,
                                               std::string_view prefix) const
    {
        const auto &state = *m_impl;
        // A pending job is legitimate state. Only an actually executing service
        // frame prevents an observation at this executor boundary.
        if (state.callDepth != 0u || state.runDepth != 0u || state.activeCpu != nullptr ||
            state.servicingDmaInterrupts || state.servicingGuestCallbacks ||
            state.intrman.interruptContextActive() || state.loadcore.callbackDispatchActive())
            throw std::logic_error("IOP observation requires a quiescent executor");
        const std::string base(prefix);
        const auto name = [&](std::string_view suffix) { return base + "." + std::string(suffix); };
        const auto text = [&](const std::string &key, std::string_view value) {
            writer.bytes(key, value.data(), value.size());
        };
        const auto source = [&](const std::string &key, const RpcHandlerSource &value) {
            writer.scalar(key + ".moduleId", value.moduleId);
            writer.scalar(key + ".generation", value.generation);
            writer.scalar(key + ".inputBytes", value.inputBytes);
            writer.bytes(key + ".inputSha256", value.inputSha256.data(), value.inputSha256.size());
            writer.scalar(key + ".function", value.function);
            writer.scalar(key + ".gp", value.gp);
            writer.scalar(key + ".registrationState", value.registrationState);
        };
        const auto optionalSource = [&](const std::string &key, const auto &value) {
            writer.value(key + ".present", value.has_value());
            if (value) source(key, *value);
        };
        const auto callback = [&](const std::string &key, const auto &value) {
            writer.scalar(key + ".function", value.function);
            writer.scalar(key + ".gp", value.gp);
        };
        const auto ranges = [&](const std::string &key, const auto &values) {
            writer.value(key + ".count", values.size());
            for (size_t index = 0; index < values.size(); ++index)
            {
                const auto item = key + "." + std::to_string(index);
                const auto &value = values[index];
                writer.scalar(item + ".address", value.address);
                writer.scalar(item + ".size", value.size);
                writer.scalar(item + ".fileSize", value.fileSize);
                writer.scalar(item + ".flags", value.flags);
                writer.scalar(item + ".type", value.type);
            }
        };
#define IOP_OUTER_FIELD(field) writer.scalar(name(#field), state.field)
        IOP_OUTER_FIELD(totalCycles); IOP_OUTER_FIELD(totalInstructions); IOP_OUTER_FIELD(eeCycleCarry);
        IOP_OUTER_FIELD(nextModuleId); IOP_OUTER_FIELD(moduleCursor); IOP_OUTER_FIELD(spu2Open);
        IOP_OUTER_FIELD(callDepth); IOP_OUTER_FIELD(runDepth);
        IOP_OUTER_FIELD(servicingDmaInterrupts); IOP_OUTER_FIELD(servicingGuestCallbacks);
#undef IOP_OUTER_FIELD
        state.memory.writeResearchObservation(writer, name("memory"));
        state.kernel.writeResearchObservation(writer, name("kernel"));
        state.rpc.writeResearchObservation(writer, name("rpc"));
        state.intrman.writeResearchObservation(writer, name("intrman"));
        state.timrman.writeResearchObservation(writer, name("timrman"));

        writer.scalar(name("reboot.generation"), state.reboot.generation());
        writer.scalar(name("reboot.phase"), state.reboot.phase());
        writer.scalar(name("reboot.postacceptStage"), state.reboot.postacceptStage());
        writer.scalar(name("reboot.nextTicket"), state.reboot.nextTicketForResearch());
        writer.value(name("reboot.request.present"), state.reboot.request().has_value());
        if (state.reboot.request())
        {
            const auto &request = *state.reboot.request();
            writer.scalar(name("reboot.request.generation"), request.generation);
            writer.scalar(name("reboot.request.ticket"), request.ticket);
            writer.bytes(name("reboot.request.packet"), request.packet.data(), request.packet.size());
            writer.scalar(name("reboot.request.argumentLength"), request.argumentLength);
            writer.scalar(name("reboot.request.mode"), request.mode);
            text(name("reboot.request.argument"), request.argument);
            text(name("reboot.request.imagePath"), request.imagePath);
        }
        writer.value(name("reboot.image.present"), state.rebootImage.has_value());
        if (state.rebootImage)
        {
            writer.value(name("reboot.image.bytes"), state.rebootImage->bytes.size());
            writer.bytes(name("reboot.image.sha256"), state.rebootImage->sha256.data(), state.rebootImage->sha256.size());
        }
#define IOP_PREP_FIELD(field) writer.scalar(name("reboot.preparation." #field), state.rebootPreparation.field)
        IOP_PREP_FIELD(imageValidated); IOP_PREP_FIELD(indexedIrxMembers);
        IOP_PREP_FIELD(allocatorCapabilityAvailable); IOP_PREP_FIELD(originalIrxEntriesStarted);
        IOP_PREP_FIELD(originalIrxEntriesReturned); IOP_PREP_FIELD(activeTableIndex);
        IOP_PREP_FIELD(selectedInitializationFailed); IOP_PREP_FIELD(selectedCallbacksReturned);
        IOP_PREP_FIELD(fullSysmemModuleCertified);
#undef IOP_PREP_FIELD
        text(name("reboot.preparation.blockedProvider"), state.rebootPreparation.blockedProvider);

        writer.value(name("modules.count"), state.modules.size());
        for (const auto &[id, module] : state.modules)
        {
            const auto key = name("modules.") + std::to_string(id);
#define IOP_MODULE_FIELD(field) writer.scalar(key + "." #field, module.field)
            IOP_MODULE_FIELD(id); IOP_MODULE_FIELD(base); IOP_MODULE_FIELD(size); IOP_MODULE_FIELD(entry);
            IOP_MODULE_FIELD(gp); IOP_MODULE_FIELD(resident); IOP_MODULE_FIELD(guestInfo);
            IOP_MODULE_FIELD(loadGeneration); IOP_MODULE_FIELD(inputBytes);
            IOP_MODULE_FIELD(relocationsComplete); IOP_MODULE_FIELD(startState);
#undef IOP_MODULE_FIELD
            text(key + ".path", module.path); text(key + ".name", module.name);
            writer.bytes(key + ".inputSha256", module.inputSha256.data(), module.inputSha256.size());
            ranges(key + ".loadRanges", module.loadRanges);
            ranges(key + ".sectionRanges", module.sectionRanges);
            ranges(key + ".executableRanges", module.executableRanges);
        }
        const auto interrupts = [&](const std::string &key, const auto &values) {
            writer.value(key + ".count", values.size());
            for (const auto &[irq, cycle] : values)
                writer.scalar(key + "." + std::to_string(irq), cycle);
        };
        interrupts(name("pendingDmaInterrupts"), state.pendingDmaInterrupts);
        interrupts(name("pendingSpu2Interrupts"), state.pendingSpu2Interrupts);
        for (size_t index = 0; index < state.spu2DmaWrites.size(); ++index)
        {
            const auto key = name("spu2DmaWrites.") + std::to_string(index);
            const auto &range = state.spu2DmaWrites[index];
            writer.value(key + ".present", range.has_value());
            if (range)
            {
                writer.scalar(key + ".address", range->address);
                writer.scalar(key + ".size", range->size);
            }
        }
        optionalSource(name("mcAlarmSource"), state.mcAlarmSource);
        optionalSource(name("file3CdReadRegistration"), state.file3CdReadRegistration);
        callback(name("secrMcCommandHandler"), state.secrMcCommandHandler);
        callback(name("secrMcDevIdHandler"), state.secrMcDevIdHandler);
        callback(name("checkKelfPathCallback"), state.checkKelfPathCallback);
        writer.value(name("pendingGuestCallbacks.count"), state.pendingGuestCallbacks.size());
        size_t callbackIndex = 0;
        for (const auto &[deadline, value] : state.pendingGuestCallbacks)
        {
            const auto key = name("pendingGuestCallbacks.") + std::to_string(callbackIndex++);
            writer.scalar(key + ".deadline", deadline);
            callback(key, value);
            writer.scalar(key + ".argument", value.argument);
            writer.scalar(key + ".dbcDmaInterrupt", value.dbcDmaInterrupt);
            optionalSource(key + ".sifCmdDmaInterruptSource", value.sifCmdDmaInterruptSource);
            optionalSource(key + ".file3CdReadInterruptSource", value.file3CdReadInterruptSource);
        }
        writer.scalar(name("moduleService.generation"), state.moduleService.generation);
        writer.scalar(name("moduleService.threadId"), state.moduleService.threadId);
        writer.scalar(name("moduleService.semaphore"), state.moduleService.semaphore);
        writer.scalar(name("moduleService.event"), state.moduleService.event);
        writer.scalar(name("moduleService.entry"), state.moduleService.entry);
        writer.value(name("moduleService.activeCaller.present"), state.moduleService.activeCaller.has_value());
        if (state.moduleService.activeCaller)
            writer.scalar(name("moduleService.activeCaller"), *state.moduleService.activeCaller);
        writer.value(name("moduleSubmissions.count"), state.moduleSubmissions.size());
        for (const auto &[id, job] : state.moduleSubmissions)
        {
            const auto key = name("moduleSubmissions.") + std::to_string(id);
#define IOP_JOB_FIELD(field) writer.scalar(key + "." #field, job.field)
            IOP_JOB_FIELD(phase); IOP_JOB_FIELD(generation); IOP_JOB_FIELD(command); IOP_JOB_FIELD(moduleId);
            IOP_JOB_FIELD(name); IOP_JOB_FIELD(argumentSize); IOP_JOB_FIELD(arguments); IOP_JOB_FIELD(resultAddress);
            IOP_JOB_FIELD(instructionsLeft); IOP_JOB_FIELD(completed); IOP_JOB_FIELD(completionPrioritySet);
#undef IOP_JOB_FIELD
            source(key + ".source", job.source);
        }
        writer.value(name("moduleStartContinuations.count"), state.moduleStartContinuations.size());
        for (const auto &[id, continuations] : state.moduleStartContinuations)
        {
            const auto key = name("moduleStartContinuations.") + std::to_string(id);
            writer.value(key + ".count", continuations.size());
            for (size_t index = 0; index < continuations.size(); ++index)
            {
                const auto item = key + "." + std::to_string(index);
                const auto &job = continuations[index];
#define IOP_CONT_FIELD(field) writer.scalar(item + "." #field, job.field)
                IOP_CONT_FIELD(moduleId); IOP_CONT_FIELD(generation); IOP_CONT_FIELD(resultAddress);
                IOP_CONT_FIELD(flags); IOP_CONT_FIELD(serviceRoot); IOP_CONT_FIELD(returned); IOP_CONT_FIELD(priorityReset);
#undef IOP_CONT_FIELD
                writeResearchIopCpu(writer, item + ".caller", job.caller);
            }
        }
        writer.value(name("secrAuthFrames.count"), state.secrAuthFrames.size());
        for (const auto &[id, job] : state.secrAuthFrames)
        {
            const auto key = name("secrAuthFrames.") + std::to_string(id);
#define IOP_SECR_FIELD(field) writer.scalar(key + "." #field, job.field)
            IOP_SECR_FIELD(generation); IOP_SECR_FIELD(deadline); IOP_SECR_FIELD(stack);
            IOP_SECR_FIELD(port); IOP_SECR_FIELD(slot); IOP_SECR_FIELD(cnum); IOP_SECR_FIELD(instructionsLeft);
            IOP_SECR_FIELD(step); IOP_SECR_FIELD(mechaCommand); IOP_SECR_FIELD(mechaReplySize);
            IOP_SECR_FIELD(mechaTransport); IOP_SECR_FIELD(cardPending); IOP_SECR_FIELD(delayPending);
            IOP_SECR_FIELD(cleanup); IOP_SECR_FIELD(cleanupCardDone); IOP_SECR_FIELD(cleanupMecha);
            IOP_SECR_FIELD(cardCalls); IOP_SECR_FIELD(mechaCalls); IOP_SECR_FIELD(delayCalls);
#undef IOP_SECR_FIELD
            writeResearchIopCpu(writer, key + ".caller", job.caller);
            source(key + ".commandSource", job.commandSource);
            source(key + ".deviceSource", job.deviceSource);
            writer.scalar(key + ".pending.operation", job.pending.operation);
            writer.scalar(key + ".pending.command", job.pending.command);
            writer.scalar(key + ".pending.subcommand", job.pending.subcommand);
            writer.scalar(key + ".pending.buffer", job.pending.buffer);
            for (size_t index = 0; index < job.buffers.size(); ++index)
                writer.bytes(key + ".buffers." + std::to_string(index), job.buffers[index].data(), job.buffers[index].size());
            writer.bytes(key + ".mechaReply", job.mechaReply.data(), job.mechaReply.size());
        }
        // These are observations of CPU/scheduling, not a loadable machine
        // state. Do not imply device or opaque callback equality from them.
        writer.value(name("coverage.device_state"), 0u);
        writer.value(name("coverage.loadcore_import_registry"), 0u);
        writer.value(name("coverage.host_pcm_queue"), 0u);
    }

    void IopEmulator::requireResetQuiescent() const
    {
        m_impl->reboot.requireQuiescent(m_impl->activity());
    }

    void IopEmulator::reset()
    {
        m_impl->reset();
    }

    const IopRebootState &IopEmulator::rebootState() const noexcept
    {
        return m_impl->reboot;
    }

    void IopEmulator::observeRebootPostacceptClear(uint64_t generation, uint64_t ticket, uint32_t reg, uint32_t value)
    {
        m_impl->reboot.observePostacceptClear(generation, ticket, reg, value);
    }

    IopRebootRequest IopEmulator::reserveRebootAtSafePoint(uint64_t generation, uint64_t ticket)
    {
        return m_impl->reboot.reserveAtSafePoint(generation, ticket, m_impl->activity());
    }

    void IopEmulator::continueRebootProviders(uint64_t generation)
    {
        m_impl->reboot.requireQuiescent(m_impl->activity());
        if (generation != m_impl->reboot.generation())
            throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "old image/provider generation");
        if (m_impl->reboot.phase() != IopRebootPhase::PreparingProviders || !m_impl->reboot.request())
            throw IopRebootDiagnostic(IopRebootError::NoRequest, "no reserved image/provider batch");
        const IopRebootRequest &request = *m_impl->reboot.request();
        if (!m_impl->rebootImage)
            m_impl->rebootImage = readPinnedRebootImage(m_impl->host, request);
        m_impl->rebootPreparation.imageValidated = true;
        m_impl->rebootPreparation.indexedIrxMembers = static_cast<uint32_t>(m_impl->rebootImage->members.size() - 3u);
        // Existing tested sysmem:4 allocator capability; this is not a claim
        // that every SYSMEM query/free ABI or the original module entry ran.
        m_impl->rebootPreparation.allocatorCapabilityAvailable = true;
        auto &preparation = m_impl->rebootPreparation;
        if (preparation.selectedInitializationFailed || preparation.originalIrxEntriesStarted != 0u)
            throw IopRebootDiagnostic(IopRebootError::MissingProvider, "selected initialization cannot be retried after partial execution", request);

        // Original relative order of the concrete EE-required clients. Native L1
        // supplies kernel/device imports; this does not certify all29 boot modules.
        constexpr std::array<uint32_t, 5> indices{18u, 13u, 12u, 10u, 16u};
        const uint32_t modes = m_impl->memory.allocate(68u, 16u);
        const uint32_t callbacks = m_impl->memory.allocate(29u * 8u, 16u);
        const uint32_t vector = m_impl->memory.allocate(24u, 16u);
        const uint32_t image = m_impl->memory.allocate(static_cast<uint32_t>(m_impl->rebootImage->bytes.size()), 16u);
        if (modes == 0u || callbacks == 0u || vector == 0u || image == 0u)
        {
            for (uint32_t allocation : {modes, callbacks, vector, image})
                if (allocation != 0u) (void)m_impl->memory.freeAllocation(allocation);
            throw IopRebootDiagnostic(IopRebootError::MissingProvider, "selected initialization RAM allocation exhausted", request);
        }
        try
        {
            m_impl->loadcore.beginBootContext(generation, modes, 3u);
            m_impl->loadcore.beginCallbacks(generation, callbacks, 29u * 8u);
            if (!m_impl->memory.writeRam(image, m_impl->rebootImage->bytes.data(), m_impl->rebootImage->bytes.size()) ||
                !m_impl->memory.zeroRam(vector, 24u))
                throw research::UnimplementedService("selected initialization image/vector write failed");

            for (size_t i = 0u; i < indices.size(); ++i)
            {
                const auto &members = m_impl->rebootImage->members;
                const auto found = std::find_if(members.begin(), members.end(),
                    [&](const IopRebootImageMember &member) { return member.tableIndex == indices[i]; });
                if (found == members.end())
                    throw research::UnimplementedService("selected initialization indexed image member missing");
                m_impl->memory.write32(vector + static_cast<uint32_t>(i) * 4u, image + found->offset);
            }
            for (size_t i = 0u; i < indices.size(); ++i)
            {
                preparation.activeTableIndex = indices[i];
                const auto &members = m_impl->rebootImage->members;
                const auto found = std::find_if(members.begin(), members.end(),
                    [&](const IopRebootImageMember &member) { return member.tableIndex == indices[i]; });
                const auto bytes = std::span<const uint8_t>(m_impl->rebootImage->bytes).subspan(found->offset, found->size);
                const int32_t id = m_impl->loadOnlyIopImage(bytes);
                auto &module = m_impl->modules.at(id);
                ++preparation.originalIrxEntriesStarted;
                preparation.blockedProvider = "original indexed IRX entry " + std::to_string(indices[i]);
                module.startState = IopModuleStartState::Starting;
                uint32_t returned = 0u;
                try
                {
                    returned = m_impl->executeGuestFunctionWithBudget(module.entry, 0u, 0u,
                        vector + static_cast<uint32_t>(i) * 4u, 0u, module.gp, 1000000u);
                }
                catch (...)
                {
                    module.startState = IopModuleStartState::Failed;
                    throw;
                }
                ++preparation.originalIrxEntriesReturned;
                if ((returned & 3u) == 1u)
                {
                    module.startState = IopModuleStartState::NonResident;
                    throw research::UnimplementedService("selected original IRX rejected resident initialization");
                }
                module.resident = (returned & 3u) == 0u || (returned & 3u) == 2u;
                module.startState = module.resident ? IopModuleStartState::Resident : IopModuleStartState::NonResident;
                m_impl->memory.write16(module.guestInfo + 10u, (returned & 3u) == 2u ? 19u : 3u);
                if ((returned & ~3u) != 0u)
                {
                    IopCpuState registration{};
                    registration.gpr[4] = returned & ~3u;
                    registration.gpr[5] = 2u;
                    registration.gpr[28] = module.gp;
                    (void)m_impl->loadcore.dispatchImport(20u, registration, *m_impl);
                }
            }
            // Original boot initialization releases its staging data before phases.
            if (!m_impl->memory.freeAllocation(image))
                throw research::UnimplementedService("selected staging image ownership lost");
            preparation.blockedProvider = "original registered boot callbacks";
            m_impl->loadcore.runCallbacks(*m_impl);
            preparation.selectedCallbacksReturned = true;
            preparation.blockedProvider.clear();
            m_impl->reboot.finishSelectedInitialization(generation);
        }
        catch (const std::exception &failure)
        {
            preparation.selectedInitializationFailed = true;
            std::ostringstream message;
            message << "selected reboot initialization at IOPRP index " << preparation.activeTableIndex
                    << ": " << failure.what();
            const std::string reason = message.str();
            throw IopRebootDiagnostic(IopRebootError::MissingProvider, reason.c_str(), request);
        }
    }

    const IopRebootPreparation &IopEmulator::rebootPreparation() const noexcept
    {
        return m_impl->rebootPreparation;
    }

    ModuleLoadResult IopEmulator::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModule(path, arguments, argumentSize);
    }

    ModuleLoadResult IopEmulator::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopEmulator::stopModule(int32_t moduleId, int32_t *result)
    {
        return m_impl->stopModule(moduleId, result);
    }

    uint64_t IopEmulator::idleEeCyclesUntilBoundary() const noexcept
    {
        auto &state = *m_impl;
        // No guest instruction, import, callback or device event is admitted in
        // this interval. Active IOP execution keeps the original EE +8 path.
        // The wake cache must already be valid: this query never scans/repairs it.
        if (research::hasDeferredFailure() || state.runDepth != 0u || state.callDepth != 0u ||
            state.activeCpu != nullptr || state.servicingDmaInterrupts || state.servicingGuestCallbacks ||
            state.intrman.interruptContextActive() || state.memory.rawRpcCallActive() ||
            state.loadcore.callbackDispatchActive() || state.moduleService.activeCaller ||
            !state.moduleSubmissions.empty() || !state.pendingDmaInterrupts.empty() ||
            !state.pendingSpu2Interrupts.empty() || !state.pendingGuestCallbacks.empty() ||
            state.rpc.hasPendingCalls() || state.memory.sio2().interruptPending() ||
            state.memory.interruptControl() == 0u || !state.spu2Open ||
            state.reboot.phase() != IopRebootPhase::Running || state.reboot.request() ||
            state.eeCycleCarry >= 8u || !state.kernel.idleBefore(state.totalCycles) ||
            !std::all_of(state.moduleStartContinuations.begin(), state.moduleStartContinuations.end(),
                [](const auto &entry) { return entry.second.empty(); }))
            return 0u;

        try
        {
            state.kernel.requireNoExpiredAlarm(state.totalCycles);
            uint64_t next = state.kernel.nextWakeCycle(UINT64_MAX);
            next = state.kernel.nextAlarmCycle(next);
            next = state.timrman.nextEventCycle(next);
            next = std::min(next, ae3::spu2_component::nextDeadline());
            if (next <= state.totalCycles)
                return 0u;

            // runEeCycles(C) advances floor((carry + C) / 8) IOP cycles.
            // Stay strictly before the first event, including a PCM sample or
            // DMA deadline. Return the inclusive maximum safe EE duration;
            // the scheduler rounds DOWN to its original eight-cycle grid.
            const uint64_t delta = next - state.totalCycles;
            if (delta > UINT64_MAX / 8u)
                return UINT64_MAX - state.eeCycleCarry;
            return delta * 8u - state.eeCycleCarry - 1u;
        }
        catch (...)
        {
            // An unavailable device owner provides no idle proof. The original
            // +8 path remains responsible for normal execution and diagnostics.
            return 0u;
        }
    }

    void IopEmulator::runEeCycles(uint64_t eeCycles) noexcept
    {
        m_impl->measurement.onEeRun(eeCycles);
        const uint64_t total = m_impl->eeCycleCarry + eeCycles;
        const uint64_t iopCycles = total / 8u;
        m_impl->eeCycleCarry = total % 8u;
        if (iopCycles)
            m_impl->runCycles(iopCycles);
    }

    RpcResult IopEmulator::handleRpc(const RpcRequest &request)
    {
        return m_impl->rpc.handleRpc(request, *m_impl);
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->rpc.onSifTransfer(transfer, *m_impl);
    }

    uint32_t IopEmulator::allocateMemory(uint32_t size, uint32_t alignment)
    {
        return m_impl->memory.allocate(size, alignment);
    }

    bool IopEmulator::freeMemory(uint32_t address)
    {
        return m_impl->memory.freeAllocation(address);
    }

    bool IopEmulator::readMemory(uint32_t address, void *destination, size_t size) const
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.readRam(address, destination, size);
    }

    bool IopEmulator::writeMemory(uint32_t address, const void *source, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.writeRam(address, source, size);
    }

    bool IopEmulator::zeroMemory(uint32_t address, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.zeroRam(address, size);
    }

    bool IopEmulator::isMemoryRange(uint32_t address, size_t size) const
    {
        const bool physicalSegment = address < IopMemory::RamSize;
        const bool cachedSegment = address >= 0x80000000u && address < 0x80200000u;
        const bool uncachedSegment = address >= 0xA0000000u && address < 0xA0200000u;
        if (!physicalSegment && !cachedSegment && !uncachedSegment)
            return false;
        const uint32_t physical = IopMemory::physicalAddress(address);
        return physical <= IopMemory::RamSize && size <= IopMemory::RamSize - physical;
    }

    uint64_t IopEmulator::cycles() const noexcept
    {
        return m_impl->totalCycles;
    }

    uint64_t IopEmulator::instructions() const noexcept
    {
        return m_impl->totalInstructions;
    }

    uint32_t IopEmulator::loadedModuleCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->modules.size());
    }

    uint32_t IopEmulator::threadCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->kernel.threadCount());
    }

    uint32_t IopEmulator::rpcServerCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->rpc.serverCount());
    }

}
