#include "d1_worker_overlap.h"
#include "host_field_pause.h"
#include "../research/ae3_frame_cost_hooks.h"
#include "runtime/ee_scheduler.h"
#include "../research/ae3_warm_checkpoint.h"
#include "ps2x/guest_timing.h"

// Private L1 device hooks; game-facing headers and class layouts remain fixed.
void ps2xIpuSetEeCycle(PS2Memory &, uint64_t) noexcept;
uint64_t ps2xIpuCyclesUntilEvent(const PS2Memory &, uint64_t) noexcept;
void ps2xServiceIpu(PS2Memory &);

#include "ps2_log.h"
#include "ps2_runtime_macros.h"
#include "ps2x/iop/research_failure.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2x/research_observation.h"
#include "Syscalls/Helpers/State.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <iostream>
#include <syncstream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>

#include "poll_batch.h"

extern "C" void ps2xResearchVuBoundaryDispatch(PS2Runtime*,uint32_t,uint32_t) noexcept;
extern "C" void ps2xResearchVuBoundaryAccount(PS2Runtime*,uint32_t,uint32_t) noexcept;

uint32_t ps2xVu1RunIdlePrefix(VU1Interpreter &, uint8_t *, uint32_t,
                            uint8_t *, uint32_t, GS &, PS2Memory *, uint32_t);

// Private CPP-only research gate. This exact source is also native-tested.
namespace research_vu_dispatch
{
    struct Owner
    {
        bool present = false;
        int id = 0;
        const void *context = nullptr;
        uint32_t pc = 0u;
        size_t invocationDepth = 0u;
        uint64_t invocationSequence = 0u;
        bool resumeCompletion = false;
    };
    struct AfterDrain
    {
        Owner owner;
        bool stop = false, debt = false, hardCheckpoint = false, needsInvocationAdmission = false;
        bool timesliceExpired = false;
    };
    enum class Decision : unsigned
    {
        Admitted, NoVuDebt, Stop, DebtRemains, HardCheckpoint, TimesliceExpired, OwnerChanged,
        InvocationChanged, ContextChanged, DirtyPc, ResumeCompletion, InvocationAdmission, Count
    };
    template<class Drain, class Inspect>
    Decision tryDrain(const Owner &before, bool hasDebt, Drain drain, Inspect inspect)
    {
        if (!hasDebt) return Decision::NoVuDebt;
        drain(); // Real processPendingEvents; never add another EE/IOP tick.
        const AfterDrain after = inspect();
        if (after.stop) return Decision::Stop;
        if (after.debt) return Decision::DebtRemains;
        if (after.hardCheckpoint) return Decision::HardCheckpoint;
        if (after.timesliceExpired) return Decision::TimesliceExpired;
        if (!before.present || !after.owner.present || before.id != after.owner.id) return Decision::OwnerChanged;
        if (before.invocationDepth != after.owner.invocationDepth ||
            before.invocationSequence != after.owner.invocationSequence) return Decision::InvocationChanged;
        if (before.context != after.owner.context) return Decision::ContextChanged;
        if (before.pc != after.owner.pc) return Decision::DirtyPc;
        if (before.resumeCompletion || after.owner.resumeCompletion) return Decision::ResumeCompletion;
        if (after.needsInvocationAdmission) return Decision::InvocationAdmission;
        return Decision::Admitted;
    }
    // Complete the part of checkpointDue skipped by its early pending return.
    // No accountCycles or IOP advance is performed here.
    template<class Ready, class Expire, class Renew>
    bool finishTimeslice(uint64_t now, uint64_t sliceEnd, bool hasOwner, Ready ready, Expire expire, Renew renew)
    {
        if (now < sliceEnd) return false;
        if (hasOwner && ready())
        {
            expire();
            return true;
        }
        renew();
        return false;
    }
}


// The horizons are maximum safe spans BEFORE the next device side effect.
// A batch replaces whole old dispatches only; its final boundary dispatch is
// left to the unchanged checkpoint/account/process path.
namespace research_vu_idle_batch
{
    uint32_t dispatchCycles(uint64_t safeSpan, uint32_t debugCountdown) noexcept
    {
        constexpr uint32_t step = EeScheduler::kGuestDispatchCycles;
        const uint64_t debugSpan = (uint64_t(debugCountdown) + 1u) * step;
        const uint64_t representable = std::numeric_limits<uint32_t>::max();
        const uint64_t wholeCycles = std::min({safeSpan, debugSpan, representable}) / step * step;
        return wholeCycles > step ? static_cast<uint32_t>(wholeCycles) : step;
    }

    inline uint32_t prefixDispatchCycles(uint32_t consumed) noexcept
    {
        const uint64_t step = EeScheduler::kGuestDispatchCycles;
        return static_cast<uint32_t>(std::max(step, (uint64_t(consumed) + step - 1u) / step * step));
    }
}

namespace
{
#define IRQ_TRACE_SCALARS(X) \
    X(pc,4) X(insn_count,8) X(hi,8) X(lo,8) X(hi1,8) X(lo1,8) X(sa,4) \
    X(vu0_q,4) X(vu0_p,4) X(vu0_i,4) X(vu0_r,16) X(vu0_acc,16) \
    X(vu0_status,2) X(vu0_acc_overflow,1) X(vu0_mac_flags,4) X(vu0_clip_flags,4) X(vu0_clip_flags2,4) \
    X(vu0_cmsar0,4) X(vu0_cmsar1,4) X(vu0_cmsar2,4) X(vu0_cmsar3,4) \
    X(vu0_vpu_stat,4) X(vu0_vpu_stat2,4) X(vu0_vpu_stat3,4) X(vu0_vpu_stat4,4) \
    X(vu0_tpc,4) X(vu0_tpc2,4) X(vu0_fbrst,4) X(vu0_fbrst2,4) X(vu0_fbrst3,4) \
    X(vu0_fbrst4,4) X(vu0_itop,4) X(vu0_top,4) X(vu0_info,4) X(vu0_xitop,4) X(vu0_pc,4) \
    X(cop0_index,4) X(cop0_random,4) X(cop0_entrylo0,4) X(cop0_entrylo1,4) \
    X(cop0_context,4) X(cop0_pagemask,4) X(cop0_wired,4) X(cop0_badvaddr,4) \
    X(cop0_count,4) X(cop0_entryhi,4) X(cop0_compare,4) X(cop0_status,4) \
    X(cop0_cause,4) X(cop0_epc,4) X(cop0_prid,4) X(cop0_config,4) X(cop0_badpaddr,4) \
    X(cop0_debug,4) X(cop0_perf,4) X(cop0_taglo,4) X(cop0_taghi,4) X(cop0_errorepc,4) \
    X(llbit,4) X(lladdr,4) X(in_delay_slot,1) X(branch_pc,4) X(f_acc,4) X(fcr31,4)
#define IRQ_TRACE_ARRAYS(X) \
    X(r,32,16) X(vu0_vf,32,16) X(vi,16,2) X(vu0_cf,4,4) X(cop2_ccr,32,4) X(f,32,4)

    using ps2x::research::ObservationWriter;

    template <typename Map>
    auto observationKeys(const Map &map)
    {
        std::vector<typename Map::key_type> keys;
        keys.reserve(map.size());
        for (const auto &[key, value] : map)
        {
            (void)value;
            keys.push_back(key);
        }
        std::sort(keys.begin(), keys.end());
        return keys;
    }

    std::string observationIndex(const std::string &name, size_t index)
    {
        return name + "." + std::to_string(index);
    }

    template <typename T>
    void observeRegister(ObservationWriter &writer, const std::string &name, const T &value)
    {
        if constexpr (sizeof(T) == 16)
        {
            // A verified SIMD register has four 32-bit lanes, not object padding.
            std::array<uint32_t, 4> lanes{};
            std::memcpy(lanes.data(), &value, sizeof(value));
            for (size_t lane = 0; lane < lanes.size(); ++lane)
                writer.scalar(observationIndex(name + ".lane", lane), lanes[lane]);
        }
        else
            writer.scalar(name, value);
    }

