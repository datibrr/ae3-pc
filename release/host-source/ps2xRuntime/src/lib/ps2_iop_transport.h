#pragma once

#include "ps2_runtime.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"

#include <utility>
#include <string_view>

class PS2IopTransport
{
public:
    static void configureColdIopBoot(PS2Runtime *runtime, std::string_view profile, std::string_view modulePath)
    {
        if (runtime)
            runtime->m_iopHost->configureColdIopBoot(profile, modulePath);
    }

    static void startConfiguredColdIopBoot(PS2Runtime *runtime)
    {
        if (runtime)
            runtime->m_iopHost->startConfiguredColdIopBoot();
    }

    [[nodiscard]] static bool coldIopBootConfigured(const PS2Runtime *runtime)
    {
        return runtime && runtime->m_iopHost->coldIopBootConfigured();
    }

    [[nodiscard]] static ps2x::iop::RpcAbi selectRpcAbi(
        const PS2Runtime *runtime,
        const ps2x::iop::RpcAbiRequest &request)
    {
        return runtime
                   ? runtime->selectIopRpcAbi(request)
                   : ps2x::iop::RpcAbi::RuntimeDefault;
    }

    [[nodiscard]] static ps2x::iop::RpcResult handleRpc(
        PS2Runtime *runtime,
        uint8_t *rdram,
        R5900Context *context,
        ps2x::iop::RpcRequest request)
    {
        return runtime
                   ? runtime->handleIopRpc(rdram, context, std::move(request))
                   : ps2x::iop::RpcResult{};
    }

    [[nodiscard]] static bool canBindRpc(const PS2Runtime *runtime, uint32_t sid)
    {
        return !runtime || runtime->canBindIopRpc(sid);
    }

    static void notifyTransfer(
        PS2Runtime *runtime,
        uint8_t *rdram,
        const ps2x::iop::SifTransfer &transfer)
    {
        if (runtime)
        {
            runtime->notifyIopSifTransfer(rdram, transfer);
        }
    }

    static void observeSifRegisterClear(PS2Runtime *runtime, uint32_t reg, uint32_t value)
    {
        if (runtime)
            runtime->m_iopHost->observeSifRegisterClear(reg, value);
    }

    static void reset(PS2Runtime *runtime)
    {
        if (runtime)
        {
            runtime->resetIop();
        }
    }
};
