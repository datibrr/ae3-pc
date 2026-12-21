"""Measure the pinned ELF with a built and tested range-aware research translator.

No generated game code is compiled or executed by this command. The stock
recompiler is not accepted for the five-column range map.
"""

import argparse
from collections import Counter
import csv
import json
from pathlib import Path
import re
import subprocess
import struct
import sys
import time

from translate import ELF_SHA256, fingerprint, snapshot_inputs, manifest_changes, recompiler_config_path
from vu0_fmac_column_check import vu0_fmac_column_sites


def counters_cover_map(counters, mapped_entries):
    if type(mapped_entries) is not int or mapped_entries <= 0 or not isinstance(counters, dict):
        return False
    expected = {"processed": mapped_entries, "recompiled": mapped_entries,
                "stubs": 0, "skipped": 0, "decode_failures": 0}
    return all(type(counters.get(name)) is int and counters[name] == value
               for name, value in expected.items())


def output_coverage(outputs, entries, expected_entries):
    counts = Counter(entries)
    required = ("register_functions.cpp", "ps2_recompiled_functions.h", "ps2_recompiled_stubs.h")
    return {
        "missing_output_entries": sorted(expected_entries - counts.keys()),
        "unexpected_output_entries": sorted(counts.keys() - expected_entries),
        "duplicate_output_entries": sorted(entry for entry, count in counts.items() if count != 1),
        "missing_required_outputs": [name for name in required if outputs.get(name, {}).get("bytes", 0) <= 0],
    }


def strict_vu0_macro_guard(line, instruction_line, pc_line):
    """Recognize only the six exact 757 macro-LSU hardware guard forms.

    This classifies a diagnostic, not the remaining instruction semantics.
    Unknown statements, opcodes, guards, or exception types are not admitted.
    """
    instruction = re.fullmatch(r"\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]{1,8})\s+.*", instruction_line)
    pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
    if not instruction or not pc or int(instruction[1], 16) != int(pc[1], 16):
        return None
    raw = int(instruction[2], 16)
    operations = {
        0x37C: ("VLQI", "read", 128), 0x37D: ("VSQI", "write", 128),
        0x37E: ("VLQD", "read", 128), 0x37F: ("VSQD", "write", 128),
        0x3FE: ("VILWR", "read", 32), 0x3FF: ("VISWR", "write", 32),
    }
    operation = operations.get(raw & 0x7FF)
    if raw & 0xFE000000 != 0x4A000000 or operation is None:
        return None
    name, direction, width = operation
    vi = ((raw >> 16) if name in ("VSQI", "VSQD") else (raw >> 11)) & 0xF
    index = "0u" if vi == 0 else f"ctx->vi[{vi}]"
    if width == 128 and vi != 0:
        index = f"static_cast<uint16_t>({index})"
    prefix = "{ __m128 vu0_discard = _mm_setzero_ps(); { "
    if name in ("VLQD", "VSQD") and vi != 0:
        prefix += f"ctx->vi[{vi}] = static_cast<uint16_t>(ctx->vi[{vi}] - 1u); "
    prefix += (
        f"uint32_t vu0Qword = {index}; "
        "if ((vu0Qword & 0x400u) != 0u) throw ps2x::iop::research::UnimplementedService(std::string(\""
        f"Strict research: VU0 macro LSU unsupported VU1 register window opcode=0x{raw:08X} "
        f"direction={direction} width={width} pc=\") + std::to_string(ctx->pc) + \" qword=\" + "
        "std::to_string(vu0Qword) + \" vu0_byte_address=\" + std::to_string(vu0Qword << 4)); "
        "uint32_t addr = PS2_VU0_DATA_BASE + ((vu0Qword & 0xFFu) << 4); ")
    if not line.strip().startswith(prefix) or len(re.findall(r"\bthrow\b", line)) != 1:
        return None
    return {"instruction_pc": f"0x{int(pc[1], 16):x}", "raw_opcode": f"0x{raw:08x}",
            "operation": name, "direction": direction, "width": width,
            "exception_type": "ps2x::iop::research::UnimplementedService"}


