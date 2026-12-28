"""Prepare the PAL EE compiler inputs with a freshly built local recompiler."""

import argparse
from hashlib import file_digest, sha256
import json
from pathlib import Path
import shutil
import stat
from tempfile import TemporaryDirectory
import subprocess
import sys


TOOLS = Path(__file__).resolve().parents[1]
PROJECT = TOOLS.parents[1]
LOCAL = PROJECT / "local"
CAMPAIGN_RECIPE = TOOLS / "pal_first_delta/late_bosses.json"
sys.path[:0] = [str(TOOLS), str(PROJECT / "tools")]
from translate import ELF_SHA256


COHORTS = ("7", "8", "9", "12", "catch")
TRANSLATION_FLAGS = (
    "--allow-strict-vu0-macro-guards",
    "--allow-strict-vu0-fmac-guards",
    "--allow-vu0-fmac-helper-calls",
    "--allow-vu0-rsqrt-helper-calls",
    "--allow-vu0-fdiv-helper-calls",
    "--allow-ee-fpu-helper-calls",
    "--allow-vu0-float-helper-calls",
    "--allow-vu0-fmac-column-calls",
)


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def verify_campaign_report(report):
    recipe = json.loads(CAMPAIGN_RECIPE.read_bytes())
    counts = recipe["assembly_counts"]
    sources = report.get("source_files", {})
    if (report.get("complete") is not True
            or any(report.get(name) != expected for name, expected in counts.items())
            or any(sources.get(name, {}).get("sha256") != expected
                   for name, expected in recipe["postimages"].items())):
        raise ValueError("The prepared source tree does not match the checked PAL campaign input")


def prepare_plan(elf_sha256, upstream, dependencies, output, prebuilt=None, *, pal_hud_anchors=False):
    steps = []
    recompiler = output / "recompiler"
    admission = recompiler / "admission/build_adapter/build_report.json"
    cli_checks = recompiler / "cli_tests/report.json"
    translation_root = output / "disc-input"
    local_elf = translation_root / "local/game/SCES_536.42"

    def add(label, script, *args):
        steps.append({"name": label, "command": [
            sys.executable, "-B", "-X", "utf8", str(TOOLS / script), *map(str, args)]})

    def report(folder):
        return output / folder / "report.json"

    def translate(label, map_folder, destination):
        add(label, "translate_body_map.py", "--project-root", translation_root, "--map-report", report(map_folder),
            "--build-report", admission, "--test-report", cli_checks, "--output", output / destination,
            *TRANSLATION_FLAGS)

    if prebuilt is None:
        tool = ("--deps", dependencies, "--build-tool")
    else:
        tool = ("--prebuilt-tool", prebuilt[0], "--prebuilt-sha256", prebuilt[1])
    add("recompiler", "pal_recompiler/prepare_recompiler.py", "--project-root", PROJECT,
        "--upstream", upstream, *tool, "--output", recompiler)
    add("seed-map", "pal_seed/import_seed.py", "--project-root", PROJECT, "--elf", local_elf,
        "--output", output / "seed-map")
    translate("seed-translation", "seed-map", "seed")
    base = report("seed")
    deltas = []
    for cohort in COHORTS:
        map_folder, translation = f"map-{cohort}", f"delta-{cohort}"
        add(map_folder, "pal_first_delta/first_delta.py", "prepare", "--project-root", PROJECT,
            "--elf", local_elf, "--seed-report", report("seed-map"), "--cohort", cohort,
            "--output", output / map_folder)
        translate(translation, map_folder, translation)
        deltas.extend(("--delta-translation", report(translation)))

    add("seaside-map", "pal_first_delta/seaside_owner.py", "prepare", "--project-root", PROJECT,
        "--elf", local_elf, "--base-translation", base, "--catch-map-report", report("map-catch"),
        "--output", output / "seaside-map")
    translate("seaside-translation", "seaside-map", "seaside")
    add("seaside-merge", "pal_first_delta/seaside_owner.py", "merge", "--project-root", PROJECT,
        "--elf", local_elf, "--base-translation", base, "--seaside-translation", report("seaside"),
        "--output", output / "seaside-merge", *deltas)
    seaside_merge = report("seaside-merge")
    add("halloween-map", "pal_first_delta/halloween_d.py", "prepare", "--project-root", PROJECT,
        "--elf", local_elf, "--seaside-merge", seaside_merge, "--seaside-map-report", report("seaside-map"),
        "--output", output / "halloween-map")
    translate("halloween-translation", "halloween-map", "halloween")
    add("halloween-merge", "pal_first_delta/halloween_d.py", "merge", "--project-root", PROJECT,
        "--seaside-merge", seaside_merge, "--translation", report("halloween"),
        "--output", output / "halloween-merge")

    assembly = ("--project-root", PROJECT, "--base-translation", base, "--seaside-merge", seaside_merge,
                "--final-merge", report("halloween-merge"), *deltas)
    add("pause-map", "pal_first_delta/pause_menu_owner.py", "--project-root", PROJECT,
        "--output", output / "pause-map", "prepare", "--elf", local_elf)
    translate("pause-translation", "pause-map", "pause")
    add("pause-merge", "pal_first_delta/pause_menu_owner.py", "--project-root", PROJECT,
        "--output", output / "pause-merge", "merge", "--base-translation", base,
        "--preceding-merge", report("halloween-merge"),
        "--translation", report("pause"), "--mapping-report", report("pause-map"))

    late = output / "white-studio"
    add("late-campaign", "pal_first_delta/translate_white_boss.py",
        "--elf", local_elf, "--recompiler", recompiler / "build/ps2xRecomp/ps2_recomp.exe",
        "--shared-owner-map", output / "seaside-map/functions.csv", "--studio-f",
        "--late-bosses-owner-map", output / "pause-map/functions.csv", "--output", late)
    add("final-assembly", "pal_first_delta/assemble_ee_sources.py", *assembly,
        "--pause-menu-merge", report("pause-merge"), "--white-boss-sources", late / "sources",
        "--studio-f-sources", late / "sources", "--late-bosses-sources", late / "sources",
        "--output", output / "final",
        *(("--pal-hud-anchors",) if pal_hud_anchors else ()))
    return {"elf_sha256": elf_sha256, "local_elf": str(local_elf), "steps": steps,
            "compiler_input": str(output / "final/generated")}


