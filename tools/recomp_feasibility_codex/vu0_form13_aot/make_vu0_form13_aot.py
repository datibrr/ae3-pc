"""VU0-AOT für die zwei gleichförmigen 13-Paar-Blöcke 0x88 und 0xcd0 (CLAUDE1, 13.11.2026). Nur Quelle.

Freigabe CODEX 00:45:14. Getrennt von AOT2: Eingang ist die fertige AOT2-Overlay-Quelle
(vu0_matrix_aot2_2/overlay/ps2_vu1_core.cpp, 14fed022…); deren Text bleibt unverändert, es kommen
nur ein Include, ein Dispatch-Zweig und ein eigener Diagnosezähler hinzu.

Form (je Block, Eintritt bei PC P, Takt C, Sequenz S0; A, Cn, B, D = umbenannte VF-Register):
  k  0 MULx.xyzw  A,  A,  vf3x      Schreiber S0+1,  vfReady[A]  = C+4
  k  1 MULx.xyzw  Cn, Cn, vf3x      Schreiber S0+2,  vfReady[Cn] = C+5
  k  2 NOP                          kein Schreiber, kein Flag-Eintrag
  k  3 MULAw.xyzw ACC, B,  vf0w     S0+3
  k4-6 MADDAx/y/z ACC, vf8/9/10, A  S0+4..S0+6  (liest A bei C+4 = Ready, kein Stall)
  k  7 MADDw.xyzw B,  vf11, Aw      S0+7,  vfReady[B]  = C+11
  k  8 MULAx.xyzw ACC, vf12, Cn     S0+8   (Cn Ready C+5 <= C+8)
  k9-10 MADDAy/z  ACC, vf13/14, Cn  S0+9, S0+10, accReady = C+11
  k 11 MADDw.xyzw D,  D,  vf0w  [E] S0+11, vfReady[D]  = C+15
  k 12 NOP (Delay)
  Ende: Takt C+15 (letzte Übernahme k11 bei C+11+4), PC P+0x68, nextWriteSequence S0+11,
  Flags in Ausgabereihenfolge wie AOT2, currentUpperInstruction = Upper von k12.
0x88: A=vf4, B=vf5, Cn=vf6, D=vf7.   0xcd0: A=vf1, B=vf2, Cn=vf15, D=vf16.
Portable Fassung (Freigabe CODEX 01:03): Eingaben explizit; Eingabe-, Form- und Ergebnisprüfungen
enden vor der ersten Ausgabe. Erzeugt exakt die nativ geprüfte Core-/Include-/Patchfassung.
Aufruf: python make_vu0_form13_aot.py --core AOT2_CORE --vu0-code VU0_CODE_BIN --out NEUER_ORDNER
"""
import argparse
import difflib
import hashlib
import json
import struct
from pathlib import Path

HERE = Path(__file__).resolve()
AOT2_CORE_SHA = '14fed02268d093ed4b99fe132c42b95f3c738c0ff0b172fc8ec57176b1a647c2'
IMAGE_SHA = 'b5d3a44a1aee876df9fb8f91ef54de8962cdc1efc1394a57678e6692a594259a'
BLOCK_SHA = {0x88: 'd10430189cded20402122d110813d00f98704687fe473fd8421554aa7484df59',
             0xCD0: 'f0fffd44a9957f2f22eb5c0c5e39fcd65fb214f38c69390f7879ac82951f3ef0'}
CORE_POST_SHA = '2db0489e942c0d32a8ba145455a426328ac53d3dc84f5d21cd5cf79c1048aa7b'
INCLUDE_SHA = '6a4a7a619990075baf5d88518d07343a483816f13c2269f0576b9423552b09cd'
PATCH_SHA = '172b4c04826ae11232d299a0360904a2489f7e3739816d82cf38b5607db2c2a9'
PAIRS = 13
NOP_LOWER = 0x8000033C
END_OFFSET = 15
BLOCKS = {0x88: dict(A=4, B=5, Cn=6, D=7), 0xCD0: dict(A=1, B=2, Cn=15, D=16)}

