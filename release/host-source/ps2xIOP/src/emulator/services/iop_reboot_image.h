#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2x::iop::detail
{
    struct IopRebootImageMember
    {
        uint32_t tableIndex = 0u;
        uint32_t offset = 0u;
        uint32_t size = 0u;
        uint16_t moduleVersion = 0u;
        std::string diagnosticName;
    };

    struct IopRebootImage
    {
        std::vector<uint8_t> bytes;
        std::array<uint8_t, 32> sha256{};
        std::vector<IopRebootImageMember> members;
    };

    struct IopRebootPreparation
    {
        bool imageValidated = false;
        uint32_t indexedIrxMembers = 0u;
        bool allocatorCapabilityAvailable = false;
        uint32_t originalIrxEntriesStarted = 0u;
        uint32_t originalIrxEntriesReturned = 0u;
        uint32_t activeTableIndex = 0u;
        bool selectedInitializationFailed = false;
        bool selectedCallbacksReturned = false;
        // Capability availability does not certify an entire original module.
        bool fullSysmemModuleCertified = false;
        std::string blockedProvider;
    };
}