def write_json(path, value):
    with path.open("x", encoding="utf-8") as stream:
        json.dump(value, stream, indent=2)
        stream.write("\n")


def read_iso_executable(iso):
    from import_disc import pycdlib, read_pal_boot
    from pycdlib.pycdlibexception import PyCdlibException

    if iso.suffix.casefold() != ".iso" or not iso.is_file():
        raise ValueError("Bitte ein ISO-Abbild der europäischen Disc SCES-53642 auf einem lokalen Laufwerk wählen.")
    try:
        with iso.open("rb") as stream:
            disc = pycdlib.PyCdlib()
            disc.open_fp(stream)
            try:
                return read_pal_boot(disc)[1]
            finally:
                disc.close()
    except PyCdlibException as error:
        raise ValueError("Die ISO enthält keine lesbare europäische Disc SCES-53642. Bitte das Abbild der eigenen Europa-Disc wählen.") from error


# Never trust filenames, lengths or hashes until the exact PAL report matches.
ASSEMBLY = "9332da4e027407ef1ec8b649363e53968e5a39d4853ff81d5de9e100eea2b507"
REPORT_SIZE = 3733843
FILE_COUNT = 25513


class PreviousSourceError(ValueError):
    """The old build cannot supply an input. Regenerate from the verified disc."""


def checked_bytes(path, length, digest):
    try:
        info = path.lstat()
        if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_size != length
                or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
            raise PreviousSourceError(f"Unexpected previous file: {path.name}")
        with path.open("rb") as stream:
            raw = stream.read(length + 1)
    except OSError as exc:
        raise PreviousSourceError(f"Cannot read previous file: {path.name}") from exc
    if len(raw) != length or sha256(raw).hexdigest() != digest:
        raise PreviousSourceError(f"Previous file changed: {path.name}")
    return raw


def restore_final(output, name):
    work = output.parent
    prefix = work.name + ".abgebrochen-"
    suffix = name.removeprefix(prefix)
    if (output != LOCAL / "release-build/ee-sources" or suffix == name
            or not suffix.isascii() or not suffix.isdecimal()):
        raise PreviousSourceError("Invalid previous build")
    previous = work.with_name(name) / "ee-sources/final"
    generated = previous / "generated"
    try:
        if generated.resolve(strict=True) != generated:
            raise PreviousSourceError("Unexpected previous source path")
    except (OSError, RuntimeError) as exc:
        raise PreviousSourceError("No previous source folder") from exc
    report = checked_bytes(previous / "report.json", REPORT_SIZE, ASSEMBLY)
    files = json.loads(report)["source_files"]
    if len(files) != FILE_COUNT:
        raise PreviousSourceError("Incomplete source list")

    # Publish only a complete tree. Destination errors must reach the installer
    # instead of starting another translation onto the same failing volume.
    with TemporaryDirectory(dir=output, prefix="src-") as tmp:
        staging = Path(tmp) / "final"
        out = staging / "generated"
        out.mkdir(parents=True)
        for filename, spec in files.items():
            if Path(filename).name != filename or ":" in filename or not filename.endswith((".cpp", ".h")):
                raise PreviousSourceError("Invalid generated filename")
            raw = checked_bytes(generated / filename, spec["bytes"], spec["sha256"])
            with (out / filename).open("xb") as stream:
                stream.write(raw)
        with (staging / "report.json").open("xb") as stream:
            stream.write(report)
        staging.rename(output / "final")
    return len(files)


