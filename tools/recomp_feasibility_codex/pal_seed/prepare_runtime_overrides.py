"""Reproduce the seven reviewed EE source overrides in a separate local folder."""

import argparse
import hashlib
import json
from pathlib import Path


DMA_CONDITION = (
    "(!([&]() { const uint32_t dPcr = runtime->Load32(rdram, ctx, 0x1000E020u); "
    "const uint32_t dStat = runtime->Load32(rdram, ctx, 0x1000E010u); "
    "return (((dStat | ~dPcr) & 0x3FFu) == 0x3FFu); }()))"
)
VU_DECLARATION = (
    'extern "C" void ps2xResearchEeVuControlAccess(PS2Runtime *runtime, R5900Context *ctx, '
    'uint32_t pc, uint32_t reg, uint32_t isWrite, uint32_t value) noexcept;'
)

# PCs, register operands and hashes identify the reviewed host transformations.
DMA_BRANCHES = {
    0x3B4558: (0x3B456C,),
    0x3B4AE0: (0x3B4B98,),
    0x3B4D28: (0x3B4E74, 0x3B5018),
    0x3BA568: (0x3BA5FC, 0x3BA654, 0x3BA698, 0x3BA868),
}
VU_RESET = {
    0x404078: (0x4040A0, 0x4040A8, 4),
    0x406ED0: (0x406EF8, 0x406F00, 8),
}
VU_STATUS_ENTRY = 0x4044F8
VU_STATUS_LOADS = (0x4045DC, 0x4045FC, 0x4047D8)
REVIEWED = {
    0x3B4558: ("009b7f883fe471a3a3a8cd3283301840343723324967342148c38542ef4e5bbd",
               "dc80d83aa4e68fb1eee1b69c63152fec3f88f6f463514024ce2b1ce493dffb57"),
    0x3B4AE0: ("6cc0c429c7be8bd994de64e81fd31de008d153afc360e3f2279cdf20c4e4e368",
               "0f715d736cddb0d6efcbf56a5b3244159e54cf464d14a32aeaf3d4aac0b5f6cd"),
    0x3B4D28: ("0ce9190cade7289aaf8d32e578a8dda6a0b2b198a29ca165b14758edfe5c1a18",
               "dc62b97d1e16f49d6b73547b3c7a37ba1d5bc1a88c27609cc1d2cd9be3a753c1"),
    0x3BA568: ("a1f72cfccd0617618fe05903963bed10347f3a29f07648326141d5808e5af94b",
               "29c5e01dd1b8d13e6112a2817a4b505461abd9e22b29dff31fb32ca6afc1ae87"),
    0x404078: ("8ef945544963a882c465992181819550944fc3d96f9533ad96ba4fe48092723d",
               "f64b08f68633367070212403e87b04d687ee98875229813b80766f5078729338"),
    0x4044F8: ("7771c2dcd871bad19355e69282bb14116faaee82d4f78fad7402c828f4555dc1",
               "0f126be950688092baa772fd61214c8bfb18e3649e34a5de3773e9832609297e"),
    0x406ED0: ("0d616b8b40813c23c1a1bc77253efbdea1e61fe82591dcee7e95023dc51b9249",
               "6a31320441ba5d552da8449b6d6d320d04c2e2688b45efd50af475c96ff2b3d0"),
}


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"Expected one generated source anchor: {old.strip()}")
    return text.replace(old, new, 1)


def observe_vu(text, pc, reg, is_write, value, newline):
    anchor = f"    ctx->pc = 0x{pc:x}u;{newline}"
    call = f"    ps2xResearchEeVuControlAccess(runtime, ctx, 0x{pc:x}u, {reg}u, {is_write}u, {value});"
    return replace_once(text, anchor, anchor + call + newline)


def transform(entry, raw):
    text = raw.decode("utf-8")
    newline = "\r\n" if b"\r\n" in raw else "\n"
    if entry in DMA_BRANCHES:
        for pc in DMA_BRANCHES[entry]:
            condition = f"const bool branch_taken_0x{pc:x} = "
            text = replace_once(text, condition + "(false);", condition + DMA_CONDITION + ";")
        return text.encode("utf-8")

    include = '#include "ps2_stubs.h"' + newline
    text = replace_once(text, include, include + newline + VU_DECLARATION + newline)
    if entry == VU_STATUS_ENTRY:
        for pc in VU_STATUS_LOADS:
            text = observe_vu(text, pc, 29, 0, "ctx->vu0_vpu_stat", newline)
    else:
        load_pc, store_pc, gpr = VU_RESET[entry]
        text = observe_vu(text, load_pc, 28, 0, "runtime->readVuFbrst()", newline)
        register = f"GPR_U32(ctx, {gpr})"
        text = observe_vu(text, store_pc, 28, 1, register, newline)
        text = replace_once(text, f"SET_GPR_U32(ctx, {gpr}, ctx->vu0_fbrst);",
                            f"SET_GPR_U32(ctx, {gpr}, runtime->readVuFbrst());")
        text = replace_once(text, f"ctx->vu0_fbrst = {register} & 0x00000C0Cu;",
                            f"runtime->writeVuFbrst(*ctx, {register});")
    return text.encode("utf-8")


def prepare(report_path, output):
    report_bytes = report_path.read_bytes()
    report = json.loads(report_bytes)
    if not report["complete"] or not report["inputs_unchanged"] or report["mapped_entries"] != 25_440:
        raise ValueError("A checked 25,440-entry PAL translation is required.")
    manifest = {}
    generated = report_path.parent / "generated"
    replacements = {}
    for entry, (before, after) in REVIEWED.items():
        name = f"FUN_{entry:08x}_0x{entry:x}.cpp"
        raw = (generated / name).read_bytes()
        if report["outputs"][name]["sha256"] != before or sha256(raw) != before:
            raise ValueError(f"Source differs from the checked PAL translation: {name}")
        candidate = transform(entry, raw)
        if sha256(candidate) != after:
            raise ValueError(f"Override differs from the accepted runtime source: {name}")
        replacements[name] = candidate
        manifest[name] = {"original_sha256": before, "override_sha256": after}
    output.mkdir(parents=True, exist_ok=False)
    for name, data in replacements.items():
        with (output / name).open("xb") as target:
            target.write(data)
    (output / "report.json").write_text(json.dumps({
        "complete": True,
        "translated_source": {"path": str(report_path), "sha256": sha256(report_bytes)},
        "overrides": manifest,
    }, indent=2) + "\n", encoding="utf-8")
    print(f"Verified and wrote {len(replacements)} local EE overrides to {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, default=Path.cwd())
    parser.add_argument("--translation-report", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    local = (args.project_root / "local").resolve()
    output = args.output.resolve()
    if output == local or not output.is_relative_to(local):
        parser.error("Choose a new output directory under this checkout's local/.")
    try:
        prepare(args.translation_report.resolve(strict=True), output)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
