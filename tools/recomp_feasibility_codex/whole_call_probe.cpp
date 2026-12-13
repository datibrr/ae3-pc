// SPDX-License-Identifier: GPL-3.0-only
// Candidate whole-call comparison, PS2Recomp 2c5fbb9389e11dd95693385969490c9e8e6f57b4.
// Link real runtime/IOP libraries and local generated objects/registry. No game
// bodies, replacements, window/audio initialization or acceptance gates here.
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "ps2x/iop/research_failure.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(PS2X_STRICT_RETURN_DIAGNOSTICS) || PS2X_STRICT_RETURN_DIAGNOSTICS != 0
#error Direct whole calls require the actual generated JR-ra C++ return path
#endif
#if !defined(PS2X_STRICT_UNIMPLEMENTED) || PS2X_STRICT_UNIMPLEMENTED != 1
#error Link the actual strict runtime and compile this harness with its policy
#endif

namespace
{
    namespace fs = std::filesystem;
    static_assert(std::endian::native == std::endian::little);

    std::string jsonString(const std::string &text)
    {
        static constexpr char digits[]="0123456789abcdef";
        std::string result="\"";
        for(unsigned char value:text)
        {
            if(value=='"'||value=='\\') result+=std::string("\\")+static_cast<char>(value);
            else if(value<32) { result+="\\u00";result+=digits[value>>4];result+=digits[value&15]; }
            else result+=static_cast<char>(value);
        }
        return result+'"';
    }

    // BEGIN WHOLE_CONTEXT_SCHEMA: also parsed by prepare_whole_call.py.
#define WHOLE_SCALARS(X) \
    X(pc,4) X(insn_count,8) X(hi,8) X(lo,8) X(hi1,8) X(lo1,8) X(sa,4) \
    X(vu0_q,4) X(vu0_p,4) X(vu0_i,4) X(vu0_r,16) X(vu0_acc,16) \
    X(vu0_status,2) X(vu0_mac_flags,4) X(vu0_clip_flags,4) X(vu0_clip_flags2,4) \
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
#define WHOLE_ARRAYS(X) \
    X(r,32,16) X(vu0_vf,32,16) X(vi,16,2) X(vu0_cf,4,4) X(cop2_ccr,32,4) X(f,32,4)
    // END WHOLE_CONTEXT_SCHEMA