    void observeContext(ObservationWriter &writer, const std::string &prefix, const R5900Context &context)
    {
#define OBS_CONTEXT_SCALAR(name, width) \
        static_assert(sizeof(R5900Context::name) == width); \
        observeRegister(writer, prefix + "." #name, context.name);
        IRQ_TRACE_SCALARS(OBS_CONTEXT_SCALAR)
#undef OBS_CONTEXT_SCALAR
#define OBS_CONTEXT_ARRAY(name, count, width) \
        static_assert(sizeof(R5900Context::name) == count * width); \
        for (size_t index = 0; index < count; ++index) \
            observeRegister(writer, observationIndex(prefix + "." #name, index), context.name[index]);
        IRQ_TRACE_ARRAYS(OBS_CONTEXT_ARRAY)
#undef OBS_CONTEXT_ARRAY
    }

    void observeWait(ObservationWriter &writer, const std::string &prefix, const EeWaitState &wait)
    {
        writer.scalar(prefix + ".reason", wait.reason);
        writer.value(prefix + ".payload_index", wait.payload.index());
        writer.scalar(prefix + ".opaque_completion_present", static_cast<bool>(wait.completion));
        std::visit([&](const auto &payload)
        {
            using Payload = std::decay_t<decltype(payload)>;
            if constexpr (std::is_same_v<Payload, EeSemaphoreWait>)
                writer.scalar(prefix + ".id", payload.id);
            else if constexpr (std::is_same_v<Payload, EeEventFlagWait>)
            {
                writer.scalar(prefix + ".id", payload.id);
                writer.scalar(prefix + ".bits", payload.bits);
                writer.scalar(prefix + ".mode", payload.mode);
                writer.scalar(prefix + ".resultAddress", payload.resultAddress);
            }
            else if constexpr (std::is_same_v<Payload, EeVSyncWait>)
            {
                writer.scalar(prefix + ".afterTick", payload.afterTick);
                writer.scalar(prefix + ".fixedResult", payload.fixedResult);
            }
            else if constexpr (std::is_same_v<Payload, EeExternalWait>)
            {
                writer.scalar(prefix + ".type", payload.type);
                writer.scalar(prefix + ".token", payload.token);
            }
        }, wait.payload);
    }

    void observeInvocation(ObservationWriter &writer, const std::string &prefix, const GuestInvocation &invocation)
    {
        writer.scalar(prefix + ".kind", invocation.kind);
        writer.scalar(prefix + ".sequence", invocation.sequence);
        writer.scalar(prefix + ".tag", invocation.tag);
        writer.scalar(prefix + ".opaque_onComplete_present", static_cast<bool>(invocation.onComplete));
        observeContext(writer, prefix + ".context", invocation.context);
    }

    void observeEvent(ObservationWriter &writer, const std::string &prefix, const EeEvent &event)
    {
        writer.scalar(prefix + ".type", event.type);
        writer.scalar(prefix + ".id", event.id);
        writer.scalar(prefix + ".value", event.value);
    }

    template <typename Batch>
    void observeEventBatch(ObservationWriter &writer, const std::string &prefix, const Batch &events, size_t index)
    {
        writer.value(prefix + ".count", events.size());
        writer.value(prefix + ".current_index", index);
        for (size_t at = index; at < events.size(); ++at)
        {
            const auto itemPrefix = observationIndex(prefix + ".events", at);
            if constexpr (std::is_same_v<typename Batch::value_type, EeEvent>)
                observeEvent(writer, itemPrefix, events[at]);
            else
            {
                writer.scalar(itemPrefix + ".deadlineCycle", events[at].deadlineCycle);
                writer.scalar(itemPrefix + ".sequence", events[at].sequence);
                observeEvent(writer, itemPrefix + ".event", events[at].event);
            }
        }
    }

    // A due/pending batch has already left its member queue. Expose its live
    // drain position without moving events, invoking callbacks, or changing
    // the scheduler layout. These pointers never enter the observation.
    struct ResearchEventDrain;
    thread_local const ResearchEventDrain *activeResearchEventDrain = nullptr;

    struct ResearchEventDrain
    {
        using WriteBatch = void (*)(ObservationWriter &, const std::string &, const void *, size_t);
        const EeScheduler *scheduler;
        const ResearchEventDrain *previous;
        const char *phase;
        const void *batch;
        WriteBatch write;
        size_t index = 0;

        ResearchEventDrain(const EeScheduler *owner, const char *phaseName, const void *items, WriteBatch writeBatch)
            : scheduler(owner), previous(activeResearchEventDrain), phase(phaseName), batch(items), write(writeBatch)
        {
            activeResearchEventDrain = this;
        }
        ~ResearchEventDrain() { activeResearchEventDrain = previous; }
        ResearchEventDrain(const ResearchEventDrain &) = delete;
        ResearchEventDrain &operator=(const ResearchEventDrain &) = delete;
    };

    // One optional observation per run. Never changes a guest context or queue.
    class ResearchIrqOwnerTrace;
    thread_local ResearchIrqOwnerTrace *activeResearchIrqOwnerTrace = nullptr;

    class ResearchIrqOwnerTrace
    {
    public:
        struct Dispatch
        {
            unsigned role = 0; // 1: selected interrupt; 2: resumed owner.
            uint64_t ordinal = 0;
            uintptr_t contextIdentity = 0;
            uint32_t pc = 0;
            uint64_t instructions = 0;
        };

        explicit ResearchIrqOwnerTrace(EeScheduler &scheduler) noexcept
            : m_scheduler(&scheduler), m_previous(activeResearchIrqOwnerTrace)
        {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
            const char *option = std::getenv("PS2X_RESEARCH_IRQ_OWNER_TRACE");
            m_enabled = option && std::strcmp(option, "1") == 0;
#endif
            activeResearchIrqOwnerTrace = this;
            if (m_enabled)
                emit("armed", nullptr, nullptr);
        }

        ~ResearchIrqOwnerTrace() noexcept
        {
            if (m_enabled && m_stage != Stage::Done)
                emit(m_stage == Stage::Armed ? "handler_not_observed" : "capture_incomplete_at_run_end", nullptr, nullptr);
            activeResearchIrqOwnerTrace = m_previous;
        }

        ResearchIrqOwnerTrace(const ResearchIrqOwnerTrace &) = delete;
        ResearchIrqOwnerTrace &operator=(const ResearchIrqOwnerTrace &) = delete;

        [[nodiscard]] bool belongsTo(const EeScheduler *scheduler) const noexcept
        {
            return m_scheduler == scheduler;
        }

        [[nodiscard]] ResearchIrqOwnerTrace *previous() const noexcept { return m_previous; }

        void delivery(const GuestThread &owner, const GuestInvocation &invocation) noexcept
        {
            if (!m_enabled || m_scheduler->currentThread() != &owner ||
                m_scheduler->currentContext() != &owner.context || m_stage != Stage::Armed ||
                invocation.kind != GuestInvocationKind::Interrupt || invocation.context.pc != 0x284540u ||
                invocation.sequence == 0u || owner.id <= 0 || owner.status != EeThreadStatus::Running ||
                !owner.invocations.empty() || owner.context.pc == 0u)
                return;
            m_ownerIdentity = identity(&owner);
            m_parentIdentity = identity(&owner.context);
            m_threadId = owner.id;
            m_sequence = invocation.sequence;
            m_tag = invocation.tag;
            m_pc = owner.context.pc;
            m_sp = getRegU32(&owner.context, 29);
            m_gp = getRegU32(&owner.context, 28);
            m_ra = getRegU32(&owner.context, 31);
            m_stage = Stage::Handler;
            emit("owner_interrupted_before_push", &owner, &owner.context);
        }

        void beforeDispatch(const GuestThread &owner, Dispatch &dispatch) noexcept
        {
            if (!m_enabled || m_scheduler->currentThread() != &owner || !sameOwner(&owner))
                return;
            const R5900Context &context = owner.activeContext();
            if (m_stage == Stage::Handler && selectedInvocation(&owner))
            {
                if (!m_handlerEntered)
                {
                    if (context.pc != 0x284540u)
                    {
                        cancel("handler_entry_changed", &owner);
                        return;
                    }
                    m_handlerEntered = true;
                    emit("handler_dispatch_enter", &owner, &context);
                }
                dispatch.role = 1u;
            }
            else if ((m_stage == Stage::OwnerDispatch || m_stage == Stage::OwnerReturn) && owner.invocations.empty())
            {
                if (identity(&context) != m_parentIdentity)
                {
                    cancel("parent_context_identity_changed", &owner);
                    return;
                }
                if (m_stage == Stage::OwnerDispatch)
                {
                    if (context.pc != m_pc || getRegU32(&context, 29) != m_sp ||
                        getRegU32(&context, 28) != m_gp || getRegU32(&context, 31) != m_ra)
                    {
                        cancel("owner_control_context_changed_before_resume", &owner);
                        return;
                    }
                    emit("owner_resume_dispatch_enter", &owner, &context);
                    m_stage = Stage::OwnerReturn;
                }
                dispatch.role = 2u;
            }
            if (dispatch.role != 0u)
            {
                dispatch.ordinal = ++m_dispatchOrdinal;
                dispatch.contextIdentity = identity(&context);
                dispatch.pc = context.pc;
                dispatch.instructions = context.insn_count;
            }
        }

        // Called only in the normal path immediately after function(...).
        // A dispatcher-transfer catch or a RAII destructor never reaches this.
        void normalReturn(const Dispatch &dispatch, const GuestThread *owner) noexcept
        {
            if (!m_enabled || dispatch.role == 0u)
                return;
            if (!sameOwner(owner) || owner->status != EeThreadStatus::Running ||
                identity(&owner->activeContext()) != dispatch.contextIdentity)
            {
                cancel("normal_return_owner_or_context_changed", owner);
                return;
            }
            const R5900Context &context = owner->activeContext();
            if (dispatch.role == 1u && m_stage == Stage::Handler && selectedInvocation(owner) && context.pc == 0u)
            {
                emit("handler_normal_return_pc_zero", owner, &context, &dispatch);
                m_stage = Stage::Pop;
            }
            else if (dispatch.role == 2u && m_stage == Stage::OwnerReturn && owner->invocations.empty())
            {
                emit("owner_resume_dispatch_normal_return", owner, &context, &dispatch);
                m_stage = Stage::Done;
            }
        }

        void transfer(const Dispatch &dispatch, const GuestThread *owner) noexcept
        {
            if (!m_enabled || dispatch.role == 0u || m_stage == Stage::Done)
                return;
            bool &seen = dispatch.role == 1u ? m_handlerTransferSeen : m_ownerTransferSeen;
            if (!seen)
            {
                seen = true;
                emit(dispatch.role == 1u ? "handler_dispatch_transfer_not_return" : "owner_dispatch_transfer_not_return",
                     owner, owner ? &owner->activeContext() : nullptr, &dispatch);
            }
        }

        void beforePop(const GuestThread &owner, const GuestInvocation &invocation) noexcept
        {
            if (!m_enabled || m_stage == Stage::Armed || m_stage == Stage::Done || invocation.sequence != m_sequence)
                return;
            if (!sameOwner(&owner) || m_stage != Stage::Pop || !selectedInvocation(&owner) || invocation.context.pc != 0u)
            {
                cancel("invocation_pop_without_positive_normal_return", &owner);
                return;
            }
            emit("selected_invocation_pop_begin", &owner, &invocation.context);
        }

        void afterPop(const GuestThread &owner, uint64_t sequence) noexcept
        {
            if (!m_enabled || m_stage != Stage::Pop || sequence != m_sequence)
                return;
            if (!sameOwner(&owner) || !owner.invocations.empty() || identity(&owner.context) != m_parentIdentity)
            {
                cancel("parent_not_restored_after_pop", &owner);
                return;
            }
            emit("owner_restored_after_pop", &owner, &owner.context);
            m_stage = Stage::OwnerDispatch;
        }

        void cancel(const char *reason, const GuestThread *owner = nullptr) noexcept
        {
            if (!m_enabled || m_stage == Stage::Armed || m_stage == Stage::Done)
                return;
            emit(reason, owner, owner ? &owner->activeContext() : nullptr);
            m_stage = Stage::Done;
        }

        void cancelOwner(const GuestThread &owner) noexcept
        {
            if (sameOwner(&owner))
                cancel("owner_dormant_or_deleted", &owner);
        }

    private:
        enum class Stage { Armed, Handler, Pop, OwnerDispatch, OwnerReturn, Done };
        struct Field { const char *name; int index; size_t offset; size_t bytes; };
        static uintptr_t identity(const void *pointer) noexcept { return reinterpret_cast<uintptr_t>(pointer); }
        bool sameOwner(const GuestThread *owner) const noexcept
        {
            return owner && identity(owner) == m_ownerIdentity && owner->id == m_threadId;
        }
        bool selectedInvocation(const GuestThread *owner) const noexcept
        {
            return sameOwner(owner) && !owner->invocations.empty() &&
                   owner->invocations.back().sequence == m_sequence &&
                   owner->invocations.back().kind == GuestInvocationKind::Interrupt;
        }

        static const std::array<Field, 212> &fields() noexcept
        {
            static const auto result = []
            {
                std::array<Field, 212> result{};
                size_t cursor = 0;
#define IRQ_TRACE_SCALAR(name,width) static_assert(sizeof(R5900Context::name) == width); result[cursor++] = {#name,-1,offsetof(R5900Context,name),width};
                IRQ_TRACE_SCALARS(IRQ_TRACE_SCALAR)
#undef IRQ_TRACE_SCALAR
#define IRQ_TRACE_ARRAY(name,count,width) static_assert(sizeof(R5900Context::name) == count*width); for (size_t index=0; index<count; ++index) result[cursor++] = {#name,static_cast<int>(index),offsetof(R5900Context,name)+index*width,width};
                IRQ_TRACE_ARRAYS(IRQ_TRACE_ARRAY)
#undef IRQ_TRACE_ARRAY
                return result;
            }();
            return result;
        }

        void emit(const char *event, const GuestThread *owner, const R5900Context *context, const Dispatch *dispatch = nullptr) noexcept
        {
            try
            {
                std::ostringstream message;
                message << "[research-irq-owner] {\"event\":\"" << event << "\",\"record\":" << ++m_record
                        << ",\"scheduler_identity\":\"0x" << std::hex << identity(m_scheduler)
                        << "\",\"owner_identity\":\"0x" << m_ownerIdentity
                        << "\",\"parent_context_identity\":\"0x" << m_parentIdentity
                        << "\",\"context_identity\":\"0x" << identity(context) << std::dec
                        << "\",\"sequence\":" << m_sequence << ",\"tag\":" << m_tag
                        << ",\"owner_thread\":" << m_threadId << ",\"observed_thread\":" << (owner ? owner->id : 0);
                if (dispatch)
                    message << ",\"dispatch_ordinal\":" << dispatch->ordinal << ",\"dispatch_entry_pc\":" << dispatch->pc
                            << ",\"entry_insn_count\":" << dispatch->instructions
                            << ",\"insn_count_advanced\":" << (context && context->insn_count > dispatch->instructions ? "true" : "false");
                if (context)
                {
                    message << ",\"pc\":" << context->pc << ",\"sp\":" << getRegU32(context,29)
                            << ",\"gp\":" << getRegU32(context,28) << ",\"ra\":" << getRegU32(context,31)
                            << ",\"cop0_status\":" << context->cop0_status << ",\"fields\":{";
                    bool first = true;
                    for (const Field &field : fields())
                    {
                        if (!first) message << ',';
                        first = false;
                        message << '"' << field.name;
                        if (field.index >= 0) message << '.' << field.index;
                        message << "\":\"";
                        const auto *bytes = reinterpret_cast<const uint8_t *>(context) + field.offset;
                        static constexpr char digits[] = "0123456789abcdef";
                        for (size_t index=0; index<field.bytes; ++index)
                            message << digits[bytes[index] >> 4] << digits[bytes[index] & 15];
                        message << '"';
                    }
                    message << '}';
                }
                message << "}\n";
                std::osyncstream(std::cerr) << message.str();
            }
            catch (...)
            {
                m_enabled = false; // Observation failure never changes guest execution.
            }
        }

        EeScheduler *m_scheduler;
        ResearchIrqOwnerTrace *m_previous;
        bool m_enabled = false;
        Stage m_stage = Stage::Armed;
        uintptr_t m_ownerIdentity = 0, m_parentIdentity = 0;
        int m_threadId = 0;
        uint64_t m_sequence = 0, m_tag = 0, m_record = 0, m_dispatchOrdinal = 0;
        uint32_t m_pc = 0, m_sp = 0, m_gp = 0, m_ra = 0;
        bool m_handlerEntered = false, m_handlerTransferSeen = false, m_ownerTransferSeen = false;
    };

    // Passive research data only: do not read MMIO through mutating accessors.
    void researchIrqFenceTrace(EeScheduler &scheduler,
                               PS2Runtime &runtime,
                               const char *phase,
                               const std::deque<GuestInvocation> &pending,
                               const std::unordered_map<int, GuestThread> &threads,
                               const std::unordered_map<int, EeIrqHandler> &handlers,
                               const GuestInvocation *admitting = nullptr) noexcept
    {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
        try
        {
            static thread_local const bool enabled = []
            {
                const char *option = std::getenv("PS2X_RESEARCH_IRQ_FENCE_TRACE");
                return option && std::strcmp(option, "1") == 0;
            }();
            static thread_local uint32_t records = 0u;
            constexpr uint32_t recordLimit = 2048u, arrayLimit = 32u;
            if (!enabled || records >= recordLimit)
                return;
            const uint32_t record = ++records;
            const PS2Memory &memory = runtime.memory();
            const auto rawIo = [&memory](uint32_t address)
            {
                const auto found = memory.m_ioRegisters.find(address);
                return found == memory.m_ioRegisters.end() ? 0u : found->second;
            };
            const GuestThread *owner = scheduler.currentThread();
            const R5900Context *active = scheduler.currentContext();
            std::ostringstream message;
            message << "[research-irq-fence] {\"schema\":1,\"phase\":\"" << phase
                    << "\",\"record\":" << record << ",\"record_limit\":" << recordLimit
                    << ",\"record_limit_reached\":" << (record == recordLimit ? "true" : "false")
                    << ",\"array_limit\":" << arrayLimit
                    << ",\"ee_cycle\":" << scheduler.currentCycle()
                    << ",\"i_stat_raw\":" << rawIo(0x1000F000u)
                    << ",\"i_mask_raw\":" << rawIo(0x1000F010u)
                    << ",\"mark_raw\":" << memory.vif1_regs.mark
                    << ",\"vif_stat_raw\":" << memory.vif1_regs.stat
                    << ",\"vif_err_raw\":" << memory.vif1_regs.err
                    << ",\"published_cop0_status_raw\":" << runtime.cpu().cop0_status
                    << ",\"current_tid\":" << (owner ? owner->id : 0)
                    << ",\"base_pc_raw\":" << (owner ? owner->context.pc : 0u)
                    << ",\"active_pc_raw\":" << (active ? active->pc : 0u)
                    << ",\"active_cop0_status_raw\":";
            if (active)
                message << active->cop0_status;
            else
                message << "null";
            message << ",\"cause_identity\":\"current_a0_only_not_persistent_source\"";
            const auto emitInvocation = [&message](const GuestInvocation &invocation)
            {
                message << "{\"sequence\":" << invocation.sequence
                        << ",\"kind\":" << static_cast<uint32_t>(invocation.kind)
                        << ",\"tag\":" << invocation.tag
                        << ",\"pc_raw\":" << invocation.context.pc
                        << ",\"a0_raw\":" << getRegU32(&invocation.context, 4)
                        << ",\"a1_raw\":" << getRegU32(&invocation.context, 5) << "}";
            };
            message << ",\"admitting\":";
            if (admitting)
                emitInvocation(*admitting);
            else
                message << "null";
            uint64_t pendingCount = 0u, activeCount = 0u, matchingCount = 0u;
            uint32_t emitted = 0u;
            message << ",\"pending_total\":" << pending.size() << ",\"pending_interrupts\":[";
            for (const GuestInvocation &invocation : pending)
            {
                if (invocation.kind != GuestInvocationKind::Interrupt)
                    continue;
                ++pendingCount;
                if (emitted >= arrayLimit)
                    continue;
                if (emitted++) message << ',';
                emitInvocation(invocation);
            }
            message << "],\"pending_interrupt_count\":" << pendingCount;
            emitted = 0u;
            message << ",\"active_interrupts\":[";
            for (const auto &[id, thread] : threads)
            {
                for (const GuestInvocation &invocation : thread.invocations)
                {
                    if (invocation.kind != GuestInvocationKind::Interrupt)
                        continue;
                    ++activeCount;
                    if (emitted >= arrayLimit)
                        continue;
                    if (emitted++) message << ',';
                    message << "{\"tid\":" << id << ",\"invocation\":";
                    emitInvocation(invocation);
                    message << '}';
                }
            }
            message << "],\"active_interrupt_count\":" << activeCount;
            emitted = 0u;
            message << ",\"cause5_handlers\":[";
            for (const auto &[id, handler] : handlers)
            {
                if (handler.cause != 5u)
                    continue;
                ++matchingCount;
                if (emitted >= arrayLimit)
                    continue;
                if (emitted++) message << ',';
                message << "{\"id\":" << id << ",\"pc_raw\":" << handler.handler
                        << ",\"enabled\":" << (handler.enabled ? "true" : "false")
                        << ",\"bound\":" << (runtime.hasFunction(handler.handler) ? "true" : "false")
                        << ",\"order\":" << handler.order << '}';
            }
            message << "],\"cause5_handler_count\":" << matchingCount << "}\n";
            std::osyncstream(std::cerr) << message.str();
        }
        catch (...)
        {
            // Diagnostics must not change guest exception or scheduling behavior.
        }
#else
        (void)scheduler; (void)runtime; (void)phase; (void)pending;
        (void)threads; (void)handlers; (void)admitting;
#endif
    }

    ResearchIrqOwnerTrace *researchIrqOwnerTraceFor(const EeScheduler *scheduler) noexcept
    {
        for (auto *trace = activeResearchIrqOwnerTrace; trace; trace = trace->previous())
            if (trace->belongsTo(scheduler))
                return trace;
        return nullptr;
    }

#undef IRQ_TRACE_SCALARS
#undef IRQ_TRACE_ARRAYS

    // The identical EE kernel error values come from Helpers/State.h.

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;
    constexpr auto kVBlankPeriod = std::chrono::microseconds(ps2x::timing::kEeFieldMicroseconds);
    // Bounded PAL interlaced profile: PCSX2 Counters.cpp vSyncInfoCalc,
    // 625 lines at 25 frames/s, with 24.5 lines from INTC2 to INTC3.
    // This source contract does not model the separate delayed GS CSR edge.
    constexpr auto kVBlankDuration = std::chrono::microseconds(
        ps2x::timing::kGuestPal50Hz ? 1568ull : ps2x::timing::kEeVblankMicroseconds);
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;

    // Status is a live CPU register. Thread/frame snapshots are execution views.
    void captureStatus(PS2Runtime &runtime, const R5900Context &context)
    {
        runtime.cpu().cop0_status = context.cop0_status;
    }

    void restoreStatus(PS2Runtime &runtime, R5900Context &context)
    {
        context.cop0_status = runtime.cpu().cop0_status;
    }

    void captureExecutingStatus(PS2Runtime &runtime, EeScheduler &scheduler)
    {
        if (scheduler.isExecutingGuest())
            if (const R5900Context *context = scheduler.currentContext())
                captureStatus(runtime, *context);
    }

    // D_STAT layout (original kernel 0x800004c0 / 0x8000de3c): status bits 0..9, 13, 14, 15; mask bits 16..25, 29, 30 (cause + 16); status bit 15 is always enabled.
    constexpr uint32_t kDmacStatusBits = 0xE3FFu;
    constexpr uint32_t kDmacMaskCauses = 0x63FFu;
    constexpr uint32_t kDmacAlwaysEnabled = 0x8000u;
    constexpr uint32_t kDStatAddress = 0x1000E010u;

    uint32_t dmacDeliverable(uint32_t dstat)
    {
        return dstat & kDmacStatusBits & (((dstat >> 16) & kDmacMaskCauses) | kDmacAlwaysEnabled);
    }

    bool cpuInterruptsEnabled(const R5900Context &context, bool dmac)
    {
        const uint32_t status = context.cop0_status;
        const uint32_t lineMask = dmac ? 0x800u : 0x400u;
        return (status & 0x10007u) == 0x10001u && (status & lineMask) != 0u;
    }

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    constexpr uint64_t kVBlankPeriodCycles = microsecondsToEeCycles(ps2x::timing::kEeFieldMicroseconds);
    // PCSX2 vSyncInfoCalc PAL interlaced GSBlank: three scanlines.
    constexpr uint64_t kGsVSyncDelayCycles = ps2x::timing::kEeClockHz * 3ull / 15625ull;
    constexpr auto kGsVSyncDelay = std::chrono::microseconds(192);
    constexpr uint64_t kVBlankDurationCycles = ps2x::timing::kGuestPal50Hz
        ? ps2x::timing::kEeClockHz * 49ull / (15625ull * 2ull)
        : microsecondsToEeCycles(ps2x::timing::kEeVblankMicroseconds);
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }

    // Opt-in passive observation of resumed original lua_open 0x3eed28 (ELF aad6ae76).
    // Prologue addiu sp,-16 / sd s0,0(sp) / sd ra,8(sp); return jr ra 0x3eed94 with
    // delay addiu sp,16. Resume points follow the four jal: 3eed3c/60/78/88.
    // Reads guest RAM only; never changes a guest context, queue or return value.
    struct ResearchLuaOpenResume
    {
        bool armed = false;
        bool raReadable = false;
        int threadId = 0;
        const R5900Context *context = nullptr; // identity only, never dereferenced later
        std::size_t invocationDepth = 0u;
        uint32_t resumePc = 0u;
        uint32_t bodySp = 0u;
        uint32_t savedRa = 0u;
        uint64_t serial = 0u;
    };

    bool researchLuaOpenResumeEnabled() noexcept
    {
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
        static const bool enabled = []
        {
            const char *option = std::getenv("PS2X_RESEARCH_LUA_OPEN_TRACE");
            return option && std::strcmp(option, "1") == 0;
        }();
        return enabled;
#else
        return false;
#endif
    }

    // 0x3eed28 itself is dispatched here when dispatchGuestBranch deferred the call.
    bool isAe3LuaOpenResumePc(uint32_t pc) noexcept
    {
        return pc == 0x3eed28u || pc == 0x3eed3cu || pc == 0x3eed60u || pc == 0x3eed78u ||
               pc == 0x3eed88u;
    }

    bool readResearchGuestU32(const uint8_t *rdram, uint32_t address, uint32_t &out) noexcept
    {
        out = 0u;
        if (!rdram || (address & 3u) != 0u || address > PS2_RAM_SIZE - sizeof(uint32_t))
            return false;
        std::memcpy(&out, rdram + address, sizeof(out));
        return true;
    }

    ResearchLuaOpenResume armResearchLuaOpenResume(const GuestThread &running,
                                                   const R5900Context &context,
                                                   int threadId,
                                                   const uint8_t *rdram) noexcept
    {
        static uint64_t serial = 0u;
        ResearchLuaOpenResume resume{};
        resume.armed = true;
        resume.threadId = threadId;
        resume.context = &context;
        resume.invocationDepth = running.invocations.size();
        resume.resumePc = context.pc;
        const uint32_t sp = getRegU32(&context, 29);
        if (resume.resumePc == 0x3eed28u)
        {
            // Before the prologue: ra is still live and the body sp will be sp-16.
            resume.bodySp = sp - 16u;
            resume.savedRa = getRegU32(&context, 31);
            resume.raReadable = sp >= 16u;
        }
        else
        {
            resume.bodySp = sp;
            // sd ra,8(sp): the low word is the caller return address.
            resume.raReadable = sp <= PS2_RAM_SIZE - 0x10u &&
                                readResearchGuestU32(rdram, sp + 8u, resume.savedRa);
        }
        resume.serial = ++serial;
        try
        {
            std::ostringstream message;
            message << "[ae3-lua-open] phase=resume_entry rserial=" << resume.serial << std::hex
                    << " pc=" << resume.resumePc << " sp=" << resume.bodySp
                    << " saved_ra=" << resume.savedRa << std::dec
                    << " ra_readable=" << (resume.raReadable ? 1u : 0u) << " thread=" << threadId
                    << " depth=" << resume.invocationDepth << '\n';
            std::osyncstream(std::cerr) << message.str();
        }
        catch (...)
        {
            // Observation failure never changes guest execution.
        }
        return resume;
    }

    // Counts as return only after the real jr ra: same thread, same context identity,
    // same invocation depth, pc == saved caller RA and sp == body sp + 16.
    void finishResearchLuaOpenResume(const ResearchLuaOpenResume &resume,
                                     const char *outcome,
                                     int threadId,
                                     const GuestThread *thread,
                                     const R5900Context *active,
                                     const uint8_t *rdram) noexcept
    {
        const bool sameOwner = active != nullptr && thread != nullptr &&
                               active == resume.context && threadId == resume.threadId &&
                               thread->invocations.size() == resume.invocationDepth;
        const uint32_t pc = active ? active->pc : 0u;
        const uint32_t sp = active ? getRegU32(active, 29) : 0u;
        // The original jr ra 0x3eed94 must be the observed last branch, completed
        // with its delay slot; the 16-byte frame must lie inside 32 MiB RAM.
        const bool returned = std::strcmp(outcome, "normal") == 0 && sameOwner &&
                              resume.raReadable && pc == resume.savedRa &&
                              active->branch_pc == 0x3eed94u && !active->in_delay_slot &&
                              resume.bodySp <= PS2_RAM_SIZE - 16u && sp == resume.bodySp + 16u;
        if (!returned)
        {
            try
            {
                std::ostringstream message;
                message << "[ae3-lua-open] phase=resume_incomplete rserial=" << resume.serial
                        << " outcome=" << outcome << std::hex << " pc=" << pc << " sp=" << sp << std::dec
                        << " same_owner=" << (sameOwner ? 1u : 0u) << " init_claim=0\n";
                std::osyncstream(std::cerr) << message.str();
            }
            catch (...)
            {
                // Observation failure never changes guest execution.
            }
            return;
        }
        // Same structure test as the dispatchGuestBranch hook: tt, l_G, mainthread.
        const uint32_t l = getRegU32(active, 2);
        uint32_t g = 0u;
        uint32_t backlink = 0u;
        const bool lReadable = rdram && l != 0u && (l & 3u) == 0u && l <= PS2_RAM_SIZE - 0x14u;
        const uint32_t tt = lReadable ? rdram[l + 4u] : 0u;
        const bool gReadable = lReadable && readResearchGuestU32(rdram, l + 0x10u, g) && g != 0u &&
                               g <= PS2_RAM_SIZE - 0x58u;
        const bool backlinkReadable = gReadable && readResearchGuestU32(rdram, g + 0x54u, backlink);
        const bool initialized = backlinkReadable && backlink == l && tt == 8u;
        try
        {
            std::ostringstream message;
            message << "[ae3-lua-open] phase=resume_return rserial=" << resume.serial << std::hex
                    << " L=" << l << " tt=" << tt << " g=" << g << " backlink=" << backlink << std::dec
                    << " readable=" << (backlinkReadable ? 1u : 0u)
                    << " initialized=" << (initialized ? 1u : 0u) << '\n';
            std::osyncstream(std::cerr) << message.str();
        }
        catch (...)
        {
            // Observation failure never changes guest execution.
        }
    }
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

namespace current_thread_cache
{
// Thread-map nodes are stable until erase or clear. The generation also
// disqualifies cached entries when a scheduler's address is reused.
std::atomic<uint64_t> generation{0};
thread_local const EeScheduler *executor = nullptr;
struct Entry
{
    const EeScheduler *scheduler = nullptr;
    int id = 0;
    GuestThread *thread = nullptr;
    uint64_t generation = ~uint64_t{0};
};
thread_local Entry entry;
struct ExecutorScope
{
    explicit ExecutorScope(const EeScheduler *scheduler) noexcept : previous(executor)
    {
        executor = scheduler;
    }

    ~ExecutorScope() { executor = previous; }

    const EeScheduler *previous;
};
inline void invalidate() noexcept { generation.fetch_add(1u, std::memory_order_relaxed); }
} // namespace current_thread_cache

EeScheduler::~EeScheduler()
{
    current_thread_cache::invalidate();
    requestStop();
}

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    if (auto *trace = researchIrqOwnerTraceFor(this))
        trace->cancel("scheduler_reset");
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    captureStatus(m_runtime, mainContext);
    m_readyQueues = {};
    current_thread_cache::invalidate();
    m_threads.clear();
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    m_nextInvocationThreadId = -1;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_eeCycle = 0u;
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    m_stopRequested.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_debugPublishCountdown = 0u;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick = 0;
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threads.emplace(main.id, std::move(main));
    m_readyQueues[0].push_back(kMainThreadId);
    scheduleEvent(m_eeCycle + kVBlankPeriodCycles,
                  std::chrono::steady_clock::now() + kVBlankPeriod,
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshot();
}

void EeScheduler::run()
{
    ae3_frame_cost_hooks::executorEnter();
    ae3_frame_cost_hooks::ExecutorExit costExit;
    assertExecutor();
    const current_thread_cache::ExecutorScope threadCacheScope(this);
    if (auto *hostPause = ae3::host::executorFieldPause)
        hostPause->bind(m_eventMutex, m_eventCv, m_stopRequested);
    ResearchIrqOwnerTrace researchIrqOwnerTrace(*this);
    m_running.store(true, std::memory_order_release);

    // Explicit diagnostic opt-in; default retains the original dispatch skip.
    const bool researchDrainDispatch = [] {
        const char *value = std::getenv("PS2X_RESEARCH_VU1_DRAIN_DISPATCH");
        if (!value || std::strcmp(value, "0") == 0) return false;
        if (std::strcmp(value, "1") != 0) throw std::invalid_argument("PS2X_RESEARCH_VU1_DRAIN_DISPATCH requires 0 or 1");
        return true;
    }();
    const bool researchIdleBatch = [] {
        const char *value = std::getenv("PS2X_RESEARCH_VU1_IDLE_BATCH");
        if (!value || std::strcmp(value, "0") == 0) return false;
        if (std::strcmp(value, "1") != 0) throw std::invalid_argument("PS2X_RESEARCH_VU1_IDLE_BATCH requires 0 or 1");
        return true;
    }();
    if (researchIdleBatch && researchDrainDispatch)
        throw std::invalid_argument("VU1 idle batching requires the original blocked EE dispatch policy");
    uint64_t researchIdleBatches = 0u;
    uint64_t researchIdleSkippedDispatches = 0u;
    std::array<uint64_t, static_cast<unsigned>(research_vu_dispatch::Decision::Count)> researchDispatchDecisions{};
    const auto researchDispatchOwner = [&]() {
        research_vu_dispatch::Owner result;
        const GuestThread *owner = currentThread();
        if (!owner) return result;
        result.present = true; result.id = owner->id;
        result.context = &owner->activeContext(); result.pc = owner->activeContext().pc;
        result.invocationDepth = owner->invocations.size();
        result.invocationSequence = owner->invocations.empty() ? 0u : owner->invocations.back().sequence;
        result.resumeCompletion = static_cast<bool>(owner->resumeCompletion);
        return result;
    };
    if (researchDrainDispatch)
        std::fprintf(stderr, "[vu-dispatch-drain] feature=research_vu1_drain_then_dispatch_v1 enabled=1 dispatch=8 generated_checkpoint=32\n");

    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        processPendingEvents();
        if (m_runtime.hasPendingVu1Work())
            continue; // Drain bounded host work without inventing another EE tick.
        if (m_stopRequested.load(std::memory_order_acquire))
        {
            break;
        }

        if (m_currentThreadId == 0)
        {
            GuestThread *next = selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                copyMainContextToRuntime();
                publishIdleDebugContext();
                publishSnapshot();
                waitForEvent();
                continue;
            }
            if (next)
            {
                makeRunning(*next);
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                GuestInvocation invocation = std::move(m_pendingInvocations.front());
                m_pendingInvocations.pop_front();
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                if (invocation.kind == GuestInvocationKind::Interrupt && getRegU32(&invocation.context, 4) == 5u)
                    researchIrqFenceTrace(*this, m_runtime, "admission_idle_before_push", m_pendingInvocations, m_threads, m_intcHandlers, &invocation);
                restoreStatus(m_runtime, invocation.context);
                owner->invocations.push_back(std::move(invocation));
            }
        }

        GuestThread *running = currentThread();
        assert(running != nullptr);
        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            try
            {
                restoreStatus(m_runtime, running->activeContext());
                completion(running->activeContext());
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            catch (...)
            {
                if (R5900Context *active = currentContext())
                    captureStatus(m_runtime, *active);
                m_running.store(false, std::memory_order_release);
                m_guestExecuting.store(false, std::memory_order_release);
                throw;
            }
            if (R5900Context *active = currentContext())
                captureStatus(m_runtime, *active);
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &scheduledContext = running->activeContext();
        restoreStatus(m_runtime, scheduledContext);
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        publishDebugContext(scheduledContext);

        if (scheduledContext.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                captureStatus(m_runtime, scheduledContext);
                if (auto *trace = researchIrqOwnerTraceFor(this))
                    trace->beforePop(*running, running->invocations.back());
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                restoreStatus(m_runtime, running->activeContext());
                if (auto *trace = researchIrqOwnerTraceFor(this))
                    trace->afterPop(*running, completed.sequence);
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                        if (R5900Context *active = currentContext())
                            captureStatus(m_runtime, *active);
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                        if (R5900Context *active = currentContext())
                            captureStatus(m_runtime, *active);
                    }
                    catch (...)
                    {
                        if (R5900Context *active = currentContext())
                            captureStatus(m_runtime, *active);
                        m_running.store(false, std::memory_order_release);
                        m_guestExecuting.store(false, std::memory_order_release);
                        throw;
                    }
                }
                continue;
            }
            makeDormant(*running);
            m_currentThreadId = 0;
            copyMainContextToRuntime();
            publishIdleDebugContext();
            publishSnapshot();
            continue;
        }

