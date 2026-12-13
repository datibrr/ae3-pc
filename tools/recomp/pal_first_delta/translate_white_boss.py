"""Translate the checked White-boss and optional Studio F sources from a local PAL ELF."""

import argparse
import csv
import io
import json
from pathlib import Path
import subprocess
import sys

from first_delta import BASE_MAP, REGISTRY_ROW, sha
from pause_menu_owner import MAP_SHA as PAUSE_OWNER_SHA, OWNERS as PAUSE_OWNERS
from seaside_owner import MAP_SHA as SHARED_OWNER_SHA


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from body_map import read_elf_word
from translate import ELF_SHA256, fingerprint


FIELDS = ("Name", "Start", "End", "Size", "BodyRanges")
HIT_THUNK = "FUN_00489560_0x489560.cpp"
STUDIO_SPAN = dict(Name="FUN_0039cb80", Start="0x39cb80", End="0x39cbe8", Size=104,
                   BodyRanges="0x39cb80:0x39cbe8")
STUDIO_CALLEES = {0x20B534, 0x442200}
CALLER_CONTEXT = (
    dict(Name="FUN_004894e0", Start="0x004894E0", End="0x00489560", Size=128,
         BodyRanges="0x004894E0:0x00489560"),
    dict(Name="FUN_00489560", Start="0x00489560", End="0x00489578", Size=24,
         BodyRanges="0x00489560:0x00489578"),
)


def translate(recompiler, elf, out, rows, expected_map, dispatch, postimages, *, entry_points=()):
    table = io.StringIO(newline="")
    writer = csv.DictWriter(table, fieldnames=FIELDS)
    writer.writeheader()
    writer.writerows(sorted(rows, key=lambda row: int(row["Start"], 16)))
    data = table.getvalue().encode("utf-8")
    if sha(data) != expected_map:
        raise ValueError(f"PAL generator map differs from its reference: {out.name}")
    out.mkdir()
    mapping = out / "functions.csv"
    mapping.write_bytes(data)
    generated = out / "generated"
    config = out / "config.toml"
    config.write_text(
        "[general]\n"
        f"input = {json.dumps(elf.as_posix(), ensure_ascii=False)}\n"
        f"ghidra_output = {json.dumps(mapping.as_posix(), ensure_ascii=False)}\n"
        f"output = {json.dumps(generated.as_posix(), ensure_ascii=False)}\n"
        "single_file_output = false\noutput_worker_threads = 1\nimplicit_name_stubs = false\n"
        "patch_syscalls = false\npatch_cop0 = false\npatch_cache = false\n"
        "stubs = []\nskip = []\n"
        f"entry_points = {json.dumps([hex(pc) for pc in entry_points])}\n",
        encoding="utf-8", newline="\n")
    with (out / "translate.log").open("xb") as log:
        subprocess.run([str(recompiler), str(config)], cwd=out, check=True, timeout=120,
                       stdout=log, stderr=subprocess.STDOUT)
    slots = {name: [] for name in dispatch}
    for _, symbol, address in REGISTRY_ROW.findall((generated / "register_functions.cpp").read_bytes()):
        name = f"{symbol.decode('ascii')}.cpp"
        if name in slots:
            slots[name].append(int(address, 16))
    bodies = {}
    for name, addresses in dispatch.items():
        body = (generated / name).read_bytes()
        if sha(body) != postimages[name] or sorted(slots[name]) != sorted(int(pc, 16) for pc in addresses):
            raise ValueError(f"PAL body or dispatch entries differ: {name}")
        bodies[name] = body
    return bodies