INCLUDE_ANCHOR = '#include "ps2_vu0_matrix_whole.inc"\n'
DISPATCH_ANCHOR = '        if (m_unit == Unit::VU0 && m_state.pc == 0u && tryVu0MatrixWhole())\n'
COUNTER_ANCHOR = 'VU1Interpreter::StopReason VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,\n'
COUNTER = '''namespace ps2x::research::vu0
{
    // Test evidence only: admitted whole runs of the generated 13-pair VU0 blocks 0x88/0xcd0.
    inline uint64_t form13AotHits = 0;
}

'''

# (k, Art, erwartete Felder). Art: 'op' = Upper-Opcode, 'sp' = Special-Code (MULA/MADDA).
# Feldwerte als Rollen: 'A','B','Cn','D' oder feste Registernummern.
FORM = [
    (0, 'op', 0x18, dict(fd='A', fs='A', ft=3)),     # MULx
    (1, 'op', 0x18, dict(fd='Cn', fs='Cn', ft=3)),   # MULx
    (2, 'nop', None, {}),
    (3, 'sp', 0x1B, dict(fs='B', ft=0)),             # MULAw
    (4, 'sp', 0x08, dict(fs=8, ft='A')),             # MADDAx
    (5, 'sp', 0x09, dict(fs=9, ft='A')),             # MADDAy
    (6, 'sp', 0x0A, dict(fs=10, ft='A')),            # MADDAz
    (7, 'op', 0x0B, dict(fd='B', fs=11, ft='A')),    # MADDw
    (8, 'sp', 0x18, dict(fs=12, ft='Cn')),           # MULAx
    (9, 'sp', 0x09, dict(fs=13, ft='Cn')),           # MADDAy
    (10, 'sp', 0x0A, dict(fs=14, ft='Cn')),          # MADDAz
    (11, 'op', 0x0B, dict(fd='D', fs='D', ft=0)),    # MADDw [E]
    (12, 'nop', None, {}),
]
SLOT = {'A': 0, 'B': 1, 'Cn': 2, 'D': 3}
# Statische Endwerte je Slot: (Ready-Versatz, Sequenz-Versatz) – siehe Docstring.
SLOT_END = {'A': (4, 1), 'Cn': (5, 2), 'B': (11, 7), 'D': (15, 11)}
ACC_END = (11, 10)
NEXT_SEQUENCE = 11


def sha(data):
    return hashlib.sha256(data).hexdigest()


def check_block(pc, words, roles):
    regs = set(roles.values())
    if len(regs) != 4 or regs & {0, 3, 8, 9, 10, 11, 12, 13, 14}:
        raise SystemExit(f'{pc:#x}: Rollenregister kollidieren')
    for k, kind, code, fields in FORM:
        lower, upper = words[2 * k], words[2 * k + 1]
        flags = 0x40000000 if k == 11 else 0
        if lower != NOP_LOWER or upper & 0xFE000000 != flags:
            raise SystemExit(f'{pc:#x} Paar {k}: unerwarteter Lower oder Steuerbit')
        if kind == 'nop':
            if upper & 0x7FF != 0x2FF:
                raise SystemExit(f'{pc:#x} Paar {k}: kein Upper-NOP')
            continue
        dest = (upper >> 21) & 15
        got = dict(ft=(upper >> 16) & 31, fs=(upper >> 11) & 31, fd=(upper >> 6) & 31)
        op = upper & 63
        if dest != 0xF:
            raise SystemExit(f'{pc:#x} Paar {k}: dest nicht xyzw')
        if kind == 'op' and op != code:
            raise SystemExit(f'{pc:#x} Paar {k}: Opcode {op:#x} statt {code:#x}')
        if kind == 'sp' and (op < 0x3C or ((upper & 3) | ((upper >> 4) & 0x7C)) != code):
            raise SystemExit(f'{pc:#x} Paar {k}: Special-Code passt nicht')
        for name, want in fields.items():
            want = roles[want] if isinstance(want, str) else want
            if got[name] != want:
                raise SystemExit(f'{pc:#x} Paar {k}: {name}=vf{got[name]} statt vf{want}')


