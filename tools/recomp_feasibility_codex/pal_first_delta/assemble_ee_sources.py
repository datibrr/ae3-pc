"""Assemble the checked PAL EE sources in one private compiler directory."""

import argparse
import json
import os
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from first_delta import (
    BASE_MAP, COHORTS, MANIFEST, REGISTRY_ROW, TABLE_BASE, check_merge, checked, read_translation, sha,
)
from halloween_d import POSTIMAGES as FINAL_OUTPUTS
from pause_menu_owner import DISPATCH_COUNT as PAUSE_DISPATCH_COUNT
from pause_menu_owner import OLD_BODY_SHA as PAUSE_BODIES, POSTIMAGES as PAUSE_OUTPUTS
from seaside_owner import POSTIMAGES as SEASIDE_OUTPUTS, OLD_OWNER

TOOLS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(TOOLS / "pal_seed"), str(TOOLS / "host_release"), str(TOOLS.parent / "release")]
from file_access import retry_locked
from pal_hud_anchors import BODY_NAME as PAL_HUD_BODY, apply_pal_hud_anchors
from prepare_runtime_overrides import REVIEWED, transform


WHITE_BOSS = Path(__file__).with_name("white_boss.json")
STUDIO_F = Path(__file__).with_name("studio_f.json")
LATE_BOSSES = Path(__file__).with_name("late_bosses.json")
VU0_COLUMNS = Path(__file__).with_name("vu0_columns.json")


class Vu0Columns:
    """Admit the VU0 column helper only in the pinned files, checked before each file is written."""

    def __init__(self, manifest_path=VU0_COLUMNS):
        manifest = json.loads(manifest_path.read_bytes())
        if manifest.get("schema") != "ae3-vu0-columns-1":
            raise ValueError("Unsupported VU0 column manifest")
        self.files = manifest["files"]
        self.helper = manifest["helper"].encode("ascii")
        self.call = manifest["call"].encode("ascii")
        if not self.call.startswith(self.helper):
            raise ValueError("Unsupported VU0 column manifest")
        self.seen = set()
        self.columns = 0

    def check(self, name, raw, digest):
        entry = self.files.get(name)
        if self.helper not in raw:
            if entry is not None:
                raise ValueError(f"A checked VU0 column source lacks its columns: {name}")
            return
        if entry is None:
            raise ValueError(f"Unexpected VU0 column helper in {name}")
        count = raw.count(self.call)
        if name in self.seen or digest != entry["postimage"] or count != len(entry["column_pcs"]):
            raise ValueError(f"The VU0 column source does not match its reviewed hash: {name}")
        self.seen.add(name)
        self.columns += count

    def finish(self):
        if self.seen != self.files.keys():
            raise ValueError("A checked VU0 column source is missing")
        return self.columns


def publish_sources(stage, output):
    original = stage.lstat()

    def rename_ready():
        if os.path.lexists(output):
            raise FileExistsError(output)
        if not os.path.samestat(original, stage.lstat()):
            raise ValueError(f"Staging directory changed: {stage}")
        stage.rename(output)

    # A scanner may briefly hold the completed tree open on Windows.
    retry_locked(rename_ready)


def verify_merge(path, expected):
    report = json.loads(path.read_bytes())
    if not report["complete"] or report["computed_hashes"] != expected:
        raise ValueError(f"Expected a verified merge report: {path}")
    files = {name: (path.parent / name).read_bytes() for name in expected}
    if {name: sha(raw) for name, raw in files.items()} != expected:
        raise ValueError(f"Merged files differ from their report: {path}")
    return files


