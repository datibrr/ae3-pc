#pragma once

#include <cstdint>
#include "../services/iop_reboot.h"

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopImportRegistry;
    class IopMemory;
    class IopGuestExecutor;

    class IopLoadcore
    {
    public:
        IopLoadcore(IopMemory &memory, IopImportRegistry &imports, IopRebootState &reboot) noexcept;

        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor);
        void reset() noexcept;
        void beginBootContext(uint64_t generation, uint32_t address, uint16_t modeValue);
        void beginCallbacks(uint64_t generation, uint32_t address, uint32_t bytes);
        void runCallbacks(IopGuestExecutor &executor);
        void requireNoPendingCallbacksInRange(uint32_t base, uint32_t bytes) const;
        [[nodiscard]] bool callbackDispatchActive() const noexcept { return m_dispatchingCallbacks; }
        [[nodiscard]] uint32_t callbackCursor() const noexcept { return m_callbackCursor; }

    private:
        [[nodiscard]] uint32_t queryBootMode(uint32_t code) const;
        void requireBootContext() const;
        [[nodiscard]] uint32_t registerCallback(IopCpuState &cpu, IopGuestExecutor &executor);

        IopMemory &m_memory;
        IopImportRegistry &m_imports;
        IopRebootState &m_reboot;
        uint32_t m_bootModeBase = 0u;
        uint64_t m_bootModeGeneration = 0u;
        uint32_t m_callbackBase = 0u;
        uint32_t m_callbackBytes = 0u;
        uint32_t m_callbackCursor = 0u;
        uint64_t m_callbackGeneration = 0u;
        bool m_dispatchingCallbacks = false;
        bool m_callbackBatchFailed = false;
        bool m_callbackBatchFinished = true;
    };
}
