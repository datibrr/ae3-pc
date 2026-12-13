#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs_privileged_snapshot.h"

// Private to the three GS adapters. Implementations flush and synchronize
// earlier work before installing the caller's snapshot and presenting it.
class GSSynchronizedPresentationSink
{
public:
    virtual ~GSSynchronizedPresentationSink() = default;
    virtual bool supportsSynchronizedPresentation() const noexcept = 0;
    virtual PresentationFrame presentSynchronized(const GSPresentationRequest& request,
                                                   const GSPrivilegedSnapshot& snapshot) = 0;
};
