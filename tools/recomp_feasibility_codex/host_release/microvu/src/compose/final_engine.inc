// Private transaction only. No callback or descriptor borrows caller state after RunFinal returns.
#include <type_traits>

bool g_ae3FinalEnabled = false;
const Ae3MicroVuBlockV1** g_ae3FinalTraceCursor = nullptr;

namespace
{
    constexpr uint8_t kNoFinalFault = 0xffu;
    constexpr uint8_t kInvalidFinalBlock = 0xfeu;

    struct FinalDescriptor
    {
        Ae3MicroVuBlockV1 block;
        uint8_t firstFaultByHalts[4];
    };
    static_assert(std::is_standard_layout_v<FinalDescriptor>);

    void cacheFinalBlockChecks(FinalDescriptor& descriptor)
    {
        const auto& block = descriptor.block;
        const uint32_t start = block.packed & 0xffffu;
        const uint32_t pairs = block.packed >> 16u;
        if ((start & 7u) != 0u || start >= 16384u || pairs == 0u || block.lastDelayedReg >= 16u)
        {
            for (auto& fault : descriptor.firstFaultByHalts)
                fault = kInvalidFinalBlock;
            return;
        }

        for (uint32_t halts = 0u; halts < 4u; ++halts)
        {
            uint32_t faultPair = UINT32_MAX;
            uint8_t faultKind = kNoFinalFault;
            const auto consider = [&](uint32_t at, uint8_t kind) {
                if (at < faultPair || (at == faultPair && kind < faultKind))
                {
                    faultPair = at;
                    faultKind = kind;
                }
            };
            consider(block.firstReserved, 0u);
            if (halts & 1u) consider(block.firstD, 1u);
            if (halts & 2u) consider(block.firstT, 1u);
            consider(block.firstMultipleVi, 2u);
            consider(block.firstEfu, 3u);
            descriptor.firstFaultByHalts[halts] = faultPair == UINT32_MAX ? kNoFinalFault : faultKind;
        }
    }

    std::deque<FinalDescriptor> finalDescriptors;
    std::vector<const Ae3MicroVuBlockV1*> finalTrace;
    Ae3MicroVuDescribeV1 finalDescribe = nullptr;
    void* finalDescribeContext = nullptr;
    uint32_t finalUnsupported = 0u;
    const Ae3MicroVuBlockV1 unsupportedFinalDescriptor{};
    constexpr size_t kFinalDescriptorLimit = 65536u;

    void setFinalMode(bool enabled, Ae3MicroVuDescribeV1 describe)
    {
        if (g_ae3FinalEnabled == enabled && (!enabled || finalDescribe == describe))
            return;
        // Reset, rather than Clear, discards all previously compiled pointers,
        // including microVU's cached old programs, before descriptor storage is freed.
        CpuMicroVU1.Reset();
        haveCode = false;
        finalDescriptors.clear();
        finalUnsupported = 0u;
        g_ae3FinalEnabled = enabled;
        finalDescribe = describe;
    }