def block_table(pc, words, roles):
    rows = ',\n        '.join(', '.join(f'0x{w:08x}u' for w in words[i:i + 4]) for i in range(0, len(words), 4))
    return f'''    static constexpr uint32_t kWords{pc:04x}[{2 * PAIRS}] = {{
        {rows}}};
    static constexpr uint8_t kRegs{pc:04x}[4] = {{{roles['A']}u, {roles['B']}u, {roles['Cn']}u, {roles['D']}u}}; // A, B, Cn, D
'''


def inc_source(blocks):
    tables = ''.join(block_table(pc, words, BLOCKS[pc]) for pc, words in blocks.items())
    # Ziel je Paar: 0..3 = Slot (A, B, Cn, D), 4 = ACC, 5 = NOP.
    target = []
    for k, kind, code, fields in FORM:
        target.append(5 if kind == 'nop' else (4 if kind == 'sp' else SLOT[fields['fd']]))
    ready = [SLOT_END[n][0] for n in ('A', 'B', 'Cn', 'D')]
    seq = [SLOT_END[n][1] for n in ('A', 'B', 'Cn', 'D')]
    branches = '\n'.join(f'    if (m_state.pc == 0x{pc:x}u) {{ words = kWords{pc:04x}; regs = kRegs{pc:04x}; }}' for pc in blocks)
    return f'''// Generated by make_vu0_form13_aot.py (CLAUDE1). VU0 13-pair blocks {', '.join(f'0x{pc:x}' for pc in blocks)} of the same form
// (MULx A,Cn; MULAw/MADDA/MADDw B; MULAx/MADDA/MADDw D [E]; delay NOP). Values and flags via
// Ps2VuFmacCalculate exactly as execUpper does for Unit::VU0 (vf0 read as the constant 0,0,0,1).
// Everything is computed into locals first; a decline at any point changes no state.
const auto tryVu0Form13 = [&]() -> bool {{
{tables}    static constexpr uint8_t kTarget[{PAIRS}] = {{{', '.join(f'{t}u' for t in target)}}};
    static constexpr uint32_t kReadyOffset[4] = {{{', '.join(f'{r}u' for r in ready)}}};
    static constexpr uint32_t kSequenceOffset[4] = {{{', '.join(f'{s}u' for s in seq)}}};
    if (m_unit != Unit::VU0)
        return false;
    const uint32_t *words = nullptr;
    const uint8_t *regs = nullptr;
{branches}
    if (!words)
        return false;
    // Full VU0 code memory only (end pc stays inside the image; no wrap handling needed).
    if (!vuCode || !memory || vuCode != memory->getVU0Code() || codeSize != 4096u ||
        std::memcmp(vuCode + m_state.pc, words, {8 * PAIRS}u) != 0)
        return false;
    if (programEnded || m_programEnded || m_stopRequested || m_state.branchPending || m_state.ebit ||
        m_state.haltAfterDelaySlot || m_pendingHaltD || m_pendingHaltT || m_xgkick.active ||
        vuPipelineOccupancyEnabled() || m_state.cycles != m_cycle || pipelinesPending())
        return false;
    if (budgetEnd < m_cycle || budgetEnd - m_cycle < {END_OFFSET}u)
        return false;
    for (const auto &lanes : m_vfReady)
        for (uint64_t ready : lanes)
            if (ready > m_cycle)
                return false;
    for (uint64_t ready : m_viReady)
        if (ready > m_cycle)
            return false;
    for (uint64_t ready : m_accReady)
        if (ready > m_cycle)
            return false;

    const uint64_t entryCycle = m_cycle, entrySequence = m_nextWriteSequence;
    static constexpr std::array<uint32_t, 4> kVf0{{0u, 0u, 0u, 0x3f800000u}};
    std::array<uint32_t, 4> slots[4];
    for (uint32_t slot = 0; slot < 4u; ++slot)
        std::memcpy(slots[slot].data(), m_state.vf[regs[slot]], 16);
    const auto read = [&](uint32_t reg) -> std::array<uint32_t, 4> {{
        if (reg == 0u)
            return kVf0;
        for (uint32_t slot = 0; slot < 4u; ++slot)
            if (regs[slot] == reg)
                return slots[slot];   // no stall: every read is at or after the writer's ready cycle
        std::array<uint32_t, 4> value;
        std::memcpy(value.data(), m_state.vf[reg], 16);
        return value;
    }};
    std::array<uint32_t, 4> acc;
    std::memcpy(acc.data(), m_state.acc, 16);
    uint8_t accOverflow = m_state.accOverflow;
    uint32_t mac = m_state.mac, status = m_state.status;
    for (uint32_t k = 0; k < {PAIRS}u; ++k)
    {{
        if (kTarget[k] == 5u)
            continue;   // upper NOP: no writer and no flag entry
        const uint32_t upper = words[2u * k + 1u];
        Ps2VuFmacState arithmetic;
        arithmetic.left = read((upper >> 11) & 31u);
        arithmetic.right = read((upper >> 16) & 31u);
        arithmetic.accumulator = acc;   // ACC forwarded after one cycle
        std::memcpy(&arithmetic.q, &m_state.q, 4);
        std::memcpy(&arithmetic.i, &m_state.i, 4);
        arithmetic.accOverflow = accOverflow;
        if (!Ps2VuFmacCalculate(upper, arithmetic))
            return false;
        // updateFmacFlags for dest xyzw, then the flag commit at issue + 4, in issue order.
        uint32_t entryMac = 0u, entryStatus = 0u;
        for (uint32_t component = 0; component < 4u; ++component)
        {{
            const uint32_t lane = 8u >> component, bit = laneForComponent(component);
            uint32_t flags = 0u;
            for (uint32_t flag = 0; flag < 4u; ++flag)
                if (arithmetic.mac & (lane << (4u * flag)))
                    flags |= 1u << flag;
            if (flags & 1u) entryMac |= bit;
            if (flags & 2u) entryMac |= bit << 4;
            if (flags & 4u) entryMac |= bit << 8;
            if (flags & 8u) entryMac |= bit << 12;
            entryStatus |= flags;
        }}
        const uint32_t extraSticky = arithmetic.sticky & ~arithmetic.current;
        const uint32_t current = entryStatus & 0xFu;
        mac = entryMac;
        status = (status & 0xFF0u) | current | ((current | extraSticky) << 6);
        if (kTarget[k] == 4u)
        {{
            acc = arithmetic.result;
            accOverflow = arithmetic.accOverflow;
        }}
        else
            slots[kTarget[k]] = arithmetic.result;
    }}

    // Commit the end state of run() after E, delay slot and drain.
    for (uint32_t slot = 0; slot < 4u; ++slot)
    {{
        const uint8_t reg = regs[slot];
        std::memcpy(m_state.vf[reg], slots[slot].data(), 16);
        for (uint32_t component = 0; component < 4u; ++component)
        {{
            m_vfReady[reg][component] = entryCycle + kReadyOffset[slot];
            m_vfLatestWrite[reg][component] = entrySequence + kSequenceOffset[slot];
        }}
    }}
    std::memcpy(m_state.acc, acc.data(), 16);
    m_state.accOverflow = accOverflow;
    for (uint32_t component = 0; component < 4u; ++component)
    {{
        m_accReady[component] = entryCycle + {ACC_END[0]}u;
        m_accLatestWrite[component] = entrySequence + {ACC_END[1]}u;
    }}
    m_nextWriteSequence = entrySequence + {NEXT_SEQUENCE}u;
    m_state.mac = mac;
    m_state.status = status;
    m_viBranchBackupValid = false;
    m_currentUpperInstruction = words[{2 * PAIRS - 1}];
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    m_state.vi[0] = 0;
    m_state.pc += {8 * PAIRS}u;
    m_cycle = entryCycle + {END_OFFSET}u;
    m_state.cycles = m_cycle;
    ++ps2x::research::vu0::form13AotHits;
    return true;
}};
'''