        if (!m_pendingInvocations.empty() && running->invocations.empty())
        {
            GuestInvocation invocation = std::move(m_pendingInvocations.front());
            m_pendingInvocations.pop_front();
            if (getRegU32(&invocation.context, 29) == 0u)
            {
                SET_GPR_U32(&invocation.context, 29, invocationStackTop());
            }
            captureStatus(m_runtime, scheduledContext);
            if (auto *trace = researchIrqOwnerTraceFor(this))
                trace->delivery(*running, invocation);
            if (invocation.kind == GuestInvocationKind::Interrupt && getRegU32(&invocation.context, 4) == 5u)
                researchIrqFenceTrace(*this, m_runtime, "admission_current_before_push", m_pendingInvocations, m_threads, m_intcHandlers, &invocation);
            restoreStatus(m_runtime, invocation.context);
            running->invocations.push_back(std::move(invocation));
            continue;
        }

        if (!m_runtime.hasFunction(scheduledContext.pc) &&
            !ae3::research::tryWarmMissingEntry(m_runtime, m_rdram, &scheduledContext, scheduledContext.pc,
                scheduledContext.pc, PS2Runtime::GuestBranchKind::DirectJump, "EE scheduler"))
        {
            if (!running->invocations.empty())
            {
                if (ps2x::iop::research::strictUnimplemented)
                {
                    const GuestInvocation &invocation = running->invocations.back();
                    std::ostringstream message;
                    message << "Strict research: missing nested guest invocation binding kind="
                            << static_cast<uint32_t>(invocation.kind)
                            << " tag=0x" << std::hex << invocation.tag
                            << " pc=0x" << scheduledContext.pc << " ra=0x" << getRegU32(&scheduledContext, 31);
                    m_running.store(false, std::memory_order_release);
                    publishSnapshot();
                    throw ps2x::iop::research::UnimplementedService(message.str());
                }
                scheduledContext.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &scheduledContext,
                                                scheduledContext.pc,
                                                scheduledContext.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }
        // Capture identities before accountCycles: IOP callbacks can already
        // queue work there. No old pointer/reference is dereferenced after drain.
        const auto researchExpectedOwner = researchDrainDispatch ? researchDispatchOwner() : research_vu_dispatch::Owner{};
        bool researchDispatchWasDrained = false;
        // IRQ frames cannot return while EE is blocked; pending invocations
        // keep their original order until the active stack is empty.
        const bool activeIrqInvocation = std::any_of(
            running->invocations.begin(), running->invocations.end(),
            [](const GuestInvocation &invocation) { return invocation.kind == GuestInvocationKind::Interrupt; });
        ps2xResearchVuBoundaryDispatch(&m_runtime,0u,m_runtime.vu1Busy()?1u:0u);
        uint32_t dispatchCycles = kGuestDispatchCycles;
        bool idlePrefixAttempted = false;
        if (researchIdleBatch && m_runtime.m_vu1Running &&
            m_runtime.m_vu1StopReason == VU1Interpreter::StopReason::BudgetExhausted &&
            !m_runtime.hasPendingVu1Work() && !running->resumeCompletion &&
            m_eeCycle >= m_runtime.m_vu1StartEeCycle &&
            m_runtime.m_vu1.state().cycles >= m_runtime.m_vu1StartVuCycle &&
            m_eeCycle - m_runtime.m_vu1StartEeCycle ==
                m_runtime.m_vu1.state().cycles - m_runtime.m_vu1StartVuCycle &&
            (running->invocations.empty() || activeIrqInvocation) &&
            (m_pendingInvocations.empty() || activeIrqInvocation) &&
            !m_rescheduleRequested && !m_timeSliceExpired && m_pendingEeTimerInterrupts == 0u &&
            !m_checkpointPending.load(std::memory_order_acquire) &&
            !m_stopRequested.load(std::memory_order_acquire))
        {
            PS2Memory &memory = m_runtime.memory();
            // No raw deliverable IRQ may rely on an omitted event drain.
            // I_STAT, I_MASK and D_STAT are plain stored latches: their
            // word read validates as a known route and returns the map
            // entry or zero, with no service, completion or insertion.
            const auto latch = [&memory](uint32_t address) noexcept
            {
                const auto entry = memory.m_ioRegisters.find(address);
                return entry == memory.m_ioRegisters.end() ? 0u : entry->second;
            };
            const uint32_t intc = latch(0x1000F000u) & latch(0x1000F010u) & 0x7FFFu;
            if (intc == 0u && dmacDeliverable(latch(kDStatAddress)) == 0u)
            {
                const uint64_t timer = memory.cyclesUntilNextEeTimerInterrupt();
                const uint64_t ipu = ps2xIpuCyclesUntilEvent(memory, m_eeCycle);
                const uint64_t timerSpan = timer == std::numeric_limits<uint64_t>::max() ? timer : (timer == 0u ? 0u : timer - 1u);
                const uint64_t ipuSpan = ipu == std::numeric_limits<uint64_t>::max() ? ipu : (ipu == 0u ? 0u : ipu - 1u);
                const uint64_t iopSpan = m_runtime.m_iopSubsystem->idleEeCyclesUntilBoundary();
                // All device/event limits remain strict. The VU itself stops
                // before its first external pair instead of predicting a span.
                uint64_t safeSpan = std::min({timerSpan, ipuSpan, iopSpan,
                                             uint64_t(m_runtime.m_vu1ExecutionBudget),
                                             std::numeric_limits<uint64_t>::max() - m_eeCycle,
                                             std::numeric_limits<uint64_t>::max() - m_runtime.m_vu1.state().cycles});
                {
                    std::lock_guard lock(m_eventMutex);
                    const uint64_t deadline = m_nextDeadlineCycle.load(std::memory_order_acquire);
                    if (!m_events.empty() || m_checkpointPending.load(std::memory_order_acquire) ||
                        m_stopRequested.load(std::memory_order_acquire))
                        safeSpan = 0u;
                    else if (deadline != 0u)
                        safeSpan = std::min(safeSpan, deadline > m_eeCycle ? deadline - m_eeCycle - 1u : 0u);
                }
                const uint32_t deviceBudget = research_vu_idle_batch::dispatchCycles(safeSpan, m_debugPublishCountdown);
                if (deviceBudget > kGuestDispatchCycles)
                {
                    const uint32_t consumed = ps2xVu1RunIdlePrefix(m_runtime.m_vu1,
                        memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                        memory.getVU1Data(), PS2_VU1_DATA_SIZE, m_runtime.m_gs, &memory, deviceBudget);
                    dispatchCycles = research_vu_idle_batch::prefixDispatchCycles(consumed);
                    idlePrefixAttempted = true;
                }
            }
        }
        if (dispatchCycles != kGuestDispatchCycles)
        {
            const uint32_t skipped = dispatchCycles / kGuestDispatchCycles - 1u;
            // Stop at the next debug publication; never skip a CPU-cache copy.
            m_debugPublishCountdown -= skipped;
            ++researchIdleBatches;
            researchIdleSkippedDispatches += skipped;
        }
        if (idlePrefixAttempted)
        {
            // Account only the prefix rounded to an original dispatch boundary.
            // The ordinary event drain executes any residual 1..7 VU ticks,
            // completion and VIF progress AFTER IOP/timer/IPU accounting.
            // Original busy dispatch returned from checkpointDue immediately
            // after accountCycles set VU debt, before any timeslice mutation.
            accountCycles(dispatchCycles);
            // A full/aligned prefix leaves executed == elapsed, hence no VU
            // debt. Still force the normal drain and keep EE busy-blocked.
            m_checkpointPending.store(true, std::memory_order_release);
            ps2xResearchVuBoundaryDispatch(&m_runtime,1u,m_runtime.vu1Busy()?1u:0u);
            continue;
        }
        if (checkpointDue(dispatchCycles))
        {
            bool admitted = false;
            if (researchDrainDispatch)
            {
                const auto decision = research_vu_dispatch::tryDrain(researchExpectedOwner,
                    m_runtime.hasPendingVu1Work(), [&] { processPendingEvents(); }, [&] {
                        research_vu_dispatch::AfterDrain after;
                        after.owner = researchDispatchOwner();
                        after.stop = m_stopRequested.load(std::memory_order_acquire);
                        after.debt = m_runtime.hasPendingVu1Work();
                        after.hardCheckpoint = m_checkpointPending.load(std::memory_order_acquire);
                        if (!after.stop && !after.debt && !after.hardCheckpoint)
                        {
                            const GuestThread *sliceOwner = currentThread();
                            after.timesliceExpired = research_vu_dispatch::finishTimeslice(m_eeCycle, m_sliceEndCycle,
                                sliceOwner != nullptr, [&] { return hasReadyAtOrAbovePriority(sliceOwner->currentPriority); },
                                [&] { m_rescheduleRequested = true; m_timeSliceExpired = true; },
                                [&] { renewTimeSlice(); });
                        }
                        after.needsInvocationAdmission = after.owner.present &&
                            after.owner.invocationDepth == 0u && !m_pendingInvocations.empty();
                        return after;
                    });
                ++researchDispatchDecisions[static_cast<unsigned>(decision)];
                admitted = decision == research_vu_dispatch::Decision::Admitted;
                researchDispatchWasDrained = admitted;
            }
            if (!admitted)
            {
                ps2xResearchVuBoundaryDispatch(&m_runtime,1u,m_runtime.vu1Busy()?1u:0u);
                continue;
            }
        }

        // Events may erase threads, reallocate invocations or replace context.
        // All values used by the function call are acquired afresh here.
        running = currentThread();
        if (!running) continue;
        R5900Context &context = running->activeContext();
        if (researchDispatchWasDrained) restoreStatus(m_runtime, context);
        PS2Runtime::RecompiledFunction function = m_runtime.lookupFunction(context.pc);

        ResearchIrqOwnerTrace::Dispatch researchIrqDispatch{};
        const ResearchLuaOpenResume luaOpenResume =
            researchLuaOpenResumeEnabled() && isAe3LuaOpenResumePc(context.pc)
                ? armResearchLuaOpenResume(*running, context, m_currentThreadId, m_rdram)
                : ResearchLuaOpenResume{};
        try
        {
            m_insideInterrupt = !running->invocations.empty() && running->invocations.back().kind == GuestInvocationKind::Interrupt;
            m_guestExecuting.store(true, std::memory_order_release);
            m_runtime.syncVu1Status(context);
            if (auto *trace = researchIrqOwnerTraceFor(this))
                trace->beforeDispatch(*running, researchIrqDispatch);
            {
                ae3_frame_costs::Scope costScope(ae3_frame_costs::Leaf::EeIncludingVu0Macro);
                ps2xResearchVuBoundaryDispatch(&m_runtime,2u,m_runtime.vu1Busy()?1u:0u);
                function(m_rdram, &context, &m_runtime);
            }
            if (luaOpenResume.armed)
                finishResearchLuaOpenResume(luaOpenResume, "normal", m_currentThreadId,
                                            currentThread(), currentContext(), m_rdram);
            if (auto *trace = researchIrqOwnerTraceFor(this))
                trace->normalReturn(researchIrqDispatch, currentThread());
            if (R5900Context *active = currentContext())
                captureStatus(m_runtime, *active);
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (const EeDispatcherTransfer &)
        {
            // A transfer is never a return; only the current view is read.
            if (luaOpenResume.armed)
                finishResearchLuaOpenResume(luaOpenResume, "transfer", m_currentThreadId,
                                            currentThread(), currentContext(), m_rdram);
            if (auto *trace = researchIrqOwnerTraceFor(this))
                trace->transfer(researchIrqDispatch, currentThread());
            // The previous reference can have been destroyed by ExitDeleteThread
            // or an invocation-vector reallocation. Only read the current view.
            if (R5900Context *active = currentContext())
                captureStatus(m_runtime, *active);
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (...)
        {
            if (auto *trace = researchIrqOwnerTraceFor(this))
                trace->cancel("guest_exception", currentThread());
            if (R5900Context *active = currentContext())
                captureStatus(m_runtime, *active);
            m_guestExecuting.store(false, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw;
        }

        processPendingEvents();
        applyPendingPreemption();
    }

    if (researchIdleBatch)
        std::fprintf(stderr, "[vu-idle-batch] batches=%llu skipped_dispatches=%llu policy=ee_blocked step=8\n",
                     static_cast<unsigned long long>(researchIdleBatches),
                     static_cast<unsigned long long>(researchIdleSkippedDispatches));

    if (researchDrainDispatch)
    {
        std::fprintf(stderr, "[vu-dispatch-drain] admitted=%llu rejected=", static_cast<unsigned long long>(researchDispatchDecisions[0]));
        uint64_t rejected = 0u;
        for (size_t index = 1u; index != researchDispatchDecisions.size(); ++index) rejected += researchDispatchDecisions[index];
        std::fprintf(stderr, "%llu decisions=", static_cast<unsigned long long>(rejected));
        for (size_t index = 0u; index != researchDispatchDecisions.size(); ++index)
            std::fprintf(stderr, "%s%llu", index ? "," : "", static_cast<unsigned long long>(researchDispatchDecisions[index]));
        std::fputs("\n", stderr);
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
}

void EeScheduler::requestStop()
{
    ae3::host::requestExecutorStop(m_eventMutex, m_eventCv, m_stopRequested, m_checkpointPending);
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        m_checkpointPending.store(true, std::memory_order_release);
    }
    m_eventCv.notify_one();
}

bool EeScheduler::checkpointDue(uint32_t cycles) noexcept
{
    accountCycles(cycles);

    // Only the source-bound P1 32-cycle backedge; no EE state is synthesized.
    auto &pollState = research_poll_batch::state();
    if (!pollState.failed && pollState.enabled && cycles == research_poll_batch::roundCycles)
    {
        const GuestThread *pollOwner = currentThread();
        const R5900Context *pollContext = pollOwner ? &pollOwner->activeContext() : nullptr;
        if (pollContext && pollContext->pc == 0x436270u)
        {
            const uint32_t pollPrefixCycles = research_poll_batch::plan(cycles,
                [pollContext]() -> const R5900Context * { return pollContext; },
                [this, pollOwner](research_poll_batch::State &batch, const R5900Context *context) -> uint32_t {
                    ++batch.candidates;
                    const GuestThread *running = pollOwner;
                    if (!isExecutingGuest() || running == nullptr || running->id <= 0 ||
                        running->status != EeThreadStatus::Running || context != &running->context ||
                        !running->invocations.empty() || running->resumeCompletion || context->in_delay_slot ||
                        GPR_U64(context, 2) != 0u || GPR_U64(context, 3) != 0x1000F000u ||
                        (context->cop0_status & 0x6u) != 0u)
                    {
                        ++batch.ownerRefused;
                        return 0u;
                    }
                    if (m_checkpointPending.load(std::memory_order_acquire) ||
                        m_stopRequested.load(std::memory_order_acquire) || m_pendingEeTimerInterrupts != 0u ||
                        m_rescheduleRequested || m_timeSliceExpired || !m_pendingInvocations.empty() ||
                        m_runtime.vu1Busy() || m_runtime.hasPendingVu1Work())
                    {
                        ++batch.workRefused;
                        return 0u;
                    }
                    PS2Memory &memory = m_runtime.memory();
                    // Plain raw-latch reads: no MMIO routing, ACK or completion service.
                    const auto latch = [&memory](uint32_t address) noexcept {
                        const auto found = memory.m_ioRegisters.find(address);
                        return found == memory.m_ioRegisters.end() ? 0u : found->second;
                    };
                    const uint32_t intc = latch(0x1000F000u), mask = latch(0x1000F010u);
                    const uint32_t dstat = latch(kDStatAddress);
                    if ((intc & 4u) != 0u ||
                        (cpuInterruptsEnabled(*context, false) && (intc & mask & 0x7FFFu) != 0u) ||
                        (cpuInterruptsEnabled(*context, true) && dmacDeliverable(dstat) != 0u) ||
                        (context->cop0_cause & 0x300u) != 0u)
                    {
                        ++batch.irqRefused;
                        return 0u;
                    }
                    const uint64_t iop = m_runtime.m_iopSubsystem->idleEeCyclesUntilBoundary();
                    if (iop == 0u) { ++batch.iopZero; return 0u; }
                    uint64_t safeSpan = std::min({iop,
                        research_poll_batch::before(memory.cyclesUntilNextEeTimerInterrupt()),
                        research_poll_batch::before(ps2xIpuCyclesUntilEvent(memory, m_eeCycle)),
                        research_poll_batch::before(m_sliceEndCycle > m_eeCycle ? m_sliceEndCycle - m_eeCycle : 0u),
                        research_poll_batch::unbounded - m_eeCycle});
                    {
                        std::lock_guard lock(m_eventMutex);
                        const uint64_t deadline = m_nextDeadlineCycle.load(std::memory_order_acquire);
                        if (!m_events.empty() || m_checkpointPending.load(std::memory_order_acquire) ||
                            m_stopRequested.load(std::memory_order_acquire))
                            safeSpan = 0u;
                        else if (deadline != 0u)
                            safeSpan = std::min(safeSpan,
                                research_poll_batch::before(deadline > m_eeCycle ? deadline - m_eeCycle : 0u));
                    }
                    const uint32_t extra = research_poll_batch::additionalCycles(safeSpan);
                    if (extra == 0u || m_checkpointPending.load(std::memory_order_acquire) ||
                        m_stopRequested.load(std::memory_order_acquire))
                    {
                        ++batch.horizonRefused;
                        return 0u;
                    }
                    return extra;
                });
            // Planning has restored its caller environment. Real IOP/SPU2 accounting
            // must retain any original host effects and therefore runs OUTSIDE it.
            if (pollPrefixCycles != 0u)
            {
                auto &batch = pollState;
                uint32_t booked = 0u;
                while (booked < pollPrefixCycles)
                {
                    if (m_checkpointPending.load(std::memory_order_acquire) ||
                        m_stopRequested.load(std::memory_order_acquire))
                        break;
                    const uint64_t cycle = m_eeCycle + booked;
                    const uint64_t deadline = m_nextDeadlineCycle.load(std::memory_order_acquire);
                    if ((deadline != 0u && cycle >= deadline) || cycle >= m_sliceEndCycle)
                        break; // The unchanged due sequence below owns all effects.
                    booked += research_poll_batch::roundCycles;
                }
                // Each booked round has the same stop/event observation and belongs
                // to the idle horizon proven above. Commit only the rounds that passed.
                if (booked != 0u)
                    accountCycles(booked);
                if (booked == 0u) ++batch.horizonRefused;
                else
                {
                    ++batch.batches;
                    batch.additionalRounds += booked / research_poll_batch::roundCycles;
                    batch.additionalCycleCount += booked;
                }
                if (ps2x::iop::research::hasDeferredFailure()) batch.failed = true;
            }
        }
    }
    if (pollState.failed) requestStop();

    if (m_checkpointPending.load(std::memory_order_acquire) ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        return true;
    }

    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
    {
        m_checkpointPending.store(true, std::memory_order_release);
        return true;
    }

    if (m_eeCycle < m_sliceEndCycle)
    {
        return false;
    }

    const GuestThread *running = currentThread();
    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
        return true;
    }

    renewTimeSlice();
    return false;
}

void EeScheduler::accountCycles(uint32_t cycles) noexcept
{
    ps2xResearchVuBoundaryAccount(&m_runtime,cycles,isExecutingGuest()?1u:0u);
    const uint64_t elapsed = std::max<uint64_t>(1u, cycles);
    m_eeCycle += elapsed;
    ps2xIpuSetEeCycle(m_runtime.memory(), m_eeCycle);
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    m_runtime.advanceIopEeCycles(elapsed);
    if (m_pendingEeTimerInterrupts != 0u || m_runtime.hasPendingVu1Work() ||
        ps2xIpuCyclesUntilEvent(m_runtime.memory(), m_eeCycle) == 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp, uint32_t rootFunction)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    target->rootFunction = rootFunction;
    publishSnapshot();
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    if (params.priority < 0 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    const GuestThread *creator = currentThread();
    thread.rootFunction = creator ? creator->rootFunction : 0u;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;
    m_threads.emplace(id, std::move(thread));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    if (auto *trace = researchIrqOwnerTraceFor(this))
        trace->cancelOwner(it->second);
    current_thread_cache::invalidate();
    m_threads.erase(it);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    captureStatus(m_runtime, caller);
    // Normal kernel dispatch: MFC0 Status; ORI 0x13; MTC0 Status; ERET.
    // ERL would select ErrorEPC, not this thread entry. That path is not modeled here.
    if ((caller.cop0_status & 0x4u) != 0u)
        throw ps2x::iop::research::UnimplementedService("StartThread with ERL requires an unmodeled ErrorEPC return");

    target->context = R5900Context{};
    target->context.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    target->context.pc = target->entry;
    target->context.cop0_status = (caller.cop0_status | 0x13u) & ~0x2u;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    // The original CreateThread copies ThreadParam.gp literally, including zero.
    SET_GPR_U32(&target->context, 28, target->gp);
    // Original-Kernel (CreateThread 0x80003c50): Startkontext sp = fp = stack + size - 0x20, ohne Ausrichtung.
    constexpr uint32_t kThreadStartFrameBytes = 0x20u;
    const uint32_t stackTop = target->stack != 0u
                                  ? target->stack + target->stackSize - kThreadStartFrameBytes
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    if (target->stack != 0u)
    {
        SET_GPR_U32(&target->context, 30, stackTop);
    }
    SET_GPR_U32(&target->context, 31, target->rootFunction);
    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    captureStatus(m_runtime, exiting->activeContext());
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        current_thread_cache::invalidate();
        m_threads.erase(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        captureStatus(m_runtime, target->activeContext());
        target->status = EeThreadStatus::Suspended;
        // Keep the physical executor until the normal/i syscall actually transfers.
        // An interrupt-safe caller can still execute DI/EI after this service.
        m_rescheduleRequested = true;
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        setReturnS32(&self->activeContext(), KE_OK);
        return;
    }
    blockCurrent(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, KE_OK, interruptSafe);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 1 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;
    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            for (int p = 0; p < target->currentPriority; ++p)
            {
                if (!m_readyQueues[p].empty())
                {
                    m_rescheduleRequested = true;
                    break;
                }
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    if (self && self->currentPriority == priority)
    {
        captureStatus(m_runtime, self->activeContext());
        enqueueReady(*self);
        // The logical queue position changes now; the executing frame stays live
        // until transferIfRequested/the dispatcher reaches its safe boundary.
        m_rescheduleRequested = true;
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    const GuestThread *owner = currentThread();
    if (owner && std::any_of(owner->invocations.begin(), owner->invocations.end(),
                            [](const GuestInvocation &x) { return x.kind == GuestInvocationKind::Interrupt; }))
        return; // Nested calls still return into the interrupted executor.
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        captureStatus(m_runtime, self->activeContext());
        if (self->status == EeThreadStatus::Running)
            enqueueReady(*self, true);
        m_currentThreadId = 0;
    }
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    if (maxCount <= 0 || initCount < 0 || initCount > maxCount)
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->count == object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::EventFlag,
                             EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (ps2x::iop::research::strictUnimplemented && handler != 0u && !m_runtime.hasFunction(handler))
    {
        const R5900Context *context = currentContext();
        std::ostringstream message;
        message << "Strict research: missing alarm registration binding handler=0x" << std::hex << handler
                << " source_pc=0x" << (context ? context->pc : 0u) << " ticks=" << std::dec << ticks;
        m_guestExecuting.store(false, std::memory_order_release);
        m_insideInterrupt = false;
        m_running.store(false, std::memory_order_release);
        publishSnapshot();
        throw ps2x::iop::research::UnimplementedService(message.str());
    }
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  std::chrono::steady_clock::now() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    // A fresh invocation has the same architectural VF0 as an ordinary thread.
    invocation.context.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    m_checkpointPending.store(true, std::memory_order_release);
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    invocation.context.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    captureStatus(m_runtime, owner->activeContext());
    restoreStatus(m_runtime, invocation.context);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    captureStatus(m_runtime, owner->activeContext());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        it->context.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        restoreStatus(m_runtime, it->context);
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    constexpr uint32_t kInvocationStackSize = 0x4000u;
    const uint32_t top = m_runtime.reserveAsyncCallbackStack(kInvocationStackSize, 16u);
    if (top == 0u)
    {
        throw std::runtime_error("EE invocation stack space exhausted");
    }
    m_invocationStackTops.emplace(key, top);
    return top;
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    // Original kernel (EnableIntc 0x800008c0, DisableIntc 0x80000900, EnableDmac 0x80000940, DisableDmac 0x80000980): line = $a0 mod 32 (sllv); read the
    // register, Enable: bit set -> 0, else toggle write -> 1; Disable: bit clear -> 0, else toggle -> 1. Lines without a mask bit stay "clear".
    // Existing lines: INTC causes 0..14 (AddIntcHandler 0x800018b0), DMAC mask causes 0..9, 13, 14 (D_STAT bits 16..25, 29, 30).
    constexpr uint32_t kIntcCauseMask = 0x7FFFu;
    const uint32_t bit = 1u << (cause & 31u);
    PS2Memory &memory = m_runtime.memory();
    const uint32_t reg = dmac ? kDStatAddress : 0x1000F010u;
    const bool exists = (bit & (dmac ? kDmacMaskCauses : kIntcCauseMask)) != 0u;
    const uint32_t mask = dmac ? (memory.readIORegister(reg) >> 16) & kDmacMaskCauses : memory.readIORegister(reg);
    const bool isSet = exists && (mask & bit) != 0u;
    if (enabled == isSet)
    {
        return 0;
    }
    if (exists)
    {
        memory.writeIORegister(reg, dmac ? bit << 16 : bit);
    }
    return 1;
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    captureExecutingStatus(m_runtime, *this);
    const R5900Context &cpu = m_runtime.cpu();
    if (dmac)
    {
        // Admit one interrupt at a time. A higher-priority callback can ACK or
        // mask a lower pending cause; do not acknowledge/queue it in advance.
        const GuestThread *owner = currentThread();
        const auto isInterrupt = [](const GuestInvocation &invocation)
        { return invocation.kind == GuestInvocationKind::Interrupt; };
        if (std::any_of(m_pendingInvocations.begin(), m_pendingInvocations.end(), isInterrupt) ||
            (owner && std::any_of(owner->invocations.begin(), owner->invocations.end(), isInterrupt)))
            return;
        // D_STAT status is the pending record: a masked completion stays set there until it is unmasked or acknowledged (W1C), so neither a
        // later unmask after an ACK nor a masked drain produces a phantom IRQ. Delivery clears the taken cause first (kernel 0x8000054c), then runs the handlers.
        PS2Memory &memory = m_runtime.memory();
        const uint32_t bit = cause < 16u ? 1u << cause : 0u;
        if ((dmacDeliverable(memory.readIORegister(kDStatAddress)) & bit) == 0u || !cpuInterruptsEnabled(cpu, true))
        {
            return;
        }
        memory.writeIORegister(kDStatAddress, bit);
    }
    else
    {
        if (!cpuInterruptsEnabled(cpu, false))
        {
            return;
        }
        const uint32_t mask = m_runtime.memory().readIORegister(0x1000F010u);
        if (cause >= 15u || (cause < 32u && (mask & (1u << cause)) == 0u))
        {
            return;
        }
    }
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (ps2x::iop::research::strictUnimplemented && handler.enabled && handler.cause == cause &&
            (handler.handler == 0u || !m_runtime.hasFunction(handler.handler)))
        {
            const R5900Context *context = currentContext();
            std::ostringstream message;
            message << "Strict research: missing selected IRQ binding handler=0x" << std::hex << handler.handler
                    << " source_pc=0x" << (context ? context->pc : 0u) << " cause=" << std::dec << cause << " dmac=" << dmac << " id=" << handler.id;
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw ps2x::iop::research::UnimplementedService(message.str());
        }
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    return m_vsyncTick;
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion)});
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion)};
    blockCurrent(std::move(wait));
}

