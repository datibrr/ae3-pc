// Private, integer-only observation counters. No scheduler or guest writes.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cfenv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#if !defined(PS2X_VU_BOUNDARY_COUNTER_NATIVE_TEST)
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#else
class PS2Runtime;
class PS2Memory;
struct R5900Context;
#endif
#include <windows.h>
#include <immintrin.h>

namespace
{
    constexpr unsigned kKinds = 16u, kSites = 64u, kBudgetBins = 45u;
    struct Site
    {
        uint32_t pc = 0, kind = 0, address = 0, lastAddress = 0, identity = 0;
        uint64_t calls = 0, busy = 0, first = 0, last = 0;
    };
    struct Counts
    {
        uint64_t positiveCalls = 0, completedCalls = 0, requestedCycles = 0, consumedCycles = 0;
        uint64_t budgetMin = UINT64_MAX, budgetMax = 0, budgetOverruns = 0, clockReversals = 0;
        std::array<uint64_t,kBudgetBins> budgets{};
        std::array<uint64_t,4> runsByLastAccount{};
        std::array<uint64_t,5> stops{};
        uint64_t debugD = 0, debugT = 0, unknownStop = 0;
        std::array<uint64_t,3> dispatch{}, dispatchBusy{};
        std::array<uint64_t,4> accountCalls{}, accountCycles{};
        uint64_t eeControl = 0, eeControlBusy = 0, controlOtherContext = 0, literalPcMismatch = 0;
        std::array<uint64_t,4> controlKinds{}, controlKindsBusy{};
        uint64_t statusBusyValue = 0, rawVu1ResetBit9 = 0, fbrstEffectiveOr = 0;
        std::array<uint64_t,kKinds> eeMemory{}, eeMemoryBusy{}, otherContextMemory{};
        std::array<uint64_t,5> memoryWidths{};
        uint64_t activeBridgeVuRelevant=0, activeBridgeVuRelevantBusy=0;
        std::array<uint64_t,6> vifEvents{}, vifAmount{};
        uint64_t eeSeen = 0, eeSeenBusy = 0, sinceCalls = 0, sinceRequested = 0, sinceConsumed = 0;
        uint64_t prefixCalls = 0, betweenIntervals = 0, maxCallsBetween = 0, maxConsumedBetween = 0;
        std::array<Site,kSites> sites{};
        uint64_t siteOverflow = 0;
    };
    struct State
    {
        PS2Runtime *owner = nullptr;
        bool enabled = false, finished = false, inFlight = false, inFlightWindow = false;
        uint32_t lastAccount = 3, flightBudget = 0;
        uint64_t errors = 0;
        Counts total, window;
    };
    State counter;
    thread_local PS2Runtime *executorOwner = nullptr;

