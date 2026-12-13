#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs_synchronized_presentation.h"

// Internal to the GS worker and its D3D11 backend. The worker is the owner
// of both calls. At most one host frame is outstanding.
class GSPipelinedPresentationSink
{
public:
    virtual ~GSPipelinedPresentationSink() = default;
    virtual bool supportsPipelinedPresentation() const noexcept = 0;

    // Return true after submitting the visible frame's staging copy. A blank
    // frame is completed here and leaves no pending download.
    virtual bool beginPipelinedPresentation(const GSPresentationRequest& request,
                                            const GSPrivilegedSnapshot& snapshot) = 0;

    // false means the GPU is still working and the destination was untouched.
    // A blocking completion returns the exact frame or throws.
    virtual bool completePipelinedPresentation(PresentationFrame& frame, bool wait) = 0;
};