GuestThread *EeScheduler::thread(int id)
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    using namespace current_thread_cache;
    const int id = m_currentThreadId;
    if (executor != this)
        return thread(id);
    if (id != 0 && entry.scheduler == this && entry.id == id &&
        entry.generation == generation.load(std::memory_order_relaxed))
        return entry.thread;
    GuestThread *found = thread(id);
    if (found != nullptr)
        entry = Entry{this, id, found, generation.load(std::memory_order_relaxed)};
    return found;
}

const GuestThread *EeScheduler::currentThread() const
{
    using namespace current_thread_cache;
    const int id = m_currentThreadId;
    if (executor == this && id != 0 && entry.scheduler == this && entry.id == id &&
        entry.generation == generation.load(std::memory_order_relaxed))
        return entry.thread;
    return thread(id);
}

int EeScheduler::currentThreadId() const noexcept
{
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    captureStatus(m_runtime, ctx);
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::writeResearchObservation(std::ostream &output) const
{
    assertExecutor();
    if (m_executorThread != std::this_thread::get_id() || isExecutingGuest())
        throw std::logic_error("EE observation requires the quiescent guest executor");

    // Buffer under the existing state locks; never hold them across file I/O.
    // No MMIO read, context synchronization, snapshot publication or polling.
    std::ostringstream captured(std::ios::out | std::ios::binary);
    ObservationWriter writer(captured);
    writer.value("ee.schema", 1);
    writer.value("ee.quiescent", 1);
    writer.value("ee.coverage.context_fields", 212);
    writer.value("ee.coverage.opaque_captures", 0);
    writer.value("ee.coverage.host_pacing_deadlines", 0);
    writer.value("ee.coverage.device_state", 0);
    writer.value("ee.coverage.host_mount_roots", 0);

#define OBS_SCHEDULER(name) writer.scalar("scheduler." #name, m_##name)
    OBS_SCHEDULER(nextThreadId); OBS_SCHEDULER(nextInvocationThreadId);
    OBS_SCHEDULER(nextSemaphoreId); OBS_SCHEDULER(nextEventFlagId); OBS_SCHEDULER(nextAlarmId);
    OBS_SCHEDULER(nextIntcHandlerId); OBS_SCHEDULER(nextDmacHandlerId);
    OBS_SCHEDULER(intcHeadOrder); OBS_SCHEDULER(intcTailOrder);
    OBS_SCHEDULER(dmacHeadOrder); OBS_SCHEDULER(dmacTailOrder);
    OBS_SCHEDULER(enabledIntcMask); OBS_SCHEDULER(enabledDmacMask);
    OBS_SCHEDULER(currentThreadId); OBS_SCHEDULER(rescheduleRequested);
    OBS_SCHEDULER(timeSliceExpired); OBS_SCHEDULER(insideInterrupt);
    OBS_SCHEDULER(pendingEeTimerInterrupts); OBS_SCHEDULER(eeCycle); OBS_SCHEDULER(sliceEndCycle);
    OBS_SCHEDULER(eventSequence); OBS_SCHEDULER(invocationSequence); OBS_SCHEDULER(vsyncTick);
    OBS_SCHEDULER(vsyncFlagAddress); OBS_SCHEDULER(vsyncTickAddress);
    OBS_SCHEDULER(gsVSyncCallback); OBS_SCHEDULER(gsVSyncCallbackGp); OBS_SCHEDULER(gsVSyncCallbackSp);
#undef OBS_SCHEDULER
    writer.scalar("scheduler.running", m_running.load(std::memory_order_acquire));
    writer.scalar("scheduler.guestExecuting", m_guestExecuting.load(std::memory_order_acquire));

    writer.value("ready.count", m_readyQueues.size());
    for (size_t priority = 0; priority < m_readyQueues.size(); ++priority)
    {
        const auto prefix = observationIndex("ready", priority);
        const auto &queue = m_readyQueues[priority];
        writer.value(prefix + ".count", queue.size());
        for (size_t index = 0; index < queue.size(); ++index)
            writer.scalar(observationIndex(prefix, index), queue[index]);
    }

    writer.value("threads.count", m_threads.size());
    for (const auto id : observationKeys(m_threads))
    {
        const auto &item = m_threads.at(id);
        const auto prefix = "threads." + std::to_string(id);
#define OBS_THREAD(name) writer.scalar(prefix + "." #name, item.name)
        OBS_THREAD(id); OBS_THREAD(entry); OBS_THREAD(stack); OBS_THREAD(stackSize); OBS_THREAD(gp);
        OBS_THREAD(rootFunction); OBS_THREAD(attr); OBS_THREAD(option); OBS_THREAD(arg);
        OBS_THREAD(initialPriority); OBS_THREAD(currentPriority); OBS_THREAD(status);
        OBS_THREAD(suspendCount); OBS_THREAD(wakeupCount); OBS_THREAD(ownsStack); OBS_THREAD(tlsBase);
#undef OBS_THREAD
        observeContext(writer, prefix + ".owner", item.context);
        observeWait(writer, prefix + ".wait", item.wait);
        writer.scalar(prefix + ".opaque_resumeCompletion_present", static_cast<bool>(item.resumeCompletion));
        writer.value(prefix + ".invocations.count", item.invocations.size());
        for (size_t index = 0; index < item.invocations.size(); ++index)
            observeInvocation(writer, observationIndex(prefix + ".invocations", index), item.invocations[index]);
        writer.scalar(prefix + ".active_is_owner", item.invocations.empty());
        if (!item.invocations.empty())
            writer.value(prefix + ".active_invocation_index", item.invocations.size() - 1u);
    }

    writer.value("semaphores.count", m_semaphores.size());
    for (const auto id : observationKeys(m_semaphores))
    {
        const auto &item = m_semaphores.at(id);
        const auto prefix = "semaphores." + std::to_string(id);
        writer.scalar(prefix + ".id", item.id);
        writer.scalar(prefix + ".count", item.count);
        writer.scalar(prefix + ".maxCount", item.maxCount);
        writer.scalar(prefix + ".initCount", item.initCount);
        writer.scalar(prefix + ".attr", item.attr);
        writer.scalar(prefix + ".option", item.option);
        writer.value(prefix + ".waiters.count", item.waiters.size());
        for (size_t index = 0; index < item.waiters.size(); ++index)
            writer.scalar(observationIndex(prefix + ".waiters", index), item.waiters[index]);
    }
    writer.value("eventFlags.count", m_eventFlags.size());
    for (const auto id : observationKeys(m_eventFlags))
    {
        const auto &item = m_eventFlags.at(id);
        const auto prefix = "eventFlags." + std::to_string(id);
        writer.scalar(prefix + ".id", item.id);
        writer.scalar(prefix + ".attr", item.attr);
        writer.scalar(prefix + ".option", item.option);
        writer.scalar(prefix + ".initBits", item.initBits);
        writer.scalar(prefix + ".bits", item.bits);
        writer.value(prefix + ".waiters.count", item.waiters.size());
        for (size_t index = 0; index < item.waiters.size(); ++index)
            writer.scalar(observationIndex(prefix + ".waiters", index), item.waiters[index]);
    }
    writer.value("alarms.count", m_alarms.size());
    for (const auto id : observationKeys(m_alarms))
    {
        const auto &item = m_alarms.at(id);
        const auto prefix = "alarms." + std::to_string(id);
        writer.scalar(prefix + ".id", item.id); writer.scalar(prefix + ".ticks", item.ticks);
        writer.scalar(prefix + ".handler", item.handler); writer.scalar(prefix + ".argument", item.argument);
        writer.scalar(prefix + ".gp", item.gp); writer.scalar(prefix + ".sp", item.sp);
    }
    const auto observeHandlers = [&](const auto &handlers, const std::string &name)
    {
        writer.value(name + ".count", handlers.size());
        for (const auto id : observationKeys(handlers))
        {
            const auto &item = handlers.at(id);
            const auto prefix = name + "." + std::to_string(id);
            writer.scalar(prefix + ".id", item.id); writer.scalar(prefix + ".cause", item.cause);
            writer.scalar(prefix + ".handler", item.handler); writer.scalar(prefix + ".argument", item.argument);
            writer.scalar(prefix + ".gp", item.gp); writer.scalar(prefix + ".sp", item.sp);
            writer.scalar(prefix + ".enabled", item.enabled); writer.scalar(prefix + ".order", item.order);
        }
    };
    observeHandlers(m_intcHandlers, "intcHandlers");
    observeHandlers(m_dmacHandlers, "dmacHandlers");

    writer.value("invocationStacks.count", m_invocationStackTops.size());
    for (const auto key : observationKeys(m_invocationStackTops))
        writer.scalar("invocationStacks." + std::to_string(key), m_invocationStackTops.at(key));
    writer.value("pendingInvocations.count", m_pendingInvocations.size());
    for (size_t index = 0; index < m_pendingInvocations.size(); ++index)
        observeInvocation(writer, observationIndex("pendingInvocations", index), m_pendingInvocations[index]);
    {
        std::lock_guard lock(m_eventMutex);
        writer.scalar("scheduler.stopRequested", m_stopRequested.load(std::memory_order_acquire));
        writer.scalar("scheduler.checkpointPending", m_checkpointPending.load(std::memory_order_acquire));
        writer.scalar("scheduler.nextDeadlineCycle", m_nextDeadlineCycle.load(std::memory_order_acquire));
        writer.value("events.count", m_events.size());
        for (size_t index = 0; index < m_events.size(); ++index)
            observeEvent(writer, observationIndex("events", index), m_events[index]);
        // Preserve the backing sequence as well as explicit dispatch sort keys.
        writer.value("deadlines.count", m_deadlines.size());
        for (size_t index = 0; index < m_deadlines.size(); ++index)
        {
            const auto &item = m_deadlines[index];
            const auto prefix = observationIndex("deadlines", index);
            writer.scalar(prefix + ".deadlineCycle", item.deadlineCycle);
            writer.scalar(prefix + ".sequence", item.sequence);
            observeEvent(writer, prefix + ".event", item.event);
        }
    }
    size_t drains = 0;
    for (auto *view = activeResearchEventDrain; view; view = view->previous)
        if (view->scheduler == this)
        {
            const auto prefix = observationIndex("drains", drains++);
            writer.bytes(prefix + ".phase", view->phase, std::strlen(view->phase));
            view->write(writer, prefix, view->batch, view->index);
        }
    writer.value("drains.count", drains);

    // The runtime cache is not the current owner. Its Status is the live CPU
    // Status; the other fields may still reflect a prior main-thread copy.
    observeContext(writer, "runtime.cpu_cache", m_runtime.m_cpuContext);
    {
        std::lock_guard lock(m_runtime.m_eeKernelStateMutex);
        writer.value("kernel.exitHandlers.count", m_runtime.m_eeExitHandlers.size());
        for (const auto id : observationKeys(m_runtime.m_eeExitHandlers))
        {
            const auto &handlers = m_runtime.m_eeExitHandlers.at(id);
            const auto prefix = "kernel.exitHandlers." + std::to_string(id);
            writer.value(prefix + ".count", handlers.size());
            for (size_t index = 0; index < handlers.size(); ++index)
            {
                const auto entry = observationIndex(prefix, index);
                writer.scalar(entry + ".function", handlers[index].function);
                writer.scalar(entry + ".argument", handlers[index].argument);
            }
        }
        writer.value("kernel.syscallOverrides.count", m_runtime.m_eeSyscallOverrides.size());
        for (const auto number : observationKeys(m_runtime.m_eeSyscallOverrides))
            writer.scalar("kernel.syscallOverrides." + std::to_string(number), m_runtime.m_eeSyscallOverrides.at(number));
        std::vector<uint32_t> mirrors(m_runtime.m_eeSyscallMirrorAddresses.begin(), m_runtime.m_eeSyscallMirrorAddresses.end());
        std::sort(mirrors.begin(), mirrors.end());
        writer.value("kernel.syscallMirrors.count", mirrors.size());
        for (size_t index = 0; index < mirrors.size(); ++index)
            writer.scalar(observationIndex("kernel.syscallMirrors", index), mirrors[index]);
    }
    writer.scalar("kernel.bootArguments.present", m_runtime.m_eeBootArguments.has_value());
    if (m_runtime.m_eeBootArguments)
    {
        const auto &arguments = *m_runtime.m_eeBootArguments;
        writer.value("kernel.bootArguments.count", arguments.size());
        for (size_t index = 0; index < arguments.size(); ++index)
            writer.bytes(observationIndex("kernel.bootArguments", index), arguments[index].data(), arguments[index].size());
    }
    {
        std::lock_guard lock(m_runtime.m_guestHeapMutex);
        writer.scalar("heap.base", m_runtime.m_guestHeapBase); writer.scalar("heap.end", m_runtime.m_guestHeapEnd);
        writer.scalar("heap.limit", m_runtime.m_guestHeapLimit); writer.scalar("heap.suggestedBase", m_runtime.m_guestHeapSuggestedBase);
        writer.scalar("heap.configured", m_runtime.m_guestHeapConfigured);
        writer.value("heap.blocks.count", m_runtime.m_guestHeapBlocks.size());
        for (size_t index = 0; index < m_runtime.m_guestHeapBlocks.size(); ++index)
        {
            const auto &block = m_runtime.m_guestHeapBlocks[index];
            const auto prefix = observationIndex("heap.blocks", index);
            writer.scalar(prefix + ".addr", block.addr); writer.scalar(prefix + ".size", block.size);
            writer.scalar(prefix + ".free", block.free);
        }
    }
    {
        std::lock_guard lock(m_runtime.m_asyncCallbackStackMutex);
        writer.scalar("kernel.asyncStackFloor", m_runtime.m_asyncCallbackStackFloor);
        writer.scalar("kernel.asyncStackTop", m_runtime.m_asyncCallbackStackTop);
    }
    {
        std::scoped_lock lock(g_sif_call_rpc_mutex, g_rpc_mutex);
        writer.scalar("kernel.rpc.initialized", g_rpc_initialized);
        writer.scalar("kernel.rpc.nextId", g_rpc_next_id); writer.scalar("kernel.rpc.packetIndex", g_rpc_packet_index);
        writer.scalar("kernel.rpc.serverIndex", g_rpc_server_index); writer.scalar("kernel.rpc.activeQueue", g_rpc_active_queue);
        writer.value("kernel.rpc.servers.count", g_rpc_servers.size());
        for (const auto key : observationKeys(g_rpc_servers))
        {
            const auto prefix = "kernel.rpc.servers." + std::to_string(key);
            const auto &item = g_rpc_servers.at(key);
            writer.scalar(prefix + ".sid", item.sid); writer.scalar(prefix + ".sd_ptr", item.sd_ptr);
        }
        writer.value("kernel.rpc.clients.count", g_rpc_clients.size());
        for (const auto key : observationKeys(g_rpc_clients))
        {
            const auto prefix = "kernel.rpc.clients." + std::to_string(key);
            const auto &item = g_rpc_clients.at(key);
            writer.scalar(prefix + ".busy", item.busy); writer.scalar(prefix + ".last_rpc", item.last_rpc);
            writer.scalar(prefix + ".sid", item.sid);
        }
    }
    {
        std::lock_guard lock(g_bootmode_mutex);
        writer.scalar("kernel.bootmode.initialized", g_bootmode_initialized);
        writer.scalar("kernel.bootmode.poolOffset", g_bootmode_pool_offset);
        writer.value("kernel.bootmode.addresses.count", g_bootmode_addresses.size());
        for (const auto key : observationKeys(g_bootmode_addresses))
            writer.scalar("kernel.bootmode.addresses." + std::to_string(key), g_bootmode_addresses.at(key));
    }
    {
        std::lock_guard lock(g_tls_mutex);
        writer.scalar("kernel.tls.index", g_tls_index);
    }
    {
        std::lock_guard lock(g_osd_mutex);
        writer.scalar("kernel.osd.initialized", g_osd_config_initialized);
        writer.scalar("kernel.osd.raw", g_osd_config_raw); writer.scalar("kernel.osd.raw2", g_osd_config2_raw);
    }
    {
        std::lock_guard lock(g_ps2_path_mutex);
        writer.scalar("kernel.paths.initialized", g_ps2_paths_initialized);
        const auto hostCwd = g_host_cwd.lexically_relative(g_host_base).generic_u8string();
        const auto cdCwd = g_cdrom_cwd.lexically_relative(g_cdrom_base).generic_u8string();
        writer.bytes("kernel.paths.hostCwdRelative", hostCwd.data(), hostCwd.size());
        writer.bytes("kernel.paths.cdCwdRelative", cdCwd.data(), cdCwd.size());
        writer.bytes("kernel.paths.device", g_ps2_cwd_device.data(), g_ps2_cwd_device.size());
    }
    {
        std::lock_guard lock(g_sif_module_mutex);
        writer.scalar("kernel.modules.nextId", g_next_sif_module_id);
        writer.value("kernel.modules.byId.count", g_sif_modules_by_id.size());
        for (const auto id : observationKeys(g_sif_modules_by_id))
        {
            const auto &item = g_sif_modules_by_id.at(id);
            const auto prefix = "kernel.modules.byId." + std::to_string(id);
            writer.scalar(prefix + ".id", item.id); writer.scalar(prefix + ".refCount", item.refCount);
            writer.scalar(prefix + ".loaded", item.loaded);
            writer.bytes(prefix + ".path", item.path.data(), item.path.size());
            writer.bytes(prefix + ".pathKey", item.pathKey.data(), item.pathKey.size());
        }
        writer.value("kernel.modules.byPath.count", g_sif_module_id_by_path.size());
        size_t index = 0;
        for (const auto &path : observationKeys(g_sif_module_id_by_path))
        {
            const auto prefix = observationIndex("kernel.modules.byPath", index++);
            writer.bytes(prefix + ".path", path.data(), path.size());
            writer.scalar(prefix + ".id", g_sif_module_id_by_path.at(path));
        }
    }
    const auto bytes = captured.str();
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!output)
        throw std::runtime_error("Cannot write EE research observation");
}