    unsigned budgetBin(uint32_t value) noexcept
    {
        if (value <= 32u) return value;
        return value > 65536u ? 44u : 33u + std::bit_width(value - 1u) - 6u;
    }
    template<class F> void scopes(uint64_t tick, F function) noexcept
    {
        function(counter.total);
        if (tick >= 1600u && tick < 2000u) function(counter.window);
    }
    void site(Counts &c, uint32_t pc, uint32_t kind, uint32_t address,
              uint32_t identity, bool busy, uint64_t value) noexcept
    {
        for (auto &s : c.sites)
            if (s.calls == 0u || (s.pc == pc && s.kind == kind && s.identity == identity))
            {
                if (s.calls == 0u) { s.pc=pc; s.kind=kind; s.address=address; s.identity=identity; s.first=value; }
                ++s.calls; s.busy += busy; s.last=value; s.lastAddress=address;
                return;
            }
        ++c.siteOverflow;
    }
    void eeSeen(Counts &c, bool busy) noexcept
    {
        if (c.eeSeen == 0u) c.prefixCalls = c.sinceCalls;
        else
        {
            ++c.betweenIntervals;
            if(c.sinceCalls>c.maxCallsBetween)c.maxCallsBetween=c.sinceCalls;
            if(c.sinceConsumed>c.maxConsumedBetween)c.maxConsumedBetween=c.sinceConsumed;
        }
        ++c.eeSeen; c.eeSeenBusy += busy;
        c.sinceCalls=c.sinceRequested=c.sinceConsumed=0u;
    }
    void runBegin(uint64_t tick, uint32_t budget) noexcept
    {
        if (budget == 0u) { ++counter.errors; return; }
        if (counter.inFlight) ++counter.errors;
        counter.inFlight=true; counter.flightBudget=budget;
        counter.inFlightWindow=tick>=1600u && tick<2000u;
        scopes(tick,[&](Counts &c){
            ++c.positiveCalls; c.requestedCycles+=budget; ++c.budgets[budgetBin(budget)];
            if(budget<c.budgetMin)c.budgetMin=budget; if(budget>c.budgetMax)c.budgetMax=budget;
            ++c.runsByLastAccount[counter.lastAccount]; ++c.sinceCalls; c.sinceRequested+=budget;
        });
    }
    void runEnd(uint64_t before, uint64_t after, uint32_t reason, uint32_t flags) noexcept
    {
        if(!counter.inFlight){++counter.errors;return;}
        const auto consume=[&](Counts &c){
            ++c.completedCalls;
            if(after<before)++c.clockReversals;
            else { const uint64_t cycles=after-before;c.consumedCycles+=cycles;c.sinceConsumed+=cycles;
                c.budgetOverruns+=cycles>counter.flightBudget; }
            if(reason<c.stops.size())++c.stops[reason];else ++c.unknownStop;
            c.debugD+=(flags&2u)!=0u;c.debugT+=(flags&4u)!=0u;
        };
        consume(counter.total);if(counter.inFlightWindow)consume(counter.window);
        counter.inFlight=false;
    }
    unsigned memoryKind(uint32_t address, bool write) noexcept
    {
        // KSEG2/3 are TLB-mapped: do not invent their physical destination or
        // perform a second translation. Keep this coverage gap explicit.
        if(address>=0xc0000000u)return 14u;
        const uint32_t physical=(address>=0x80000000u && address<0xc0000000u)?address&0x1fffffffu:address;
        if(physical>=0x11008000u && physical<0x1100c000u)return write?2u:1u;
        if(physical>=0x1100c000u && physical<0x11010000u)return write?4u:3u;
        if(physical==0x10003c00u && !write)return 5u;
        if(physical==0x10003c10u && write)return 6u;
        if(physical>=0x10003c00u && physical<0x10003e00u)return write?8u:7u;
        if(physical==0x10005000u && write)return 9u;
        if(physical>=0x10009000u && physical<0x10009100u)return write?11u:10u;
        return write?13u:12u;
    }
    void memoryAccess(uint64_t tick,uint32_t pc,uint32_t identity,uint32_t address,
                      uint32_t width,uint32_t write,uint64_t value,bool busy) noexcept
    {
        const unsigned kind=memoryKind(address,write!=0u);
        const unsigned w=width==8u?0u:width==16u?1u:width==32u?2u:width==64u?3u:width==128u?4u:5u;
        if(w>=5u){++counter.errors;return;}
        scopes(tick,[&](Counts &c){
            if(identity==15u){
                ++c.eeMemory[kind];c.eeMemoryBusy[kind]+=busy;
                if(kind<12u){++c.activeBridgeVuRelevant;c.activeBridgeVuRelevantBusy+=busy;}
                ++c.memoryWidths[w];
                if(kind<12u || kind==14u)site(c,pc,0x100u+kind,address,identity,busy,value);
            }else ++c.otherContextMemory[kind];
        });
    }
    void controlAccess(uint64_t tick,uint32_t pc,uint32_t reg,uint32_t write,uint32_t value,
                       uint32_t identity,bool pcMatches,bool busy) noexcept
    {
        scopes(tick,[&](Counts &c){
            if(identity!=15u){++c.controlOtherContext;return;}
            ++c.eeControl;c.eeControlBusy+=busy;c.literalPcMismatch+=!pcMatches;eeSeen(c,busy);
            const unsigned kind=(reg==29u?0u:2u)+(write!=0u);
            if(kind<c.controlKinds.size()){++c.controlKinds[kind];c.controlKindsBusy[kind]+=busy;}
            if(reg==29u && !write)c.statusBusyValue+=(value&0x100u)!=0u;
            if(reg==28u && write){c.rawVu1ResetBit9+=(value&0x200u)!=0u;c.fbrstEffectiveOr|=value&0xc0cu;}
            site(c,pc,reg+(write?0x80u:0u),0u,identity,busy,value);
        });
    }
    template<class T> void array(std::ostringstream &out,const T &values)
    {
        out<<'[';bool comma=false;for(const auto value:values){if(comma)out<<',';comma=true;out<<value;}out<<']';
    }
    void counts(std::ostringstream &o,const Counts &c)
    {
        o<<"{\"positive_run_calls\":"<<c.positiveCalls<<",\"completed_run_calls\":"<<c.completedCalls
         <<",\"requested_cycles\":"<<c.requestedCycles<<",\"consumed_cycles\":"<<c.consumedCycles
         <<",\"budget_min\":"<<(c.positiveCalls?c.budgetMin:0u)<<",\"budget_max\":"<<c.budgetMax
         <<",\"budget_overruns\":"<<c.budgetOverruns<<",\"clock_reversals\":"<<c.clockReversals<<",\"budget_hist\":";
        array(o,c.budgets);o<<",\"runs_by_last_account\":";array(o,c.runsByLastAccount);
        o<<",\"stop_reasons\":";array(o,c.stops);
        o<<",\"program_ends\":"<<c.stops[1]<<",\"debug_d\":"<<c.debugD<<",\"debug_t\":"<<c.debugT
         <<",\"unknown_stop\":"<<c.unknownStop<<",\"dispatch_attempt_skip_function\":";array(o,c.dispatch);
        o<<",\"dispatch_busy_at_each_stage\":";array(o,c.dispatchBusy);
        o<<",\"account_calls_cycles8_outside_guest_cycles32_inside_guest_cycles1_outside_guest_other\":";array(o,c.accountCalls);
        o<<",\"account_cycles_cycles8_outside_guest_cycles32_inside_guest_cycles1_outside_guest_other\":";array(o,c.accountCycles);
        o<<",\"ee_control\":"<<c.eeControl<<",\"ee_control_busy\":"<<c.eeControlBusy
         <<",\"control_other_context\":"<<c.controlOtherContext<<",\"literal_pc_mismatch\":"<<c.literalPcMismatch
         <<",\"control_stat_read_write_fbrst_read_write\":";array(o,c.controlKinds);
        o<<",\"control_kinds_busy\":";array(o,c.controlKindsBusy);
        o<<",\"status_busy_value\":"<<c.statusBusyValue<<",\"raw_vu1_reset_request_bit9\":"<<c.rawVu1ResetBit9
         <<",\"fbrst_effective_latch_or\":"<<c.fbrstEffectiveOr<<",\"active_context_bridge_by_kind\":";array(o,c.eeMemory);
        o<<",\"active_context_bridge_busy_before_by_kind\":";array(o,c.eeMemoryBusy);
        o<<",\"bridge_other_context_by_kind\":";array(o,c.otherContextMemory);
        o<<",\"active_bridge_width8_16_32_64_128\":";array(o,c.memoryWidths);
        o<<",\"active_bridge_vu_relevant\":"<<c.activeBridgeVuRelevant<<",\"active_bridge_vu_relevant_busy_before\":"<<c.activeBridgeVuRelevantBusy;
        o<<",\"vif_internal_events_busyquery_start_waitvu_waitgif_mpg_unpack\":";array(o,c.vifEvents);
        o<<",\"vif_event_amount\":";array(o,c.vifAmount);
        o<<",\"sealed_control_seen\":"<<c.eeSeen<<",\"sealed_control_seen_busy\":"<<c.eeSeenBusy
         <<",\"positive_calls_before_first_sealed_control_seen\":"<<(c.eeSeen?c.prefixCalls:c.sinceCalls)
         <<",\"between_sealed_control_intervals\":"<<c.betweenIntervals<<",\"max_calls_between_sealed_control\":"<<c.maxCallsBetween
         <<",\"max_consumed_cycles_between_sealed_control\":"<<c.maxConsumedBetween
         <<",\"tail_calls_since_sealed_control\":"<<c.sinceCalls<<",\"tail_requested_since_sealed_control\":"<<c.sinceRequested
         <<",\"tail_consumed_since_sealed_control\":"<<c.sinceConsumed<<",\"site_overflow\":"<<c.siteOverflow<<",\"sites\":[";
        bool comma=false;for(const auto &s:c.sites){if(!s.calls)continue;if(comma)o<<',';comma=true;
            o<<"{\"pc\":"<<s.pc<<",\"kind\":"<<s.kind<<",\"first_address\":"<<s.address<<",\"last_address\":"<<s.lastAddress<<",\"identity\":"<<s.identity
             <<",\"calls\":"<<s.calls<<",\"busy\":"<<s.busy<<",\"first_value\":"<<s.first<<",\"last_value\":"<<s.last<<'}';}
        o<<"]}";
    }
    struct Environment
    {
        int error=errno;DWORD last=GetLastError();uint32_t mxcsr=_mm_getcsr();std::fenv_t fp{};
        bool valid=std::fegetenv(&fp)==0;
        ~Environment(){if(valid)std::fesetenv(&fp);_mm_setcsr(mxcsr);errno=error;SetLastError(last);}
    };
#if !defined(PS2X_VU_BOUNDARY_COUNTER_NATIVE_TEST)
    bool active(PS2Runtime *runtime) noexcept {return executorOwner==runtime && runtime && counter.enabled && counter.owner==runtime;}
    uint64_t tick(PS2Runtime *runtime) noexcept {return runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);}
    uint32_t identity(PS2Runtime *runtime,R5900Context *ctx) noexcept
    {
        auto &scheduler=runtime->eeScheduler();
        return (ctx?1u:0u)|(ctx && scheduler.currentContext()==ctx?2u:0u)|
            (scheduler.isExecutingGuest()?4u:0u);
    }
