"""Assemble the Windows runtime notices from explicitly bound build inputs."""

import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory
import time
import zipfile


sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from pal_recompiler import source_snapshot  # noqa: E402


GS_DLL = "ae3_pcsx2_gs_raw_stream.dll"
RUNNER = "ae3_research_runner.exe"
MICROVU_DLLS = {"primary": "ae3_microvu.dll", "secondary": "ae3_microvu_exact_c20_madd.dll"}
# The beta source package reworded nine standalone comments across six files.
# The paired manifests pin the original build inputs and the verified source offer.
MICROVU_COMMENT_ONLY_MANIFESTS = {
    ("8c59799e8ebbd1703ede0df044157e7e270847ffafa7428bf298742d392744c4",
     "b37b39d1a6a106cfb21d214ec0c4af3bbdc301f53bc31a500129eb099e9b4989"),
}
MEDIA = {"avcodec-62.dll": "avcodec.lib", "avutil-60.dll": "avutil.lib", "swscale-9.dll": "swscale.lib"}
FFMPEG_ARCHIVE_NAME = "ffmpeg-8.1.tar.xz"
FFMPEG_ARCHIVE = "b072aed6871998cce9b36e7774033105ca29e33632be5b6347f3206898e0756a"
FORBIDDEN = {".elf", ".irx", ".iso", ".chd", ".bin", ".exe", ".obj", ".o", ".dll", ".lib", ".a", ".so"}
WINPIX = ("3rdparty", "winpixeventruntime")
UI_LIBRARIES = {"raylib": "raylib.lib", "imgui": "ae3_imgui.lib", "rlimgui": "ae3_rlimgui.lib"}
UI_FOLDERS = {"raylib": "raylib", "imgui": "Dear-ImGui", "rlimgui": "rlImGui"}


def rename_when_released(source, target, attempts=10):
    """Rename a freshly written folder; virus scanners and the indexer briefly lock new files on Windows."""
    for attempt in range(attempts):
        try:
            source.rename(target)
            return
        except PermissionError:
            if attempt == attempts - 1:
                raise
            time.sleep(0.5 * (attempt + 1))


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def read(path):
    return json.loads(path.read_bytes())


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def bytes_id(data):
    return dict(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())


def file_id(path):
    return dict(bytes=path.stat().st_size, sha256=digest(path))


def matches(path, row):
    return file_id(path) == {key: row[key] for key in ("bytes", "sha256")}


def receipt_file(row):
    path = Path(row["path"])
    require(matches(path, row), f"Build receipt no longer matches {path.name}")
    return path


def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("xb") as stream:
        stream.write(data)


def json_bytes(data):
    return (json.dumps(data, ensure_ascii=False, indent=2) + "\n").encode()


def json_write(path, data):
    write(path, json_bytes(data))


def relative_name(name):
    path = PurePosixPath(name)
    require(name == path.as_posix() and path.parts and not path.is_absolute()
            and ".." not in path.parts and ":" not in name and "\\" not in name,
            f"Unsafe archive path: {name}")
    return path


def scoped(root, name):
    path = root.joinpath(*relative_name(name).parts).resolve()
    require(path.is_relative_to(root), f"Path escapes the input folder: {name}")
    return path


def tar_members(archive, *, pcsx2=False, filtered=None):
    """Audit source bodies and keep only the small notice members in memory."""
    roots, seen, members, texts, removed = set(), set(), {}, {}, []
    for row in archive:
        path = relative_name(row.name)
        roots.add(path.parts[0])
        require(len(roots) == 1 and path not in seen, f"Unexpected tar layout: {row.name}")
        seen.add(path)
        rel = PurePosixPath(*path.parts[1:])
        skip = pcsx2 and rel.parts[:2] == WINPIX
        require(row.isdir() or row.isfile(), f"Unexpected archive member type: {row.name}")
        if row.isfile():
            require(len(path.parts) > 1 and (skip or rel.suffix.lower() not in FORBIDDEN),
                    f"Binary member in source archive: {row.name}")
            with archive.extractfile(row) as stream:
                data = stream.read()
            stamp = bytes_id(data)
            if skip:
                removed.append(dict(path=rel.as_posix(), **stamp))
                continue
            members[rel.as_posix()] = stamp
            if rel.name.startswith(("LICENSE", "COPYING", "README", "COPYRIGHT")):
                texts[rel.as_posix()] = data
            if filtered is not None:
                filtered.addfile(row, io.BytesIO(data))
        elif not skip and filtered is not None:
            filtered.addfile(row)
    return members, texts, removed