def strict_vu0_fmac_guard(line, instruction_line, pc_line):
    """Classify only the exact781 finite-normal FMAC diagnostic statement.

    The complete emitted statement must match, including all range checks.
    This recognizes a strict stop; it does not establish hardware parity.
    """
    instruction = re.fullmatch(r"\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]{1,8})\s+.*", instruction_line)
    pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
    if not instruction or not pc or int(instruction[1], 16) != int(pc[1], 16) or int(pc[1], 16) & 3:
        return None
    raw = int(instruction[2], 16)
    if raw & 0xFE000000 != 0x4A000000:
        return None
    function = raw & 0x3F
    accumulator = function >= 0x3C
    operation = ((raw >> 6 & 0x1F) << 2) | (raw & 3) if accumulator else function
    if operation <= 0x0F:
        arithmetic = ("add", "sub", "madd", "msub")[operation >> 2]
        broadcast = operation & 3
    elif 0x18 <= operation <= 0x1B:
        arithmetic, broadcast = "mul", operation & 3
    else:
        forms = {0x1C: ("mul", 4), 0x1E: ("mul", 5),
                 0x20: ("add", 4), 0x21: ("madd", 4), 0x22: ("add", 5), 0x23: ("madd", 5),
                 0x24: ("sub", 4), 0x25: ("msub", 4), 0x26: ("sub", 5), 0x27: ("msub", 5),
                 0x28: ("add", -1), 0x29: ("madd", -1), 0x2A: ("mul", -1),
                 0x2C: ("sub", -1), 0x2D: ("msub", -1)}
        if operation not in forms:
            return None
        arithmetic, broadcast = forms[operation]
    fs, ft, fd, mask = raw >> 11 & 31, raw >> 16 & 31, raw >> 6 & 31, raw >> 21 & 15
    read = lambda index: f"ctx->vu0_vf[{index}]" if index else "_mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f)"
    source = read(ft)
    right = (source if broadcast < 0 else
             f"_mm_shuffle_ps({source}, {source}, _MM_SHUFFLE({broadcast},{broadcast},{broadcast},{broadcast}))"
             if broadcast < 4 else "_mm_set1_ps(ctx->vu0_q)" if broadcast == 4 else "_mm_set1_ps(ctx->vu0_i)")
    product, ternary = arithmetic in ("mul", "madd", "msub"), arithmetic in ("madd", "msub")
    expected = ("{ __m128 vu0_discard = _mm_setzero_ps(); "
                "struct VuMacRoundingGuard { uint32_t saved = _mm_getcsr(); "
                "~VuMacRoundingGuard() noexcept { _mm_setcsr(saved); } } macRoundingGuard; "
                "_mm_setcsr((macRoundingGuard.saved & ~static_cast<uint32_t>(_MM_ROUND_MASK)) | _MM_ROUND_TOWARD_ZERO); { ")
    expected += f"const __m128 macLeft = {read(fs)}; const __m128 macRight = {right}; "
    if ternary:
        expected += "const __m128 macAccumulator = ctx->vu0_acc; const __m128 macProduct = PS2_VMUL(macLeft,macRight); "
    expression = {"add": "PS2_VADD(macLeft,macRight)", "sub": "PS2_VSUB(macLeft,macRight)",
                  "mul": "PS2_VMUL(macLeft,macRight)", "madd": "PS2_VADD(macAccumulator,macProduct)",
                  "msub": "PS2_VSUB(macAccumulator,macProduct)"}[arithmetic]
    expected += f"const __m128 res = {expression}; "
    expected += ("float macA[4],macB[4]; uint32_t macABits[4],macBBits[4],macResult[4]; "
                 "std::memcpy(macA,&macLeft,16); std::memcpy(macB,&macRight,16); "
                 "std::memcpy(macABits,&macLeft,16); std::memcpy(macBBits,&macRight,16); "
                 "std::memcpy(macResult,&res,16); ")
    if ternary:
        expected += ("float macC[4],macP[4]; uint32_t macCBits[4]; "
                     "std::memcpy(macC,&macAccumulator,16); std::memcpy(macCBits,&macAccumulator,16); "
                     "std::memcpy(macP,&macProduct,16); ")
    expected += ("uint32_t macFlags = 0u; for (unsigned lane=0u;lane<4u;++lane) { "
                 f"if (({mask}u & (8u >> lane)) == 0u) continue; "
                 "const auto unsupported = [&]() { throw ps2x::iop::research::UnimplementedService("
                 f"std::string(\"Strict research: unmodeled VU0 FMAC range opcode=0x{raw:08X} pc=\") + "
                 "std::to_string(ctx->pc) + \" lane=\" + std::to_string(lane)); }; "
                 "const auto operand = [&](uint32_t bits) { const uint32_t magnitude=bits&0x7fffffffu; "
                 "const uint32_t exponent=bits&0x7f800000u; "
                 "if (magnitude != 0u && (exponent == 0u || exponent == 0x7f800000u)) unsupported(); }; "
                 "const auto range = [&](double exact) { const double magnitude=exact<0.0 ? -exact : exact; "
                 "if ((magnitude != 0.0 && magnitude < 1.1754943508222875e-38) || magnitude > 3.4028234663852886e38) unsupported(); }; "
                 "operand(macABits[lane]); operand(macBBits[lane]); ")
    if product:
        expected += "range(static_cast<double>(macA[lane])*static_cast<double>(macB[lane])); "
    if ternary:
        sign = "+" if arithmetic == "madd" else "-"
        expected += f"operand(macCBits[lane]); range(static_cast<double>(macC[lane]){sign}static_cast<double>(macP[lane])); "
    elif not product:
        sign = "+" if arithmetic == "add" else "-"
        expected += f"range(static_cast<double>(macA[lane]){sign}static_cast<double>(macB[lane])); "
    expected += ("operand(macResult[lane]); const uint32_t shift=3u-lane; "
                 "if ((macResult[lane]&0x7fffffffu)==0u) macFlags|=1u<<shift; "
                 "if ((macResult[lane]&0x80000000u)!=0u) macFlags|=0x10u<<shift; } "
                 "ctx->vu0_mac_flags=macFlags; "
                 "const uint16_t macCurrent=static_cast<uint16_t>((macFlags&0xfu ? 1u:0u)|(macFlags&0xf0u ? 2u:0u)); "
                 "ctx->vu0_status=static_cast<uint16_t>((ctx->vu0_status&0xff0u)|macCurrent|(macCurrent<<6)); ")
    mask_expr = "_mm_castsi128_ps(_mm_set_epi32(" + ", ".join("-1" if mask & (1 << i) else "0" for i in range(4)) + "))"
    target = "ctx->vu0_acc" if accumulator else f"ctx->vu0_vf[{fd}]" if fd else "vu0_discard"
    old = "ctx->vu0_acc" if accumulator else read(fd)
    expected += f"{target} = _mm_blendv_ps({old},res,{mask_expr}); }}"
    if line.strip() != expected or len(re.findall(r"\bthrow\b", line)) != 1:
        return None
    return {"instruction_pc": f"0x{int(pc[1], 16):x}", "raw_opcode": f"0x{raw:08x}",
            "operation": "V" + arithmetic.upper() + ("A" if accumulator else ""),
            "destination": "ACC" if accumulator else f"VF{fd}", "lane_mask": mask,
            "broadcast": "vector" if broadcast < 0 else "xyzwQI"[broadcast],
            "guard_reasons": ["subnormal_or_nonfinite_operand", "intermediate_underflow_or_overflow", "subnormal_or_nonfinite_result"],
            "finite_normal_or_zero_only": True,
            "rounding_guard": "toward_zero_restore_full_mxcsr",
            "exception_type": "ps2x::iop::research::UnimplementedService"}


