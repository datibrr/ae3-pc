"""Recreate the reviewed PAL PS2Recomp tool from pinned public source."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tarfile


HERE = Path(__file__).resolve().parent
MANIFEST_PATH = HERE / "manifest.json"
sys.path.insert(0, str(HERE.parent))
from pal_recompiler import source_snapshot  # noqa: E402


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8", newline="\n")


def source_hashes(tree):
    return {path.relative_to(tree).as_posix(): sha(path) for path in tree.rglob("*") if path.is_file()}


def tree_digest(hashes):
    return hashlib.sha256("".join(f"{digest}  {name}\n" for name, digest in sorted(hashes.items())).encode()).hexdigest()


def archive_path(name):
    path = PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts or "\\" in name or ":" in name:
        raise ValueError(f"Invalid pinned archive entry: {name}")
    return Path(*path.parts)


def export_commit(repo, revision, output, *, omit=()):
    archive = subprocess.check_output(["git", "-C", str(repo), "archive", "--format=tar", revision])
    output.mkdir(parents=True, exist_ok=False)
    with tarfile.open(fileobj=io.BytesIO(archive)) as contents:
        for item in contents:
            key = archive_path(item.name)
            if item.isdir():
                continue
            if not item.isfile():
                raise ValueError(f"Unexpected non-file pinned archive entry: {item.name}")
            if key.as_posix() in omit:
                continue
            path = output / key
            path.parent.mkdir(parents=True, exist_ok=True)
            with contents.extractfile(item) as source, path.open("xb") as target:
                shutil.copyfileobj(source, target)
    listing = subprocess.check_output(["git", "-C", str(repo), "ls-tree", "-rz", revision])
    for row in listing.decode("utf-8").split("\0"):
        if row.startswith("160000 commit "):
            identity, name = row.split("\t", 1)
            key = archive_path(name)
            if not (repo / key / ".git").exists():
                raise ValueError(f"Required Git submodule checkout is missing: {repo / key}")
            export_commit(repo / key, identity.rsplit(" ", 1)[1], output / key)


def verify_base(hashes, manifest):
    if len(hashes) != manifest["files"] or tree_digest(hashes) != manifest["upstream_tree_sha256"]:
        raise ValueError("Upstream archive differs from the verified source base")


def export_windows_snapshot(upstream, output, manifest):
    commit = manifest["upstream_commit"]
    marker = source_snapshot.marker(commit)
    export_commit(upstream, commit, output, omit=source_snapshot.VITA_MODULES)
    write_json(output / source_snapshot.MARKER, marker)
    files = source_snapshot.snapshot_files(output, commit)
    verify_base({name: row["sha256"] for name, row in (files | source_snapshot.VITA_MODULES).items()}, manifest)


def prepare(root, upstream, output, manifest):
    source = output / "source"
    commit = manifest["upstream_commit"]
    if (upstream / source_snapshot.MARKER).exists():
        files = source_snapshot.snapshot_files(upstream, commit)
        source.mkdir(parents=True, exist_ok=False)
        omitted = {name: row["sha256"] for name, row in source_snapshot.VITA_MODULES.items()}
        verify_base({name: row["sha256"] for name, row in files.items()} | omitted, manifest)
        for name in files:
            path = source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(upstream / name, path)
    else:
        omitted = {}
        export_commit(upstream, commit, source)
    base = source_hashes(source)
    verify_base(base | omitted, manifest)
    for name in manifest["changed_sources"]:
        source_file = source / name
        if not source_file.resolve().is_relative_to(source) or not name.startswith("ps2xRecomp/"):
            raise ValueError(f"Unexpected recompiler patch target: {name}")
        source_file.write_bytes(source_file.read_bytes().replace(b"\r\n", b"\n"))

    tools = root / "tools/recomp_feasibility_codex"
    apply = ["git", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "apply", "--no-index",
             f"--directory={source.relative_to(root).as_posix()}"]
    for row in manifest["patches"]:
        patch = (HERE if row["location"] == "recipe" else tools) / row["file"]
        data = patch.read_bytes().replace(b"\r\n", b"\n")
        if hashlib.sha256(data).hexdigest() != row["sha256_lf"]:
            raise ValueError(f"Unexpected generator patch bytes: {patch.name}")
        subprocess.run([*apply, "--check", "-"], cwd=root, input=data, check=True)
        subprocess.run([*apply, "-"], cwd=root, input=data, check=True)

    for name, expected in manifest["changed_sources"].items():
        path = source / name
        if expected["line_endings"] == "crlf":
            path.write_bytes(path.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
        if sha(path) != expected["sha256"]:
            raise ValueError(f"Generator source differs from the admitted file: {name}")
    patched = source_hashes(source)
    if set(patched) != set(base) or tree_digest(patched | omitted) != manifest["admitted_tree_sha256"]:
        raise ValueError("Patched source tree differs from the admitted source inventory")
    if {name for name in base if base[name] != patched[name]} != manifest["changed_sources"].keys():
        raise ValueError("Unexpected source file change")
    write_json(output / "admission/source.json", dict(upstream_commit=manifest["upstream_commit"],
        private_source=str(source), source_files=len(patched), tree_sha256=tree_digest(patched),
        manifest_sha256=sha(MANIFEST_PATH), patched_sources=list(manifest["changed_sources"]),
        admitted_tree_sha256=tree_digest(patched | omitted), omitted_windows_sources=sorted(omitted)))
    print(f"Verified all {len(patched)} recompiler source files at {source}", flush=True)
    return source, patched


def build_tool(root, output, source, expected, deps, manifest):
    cmake, ninja, compiler = (shutil.which(name) for name in ("cmake", "ninja", "cl"))
    if not cmake or not ninja or not compiler:
        raise ValueError("Run the tool build from an x64 Visual Studio developer shell with CMake and Ninja")
    dependency_args = []
    for name, dependency in manifest["tool_dependencies"].items():
        destination = output / "deps" / name
        export_commit(deps / f"{name}-src", dependency["commit"], destination)
        actual = source_hashes(destination)
        if len(actual) != dependency["files"] or tree_digest(actual) != dependency["tree_sha256"]:
            raise ValueError(f"Pinned tool dependency does not match the admitted source inventory: {name}")
        dependency_args.append(f"-DFETCHCONTENT_SOURCE_DIR_{name.upper()}={destination}")
    build = output / "build"
    # Keep local checkout paths out of __FILE__ strings (for example toml11 diagnostics). The flag values
    # repeat CMake's MSVC defaults so that only the path trimming is added. CL/_CL_ stay stripped below.
    trim = subprocess.list2cmdline([f"/d1trimfile:{path.as_posix()}" for path in (source, output / "deps")])
    commands = [
        [cmake, "-S", str(source), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         "-DCMAKE_TRY_COMPILE_CONFIGURATION=Release", f"-DCMAKE_C_COMPILER={compiler}",
         f"-DCMAKE_CXX_COMPILER={compiler}", f"-DCMAKE_MAKE_PROGRAM={ninja}", "-DCMAKE_OBJECT_PATH_MAX=240",
         f"-DCMAKE_C_FLAGS=/DWIN32 /D_WINDOWS {trim}", f"-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc {trim}",
         "-DPS2X_BUILD_RECOMP=ON", "-DPS2X_BUILD_RUNTIME=OFF", "-DPS2X_BUILD_ANALYZER=OFF",
         "-DPS2X_BUILD_TEST=OFF", "-DPS2X_BUILD_STUDIO=OFF", "-DFETCHCONTENT_FULLY_DISCONNECTED=ON", *dependency_args],
        [cmake, "--build", str(build), "--target", "ps2_recomp", "--parallel", "1"],
    ]
    injected_flags = {"CL", "_CL_", "CFLAGS", "CXXFLAGS", "LDFLAGS"}
    build_environment = {key: value for key, value in os.environ.items() if key.upper() not in injected_flags}
    for label, command in zip(("configure", "build"), commands, strict=True):
        with (output / (label + ".log")).open("xb") as log:
            subprocess.run(command, cwd=root, env=build_environment, stdout=log, stderr=subprocess.STDOUT, check=True)
    if source_hashes(source) != expected:
        raise ValueError("Recompiler source changed during the tool build")
    exe = (build / "ps2xRecomp/ps2_recomp.exe").resolve(strict=True)
    pins = {str(Path(name)): digest for name, digest in expected.items()}
    report = output / "admission/build_adapter/build_report.json"
    write_json(report, dict(complete=True, exit_code=0, sources_unchanged=True, source_hashes_before=pins,
        source_hashes_after=pins, executable=dict(path=str(exe), bytes=exe.stat().st_size, sha256=sha(exe)),
        tool_dependencies=manifest["tool_dependencies"], commands=commands, game_objects_compiled=0, game_executions=0))
    run_cli_checks(root, output, exe, report)


def run_cli_checks(root, output, exe, report):
    test = root / "tools/recomp_feasibility_codex/test_body_ranges.py"
    subprocess.run([sys.executable, "-B", "-X", "utf8", str(test), "--recompiler", str(exe),
                    "--output", str(output / "cli_tests")], cwd=root, check=True)
    print(f"Translator build report: {report}\nSynthetic checks: {output / 'cli_tests/report.json'}")


def install_prebuilt_tool(root, output, expected, manifest, tool, tool_sha256):
    """Use a shipped ps2_recomp.exe pinned by its SHA-256 instead of building it here."""
    if sha(tool) != tool_sha256:
        raise ValueError(f"Prebuilt recompiler does not match its pinned SHA-256: {tool}")
    exe = output / "build/ps2xRecomp/ps2_recomp.exe"
    exe.parent.mkdir(parents=True, exist_ok=False)
    shutil.copyfile(tool, exe)
    if sha(exe) != tool_sha256:
        raise ValueError("The prebuilt recompiler changed while copying")
    exe = exe.resolve()
    pins = {str(Path(name)): digest for name, digest in expected.items()}
    report = output / "admission/build_adapter/build_report.json"
    # The pinned sources were verified above. The executable itself was not built on this machine.
    write_json(report, dict(complete=True, exit_code=0, sources_unchanged=True, source_hashes_before=pins,
        source_hashes_after=pins, executable=dict(path=str(exe), bytes=exe.stat().st_size, sha256=sha(exe)),
        tool_dependencies=manifest["tool_dependencies"], commands=[], tool_origin="prebuilt",
        prebuilt_sha256=tool_sha256, game_objects_compiled=0, game_executions=0))
    run_cli_checks(root, output, exe, report)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, default=Path.cwd())
    parser.add_argument("--upstream", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--build-tool", action="store_true", help="Build only ps2_recomp and run the synthetic CLI checks")
    parser.add_argument("--deps", type=Path, help="Local cache of the five pinned FetchContent Git checkouts")
    parser.add_argument("--prebuilt-tool", type=Path,
                        help="Use this shipped ps2_recomp.exe instead of building it; needs --prebuilt-sha256")
    parser.add_argument("--prebuilt-sha256", help="Pinned SHA-256 of --prebuilt-tool")
    args = parser.parse_args()
    if (args.prebuilt_tool is None) != (args.prebuilt_sha256 is None):
        parser.error("--prebuilt-tool and --prebuilt-sha256 belong together")
    if args.prebuilt_tool is not None and (args.build_tool or args.deps is not None):
        parser.error("--prebuilt-tool replaces --build-tool and --deps")
    if args.prebuilt_sha256 is not None and (len(args.prebuilt_sha256) != 64
                                             or args.prebuilt_sha256.strip("0123456789abcdef")):
        parser.error("--prebuilt-sha256 needs 64 lowercase hexadecimal digits")
    root, output = args.project_root.resolve(), args.output.resolve()
    local = (root / "local").resolve()
    if output == local or not output.is_relative_to(local) or not output.is_relative_to(root):
        parser.error("Require a fresh output directory under this checkout's local/")
    try:
        manifest = json.loads(MANIFEST_PATH.read_bytes())
        source, pins = prepare(root, args.upstream.resolve(strict=True), output, manifest)
        if args.build_tool:
            deps = args.deps or root / "local/build/toolchain/_deps"
            build_tool(root, output, source, pins, deps.resolve(strict=True), manifest)
        elif args.prebuilt_tool is not None:
            install_prebuilt_tool(root, output, pins, manifest, args.prebuilt_tool.resolve(strict=True),
                                  args.prebuilt_sha256)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
