"""Reproduce the Windows preview's private VU0 includes from the local PAL ELF."""

import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time
from tempfile import TemporaryDirectory

TOOLS = Path(__file__).resolve().parents[1]
ROOT = TOOLS.parents[1]
FORM13 = TOOLS / "vu0_form13_aot"
HOT = TOOLS / "vu0_hot_blocks_codex"
STRAIGHT = TOOLS / "vu0_hot04b0_straight_claude1"
MATRIX = TOOLS / "vu0_matrix_aot"
HOT_INCLUDE = "ps2_vu0_hot_blocks.inc"
HOT_CONTROL = "ps2_vu0_hot_blocks_control.h"
DIRECT_WORDS = "ps2_vu0_form13_direct_words.inc"
EXPECTED = {
    "ps2_vu0_form13.inc": "cd4d74dcd494b2c0d95ee2badc14f970b441c93cf82def352c1909a3327704e6",
    "ps2_vu0_matrix_whole.inc": "a5cd12447775b514ddd284255ce684b52cdd91357b6d0b9e7ae36bb8fa9196a3",
    HOT_INCLUDE: "c0b4813b4e25739dfe77302a50ddcd30b425936ade7727248b9367ca6b12945f",
    HOT_CONTROL: "281297dbdb832c82c596567f84428adda7d3a0f2718eecf7a9f34c549b4ea003",
    "form13_normal_only.cpp": "b5026ab5e02972ba78290f839a104a7885bc651fe6753caa24b1a352e6add4a7",
    DIRECT_WORDS: "4034fac6acc351ffed12bf7472696dbeeeacf0cb6a23308594059700b3d65ef6",
}

sys.path.insert(0, str(FORM13))
from extract_vu0_code import extract
from generate_clean_form13 import generate as form13, sha


def git_apply(directory, patch, strip=1):
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(directory))
    for key in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE"):
        env.pop(key, None)
    subprocess.run(["git", "-c", "core.autocrlf=false", "-c", "core.eol=lf",
                    "apply", f"-p{strip}", "--whitespace=nowarn", str(patch)],
                   cwd=directory, env=env, check=True)


def write_matrix(code, output, scratch):
    relative = (MATRIX / "make_vu0_matrix_aot2.py").relative_to(ROOT)
    generator = scratch / relative
    generator.parent.mkdir(parents=True)
    shutil.copyfile(ROOT / relative, generator)
    for name in ("form13_arithmetic.patch", "normal_columns.patch"):
        git_apply(scratch, MATRIX / name, strip=0)
    spec = importlib.util.spec_from_file_location(generator.stem, generator)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    block = code[:module.BLOCK_PAIRS * 8]
    if sha(block) != module.BLOCK_HASH:
        raise ValueError("The PAL matrix block changed.")
    words = struct.unpack(f"<{2 * module.BLOCK_PAIRS}I", block)
    module.check_block(words)
    (output / "ps2_vu0_matrix_whole.inc").write_bytes(module.inc_source(words).encode("utf-8"))


def write_direct_words(code, output):
    """Two Form13 program blocks for the runtime direct entry, read from the extracted PAL image (not stored in any patch)."""
    import make_vu0_form13_aot as aot
    rows = ["// Generated from the local PAL VU0 image (make_direct_words.py). Two 13-pair Form13 blocks; no other game data."]
    for pc in (0x88, 0xCD0):
        words = struct.unpack_from(f"<{2 * aot.PAIRS}I", code, pc)
        aot.check_block(pc, words, aot.BLOCKS[pc])
        body = ",\n    ".join(", ".join(f"0x{w:08x}u" for w in words[i:i + 4]) for i in range(0, len(words), 4))
        rows.append(f"constexpr uint32_t kWords{pc:04x}[{2 * aot.PAIRS}] = {{\n    {body}}};")
    (output / DIRECT_WORDS).write_bytes(("\n".join(rows) + "\n").encode("utf-8"))


