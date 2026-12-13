"""Prepare a private 00f0 body with fixed issue times and the original arithmetic."""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys


HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
HOT = TOOLS / "vu0_hot_blocks_codex"
STRAIGHT = TOOLS / "vu0_hot04b0_straight_claude1"
sys.path[:0] = [str(HOT), str(STRAIGHT)]
from generator import metadata, path
from straight_generator import end_block, end_metadata, pair_code


START = 0xF0
END = 0x1E0
CODE_SHA256 = "b5d3a44a1aee876df9fb8f91ef54de8962cdc1efc1394a57678e6692a594259a"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def build_body(data, original_core):
    assert len(data) == 4096 and sha(data) == CODE_SHA256
    rows = {pc: metadata(pc, *struct.unpack_from("<II", data, pc)) for pc in range(START, END, 8)}
    schedule = path(rows, START, None)
    issues = schedule["issues"]
    issue_times = [entry["issue"] for entry in issues]
    assert [entry["pc"] for entry in issues] == list(rows)
    assert schedule["issue_end"] == 66 and schedule["complete_end"] == 68
    assert [entry["stall"] for entry in issues if entry["stall"]] == [9, 12, 3, 12]
    assert [row["kind"] for row in rows.values() if row["kind"] != "nop"] == ["rsqrt", "waitq"] * 3
    assert [pc for pc, row in rows.items() if row["upper"] & 0x40000000] == [END - 16]

    pairs = []
    q_ready = 0
    for entry in issues:
        pc, cycle = entry["pc"], entry["issue"]
        row = rows[pc]
        assert not any(row["lowerUsage"][key] for key in ("viRead", "viWrite", "accRead", "accWrite"))
        assert row["lowerUsage"]["vfWrite"]["reg"] == 0
        if row["upper"] & 63 == 0x1C or row["kind"] in ("rsqrt", "waitq"):
            assert cycle >= q_ready
        if row["kind"] == "rsqrt":
            q_ready = cycle + 13
        if entry["stall"]:
            pairs.append(f"    advanceTo(entryCycle + {cycle}u);")
        code = pair_code(row, {})
        # There is one entry and no branch. The old per-pair helpers retain
        # ACC overflow masking, VF0, E, flag and scalar semantics.
        assert code[0] == f"    L_{pc:04x}: {{"
        pairs.extend(["    {", *code[1:]])
    assert q_ready < schedule["issue_end"]

    # Ready cycles change when issue stalls. Per-write sequence counts do not.
    unstalled = [dict(entry, issue=ordinal, stall=0) for ordinal, entry in enumerate(issues)]
    end = end_metadata(rows, unstalled)
    for ready, latency in ((end[1], 4), (end[3], 1), (end[5], 1)):
        for target, cycle in ready.items():
            ready[target] = issue_times[cycle - latency] + latency
    ending = end_block(0, end)
    assert ending[0] == "    END_0: {"
    ending = ["    {", *(line.replace("04b0 straight", "00f0 scheduled") for line in ending[1:])]

    template = (STRAIGHT / "straight04b0_body.inc.in").read_text(encoding="utf-8")
    helpers = template[template.index("    const uint64_t entryCycle"):template.index("@STRAIGHT_04B0_PAIRS@")]
    helpers = helpers.replace("    unsigned path = 0u;\n", "")
    helpers = helpers.replace("// Exactly the flag part of commitReadyPipelines(): ascending slots, same field rules.\n"
                              "    // All other queues are empty at admission and stay empty inside this body.",
                              "// Only the flag and FDIV queues can become live in this exact body.")
    fdiv_start = original_core.index("        if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)\n")
    fdiv_end = original_core.index("\n\n", fdiv_start)
    fdiv = original_core[fdiv_start:fdiv_end]
    assert "m_state.q = m_fdiv.value;" in fdiv and "m_fdiv = {};" in fdiv
    helpers = helpers.replace("    };\n    const auto pairEnd", f"{fdiv}\n    }};\n    const auto pairEnd", 1)
    header = ("// 00f0 retains the original arithmetic and event order; the generator proves each issue cycle.\n"
              "if (program == 0u && ps2x::research::vu0::hotblocks::scheduled00f0())\n{\n")
    tail = "\n    // VF results are direct writes here, so explicitly reach their old retirement boundary.\n"
    tail += f"    advanceTo(entryCycle + {schedule['complete_end']}u);\n" + "\n".join(ending) + "\n}\n"
    return header + helpers + "\n".join(pairs) + tail, schedule


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--active", type=Path, required=True, help="Existing VU0 include overlay")
    parser.add_argument("--core", type=Path, help="Active VU core source if outside the overlay")
    parser.add_argument("--code", type=Path, required=True, help="Local VU0 microcode capture")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    core = (args.core or args.active / "ps2_vu1_core.cpp").read_bytes()
    inc = (args.active / "ps2_vu0_hot_blocks.inc").read_bytes()
    control = (args.active / "ps2_vu0_hot_blocks_control.h").read_bytes()
    body, schedule = build_body(args.code.read_bytes(), core.decode("utf-8"))

    line_end = b"\r\n" if b"\r\n" in inc else b"\n"
    anchor = b"    ps2x::research::vu0::hotblocks::entered(program);" + line_end
    prepared_body = body.encode("utf-8").replace(b"\n", line_end)
    assert inc.count(anchor) == 1
    candidate = inc.replace(anchor, anchor + prepared_body)
    assert candidate.replace(prepared_body, b"") == inc
    names = dict(basis_core=sha(core), basis_inc=sha(inc), basis_control=sha(control), candidate=sha(candidate))
    start = control.index(b"    inline bool straight04b0()\n")
    assert control.endswith(b"    }\n}\n")
    switch = control[start:-2]
    assert switch.count(b"HOT04B0_STRAIGHT_1") == 2
    switch = (b"\n" + switch.replace(b"straight04b0", b"scheduled00f0")
              .replace(b"HOT04B0_STRAIGHT_1", b"HOT00F0_SCHEDULED_1"))
    candidate_control = control[:-2] + switch + control[-2:]
    assert candidate_control.replace(switch, b"") == control
    args.out.mkdir(exist_ok=False)
    (args.out / "ps2_vu0_hot_blocks.inc").write_bytes(candidate)
    (args.out / "ps2_vu0_hot_blocks_control.h").write_bytes(candidate_control)
    names["candidate_control"] = sha(candidate_control)
    receipt = dict(prepared=True, hashes=names, schedule=schedule, builds=0, guest_runs=0)
    (args.out / "source_check.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
