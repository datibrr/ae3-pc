"""Specialize the existing 200 Windows hot units for contiguous main RAM.

Only the user's generated copies are transformed. The original source tree and
its Ninja dependencies stay untouched. Changed input or output is an error.
"""
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
import re
import struct

PAL = "aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f"
INPUT = "7b493f23120bc7c7195fa91ed034d2bc52fddbb604897ae79c8d524b0637a628"
OUTPUT = "5b1236f15f64dce731099b7a9c219e0cd5650d20a11224ae799741b62707b25b"
SCALAR = "d6fcad80c9432eb639e114b4d764d5e1ad103a3c993600c09c12b1c0485cf09c"
ROUTES = "c46aea3ae57e174c740bff5b483579257c3362b4d3bededd2c34281d2576b80a"
HEADER = '#ifdef PS2_FUNCTION_LOG_TRACKER\n#include "ps2_log.h"\n#endif\n'
OPCODES = {
    "lb": (32, 1), "lbu": (36, 1), "lh": (33, 2), "lhu": (37, 2),
    "lw": (35, 4), "lwu": (39, 4), "ld": (55, 8), "lq": (30, 16),
    "sb": (40, 1), "sh": (41, 2), "sw": (43, 4), "sd": (63, 8), "sq": (31, 16),
    "lwc1": (49, 4), "swc1": (57, 4), "lqc2": (54, 16), "sqc2": (62, 16),
}
INSN = re.compile(r"(?m)^    // 0x([\da-fA-F]+): 0x([\da-fA-F]+)[ \t]+(\w+)[^\n]*\n"
                  r"    ctx->pc = (0x[\da-fA-F]+)u;\n    (.+)\n")
CONTROL = re.compile(r"\b(?:dispatchGuestBranch|eeCheckpointDue|label_[0-9a-fA-F]+|branch_pc|in_delay_slot)\b")


def check(ok):
    if not ok:
        raise ValueError("Unexpected input or output in the Windows RAM optimization")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def fingerprint(items):
    pins = {name: digest(data) for name, data in items.items()}
    return digest(json.dumps(pins, sort_keys=True, separators=(",", ":")).encode())


@dataclass(frozen=True)
class Access:
    pc: int
    read: bool
    base: int
    offset: int
    width: int
    address: str
    match: re.Match


def groups(source, pal):
    """Stop at labels, other instructions, different base registers or a new base value."""
    end = 0
    group = []
    for m in INSN.finditer(source):
        op = m[3]
        if op not in OPCODES:
            continue
        pc, word = int(m[1], 16), int(m[2], 16)
        tag, width = OPCODES[op]
        base, reg = (word >> 21) & 31, (word >> 16) & 31
        offset = ((word & 65535) ^ 32768) - 32768
        addr = f"ADD32(GPR_U32(ctx, {base}), {offset & 0xffffffff})"
        read = op.startswith("l")
        macro = "READ" if read else "WRITE"
        if f"{macro}{8 * width}({addr}" not in m[5]:
            continue
        check(tag == word >> 26 and pc == int(m[4], 16) and pc % 4 == 0)
        check(0 <= pc - 0x100000 <= 6474192 - 4)
        check(struct.unpack_from("<I", pal, pc - 0x100000 + 4096)[0] == word)
        if group and (end != m.start() or group[-1].base != base or group[-1].pc + 4 != pc):
            if len(group) >= 2:
                yield group
            group = []
        group.append(Access(pc, read, base, offset, width, addr, m))
        end = 0 if read and base == reg and not op.endswith(("c1", "c2")) else m.end()
    if len(group) >= 2:
        yield group


def direct(access, low):
    # Keep the generated assignment, sign extension, register-zero suppression and PC.
    statement = access.match[5]
    start = f"burstFirst + {access.offset - low}u"
    bits = 8 * access.width
    kind = "__m128i" if bits == 128 else f"uint{bits}_t"
    if access.read:
        before = f"READ{bits}({access.address})"
        check(statement.count(before) == 1)
        statement = statement.replace(before, f"burstRead<{kind}>(rdram + {start})")
    else:
        prefix = f"WRITE{bits}({access.address}, "
        check(statement.count(prefix) == 1)
        head, tail = statement.split(prefix)
        value, rest = tail.rsplit(");", 1)
        check(not head or (head.startswith("{ float f = ctx->f[") and value == "bits"))
        statement = f'{head}burstWrite<{kind}>(rdram, ctx, {start}, {value}, "WRITE{bits}");{rest}'
    check(not re.search(r"\b(?:WRITE|READ)\d+\(|\b(?:goto|return|throw|runtime)\b", statement))
    return f"        ctx->pc = {access.match[4]}u;\n        {statement}\n"


def render(group, original):
    low = min(a.offset for a in group)
    width = max(a.offset + a.width for a in group) - low
    check(original == "".join(a.match[0] for a in group))
    check(not re.search(r"\b(?:goto|if|return|switch|else|throw|runtime)\b|^\s*#", original, re.M))
    # One unsigned guard covers the entire range. Preserve the old order on both paths.
    address = f"ADD32(GPR_U32(ctx, {group[0].base}), {low & 0xffffffff}u)"
    body = "".join(direct(a, low) for a in group)
    return (f"    {{\n    const uint32_t burstFirst = {address};\n"
            f"    if (burstFirst <= PS2_RAM_SIZE - {width}u)\n    {{\n"
            + body + "    }\n    else\n    {\n" + original + "    }\n    }\n")


def transform(source, pal, helper, routes, counts):
    head, marker, body = source.partition(HEADER)
    check(marker and HEADER not in body and "burst" not in source)
    check(not re.search(r"(?m)^\s*#\s*(include|define|undef)\b", body))
    cursor = len(head + marker)
    line = source[:cursor].count("\n") + 1
    blocks = list(groups(source, pal))
    if blocks:
        counts.update(grouped=1, rows=len(blocks), accesses=sum(map(len, blocks)))
    result = [head, marker, helper, "\n", routes, f"\n#line {line}\n"]
    for group in blocks:
        first, last = group[0].match.start(), group[-1].match.end()
        check(cursor <= first)
        result.extend((source[cursor:first], render(group, source[first:last])))
        cursor = last
    result.append(source[cursor:])
    text = "".join(result)
    check(CONTROL.findall(text) == CONTROL.findall(source))
    return text.replace("\n", "\r\n").encode("utf-8")


def apply(pal, sources, scalar, other):
    check(digest(pal) == PAL and digest(scalar) == SCALAR and digest(other) == ROUTES)
    check(len(sources) == 200 and fingerprint(sources) == INPUT)
    helper, routes = scalar.decode("ascii"), other.decode("ascii")
    counts = Counter()
    output = {}
    for name, data in sources.items():
        check(re.fullmatch(r"[a-zA-Z0-9_]+\.cpp", name))
        src = data.decode("utf-8").replace("\r\n", "\n")
        if re.search(r"\b(?:READ|WRITE)(?:8|16|32|64|128)\(", src):
            output[name] = transform(src, pal, helper, routes, counts)
    check(counts == dict(grouped=133, rows=713, accesses=2415))
    check(len(output) == 189 and fingerprint(output) == OUTPUT)
    return output