def strict_vu0_fmac_site(line, preceding_lines, known_instructions=None, classifier=strict_vu0_fmac_guard):
    """Bind an exact781 guard to ordinary or explicit delay-slot metadata."""
    if len(preceding_lines) >= 2:
        normal = classifier(line, preceding_lines[-2], preceding_lines[-1])
        if normal is not None and not preceding_lines[-2].rstrip().endswith("(Delay Slot)"):
            return {**normal, "execution_context": "ordinary"}
    if len(preceding_lines) >= 4:
        pc_line, active_line, branch_line, comment = preceding_lines[-4:]
        branch = re.fullmatch(r"\s*ctx->branch_pc = 0x([0-9a-fA-F]+)u;\s*", branch_line)
        pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
        if (branch and pc and active_line.strip() == "ctx->in_delay_slot = true;"
                and comment.rstrip().endswith("(Delay Slot)")
                and int(pc[1], 16) == int(branch[1], 16) + 4):
            guard = classifier(line, comment, pc_line)
            if guard is not None:
                return {**guard, "execution_context": "delay_slot", "branch_pc": f"0x{int(branch[1], 16):x}"}
    if len(preceding_lines) >= 3 and known_instructions:
        label_line, open_line, pc_line = preceding_lines[-3:]
        label = re.fullmatch(r"label_([0-9a-fA-F]+):", label_line)
        pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
        if label and pc and open_line.strip() == "{" and int(label[1], 16) == int(pc[1], 16):
            known = known_instructions.get(int(pc[1], 16))
            if known and known["statement"] == line.strip() and known["guard"]["execution_context"] == "delay_slot":
                guard = {k: v for k, v in known["guard"].items() if k not in ("branch_pc", "execution_context")}
                return {**guard, "execution_context": "independent_delay_slot_entry", "instruction_evidence_line": known["line"]}
    return None


def vu0_fmac_helper_call(line, instruction_line, pc_line):
    instruction = re.fullmatch(r"\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]{1,8})\s+.*", instruction_line)
    pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
    if not instruction or not pc or int(instruction[1], 16) != int(pc[1], 16) or int(pc[1], 16) & 3:
        return None
    raw = int(instruction[2], 16)
    function = raw & 63
    operation = ((raw >> 6 & 31) << 2) | (raw & 3) if function >= 60 else function
    regular = operation <= 15 or 24 <= operation <= 28 or operation == 30 or 32 <= operation <= 42 or operation in (44, 45)
    cross_xyz = raw & 0xFFE0003F == 0x4BC0002E or raw & 0xFFE007FF == 0x4BC002FE
    if raw & 0xFE000000 != 0x4A000000 or not (regular or cross_xyz) or line.strip() != f"Ps2Vu0Fmac(ctx, 0x{raw:08X}u);":
        return None
    return {"instruction_pc": f"0x{int(pc[1], 16):x}", "raw_opcode": f"0x{raw:08x}", "operation_id": operation}


def original_elf_word(raw, address):
    if raw[:6] != b"\x7fELF\x01\x01":
        raise ValueError("Expected original ELF32 little-endian source")
    phoff = struct.unpack_from("<I", raw, 28)[0]
    phsize, phcount = struct.unpack_from("<HH", raw, 42)
    matches = []
    for index in range(phcount):
        segment = struct.unpack_from("<IIIIIIII", raw, phoff + index * phsize)
        if segment[0] == 1 and segment[2] <= address and address + 4 <= segment[2] + segment[4]:
            matches.append(struct.unpack_from("<I", raw, segment[1] + address - segment[2])[0])
    if len(matches) != 1:
        raise ValueError("FMAC PC is not uniquely file-backed by the original ELF")
    return matches[0]


def vu0_rsqrt_helper_call(line, instruction_line, pc_line):
    instruction = re.fullmatch(r"\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]{1,8})\s+.*", instruction_line)
    pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
    if not instruction or not pc or int(instruction[1],16) != int(pc[1],16) or int(pc[1],16) & 3:
        return None
    raw = int(instruction[2],16)
    if raw & 0xFE0007FF != 0x4A0003BE or line.strip() != f"Ps2Vu0Rsqrt(ctx, 0x{raw:08X}u);":
        return None
    return {"instruction_pc": f"0x{int(pc[1],16):x}", "raw_opcode": f"0x{raw:08x}",
            "operation": "VRSQRT", "fs": raw >> 11 & 31, "ft": raw >> 16 & 31,
            "fs_component": raw >> 21 & 3, "ft_component": raw >> 23 & 3}


