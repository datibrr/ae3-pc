"""Build both local microVU DLLs from the pinned source archives and overlay."""
import argparse
import ctypes
from hashlib import file_digest
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tarfile


PACKAGE = Path(__file__).resolve().parent


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def require(condition, message):
    if not condition:
        raise ValueError(message)


def extract(archive, dest, expected):
    # File-only extraction follows the existing standalone GS staging recipe.
    dest.mkdir(parents=True, exist_ok=True)
    roots, paths = set(), set()
    with tarfile.open(archive, "r:gz") as reader:
        for member in reader:
            path = PurePosixPath(member.name)
            require(path.parts and not path.is_absolute() and ".." not in path.parts
                    and "\\" not in member.name and ":" not in member.name, f"Unsafe archive path: {path}")
            roots.add(path.parts[0])
            if len(path.parts) == 1:
                require(member.isdir(), f"Unexpected archive root: {path}")
                continue
            target = dest.joinpath(*path.parts[1:]).resolve()
            require(target.is_relative_to(dest), f"Archive path is outside destination: {path}")
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            else:
                require(member.isfile() and target not in paths, f"Unexpected archive entry: {path}")
                paths.add(target)
                target.parent.mkdir(parents=True, exist_ok=True)
                with reader.extractfile(member) as source, target.open("xb") as file:
                    shutil.copyfileobj(source, file)
    require(len(roots) == 1 and len(paths) == expected, f"Archive layout differs: {archive.name}")


def run(command, log, env):
    with log.open("wb") as stream:
        completed = subprocess.run(command, cwd=log.parent, env=env, stdout=stream, stderr=subprocess.STDOUT)
    if completed.returncode:
        print(log.read_bytes()[-3500:].decode(errors="replace"))
        completed.check_returncode()


def expand(arguments, paths):
    return [re.sub(r"\{([^{}]+)\}", lambda token: paths[token[1]], argument) for argument in arguments]


def response(path, args):
    path.write_text("\n".join(f'"{arg}"' if " " in arg else arg for arg in args) + "\n", encoding="utf-8")
    return "@" + str(path)


def exports(path, tools, env):
    listing = subprocess.check_output([tools / "dumpbin.exe", "/nologo", "/exports", path], env=env)
    return sorted((int(number), name.decode()) for number, name in re.findall(
        rb"^\s+(\d+)\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]{8}\s+(\w+)", listing, re.M
    ))


def main(args):
    manifest_path = PACKAGE / "manifest.json"
    manifest = read(manifest_path)
    for name, digest in manifest["files"].items():
        require(sha(PACKAGE / name) == digest, f"Overlay differs: {name}")
    for name, item in manifest["archives"].items():
        require(sha(args.archives / name) == item["sha256"], f"Archive differs: {name}")

    env = dict(os.environ)
    for name in ("CL", "_CL_", "LINK", "_LINK_"):
        env.pop(name, None)
    compiler = shutil.which("cl.exe")
    tools = Path(compiler).parent if compiler else None
    pinned_sdk = manifest["toolchain"]
    require(tools and tools.name.lower() == "x64" and tools.parent.name.lower() == "hostx64"
            and tools.parents[2].name == pinned_sdk["msvc_toolset"] and env.get("INCLUDE") and env.get("LIB")
            and env.get("WINDOWSSDKVERSION", "").strip("/\\") == pinned_sdk["windows_sdk"],
            "Use the pinned Visual Studio x64 developer prompt (MSVC 14.44.35207, SDK 10.0.26100.0)")
    cmake, ninja = map(shutil.which, ("cmake.exe", "ninja.exe"))
    require(cmake and ninja, "CMake and Ninja must be available on PATH")
    output = args.out.resolve()
    require(not output.is_relative_to(PACKAGE), "Choose a new build folder outside the source overlay")
    output.mkdir()

    deps = output / "deps"
    for name, item in manifest["archives"].items():
        extract(args.archives / name, deps / item["directory"], item["files"])
    trim_source_paths = [f"/d1trimfile:{path.as_posix()}" for path in (PACKAGE, deps)]
    build = output / "support"
    run([cmake, "-S", str(PACKAGE), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         "-DCMAKE_TRY_COMPILE_CONFIGURATION=Release", f"-DCMAKE_C_COMPILER={Path(compiler).as_posix()}",
         f"-DCMAKE_CXX_FLAGS={subprocess.list2cmdline(trim_source_paths)}",
         f"-DCMAKE_CXX_COMPILER={Path(compiler).as_posix()}", f"-DCMAKE_MAKE_PROGRAM={Path(ninja).as_posix()}",
         f"-DPCSX2_ROOT={(deps / 'pcsx2').as_posix()}", f"-DFAST_FLOAT={(deps / 'dependencies/fast_float').as_posix()}",
         f"-DENGINE={(PACKAGE / 'src/stub_headers').as_posix()}"], output / "configure.log", env)
    run([cmake, "--build", build, "--target", "ae3_microvu", "fmt", "--parallel", "2"], output / "support.log", env)
    common = {f"support/{p.name}": str(p) for p in (build / "CMakeFiles/ae3_microvu.dir").rglob("*.obj")}
    require(len(common) == 30, "Support object set differs")
    common["support/fmt.lib"] = str(build / "deps/fmt/fmt.lib")

    recipes = read(PACKAGE / "recipes.json")
    components = {}
    for name, recipe in recipes["compile"].items():
        folder = output / name
        folder.mkdir()
        substitutions = {"bundle": str(PACKAGE), "deps": str(deps), "output": str(folder)}
        expanded = [*trim_source_paths, *expand(recipe["arguments"], substitutions)]
        run([compiler, response(folder / "compile.rsp", expanded)], folder / "compile.log", env)
        components[name] = str(folder / recipe["object"])

    built = {}
    for name, recipe in recipes["links"].items():
        folder = output / name
        folder.mkdir()
        subs = dict(common, **components, bundle=str(PACKAGE), output=str(folder))
        expanded = expand(recipe["arguments"], subs)
        run([tools / "link.exe", response(folder / "link.rsp", expanded)], folder / "link.log", env)
        dll = folder / recipe["dll"]
        actual = exports(dll, tools, env)
        require([list(row) for row in actual] == recipe["exports"], f"Export table differs: {name}")
        binary = ctypes.CDLL(str(dll))
        versions = []
        for version in (binary.ae3mv_abi_version, binary.ae3mv_final_v1_version):
            version.restype = ctypes.c_uint32
            versions.append(version())
        require(versions == manifest["abi"], f"ABI versions differ: {name}")
        built[name] = dict(file=dll.relative_to(output).as_posix(), bytes=dll.stat().st_size,
                           sha256=sha(dll), exports=actual, abi=versions)
    (output / "result.json").write_text(json.dumps(
        dict(complete=True, manifest_sha256=sha(manifest_path), dlls=built), indent=2
    ) + "\n", encoding="utf-8")
    for name, entry in built.items():
        print(f"{name}: {entry['file']} {entry['sha256']}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archives", type=Path, required=True, help="directory with the four pinned source archives")
    parser.add_argument("--out", type=Path, required=True, help="new local build directory")
    main(parser.parse_args())
