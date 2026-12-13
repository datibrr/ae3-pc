#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gs_privileged_snapshot.h"

// Private worker capability. Use only when the backend also supports
// synchronized presentation. The request and snapshot are copied at enqueue.
// An unconsumed ticket must be taken before enqueuing another one.
class GSDeferredPresentationSink
{
public:
    using CompletedVisitor = void (*)(void*, const GSPresentationRequest&, const PresentationFrame&);

    virtual ~GSDeferredPresentationSink() = default;

    virtual void enqueueSynchronized(const GSPresentationRequest& request,
                                     const GSPrivilegedSnapshot& snapshot) = 0;

    // True consumes one retired ticket, including a deliberately blank frame.
    // False leaves outputs unchanged when there is no ticket or a nonblocking
    // call finds it still pending. A worker failure with a ticket throws.
    virtual bool takeCompletedSynchronized(GSPresentationRequest& request, PresentationFrame& frame,
                                           bool wait) = 0;

    // Inspect a retired ticket in place, including a deliberately blank frame.
    // This never waits for a producer or the worker. The visitor borrows the
    // arguments for its duration and must not call back into this backend.
    virtual bool visitCompletedSynchronized(void* context, CompletedVisitor visitor) const = 0;
};