def vu0_fdiv_helper_call(line, instruction_line, pc_line):
    instruction = re.fullmatch(r"\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]{1,8})\s+.*", instruction_line)
    pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
    if not instruction or not pc or int(instruction[1], 16) != int(pc[1], 16) or int(pc[1], 16) & 3:
        return None
    raw = int(instruction[2], 16)
    if raw & 0xFE0007FF == 0x4A0003BC:
        helper, operation = "Ps2Vu0Div", "VDIV"
    elif raw & 0xFE0007FF == 0x4A0003BD:
        helper, operation = "Ps2Vu0Sqrt", "VSQRT"
    else:
        return None
    if line.strip() != f"{helper}(ctx, 0x{raw:08X}u);":
        return None
    return {"instruction_pc": f"0x{int(pc[1], 16):x}", "raw_opcode": f"0x{raw:08x}",
            "operation": operation, "fs": raw >> 11 & 31, "ft": raw >> 16 & 31,
            "fs_component": raw >> 21 & 3, "ft_component": raw >> 23 & 3}


def ee_fpu_helper_call(line, instruction_line, pc_line):
    instruction = re.fullmatch(r"\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]{1,8})\s+.*", instruction_line)
    pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
    if not instruction or not pc or int(instruction[1], 16) != int(pc[1], 16) or int(pc[1], 16) & 3:
        return None
    raw = int(instruction[2], 16)
    fmt, function = raw >> 21 & 31, raw & 63
    single = function in (0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                          0x16, 0x18, 0x19, 0x1A, 0x1C, 0x1D, 0x1E, 0x1F,
                          0x24, 0x28, 0x29, 0x30, 0x32, 0x34, 0x36)
    supported = (fmt == 0x10 and single) or (fmt == 0x14 and function == 0x20)
    if raw >> 26 != 0x11 or not supported or line.strip() != f"Ps2EeFpuOp(ctx, 0x{raw:08X}u);":
        return None
    return {"instruction_pc": f"0x{int(pc[1], 16):x}", "raw_opcode": f"0x{raw:08x}",
            "format": fmt, "function": function}


def vu0_fdiv_helper_sites(lines, filename, elf_bytes, enabled):
    sites, invalid, div_declarations, sqrt_declarations, bindings = [], [], [], [], {}
    for number, line in enumerate(lines, 1):
        if "Ps2Vu0Div" not in line and "Ps2Vu0Sqrt" not in line:
            continue
        site = {"file": filename, "line": number, "text": line.strip()}
        if line.strip() == "void Ps2Vu0Div(R5900Context*, uint32_t);":
            div_declarations.append(site)
        elif line.strip() == "void Ps2Vu0Sqrt(R5900Context*, uint32_t);":
            sqrt_declarations.append(site)
        else:
            call = (strict_vu0_fmac_site(line, lines[max(0, number - 5):number - 1], bindings,
                    classifier=vu0_fdiv_helper_call) if enabled else None)
            if call is not None and original_elf_word(elf_bytes, int(call["instruction_pc"], 16)) == int(call["raw_opcode"], 16):
                sites.append({**site, **call, "original_word_verified": True})
                if call["execution_context"] == "delay_slot":
                    bindings[int(call["instruction_pc"], 16)] = {"guard": call, "statement": line.strip(), "line": number}
            else:
                invalid.append(site)
    for operation, declarations in (("VDIV", div_declarations), ("VSQRT", sqrt_declarations)):
        calls = [site for site in sites if site["operation"] == operation]
        if (calls and len(declarations) != 1) or (declarations and not calls):
            invalid.append({"file": filename, "reason": f"{operation} declaration/call coverage mismatch"})
    return {"vu0_fdiv_helper_call_sites": sites, "unaccepted_vu0_fdiv_helper_sites": invalid,
            "vu0_fdiv_helper_declarations": div_declarations + sqrt_declarations}


def ee_fpu_helper_sites(lines, filename, elf_bytes, enabled):
    sites, invalid, declarations, bindings = [], [], [], {}
    for number, line in enumerate(lines, 1):
        if "Ps2EeFpuOp" not in line:
            continue
        site = {"file": filename, "line": number, "text": line.strip()}
        if line.strip() == "void Ps2EeFpuOp(R5900Context*, uint32_t);":
            declarations.append(site)
        else:
            call = (strict_vu0_fmac_site(line, lines[max(0, number - 5):number - 1], bindings,
                    classifier=ee_fpu_helper_call) if enabled else None)
            if call is not None and original_elf_word(elf_bytes, int(call["instruction_pc"], 16)) == int(call["raw_opcode"], 16):
                sites.append({**site, **call, "original_word_verified": True})
                if call["execution_context"] == "delay_slot":
                    bindings[int(call["instruction_pc"], 16)] = {"guard": call, "statement": line.strip(), "line": number}
            else:
                invalid.append(site)
    if (sites and len(declarations) != 1) or (declarations and not sites):
        invalid.append({"file": filename, "reason": "EE FPU declaration/call coverage mismatch"})
    return {"ee_fpu_helper_call_sites": sites, "unaccepted_ee_fpu_helper_sites": invalid,
            "ee_fpu_helper_declarations": declarations}


