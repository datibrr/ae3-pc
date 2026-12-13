#pragma once

#include "iop_cpu.h"
#include "ps2x/research_observation.h"
#include <string>
#include <string_view>

namespace ps2x::iop::detail
{
    // Compare individual guest fields, including pending loads and delay slots.
    // A prefix has no trailing dot. Never serialize the host object or padding.
    inline void writeResearchIopCpu(ps2x::research::ObservationWriter &writer,
                                    std::string_view prefix, const IopCpuState &cpu)
    {
        const std::string key(prefix);
        for (size_t index = 0u; index < cpu.gpr.size(); ++index)
            writer.scalar(key + ".gpr." + std::to_string(index), cpu.gpr[index]);
        for (size_t index = 0u; index < cpu.cop0.size(); ++index)
            writer.scalar(key + ".cop0." + std::to_string(index), cpu.cop0[index]);
#define IOP_CPU_FIELD(name) writer.scalar(key + "." #name, cpu.name)
        IOP_CPU_FIELD(hi); IOP_CPU_FIELD(lo); IOP_CPU_FIELD(pc);
        IOP_CPU_FIELD(pendingLoad); IOP_CPU_FIELD(branchPending);
        IOP_CPU_FIELD(stopped); IOP_CPU_FIELD(yielded); IOP_CPU_FIELD(exception);
        if (cpu.pendingLoad)
        {
            IOP_CPU_FIELD(pendingLoadReg); IOP_CPU_FIELD(pendingLoadValue);
        }
        if (cpu.branchPending)
            IOP_CPU_FIELD(branchTarget);
#undef IOP_CPU_FIELD
    }
}
