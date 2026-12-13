"""Emit the checked SSE Form13 fast path from the PAL VU0 image."""

from pathlib import Path
import struct

from generate_clean_form13 import load_pinned_module, sha


TEMPLATE = Path(__file__).with_name("form13_normal_only.template.cpp")
ROLE_PARAM = {"A": "a", "B": "b", "Cn": "c", "D": "d"}
GENERATOR_SHA = "64f4f7adb1a4bd10c72304deacb0c084f66e226bb9fb958964b734eb4f070e0c"


def render_shape_check(form, roles_by_pc):
    def term(value):
        return ROLE_PARAM[value] if isinstance(value, str) else str(value)

    items = [f"{{{term(left)}, {term(right)}, {lane}, {target}, {'true' if multiply_add else 'false'}}}"
             for left, right, lane, target, multiply_add in form]
    rows = [", ".join(items[i:i + 3]) for i in range(0, 11, 3)]
    lines = ["        const auto shape = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) {",
             "            return std::array<Form13SimdStep, 11>{{"]
    lines += [f"                {row}," for row in rows[:-1]] + [f"                {rows[-1]}}}}};", "        };"]
    order = ("A", "B", "Cn", "D")
    names = [f"{pc:04x}" for pc in roles_by_pc]
    for pc, name in zip(roles_by_pc, names):
        lines.append(f"        static constexpr auto shape{name} = shape({', '.join(str(roles_by_pc[pc][r]) for r in order)});")
    for pc, name in zip(roles_by_pc, names):
        lines.append(f"        static constexpr uint8_t registers{name}[] = {{{', '.join(str(roles_by_pc[pc][r]) for r in order)}}};")
    lines.append("        static_assert(sizeof(Form13SimdStep) == 5);")
    tests = [f"(std::memcmp(io.regs, registers{n}, sizeof(io.regs)) != 0 ||\n"
             f"             std::memcmp(steps.data(), shape{n}.data(), sizeof(steps)) != 0)" for n in names]
    lines.append("        if (" + " &&\n            ".join(tests) + ")")
    lines.append("            return false;")
    return "\n".join(lines) + "\n"


def render_normal_body(form, slots):
    """Emit the fast arithmetic only after checking the actual Form13 steps."""
    uses = [(right, lane) for _, right, lane, target, _ in form
            if isinstance(right, int) and right and target < len(slots)]
    assert len(uses) > 1 and len(set(uses)) == 1
    scale_reg, scale_lane = uses[0]
    fixed = sorted({value for step in form for value in step[:2]
                    if isinstance(value, int)} - {0, scale_reg})
    ordered_slots = [ROLE_PARAM[role] for role in sorted(slots, key=slots.get)]
    def lanes(lane):
        return ", ".join([str(lane)] * 4)

    inputs = [f"        const auto scale = normalize(_mm_shuffle_epi32(input({scale_reg}), _MM_SHUFFLE({lanes(scale_lane)})));",
              "        auto " + ", ".join(f"{name} = slot({index})" for index, name in enumerate(ordered_slots)) + ";"]
    for first in range(0, len(fixed), 3):
        definitions = [f"v{reg} = normalize(input({reg}))" for reg in fixed[first:first + 3]]
        inputs.append("        const auto " + ", ".join(definitions) + ";")

    def lane_expression(right, lane):
        if (right, lane) == (scale_reg, scale_lane):
            return "scale"
        if right == 0:
            return f"_mm_set1_ps({float(lane == 3):.1f}f)"
        name = ROLE_PARAM[right]
        return f"_mm_shuffle_ps({name}, {name}, _MM_SHUFFLE({lanes(lane)}))"

    starts = [index for index, step in enumerate(form) if step[3] == len(slots) and not step[4]]
    assert len(starts) >= 2
    # An intermediate ACC chain can use its final VF slot as a temporary
    # because the next chain overwrites ACC and those steps do not read the slot.
    acc_for_step = {}
    for first, last in zip(starts[:-1], starts[1:]):
        final_target = form[last - 1][3]
        assert final_target < len(slots)
        assert all(step[3] == len(slots) for step in form[first:last - 1])
        role = next(role for role, index in slots.items() if index == final_target)
        assert all(role not in step[:2] for step in form[first + 1:last])
        for index in range(first, last):
            acc_for_step[index] = ordered_slots[final_target]

    operations = []
    for index, (left, right, lane, target, multiply_add) in enumerate(form):
        left_value = ROLE_PARAM[left] if isinstance(left, str) else f"v{left}"
        acc = acc_for_step.get(index, "acc")
        destination = acc if target == len(slots) else ordered_slots[target]
        if index == starts[-1]:
            destination = "auto " + destination
        product = f"_mm_mul_ps({left_value}, {lane_expression(right, lane)})"
        value = f"_mm_add_ps({acc}, {product})" if multiply_add else product
        operations.append(f"        {destination} = remember({value});")

    written = ordered_slots[form[-1][3]]
    zero = "zero" + written.upper()
    flags = [f"        const auto {zero} = _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128({written}), magnitudeMask), zero);",
             f"        const uint32_t zeroBits = laneBits({zero});",
             f"        const uint32_t signBits = laneBits(_mm_castps_si128({written}));"]
    return {
        "@@FORM13_NORMAL_INPUTS@@": inputs,
        "@@FORM13_NORMAL_OPERATIONS@@": operations,
        "@@FORM13_NORMAL_FLAGS@@": flags,
    }


def generate_normal_source(image, generator_path):
    generator = load_pinned_module(generator_path, GENERATOR_SHA)
    shifts = {"fd": 6, "fs": 11, "ft": 16}
    roles = {}
    for pc in generator.BLOCKS:
        block = image[pc:pc + 8 * generator.PAIRS]
        if sha(block) != generator.BLOCK_SHA[pc]:
            raise ValueError(f"Unexpected Form13 program at {pc:#x}")
        words = struct.unpack(f"<{2 * generator.PAIRS}I", block)
        observed = {}
        for pair, _, _, fields in generator.FORM:
            for operand, role in fields.items():
                if isinstance(role, str):
                    register = (words[2 * pair + 1] >> shifts[operand]) & 31
                    if observed.setdefault(role, register) != register:
                        raise ValueError(f"Inconsistent Form13 operand at {pc:#x}")
        if observed != generator.BLOCKS[pc]:
            raise ValueError(f"Unexpected Form13 registers at {pc:#x}")
        generator.check_block(pc, words, observed)
        roles[pc] = observed

    # check_block ties each symbolic operation and operand below to the
    # instruction words of both programs before any C++ is emitted.
    form = []
    for _, kind, code, fields in generator.FORM:
        if kind == "nop":
            continue
        target = len(generator.SLOT) if kind == "sp" else generator.SLOT[fields["fd"]]
        form.append((fields["fs"], fields["ft"], code & 3, target, 0x08 <= code <= 0x0B))
    if len(form) != 11:
        raise ValueError("Unexpected Form13 step count")
    regions = {"@@FORM13_NORMAL_SHAPES@@": render_shape_check(form, roles).rstrip("\n")}
    regions.update({marker: "\n".join(lines)
                    for marker, lines in render_normal_body(form, generator.SLOT).items()})
    text = TEMPLATE.read_text(encoding="utf-8")
    for marker, replacement in regions.items():
        if text.count(marker) != 1:
            raise ValueError(f"Missing unique Form13 template marker: {marker}")
        text = text.replace(marker, replacement)
    return text.encode("utf-8")