def vu0_float_helper_call(line, instruction_line, pc_line):
    instruction = re.fullmatch(r"\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]{1,8})\s+.*", instruction_line)
    pc = re.fullmatch(r"\s*ctx->pc = 0x([0-9a-fA-F]+)u;\s*", pc_line)
    if not instruction or not pc or int(instruction[1], 16) != int(pc[1], 16) or int(pc[1], 16) & 3:
        return None
    raw = int(instruction[2], 16)
    function, special2 = raw & 63, raw & 0x7FF
    normal = function in (0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x1D, 0x1F, 0x2B, 0x2F)
    special = special2 in (0x13C, 0x13D, 0x13E, 0x13F, 0x17C, 0x17D, 0x17E, 0x17F,
                           0x43C, 0x43D, 0x43E, 0x43F)
    if raw & 0xFE000000 != 0x4A000000 or not (normal or special) or line.strip() != f"Ps2Vu0FloatOp(ctx, 0x{raw:08X}u);":
        return None
    return {"instruction_pc": f"0x{int(pc[1], 16):x}", "raw_opcode": f"0x{raw:08x}",
            "function": function, "special2_low11": special2 if function >= 0x3C else None}


def vu0_float_helper_sites(lines, filename, elf_bytes, enabled):
    sites, invalid, declarations, bindings = [], [], [], {}
    for number, line in enumerate(lines, 1):
        if "Ps2Vu0FloatOp" not in line:
            continue
        site = {"file": filename, "line": number, "text": line.strip()}
        if line.strip() == "void Ps2Vu0FloatOp(R5900Context*, uint32_t);":
            declarations.append(site)
        else:
            call = (strict_vu0_fmac_site(line, lines[max(0, number - 5):number - 1], bindings,
                    classifier=vu0_float_helper_call) if enabled else None)
            if call is not None and original_elf_word(elf_bytes, int(call["instruction_pc"], 16)) == int(call["raw_opcode"], 16):
                sites.append({**site, **call, "original_word_verified": True})
                if call["execution_context"] == "delay_slot":
                    bindings[int(call["instruction_pc"], 16)] = {"guard": call, "statement": line.strip(), "line": number}
            else:
                invalid.append(site)
    if (sites and len(declarations) != 1) or (declarations and not sites):
        invalid.append({"file": filename, "reason": "VU float declaration/call coverage mismatch"})
    return {"vu0_float_helper_call_sites": sites, "unaccepted_vu0_float_helper_sites": invalid,
            "vu0_float_helper_declarations": declarations}


