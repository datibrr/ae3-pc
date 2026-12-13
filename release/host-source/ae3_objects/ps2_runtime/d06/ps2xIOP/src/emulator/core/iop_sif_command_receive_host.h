#pragma once
#include <cstdint>
namespace ps2x::iop::detail
{
    struct IopSifCommandReceiveState
    {
        uint32_t chcr = 0u;
        uint32_t madr = 0u;
        uint32_t qwc = 0u;
        uint32_t control = 0u;
        uint32_t enable = 0u;
    };
    // Private read-only capability; no public IopHost ABI change.
    class IopSifCommandReceiveHost
    {
    public:
        virtual ~IopSifCommandReceiveHost() = default;
        [[nodiscard]] virtual IopSifCommandReceiveState sifCommandReceiveState() const = 0;
    };
}
