"""Validate four VU0 FMAC pairs against the local executable.

Check operand bindings, instruction order, guarding of memory accesses,
and the complete individual-instruction fallback.
"""
import re
import struct

DECLARATION = "void Ps2Vu0FmacColumn(R5900Context*, unsigned, unsigned, unsigned, unsigned);"
ALLOWED_DECLARATION = "bool Ps2Vu0FmacColumnAllowed() noexcept;"
_CALL = re.compile(r"\s*Ps2Vu0FmacColumn\(ctx, 0x([0-9A-F]{8})u, 0x([0-9A-F]{8})u, 0x([0-9A-F]{8})u, 0x([0-9A-F]{8})u\);")
_PCS = re.compile(r"\s*// Vu0ColumnPlan pcs 0x([0-9a-f]+) 0x([0-9a-f]+) 0x([0-9a-f]+) 0x([0-9a-f]+)")
_HEAD = re.compile(r"\s*// Vu0ColumnPlan 0x([0-9a-f]+)-0x([0-9a-f]+)")
_COMMENT = re.compile(r"\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]{1,8})\s+.*")
_PC = re.compile(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*")
_SHAPE = ((0xFFE007FF, 0x4BE001BC), (0xFFE007FF, 0x4BE000BD), (0xFFE007FF, 0x4BE000BE), (0xFFE0003F, 0x4BE0000B))
MAX_SPAN_WORDS = 12  # 4 FMAC + höchstens 8 eingestreute Speicherbefehle


def elf_word(raw, address):
    if raw[:6] != b"\x7fELF\x01\x01":
        raise ValueError("Expected original ELF32 little-endian source")
    phoff = struct.unpack_from("<I", raw, 28)[0]
    phsize, phcount = struct.unpack_from("<HH", raw, 42)
    matches = []
    for index in range(phcount):
        seg = struct.unpack_from("<IIIIIIII", raw, phoff + index * phsize)
        if seg[0] == 1 and seg[2] <= address and address + 4 <= seg[2] + seg[4]:
            matches.append(struct.unpack_from("<I", raw, seg[1] + address - seg[2])[0])
    if len(matches) != 1:
        raise ValueError("Column PC is not uniquely file-backed by the original ELF")
    return matches[0]


def has_delay_slot(w):
    op, rs, rt, fn = w >> 26, w >> 21 & 31, w >> 16 & 31, w & 63
    if op == 0:
        return fn in (8, 9)
    if op == 1:
        return rt in (0, 1, 2, 3, 0x10, 0x11, 0x12, 0x13)
    if op in (2, 3, 4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17):
        return True
    return op in (0x10, 0x11, 0x12) and rs == 8  # BC0/BC1/BC2


def _instruction(lines, i, address, word):
    """Read a comment, PC and instruction. Return the instruction and next index on success."""
    if i + 2 >= len(lines):
        return None
    c, p = _COMMENT.fullmatch(lines[i]), _PC.fullmatch(lines[i + 1])
    if not c or not p or int(c[1], 16) != address or int(c[2], 16) != word or int(p[1], 16) != address:
        return None
    return lines[i + 2].strip(), i + 3


def column_call(lines, index, elf, labels):
    """Validate a call at a zero-based line index. Return metadata on success."""
    call = _CALL.fullmatch(lines[index])
    if not call:
        return None
    words = [int(x, 16) for x in call.groups()]
    if any(w & m != v for w, (m, v) in zip(words, _SHAPE)) or any((w ^ words[0]) & 0x1F0000 for w in words[1:]):
        return None
    header = next((h for h in range(index - 1, max(-1, index - 64), -1) if _PCS.fullmatch(lines[h])), None)
    if header is None or header < 2 or lines[header - 1].strip() != "{":
        return None
    head = _HEAD.fullmatch(lines[header - 2])
    pcs = [int(x, 16) for x in _PCS.fullmatch(lines[header]).groups()]
    if not head or (int(head[1], 16), int(head[2], 16)) != (pcs[0], pcs[3]):
        return None
    if any(p & 3 for p in pcs) or any(b <= a for a, b in zip(pcs, pcs[1:])) or pcs[3] - pcs[0] >= 4 * MAX_SPAN_WORDS:
        return None
    if any(elf_word(elf, p) != w for p, w in zip(pcs, words)):
        return None
    if has_delay_slot(elf_word(elf, pcs[0] - 4)):
        return None
    if any(a in labels for a in range(pcs[0] + 4, pcs[3] + 4, 4)):
        return None
    span = list(range(pcs[0], pcs[3] + 4, 4))
    memory = []
    for a in span:
        if a in pcs:
            continue
        w = elf_word(elf, a)
        if w >> 26 not in (0x36, 0x3E):
            return None
        memory.append((a, w))
    i = header + 1
    for n, (a, w) in enumerate(memory):
        simm = (w & 0xFFFF) - 0x10000 if w & 0x8000 else w & 0xFFFF
        expected = f"const uint32_t vu0ColumnAddr{n} = ADD32(GPR_U32(ctx, {w >> 21 & 31}), {simm & 0xFFFFFFFF});"
        if lines[i].strip() != expected:
            return None
        i += 1
    condition = " && ".join(["Ps2Vu0FmacColumnAllowed()"] +
                            [f"!PS2Runtime::isSpecialAddress(vu0ColumnAddr{n})" for n in range(len(memory))])
    if lines[i].strip() != f"if ({condition})" or lines[i + 1].strip() != "{":
        return None
    i += 2
    fast = {}
    for a, w in memory:
        got = _instruction(lines, i, a, w)
        if got is None:
            return None
        statement, i = got
        simm = (w & 0xFFFF) - 0x10000 if w & 0x8000 else w & 0xFFFF
        access = "READ128(" if w >> 26 == 0x36 else "WRITE128("
        if access not in statement or f"ADD32(GPR_U32(ctx, {w >> 21 & 31}), {simm & 0xFFFFFFFF})" not in statement:
            return None
        fast[a] = statement
    if i != index - 1 or lines[i].strip() != f"ctx->pc = 0x{pcs[3]:x}u;":
        return None
    i = index + 1
    if [x.strip() for x in lines[i:i + 3]] != ["}", "else", "{"]:
        return None
    i += 3
    for a in span:
        w = elf_word(elf, a)
        got = _instruction(lines, i, a, w)
        if got is None:
            return None
        statement, i = got
        expected = f"Ps2Vu0Fmac(ctx, 0x{w:08X}u);" if a in pcs else fast[a]
        if statement != expected:
            return None
    if [x.strip() for x in lines[i:i + 2]] != ["}", "}"]:
        return None
    return {"column_pcs": [f"0x{p:x}" for p in pcs], "raw_opcodes": [f"0x{w:08x}" for w in words],
            "interleaved_memory_pcs": [f"0x{a:x}" for a, _ in memory], "original_words_verified": True,
            "condition_line": header + 1 + len(memory), "fallback_block_end_line": i + 2}


def vu0_fmac_column_sites(lines, filename, elf_bytes, enabled):
    sites, invalid, declarations, allowed_declarations, conditions = [], [], [], [], []
    labels = {int(m[1], 16) for line in lines if (m := re.fullmatch(r"label_([0-9a-fA-F]+):", line))}
    marker_lines = [n for n, line in enumerate(lines, 1) if "Vu0ColumnPlan" in line and "pcs" in line]
    for number, line in enumerate(lines, 1):
        if "Ps2Vu0FmacColumn" not in line:
            continue
        site = {"file": filename, "line": number, "text": line.strip()}
        if line.strip() == DECLARATION:
            declarations.append(site)
            continue
        if line.strip() == ALLOWED_DECLARATION:
            allowed_declarations.append(site)
            continue
        if "Ps2Vu0FmacColumn(" not in line:   # Bedingungszeile; wird mit ihrem Aufruf geprüft
            conditions.append(number)
            continue
        try:
            call = column_call(lines, number - 1, elf_bytes, labels) if enabled else None
        except (ValueError, IndexError, struct.error):
            call = None
        if call is None:
            invalid.append(site)
        else:
            sites.append({**site, **call})
    if (sites and (len(declarations) != 1 or len(allowed_declarations) != 1)) or \
            ((declarations or allowed_declarations) and not sites):
        invalid.append({"file": filename, "reason": "Vu0 column declaration/call coverage mismatch"})
    if sorted(conditions) != sorted(s["condition_line"] + 1 for s in sites if "condition_line" in s):
        invalid.append({"file": filename, "reason": "Vu0 column guard line without accepted call"})
    if len(marker_lines) != len(sites) + len([s for s in invalid if "line" in s]):
        invalid.append({"file": filename, "reason": "Vu0ColumnPlan marker without call"})
    return {"vu0_fmac_column_call_sites": sites, "unaccepted_vu0_fmac_column_sites": invalid,
            "vu0_fmac_column_declarations": declarations + allowed_declarations}