def mapped_entry_points(mapping, rows):
    entries = mapping.get("entry_points", [])
    if not isinstance(entries, list) or any(type(pc) is not int or pc <= 0 or pc % 4 for pc in entries):
        raise ValueError("Body-map entry hints must be aligned positive integer addresses")
    if not entries:
        return []
    if entries != sorted(set(entries)):
        raise ValueError("Body-map entry hints must be unique and sorted")
    spans = [tuple(int(value, 16) for value in span.split(":"))
             for row in rows for span in row["BodyRanges"].split(";")]
    if any(sum(first <= pc < end for first, end in spans) != 1 for pc in entries):
        raise ValueError("Each body-map entry hint must belong to exactly one mapped range")
    return [f"0x{pc:08x}" for pc in entries]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, required=True)
    parser.add_argument("--map-report", type=Path, required=True)
    parser.add_argument("--build-report", type=Path, required=True)
    parser.add_argument("--test-report", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--allow-strict-vu0-macro-guards", action="store_true",
                        help="Admit only exact typed 757 VU0 macro-LSU guards; keep all sites in the report")
    parser.add_argument("--allow-strict-vu0-fmac-guards", action="store_true",
                        help="Admit only exact781 finite-normal FMAC strict guards; retain every throw site")
    parser.add_argument("--allow-vu0-fmac-helper-calls", action="store_true",
                        help="Bind exact shared-helper calls to original ELF words and entry/delay-slot context")
    parser.add_argument("--allow-vu0-rsqrt-helper-calls", action="store_true",
                        help="Bind only exact VRSQRT helper calls to original words and PC/delay context")
    parser.add_argument("--allow-vu0-fdiv-helper-calls", action="store_true",
                        help="Bind only exact VDIV/VSQRT helper calls to original words and PC/delay context")
    parser.add_argument("--allow-ee-fpu-helper-calls", action="store_true",
                        help="Bind only supported COP1 helper calls to original words and PC/delay context")
    parser.add_argument("--allow-vu0-float-helper-calls", action="store_true",
                        help="Bind only exact VU float-consumer calls to original words and PC/delay context")
    parser.add_argument("--allow-vu0-fmac-column-calls", action="store_true",
                        help="Bind only exact Vu0ColumnPlan calls: four word/PC pairs, guard and original fallback")
    parser.add_argument("--timeout", type=float, default=300)
    args = parser.parse_args()
    root, output = args.project_root.resolve(), args.output.resolve()
    local = Path(__file__).resolve().parents[2] / "local"
    if not output.is_relative_to(local.resolve()) or output == local.resolve() or args.timeout <= 0:
        parser.error("Require a new output below this worktree's local/ and a positive timeout")
    output.mkdir(parents=True, exist_ok=False)
    paths = [Path(__file__).resolve(), Path(__file__).with_name("translate.py"),
             args.map_report.resolve(), args.build_report.resolve(), args.test_report.resolve(),
             root / "local/game/SCES_536.42", Path(__file__).with_name("vu0_fmac_column_check.py")]
    report = {"complete": False, "game_executions": 0, "game_objects_compiled": 0,
              "whole_game_coverage_proven": False, "errors": [], "exit_code": None,
              "timed_out": False, "elapsed_seconds": None, "inputs_before": {}, "outputs": {}}
    report["allow_strict_vu0_macro_guards"] = args.allow_strict_vu0_macro_guards
    report["allow_strict_vu0_fmac_guards"] = args.allow_strict_vu0_fmac_guards
    report["allow_vu0_fmac_helper_calls"] = args.allow_vu0_fmac_helper_calls
    report["allow_vu0_rsqrt_helper_calls"] = args.allow_vu0_rsqrt_helper_calls
    report["allow_vu0_fdiv_helper_calls"] = args.allow_vu0_fdiv_helper_calls
    report["allow_ee_fpu_helper_calls"] = args.allow_ee_fpu_helper_calls
    report["allow_vu0_float_helper_calls"] = args.allow_vu0_float_helper_calls
    report["allow_vu0_fmac_column_calls"] = args.allow_vu0_fmac_column_calls
    source, source_paths = None, []
    try:
        metadata_before = {str(path): fingerprint(path) for path in paths[2:5]}
        mapping = json.loads(args.map_report.read_text(encoding="utf-8"))
        build = json.loads(args.build_report.read_text(encoding="utf-8"))
        tests = json.loads(args.test_report.read_text(encoding="utf-8"))
        if not mapping["complete"] or not mapping["inputs_unchanged"] or mapping["missing_initializers"]:
            raise ValueError("Body map is incomplete or its inputs changed")
        if build["exit_code"] != 0 or not build["sources_unchanged"]:
            raise ValueError("Research translator was not built from unchanged sources")
        if (not tests["complete"] or not tests["cases"]
                or not all(case["passed"] for case in tests["cases"])):
            raise ValueError("Research translator did not pass its synthetic CLI checks")
        executable = Path(build["executable"]["path"]).resolve()
        if not executable.is_relative_to(local.resolve()):
            raise ValueError("Use the private research executable inside this worktree")
        paths.append(executable)
        actual_executable = fingerprint(executable)
        if actual_executable != {key: build["executable"][key] for key in ("bytes", "sha256")}:
            raise ValueError("Executable no longer matches its build report")
        if tests["inputs_before"].get(str(executable)) != actual_executable:
            raise ValueError("CLI checks used a different executable")
        source_info_path = args.build_report.resolve().parent.parent / "source.json"
        source_info = json.loads(source_info_path.read_text(encoding="utf-8"))
        if source_info["upstream_commit"] != "2c5fbb9389e11dd95693385969490c9e8e6f57b4":
            raise ValueError("Unexpected upstream base")
        source = Path(source_info["private_source"])
        source_paths = [path for path in source.rglob("*") if path.is_file()]
        source_hashes = {str(path.relative_to(source)): fingerprint(path)["sha256"] for path in source_paths}
        if source_hashes != build["source_hashes_after"]:
            raise ValueError("Translator sources no longer match the compiled snapshot")
        paths.extend(source_paths)
        paths.append(source_info_path)
        function_map = Path(mapping["output_map"])
        paths.append(function_map)
        if fingerprint(function_map) != mapping["output_fingerprint"]:
            raise ValueError("Body map no longer matches its report")
        with function_map.open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream))
        expected_entries = {int(row["Start"], 0) for row in rows}
        if len(expected_entries) != mapping["mapped_entries"]:
            raise ValueError("Body map entry count differs from its report")
        entry_points = mapped_entry_points(mapping, rows)
        if entry_points:
            report["configured_entry_points"] = entry_points
        if fingerprint(paths[5])["sha256"] != ELF_SHA256:
            raise ValueError("ELF does not match SCES-53642")
        config = output / "config.toml"
        generated = output / "generated"
        config.write_text(
            "[general]\n"
            f"input = {json.dumps(recompiler_config_path(paths[5], output))}\n"
            f"ghidra_output = {json.dumps(recompiler_config_path(function_map, output))}\n"
            f"output = {json.dumps(generated.name)}\n"
            "single_file_output = false\noutput_worker_threads = 2\n"
            "implicit_name_stubs = false\n"
            "patch_syscalls = false\npatch_cop0 = false\npatch_cache = false\n"
            f"stubs = []\nskip = []\nentry_points = {json.dumps(entry_points)}\n", encoding="utf-8")
        paths.append(config)
        before, errors = snapshot_inputs(paths)
        report.update(inputs_before=before, input_errors_before=errors,
                      mapped_entries=mapping["mapped_entries"], source_build_verified=True,
                      upstream_base=source_info["upstream_commit"], synthetic_checks=len(tests["cases"]),
                      implicit_name_stubs=False, configured_stubs=[], configured_instruction_patches=[])
        if errors:
            raise ValueError("Required inputs cannot be fingerprinted")
        expected_fingerprints = {
            **metadata_before, str(executable): actual_executable,
            str(function_map): mapping["output_fingerprint"],
        }
        if any(before.get(path) != expected for path, expected in expected_fingerprints.items()):
            raise ValueError("Input changed between validation and the recorded snapshot")
        if before[str(paths[5])]["sha256"] != ELF_SHA256:
            raise ValueError("ELF changed before the recorded snapshot")
        recorded_sources = {str(path.relative_to(source)): before[str(path)]["sha256"] for path in source_paths}
        if recorded_sources != build["source_hashes_after"]:
            raise ValueError("Recorded translator source snapshot differs from its build")
        command = [str(executable), config.name]
        report.update(command=command, cwd=str(output))
        (output / "inputs.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        started = time.monotonic()
        try:
            with (output / "stdout.log").open("xb") as stdout, (output / "stderr.log").open("xb") as stderr:
                process = subprocess.run(command, cwd=output, stdout=stdout, stderr=stderr,
                                         timeout=args.timeout, check=False)
                report["exit_code"] = process.returncode
        except subprocess.TimeoutExpired:
            report["timed_out"] = True
        finally:
            report["elapsed_seconds"] = time.monotonic() - started
        function_entries, throw_sites, todo_sites = [], [], []
        allowed_throw_sites, unaccepted_throw_sites = [], []
        allowed_fmac_sites = []
        helper_sites, invalid_helper_sites, helper_declarations = [], [], []
        rsqrt_sites, invalid_rsqrt_sites, rsqrt_declarations = [], [], []
        extra_helpers = {key: [] for key in (
            "vu0_fdiv_helper_call_sites", "unaccepted_vu0_fdiv_helper_sites", "vu0_fdiv_helper_declarations",
            "ee_fpu_helper_call_sites", "unaccepted_ee_fpu_helper_sites", "ee_fpu_helper_declarations",
            "vu0_float_helper_call_sites", "unaccepted_vu0_float_helper_sites", "vu0_float_helper_declarations",
            "vu0_fmac_column_call_sites", "unaccepted_vu0_fmac_column_sites", "vu0_fmac_column_declarations")}
        elf_bytes = paths[5].read_bytes()
        for path in sorted(generated.glob("*")):
            if not path.is_file():
                continue
            report["outputs"][path.name] = fingerprint(path)
            if path.suffix != ".cpp":
                continue
            lines = path.read_text(encoding="utf-8").splitlines()
            for helper_report in (
                    vu0_fdiv_helper_sites(lines, path.name, elf_bytes, args.allow_vu0_fdiv_helper_calls),
                    ee_fpu_helper_sites(lines, path.name, elf_bytes, args.allow_ee_fpu_helper_calls),
                    vu0_float_helper_sites(lines, path.name, elf_bytes, args.allow_vu0_float_helper_calls),
                    vu0_fmac_column_sites(lines, path.name, elf_bytes, args.allow_vu0_fmac_column_calls)):
                for key, values in helper_report.items():
                    extra_helpers[key].extend(values)
            fmac_bindings, helper_bindings = {}, {}
            file_helpers, declarations = [], []
            file_rsqrt, rsqrt_decl, rsqrt_bindings = [], [], {}
            for number, line in enumerate(lines, 1):
                entry = re.match(r"// Address: 0x([0-9a-fA-F]+) -", line)
                if entry:
                    function_entries.append(int(entry[1], 16))
                if "Ps2Vu0Fmac" in line and "Ps2Vu0FmacColumn" not in line:
                    site = {"file": path.name, "line": number, "text": line.strip()}
                    if line.strip() == "void Ps2Vu0Fmac(R5900Context*, uint32_t);":
                        declarations.append(site)
                    else:
                        call = (strict_vu0_fmac_site(line, lines[max(0, number - 5):number - 1], helper_bindings,
                                classifier=vu0_fmac_helper_call) if args.allow_vu0_fmac_helper_calls else None)
                        if call is not None and original_elf_word(elf_bytes, int(call["instruction_pc"], 16)) == int(call["raw_opcode"], 16):
                            file_helpers.append({**site, **call, "original_word_verified": True})
                            if call["execution_context"] == "delay_slot":
                                helper_bindings[int(call["instruction_pc"], 16)] = {"guard": call, "statement": line.strip(), "line": number}
                        else:
                            invalid_helper_sites.append(site)
                if "Ps2Vu0Rsqrt" in line:
                    site = {"file": path.name, "line": number, "text": line.strip()}
                    if line.strip() == "void Ps2Vu0Rsqrt(R5900Context*, uint32_t);":
                        rsqrt_decl.append(site)
                    else:
                        call = (strict_vu0_fmac_site(line, lines[max(0, number - 5):number - 1], rsqrt_bindings,
                                classifier=vu0_rsqrt_helper_call) if args.allow_vu0_rsqrt_helper_calls else None)
                        if call is not None and original_elf_word(elf_bytes, int(call["instruction_pc"],16)) == int(call["raw_opcode"],16):
                            file_rsqrt.append({**site, **call, "original_word_verified": True})
                            if call["execution_context"] == "delay_slot":
                                rsqrt_bindings[int(call["instruction_pc"],16)] = {"guard": call, "statement": line.strip(), "line": number}
                        else:
                            invalid_rsqrt_sites.append(site)
                if "throw " in line:
                    site = {"file": path.name, "line": number, "text": line.strip()}
                    throw_sites.append(site)
                    guard = (strict_vu0_macro_guard(line, lines[number - 3], lines[number - 2])
                             if args.allow_strict_vu0_macro_guards and number >= 3 else None)
                    if guard is not None:
                        allowed_throw_sites.append({**site, **guard})
                    else:
                        fmac = (strict_vu0_fmac_site(line, lines[max(0, number - 5):number - 1], fmac_bindings)
                                if args.allow_strict_vu0_fmac_guards and number >= 3 else None)
                        if fmac is None:
                            unaccepted_throw_sites.append(site)
                        else:
                            allowed_fmac_sites.append({**site, **fmac})
                            if fmac["execution_context"] == "delay_slot":
                                key = int(fmac["instruction_pc"], 16)
                                fmac_bindings[key] = {"guard": fmac, "statement": line.strip(), "line": number}
                if "TODO_NAMED" in line:
                    todo_sites.append({"file": path.name, "line": number, "text": line.strip()})
            rsqrt_sites.extend(file_rsqrt)
            rsqrt_declarations.extend(rsqrt_decl)
            if (file_rsqrt and len(rsqrt_decl) != 1) or (rsqrt_decl and not file_rsqrt):
                invalid_rsqrt_sites.append({"file": path.name, "reason": "Rsqrt declaration/call coverage mismatch"})
            helper_sites.extend(file_helpers)
            helper_declarations.extend(declarations)
            if (file_helpers and len(declarations) != 1) or (declarations and not file_helpers):
                invalid_helper_sites.append({"file": path.name, "reason": "Helper declaration/call coverage mismatch"})
        report.update(vu0_rsqrt_helper_call_sites=rsqrt_sites, unaccepted_vu0_rsqrt_helper_sites=invalid_rsqrt_sites,
                      vu0_rsqrt_helper_declarations=rsqrt_declarations)
        report.update(extra_helpers)
        report.update(vu0_fmac_helper_call_sites=helper_sites, unaccepted_vu0_fmac_helper_sites=invalid_helper_sites,
                      vu0_fmac_helper_declarations=helper_declarations)
        report.update(generated_function_entries=function_entries, runtime_throw_sites=throw_sites,
                      allowed_strict_vu0_macro_guard_sites=allowed_throw_sites,
                      allowed_strict_vu0_fmac_guard_sites=allowed_fmac_sites,
                      unaccepted_runtime_throw_sites=unaccepted_throw_sites,
                      todo_named_sites=todo_sites,
                      generated_bytes=sum(item["bytes"] for item in report["outputs"].values()))
        report.update(output_coverage(report["outputs"], function_entries, expected_entries))
        summary = re.search(
            r"Functions processed: (\d+), recompiled: (\d+), stubs: (\d+), skipped: (\d+), decode failures: (\d+)",
            (output / "stdout.log").read_text(encoding="utf-8", errors="replace"))
        if summary:
            report["recompiler_counters"] = dict(zip(
                ("processed", "recompiled", "stubs", "skipped", "decode_failures"),
                (int(value) for value in summary.groups())))
    except Exception as error:
        report["errors"].append({"type": type(error).__name__, "message": str(error)})
    finally:
        after, errors = snapshot_inputs(paths)
        report.update(inputs_after=after, input_errors_after=errors,
                      input_changes=manifest_changes(report["inputs_before"], after))
        report["inputs_unchanged"] = (not errors and bool(report["inputs_before"])
                                      and report["inputs_before"] == after)
        if source is not None:
            try:
                report["source_set_unchanged"] = set(source_paths) == {
                    path for path in source.rglob("*") if path.is_file()}
            except OSError as error:
                report["source_set_unchanged"] = False
                report["errors"].append({"type": type(error).__name__, "message": str(error)})
            report["inputs_unchanged"] &= report["source_set_unchanged"]
        report["counter_gate_passed"] = counters_cover_map(
            report.get("recompiler_counters"), report.get("mapped_entries"))
        report["generation_finished"] = (report["exit_code"] == 0 and report["inputs_unchanged"]
                                          and not report["errors"] and bool(report["outputs"])
                                          and not report.get("missing_output_entries", [None])
                                          and not report.get("unexpected_output_entries", [None])
                                          and not report.get("duplicate_output_entries", [None])
                                          and not report.get("missing_required_outputs", [None])
                                          and report["counter_gate_passed"])
        report["complete"] = (report["generation_finished"]
                              and not report.get("unaccepted_runtime_throw_sites", report.get("runtime_throw_sites"))
                              and not report.get("todo_named_sites")
                              and not report.get("unaccepted_vu0_fmac_helper_sites")
                              and not report.get("unaccepted_vu0_rsqrt_helper_sites")
                              and not report.get("unaccepted_vu0_fdiv_helper_sites")
                              and not report.get("unaccepted_ee_fpu_helper_sites")
                              and not report.get("unaccepted_vu0_float_helper_sites")
                              and not report.get("unaccepted_vu0_fmac_column_sites"))
        (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({key: report[key] for key in
                      ("complete", "exit_code", "timed_out", "elapsed_seconds", "inputs_unchanged", "errors")}))
    print(json.dumps({"generated_files": len(report["outputs"]),
                      "generated_functions": len(report.get("generated_function_entries", [])),
                      "throw_sites": len(report.get("runtime_throw_sites", [])),
                      "todo_sites": len(report.get("todo_named_sites", []))}))
    return 0 if report["complete"] else 1


if __name__ == "__main__":
    sys.exit(main())