def prepare(source, upstream, dependencies, output, plan_only, *, disc_image=False, prebuilt=None,
            pal_hud_anchors=False, previous_build=None):
    if output == LOCAL.resolve() or not output.is_relative_to(LOCAL.resolve()):
        raise ValueError("Choose a fresh output directory under this checkout's local/")
    if output.exists():
        raise ValueError(f"Prepare into a new output directory: {output}")
    if not upstream.is_dir() or (prebuilt is None and not dependencies.is_dir()):
        raise ValueError("The recompiler and dependency checkouts must already be local")
    if prebuilt is not None and not prebuilt[0].is_file():
        raise ValueError(f"The prebuilt recompiler is missing: {prebuilt[0]}")
    executable = read_iso_executable(source) if disc_image else None
    elf_sha256 = sha256(executable).hexdigest() if disc_image else digest(source)
    if elf_sha256 != ELF_SHA256:
        raise ValueError("Das Spielprogramm auf dieser Disc stimmt nicht mit der unterstützten europäischen Version SCES-53642 überein. Andere Regionen und Versionen werden noch nicht unterstützt.")
    plan = prepare_plan(elf_sha256, upstream, dependencies, output, prebuilt, pal_hud_anchors=pal_hud_anchors)
    if plan_only:
        print(json.dumps(plan, indent=2))
        return

    output.mkdir(parents=True, exist_ok=False)
    write_json(output / "plan.json", plan)
    local_elf = Path(plan["local_elf"])
    local_elf.parent.mkdir(parents=True)
    if disc_image:
        local_elf.write_bytes(executable)
    else:
        shutil.copyfile(source, local_elf)
    if digest(local_elf) != ELF_SHA256:
        raise ValueError("The staged ELF changed while copying")
    reused = False
    for step in plan["steps"]:
        log = output / f"{step['name']}.log"
        print(f"Preparing {step['name']}", flush=True)
        with log.open("xb") as stream:
            process = subprocess.run(step["command"], cwd=PROJECT, stdout=stream, stderr=subprocess.STDOUT)
        if process.returncode:
            raise ValueError(f"{step['name']} exited with status {process.returncode}. See {log}")

        # Always check the current disc and prepare the current recompiler first.
        if (step["name"] == "recompiler" and previous_build and disc_image
                and prebuilt is not None and not pal_hud_anchors):
            try:
                count = restore_final(output, previous_build)
            except PreviousSourceError as error:
                print(f"{error}. Generating from the disc.", flush=True)
            else:
                print(f"Restored {count} verified sources.", flush=True)
                reused = True
                break

    final_report = output / "final/report.json"
    verify_campaign_report(json.loads(final_report.read_bytes()))
    write_json(output / "result.json", {"complete": True, "reused_sources": reused, "plan_sha256": digest(output / "plan.json"),
               "assembly_report_sha256": digest(final_report), "compiler_input": plan["compiler_input"]})
    print(f"Prepared compiler inputs in {plan['compiler_input']}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--iso", type=Path, help="Local ISO of the player's European SCES-53642 disc")
    source.add_argument("--elf", type=Path, help="Local SCES_536.42 already extracted from the player's disc")
    parser.add_argument("--upstream", type=Path, required=True, help="Pinned local PS2Recomp checkout")
    parser.add_argument("--deps", type=Path, help="Directory holding the five pinned local tool checkouts")
    parser.add_argument("--prebuilt-recompiler", type=Path,
                        help="Use this shipped ps2_recomp.exe instead of building it; replaces --deps")
    parser.add_argument("--prebuilt-recompiler-sha256", help="Pinned SHA-256 of --prebuilt-recompiler")
    parser.add_argument("--previous-build", help="Name of the parked installer build at this location")
    parser.add_argument("--out", type=Path, required=True, help="Fresh output directory under local/")
    parser.add_argument("--prepare-only", action="store_true", help="Print the input-checked command plan without building")
    parser.add_argument("--pal-hud-anchors", action="store_true", help="Apply the checked PAL widescreen HUD anchors")
    args = parser.parse_args()
    if (args.prebuilt_recompiler is None) != (args.prebuilt_recompiler_sha256 is None):
        parser.error("--prebuilt-recompiler and --prebuilt-recompiler-sha256 belong together")
    if (args.prebuilt_recompiler is None) == (args.deps is None):
        parser.error("Pass either --deps or --prebuilt-recompiler")
    try:
        prebuilt = None
        if args.prebuilt_recompiler is not None:
            prebuilt = (args.prebuilt_recompiler.resolve(strict=True), args.prebuilt_recompiler_sha256)
        prepare((args.iso or args.elf).resolve(strict=True), args.upstream.resolve(strict=True),
                args.deps.resolve(strict=True) if args.deps is not None else None, args.out.resolve(),
                args.prepare_only, disc_image=args.iso is not None, prebuilt=prebuilt,
                pal_hud_anchors=args.pal_hud_anchors, previous_build=args.previous_build)
    except ModuleNotFoundError as error:
        if error.name != "pycdlib":
            raise
        parser.exit(2, "Install the local Python dependencies with python -m pip install -r requirements.txt\n")
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
