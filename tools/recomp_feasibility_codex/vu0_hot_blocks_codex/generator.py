"""Finite metadata/CFG derivation from supplied local code; no stored program rows."""
from ir.schedule_cfg import accesses

def usage():
    return dict(vfRead=[], viRead=0, accRead=0, vfWrite=dict(reg=0, lanes=0), accWrite=0,
                viWrite=0, latency=4, viLatency=0, vfLatency=0, pipeline=1,
                delaysNextBranchRead=False, reserved=False, waitQ=False, waitP=False)


def metadata(pc, lower, upper):
    # Same named usage fields as d833 decodeUpperUsage/decodeLowerUsage.
    # This finite preparer refuses every class absent from these exact bodies.
    assert not upper & 0xb8000000
    u, l = usage(), usage()
    op, mask, fs, ft, fd = upper & 63, (upper >> 21) & 15, (upper >> 11) & 31, (upper >> 16) & 31, (upper >> 6) & 31
    add = lambda target, reg, lanes: target['vfRead'].append(dict(reg=reg, lanes=lanes)) if lanes else None
    if op <= 0x2f:
        assert op in set(range(16)) | set(range(0x18, 0x1c)) | {0x1c, 0x1e, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2c, 0x2d}
        add(u, fs, mask); u['vfWrite'] = dict(reg=fd, lanes=mask)
        if op <= 0x1b: add(u, ft, 8 >> (op & 3))
        elif op >= 0x28: add(u, ft, mask)
        if op in set(range(8, 16)) | {0x21, 0x23, 0x25, 0x27, 0x29, 0x2d}: u['accRead'] = mask
    else:
        assert op >= 0x3c
        special = (upper & 3) | ((upper >> 4) & 0x7c)
        if special == 0x1f:
            add(u, fs, 14); add(u, ft, 1)
        elif special == 0x2f:
            assert (upper & 0x01ffffff) == 0x2ff
        else:
            assert special in set(range(16)) | set(range(0x18, 0x1c))
            add(u, fs, mask); add(u, ft, 8 >> (special & 3)); u['accWrite'] = mask
            if special in range(8, 16): u['accRead'] = mask
    l['pipeline'], l['latency'] = 0, 0
    kind, target, backup = 'nop', None, False
    if lower != 0x8000033c:
        hi, ls, lt, ld = lower >> 25, (lower >> 11) & 15, (lower >> 16) & 15, (lower >> 6) & 15
        l['latency'] = 1
        if hi == 8:
            kind = 'iaddiu'; l['viRead'] = (1 << ls) if ls else 0; l['viWrite'] = 1 << lt; backup = True
        elif hi == 0x1c:
            kind = 'fcget'; l['viWrite'] = 1 << lt
        elif hi in (0x24, 0x25):
            kind = 'jr' if hi == 0x24 else 'jalr'; l['viRead'] = 1 << ls
            if hi == 0x25: l['viWrite'] = 1 << lt
            else: l['latency'] = 0
        elif hi in (0x28, 0x29):
            kind = 'conditional'; l['viRead'] = ((1 << ls) if ls else 0) | ((1 << lt) if lt else 0)
            l['latency'] = 0
            immediate = lower & 2047; immediate = immediate - 2048 if immediate & 1024 else immediate
            target = (pc + 8 + immediate * 8) & 4095
        else:
            assert hi == 0x40
            if lower & 63 in (0x34, 0x35):
                kind = 'integer'; l['viRead'] = ((1 << ls) if ls else 0) | ((1 << lt) if lt else 0); l['viWrite'] = 1 << ld; backup = True
            else:
                special = (lower & 3) | ((lower >> 4) & 0x7c)
                assert special in (0x3a, 0x3b)
                if special == 0x3a:
                    kind = 'rsqrt'; l['pipeline'] = 3; l['latency'] = 13
                    add(l, (lower >> 11) & 31, 8 >> ((lower >> 21) & 3)); add(l, (lower >> 16) & 31, 8 >> ((lower >> 23) & 3))
                else: kind = 'waitq'; l['pipeline'] = 3; l['waitQ'] = True; l['latency'] = 0
        if l['pipeline'] == 0: l['pipeline'] = 6 if kind in ('jr', 'jalr', 'conditional') else 5
    l['delaysNextBranchRead'] = backup
    assert not l['vfWrite']['reg']
    assert not any(a['reg'] == u['vfWrite']['reg'] and a['lanes'] & u['vfWrite']['lanes'] for a in l['vfRead'] if a['reg'])
    return dict(pc=pc, lower=lower, upper=upper, upperUsage=u, lowerUsage=l, kind=kind, target=target)


def path(rows, start, selected):
    # Enumerate only the four forward exits of each fixed clip body, plus fixed call/return.
    known, q_ready, retire, cycle, pc, pending, ended, condition, issues = {}, 0, [], 0, start, None, False, 0, []
    caller_return = 0x368 if start == 0x348 else 0x4d0
    while len(issues) < 64:
        row = rows[pc]; u, l = row['upperUsage'], row['lowerUsage']
        ready = max([cycle] + [known.get(tuple(key), 0) for key in accesses(u) + accesses(l)])
        if row['kind'] in ('rsqrt', 'waitq'): ready = max(ready, q_ready)
        issues.append(dict(pc=pc, issue=ready, stall=ready-cycle))
        if u['vfWrite']['reg']:
            for lane in range(4):
                if u['vfWrite']['lanes'] & (8 >> lane): known['vf', u['vfWrite']['reg'], lane] = ready + 4
            retire.append(ready + 4)
        for lane in range(4):
            if u['accWrite'] & (8 >> lane): known['acc', lane] = ready + 1
        if u['accWrite']: retire.append(ready + 1)
        for reg in range(1, 16):
            if l['viWrite'] & (1 << reg): known['vi', reg] = ready + 1; retire.append(ready + 1)
        if (row['upper'] & 0x01ffffff) != 0x2ff: retire.append(ready + 4)
        if row['kind'] == 'rsqrt': q_ready = ready + 13; retire.append(q_ready)
        next_pc, new_pending = pc + 8, None
        if row['kind'] == 'jalr':
            setup = rows[pc - 16]
            assert pc in (0x358, 0x4c0) and setup['kind'] == 'iaddiu' and setup['lowerUsage']['viWrite'] == 1 << 14 and setup['lowerUsage']['viRead'] == 0 and ((setup['lower'] & 2047) * 8) == 0x640
            new_pending = 0x640
        elif row['kind'] == 'jr':
            assert pc == 0x6b0
            new_pending = caller_return
        elif row['kind'] == 'conditional':
            if condition == selected: new_pending = row['target']
            condition += 1
        if pending is not None: next_pc = pending
        pending = new_pending
        cycle = ready + 1
        if ended: break
        ended = bool(row['upper'] & 0x40000000)
        pc = next_pc
    else: raise AssertionError('Finite known body did not terminate')
    return dict(start=start, first_taken_conditional=selected, issues=issues, pairs=len(issues), issue_end=cycle, complete_end=max([cycle] + retire))
