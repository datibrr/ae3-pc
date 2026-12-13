// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs_privileged_snapshot.h"
#include "runtime/ps2_memory.h"
#include <stdexcept>
#include <map>
#include <mutex>
#include <cerrno>
#include <cfenv>
#include <immintrin.h>
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace
{
    struct PreserveHost
    {
        DWORD lastError=GetLastError(); int error=errno; unsigned mxcsr=_mm_getcsr();
        std::fenv_t floating{}; bool valid=std::fegetenv(&floating)==0;
        ~PreserveHost() { if (valid) (void)std::fesetenv(&floating); _mm_setcsr(mxcsr); errno=error; SetLastError(lastError); }
    };
    std::mutex bindingMutex;
    std::map<const GSRegisters*,std::weak_ptr<GSCrtHintBinding>> bindings;
}
struct GSCrtHintBinding
{
    const GSRegisters* registers;
    std::mutex mutex;
    GSCrtPresentationHint hint;
    explicit GSCrtHintBinding(const GSRegisters& value):registers(&value) {}
    ~GSCrtHintBinding()
    {
        const PreserveHost environment;
        std::lock_guard<std::mutex> lock(bindingMutex);
        const auto it=bindings.find(registers);
        if (it!=bindings.end() && it->second.expired()) bindings.erase(it);
    }
};
std::shared_ptr<GSCrtHintBinding> bindGsCrtPresentationHint(const GSRegisters& registers)
{
    const PreserveHost environment;
    auto result=std::make_shared<GSCrtHintBinding>(registers);
    std::lock_guard<std::mutex> lock(bindingMutex);
    auto& entry=bindings[&registers];
    if (!entry.expired()) throw std::logic_error("GS CRT presentation binding already exists");
    entry=result;return result;
}
namespace
{
    std::shared_ptr<GSCrtHintBinding> findBinding(const GSRegisters& registers)
    {
        std::lock_guard<std::mutex> lock(bindingMutex);
        const auto it=bindings.find(&registers);
        return it==bindings.end()?nullptr:it->second.lock();
    }
    GSCrtPresentationHint readCrtHint(const GSRegisters& registers)
    {
        if (const auto binding=findBinding(registers))
        {
            std::lock_guard<std::mutex> lock(binding->mutex);return binding->hint;
        }
        return {};
    }
}
void recordGsCrtPresentationHint(const GSRegisters& registers,uint32_t mode,uint32_t interlaced,uint32_t frameMode)
{
    const PreserveHost environment;
    if (const auto binding=findBinding(registers))
    {
        std::lock_guard<std::mutex> lock(binding->mutex);
        binding->hint={true,mode,interlaced,frameMode};
    }
}

GSPrivilegedSnapshot captureGSPrivilegedSnapshot(const GSRegisters& g,uint64_t tick)
{
    const PreserveHost environment;
    GSPrivilegedSnapshot result;
    result.values={g.pmode,g.smode1,g.smode2,g.srfsh,g.synch1,g.synch2,g.syncv,
        g.dispfb1,g.display1,g.dispfb2,g.display2,g.extbuf,g.extdata,g.extwrite,g.bgcolor,
        g.csr.load(std::memory_order_acquire),g.imr,g.busdir,g.siglblid};
    result.vsyncTick=tick;
    result.crt=readCrtHint(g);
    if (g.vsyncTick.load(std::memory_order_acquire)!=tick)
        throw std::logic_error("GS privileged snapshot tick changed during EE preparation");
    return result;
}