#endif
}

extern "C" void ps2xResearchVuBoundaryConfigure(PS2Runtime *runtime) noexcept
{
    const Environment environment;
    counter={};counter.owner=runtime;
    const char *value=std::getenv("PS2X_RESEARCH_VU_BOUNDARY_COUNTS");
    counter.enabled=value && std::strcmp(value,"1")==0;
}
extern "C" void ps2xResearchVuBoundaryExecutorBegin(PS2Runtime *runtime) noexcept
{executorOwner=counter.enabled && counter.owner==runtime?runtime:nullptr;}
extern "C" bool ps2xResearchVuBoundaryIsExecutor(PS2Runtime *runtime) noexcept
{return executorOwner==runtime && runtime && counter.enabled && counter.owner==runtime;}
extern "C" void ps2xResearchVuBoundaryFinish(PS2Runtime *runtime,uint32_t failed) noexcept
{
    const Environment environment;
    if(!counter.enabled || counter.owner!=runtime || counter.finished)return;
    counter.finished=true;
    try{
        std::ostringstream out;
        out<<"[vu-boundaries] {\"schema\":1,\"window\":[1600,2000],\"window_source\":\"memory.gs.vsyncTick\",\"run_failed\":"<<failed
           <<",\"counter_errors\":"<<counter.errors<<",\"unfinished_positive_call\":"<<(counter.inFlight?1u:0u)
           <<",\"budget_hist_layout\":\"indices0..32 exact;33..43 powers33..64 through32769..65536;44 overcap\""
           <<",\"memory_kind_layout\":\"1/2VU1codeR/W,3/4VU1dataR/W,5VIFstatR,6VIFfbrstW,7/8otherVIFregR/W,9VIFfifoW,10/11VIFdmaR/W,12/13otherBridgeR/W,14TLBunclassified\""
           <<",\"identity_bits\":\"1ctx,2activeContext,4executingGuest,8matchingRAM_or_sealedControlSite\",\"xgkick_counted\":false,\"ebit_latch_counted\":false,\"memory_counts_are_bridges_not_instruction_proofs\":true,\"vif_wait_mpg_unpack_collected\":false,\"total\":";
        counts(out,counter.total);out<<",\"scene\":";counts(out,counter.window);out<<"}\n";
        const auto line=out.str();std::fwrite(line.data(),1u,line.size(),stderr);
    }catch(...){std::fputs("[vu-boundaries] {\"schema\":1,\"export_failed\":true}\n",stderr);}
}