def write_hot(code, core, output, scratch):
    def run(script, *args):
        subprocess.run([sys.executable, "-B", str(script), *map(str, args)], check=True)

    base = scratch / "hot-base"
    straight = scratch / "hot-straight"
    scheduled = scratch / "hot-scheduled"
    run(HOT / "prepare_sources.py", "--code", code, "--include-only", "--out", base)
    generator = STRAIGHT / "straight_generator.py"
    run(generator, "--codex-package", HOT, "--code", code,
        "--prepared-inc", base / "candidate" / HOT_INCLUDE, "--out", straight / HOT_INCLUDE)
    control = (base / "candidate" / HOT_CONTROL).read_text(encoding="utf-8")
    fragment = (STRAIGHT / (HOT_CONTROL + ".patch")).read_text(encoding="utf-8")
    change = fragment.split("@@\n", 1)[1].splitlines(keepends=True)
    original = "".join(line[1:] for line in change if line[0] in " -")
    patched = "".join(line[1:] for line in change if line[0] in " +")
    if control.count(original) != 1:
        raise ValueError("The VU0 control header no longer matches the straight-block patch.")
    (straight / HOT_CONTROL).write_bytes(control.replace(original, patched, 1).encode("utf-8"))
    core_lf = scratch / "core.cpp"
    core_lf.write_bytes(core.read_bytes().replace(b"\r\n", b"\n"))
    run(TOOLS / "vu0_00f0_schedule_codex/prepare_scheduled_body.py", "--active", straight, "--core", core_lf,
        "--code", code, "--out", scheduled)
    run(generator, "--codex-package", HOT, "--code", code, "--entry", "0348",
        "--prepared-inc", scheduled / HOT_INCLUDE, "--out", output / HOT_INCLUDE)
    include = output / HOT_INCLUDE
    include.write_bytes(include.read_bytes().replace(b"\r\n", b"\n"))
    git_apply(output, MATRIX / "normal_clip_subroutine.patch")
    shutil.copyfile(scheduled / HOT_CONTROL, output / HOT_CONTROL)


def publish_inputs(ready, output):
    """Wait for Windows to release newly written files without replacing another build."""
    for attempt in range(10):
        try:
            ready.rename(output)
            return
        except PermissionError as error:
            if getattr(error, "winerror", None) not in (5, 32, 33) or output.exists() or attempt == 9:
                raise
            time.sleep(0.5 * (attempt + 1))


def prepare(elf, core, output):
    from form13_normal import generate_normal_source

    local = (ROOT / "local").resolve()
    if output == local or not output.is_relative_to(local) or output.exists():
        raise ValueError("Choose a new private output under local/.")
    code = extract(elf.read_bytes())
    core_sha256 = sha(core.read_bytes())
    clean_form13 = json.loads(Path(__file__).with_name("manifest.json").read_bytes())["form13_clean_entry"]
    variant = "simd"
    expected = EXPECTED.copy()
    if core_sha256 == clean_form13["after"]["sha256"]:
        variant = "clean-entry"
        expected["ps2_vu0_form13.inc"] = clean_form13["include_sha256"]
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix="ae3-vu0-", dir=output.parent) as temp:
        scratch = Path(temp)
        code_path = scratch / "vu0.bin"
        code_path.write_bytes(code)
        ready = scratch / "include"
        ready.mkdir()
        form13(ROOT, elf, scratch / "form13", variant)
        shutil.copyfile(scratch / "form13/ps2_vu0_form13.inc", ready / "ps2_vu0_form13.inc")
        normal = generate_normal_source(code, FORM13 / "make_vu0_form13_aot.py")
        (ready / "form13_normal_only.cpp").write_bytes(normal)
        write_matrix(code, ready, scratch)
        write_hot(code_path, core, ready, scratch)
        write_direct_words(code, ready)
        pins = {name: sha((ready / name).read_bytes()) for name in EXPECTED}
        if pins != expected:
            raise ValueError(f"Generated VU0 files differ: {', '.join(k for k in pins if pins[k] != expected[k])}")
        report = dict(complete=True, vu0_image_sha256=sha(code), core_sha256=core_sha256, form13_variant=variant,
                      outputs=pins, compiler_runs=0, guest_runs=0)
        (ready / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        publish_inputs(ready, output)
    print(f"{len(pins)} verified VU0 build inputs under {output}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("elf", "core", "out"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    args = parser.parse_args()
    try:
        prepare(args.elf.resolve(strict=True), args.core.resolve(strict=True), args.out.resolve())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(2, f"{error}\n")