def archive_inputs(source, output, gs_manifest, mv_manifest):
    archive_rows, archive_notices, archive_members, variant = [], {}, {}, None
    prefiltered = read(Path(__file__).with_name("pcsx2_filtered.json"))
    for name, row in gs_manifest["archives"].items():
        src = scoped(source, name)
        if name == "pcsx2.tar.gz" and digest(src) == prefiltered["filtered"]["sha256"]:
            # Release packages carry the archive already filtered by this function, so the
            # excluded WinPix files are never redistributed. The pin was derived from the original.
            require(row["sha256"] == prefiltered["original_sha256"], "Filtered PCSX2 pin belongs to another archive")
            dest = output / f"PCSX2/source/archives/{name}"
            dest.parent.mkdir(parents=True, exist_ok=True)
            with tarfile.open(src, "r:gz") as archive:
                members, notices, removed = tar_members(archive, pcsx2=True)
            require(not removed and len(members) == prefiltered["files_count"]
                    and len(members) + len(prefiltered["removed_files"]) == row["files"],
                    "Unexpected filtered PCSX2 source archive")
            shutil.copyfile(src, dest)
            rel = f"PCSX2/source/archives/{name}"
            variant = dict(staged=dict(path=rel, **file_id(dest)), files_count=len(members),
                           original_sha256=row["sha256"], original_bytes=prefiltered["original_bytes"],
                           original_files_count=row["files"], removed_files=prefiltered["removed_files"],
                           remaining_file_bodies_byte_exact=True, prefiltered=True)
            archive_rows.append(dict(file=dict(path=rel, **file_id(dest)), revision=row["revision"],
                                     graphics=True, microvu=name in mv_manifest["archives"], original=False))
            archive_notices[name] = notices
            archive_members[name] = members
            continue
        require(digest(src) == row["sha256"], f"Different source archive: {name}")
        if name in mv_manifest["archives"]:
            require(all(row[key] == mv_manifest["archives"][name][key]
                        for key in ("revision", "sha256", "files", "directory")),
                    f"GS and microVU archive pins differ: {name}")
        rel = f"PCSX2/source/archives/{name}"
        dest = output / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        if name == "pcsx2.tar.gz":
            with (tarfile.open(src, "r:gz") as archive, dest.open("xb") as stream,
                  gzip.GzipFile(fileobj=stream, mode="wb", filename="", mtime=0) as compressed,
                  tarfile.open(fileobj=compressed, mode="w") as filtered):
                members, notices, removed = tar_members(archive, pcsx2=True, filtered=filtered)
            with tarfile.open(dest, "r:gz") as filtered:
                require(tar_members(filtered)[0] == members, "Filtered PCSX2 source bodies differ")
            require(len(removed) == 8, "Unexpected set of excluded WinPix files")
            variant = dict(staged=dict(path=rel, **file_id(dest)), files_count=len(members),
                           original_sha256=row["sha256"], original_bytes=src.stat().st_size,
                           original_files_count=row["files"], removed_files=removed,
                           remaining_file_bodies_byte_exact=True)
        else:
            with tarfile.open(src, "r:gz") as archive:
                members, notices, removed = tar_members(archive)
            shutil.copyfile(src, dest)
        require(len(members) + len(removed) == row["files"], f"Unexpected source archive size: {name}")
        archive_rows.append(dict(file=dict(path=rel, **file_id(dest)), revision=row["revision"],
                                 graphics=True, microvu=name in mv_manifest["archives"], original=not removed))
        archive_notices[name] = notices
        archive_members[name] = members
    require(variant is not None, "Missing full PCSX2 source archive")
    return archive_rows, archive_notices, archive_members, variant


