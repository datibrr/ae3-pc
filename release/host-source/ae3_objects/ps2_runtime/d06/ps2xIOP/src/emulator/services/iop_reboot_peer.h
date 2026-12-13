#pragma once

namespace ps2x::iop::detail
{
    class IopRebootState;

    // Optional private host side channel. It observes actual EE register writes;
    // it neither fabricates transfers nor changes the public IopHost interface.
    class IopRebootPeer
    {
    public:
        virtual ~IopRebootPeer() = default;
        virtual void attachIopRebootState(IopRebootState &state) = 0;
        virtual void detachIopRebootState(IopRebootState &state) noexcept = 0;
    };
}
