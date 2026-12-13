"""Insert a straight clip body into an already prepared private hot-block include.

Reads the local 4096-byte VU0 code and the private ps2_vu0_hot_blocks.inc produced by
vu0_hot_blocks_codex/prepare_sources.py. Writes a new private include next to nothing
in this package; never builds. Original opcode words appear only in the private output.
"""
import argparse
import hashlib
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
NOP_LOWER, NOP_UPPER_MASK = 0x8000033C, 0x01FFFFFF
ACC_LATENCY, FMAC_LATENCY, VI_LATENCY = 1, 4, 1   # kAccForwardLatency, kFmacLatency, hot template VI


def load(codex_package):
    sys.path.insert(0, str(codex_package))
    from generator import metadata, path
    return metadata, path


def pair_code(row, delay_checks, label_prefix=""):
    u, l = row['upperUsage'], row['lowerUsage']
    up, lo, pc = row['upper'], row['lower'], row['pc']
    vi = next((r for r in range(1, 16) if l['viWrite'] & (1 << r)), 0)
    acc = u['accWrite']
    out = [f'    {label_prefix}L_{pc:04x}: {{']
    if vi: out.append(f'        const int32_t oldVi = m_state.vi[{vi}];')
    if acc: out.append('        const uint8_t oldOverflow = m_state.accOverflow;')
    if (up & NOP_UPPER_MASK) == 0x2FF: out.append(f'        m_currentUpperInstruction = 0x{up:08x}u;')
    else: out.append(f'        execUpper(0x{up:08x}u);')
    if lo != NOP_LOWER: out.append(f'        execLower(0x{lo:08x}u, vuData, dataSize, gs, memory, 0x{up:08x}u);')
    out.append('        m_viBranchBackupValid = false;')
    if acc: out.append(f'        m_state.accOverflow = static_cast<uint8_t>((oldOverflow & ~{acc}u) | (m_state.accOverflow & {acc}u));')
    if vi: out.append(f'        m_state.vi[{vi}] = static_cast<int16_t>(m_state.vi[{vi}]); // queue commit width')
    if vi and l['delaysNextBranchRead']: out.append(f'        recordViWriteForBranch({vi}, oldVi);')
    out.append('        pairEnd();')
    if up & 0x40000000: out.append('        m_state.ebit = true;')
    out.append('        tick();')
    for target, path_id in delay_checks.get(pc, []):
        out.append(f'        if (m_state.pc == 0x{target:04x}u) {{ path = {path_id}u; '
                   f'goto {label_prefix}L_{target:04x}; }}')
    out.append('    }')
    return out


def end_metadata(rows, issues):
    """Replay exactly the hot template's queue bookkeeping for one path."""
    seq, vf_ready, vf_latest, vi_ready, vi_latest, acc_ready, acc_latest = 0, {}, {}, {}, {}, {}, {}
    for cycle, item in enumerate(issues):
        assert item['stall'] == 0 and item['issue'] == cycle, 'straight body needs stall-free issue'
        row = rows[item['pc']]; u, l = row['upperUsage'], row['lowerUsage']
        fd, mask, acc = u['vfWrite']['reg'], u['vfWrite']['lanes'], u['accWrite']
        vi = next((r for r in range(1, 16) if l['viWrite'] & (1 << r)), 0)
        if fd and mask:
            seq += 1
            for lane in range(4):
                if mask & (8 >> lane): vf_latest[fd, lane] = seq; vf_ready[fd, lane] = cycle + FMAC_LATENCY
        if acc:
            seq += 1
            for lane in range(4):
                if acc & (8 >> lane): acc_latest[lane] = seq; acc_ready[lane] = cycle + ACC_LATENCY
        if vi:
            seq += 1; vi_latest[vi] = seq; vi_ready[vi] = cycle + VI_LATENCY
    return seq, vf_ready, vf_latest, vi_ready, vi_latest, acc_ready, acc_latest