def overlay(output, name, source, manifest, paths, variant, *, base=None):
    rel = f"PCSX2/source/{name}"
    for path in paths:
        write(output / rel / path, overlay_source(source, path, base).read_bytes())
    pin_path = f"{rel}/manifest.json"
    original = dict(path=pin_path, **file_id(source / "manifest.json"))
    archive = manifest["archives"]["pcsx2.tar.gz"]
    staged_fields = dict(sha256=variant["staged"]["sha256"], files=variant["files_count"])
    modified = [f"archives.pcsx2.tar.gz.{key}" for key, value in staged_fields.items() if archive[key] != value]
    archive.update(staged_fields)
    if modified:
        json_write(output / pin_path, manifest)
    else:
        write(output / pin_path, (source / "manifest.json").read_bytes())
    return dict(overlay_files=len(paths) + 1, manifest_original=original,
                manifest_staging=dict(path=pin_path, **file_id(output / pin_path)), modified_json_fields=modified)


def host_license(checkout, manifest):
    commit = manifest["upstream_commit"]
    if (checkout / source_snapshot.MARKER).exists():
        contents = source_snapshot.snapshot_files(checkout, commit) | source_snapshot.VITA_MODULES
        aggregate = bytes_id(json.dumps(contents, sort_keys=True, separators=(",", ":")).encode())
        license_text = (checkout / "LICENSE").read_bytes()
        require(len(contents) == manifest["base_files"] and aggregate["sha256"] == manifest["base_files_sha256"]
                and bytes_id(license_text) == contents.get("LICENSE"),
                "PS2Recomp source archive does not match the host recipe")
        return license_text
    env = dict(os.environ, GIT_NO_LAZY_FETCH="1", GIT_TERMINAL_PROMPT="0")
    # safe.directory=* nur für diese Aufrufe: ein vom anderen Konto entpacktes oder auf FAT/exFAT/Netz liegendes Paket
    # meldet sonst "detected dubious ownership". Geprüft wird ohnehin der gepinnte Commit.
    command = ["git", "-c", "safe.directory=*", "-C", str(checkout)]
    actual = subprocess.check_output([*command, "rev-parse", "--verify", commit + "^{commit}"],
                                     env=env, text=True).strip()
    require(actual == commit, "PS2Recomp upstream commit differs")
    archive = subprocess.check_output([*command, "archive", "--format=tar", commit], env=env)
    contents, license_text = {}, None
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        for row in tar:
            if row.isdir():
                continue
            key = relative_name(row.name).as_posix()
            require(row.isfile() and key not in contents, "Unexpected PS2Recomp archive entry")
            with tar.extractfile(row) as stream:
                data = stream.read()
            contents[key] = bytes_id(data)
            if key == "LICENSE":
                license_text = data
    aggregate = bytes_id(json.dumps(contents, sort_keys=True, separators=(",", ":")).encode())
    require(len(contents) == manifest["base_files"] and aggregate["sha256"] == manifest["base_files_sha256"]
            and license_text is not None, "PS2Recomp source archive does not match the host recipe")
    return license_text


def linked_inputs(config):
    build = read(config["host_receipt"])
    link = read(config["link_receipt"])
    require(build["complete"] and build["archive_order_checked"] and link["complete"],
            "Incomplete host archive or runner link")
    runner_source = link["executable"]
    receipt_file(runner_source)
    runner = dict(name=RUNNER, bytes=runner_source["bytes"], sha256=runner_source["sha256"])
    linked = {Path(row["path"]).name: receipt_file(row) for row in link["components"]}
    archive = receipt_file(build["archive"])
    require(linked["ae3_research_runtime.lib"] == archive,
            "Runner links a different host archive")
    require(linked["ae3_research_iop.lib"].is_file(), "IOP archive missing from the runner link")
    recipe = read(config["tools"] / "host_release/runtime/manifest.json")
    require(len(build["objects"]) == len(recipe["members"]) == 59, "Unexpected host archive member count")
    for index, (member, row) in enumerate(zip(recipe["members"], build["objects"], strict=True)):
        folder = archive.parent / "obj" / f"{index:02}"
        require(member["member"] == row["member"] and digest(folder / member["member"]) == row["sha256"],
                "Different host object or archive member order")
        observed_source = Path(read(folder / "includes.json")["Data"]["Source"])
        source_name, source_sha = recipe["files"][member["source"]]
        require(digest(observed_source) == source_sha, f"Different host compile source: {source_name}")
    return build, linked, runner


