#include "iop_intrman.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"
#include "ps2x/research_observation.h"
#include <string>

namespace ps2x::iop::detail
{
    void IopIntrman::writeResearchObservation(ps2x::research::ObservationWriter &writer, std::string_view prefix) const
    {
        if (m_dispatchDepth != 0u)
            throw std::logic_error("IOP observation requires an unwound INTRMAN service frame");
        const std::string key(prefix);
        writer.value(key + ".schema", 1u);
        writer.scalar(key + ".dispatchDepth", m_dispatchDepth);
        writer.value(key + ".handlers.count", m_handlers.size());
        for (const auto &[irq, handler] : m_handlers)
        {
            const std::string item = key + ".handlers." + std::to_string(irq);
            writer.scalar(item + ".function", handler.function);
            writer.scalar(item + ".argument", handler.argument);
            writer.scalar(item + ".gp", handler.gp);
        }
        writer.value(key + ".enabled.count", m_enabled.size());
        for (const auto &[irq, enabled] : m_enabled)
            writer.scalar(key + ".enabled." + std::to_string(irq), enabled);
    }

    IopIntrman::IopIntrman(IopMemory &memory) noexcept
        : m_memory(memory)
    {
    }

    void IopIntrman::reset()
    {
        m_handlers.clear();
        m_enabled.clear();
        m_dispatchDepth = 0u;
    }

    bool IopIntrman::dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const uint32_t a2 = cpu.gpr[6];
        const uint32_t a3 = cpu.gpr[7];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 3:
            setV0(0u);
            return true;
        case 4: // RegisterIntrHandler
            m_handlers[static_cast<int>(a0)] = {a2, a3, cpu.gpr[28]};
            setV0(0u);
            return true;
        case 5: // ReleaseIntrHandler
            m_handlers.erase(static_cast<int>(a0));
            setV0(0u);
            return true;
        case 6: // EnableIntr
            m_enabled[static_cast<int>(a0)] = true;
            if (a0 < 32u)
                m_memory.setInterruptMask(m_memory.interruptMask() | (1u << a0));
            setV0(0u);
            return true;
        case 7: // DisableIntr
            if (a1 != 0u)
                m_memory.write32(a1, a0);
            if (a0 < 32u)
                m_memory.setInterruptMask(m_memory.interruptMask() & ~(1u << a0));
            m_enabled[static_cast<int>(a0)] = false;
            setV0(0u);
            return true;
        case 8: // CpuDisableIntr
            m_memory.setInterruptControl(0u);
            setV0(0u);
            return true;
        case 9: // CpuEnableIntr
            m_memory.setInterruptControl(1u);
            setV0(0u);
            return true;
        case 14:
            setV0(a0 != 0u
                      ? executor.executeGuestFunctionWithBudget(a0, a1, a2, a3, 0u, cpu.gpr[28], 100000u)
                      : 0u);
            return true;
        case 15:
        case 16:
        case 24:
        case 25:
        case 28:
        case 30:
            setV0(0u);
            return true;
        case 23: // QueryIntrContext: original libsd uses this for event/wait ABI.
            setV0(m_dispatchDepth != 0u ? 1u : 0u);
            return true;
        case 17:
            if (a0 != 0u)
                m_memory.write32(a0, m_memory.interruptControl());
            m_memory.setInterruptControl(0u);
            setV0(0u);
            return true;
        case 18:
            m_memory.setInterruptControl(a0 != 0u ? 1u : 0u);
            setV0(0u);
            return true;
        default:
            return false;
        }
    }

    bool IopIntrman::interruptReady(int irq) const noexcept
    {
        const auto enabled = m_enabled.find(irq);
        const auto handler = m_handlers.find(irq);
        return enabled != m_enabled.end() && enabled->second &&
               handler != m_handlers.end() && handler->second.function != 0u;
    }

    bool IopIntrman::dispatchInterrupt(int irq, IopGuestExecutor &executor) const
    {
        const auto enabled = m_enabled.find(irq);
        if (enabled == m_enabled.end() || !enabled->second)
            return false;
        const auto handler = m_handlers.find(irq);
        if (handler == m_handlers.end() || handler->second.function == 0u)
            return false;

        const ContextGuard context{*this};
        (void)executor.executeGuestFunctionWithBudget(handler->second.function,
                                                      handler->second.argument,
                                                      0u,
                                                      0u,
                                                      0u,
                                                      handler->second.gp,
                                                      100000u);
        return true;
    }
}