def end_block(path_id, meta, label_prefix="", entry_name="04b0"):
    seq, vf_ready, vf_latest, vi_ready, vi_latest, acc_ready, acc_latest = meta
    out = [f'    {label_prefix}END_{path_id}: {{',
           '        // Strict: this body may only leave real flag-pipeline entries behind.',
           '        const auto live = [](const auto &slots) { for (const auto &s : slots) if (s.valid) return true; return false; };',
           '        if (m_fdiv.valid || m_xgkick.active || live(m_efu) || live(m_storePipeline) || live(m_vfWritePipeline) ||',
           '            live(m_viWritePipeline) || live(m_accWritePipeline))',
           f'            throw ps2x::iop::research::UnimplementedService("Unit0 {entry_name} straight: non-flag queue became live");']
    for (reg, lane), v in sorted(vf_ready.items()): out.append(f'        m_vfReady[{reg}][{lane}] = entryCycle + {v}u; m_vfLatestWrite[{reg}][{lane}] = entrySequence + {vf_latest[reg, lane]}u;')
    for reg, v in sorted(vi_ready.items()): out.append(f'        m_viReady[{reg}] = entryCycle + {v}u; m_viLatestWrite[{reg}] = entrySequence + {vi_latest[reg]}u;')
    for lane, v in sorted(acc_ready.items()): out.append(f'        m_accReady[{lane}] = entryCycle + {v}u; m_accLatestWrite[{lane}] = entrySequence + {acc_latest[lane]}u;')
    out += [f'        m_nextWriteSequence = entrySequence + {seq}u;',
            '        programEnded = true; commitAtPairEntry = false;',
            '        ps2x::research::vu0::hotblocks::endDelayIssued(program);',
            '        return true; // unchanged outer run() drains the remaining real flag queue',
            '    }']
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--codex-package', type=Path, required=True, help='vu0_hot_blocks_codex folder')
    parser.add_argument('--code', type=Path, required=True)
    parser.add_argument('--prepared-inc', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--entry', choices=('04b0', '0348'), default='04b0')
    o = parser.parse_args()
    assert not o.out.exists(), 'Never overwrite generated sources.'
    metadata, path = load(o.codex_package.resolve())
    code = o.code.read_bytes()
    assert hashlib.sha256(code).hexdigest().startswith('b5d3a44a'), 'unexpected VU0 code'
    entry = int(o.entry, 16)
    label_prefix = 'clip0348_' if o.entry == '0348' else ''
    spans = [(entry, entry + 0x148), (0x640, 0x6C0)]
    rows = {pc: metadata(pc, *struct.unpack_from('<II', code, pc)) for lo, hi in spans for pc in range(lo, hi, 8)}
    # Path ids: taken at the first, second, third conditional, or none (generator.path selection).
    traces = [path(rows, entry, sel) for sel in (0, 1, 2, None)]
    longest = traces[-1]['issues']
    order = [item['pc'] for item in longest]
    delay_checks, ends = {}, []
    conditionals = [pc for pc in order if rows[pc]['kind'] == 'conditional']
    assert len(conditionals) == 3
    for path_id, trace in enumerate(traces):
        pcs = [item['pc'] for item in trace['issues']]
        if path_id < 3:
            cond = conditionals[path_id]; target = rows[cond]['target']
            assert pcs[pcs.index(cond) + 2] == target, 'taken target must follow the delay pair'
            delay_checks.setdefault(cond + 8, []).append((target, path_id))
        ends.append(end_metadata(rows, trace['issues']))
    end_pc = order[-1]
    body = []
    for pc in order:
        body += pair_code(rows[pc], delay_checks, label_prefix)
        if pc == end_pc:
            body.append(f'    if (path == 0u) goto {label_prefix}END_0; if (path == 1u) goto {label_prefix}END_1; '
                        f'if (path == 2u) goto {label_prefix}END_2; goto {label_prefix}END_3;')
    # The fall-through path (no conditional taken) keeps path id 3.
    body.insert(0, '    path = 3u;')
    end_text = []
    for path_id, meta in enumerate(ends):
        end_text += end_block(path_id, meta, label_prefix, o.entry)
    template = (HERE / 'straight04b0_body.inc.in').read_text(encoding='utf-8')
    if o.entry == '0348':
        guard = 'if (program == 2u && ps2x::research::vu0::hotblocks::straight04b0())'
        assert template.count(guard) == 1
        template = template.replace(guard, 'if (program == 1u)').replace('04b0', o.entry)
    straight = template.replace('@STRAIGHT_04B0_PAIRS@', '\n'.join(body)).replace('@STRAIGHT_04B0_ENDS@', '\n'.join(end_text))
    prepared = o.prepared_inc.read_text(encoding='utf-8')
    anchor = '    ps2x::research::vu0::hotblocks::entered(program);\n'
    assert prepared.count(anchor) == 1, 'hot template anchor changed'
    o.out.parent.mkdir(parents=True, exist_ok=True)
    o.out.write_text(prepared.replace(anchor, anchor + straight + '\n'), encoding='utf-8')
    print({'pairs_longest': len(order), 'paths': [len(t['issues']) for t in traces],
           'complete_end': [t['complete_end'] for t in traces], 'out': str(o.out)})


if __name__ == '__main__':
    main()