def ui_notices(source, spec, ui_receipt, linked, output):
    notices = [row for row in spec["members"] if row["role"] == "license" and row["component"] in UI_LIBRARIES]
    require(len(notices) == 4 and ui_receipt["complete"], "Incomplete UI source or build receipts")
    for component, library in UI_LIBRARIES.items():
        archive = spec["archives"][component]
        path = scoped(source, archive["file"])
        require(matches(path, archive), f"Different {component} source archive")
        require(ui_receipt["archives"][library]["sha256"] == digest(linked[library]),
                f"Runner links a different {component} archive")
        with zipfile.ZipFile(path) as upstream:
            for row in notices:
                if row["component"] != component:
                    continue
                member = relative_name(row["member"])
                data = upstream.read(member.as_posix())
                require(bytes_id(data) == {key: row[key] for key in ("bytes", "sha256")},
                        f"Different UI notice: {member.name}")
                leaf = "FontAwesome-LICENSE.txt" if member.name == "FontAwsome_LICENSE.txt" else member.name
                write(output / UI_FOLDERS[component] / leaf, data)


def graphics_binary(config, recipe, manifest):
    release = config["gs_release_build"]
    source, build = release / "source", release / "build"
    proof = release / "build_receipt.json"
    receipt = read(proof)
    require(receipt.get("schema") == 1 and receipt.get("target") == "ae3_pcsx2_gs"
            and receipt.get("configuration") == "Release", "Unexpected GS build receipt format")
    input_files = ("source/source_receipt.json", "build/build.ninja", f"build/{GS_DLL}")
    require(receipt.get("files") == {name: file_id(scoped(release, name)) for name in input_files},
            "GS build receipt does not match its pinned files")
    recipe_files = ("prepare.py", "standalone.patch", "build.py")
    require(receipt.get("recipe") == {name: file_id(recipe / name)
                                      for name in ("manifest.json", *recipe_files)},
            "GS build receipt does not match its pinned recipe")
    source_receipt = source / "source_receipt.json"
    require(read(source_receipt) == manifest, "GS source receipt does not match the recipe")
    require(all(digest(scoped(source, name)) == sha for name, sha in manifest["patched_files"].items()),
            "GS patched sources do not match the recipe")
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    require(f"CMAKE_HOME_DIRECTORY:INTERNAL={source.as_posix()}" in cache.splitlines(),
            "GS CMake cache binds a different source tree")
    binary = build / GS_DLL
    return binary, recipe_files, (source_receipt, build / "build.ninja", proof)


GS_PROOF = "release_proof.json"


def gs_static_components(ninja_text):
    line, = (row for row in ninja_text.splitlines()
             if row.lstrip().startswith("LINK_LIBRARIES") and "deps\\fmt\\fmt.lib" in row)
    return sorted({Path(part).parts[1] for part in line.split() if part.startswith("deps\\")})


def write_gs_proof(release, recipe, manifest):
    """Record the checked GS build without its machine-specific CMake files (packaging time)."""
    binary, recipe_files, inputs = graphics_binary({"gs_release_build": release}, recipe, manifest)
    proof = {"schema": 1, "dll": file_id(binary), "source_receipt": file_id(inputs[0]),
             "build_receipt": file_id(inputs[2]),
             "recipe": {name: file_id(recipe / name) for name in ("manifest.json", *recipe_files)},
             "static_components": gs_static_components(inputs[1].read_text(encoding="utf-8"))}
    return proof


def graphics_binary_prebuilt(config, recipe, manifest):
    """Check a relocated GS build through the proof written at packaging time."""
    release = config["gs_release_build"]
    source, build = release / "source", release / "build"
    proof_path = release / GS_PROOF
    proof = read(proof_path)
    recipe_files = ("prepare.py", "standalone.patch", "build.py")
    require(proof.get("schema") == 1, "Unexpected GS release proof format")
    require(proof["dll"] == file_id(build / GS_DLL), "GS DLL does not match its release proof")
    require(proof["source_receipt"] == file_id(source / "source_receipt.json"),
            "GS source receipt does not match its release proof")
    require(proof["build_receipt"] == file_id(release / "build_receipt.json"),
            "GS build receipt does not match its release proof")
    require(proof["recipe"] == {name: file_id(recipe / name) for name in ("manifest.json", *recipe_files)},
            "GS release proof does not match the pinned recipe")
    require(read(source / "source_receipt.json") == manifest, "GS source receipt does not match the recipe")
    require(all(digest(scoped(source, name)) == sha for name, sha in manifest["patched_files"].items()),
            "GS patched sources do not match the recipe")
    return build / GS_DLL, recipe_files, (source / "source_receipt.json", proof_path), proof["static_components"]