def merge_campaign_group(files, source_dir, existing_bodies, manifest_path):
    """Add a checked group of local bodies to the exact preceding EE dispatch table."""
    manifest = json.loads(manifest_path.read_bytes())
    group = manifest_path.stem
    header_name = "ps2_recompiled_functions.h"
    registry_name = "register_functions.cpp"
    updates = {name: files[name] for name in manifest["preimages"]}
    if {name: sha(raw) for name, raw in updates.items()} != manifest["preimages"]:
        raise ValueError(f"{group} requires its checked preceding PAL registry and header")
    dispatch = manifest["dispatch"]
    replaced = set(manifest.get("replace", ()))
    if dispatch.keys() & existing_bodies != replaced or not replaced <= updates.keys():
        raise ValueError(f"{group} has an unexpected source owner")
    for name in dispatch:
        path = source_dir / name
        if path.resolve(strict=True).parent != source_dir:
            raise ValueError(f"Source is outside the local {group} directory: {name}")
        updates[name] = path.read_bytes()

    registry = updates[registry_name]
    original = {int(pc, 16): symbol.decode("ascii") for _, symbol, pc in REGISTRY_ROW.findall(registry)}
    expected = {int(pc, 16): Path(name).stem for name, addresses in dispatch.items() for pc in addresses}
    overlap = expected.keys() & original.keys()
    new = {pc: symbol for pc, symbol in expected.items() if pc not in overlap}
    base = 0x100000
    registry_anchor = b"    GeneratedFunctionTableInitializer() {\r\n"
    if (TABLE_BASE.findall(registry) != [b"0x100000"] or registry.count(registry_anchor) != 1
            or len(expected) != sum(map(len, dispatch.values()))
            or any(original[pc] != expected[pc] or expected[pc] + ".cpp" not in replaced for pc in overlap)):
        raise ValueError(f"{group} dispatch addresses overlap or have an invalid registry anchor")
    entries = b"".join(f"        g_ps2RecompiledFunctionTable[{(pc - base) // 4}] = "
                       f"{symbol}; // 0x{pc:x}\r\n".encode("ascii") for pc, symbol in sorted(new.items()))
    updates[registry_name] = registry.replace(registry_anchor, registry_anchor + entries, 1)

    header = updates[header_name]
    header_anchor = b"#endif // PS2_RECOMPILED_FUNCTIONS_H"
    if header.count(header_anchor) != 1:
        raise ValueError(f"The {group} declaration anchor is missing")
    declarations = b"".join(f"void {Path(name).stem}(uint8_t*, R5900Context*, PS2Runtime*);\r\n".encode("ascii")
                            for name in sorted(dispatch.keys() - replaced))
    updates[header_name] = header.replace(header_anchor, declarations + header_anchor, 1)
    if {name: sha(raw) for name, raw in updates.items()} != manifest["postimages"]:
        raise ValueError(f"The {group} sources or merged dispatch do not match the reviewed hashes")
    return updates, len(dispatch) - len(replaced), len(new)


def merge_white_boss(files, source_dir, existing_bodies):
    return merge_campaign_group(files, source_dir, existing_bodies, WHITE_BOSS)


