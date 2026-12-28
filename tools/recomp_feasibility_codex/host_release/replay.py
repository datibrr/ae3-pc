"""Replay the consolidated PS2Recomp runtime and the portable host patches."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import subprocess
import tarfile
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent


def fingerprint(data):
    return dict(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())


def check(data, expected, label):
    if fingerprint(data) != {key: expected[key] for key in ("bytes", "sha256")}:
        raise ValueError(f"Unerwarteter Quellstand: {label}")


def unpack_upstream(upstream, commit, count, source_stamp, output, environment):
    actual = subprocess.check_output(["git", "-C", str(upstream), "rev-parse", "--verify", commit + "^{commit}"],
                                     env=environment, text=True).strip()
    if actual != commit:
        raise ValueError(f"Unerwartete Upstream-Revision: {actual}")
    archive = subprocess.check_output(["git", "-C", str(upstream), "archive", "--format=tar", commit], env=environment)
    files = {}
    with tarfile.open(fileobj=io.BytesIO(archive)) as source:
        for member in source:
            key = PurePosixPath(member.name)
            path = output.joinpath(*key.parts).resolve()
            if key.is_absolute() or ".." in key.parts or ":" in member.name or not path.is_relative_to(output):
                raise ValueError(f"Ungültiger Archivpfad: {member.name}")
            if member.isdir():
                continue
            if not member.isfile():
                raise ValueError(f"Unerwarteter Archivtyp: {member.name}")
            data = source.extractfile(member).read()
            files[key.as_posix()] = fingerprint(data)
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open("xb") as stream:
                stream.write(data)
    stamp = fingerprint(json.dumps(files, sort_keys=True, separators=(",", ":")).encode())["sha256"]
    if len(files) != count or stamp != source_stamp:
        raise ValueError("Die archivierten PS2Recomp-Quellen weichen vom gepinnten Stand ab")


def apply(row, patch, output, environment, options=()):
    check(patch.read_bytes(), row, patch)
    command = ["git", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "-c", "core.longpaths=true",
               "apply", "--whitespace=nowarn", *options]
    subprocess.run([*command, "--check", str(patch)], cwd=output, env=environment, check=True)
    subprocess.run([*command, str(patch)], cwd=output, env=environment, check=True)


def restore_compile_include(data, old, relative, reference_root):
    old = old.encode()
    new = f'#include "{(reference_root / relative).resolve().as_posix()}"'.encode()
    if data.count(old) != 1:
        raise ValueError(f"Eindeutiges Include fehlt: {old.decode()}")
    return data.replace(old, new, 1)


def replay(upstream, base_patches, output, reference=None, reference_root=None, *,
           mapped_controller=False, without_static_vu1=False):
    manifest = json.loads((HERE / "manifest.json").read_text(encoding="utf-8"))
    environment = dict(os.environ, GIT_NO_LAZY_FETCH="1", GIT_TERMINAL_PROMPT="0")
    unpack_upstream(upstream, manifest["upstream_commit"], manifest["base_files"],
                    manifest["base_files_sha256"], output, environment)
    environment["GIT_CEILING_DIRECTORIES"] = str(output.parent)
    base_form13 = manifest["form13_source_base"]
    form13_source_required = False
    for row in manifest["claude2_layers"]:
        patch = base_patches / Path(row["path"]).name if base_patches else HERE / row["path"]
        if row["path"] == base_form13["patch"] and fingerprint(patch.read_bytes())["sha256"] == base_form13["sha256"]:
            apply(base_form13, patch, output, environment)
            form13_source_required = True
        else:
            apply(row, patch, output, environment)
    if form13_source_required and (output / base_form13["regenerate"]).exists():
        raise ValueError("The Form13 source variant must be generated from the PAL ELF")
    for name, row in manifest["preimages"].items():
        check((output / name).read_bytes(), row, name)
    for row in manifest["host_patches"]:
        apply(row, HERE / row["path"], output, environment)

    verified = {}
    for name, expected in manifest["postimages"].items():
        path = output / name
        data = path.read_bytes()
        check(data, expected, name)
        verified[name] = dict(portable=expected)
        if path.name == "ps2_runtime.cpp":
            for include in manifest["normalized_includes"]:
                target = (path.parent / include["portable"].split('"')[1]).resolve(strict=True)
                if not target.is_relative_to(output):
                    raise ValueError(f"Relatives Runtime-Include verlässt den Quellbaum: {target}")
                check(target.read_bytes(), include["dependency"], target)
        if reference and (name in reference["postimages"] or not expected.get("historical_reference_optional", False)):
            row = reference["postimages"][name]
            if Path(name).name == "ps2_runtime.cpp":
                for include in reference["normalized_includes"]:
                    data = restore_compile_include(data, include["portable"], include["compiled_relative"], reference_root)
            if binding := row.get("scratch_include_rebind"):
                data = restore_compile_include(data, binding["from"], binding["compiled_relative"], reference_root)
            check(data, row["compiled"], row["compiled"]["path"])
            verified[name]["compiled_source_sha256"] = row["compiled"]["sha256"]
    dll_path_sources = manifest["dll_path_sources"]
    for name, row in dll_path_sources.items():
        check((output / name).read_bytes(), row, name)
    optional_sources = {}
    variants = ((mapped_controller, "mapped_controller"), (without_static_vu1, "without_static_vu1"))
    for enabled, variant in variants:
        if enabled:
            row = manifest[variant + "_patch"]
            apply(row, HERE / row["path"], output, environment)
            sources = manifest[variant + "_sources"]
            for name, stamp in sources.items():
                check((output / name).read_bytes(), stamp, name)
            optional_sources[variant] = sources

    raw8 = manifest["raw8_host"]
    for name, stamp in raw8["preimages"].items():
        check((output / name).read_bytes(), stamp, name)
    patch = raw8["patch"]
    apply(patch, HERE / patch["path"], output, environment)
    header = (output / raw8["header_projection"]["source"]).read_bytes()
    for name in raw8["header_projection"]["targets"]:
        (output / name).write_bytes(header)
    for name, stamp in raw8["sources"].items():
        check((output / name).read_bytes(), stamp, name)

    scratchpad = manifest["scratchpad_direct"]
    stamps = scratchpad["mapped" if mapped_controller else "default"]
    target = output / scratchpad["source"]
    check(target.read_bytes(), stamps["before"], target)
    patch = scratchpad["patch"]
    apply(patch, HERE / patch["path"], output, environment)
    check(target.read_bytes(), stamps["after"], target)

    dma = manifest["dma_root_pages"]
    target = output / dma["source"]
    check(target.read_bytes(), manifest["postimages"][dma["source"]], target)
    patch = dma["patch"]
    apply(patch, HERE / patch["path"], output, environment)
    check(target.read_bytes(), dma["after"], target)
    dma_returns = manifest["dma_return_pages"]
    patch = dma_returns["patch"]
    apply(patch, HERE / patch["path"], output, environment)
    check(target.read_bytes(), dma_returns["after"], target)

    scheduler_cache = manifest["scheduler_current_thread"]
    target = output / scheduler_cache["source"]
    check(target.read_bytes(), scheduler_cache["before"], target)
    patch = scheduler_cache["patch"]
    apply(patch, HERE / patch["path"], output, environment)
    check(target.read_bytes(), scheduler_cache["after"], target)

    clean_form13_sources = {}
    if without_static_vu1:
        clean_form13 = manifest["form13_clean_entry"]
        name = clean_form13["source"]
        target = output / name
        check(target.read_bytes(), optional_sources["without_static_vu1"][name], target)
        patch = clean_form13["patch"]
        directory = PurePosixPath(name).parent.as_posix()
        apply(patch, HERE / patch["path"], output, environment,
              options=("--no-index", f"--directory={directory}", f"--include={name}"))
        check(target.read_bytes(), clean_form13["after"], target)
        clean_form13_sources[name] = clean_form13["after"]

    direct_form13_sources = {}
    menu_cpu_sources = {}
    form13_clean_guard_sources = {}
    controller_slot_sources = {}
    input_binding_sources = {}
    launcher_pause_sources = {}
    live_input_sources = {}
    display_sources = {}
    display_correction_sources = {}
    native_elf_path_sources = {}
    native_gs_path_sources = {}
    native_disc_path_sources = {}
    background_controller_sources = {}
    vu1_return_sources = {}
    path2_local_copy_sources = {}
    if mapped_controller and without_static_vu1:
        direct = manifest["form13_direct_entry"]
        name = scratchpad["source"]
        target = output / name
        check(target.read_bytes(), stamps["after"], target)
        patch = direct["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        check(target.read_bytes(), direct["after"], target)
        direct_form13_sources[name] = direct["after"]

        menu_cpu = manifest["menu_cpu_bundle"]
        patch = menu_cpu["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        check(target.read_bytes(), menu_cpu["after"], target)
        menu_cpu_sources[name] = menu_cpu["after"]

        form13_clean_guard = manifest["form13_clean_guard"]
        patch = form13_clean_guard["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        check(target.read_bytes(), form13_clean_guard["after"], target)
        form13_clean_guard_sources[name] = form13_clean_guard["after"]

        controller_slot = manifest["controller_slot"]
        patch = controller_slot["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        check(target.read_bytes(), controller_slot["after"], target)
        controller_slot_sources[name] = controller_slot["after"]

        input_bindings = manifest["input_bindings"]
        patch = input_bindings["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        input_binding_sources = input_bindings["after"]
        for source_name, sources in input_binding_sources.items():
            target = output / source_name
            check(target.read_bytes(), sources, target)

        launcher_pause = manifest["launcher_pause"]
        patch = launcher_pause["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        target = output / launcher_pause["source"]
        check(target.read_bytes(), launcher_pause["after"], target)
        launcher_pause_sources[launcher_pause["source"]] = launcher_pause["after"]

        live_input = manifest["live_input"]
        patch = live_input["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        target = output / live_input["source"]
        check(target.read_bytes(), live_input["after"], target)
        live_input_sources[live_input["source"]] = live_input["after"]

        display = manifest["host_display"]
        patch = display["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        target = output / display["source"]
        check(target.read_bytes(), display["after"], target)
        display_sources[display["source"]] = display["after"]

        local_copy = manifest["path2_local_copy"]
        for name, row in local_copy["before"].items():
            check((output / name).read_bytes(), row, name)
        patch = local_copy["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        for name, row in local_copy["after"].items():
            check((output / name).read_bytes(), row, name)
        path2_local_copy_sources = local_copy["after"]

        corrections = manifest["host_display_corrections"]
        target = output / corrections["source"]
        check(target.read_bytes(), corrections["before"], target)
        patch = corrections["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        check(target.read_bytes(), corrections["after"], target)
        display_correction_sources[corrections["source"]] = corrections["after"]

        native_elf_paths = manifest["native_elf_paths"]
        for name, stamp in native_elf_paths["before"].items():
            check((output / name).read_bytes(), stamp, name)
        patch = native_elf_paths["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        projection = native_elf_paths["header_projection"]
        header = (output / projection["source"]).read_bytes()
        for name in projection["targets"]:
            (output / name).write_bytes(header)
        native_elf_path_sources = native_elf_paths["after"]
        for name, stamp in native_elf_path_sources.items():
            check((output / name).read_bytes(), stamp, name)

        native_gs_paths = manifest["native_gs_paths"]
        target = output / native_gs_paths["source"]
        check(target.read_bytes(), native_gs_paths["before"], target)
        patch = native_gs_paths["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        check(target.read_bytes(), native_gs_paths["after"], target)
        native_gs_path_sources[native_gs_paths["source"]] = native_gs_paths["after"]

        native_disc_paths = manifest["native_disc_paths"]
        for name, stamp in native_disc_paths["before"].items():
            check((output / name).read_bytes(), stamp, name)
        patch = native_disc_paths["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        native_disc_path_sources = native_disc_paths["after"]
        for name, stamp in native_disc_path_sources.items():
            check((output / name).read_bytes(), stamp, name)

        controller = manifest["background_controller"]
        for name, stamp in controller["before"].items():
            check((output / name).read_bytes(), stamp, name)
        patch = controller["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        background_controller_sources = controller["after"]
        for name, stamp in background_controller_sources.items():
            check((output / name).read_bytes(), stamp, name)

        vu1_return = manifest["vu1_return"]
        for name, stamp in vu1_return["before"].items():
            check((output / name).read_bytes(), stamp, name)
        patch = vu1_return["patch"]
        apply(patch, HERE / patch["path"], output, environment)
        vu1_return_sources = vu1_return["after"]
        for name, stamp in vu1_return_sources.items():
            check((output / name).read_bytes(), stamp, name)

    tty = manifest["release_deci2_tty"]
    target = output / tty["source"]
    check(target.read_bytes(), tty["before"], target)
    patch = tty["patch"]
    apply(patch, HERE / patch["path"], output, environment)
    check(target.read_bytes(), tty["after"], target)
    tty_sources = {tty["source"]: tty["after"]}

    layers = (len(manifest["claude2_layers"]) + len(manifest["host_patches"]) + len(optional_sources)
              + 5 + bool(clean_form13_sources) + bool(direct_form13_sources) + bool(menu_cpu_sources)
              + bool(form13_clean_guard_sources) + bool(controller_slot_sources) + bool(input_binding_sources)
              + bool(launcher_pause_sources) + bool(live_input_sources) + bool(display_sources)
              + bool(path2_local_copy_sources) + bool(display_correction_sources)
              + bool(native_elf_path_sources) + bool(native_gs_path_sources)
              + bool(native_disc_path_sources) + bool(background_controller_sources) + bool(vu1_return_sources)
              + bool(tty_sources))
    result = dict(complete=True, layers=layers, verified=verified, dll_path_sources=dll_path_sources,
                  raw8_host_sources=raw8["sources"],
                  scratchpad_direct={scratchpad["source"]: stamps["after"]},
                  dma_root_pages_sources={dma["source"]: dma["after"]},
                  dma_return_pages_sources={dma["source"]: dma_returns["after"]},
                  scheduler_current_thread_sources={scheduler_cache["source"]: scheduler_cache["after"]},
                  mapped_controller_sources=optional_sources.get("mapped_controller", {}),
                  without_static_vu1_sources=optional_sources.get("without_static_vu1", {}),
                  form13_clean_entry_sources=clean_form13_sources,
                  form13_direct_entry_sources=direct_form13_sources,
                  menu_cpu_bundle_sources=menu_cpu_sources,
                  form13_clean_guard_sources=form13_clean_guard_sources,
                  controller_slot_sources=controller_slot_sources,
                  input_binding_sources=input_binding_sources,
                  launcher_pause_sources=launcher_pause_sources,
                  live_input_sources=live_input_sources,
                  display_sources=display_sources,
                  display_correction_sources=display_correction_sources,
                  native_elf_path_sources=native_elf_path_sources,
                  native_gs_path_sources=native_gs_path_sources,
                  native_disc_path_sources=native_disc_path_sources,
                  path2_local_copy_sources=path2_local_copy_sources,
                  background_controller_sources=background_controller_sources,
                  vu1_return_sources=vu1_return_sources,
                  tty_sources=tty_sources,
                  vu1_core_definition=manifest["without_static_vu1_definition"] if without_static_vu1 else None,
                  regenerate_form13=base_form13["regenerate"] if form13_source_required else None,
                  local_compile_pins_checked=reference is not None,
                  compiled=False, game_links=0, guest_runs=0)
    (output / "verification.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
    return len(set(verified) | set(dll_path_sources) | set(raw8["sources"])
               | {name for sources in optional_sources.values() for name in sources})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--upstream", type=Path, required=True, help="Local PS2Recomp Git checkout with the pinned commit")
    parser.add_argument("--base-patches", type=Path, help="Local directory with both base patch files, default is base/ beside this script")
    parser.add_argument("--out", type=Path, required=True, help="New output directory")
    parser.add_argument("--mapped-controller", action="store_true",
                        help="Apply the optional mapped-controller selection used by the hotplug preview")
    parser.add_argument("--without-static-vu1", action="store_true",
                        help="Prepare the VU1 Core that can be built without the private static blocks")
    parser.add_argument("--reference", type=Path, help="Optional private compiled-source hash comparison")
    parser.add_argument("--reference-root", type=Path, help="Original worktree for restoring its historic include bindings")
    options = parser.parse_args()
    if (options.reference is None) != (options.reference_root is None):
        parser.error("--reference und --reference-root werden gemeinsam angegeben")
    upstream = options.upstream.resolve(strict=True)
    base_patches = options.base_patches.resolve(strict=True) if options.base_patches else None
    reference = json.loads(options.reference.read_text(encoding="utf-8")) if options.reference else None
    reference_root = options.reference_root.resolve(strict=True) if options.reference_root else None
    output = options.out.resolve()
    local = (HERE.parents[2] / "local").resolve()
    if output == local or not output.is_relative_to(local) or output.is_relative_to(upstream):
        parser.error("--out braucht einen neuen Ordner unter local/ außerhalb des Upstreams")
    if output.exists():
        parser.error(f"Ausgabeordner existiert: {output}")
    try:
        with TemporaryDirectory(prefix="ae3-host-", dir=output.parent) as temp:
            stage = Path(temp) / "source"
            stage.mkdir()
            count = replay(upstream, base_patches, stage, reference, reference_root,
                           mapped_controller=options.mapped_controller, without_static_vu1=options.without_static_vu1)
            stage.rename(output)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(2, f"{error}\n")
    print(f"Geprüft: {count} portable Host-Quelldateien. {output}")
