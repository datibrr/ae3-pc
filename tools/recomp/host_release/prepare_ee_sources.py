"""Prepare the PAL EE compiler inputs with a freshly built local recompiler."""

import argparse
from hashlib import file_digest, sha256
import json
from pathlib import Path
import shutil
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
            sys.executable, "-B", str(TOOLS / script), *map(str, args)]})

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
    add("assembly-before-pause", "pal_first_delta/assemble_ee_sources.py", *assembly,
        "--output", output / "before-pause")
    add("pause-map", "pal_first_delta/pause_menu_owner.py", "--project-root", PROJECT,
        "--output", output / "pause-map", "prepare", "--elf", local_elf)
    translate("pause-translation", "pause-map", "pause")
    add("pause-merge", "pal_first_delta/pause_menu_owner.py", "--project-root", PROJECT,
        "--output", output / "pause-merge", "merge", "--assembled", output / "before-pause/generated",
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


def prepare(source, upstream, dependencies, output, plan_only, *, disc_image=False, prebuilt=None,
            pal_hud_anchors=False):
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
    for step in plan["steps"]:
        log = output / f"{step['name']}.log"
        print(f"Preparing {step['name']}", flush=True)
        with log.open("xb") as stream:
            process = subprocess.run(step["command"], cwd=PROJECT, stdout=stream, stderr=subprocess.STDOUT)
        if process.returncode:
            raise ValueError(f"{step['name']} exited with status {process.returncode}. See {log}")

    final_report = output / "final/report.json"
    verify_campaign_report(json.loads(final_report.read_bytes()))
    write_json(output / "result.json", {"complete": True, "plan_sha256": digest(output / "plan.json"),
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
                pal_hud_anchors=args.pal_hud_anchors)
    except ModuleNotFoundError as error:
        if error.name != "pycdlib":
            raise
        parser.exit(2, "Install the local Python dependencies with python -m pip install -r requirements.txt\n")
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
