#pragma once

#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/iop_types.h"
#include "services/iop_reboot.h"
#include "services/iop_reboot_image.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::research { class ObservationWriter; }

namespace ps2x::iop::detail
{
    class IopEmulator
    {
    public:
        explicit IopEmulator(IopHost &host);
        ~IopEmulator();

        IopEmulator(const IopEmulator &) = delete;
        IopEmulator &operator=(const IopEmulator &) = delete;

        void reset();
        void requireResetQuiescent() const;
        [[nodiscard]] const IopRebootState &rebootState() const noexcept;
        void observeRebootPostacceptClear(uint64_t generation, uint64_t ticket, uint32_t reg, uint32_t value);
        [[nodiscard]] IopRebootRequest reserveRebootAtSafePoint(uint64_t generation, uint64_t ticket);
        void continueRebootProviders(uint64_t generation);
        [[nodiscard]] const IopRebootPreparation &rebootPreparation() const noexcept;
        [[nodiscard]] ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize);
        [[nodiscard]] ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize);
        [[nodiscard]] bool stopModule(int32_t moduleId, int32_t *result);
        void runEeCycles(uint64_t eeCycles) noexcept;
        // Inclusive safe EE duration strictly before the next IOP event.
        // Zero rejects batching; caller rounds down to the original +8 grid.
        [[nodiscard]] uint64_t idleEeCyclesUntilBoundary() const noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request);
        [[nodiscard]] bool hasRpcServer(uint32_t sid) const noexcept;
        void onSifTransfer(const SifTransfer &transfer);

        [[nodiscard]] uint32_t allocateMemory(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] bool freeMemory(uint32_t address);
        [[nodiscard]] bool readMemory(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeMemory(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroMemory(uint32_t address, size_t size);
        [[nodiscard]] bool isMemoryRange(uint32_t address, size_t size) const;

        void writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const;

        [[nodiscard]] uint64_t cycles() const noexcept;
        [[nodiscard]] uint64_t instructions() const noexcept;
        [[nodiscard]] uint32_t loadedModuleCount() const noexcept;
        [[nodiscard]] uint32_t threadCount() const noexcept;
        [[nodiscard]] uint32_t rpcServerCount() const noexcept;

    private:
        friend struct IopRebootTestAccess;
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
