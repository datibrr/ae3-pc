"""Compiler scheduling IR for the frozen CFG, never a new runtime fallback.

Each schedule is conditional on an idle external pipeline and explicit incoming
readiness bounds. Dynamic-resource blocks remain unsupported. This file does
not emit executable implementations for previously untranslated instructions.
"""
import json


def accesses(usage):
    result=[]
    for access in usage['vfRead']:
        result.extend(('vf',access['reg'],lane) for lane in range(4) if access['lanes']&(8>>lane))
    result.extend(('vi',reg) for reg in range(1,16) if usage['viRead']&(1<<reg))
    result.extend(('acc',lane) for lane in range(4) if usage['accRead']&(8>>lane))
    return result


def schedule(rows):
    known={}; incoming={}; cycle=0; issued=[]
    for row in rows:
        upper,lower=row['upperUsage'],row['lowerUsage']
        if upper['reserved'] or lower['reserved']:
            return dict(schedule_available=False,reason='reserved instruction; original strict behavior retained')
        if lower['pipeline'] in (3,4,7) or lower['waitQ'] or lower['waitP']:
            return dict(schedule_available=False,reason='FDIV/EFU/Q/P/PATH1 dynamic-resource boundary')
        reads=accesses(upper)+accesses(lower)
        ready=max([cycle]+[known[key] for key in reads if key in known])
        for key in reads:
            if key not in known:
                incoming[key]=min(incoming.get(key,ready),ready)
        writes=[]
        for usage,is_upper in ((lower,False),(upper,True)):
            access=usage['vfWrite'];reg=access['reg']
            if reg and (is_upper or row['suppressedLowerVf']!=reg):
                latency=usage['vfLatency'] or usage['latency']
                for lane in range(4):
                    if access['lanes']&(8>>lane):
                        key=('vf',reg,lane);known[key]=ready+latency
                        writes.append(dict(resource=list(key),ready_cycle=ready+latency))
        for reg in range(1,16):
            if lower['viWrite']&(1<<reg):
                key=('vi',reg);known[key]=ready+(lower['viLatency'] or lower['latency'])
                writes.append(dict(resource=list(key),ready_cycle=known[key]))
        for lane in range(4):
            if upper['accWrite']&(8>>lane):
                key=('acc',lane);known[key]=ready+1
                writes.append(dict(resource=list(key),ready_cycle=known[key]))
        issued.append(dict(pc=row['pc'],issue_cycle=ready,internal_stall_cycles=ready-cycle,
            writes=writes,branch_backup_write=bool(lower['viWrite'] and lower['delaysNextBranchRead']),
            functional_flag_work='must lower actual execUpper semantics; not represented as dead',
            memory_effect='runtime address/value and original commit order still required' if lower['pipeline']==2 else None))
        cycle=ready+1
    return dict(schedule_available=True,cycles_to_next_boundary=cycle,pairs=issued,
        incoming_ready_guards=[dict(resource=list(key),maximum_relative_ready=bound) for key,bound in sorted(incoming.items())],
        final_ready=[dict(resource=list(key),relative_ready=value) for key,value in sorted(known.items())],
        entry_requirements='no external pending queues/XGKICK/branch/end/halt; all named incoming ready guards hold',
        full_functional_codegen=False,flags_and_queue_slots_not_discarded=True)


def main():
    from native_common import HERE, ORIGINAL, sha, write_json
    program=json.loads((HERE/'program_ir.json').read_bytes())
    header=ORIGINAL/'ps2xRuntime/include/runtime/ps2_vu1.h'
    assert 'kAccForwardLatency = 1u;' in header.read_text(encoding='utf8')
    rows={row['pc']:row for row in program['pairs']}
    blocks=[]
    for block in program['blocks']:
        selected=[rows[pc] for pc in range(block['start_pc'],block['end_pc_exclusive'],8)]
        blocks.append(dict(start_pc=block['start_pc'],end_pc_exclusive=block['end_pc_exclusive'],
                           boundary=block['boundary_at_start'],**schedule(selected)))
    result=dict(schema=1,program_ir_sha256=sha(HERE/'program_ir.json'),source_header_sha256=sha(header),
        source_codegen_sha256=sha(HERE/'schedule_cfg.py'),code_sha256=program['code_sha256'],blocks=blocks,
        readiness_semantics='same VF-lane/VI1..15/ACC dependencies as original calculatePairReadyCycle; conditional idle-entry schedule, not guessed runtime stalls',
        full_codegen_not_claimed=True,dynamic_boundary_codegen_not_claimed=True,gameplay_acceleration_accepted=False)
    write_json(HERE/'schedule_ir.json',result)
    print(json.dumps(dict(complete=True,cfg_blocks=len(blocks),conditionally_scheduled=sum(b['schedule_available'] for b in blocks),
                          dynamic_or_reserved=sum(not b['schedule_available'] for b in blocks),sha256=sha(HERE/'schedule_ir.json'))))


if __name__=='__main__':main()
