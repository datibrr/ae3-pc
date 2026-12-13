#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Private capability, deliberately outside the public backend ABI.
#include "runtime/gs/gs_backend.h"
#include <array>
#include <cstdint>
#include <memory>

struct GSRegisters;
struct GSCrtPresentationHint
{
    bool known=false;
    uint32_t videoMode=0,interlaced=0,frameMode=0;
};
struct GSCrtHintBinding;
// Binding has exactly the hardware backend's lifetime; registry holds weak
// references only. Neither a host pointer nor a lock crosses the worker/DLL.
std::shared_ptr<GSCrtHintBinding> bindGsCrtPresentationHint(const GSRegisters& registers);
void recordGsCrtPresentationHint(const GSRegisters& registers,uint32_t mode,uint32_t interlaced,uint32_t frameMode);

struct GSPrivilegedSnapshot
{
    // PMODE,SMODE1,SMODE2,SRFSH,SYNCH1,SYNCH2,SYNCV,DISPFB1,DISPLAY1,
    // DISPFB2,DISPLAY2,EXTBUF,EXTDATA,EXTWRITE,BGCOLOR,CSR,IMR,BUSDIR,SIGLBLID.
    std::array<uint64_t,19> values{};
    uint64_t vsyncTick=0;
    GSCrtPresentationHint crt;
};

class GSPrivilegedSnapshotSink
{
public:
    virtual ~GSPrivilegedSnapshotSink()=default;
    virtual bool wantsPrivilegedSnapshots() const noexcept=0;
    virtual void preparePrivilegedSnapshot(const GSPrivilegedSnapshot& snapshot)=0;
    // Called on the backend's owning worker before its resources are destroyed.
    // Failures remain on the worker's normal throwing completion channel.
    virtual void closeOwnedBackend() {}
};

// Called only in the EE presentation preparation. No MMIO getter is invoked.
// The fixed scheduler's VBlank executor owns the non-atomic register writes;
// backend workers consume an owned value copy, never this live reference.
GSPrivilegedSnapshot captureGSPrivilegedSnapshot(const GSRegisters& registers,uint64_t requestTick);