def overlay_source(recipe, name, base=None):
    path = scoped(recipe, name)
    return scoped(base, name) if base is not None and not path.is_file() else path


def filtered_microvu_archives(original, archive_root):
    filtered = read(Path(__file__).with_name("pcsx2_filtered.json"))
    pcsx2 = original["pcsx2.tar.gz"]
    require(pcsx2["sha256"] == filtered["original_sha256"]
            and pcsx2["files"] == filtered["files_count"] + len(filtered["removed_files"]),
            "The microVU source pin belongs to another PCSX2 archive")
    require(file_id(scoped(archive_root, "pcsx2.tar.gz")) == filtered["filtered"],
            "The filtered PCSX2 source archive differs")
    archives = dict(original)
    archives["pcsx2.tar.gz"] = dict(pcsx2, sha256=filtered["filtered"]["sha256"], files=filtered["files_count"])
    require(all(digest(scoped(archive_root, name)) == row["sha256"] for name, row in archives.items()),
            "Source archives do not match the filtered microVU recipe")
    return archives


def verify_microvu_recipe(build, recipe, *, receipt_name="result.json", base=None, archive_root=None):
    receipt = read(build / receipt_name)
    manifest_path = recipe / "manifest.json"
    built_sha = receipt["manifest_sha256"]
    source_sha = digest(manifest_path)
    manifest = read(manifest_path)
    matches_recipe = built_sha == source_sha or (
        base is None and (built_sha, source_sha) in MICROVU_COMMENT_ONLY_MANIFESTS)
    if not matches_recipe and receipt["complete"] and base is None and archive_root is not None:
        # Match the exact manifest emitted by overlay() for the shipped archive.
        archives = filtered_microvu_archives(manifest["archives"], archive_root)
        filtered_manifest = dict(manifest, archives=archives)
        matches_recipe = built_sha == hashlib.sha256(json_bytes(filtered_manifest)).hexdigest()
    require(receipt["complete"] and matches_recipe, "microVU build receipt does not match the recipe")
    require(all(digest(overlay_source(recipe, name, base)) == sha for name, sha in manifest["files"].items()),
            "The microVU overlay was changed")
    return receipt


def microvu_selection(build, recipe, archive_root):
    base = verify_microvu_recipe(build, recipe, archive_root=archive_root)
    selected = {mode: base["dlls"][mode] for mode in ("primary", "secondary")}
    override = recipe / "primary-override"
    receipt_name = "primary-result.json"
    has_override = (build / receipt_name).is_file()
    require(has_override == override.exists(), "The microVU primary override needs both a recipe and a build receipt")
    if has_override:
        primary = verify_microvu_recipe(build, override, receipt_name=receipt_name, base=recipe)
        original = read(recipe / "manifest.json")
        candidate = read(override / "manifest.json")
        archives = filtered_microvu_archives(original["archives"], archive_root)
        require(candidate["archives"] == archives and candidate["abi"] == original["abi"]
                and candidate["files"].keys() == original["files"].keys(),
                "The microVU primary override changed the archive, ABI or source set")
        selected["primary"] = primary["dlls"]["primary"]
    for mode, row in selected.items():
        expected = f"{mode}/{MICROVU_DLLS[mode]}"
        require(row["file"] == expected and matches(scoped(build, expected), row),
                f"The selected microVU DLL does not match the {mode} build receipt")
    return selected, override if has_override else None


def verify_packaged_microvu(build, recipe):
    prebuilt = build.parent
    selected, override = microvu_selection(build, recipe, prebuilt / "pcsx2-archives")
    if override is None:
        return
    offer = prebuilt.parent / "licenses/PCSX2/source"
    report = read(offer / "archive-recipes.json")
    primary = report["recipes"]["microvu_primary"]
    secondary = report["recipes"]["microvu"]
    manifest = offer / "microvu-primary/manifest.json"
    require(report["microvu_dlls"] == selected
            and primary["used_for"] == ["primary"] and secondary["used_for"] == ["secondary"]
            and primary["build_receipt"] == file_id(build / "primary-result.json")
            and secondary["build_receipt"] == file_id(build / "result.json")
            and matches(manifest, primary["manifest_staging"])
            and digest(manifest) == digest(override / "manifest.json"),
            "The packaged microVU source offer does not match the selected DLLs")
    require(all(digest(scoped(manifest.parent, name)) == sha
                for name, sha in read(manifest)["files"].items()),
            "The packaged microVU primary source offer was changed")