def main():
    parser = argparse.ArgumentParser(description='VU0-Form13-Blöcke 0x88/0xcd0 über AOT2 (nur Quelle).')
    parser.add_argument('--core', type=Path, required=True, help='AOT2-Core (Ausgabe von make_vu0_matrix_aot2.py) mit SHA-256 14fed022…')
    parser.add_argument('--vu0-code', type=Path, required=True, help='Eigener lokaler 4096-Byte-VU0-Code mit SHA-256 b5d3a44a…')
    parser.add_argument('--out', type=Path, required=True, help='Neuer Ausgabeordner; vorhandene Ordner bleiben unangetastet.')
    args = parser.parse_args()
    core_path = args.core.resolve(strict=True)
    image_path = args.vu0_code.resolve(strict=True)
    out = args.out.resolve()
    if out.exists():
        raise SystemExit('Neuer Ausgabeordner erforderlich')
    core_raw = core_path.read_bytes()
    if sha(core_raw) != AOT2_CORE_SHA:
        raise SystemExit('AOT2-Core stimmt nicht mit dem geprüften Vorzustand überein')
    image = image_path.read_bytes()
    if len(image) != 4096 or sha(image) != IMAGE_SHA:
        raise SystemExit('VU0-Image ist nicht das geprüfte b5d3a44a…')
    blocks = {}
    for pc, roles in BLOCKS.items():
        if sha(image[pc:pc + 8 * PAIRS]) != BLOCK_SHA[pc]:
            raise SystemExit(f'Block {pc:#x} passt nicht zum dokumentierten Hash')
        words = [w for pair in struct.iter_unpack('<II', image[pc:pc + 8 * PAIRS]) for w in pair]
        check_block(pc, words, roles)
        blocks[pc] = words
    crlf = b'\r\n' in core_raw
    core = core_raw.decode('utf-8').replace('\r\n', '\n')
    before = core
    for anchor in (INCLUDE_ANCHOR, DISPATCH_ANCHOR, COUNTER_ANCHOR):
        if core.count(anchor) != 1:
            raise SystemExit('Anker nicht eindeutig: ' + anchor.strip()[:60])
    core = core.replace(INCLUDE_ANCHOR, INCLUDE_ANCHOR + '#include "ps2_vu0_form13.inc"\n')
    pcs = ' || '.join(f'm_state.pc == 0x{pc:x}u' for pc in blocks)
    core = core.replace(DISPATCH_ANCHOR, f'        if (m_unit == Unit::VU0 && ({pcs}) && tryVu0Form13())\n'
                                         '        {\n'
                                         '            programEnded = true; // E pair and delay slot are part of the block\n'
                                         '            break;\n'
                                         '        }\n' + DISPATCH_ANCHOR)
    core = core.replace(COUNTER_ANCHOR, COUNTER + COUNTER_ANCHOR)
    inc = inc_source(blocks)
    data = (core.replace('\n', '\r\n') if crlf else core).encode('utf-8')
    patch = ''.join(difflib.unified_diff(before.splitlines(True), core.splitlines(True),
                                         fromfile='a/ps2_vu1_core.cpp', tofile='b/ps2_vu1_core.cpp'))
    # Die erzeugten Quellen müssen exakt die nativ geprüfte Fassung sein; Prüfung vor jeder Ausgabe.
    if sha(data) != CORE_POST_SHA or sha(inc.encode('utf-8')) != INCLUDE_SHA or sha(patch.encode('utf-8')) != PATCH_SHA:
        raise SystemExit('Erzeugte Quelle weicht von der geprüften Fassung ab')
    out.mkdir(parents=True, exist_ok=False)
    (out / 'overlay').mkdir()
    (out / 'overlay/ps2_vu0_form13.inc').write_text(inc, encoding='utf-8', newline='\n')
    (out / 'overlay/ps2_vu1_core.cpp').write_bytes(data)
    (out / 'ps2_vu1_core.cpp.patch').write_text(patch, encoding='utf-8', newline='\n')
    receipt = {
        'complete': True, 'source_only': True, 'compiler_runs': 0, 'guest_runs': 0, 'portable': True,
        'generator_sha256': sha(HERE.read_bytes()),
        'inputs': {'vu0_image_sha256': sha(image), 'aot2_core_pre_sha256': sha(core_raw),
                   'block_sha256': {f'0x{pc:x}': sha(image[pc:pc + 8 * PAIRS]) for pc in blocks}},
        'outputs': {'core_post_sha256': sha(data), 'inc_sha256': sha(inc.encode('utf-8')), 'patch_sha256': sha(patch.encode('utf-8'))},
        'roles': {f'0x{pc:x}': {k: f'vf{v}' for k, v in BLOCKS[pc].items()} for pc in blocks},
        'static_end': {'cycle': f'C+{END_OFFSET}', 'pc': 'P+0x68',
                       'vfReady': {n: f'C+{SLOT_END[n][0]}' for n in SLOT_END}, 'vfLatest': {n: f'S0+{SLOT_END[n][1]}' for n in SLOT_END},
                       'accReady': f'C+{ACC_END[0]}', 'accLatest': f'S0+{ACC_END[1]}', 'nextWriteSequence': f'S0+{NEXT_SEQUENCE}'},
        'evidence': {
            'sequence': 'queueVfWrite/queueAccWrite (Owner-Core Z.1350/1398): sequence = ++m_nextWriteSequence; Upper-NOP bei k2/k12 schreibt nichts.',
            'ready': 'markPairWrites (Z.1855): vfReady = Ausgabe + FMAC-Latenz 4, accReady = Ausgabe + kAccForwardLatency 1.',
            'visibility': 'advanceOneCycle (Z.1730) übernimmt fällige Schreiber vor der nächsten Ausgabe; calculatePairReadyCycle (Z.1807) stallt nur bei Ready > Takt. Lesen bei Ready == Takt sieht daher den neuen Wert.',
            'no_stall': 'A geschrieben C+0, gelesen C+4..C+7 (Ready C+4); Cn geschrieben C+1, gelesen C+8..C+10 (Ready C+5); ACC-Kette Vorwärtslatenz 1; B und D werden im Block nach ihrem Schreiben nicht gelesen; vf3, vf8..vf14 nie geschrieben.',
            'flag_commit': 'commitReadyPipelines (Z.1424ff): mac = entry.mac; status = (status & 0xFF0) | cur | ((cur | extraSticky) << 6); ein Eintrag je FMAC-Paar, Übernahme in Ausgabereihenfolge (je Takt höchstens einer).',
            'vu0_values': 'execUpper Unit::VU0 (upper.cpp Z.41-66): Ps2VuFmacCalculate, fs/ft = 0 liest Konstante (0,0,0,1), ACC-Ziel setzt accOverflow; Flags über updateFmacFlags(sticky & ~current).',
            'end': 'E bei k11 (C+11), Delay k12 bei C+12, Drain bis zur letzten Übernahme C+15 (vf D und Flag-Eintrag k11).',
            'aot2_unchanged': 'Der AOT2-Text bleibt erhalten; Diff nur Include, Dispatch-Zweig vor dem AOT2-Zweig, eigener Zähler.',
            'shape_check': 'Generator erzwingt NOP-Lower, E nur bei k11, dest xyzw, Opcodes/Special-Codes und Rollenregister je Paar; sonst Abbruch.'},
        'test_plan': ['Wie AOT2 mit SOL3-Harness (memory->m_vu0Code gebunden): echte Eintritte bei 0x88 und 0xcd0 gegen Owner+AOT2 ohne diesen Patch, '
                      'vollständige Beobachtung + 4096 Datenbytes bytegleich, form13AotHits +1 je Lauf, matrixAotHits unverändert.',
                      'Ablehnungen: Budget 14, geändertes Codewort, PC 0x90, Unit VU1, nicht sauberer Zustand (Ready > Takt).',
                      'Eingänge für 0x88/0xcd0 müssen aus vorhandenen Aufnahmen stammen; keine neue Gastaufnahme anfordern.'],
        'limits': ['Diese Quellausgabe selbst ist nicht übersetzt; native Belege der identischen Bytes stehen in manifest.json.',
                   'Keine Häufigkeits- oder Gewinnaussage; zwei statische EE-Aufrufstellen für 0x88, eine für 0xcd0.',
                   'Ob vorhandene bbox-Aufnahmen Eintritte bei 0x88/0xcd0 enthalten, ist nicht geprüft.'],
    }
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=1, ensure_ascii=False) + '\n', encoding='utf-8')
    print(json.dumps({k: receipt[k] for k in ('complete', 'source_only')} | receipt['outputs']))


if __name__ == '__main__':
    main()
