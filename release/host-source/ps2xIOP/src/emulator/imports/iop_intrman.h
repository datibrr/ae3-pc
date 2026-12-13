#pragma once

#include <cstdint>
#include <map>
#include <string_view>

namespace ps2x::research { class ObservationWriter; }

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopGuestExecutor;
    class IopMemory;

    class IopIntrman
    {
    public:
        explicit IopIntrman(IopMemory &memory) noexcept;

        void reset();

        class ContextGuard
        {
        public:
            explicit ContextGuard(const IopIntrman &owner) noexcept : m_owner(owner) { ++m_owner.m_dispatchDepth; }
            ~ContextGuard() { --m_owner.m_dispatchDepth; }
            ContextGuard(const ContextGuard &) = delete;
            ContextGuard &operator=(const ContextGuard &) = delete;
        private:
            const IopIntrman &m_owner;
        };
        [[nodiscard]] bool interruptContextActive() const noexcept { return m_dispatchDepth != 0u; }
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor);
        [[nodiscard]] bool interruptReady(int irq) const noexcept;
        [[nodiscard]] bool dispatchInterrupt(int irq, IopGuestExecutor &executor) const;
        void writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const;

    private:
        struct Handler
        {
            uint32_t function = 0u;
            uint32_t argument = 0u;
            uint32_t gp = 0u;
        };

        IopMemory &m_memory;
        std::map<int, Handler> m_handlers;
        std::map<int, bool> m_enabled;
        mutable uint32_t m_dispatchDepth = 0u;
    };
}