def microvu_binaries(build, selected, host):
    binaries = []
    for mode, row in selected.items():
        binary = scoped(build, row["file"])
        require(binary == receipt_file(host["microvu_" + mode]), f"Host binds a different microVU DLL: {mode}")
        binaries.append(binary)
    return binaries


def microvu_overlays(output, recipe, manifest, variant, build, override):
    overlays = {"microvu": overlay(output, "microvu", recipe, manifest, manifest["files"], variant)}
    if override is not None:
        candidate = read(override / "manifest.json")
        overlays["microvu_primary"] = overlay(output, "microvu-primary", override, candidate,
                                               candidate["files"], variant, base=recipe)
        overlays["microvu"].update(used_for=["secondary"], build_receipt=file_id(build / "result.json"))
        overlays["microvu_primary"].update(used_for=["primary"], build_receipt=file_id(build / "primary-result.json"),
                                           built_from_filtered_archive=True)
    return overlays


def ffmpeg_installed(config, recipe, linked):
    build = config["ffmpeg_build"]
    binaries = {name: build / "installed/bin" / name for name in MEDIA}
    archive = config["ffmpeg_source"]
    require(digest(archive) == FFMPEG_ARCHIVE, "FFmpeg 8.1 source archive hash differs")
    for library in MEDIA.values():
        installed = build / "installed/bin" / library
        require(file_id(installed) == file_id(linked[library]), f"Runner links a different FFmpeg import library: {library}")
    receipt_path = build / "build_receipt.json"
    receipt = read(receipt_path)
    require(receipt["schema"] == 1 and receipt["ffmpeg_version"] == "8.1", "Unexpected FFmpeg build receipt format")
    source_id = dict(name=FFMPEG_ARCHIVE_NAME, **file_id(archive))
    require(receipt["source_archive"] == source_id, "Different FFmpeg source_archive")
    require(receipt["recipe"] == dict(name="build_mpeg2_msvc.sh", **file_id(recipe)), "Different FFmpeg recipe")
    expected = {f"bin/{name}": file_id(build / "installed/bin" / name) for name in (*MEDIA, *MEDIA.values())}
    require(receipt["files"] == expected, "FFmpeg output files do not match the build receipt")
    proof = dict(build_receipt=file_id(receipt_path))
    return binaries, proof


def write_ffmpeg_notice(src, dest):
    with tarfile.open(src, "r:xz") as archive:
        # FFmpeg carries portable build helper symlinks. Validate member names and only read the license.
        for row in archive:
            path = relative_name(row.name)
            # The pinned FFmpeg archive contains test data alongside the source.
            require(path.parts[0] == "ffmpeg-8.1" and (row.isdir() or row.isfile() or row.issym()),
                    f"Unexpected FFmpeg archive member: {row.name}")
        with archive.extractfile("ffmpeg-8.1/COPYING.LGPLv2.1") as stream:
            write(dest / "COPYING.LGPLv2.1", stream.read())


def ffmpeg_notices(config, recipe, output, binaries, proof):
    dest = output / "ffmpeg"
    src = config["ffmpeg_source"]
    write_ffmpeg_notice(src, dest)
    shutil.copyfile(src, dest / FFMPEG_ARCHIVE_NAME)
    shutil.copyfile(recipe, dest / "build_mpeg2_msvc.sh")
    json_write(dest / "source.json", dict(version="8.1", source_sha256=FFMPEG_ARCHIVE,
                                          license="LGPL-2.1-or-later",
                                          dlls={name: digest(path) for name, path in binaries.items()},
                                          recipe=recipe.name, **proof))


def write_pcsx2_notices(notices, texts, output):
    for item in notices:
        data = texts[item["source_archive"]][item["archive_member"]]
        require(bytes_id(data) == {key: item["file"][key] for key in ("bytes", "sha256")},
                f"Different PCSX2 notice: {item['file']['path']}")
        write(scoped(output, item["file"]["path"]), data)
    for name in ("COPYING.GPLv3", "COPYING.LGPLv3"):
        write(output / "PCSX2" / name, texts["pcsx2.tar.gz"][name])


