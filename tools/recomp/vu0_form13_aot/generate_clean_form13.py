"""Generate the checked Clean-Entry Form13 include from a local PAL ELF."""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

TOOLS = Path("tools/recomp")
FORM13 = TOOLS / "vu0_form13_aot"
INCLUDE = "ps2_vu0_form13.inc"
STAGES = (
    (TOOLS / "runtime_bundle/ps2_vu0_form13.inc.patch",
     "bd66935ff710940627b80555f832bb8fb45a5f03646b23ae6b30225e449d0a0f",
     "999cefd9a837c0dcc300555bdfac792dddde0b4f3049d9b4efe2701dbe6167d3"),
    (TOOLS / "render_delivery/ps2_vu0_form13.inc.patch",
     "e082435a0fa90c7af6d49bc2f990a9e96934d244ad84787841960aa10cdb1650",
     "c4052208d0da355d1c2a3e8452e3f6fb1f642d211acf235cc2549b56d9d9cfa4"),
    (FORM13 / "form13_simd_overlay.patch",
     "872df576f9d486c255838d1990b7c2c49bbb0a5c44d78a6f539cc5a508a349f3",
     "b858873efa6c27255e21bd6393b173a01c6910e697adf10f2f8e5eae0f7d4f53"),
    (FORM13 / "runtime_form13_clean_entry.patch",
     "36efaa3c47cbb78d3a2f2200d51eebaf71ee7e361d5c4e758a7b575874e47d79",
     "e313604224b5f633b2081348009cf8d3c16737714476d0495f1bc7dfbc605713"),
)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def load_pinned_module(path, expected):
    if sha(path.read_bytes()) != expected:
        raise ValueError(f"Werkzeug-Pin stimmt nicht: {path}")
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def generate(root, elf, out, variant):
    local = (root / "local").resolve()
    if out == local or not out.is_relative_to(local):
        raise ValueError("Die erzeugte VU-Quelle gehört in einen neuen Ordner unter local/.")
    if out.exists():
        raise ValueError(f"Ausgabeordner existiert: {out}")
    extractor = load_pinned_module(root / FORM13 / "extract_vu0_code.py",
                                   "65a4cc79bd0773ca02644e05103e160b12b8d3101f0dc7f896b25ff9c09e7824")
    generator = load_pinned_module(root / FORM13 / "make_vu0_form13_aot.py",
                                   "87c292d64431159a47c23f85f761bab6a22a8c2f9a5ac07d0791e23b5fe5792e")
    elf_data = elf.read_bytes()
    image = extractor.extract(elf_data)
    blocks = {}
    for pc, roles in generator.BLOCKS.items():
        block = image[pc:pc + 8 * generator.PAIRS]
        if sha(block) != generator.BLOCK_SHA[pc]:
            raise ValueError(f"Form13-Block stimmt nicht: {pc:#x}")
        words = [value for pair in struct.iter_unpack("<II", block) for value in pair]
        generator.check_block(pc, words, roles)
        blocks[pc] = words
    original = generator.inc_source(blocks).encode("utf-8")
    if sha(original) != generator.INCLUDE_SHA:
        raise ValueError("Erzeugtes Form13-Grundinclude weicht von der Vorlage ab")

    with tempfile.TemporaryDirectory(prefix="form13-replay-", dir=out.parent) as temp:
        work = Path(temp).resolve()
        if not work.is_relative_to(out.parent):
            raise ValueError("Temporärer Form13-Ordner liegt außerhalb des Ausgabeelternordners")
        include = work / INCLUDE
        include.write_bytes(original)
        env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(out.parent))
        command = ["git", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "apply", "--whitespace=nowarn",
                   f"--include={INCLUDE}"]
        applied = []
        stages = STAGES if variant == "clean-entry" else STAGES[:-1]
        for relative, expected_patch, expected_output in stages:
            patch = root / relative
            if sha(patch.read_bytes()) != expected_patch:
                raise ValueError(f"Patch-Pin stimmt nicht: {relative}")
            subprocess.run([*command, "--check", str(patch)], cwd=work, env=env, check=True)
            subprocess.run([*command, str(patch)], cwd=work, env=env, check=True)
            result = include.read_bytes()
            if sha(result) != expected_output:
                raise ValueError(f"Form13-Ergebnis weicht nach {relative.name} ab")
            applied.append(dict(patch=relative.as_posix(), patch_sha256=expected_patch, include_sha256=expected_output))

    out.mkdir(exist_ok=False)
    (out / INCLUDE).write_bytes(result)
    report = dict(complete=True, variant=variant, elf_sha256=sha(elf_data), vu0_image_sha256=sha(image),
                  original_include_sha256=sha(original), patches=applied, include_sha256=sha(result),
                  include_bytes=len(result), compiler_runs=0, game_links=0, guest_runs=0)
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"Form13 {variant} {sha(result)}  {out / INCLUDE}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, default=Path.cwd())
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="New output directory under this checkout's local/")
    parser.add_argument("--variant", choices=("clean-entry", "simd"), default="clean-entry",
                        help="Use simd for the current Windows preview or clean-entry for the title test")
    options = parser.parse_args()
    try:
        generate(options.project_root.resolve(strict=True), options.elf.resolve(strict=True), options.out.resolve(),
                 options.variant)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(2, f"{error}\n")