def translate_late_bosses(recompiler, elf, out, pause_context, seed_map, manifest):
    if fingerprint(pause_context)["sha256"] != PAUSE_OWNER_SHA:
        raise ValueError("The late boss generation needs the checked PAL gadget-menu owner map")
    with pause_context.open(encoding="utf-8", newline="") as stream:
        context = [row for row in csv.DictReader(stream) if int(row["Start"], 16) not in PAUSE_OWNERS]
    original_entries = {int(pc, 16) for pc in manifest["seed_context"]}
    with seed_map.open(encoding="utf-8-sig", newline="") as stream:
        context.extend(row for row in csv.DictReader(stream) if int(row["Start"], 16) in original_entries)
    spans = [tuple(int(pc, 16) for pc in pair) for pair in manifest["spans"]]
    affenkino_spans = [tuple(int(pc, 16) for pc in pair) for pair in manifest["affenkino_spans"]]
    for start, end in [*spans, *affenkino_spans]:
        context.append(dict(Name=f"FUN_{start:08x}", Start=f"0x{start:08x}",
                            End=f"0x{end:08x}", Size=end - start,
                            BodyRanges=f"0x{start:08x}:0x{end:08x}"))

    # Original switch tables in the late bosses and all three Fortune Zone menus.
    data = elf.read_bytes()
    tables = ((0x6C1B9C, 9), (0x6C1CA4, 9), (0x6BC598, 14), (0x6BC5E8, 6),
              (0x6DD0A4, 11), (0x6DD2F8, 8), (0x6DD344, 8), (0x6DD7CC, 26),
              (0x6DD964, 9), (0x6DDD18, 11), (0x6DDDBC, 11), (0x6DE16C, 7), (0x6EBCC0, 6))
    entry_points = sorted({read_elf_word(data, table + 4 * index)
                           for table, count in tables for index in range(count)})
    if len(entry_points) != 126 or any(sum(start <= pc < end for start, end in spans) != 1
                                     for pc in entry_points):
        raise ValueError("A late campaign switch entry is outside its original owner")
    # These Affenkino callbacks are passed to the original script engine by address.
    affenkino_entries = {start for start, _ in affenkino_spans}
    # The movie selector uses 177 entries guarded by SLTIU at 0x116b44.
    movie_switch_targets = {read_elf_word(data, 0x6C50B0 + 4 * index) for index in range(177)}
    if len(movie_switch_targets) != 99 or any(not 0x116B30 <= pc < 0x1171B4 for pc in movie_switch_targets):
        raise ValueError("A PAL Affenkino switch entry is outside its original owner")
    entry_points = sorted(set(entry_points) | affenkino_entries | movie_switch_targets)
    return translate(recompiler, elf, out, context, manifest["map_sha256"],
                     manifest["dispatch"], manifest["postimages"], entry_points=entry_points)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--recompiler", type=Path, required=True)
    parser.add_argument("--shared-owner-map", type=Path, required=True)
    parser.add_argument("--studio-f", action="store_true", help="Include the tested Studio F robot entry")
    parser.add_argument("--late-bosses-owner-map", type=Path, help="Include the checked Tomuki and Specter boss entries")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args(argv)
    local = (HERE.parents[2] / "local").resolve()
    out = args.output.resolve()
    if out == local or not out.is_relative_to(local):
        parser.error("--output needs a new directory under this checkout's local/")
    try:
        elf = args.elf.resolve(strict=True)
        recompiler = args.recompiler.resolve(strict=True)
        context = args.shared_owner_map.resolve(strict=True)
        additions = HERE.parent / "boss1_lua_entries.csv"
        manifest_path = HERE / "white_boss.json"
        studio_manifest = HERE / "studio_f.json"
        seed_map = HERE.parent / "pal_seed/functions.csv"
        late_bosses_manifest = HERE / "late_bosses.json"
        late_bosses_context = args.late_bosses_owner_map.resolve(strict=True) if args.late_bosses_owner_map else None
        paths = [elf, recompiler, context, additions, manifest_path]
        if args.studio_f:
            paths.append(studio_manifest)
        if args.studio_f or late_bosses_context is not None:
            paths.append(seed_map)
        if late_bosses_context is not None:
            paths.extend((late_bosses_manifest, late_bosses_context))
        inputs = {path: fingerprint(path) for path in paths}
        if inputs[elf]["sha256"] != ELF_SHA256 or inputs[context]["sha256"] != SHARED_OWNER_SHA:
            raise ValueError("White-boss translation needs the exact PAL ELF and shared-owner map")
        if seed_map in inputs and inputs[seed_map]["sha256"] != BASE_MAP:
            raise ValueError("Boss translation needs the checked PAL seed map for original callees")
        with context.open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream))
        with additions.open(encoding="utf-8", newline="") as stream:
            rows.extend(csv.DictReader(stream))
        manifest = json.loads(manifest_path.read_bytes())
        dispatch = dict(manifest["dispatch"])
        thunk_dispatch = {HIT_THUNK: dispatch.pop(HIT_THUNK)}
        out.mkdir(parents=True, exist_ok=False)
        bodies = translate(recompiler, elf, out / "boss", rows,
                           "e30693c3821971291bd660a372f7486a44c3a4672439b0f2503f595a049af1b6",
                           dispatch, manifest["postimages"])
        bodies.update(translate(recompiler, elf, out / "hit_thunk", [*rows, *CALLER_CONTEXT],
                                "de9a7960db125793511a95a9ae7180095b2761cf053243257649d1d8c481445d",
                                thunk_dispatch, manifest["postimages"]))
        if args.studio_f:
            with seed_map.open(encoding="utf-8-sig", newline="") as stream:
                callees = [row for row in csv.DictReader(stream) if int(row["Start"], 16) in STUDIO_CALLEES]
            studio = json.loads(studio_manifest.read_bytes())
            bodies.update(translate(recompiler, elf, out / "studio_f", [*rows, *callees, STUDIO_SPAN],
                                    "3986cf44ca3cbacad55388a5748cd9694ddf9c14586d7e7c8fb913f7b4f9d640",
                                    studio["dispatch"], studio["postimages"]))
        if late_bosses_context is not None:
            late_bosses = json.loads(late_bosses_manifest.read_bytes())
            bodies.update(translate_late_bosses(recompiler, elf, out / "late_bosses",
                                                late_bosses_context, seed_map, late_bosses))
        if any(fingerprint(path) != pin for path, pin in inputs.items()):
            raise ValueError("A PAL generator input changed during translation")
        sources = out / "sources"
        sources.mkdir()
        for name, body in sorted(bodies.items()):
            (sources / name).write_bytes(body)
        print(f"Verified {len(bodies)} PAL sources and their dispatch entries in {sources}")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f"{error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
