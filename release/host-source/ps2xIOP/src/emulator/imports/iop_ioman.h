#pragma once

#include <cstdint>
#include <array>
#include <optional>
#include <string>
#include <vector>

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopGuestExecutor;
    class IopMemory;

    class IopIoman
    {
    public:
        explicit IopIoman(IopMemory &memory) noexcept;

        void reset();
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor);

    private:
        struct Device
        {
            uint32_t address = 0u;
            uint32_t gp = 0u;
            std::string name;
        };

        enum class RomMetadataKind
        {
            Secrman,
            Romver
        };

        struct RomMetadataDescriptor
        {
            RomMetadataKind kind;
            uint32_t position = 0u;
        };

        IopMemory &m_memory;
        std::vector<Device> m_devices;
        // Exact boot-client metadata; not a general ROM filesystem.
        std::array<std::optional<RomMetadataDescriptor>, 8> m_romMetadataDescriptors{};
        std::array<bool, 8> m_romMetadataKnown{};
    };
}