#if !defined(PS2X_VU_BOUNDARY_COUNTER_NATIVE_TEST)
extern "C" void ps2xResearchEeVuControlAccess(PS2Runtime *runtime,R5900Context *ctx,uint32_t pc,
                                              uint32_t reg,uint32_t write,uint32_t value) noexcept
{
    if(!active(runtime))return;
    const bool sealedSite=(!write && reg==29u && (pc==0x4045dcu || pc==0x4045fcu || pc==0x4047d8u)) ||
        (!write && reg==28u && (pc==0x4040a0u || pc==0x406ef8u)) ||
        (write && reg==28u && (pc==0x4040a8u || pc==0x406f00u));
    const uint32_t id=identity(runtime,ctx)|(sealedSite?8u:0u);const bool samePc=ctx && ctx->pc==pc;
    controlAccess(tick(runtime),pc,reg,write,value,id,samePc,runtime->vu1Busy());
}
extern "C" void ps2xResearchEeVuMemoryAccess(PS2Runtime *runtime,uint64_t observedTick,uint32_t observedBusy,uint32_t pc,uint32_t id,uint32_t address,
                                             uint32_t width,uint32_t write,uint64_t lo,uint64_t hi) noexcept
{
    if(!active(runtime))return;
    memoryAccess(observedTick,pc,id,address,width,write,lo,observedBusy!=0u);
    (void)hi;
}
extern "C" void ps2xResearchVuBoundaryRunBegin(PS2Runtime *runtime,uint32_t budget) noexcept
{if(active(runtime))runBegin(tick(runtime),budget);}
extern "C" void ps2xResearchVuBoundaryRunEnd(PS2Runtime *runtime,uint64_t before,uint64_t after,uint32_t reason,uint32_t flags) noexcept
{if(active(runtime))runEnd(before,after,reason,flags);}
extern "C" void ps2xResearchVuBoundaryDispatch(PS2Runtime *runtime,uint32_t stage,uint32_t busy) noexcept
{
    if(!active(runtime))return;if(stage>=3u){++counter.errors;return;}
    scopes(tick(runtime),[&](Counts &c){++c.dispatch[stage];c.dispatchBusy[stage]+=busy!=0u;});
}
extern "C" void ps2xResearchVuBoundaryAccount(PS2Runtime *runtime,uint32_t cycles,uint32_t executing) noexcept
{
    if(!active(runtime))return;
    const unsigned kind=cycles==8u && !executing?0u:cycles==32u && executing?1u:cycles==1u && !executing?2u:3u;
    counter.lastAccount=kind;
    scopes(tick(runtime),[&](Counts &c){++c.accountCalls[kind];c.accountCycles[kind]+=cycles?cycles:1u;});
}
extern "C" void ps2xResearchVuBoundaryVif(PS2Memory *memory,uint32_t kind,uint32_t command,uint32_t amount) noexcept
{
    PS2Runtime *runtime=executorOwner;
    if(!active(runtime) || &runtime->memory()!=memory)return;if(kind>=6u){++counter.errors;return;}
    scopes(tick(runtime),[&](Counts &c){++c.vifEvents[kind];c.vifAmount[kind]+=amount;});
    (void)command;
}
#endif