def assemble(base_path, delta_paths, seaside_path, final_path, output, *, pause_menu_path=None,
             white_boss_path=None, studio_f_path=None, late_bosses_path=None, pal_hud_anchors=False):
    batches = json.loads(MANIFEST.read_bytes())
    if len(delta_paths) != len(COHORTS):
        raise ValueError("Supply the five EE translations in order: 7, 8, 9, 12, catch")
    check_merge(base_path, delta_paths, batches)
    base = read_translation(base_path, 25_440, BASE_MAP)
    base_bodies = {name for name in base["outputs"] if name.endswith(".cpp")
                   and name != "register_functions.cpp"}
    if (len(base_bodies) != 25_440 or len({name.casefold() for name in base_bodies}) != len(base_bodies)
            or any(not re.fullmatch(r"[a-zA-Z0-9_]+\.cpp", name) for name in base_bodies)):
        raise ValueError("Unexpected PAL seed filename or source count")
    base_bodies.remove(OLD_OWNER.decode() + ".cpp")
    overrides = {f"FUN_{entry:08x}_0x{entry:x}.cpp": (entry, before, after)
                 for entry, (before, after) in REVIEWED.items()}
    if not overrides.keys() <= base_bodies:
        raise ValueError("A required runtime override is missing in the seed")
    if pal_hud_anchors and PAL_HUD_BODY not in base_bodies:
        raise ValueError("The PAL HUD draw routine is missing from the seed")

    late_bodies = {}
    for label, path in zip(COHORTS, delta_paths, strict=True):
        batch = batches[label]
        rows = batch["bodies"]
        report = read_translation(path, 144 + len(rows), batch["context_map_sha256"])
        for row in rows:
            pc = int(row["entry"], 16)
            name = f"FUN_{pc:08x}_0x{pc:x}.cpp"
            body = checked(report, path, name)
            if name in late_bodies or sha(body) != row["cpp_sha256"]:
                raise ValueError(f"Unexpected late body: {name}")
            late_bodies[name] = body
    seaside_files = verify_merge(seaside_path, SEASIDE_OUTPUTS)
    final_files = verify_merge(final_path, FINAL_OUTPUTS)
    merged = {name: raw for name, raw in seaside_files.items()
              if name not in final_files}
    if len(merged) != 1 or (base_bodies & (merged.keys() | late_bodies.keys() | final_files.keys())
                            or late_bodies.keys() & (merged.keys() | final_files.keys())):
        raise ValueError("The reviewed source groups overlap or omit the Seaside owner")
    late_bodies.update(merged)
    late_bodies.update(final_files)
    dispatch_count = 387_916
    function_count = 25_475
    if pause_menu_path is not None:
        if not PAUSE_BODIES.keys() <= base_bodies:
            raise ValueError("A gadget-menu owner is missing from the seed")
        base_bodies.difference_update(PAUSE_BODIES)
        late_bodies.update(verify_merge(pause_menu_path, PAUSE_OUTPUTS))
        dispatch_count = PAUSE_DISPATCH_COUNT
    for source_dir, manifest_path in ((white_boss_path, WHITE_BOSS), (studio_f_path, STUDIO_F)):
        if source_dir is None:
            continue
        changes, bodies, addresses = merge_campaign_group(late_bodies, source_dir,
                                                          base_bodies | late_bodies.keys(), manifest_path)
        late_bodies.update(changes)
        function_count += bodies
        dispatch_count += addresses

    if late_bosses_path is not None:
        replaced = set(json.loads(LATE_BOSSES.read_bytes())["replace"])
        if not replaced <= base_bodies:
            raise ValueError("A late boss owner is missing from the preceding source set")
        originals = {name: checked(base, base_path, name) for name in replaced}
        changes, bodies, addresses = merge_campaign_group(late_bodies | originals, late_bosses_path,
                                                          base_bodies | late_bodies.keys(), LATE_BOSSES)
        base_bodies.difference_update(replaced)
        late_bodies.update(changes)
        function_count += bodies
        dispatch_count += addresses

    if output.exists():
        raise FileExistsError(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".ee-sources-", dir=output.parent) as temp:
        stage = Path(temp) / "ready"
        generated = stage / "generated"
        generated.mkdir(parents=True)
        inventory = {}
        columns = Vu0Columns()
        for name in sorted(base_bodies):
            raw = checked(base, base_path, name)
            if name in overrides:
                entry, before, after = overrides[name]
                if sha(raw) != before:
                    raise ValueError(f"Unexpected override input: {name}")
                raw = transform(entry, raw)
                if sha(raw) != after:
                    raise ValueError(f"Unexpected override output: {name}")
            if pal_hud_anchors and name == PAL_HUD_BODY:
                raw = apply_pal_hud_anchors(raw)
            digest = sha(raw)
            columns.check(name, raw, digest)
            (generated / name).write_bytes(raw)
            inventory[name] = dict(bytes=len(raw), sha256=digest)
        for name, raw in sorted(late_bodies.items()):
            digest = sha(raw)
            columns.check(name, raw, digest)
            (generated / name).write_bytes(raw)
            inventory[name] = dict(bytes=len(raw), sha256=digest)
        if len(inventory) != function_count + 3:
            raise ValueError("Incorrect final EE source count")
        column_count = columns.finish()
        (stage / "report.json").write_text(json.dumps({
            "complete": True,
            "generated_functions": function_count,
            "dispatch_addresses": dispatch_count,
            "vu0_column_files": len(columns.seen),
            "vu0_columns": column_count,
            "source_files": inventory,
        }, indent=2) + "\n", encoding="utf-8", newline="\n")
        publish_sources(stage, output)
    print(f"Assembled {len(inventory)} checked sources and headers under {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, default=Path.cwd())
    parser.add_argument("--base-translation", type=Path, required=True)
    parser.add_argument("--delta-translation", type=Path, action="append", required=True)
    parser.add_argument("--seaside-merge", type=Path, required=True)
    parser.add_argument("--final-merge", type=Path, required=True)
    parser.add_argument("--pause-menu-merge", type=Path, help="Apply the checked PAL gadget-menu owners and registry")
    parser.add_argument("--white-boss-sources", type=Path, help="Directory under local/ with the five checked boss sources")
    parser.add_argument("--studio-f-sources", type=Path, help="Directory under local/ with the checked Studio F entry")
    parser.add_argument("--late-bosses-sources", type=Path, help="Directory under local/ with the checked Tomuki and Specter boss entries")
    parser.add_argument("--pal-hud-anchors", action="store_true", help="Apply the checked PAL widescreen HUD anchors")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    local = (args.project_root / "local").resolve()
    output = args.output.resolve()
    if output == local or not output.is_relative_to(local):
        parser.error("Choose a new output directory under this checkout's local/")
    white_boss = args.white_boss_sources.resolve() if args.white_boss_sources else None
    if white_boss is not None and (not args.pause_menu_merge or not white_boss.is_relative_to(local)):
        parser.error("--white-boss-sources needs --pause-menu-merge and a source directory under local/")
    studio_f = args.studio_f_sources.resolve() if args.studio_f_sources else None
    if studio_f is not None and (white_boss is None or not studio_f.is_relative_to(local)):
        parser.error("--studio-f-sources needs --white-boss-sources and a source directory under local/")
    late_bosses = args.late_bosses_sources.resolve() if args.late_bosses_sources else None
    if late_bosses is not None and (studio_f is None or not late_bosses.is_relative_to(local)):
        parser.error("--late-bosses-sources needs --studio-f-sources and a source directory under local/")
    try:
        assemble(args.base_translation.resolve(), [p.resolve() for p in args.delta_translation],
                 args.seaside_merge.resolve(), args.final_merge.resolve(), output,
                 pause_menu_path=args.pause_menu_merge.resolve() if args.pause_menu_merge else None,
                 white_boss_path=white_boss, studio_f_path=studio_f, late_bosses_path=late_bosses,
                 pal_hud_anchors=args.pal_hud_anchors)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