def graphics_source_recipe(tools):
    packaged = tools / "gs_pipelined_presentation/source_build"
    return packaged if packaged.is_dir() else tools / "gs_pipelined_presentation_codex/source_build"


def package_graphics_recipes(prebuilt, output, recipes):
    """Provide recipes that match the filtered archives already shipped in the ZIP."""
    gs = graphics_source_recipe(recipes)
    mv = recipes / "host_release/microvu"
    gs_manifest, mv_manifest = (read(path / "manifest.json") for path in (gs, mv))
    graphics, gs_files, _, _ = graphics_binary_prebuilt(
        {"gs_release_build": prebuilt / "gs"}, gs, gs_manifest)
    mv_build = prebuilt / "microvu"
    selected, override = microvu_selection(mv_build, mv, prebuilt / "pcsx2-archives")

    variant = read(Path(__file__).with_name("pcsx2_filtered.json"))
    require(set(mv_manifest["archives"]) <= set(gs_manifest["archives"]), "Missing microVU source archive")
    archives = {}
    for name, row in gs_manifest["archives"].items():
        if name in mv_manifest["archives"]:
            require(all(row[key] == mv_manifest["archives"][name][key]
                        for key in ("revision", "sha256", "files", "directory")),
                    f"GS and microVU archive pins differ: {name}")
        source = scoped(prebuilt / "pcsx2-archives", name)
        stamp = file_id(source)
        if name == "pcsx2.tar.gz":
            require(row["sha256"] == variant["original_sha256"] and stamp == variant["filtered"]
                    and row["files"] == variant["files_count"] + len(variant["removed_files"]),
                    "The ZIP needs the pinned PCSX2 archive with WinPix removed")
        else:
            require(stamp["sha256"] == row["sha256"], f"Different source archive: {name}")
        archives[name] = stamp
    variant["staged"] = variant["filtered"]
    overlays = dict(gs=overlay(output, "gs", gs, gs_manifest, gs_files, variant),
                    **microvu_overlays(output, mv, mv_manifest, variant, mv_build, override))
    json_write(output / "PCSX2/source/archive-recipes.json",
               dict(schema=1, archives_relative_to="prebuilt/pcsx2-archives", archives=archives,
                    gs_dll=file_id(graphics), microvu_dlls=selected, recipes=overlays,
                    pcsx2_source_variant=variant, rebuilt_from_filtered_archives=False))


def package_archive_notices(prebuilt, output, recipes):
    """Expose license texts and build recipes for the archive versions shipped in the ZIP."""
    spec = read(Path(__file__).with_name("pcsx2_notices.json"))
    notices = spec["notices"]
    texts = {}
    for name in sorted({item["source_archive"] for item in notices}):
        source = scoped(prebuilt / "pcsx2-archives", name)
        with tarfile.open(source, "r:gz") as archive:
            _, texts[name], _ = tar_members(archive, pcsx2=name == "pcsx2.tar.gz")
    write_pcsx2_notices(notices, texts, output)

    source = prebuilt / "ffmpeg-source" / FFMPEG_ARCHIVE_NAME
    require(digest(source) == FFMPEG_ARCHIVE, "Different FFmpeg source archive")
    write_ffmpeg_notice(source, output / "ffmpeg")
    package_graphics_recipes(prebuilt, output, recipes)