    bool composeFinal(Ae3MicroVuFinalResultV1& result, uint32_t enabledHalts)
    {
        auto& summary = result.summary;
        const uint32_t haltMode = enabledHalts & 3u;
        size_t delayedIndex = 0u;
        uint64_t delayedBase = 0u;
        bool delayedHasPriorBlockWrite = false;
        // The result describes only the final delayed writer. Find its prior
        // block write once, after the validated prefix is known.
        const auto finishDelayedWrite = [&]() {
            if (summary.lastDelayedReg == 0u)
                return;
            const auto& delayed = *finalTrace[delayedIndex];
            if (delayed.lastDelayedHadPriorLocal)
            {
                summary.lastDelayedPriorCommitted = delayed.lastDelayedPair - delayed.lastDelayedPriorPair >=
                    delayed.lastDelayedPriorLatency;
                return;
            }
            if (!delayedHasPriorBlockWrite)
            {
                summary.lastDelayedPriorCommitted = 1u;
                return;
            }
            const uint8_t reg = summary.lastDelayedReg;
            uint64_t priorBase = delayedBase;
            for (size_t index = delayedIndex; index != 0u;)
            {
                const auto& prior = *finalTrace[--index];
                priorBase -= prior.packed >> 16u;
                if (prior.writtenVi & (1u << reg))
                {
                    summary.lastDelayedPriorCommitted = delayedBase + delayed.lastDelayedPair -
                        (priorBase + prior.lastViPair[reg]) >= prior.lastViLatency[reg];
                    return;
                }
            }
        };
        const size_t count = static_cast<size_t>(g_ae3FinalTraceCursor - finalTrace.data());
        if (count != result.shadow.blockCount)
        {
            result.status = 3u; result.reason = 3u;
            return false;
        }
        for (size_t index = 0u; index < count; ++index)
        {
            const auto* block = finalTrace[index];
            if (block == &unsupportedFinalDescriptor)
            {
                finishDelayedWrite();
                result.status = 2u; result.reason = finalUnsupported ? finalUnsupported : 1u;
                return false;
            }
            if (!block || block->packed != result.shadow.blockTrace[index])
            {
                finishDelayedWrite();
                result.status = 3u; result.reason = 3u;
                return false;
            }
            // The JIT records the first member of a privately owned descriptor.
            // Skip the two trace sentinels before recovering its enclosing object.
            const auto& descriptor = *reinterpret_cast<const FinalDescriptor*>(block);
            const uint8_t fault = descriptor.firstFaultByHalts[haltMode];
            const uint32_t pairs = block->packed >> 16u;
            if (fault == kInvalidFinalBlock || summary.pairs + pairs > 1000000u)
            {
                finishDelayedWrite();
                result.status = 3u; result.reason = 4u;
                return false;
            }
            if (summary.faultKind == UINT32_MAX && fault != kNoFinalFault)
                summary.faultKind = fault;
            if (block->lastDelayedReg != 0u)
            {
                summary.lastDelayedReg = block->lastDelayedReg;
                const uint8_t reg = block->lastDelayedReg;
                const bool priorBlockWrite = (summary.writtenVi & (1u << reg)) != 0u;
                summary.lastDelayedWrittenBefore = priorBlockWrite || block->lastDelayedHadPriorLocal;
                delayedIndex = index;
                delayedBase = summary.pairs;
                delayedHasPriorBlockWrite = priorBlockWrite;
            }
            summary.finalPairDelaysBranch = block->finalPairDelaysBranch;
            summary.writtenVi |= block->writtenVi;
            summary.writtenAcc |= block->writtenAcc;
            summary.pairs += pairs;
            ++summary.blocks;
            if (block->hasI)
            {
                summary.hasI = 1u;
                summary.lastILiteral = block->lastILiteral;
            }
        }
        finishDelayedWrite();
        result.status = 1u;
        return true;
    }
}

// Compile-time hook; it emits no host callback into the executing block.
const Ae3MicroVuBlockV1* ae3PrepareFinalBlock(uint32_t start, uint32_t count)
{
    if (!finalDescribe || count == 0u || count > 65535u)
    {
        finalUnsupported = 1u;
        return &unsupportedFinalDescriptor;
    }
    if (finalDescriptors.size() >= kFinalDescriptorLimit)
    {
        finalUnsupported = 2u;
        return &unsupportedFinalDescriptor;
    }
    FinalDescriptor descriptor{};
    if (finalDescribe(finalDescribeContext, vuMicro, start, count, &descriptor.block) != 1u ||
        descriptor.block.packed != (start | (count << 16u)))
    {
        finalUnsupported = 1u;
        return &unsupportedFinalDescriptor;
    }
    cacheFinalBlockChecks(descriptor);
    finalDescriptors.push_back(descriptor);
    return &finalDescriptors.back().block;
}
