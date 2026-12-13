#include "iop_loadcore.h"

#include "../core/iop_cpu.h"
#include "iop_imports.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"

namespace ps2x::iop::detail
{
    IopLoadcore::IopLoadcore(IopMemory &memory, IopImportRegistry &imports, IopRebootState &reboot) noexcept
        : m_memory(memory), m_imports(imports), m_reboot(reboot)
    {
    }

    void IopLoadcore::reset() noexcept
    {
        m_bootModeBase = 0u;
        m_bootModeGeneration = 0u;
        m_callbackBase = 0u;
        m_callbackBytes = 0u;
        m_callbackCursor = 0u;
        m_callbackGeneration = 0u;
        m_dispatchingCallbacks = false;
        m_callbackBatchFailed = false;
        m_callbackBatchFinished = true;
    }

    void IopLoadcore::beginBootContext(uint64_t generation, uint32_t address, uint16_t modeValue)
    {
        if (generation != m_reboot.generation())
            throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "old LOADCORE bootmode generation");
        if (m_bootModeBase != 0u)
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "bootmode context already initialized");
        const uint32_t base = IopMemory::physicalAddress(address);
        if (base == 0u || (base & 3u) != 0u || !m_memory.ownsRamRange(base, 68u))
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "bootmode context requires owned 68-byte RAM");
        if (!m_memory.zeroRam(base, 68u))
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "bootmode context initialization failed");
        m_memory.write32(base, 0x00040000u | modeValue);
        m_memory.write32(0x3F0u, base);
        m_memory.write32(0x3F4u, base + 4u);
        m_bootModeBase = base;
        m_bootModeGeneration = generation;
    }

    void IopLoadcore::requireBootContext() const
    {
        if (m_bootModeGeneration != m_reboot.generation())
            throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "old LOADCORE bootmode owner");
        if (m_bootModeBase == 0u || !m_memory.ownsRamRange(m_bootModeBase, 68u) ||
            m_memory.read32(0x3F0u) != m_bootModeBase)
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "bootmode RAM owner invalidated");
        const uint32_t cursor = m_memory.read32(0x3F4u);
        if (cursor < m_bootModeBase || cursor > m_bootModeBase + 64u || (cursor & 3u) != 0u)
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "bootmode cursor outside owned table");
    }

    uint32_t IopLoadcore::queryBootMode(uint32_t code) const
    {
        // Preserve the older cold profile until a real reboot context is installed;
        // its inherited absent bootmode table is not a final-boot provider receipt.
        if (m_bootModeBase == 0u) return 0u;
        requireBootContext();
        const uint32_t end = m_bootModeBase + 64u;
        for (uint32_t record = m_bootModeBase; record <= end;)
        {
            const uint32_t header = m_memory.read32(record);
            if (header == 0u) return 0u;
            const uint32_t bytes = ((header >> 24u) + 1u) * 4u;
            if (bytes > end - record)
                throw IopRebootDiagnostic(IopRebootError::CallbackContext, "bootmode record exceeds table bound");
            if (code == ((header >> 16u) & 0xFFu)) return record;
            record += bytes;
        }
        throw IopRebootDiagnostic(IopRebootError::CallbackContext, "bootmode table has no bounded sentinel");
    }

    void IopLoadcore::beginCallbacks(uint64_t generation, uint32_t address, uint32_t bytes)
    {
        if (generation != m_reboot.generation())
            throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "old LOADCORE callback generation");
        if (m_dispatchingCallbacks || !m_callbackBatchFinished)
            throw IopRebootDiagnostic(IopRebootError::NotQuiescent, "LOADCORE callback batch already active");
        const uint32_t physical = IopMemory::physicalAddress(address);
        if ((physical & 7u) != 0u || bytes < 12u || (bytes & 3u) != 0u ||
            !m_memory.ownsRamRange(physical, bytes))
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "callback table requires an owned bounded IOP allocation");
        m_callbackBase = physical;
        m_callbackBytes = bytes;
        m_callbackCursor = physical;
        m_callbackGeneration = generation;
        m_callbackBatchFailed = false;
        m_callbackBatchFinished = false;
        m_memory.write32(physical, 0u);
    }

    uint32_t IopLoadcore::registerCallback(IopCpuState &cpu, IopGuestExecutor &executor)
    {
        if (m_callbackBase != 0u && m_callbackGeneration != m_reboot.generation())
            throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "LOADCORE callback context belongs to old generation");
        const uint32_t function = cpu.gpr[4];
        if (function == 0u || (function & 3u) != 0u || !executor.ownsGuestFunction(function))
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "callback function is not aligned owned IOP code");
        if (m_callbackBatchFailed)
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "failed callback batch cannot resume implicitly");
        if (m_callbackCursor == 0u)
        {
            const uint32_t sp = cpu.gpr[29];
            const uint32_t physicalSp = IopMemory::physicalAddress(sp);
            if (physicalSp > IopMemory::RamSize - 20u || sp > UINT32_MAX - 16u)
                throw IopRebootDiagnostic(IopRebootError::CallbackContext, "late callback caller stack outside IOP RAM");
            const uint32_t one = 1u;
            if (!m_memory.writeRam(sp + 16u, &one, sizeof(one)))
                throw IopRebootDiagnostic(IopRebootError::CallbackContext, "late callback context write failed");
            const uint32_t output = cpu.gpr[6];
            const uint32_t result = executor.executeGuestFunctionWithBudget(function, sp + 16u, 0u, 0u, 0u,
                                                                            cpu.gpr[28], 100000u);
            if (output != 0u && ((output & 3u) != 0u || !m_memory.writeRam(output, &result, sizeof(result))))
                throw IopRebootDiagnostic(IopRebootError::CallbackContext, "late callback result output invalid");
            return 0u;
        }
        const uint64_t end = static_cast<uint64_t>(m_callbackBase) + m_callbackBytes;
        if (static_cast<uint64_t>(m_callbackCursor) + 12u > end)
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "callback table capacity exhausted");
        m_memory.write32(m_callbackCursor, function + (cpu.gpr[5] & 3u));
        m_memory.write32(m_callbackCursor + 4u, cpu.gpr[28]);
        m_memory.write32(m_callbackCursor + 8u, 0u);
        m_callbackCursor += 8u;
        return 1u;
    }

    void IopLoadcore::runCallbacks(IopGuestExecutor &executor)
    {
        if (m_callbackGeneration != m_reboot.generation())
            throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "old callback batch generation");
        if (m_dispatchingCallbacks || m_callbackBatchFailed || m_callbackBatchFinished || m_callbackBase == 0u)
            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "callback batch is not available for dispatch");
        struct DispatchGuard
        {
            bool &active;
            explicit DispatchGuard(bool &value) : active(value) { active = true; }
            ~DispatchGuard() { active = false; }
        } guard{m_dispatchingCallbacks};
        try
        {
            for (uint32_t phase = 0u; phase < 4u; ++phase)
            {
                if (phase == 3u) m_callbackCursor = 0u;
                uint32_t record = m_callbackBase;
                while (true)
                {
                    if (record > m_callbackBase + m_callbackBytes - 4u)
                        throw IopRebootDiagnostic(IopRebootError::CallbackContext, "callback sentinel outside owned table");
                    const uint32_t tagged = m_memory.read32(record);
                    if (tagged == 0u) break;
                    if (record > m_callbackBase + m_callbackBytes - 8u)
                        throw IopRebootDiagnostic(IopRebootError::CallbackContext, "callback GP outside owned table");
                    if ((tagged & 3u) == phase)
                    {
                        const uint32_t function = tagged & ~3u;
                        if (function == 0u || !executor.ownsGuestFunction(function))
                            throw IopRebootDiagnostic(IopRebootError::CallbackContext, "callback entry no longer owns executable IOP bytes");
                        (void)executor.executeGuestFunctionWithBudget(function, phase == 3u ? record + 8u : m_callbackBase,
                                                                      1u, 0u, 0u, m_memory.read32(record + 4u), 100000u);
                        if (m_callbackGeneration != m_reboot.generation())
                            throw IopRebootDiagnostic(IopRebootError::StaleGeneration, "callback invalidated its batch generation");
                    }
                    record += 8u; // Reload live RAM; same-phase appends are visible.
                }
                if (phase == 2u)
                {
                    while (record > m_callbackBase)
                    {
                        record -= 8u;
                        if ((m_memory.read32(record) & 3u) == 3u) break;
                        m_memory.write32(record, 0u);
                    }
                }
            }
            m_callbackBatchFinished = true;
        }
        catch (...)
        {
            m_callbackBatchFailed = true;
            throw;
        }
    }

    void IopLoadcore::requireNoPendingCallbacksInRange(uint32_t base, uint32_t bytes) const
    {
        if (m_callbackBatchFinished || m_callbackBase == 0u) return;
        for (uint32_t record = m_callbackBase; record <= m_callbackBase + m_callbackBytes - 4u; record += 8u)
        {
            const uint32_t tagged = m_memory.read32(record);
            if (tagged == 0u) return;
            const uint32_t function = IopMemory::physicalAddress(tagged & ~3u);
            if (function >= base && static_cast<uint64_t>(function) < static_cast<uint64_t>(base) + bytes)
                throw IopRebootDiagnostic(IopRebootError::CallbackContext, "module still owns pending boot callbacks; unload contract open");
        }
    }

    bool IopLoadcore::dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        const uint32_t a0 = cpu.gpr[4];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 3:
        case 4:
        case 5:
        case 8:
        case 9:
        case 13:
        case 14:
        case 15:
        case 16:
        case 17:
        case 21:
            setV0(0u);
            return true;
        case 12:
            setV0(queryBootMode(a0));
            return true;
        case 20:
            setV0(registerCallback(cpu, executor));
            return true;
        case 6:
        case 10:
            setV0(m_imports.registerExportTable(a0) ? 0u : 0xFFFFFFFFu);
            return true;
        case 7:
            setV0(m_imports.releaseExportTable(a0) ? 0u : 0xFFFFFFFFu);
            return true;
        case 11: // QueryLibraryEntryTable returns the function array, not the export header.
        {
            const uint32_t address = IopMemory::physicalAddress(a0);
            if (a0 == 0u || address > IopMemory::RamSize - 20u)
            {
                setV0(0u);
                return true;
            }
            const uint32_t table = m_imports.findTable(m_memory.readString(address + 12u, 8u), m_memory.read16(address + 8u));
            setV0(table != 0u ? table + 20u : 0u);
            return true;
        }
        case 27: // SetRebootTimeLibraryHandlingMode
            setV0(static_cast<uint32_t>(m_imports.setRebootTimeLibraryHandlingMode(a0, cpu.gpr[5])));
            return true;
        default:
            return false;
        }
    }
}