void EeScheduler::publishSnapshot()
{
    EeKernelSnapshot next{};
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle;
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        const R5900Context &context = item.activeContext();
        snapshot.pc = context.pc;
        snapshot.ra = getRegU32(&context, 31);
        snapshot.sp = getRegU32(&context, 29);
        snapshot.contextGp = getRegU32(&context, 28);
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        snapshot.invocationDepth = static_cast<uint32_t>(item.invocations.size());
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        m_snapshot = std::move(next);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
}

GuestThread *EeScheduler::selectReady()
{
    for (auto &queue : m_readyQueues)
    {
        if (queue.empty())
        {
            continue;
        }
        const int id = queue.front();
        queue.pop_front();
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    if ((m_runtime.cpu().cop0_status & 0x4u) != 0u)
    {
        m_running.store(false, std::memory_order_release);
        m_guestExecuting.store(false, std::memory_order_release);
        throw ps2x::iop::research::UnimplementedService("EE normal dispatcher return with ERL requires an unmodeled ErrorEPC return");
    }
    m_runtime.cpu().cop0_status = (m_runtime.cpu().cop0_status | 0x13u) & ~0x2u;
    restoreStatus(m_runtime, item.activeContext());
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    if (auto *trace = researchIrqOwnerTraceFor(this))
        trace->cancelOwner(item);
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    item.wait = {};
    item.resumeCompletion = {};
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    GuestThread *self = currentThread();
    assert(self != nullptr);
    captureStatus(m_runtime, self->activeContext());
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    auto completion = std::move(item.wait.completion);
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->activeContext().pc == 0u ||
        std::any_of(self->invocations.begin(), self->invocations.end(),
                    [](const GuestInvocation &x) { return x.kind == GuestInvocationKind::Interrupt; }))
        return; // Finish interrupt/continuation return before switching its owner.
    captureStatus(m_runtime, self->activeContext());
    if (self->status == EeThreadStatus::Running)
        enqueueReady(*self, !m_timeSliceExpired);
    // Ready already has its intended queue position; Suspended must not be enqueued.
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    m_runtime.processPendingVu1();
    ps2xServiceIpu(m_runtime.memory());
    m_runtime.drainCompletedDmacHandlers(m_rdram);
    processDueDeadlines();
    PS2Memory &memory = m_runtime.memory();
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            memory.m_ioRegisters[0x1000F000u] |= 1u << (9u + timer);
        }
    }
    std::optional<std::deque<EeEvent>> pending;
    {
        std::lock_guard lock(m_eventMutex);
        if (!m_events.empty())
            pending.emplace().swap(m_events);
    }
    ResearchEventDrain drain(this, "pending", pending ? &*pending : nullptr,
        [](ObservationWriter &writer, const std::string &prefix, const void *batch, size_t index)
        {
            if (batch)
                observeEventBatch(writer, prefix, *static_cast<const std::deque<EeEvent> *>(batch), index);
            else
                observeEventBatch(writer, prefix, std::array<EeEvent, 0>{}, index);
        });
    if (pending)
    {
        for (; drain.index < pending->size(); ++drain.index)
            processEvent((*pending)[drain.index]);
    }

    captureExecutingStatus(m_runtime, *this);
    const R5900Context &cpu = m_runtime.cpu();
    const uint32_t pendingIntc = cpuInterruptsEnabled(cpu, false)
                                     ? memory.readIORegister(0x1000F000u) &
                                           memory.readIORegister(0x1000F010u) & 0x7FFFu
                                     : 0u;
    for (uint32_t cause = 0u; cause < 15u; ++cause)
    {
        const uint32_t bit = 1u << cause;
        if ((pendingIntc & bit) != 0u)
        {
            // Keep raw pending intact until both CPU and device mask permit delivery.
            if (cause == 5u)
                researchIrqFenceTrace(*this, m_runtime, "before_ack_intc5", m_pendingInvocations, m_threads, m_intcHandlers);
            memory.writeIORegister(0x1000F000u, bit);
            dispatchIrq(false, cause);
        }
    }

    // Pending DMAC status that became deliverable (unmasked, or CPU interrupts enabled again): highest cause first like the kernel entry.
    const uint32_t pendingDmac = cpuInterruptsEnabled(cpu, true) ? dmacDeliverable(memory.readIORegister(kDStatAddress)) : 0u;
    for (uint32_t cause = 16u; cause-- > 0u;)
    {
        if ((pendingDmac & (1u << cause)) != 0u)
        {
            dispatchIrq(true, cause);
        }
    }

    {
        std::lock_guard lock(m_eventMutex);
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue || m_runtime.hasPendingVu1Work() || m_stopRequested.load(std::memory_order_acquire);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
    }
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    static const bool boundHostCatchup = [] {
        const auto *flag = std::getenv("PS2X_RESEARCH_PCM_PACED_VBLANK");
        const auto *manual = std::getenv("PS2X_RESEARCH_MANUAL_VISIBLE_SESSION");
        return ps2x::timing::kGuestPal50Hz && flag && std::strcmp(flag, "1") == 0
            && manual && std::strcmp(manual, "1") == 0;
    }();
    for (;;)
    {
        std::vector<ScheduledEvent> due;
        std::chrono::steady_clock::time_point pacingDeadline{};
        {
            std::unique_lock lock(m_eventMutex);
            const auto now = std::chrono::steady_clock::now();
            for (const ScheduledEvent &item : m_deadlines)
            {
                if (item.deadlineCycle <= m_eeCycle &&
                    (pacingDeadline == std::chrono::steady_clock::time_point{} ||
                     item.hostDeadline < pacingDeadline))
                {
                    pacingDeadline = item.hostDeadline;
                }
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }

            if (now < pacingDeadline)
            {
                ae3_frame_cost_hooks::schedulerWait([&] {
                    return m_eventCv.wait_until(lock, pacingDeadline, [this]()
                                     { return !m_events.empty() ||
                                              m_stopRequested.load(std::memory_order_acquire); });
                });
                if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
                {
                    updateNextDeadline();
                    return;
                }
            }

            const auto pacedNow = std::chrono::steady_clock::now();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow](const ScheduledEvent &item)
                                              { return item.deadlineCycle <= m_eeCycle &&
                                                       item.hostDeadline <= pacedNow; });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        ResearchEventDrain drain(this, "due", &due,
            [](ObservationWriter &writer, const std::string &prefix, const void *batch, size_t index)
            {
                const auto &events = *static_cast<const std::vector<ScheduledEvent> *>(batch);
                observeEventBatch(writer, prefix, events, index);
            });
        bool reachedFieldBoundary = false;
        for (; drain.index < due.size(); ++drain.index)
        {
            ScheduledEvent &scheduled = due[drain.index];
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                reachedFieldBoundary = true;
                auto hostBase = scheduled.hostDeadline;
                if (boundHostCatchup)
                {
                    const auto now = std::chrono::steady_clock::now();
                    const auto late = now - hostBase;
                    if (late >= kVBlankPeriod * 2)
                    {
                        // This anchor is used only for host waits. Keep all
                        // guest cycles and the intra-field event distances.
                        hostBase = now - kVBlankPeriod;
                        std::fprintf(stderr, "[spu2-pcm:pacing] field=%llu late_us=%lld\n",
                            static_cast<unsigned long long>(m_vsyncTick + 1u),
                            static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(late).count()));
                    }
                }
                if (ps2x::timing::kGuestPal50Hz && (m_runtime.memory().gs().smode2 & 1ull) != 0ull)
                {
                    scheduleEvent(scheduled.deadlineCycle + kGsVSyncDelayCycles,
                                  hostBase + kGsVSyncDelay,
                                  EeEvent{EeEventType::GsVSync, 0, m_vsyncTick + 1u});
                }
                scheduleEvent(scheduled.deadlineCycle + kVBlankDurationCycles,
                              hostBase + kVBlankDuration,
                              EeEvent{EeEventType::VBlankEnd, 0, m_vsyncTick + 1u});
                scheduleEvent(scheduled.deadlineCycle + kVBlankPeriodCycles,
                              hostBase + kVBlankPeriod,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
            }
            processEvent(scheduled.event);
        }
        if (reachedFieldBoundary && ae3::host::executorFieldPause)
        {
            ae3::host::executorFieldPause->waitAtBoundary(m_deadlines);
            if (m_stopRequested.load(std::memory_order_acquire))
                return;
        }
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
        d1_batch::finishPrefix(d1_batch::Fence::Presentation);
        m_runtime.memory().m_ioRegisters[0x1000F000u] |= 1u << 2;
        ++m_vsyncTick;
        m_runtime.memory().gs().vsyncTick.store(m_vsyncTick, std::memory_order_release);
        // Publish one coherent scanout on the guest executor, before VBlank
        // wakes game code. The UI only reads this prepared presentation.
        m_runtime.gs().latchHostPresentationFrame();
        ae3_frame_cost_hooks::afterPresentation(m_vsyncTick, [&] { m_runtime.observeResearchVBlank(m_vsyncTick); });
        if (!ps2x::timing::kGuestPal50Hz || (m_runtime.memory().gs().smode2 & 1ull) == 0ull)
        {
            // Preserve the existing unverified non-profile behavior.
            if ((m_vsyncTick & 1u) != 0u)
                m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
            else
                m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &m_vsyncTick, sizeof(m_vsyncTick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(m_vsyncTick);
        if (ps2x::iop::research::strictUnimplemented && m_gsVSyncCallback != 0u && !m_runtime.hasFunction(m_gsVSyncCallback))
        {
            const R5900Context *context = currentContext();
            std::ostringstream message;
            message << "Strict research: missing selected GS VSync callback binding handler=0x" << std::hex << m_gsVSyncCallback
                    << " source_pc=0x" << (context ? context->pc : 0u) << " tick=" << std::dec << m_vsyncTick;
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw ps2x::iop::research::UnimplementedService(message.str());
        }
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(m_vsyncTick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            SET_GPR_U32(&invocation.context, 29, m_gsVSyncCallbackSp);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        break;
    case EeEventType::GsVSync:
    {
        GSRegisters &gs = m_runtime.memory().gs();
        // This fixed PAL interlaced profile does not generalize to DTV or
        // progressive modes. SINT suppresses GS sync/CSR events.
        if (!ps2x::timing::kGuestPal50Hz || (gs.smode2 & 1ull) == 0ull ||
            (gs.smode1 & (1ull << 17u)) != 0ull)
            break;
        gs.csr.fetch_xor(0x2000ull, std::memory_order_acq_rel);
        const uint64_t previous = gs.csr.fetch_or(0x8ull, std::memory_order_acq_rel);
        if ((previous & 0x8ull) == 0ull && (gs.imr & 0x800ull) == 0ull)
            m_runtime.memory().m_ioRegisters[0x1000F000u] |= 1u;
        break;
    }
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::VBlankEnd:
        m_runtime.memory().m_ioRegisters[0x1000F000u] |= 1u << 3;
        break;
    case EeEventType::Dmac:
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

void EeScheduler::waitForEvent()
{
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
    {
        return;
    }
    const uint64_t timerCycles = std::min(m_runtime.memory().cyclesUntilNextEeTimerInterrupt(),
                                        ps2xIpuCyclesUntilEvent(m_runtime.memory(), m_eeCycle));
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    const bool hasVuDeadline = m_runtime.vu1Busy() &&
                               m_runtime.vu1StopReason() == VU1Interpreter::StopReason::BudgetExhausted;
    if (m_deadlines.empty() && !hasTimerDeadline && !hasVuDeadline)
    {
        ae3_frame_cost_hooks::schedulerWait([&] {
            return m_eventCv.wait(lock, [this]()
                       { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
        });
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        const auto timerHostDeadline = std::chrono::steady_clock::now() + eeCyclesToHostDuration(timerCycles);
        if (timerHostDeadline < hostDeadline)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
        }
    }

    if (hasVuDeadline)
    {
        const auto vuDeadline = std::chrono::steady_clock::now() + eeCyclesToHostDuration(1u);
        // Guest ordering wins over an already overdue host VBlank deadline.
        if (deadlineCycle == 0u || m_eeCycle + 1u < deadlineCycle)
        {
            deadlineCycle = m_eeCycle + 1u;
            hostDeadline = vuDeadline;
        }
    }
    const bool signaled = ae3_frame_cost_hooks::schedulerWait([&] {
        return m_eventCv.wait_until(lock, hostDeadline, [this]()
                                               { return !m_events.empty() ||
                                                        m_stopRequested.load(std::memory_order_acquire); });
    });
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
    }
    m_eventCv.notify_one();
}

void EeScheduler::updateNextDeadline()
{
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        return;
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    for (int p = 0; p <= last; ++p)
    {
        if (!m_readyQueues[static_cast<size_t>(p)].empty())
        {
            return true;
        }
    }
    return false;
}

void EeScheduler::renewTimeSlice()
{
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        const uint32_t liveStatus = m_runtime.m_cpuContext.cop0_status;
        m_runtime.m_cpuContext = main->context;
        m_runtime.m_cpuContext.cop0_status = liveStatus;
    }
}

void EeScheduler::publishDebugContext(const R5900Context &context)
{
    m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
    m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
    m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
    m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);
}

void EeScheduler::publishIdleDebugContext()
{
    // Temporary IRQ/RPC/alarm invocations deliberately return to PC=0. Once
    // the scheduler is idle, show a real EE thread context instead of leaving
    // the debugger pinned to that completed dispatcher frame.
    const GuestThread *selected = thread(kMainThreadId);
    if (!selected)
    {
        for (const auto &[id, candidate] : m_threads)
        {
            if (id > 0 && candidate.status != EeThreadStatus::Dormant)
            {
                selected = &candidate;
                break;
            }
        }
    }

    if (selected)
    {
        publishDebugContext(selected->activeContext());
    }
}
