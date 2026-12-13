"""Regenerate private original-code-dependent files from two exact local inputs; never build."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
from generator import metadata, path
from ir.schedule_cfg import accesses

HERE=Path(__file__).resolve().parent


def pin(file):
    return dict(path=str(file.resolve()),bytes=file.stat().st_size,sha256=hashlib.sha256(file.read_bytes()).hexdigest())


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--code',type=Path,required=True)
    parser.add_argument('--core',type=Path)
    parser.add_argument('--out',type=Path,required=True)
    parser.add_argument('--include-only',action='store_true',help='Generate the verified include and control header')
    options=parser.parse_args()
    if options.include_only == (options.core is not None):
        parser.error('Choose either --core or --include-only.')
    manifest_path = HERE / ('include_manifest.json' if options.include_only else 'manifest.json')
    manifest=json.loads(manifest_path.read_bytes())
    code_path=options.code.resolve()
    base=options.core.resolve() if options.core else None
    inputs=[(code_path,'code')]
    if base is not None:
        inputs.append((base,'core'))
    for actual,key in inputs:
        expected=manifest['local_inputs'][key]
        assert pin(actual)['sha256']==expected['sha256'] and actual.stat().st_size==expected['bytes'],key
    root=options.out.resolve();assert not root.exists(),'Never overwrite prior generated sources.'
    assert root!=HERE and not root.is_relative_to(HERE),'Keep original-code-dependent outputs outside this source package.'
    root.mkdir(parents=True);out=root / 'candidate';out.mkdir()
    code=code_path.read_bytes()
    spans = [(0xf0, 0x1e0), (0x348, 0x490), (0x4b0, 0x5f8), (0x640, 0x6c0)]
    rows = {pc: metadata(pc, *struct.unpack_from('<II', code, pc)) for lo, hi in spans for pc in range(lo, hi, 8)}
    paths = [path(rows, 0xf0, None)] + [path(rows, start, choice) for start in (0x348, 0x4b0) for choice in (0, 1, 2, None)]
    stalls = {}
    for trace in paths:
        for row in trace['issues']:
            if row['pc'] in stalls: assert stalls[row['pc']] == row['stall'], 'Path-dependent stall needs a separate block, not a guessed schedule'
            stalls[row['pc']] = row['stall']
    assert set(stalls) == set(rows)
    ends = [max(p['complete_end'] for p in paths if p['start'] == start) for start in (0xf0, 0x348, 0x4b0)]
    pairs = [max(p['pairs'] for p in paths if p['start'] == start) for start in (0xf0, 0x348, 0x4b0)]
    guards = []
    for index, (lo, hi) in enumerate(spans):
        words = struct.unpack('<' + 'I' * ((hi-lo)//4), code[lo:hi])
        guards.append('    static constexpr uint32_t body' + str(index) + '[]{' + ','.join(f'0x{word:08x}u' for word in words) + '};')
    guards.append('    if ((program == 0u && std::memcmp(vuCode + 0xf0u, body0, sizeof(body0))) ||\n'
        '        (program == 1u && std::memcmp(vuCode + 0x348u, body1, sizeof(body1))) ||\n'
        '        (program == 2u && std::memcmp(vuCode + 0x4b0u, body2, sizeof(body2))) ||\n'
        '        (program != 0u && std::memcmp(vuCode + 0x640u, body3, sizeof(body3)))) return false;')
    issues, checks = [], []
    for pc, row in sorted(rows.items()):
        u, l = row['upperUsage'], row['lowerUsage']; vi = next((r for r in range(1,16) if l['viWrite'] & (1 << r)), 0)
        args = f"0x{row['upper']:08x}u,0x{row['lower']:08x}u,{stalls[pc]}u,{u['vfWrite']['reg']}u,{u['vfWrite']['lanes']}u,{u['accWrite']}u,{vi}u,{str(l['delaysNextBranchRead']).lower()}"
        issues.append(f'        case 0x{pc:04x}u: issue.template operator()<{args}>(); break;')
        reads = [0, 0, 0]
        for resource in accesses(u) + accesses(l):
            at = resource[1] * 4 + resource[2] if resource[0] == 'vf' else 127 + resource[1] if resource[0] == 'vi' else 143 + resource[1]
            reads[at // 64] |= 1 << (at % 64)
        checks.append(f'    check(0x{row["upper"]:08x}u,0x{row["lower"]:08x}u,{u["vfWrite"]["reg"]}u,{u["vfWrite"]["lanes"]}u,{u["accWrite"]}u,{vi}u,{str(l["delaysNextBranchRead"]).lower()},'
            f'{l["pipeline"]}u,{l["latency"]}u,{str(l["waitQ"]).lower()},' + ','.join(f'0x{x:016x}ull' for x in reads) + ');')
    text = (HERE / 'hot_blocks_body.inc.in').read_text().replace('@MAXIMUM_END@', ','.join(str(x)+'u' for x in ends)).replace('@MAXIMUM_PAIRS@', ','.join(str(x)+'u' for x in pairs)).replace('@CODE_GUARDS@', '\n'.join(guards)).replace('@ISSUES@', '\n'.join(issues))
    (out / 'ps2_vu0_hot_blocks.inc').write_text(text, encoding='utf-8', newline='\r\n')
    (root / 'plan_checks.inc').write_text('\n'.join(checks) + '\n', encoding='utf-8', newline='\r\n')

    for name in ['ps2_vu0_hot_blocks_control.h','ps2_vu1_host_fp.h']:
        shutil.copyfile(HERE / name,out / name)
    if options.include_only:
        inc=pin(out / 'ps2_vu0_hot_blocks.inc')
        expected=manifest['generated']['candidate/ps2_vu0_hot_blocks.inc']
        assert inc['sha256']==expected['sha256'] and inc['bytes']==expected['bytes'],inc['path']
        print(json.dumps(dict(complete=True,include=inc,compiler_runs=0,guest_runs=0)))
        return
    target=out / 'ps2_vu1_core.cpp';target.write_bytes(base.read_bytes().replace(b'\r\n',b'\n'))
    env=os.environ.copy()
    for name in ['GIT_DIR','GIT_WORK_TREE','GIT_INDEX_FILE']:env.pop(name,None)
    env['GIT_CEILING_DIRECTORIES']=str(root)
    command=['git','-c','gc.auto=0','-c','maintenance.auto=false','-c','core.autocrlf=false','-c','core.eol=lf','apply','--whitespace=nowarn']
    patch=str(HERE / 'ps2_vu1_core.cpp.patch')
    subprocess.run(command+['--check',patch],cwd=out,env=env,check=True)
    subprocess.run(command+[patch],cwd=out,env=env,check=True)
    subprocess.run(command+['--reverse','--check',patch],cwd=out,env=env,check=True)
    target.write_bytes(target.read_bytes().replace(b'\r\n',b'\n').replace(b'\n',b'\r\n'))
    origin=manifest['historical_schedule_metadata']
    schedule=dict(source_code=origin['source_code'],original_core=origin['original_core'],reused_schedule_accesses=origin['reused_schedule_accesses'],
        scope=origin['scope'],assumptions=origin['assumptions'],rows=list(rows.values()),paths=paths,per_PC_stall=stalls,maximum_end=ends,maximum_pairs=pairs)
    (root / 'schedule.json').write_text(json.dumps(schedule,indent=2)+'\n',encoding='utf-8',newline='\r\n')
    fixture=root / 'fixture';shutil.copytree(HERE / 'fixtures',fixture)
    shutil.copyfile(root / 'plan_checks.inc',fixture / 'plan_checks.inc')
    generated=[]
    for relative,expected in manifest['generated'].items():
        actual=pin(root / relative)
        assert actual['sha256']==expected['sha256'] and actual['bytes']==expected['bytes'],relative
        generated.append(dict(relative=relative,**actual))
    receipt=dict(complete=True,compiler_runs=0,native_runs=0,guest_runs=0,actual_inputs=dict(code=pin(code_path),core=pin(base)),
        historical_input_identity=manifest['local_inputs'],historical_metadata_reproduced=True,
        historical_metadata_is_not_actual_read_path=True,generated=generated,core_patch_apply_reverse_check=True,
        source_dependencies='Original unchanged P1 sibling/runtime/engine headers remain external.',
        native_fixture_scope='Finite generic fixture parts plus regenerated plan_checks; existing external driver and local capture inputs are still required.')
    (root / 'preparation.json').write_text(json.dumps(receipt,indent=2)+'\n',encoding='utf-8',newline='\n')
    print(json.dumps(dict(complete=True,generated=[dict(relative=r['relative'],sha256=r['sha256']) for r in generated],compiler_runs=0,native_runs=0,guest_runs=0)))


if __name__=='__main__':main()