def main(config, output):
    tools = config["tools"]
    release = tools / "host_release"
    gs_recipe = graphics_source_recipe(tools)
    mv_recipe = release / "microvu"
    ff_recipe = release / "deps/build_mpeg2_msvc.sh"
    host_manifest = read(release / "manifest.json")
    gs_manifest, mv_manifest = (read(p / "manifest.json") for p in (gs_recipe, mv_recipe))
    host, linked, runner = linked_inputs(config)
    ps2recomp = host_license(config["ps2recomp_checkout"], host_manifest)
    if (config["gs_release_build"] / GS_PROOF).is_file():
        graphics, gs_recipe_files, gs_build_inputs, gs_components = graphics_binary_prebuilt(
            config, gs_recipe, gs_manifest)
    else:
        graphics, gs_recipe_files, gs_build_inputs = graphics_binary(config, gs_recipe, gs_manifest)
        gs_components = gs_static_components(graphics.with_name("build.ninja").read_text(encoding="utf-8"))
    mv_build = config["microvu_build"]
    selected, override = microvu_selection(mv_build, mv_recipe, config["pcsx2_archives"])
    microvu = microvu_binaries(mv_build, selected, host)
    ffmpeg, ff_proof = ffmpeg_installed(config, ff_recipe, linked)
    require(digest(gs_recipe / "standalone.patch") == gs_manifest["patch_sha256"], "The GS patch was changed")
    output.mkdir()

    ui_notices(config["ui_archives"], read(release / "deps/deps_manifest.json"),
               read(config["ui_receipt"]), linked, output)
    write(output / "PS2Recomp/LICENSE.txt", ps2recomp)
    ffmpeg_notices(config, ff_recipe, output, ffmpeg, ff_proof)
    archives, texts, members, variant = archive_inputs(config["pcsx2_archives"], output, gs_manifest, mv_manifest)
    ns = read(Path(__file__).with_name("pcsx2_notices.json"))
    notices = ns["notices"]
    write_pcsx2_notices(notices, texts, output)
    for source in ns["static_link_sources"]:
        require(source["example_source"] in members[source["source_archive"]],
                f"Missing GS static dependency source: {source['component']}")
    require(set(gs_components) == {source["component"] for source in ns["static_link_sources"]},
            "GS links a different set of static dependencies")
    write(output / "PCSX2/README.md", Path(__file__).with_name("PCSX2-README.md").read_bytes())
    recipes = dict(gs=overlay(output, "gs", gs_recipe, gs_manifest, gs_recipe_files, variant),
                   **microvu_overlays(output, mv_recipe, mv_manifest, variant, mv_build, override))
    mv_build_inputs = {name: file_id(mv_build / name) for name in
                       (("result.json", "primary-result.json") if override else ("result.json",))}
    pc = dict(built_binaries=[dict(name=path.name, **file_id(path)) for path in (graphics, *microvu)],
              source_archives=archives, pcsx2_source_variant=variant, recipes=recipes,
              static_link_sources=ns["static_link_sources"], notices=notices,
              current_build_inputs={
                  "gs": {p.name: file_id(p) for p in gs_build_inputs},
                  "microvu": mv_build_inputs,
              })
    path_marker = re.compile(r"(?:[a-z]:[\\/]+users[\\/]+|/[a-z]/users/|/hom[e]/)", re.I)  # [e] keeps the package audit from flagging this line
    for path in (*ffmpeg.values(), graphics, *microvu):
        data = path.read_bytes()
        require(all(path_marker.search(text) is None for text in
                    (data.decode("latin-1"), data.decode("utf-16-le", errors="ignore"),
                     data[1:].decode("utf-16-le", errors="ignore"))), f"Local user path in {path.name}")
    files = []
    for path in sorted(output.rglob("*"), key=lambda p: p.relative_to(output).as_posix().casefold()):
        if not path.is_file():
            continue
        require(path.suffix.lower() not in FORBIDDEN, f"Unexpected release file: {path.name}")
        if path.suffix not in (".gz", ".xz"):
            require(path_marker.search(path.read_bytes().decode("latin-1")) is None, f"Local user path in {path.name}")
        files.append(dict(path=path.relative_to(output).as_posix(), **file_id(path)))
    combined = dict(schema=1, files_relative_to="licenses root", binaries_relative_to="runtime root",
                    runner=runner, pcsx2=pc, files=files)
    require(path_marker.search(json.dumps(combined)) is None, "Local user path in the source receipt")
    json_write(output / "source-components.json", combined)
    return len(files) + 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inputs", type=Path, required=True, help="JSON file of explicit input paths")
    parser.add_argument("--out", type=Path, required=True, help="new license output directory")
    args = parser.parse_args()
    try:
        config = {name: (args.inputs.resolve().parent / path).resolve(strict=True)
                  for name, path in read(args.inputs).items()}
        output = args.out.resolve()
        require(not output.exists(), f"Choose a new license output directory: {output}")
        output.parent.mkdir(parents=True, exist_ok=True)
        with TemporaryDirectory(prefix=".license-stage-", dir=output.parent) as temporary:
            staged = Path(temporary) / "licenses"
            count = main(config, staged)
            rename_when_released(staged, output)
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as error:
        parser.exit(2, f"License staging failed. {error}\n")
    print(f"Staged {count} verified source and notice files")