    struct Field { std::string name; uint8_t *data; size_t bytes; };
    std::vector<Field> fields(R5900Context &context)
    {
        std::vector<Field> result;
#define SCALAR(name,width) static_assert(sizeof(context.name)==width); result.push_back({#name,reinterpret_cast<uint8_t *>(&context.name),width});
        WHOLE_SCALARS(SCALAR)
#undef SCALAR
#define ARRAY(name,count,width) static_assert(sizeof(context.name)/sizeof(context.name[0])==count); static_assert(sizeof(context.name[0])==width); \
        for(size_t index=0;index<count;++index) result.push_back({std::string(#name)+"."+std::to_string(index),reinterpret_cast<uint8_t *>(&context.name[index]),width});
        WHOLE_ARRAYS(ARRAY)
#undef ARRAY
        return result;
    }

    uint64_t number(const std::string &text, int base)
    {
        uint64_t result = 0;
        const auto parsed = std::from_chars(text.data(), text.data()+text.size(), result, base);
        if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data()+text.size())
            throw std::runtime_error("Invalid unsigned integer");
        return result;
    }
    std::vector<uint8_t> unhex(const std::string &text, size_t bytes)
    {
        if (text.size()!=2*bytes) throw std::runtime_error("Wrong fixture byte width");
        std::vector<uint8_t> result(bytes);
        for(size_t index=0;index<bytes;++index) result[index]=static_cast<uint8_t>(number(text.substr(2*index,2),16));
        return result;
    }
    std::string hex(const uint8_t *bytes,size_t count)
    {
        static constexpr char digits[]="0123456789abcdef";
        std::string result;
        for(size_t index=0;index<count;++index) { result+=digits[bytes[index]>>4];result+=digits[bytes[index]&15]; }
        return result;
    }
    R5900Context loadContext(const fs::path &path)
    {
        R5900Context result;
        auto descriptors=fields(result);
        std::set<std::string> seen;
        std::ifstream stream(path);
        std::string line;
        if(!std::getline(stream,line)||line!="PS2X_WHOLE_CONTEXT_V1") throw std::runtime_error("Unknown context format");
        while(std::getline(stream,line))
        {
            std::istringstream input(line);
            std::string name,sizeText,value,extra;
            if(!(input>>name>>sizeText>>value)||(input>>extra)||!seen.insert(name).second)
                throw std::runtime_error("Malformed/duplicate context field");
            const auto field=std::find_if(descriptors.begin(),descriptors.end(),[&](const auto &item){return item.name==name;});
            if(field==descriptors.end()||number(sizeText,10)!=field->bytes) throw std::runtime_error("Unknown context field/width");
            const auto data=unhex(value,field->bytes);
            if(name=="in_delay_slot"&&data[0]>1) throw std::runtime_error("Invalid bool representation");
            std::memcpy(field->data,data.data(),data.size());
        }
        if(!stream.eof()||seen.size()!=descriptors.size()) throw std::runtime_error("Incomplete context fixture");
        return result;
    }
    void writeContext(const fs::path &path,R5900Context &context)
    {
        std::ofstream stream(path,std::ios::binary);
        stream<<"PS2X_WHOLE_CONTEXT_V1\n";
        for(const auto &field:fields(context)) stream<<field.name<<' '<<field.bytes<<' '<<hex(field.data,field.bytes)<<'\n';
        stream.flush();
        if(!stream) throw std::runtime_error("Cannot write context artifact");
    }
    std::vector<uint8_t> loadRam(const fs::path &path)
    {
        if(fs::file_size(path)!=PS2_RAM_SIZE) throw std::runtime_error("RAM fixture must contain exactly 32 MiB");
        std::vector<uint8_t> result(PS2_RAM_SIZE);
        std::ifstream stream(path,std::ios::binary);
        if(!stream.read(reinterpret_cast<char *>(result.data()),result.size())) throw std::runtime_error("RAM read failed");
        return result;
    }
    struct Write { uint32_t address;std::vector<uint8_t> before,after; };
    std::vector<Write> loadWrites(const fs::path &path,const std::vector<uint8_t> &initial,const std::vector<uint8_t> &expected)
    {
        std::ifstream stream(path);
        std::string line;
        if(!std::getline(stream,line)||line!="PS2X_WHOLE_WRITES_V1") throw std::runtime_error("Unknown write-intent format");
        std::vector<Write> writes;
        auto reconstructed=initial;
        while(std::getline(stream,line))
        {
            std::istringstream input(line);
            std::string addressText,sizeText,before,after,extra;
            if(!(input>>addressText>>sizeText>>before>>after)||(input>>extra)) throw std::runtime_error("Malformed write intent");
            const auto address=number(addressText,16),size=number(sizeText,10);
            if(size==0||size>PS2_RAM_SIZE||address>PS2_RAM_SIZE-size) throw std::runtime_error("Write intent outside RAM");
            Write write{static_cast<uint32_t>(address),unhex(before,size),unhex(after,size)};
            if(!std::equal(write.before.begin(),write.before.end(),reconstructed.begin()+address)) throw std::runtime_error("Write-intent before bytes disagree");
            std::copy(write.after.begin(),write.after.end(),reconstructed.begin()+address);
            writes.push_back(std::move(write));
        }
        if(!stream.eof()||reconstructed!=expected) throw std::runtime_error("RAM expectation differs outside declared write effects");
        return writes;
    }
    void snapshot(std::ostream &out,const EeKernelSnapshot &state)
    {
        out<<"{\"sequence\":"<<state.sequence<<",\"ee_cycle\":"<<state.eeCycle
           <<",\"slice_end_cycle\":"<<state.sliceEndCycle<<",\"next_event_cycle\":"<<state.nextEventCycle
           <<",\"running_thread_id\":"<<state.runningThreadId<<",\"threads\":[";
        for(size_t index=0;index<state.threads.size();++index)
        {
            const auto &thread=state.threads[index];
            out<<(index?",":"")<<"{\"id\":"<<thread.id<<",\"pc\":"<<thread.pc<<",\"ra\":"<<thread.ra
               <<",\"sp\":"<<thread.sp<<",\"context_gp\":"<<thread.contextGp<<",\"entry\":"<<thread.entry
               <<",\"stack\":"<<thread.stack<<",\"stack_size\":"<<thread.stackSize<<",\"gp\":"<<thread.gp
               <<",\"initial_priority\":"<<thread.initialPriority<<",\"current_priority\":"<<thread.currentPriority
               <<",\"status\":"<<static_cast<unsigned>(thread.status)<<",\"wait_reason\":"<<static_cast<unsigned>(thread.waitReason)
               <<",\"wait_id\":"<<thread.waitId<<",\"suspend_count\":"<<thread.suspendCount
               <<",\"wakeup_count\":"<<thread.wakeupCount<<",\"invocation_depth\":"<<thread.invocationDepth<<'}';
        }
        out<<"],\"semaphores\":[";
        for(size_t index=0;index<state.semaphores.size();++index)
        {
            const auto &semaphore=state.semaphores[index];
            out<<(index?",":"")<<"{\"id\":"<<semaphore.id<<",\"count\":"<<semaphore.count
               <<",\"max_count\":"<<semaphore.maxCount<<",\"waiters\":"<<semaphore.waiters<<'}';
        }
        out<<"],\"event_flags\":[";
        for(size_t index=0;index<state.eventFlags.size();++index)
        {
            const auto &flag=state.eventFlags[index];
            out<<(index?",":"")<<"{\"id\":"<<flag.id<<",\"bits\":"<<flag.bits<<",\"init_bits\":"<<flag.initBits
               <<",\"attr\":"<<flag.attr<<",\"waiters\":"<<flag.waiters<<'}';
        }
        out<<"]}";
    }
}

int main(int argc,char **argv)
{
    fs::path output;
    std::string stage="fixture";
    try
    {
        std::map<std::string,std::string> args;
        const std::set<std::string> allowed{"--entry","--initial-context","--expected-context","--initial-ram","--expected-ram","--writes","--out","--device-state"};
        for(int index=1;index<argc;index+=2)
        {
            if(index+1>=argc||!allowed.contains(argv[index])||!args.emplace(argv[index],argv[index+1]).second)
                throw std::runtime_error("Expected unique whole-call fixture arguments");
        }
        for(const auto &name:allowed)
            if(name!="--device-state"&&!args.contains(name))
                throw std::runtime_error("Required: --entry <hex> --initial-context --expected-context --initial-ram --expected-ram --writes --out");
        uint32_t vif1Mark=0u;
        const bool deviceSeeded=args.contains("--device-state");
        if(deviceSeeded)
        {
            std::ifstream devices(fs::u8path(args.at("--device-state")));
            std::string schema,name,value,extra;
            if(!std::getline(devices,schema)||schema!="PS2X_WHOLE_DEVICES_V1"||
               !(devices>>name>>value)||name!="vif1_mark"||number(value,16)>0xffffu||
               (devices>>extra)||!devices.eof())
                throw std::runtime_error("Device fixture requires exactly one 16-bit VIF1 MARK seed");
            vif1Mark=static_cast<uint32_t>(number(value,16));
        }
        const auto entry=number(args.at("--entry"),16);
        if(entry>UINT32_MAX||(entry&3)) throw std::runtime_error("Invalid native function entry");
        output=fs::absolute(fs::u8path(args.at("--out"))).lexically_normal();
        if(fs::exists(output)) throw std::runtime_error("Output must be new");
        fs::create_directories(output);
        auto initial=loadContext(fs::u8path(args.at("--initial-context")));
        auto expected=loadContext(fs::u8path(args.at("--expected-context")));
        const auto inputRam=loadRam(fs::u8path(args.at("--initial-ram")));
        const auto expectedRam=loadRam(fs::u8path(args.at("--expected-ram")));
        const auto writes=loadWrites(fs::u8path(args.at("--writes")),inputRam,expectedRam);
        const std::array<uint8_t,16> zero{};
        if(initial.pc!=entry||initial.in_delay_slot||std::memcmp(&initial.r[0],zero.data(),zero.size())!=0)
            throw std::runtime_error("Candidate requires entry PC, ordinary instruction state and zero GPR0");
        if(expected.pc!=getRegU32(&initial,31)||expected.in_delay_slot)
            throw std::runtime_error("Expected final PC must be the explicit JR-ra return address");
        for(const auto &name:{"input","host","mc0","cd"}) fs::create_directory(output/name);
        PS2Runtime::IoPaths paths{};
        paths.elfDirectory=output/"input";paths.hostRoot=output/"host";paths.mcRoot=output/"mc0";paths.cdRoot=output/"cd";
        PS2Runtime::setIoPaths(paths);
        stage="runtime_core";
        PS2Runtime runtime;
        runtime.setMissingFunctionPolicy(PS2Runtime::MissingFunctionPolicy::Stop);
        if(!runtime.memory().initialize()||!runtime.syncCoreSubsystems()) throw std::runtime_error("Real runtime core initialization failed");
        R5900Context seed;seed.pc=static_cast<uint32_t>(entry);
        auto &scheduler=runtime.eeScheduler();
        scheduler.bindMainContextForSyscall(seed,runtime.memory().getRDRAM());
        scheduler.publishSnapshot();
        const auto bound=scheduler.snapshot();
        auto *context=scheduler.currentContext();
        if(!context||scheduler.rdram()!=runtime.memory().getRDRAM()) throw std::runtime_error("No public kernel context binding");
        // reset/binding creates a scheduler-owned context copy and resets timers.
        // Apply every fixture byte only after those genuine initialization steps.
        std::memcpy(runtime.memory().getRDRAM(),inputRam.data(),inputRam.size());
        *context=initial;
        if(deviceSeeded)
        {
            if(!runtime.memory().writeIORegister(0x10003c30u,vif1Mark)||
               runtime.memory().readIORegister(0x10003c30u)!=vif1Mark)
                throw std::runtime_error("Real VIF1 MARK register did not retain the explicit device seed");
        }
        scheduler.publishSnapshot();
        const auto inputSnapshot=scheduler.snapshot();
        writeContext(output/"actual_initial.context",*context);
        stage="native_binding";
        if(!runtime.hasFunction(static_cast<uint32_t>(entry))) throw std::runtime_error("Exact generated native function is absent; no substitute allowed");
        const auto function=runtime.lookupFunction(static_cast<uint32_t>(entry));
        stage="direct_call";
        function(runtime.memory().getRDRAM(),context,&runtime);
        ps2x::iop::research::rethrowDeferredFailure();
        if(runtime.isStopRequested()||scheduler.currentContext()!=context) throw std::runtime_error("Whole call requested stop or changed scheduler context");
        stage="comparison";
        scheduler.publishSnapshot();
        const auto finalSnapshot=scheduler.snapshot();
        writeContext(output/"actual_final.context",*context);
        std::ofstream ramOut(output/"actual_final.ram",std::ios::binary);
        ramOut.write(reinterpret_cast<const char *>(runtime.memory().getRDRAM()),PS2_RAM_SIZE);
        ramOut.flush();
        if(!ramOut) throw std::runtime_error("Cannot write actual RAM artifact");
        auto actualFields=fields(*context),expectedFields=fields(expected);
        size_t contextDifferences=0,ramDifferences=0,changedRamBytes=0;
        std::vector<std::string> differentFields;
        for(size_t index=0;index<actualFields.size();++index)
            if(std::memcmp(actualFields[index].data,expectedFields[index].data,actualFields[index].bytes)!=0)
            { ++contextDifferences;differentFields.push_back(actualFields[index].name); }
        const auto *actualRam=runtime.memory().getRDRAM();
        for(size_t index=0;index<PS2_RAM_SIZE;++index)
        { ramDifferences+=actualRam[index]!=expectedRam[index];changedRamBytes+=actualRam[index]!=inputRam[index]; }
        const bool returned=context->pc==expected.pc&&!context->in_delay_slot;
        const bool matches=returned&&contextDifferences==0&&ramDifferences==0;
        std::ofstream report(output/"comparison.json",std::ios::binary);
        report<<"{\"schema\":\"PS2X_WHOLE_COMPARISON_V1\",\"candidate_only\":true,\"g4b_gate_passed\":false,"
              <<"\"window_audio_initialized\":false,\"direct_calls\":1,\"entry\":"<<entry
              <<",\"returned_to_expected_pc\":"<<(returned?"true":"false")<<",\"matches\":"<<(matches?"true":"false")
              <<",\"context_fields_compared\":"<<actualFields.size()<<",\"context_fields_different\":"<<contextDifferences
              <<",\"ram_bytes_compared\":"<<PS2_RAM_SIZE<<",\"ram_bytes_different\":"<<ramDifferences
              <<",\"ram_bytes_changed\":"<<changedRamBytes<<",\"declared_write_effects\":"<<writes.size()
              <<",\"vif1_mark_seeded\":"<<(deviceSeeded?"true":"false")<<",\"vif1_mark_input\":"<<vif1Mark
              <<",\"native_mmio_write_trace_verified\":false"
              <<",\"ordered_native_write_trace_verified\":false,\"snapshot_before_fixture\":";
        snapshot(report,bound);report<<",\"snapshot_input\":";snapshot(report,inputSnapshot);
        report<<",\"snapshot_final\":";snapshot(report,finalSnapshot);
        report<<",\"different_fields\":[";
        for(size_t index=0;index<differentFields.size();++index) report<<(index?",":"")<<'"'<<differentFields[index]<<'"';
        report<<"]}\n";
        report.flush();if(!report) throw std::runtime_error("Cannot commit comparison report");
        std::cout<<"{\"candidate_comparison_matches\":"<<(matches?"true":"false")<<",\"g4b_gate_passed\":false}\n";
        return matches?0:2;
    }
    catch(const EeDispatcherTransfer &)
    {
        std::cerr<<"{\"error\":\"scheduler_transfer_requires_separate_resume_fixture\",\"g4b_gate_passed\":false}\n";
        return 3;
    }
    catch(const std::exception &error)
    {
        std::cerr<<"{\"error\":"<<jsonString(error.what())<<",\"stage\":"<<jsonString(stage)<<",\"g4b_gate_passed\":false}\n";
        return 1;
    }
    catch(...)
    {
        std::cerr<<"{\"error\":\"whole_call_precondition_or_execution_failed\",\"g4b_gate_passed\":false}\n";
        return 1;
    }
}
