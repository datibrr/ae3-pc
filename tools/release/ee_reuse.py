"""Reuse only a sealed EE build from the previous installation at this path."""
from collections import deque
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat

import build_from_iso as build
from compile_generated import sha
from file_access import retry_locked
from resume_generated import CompilerEnvironmentUnavailable, compiler_environment, verify_inputs

RECEIPT = "step8-v1.json"
TARGET = Path("build/CMakeFiles/ae3_generated.dir")


def require(ok):
    if not ok:
        raise ValueError("Incomplete or incompatible step 8 profile")


def tree(root, pool=None):
    files = {}
    hashes = deque()
    pending = [root]
    while pending:
        path = pending.pop()
        info = path.lstat()
        require(not (getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT))
        if stat.S_ISDIR(info.st_mode):
            pending.extend(path.iterdir())
        else:
            require(stat.S_ISREG(info.st_mode))
            name = path.relative_to(root).as_posix()
            if pool is None:
                files[name] = build.retry_access(sha, path)
            else:
                hashes.append((name, pool.submit(build.retry_access, sha, path)))
                if len(hashes) >= 32:
                    key, future = hashes.popleft()
                    files[key] = future.result()
    for name, future in hashes:
        files[name] = future.result()
    return files


def check_include(value, roots):
    for folder in value.split(";"):
        require(folder and Path(folder).is_absolute())
        path = Path(folder).resolve(strict=True)
        require(path.is_dir() and any(path.is_relative_to(root.resolve(strict=True)) for root in roots))


def selected_ninja(parent_env):
    if parent_env is None:
        return build.NINJA
    # Match the spelling used by the child in its toolchain fingerprint.
    tools = Path(parent_env["AE3_VS_INSTALL"])
    require(tools.is_absolute())
    return tools / build.NINJA_RELATIVE


def profile(out, compiled, jobs=None, *, parent_env=None):
    r = build.retry_access(build.read_json, out / "report.json")
    require(r["complete"] and r["compiled"] is compiled and r["inputs_unchanged"]
            and len(r["runs"]) == 1 + int(compiled) and not r["errors"]
            and all(run["exit_code"] == 0 for run in r["runs"])
            and r["generator"] == "Ninja" and r["pch"] and not r["runtime_logs"]
            and not r.get("grouped_ninja") and r["vcvars_ver"] == build.TOOLSET
            and r["winsdk"] == build.WINDOWS_SDK and Path(r["output"]) == out)
    verify_inputs(out, r, jobs, ninja=selected_ninja(parent_env))
    env = compiler_environment(out, r, parent_env=parent_env)
    require(not any(env.get(k) for k in ("CL", "_CL_", "CFLAGS", "CXXFLAGS")))
    paths = r["compiler_sdk_paths"]
    roots = [Path(paths["compiler"]).parent, Path(paths["vc_tools_install_dir"]) / "include",
             Path(paths["vc_tools_install_dir"]).parents[2] / "Auxiliary/VS/include",
             Path(paths["windows_sdk_dir"]) / "Include" / build.WINDOWS_SDK]
    check_include(env["INCLUDE"], roots[1:])
    fields = ("commands", "generator", "pch", "pch_headers", "compiler_sdk_paths",
              "vcvars_ver", "winsdk", "runtime_logs", "inputs_before", "control_inputs",
              "toolchain_inputs_before", "sources_before")
    data = {field: r[field] for field in fields}
    data["tools"] = {str(p): tree(p) for p in roots}
    # VsDevCmd may append the launcher's complete search path a second time.
    # Check every raw directory above. Only fold a byte-identical repeat of
    # the selected parent path, keeping the compiler environment untouched.
    include = env["INCLUDE"]
    if parent_env is not None:
        inherited = [v for k, v in parent_env.items() if k.upper() == "INCLUDE"]
        if len(inherited) == 1 and include == inherited[0] + ";" + inherited[0]:
            include = inherited[0]
    data["include"] = include
    # The Ninja graph pins /arch, FP mode, defines and per-file options.
    # Also compare the generated PCH wrapper before importing the old tree.
    graph = ("CMakeFiles/rules.ninja",
             "CMakeFiles/ae3_generated.dir/cmake_pch.cxx",
             "CMakeFiles/ae3_generated.dir/cmake_pch.hxx")
    data["graph"] = {n: build.retry_access(sha, out / "build" / n) for n in graph}
    prefix = "build ae3_generated: phony "
    ninja = build.retry_access((out / "build/build.ninja").read_bytes)
    data["graph"]["build.ninja"] = hashlib.sha256(ninja).hexdigest()
    line, = [s.removeprefix(prefix) for s in ninja.decode("utf-8").splitlines() if s.startswith(prefix)]
    objects = [(out / "build" / n).relative_to(out / TARGET) for n in line.split()]
    names = {p.name: p.as_posix() for p in objects}
    sources = r["sources_before"]
    require(len(names) == len(objects) == len(sources) + 1 and
            set(names) == {Path(p).name + ".obj" for p in sources} | {"cmake_pch.cxx.obj"})
    data["objects"] = names
    return data


def artifacts(out, data, pool=None):
    files = tree(out / "build", pool)
    require(all(files.get(name) == digest for name, digest in data["graph"].items()))
    base = TARGET.relative_to("build").as_posix() + "/"
    actual = {name for name in files if name.startswith(base) and name.lower().endswith(".obj")}
    require(actual == {base + name for name in data["objects"].values()})
    for name in [*actual, base + "cmake_pch.cxx.pch", ".ninja_log", ".ninja_deps"]:
        info = (out / "build" / name).stat()
        require(info.st_size and info.st_nlink == 1)
    return files


def profile_pin(data):
    return hashlib.sha256(json.dumps(data, sort_keys=True).encode()).hexdigest()


def seal(out, expected, renew=False, jobs=None, *, parent_env=None):
    fresh = profile(out, True, jobs, parent_env=parent_env)
    require(profile_pin(fresh) == expected)
    raw = json.dumps([1, fresh, artifacts(out, fresh)], sort_keys=True).encode()
    receipt = out / RECEIPT
    if renew and (receipt.exists() or receipt.is_symlink()):
        # Only the caller's resume of an unpinned pending seal may renew, after the
        # profile and artifacts above were validated again. The old receipt must be
        # exactly the receipt computed now or a true prefix of it (an interrupted
        # write, possibly empty). Anything else stays in place and gets no pin.
        info = receipt.lstat()
        require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and info.st_size <= len(raw)
                and not (getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT))
        with receipt.open("rb") as stream:
            old = stream.read(len(raw) + 1)
        require(raw.startswith(old))
        if old == raw:
            return hashlib.sha256(raw).hexdigest()
        try:
            build.set_aside(receipt)
        except build.BuildError as exc:
            raise OSError(str(exc)) from exc
    with receipt.open("xb") as stream:
        stream.write(raw)
    return hashlib.sha256(raw).hexdigest()


INVALID = (OSError, ValueError, TypeError, KeyError, IndexError, RuntimeError)


def predecessor(work, name):
    """Only the directory parked by this fresh build may supply objects."""
    prefix = work.name + ".abgebrochen-"
    require(isinstance(name, str) and name.startswith(prefix)
            and name[len(prefix):].isascii() and name[len(prefix):].isdecimal())
    parked = work.with_name(name)
    require(parked.resolve(strict=True) == parked and parked.is_dir())
    return parked


def copy_build(previous, out, prior, stored, jobs, emit):
    # Keep directory traversal serial and bound in-flight file operations.
    # Join every worker before checking the copy or falling back to a clean build.
    pending = deque()
    with ThreadPoolExecutor(max_workers=min(jobs, 4)) as pool:
        def schedule(source, target):
            if len(pending) >= 32:
                try:
                    pending.popleft().result()
                except OSError as exc:
                    # copytree would otherwise attribute the worker error to the next file.
                    raise RuntimeError(str(exc)) from exc
            pending.append(pool.submit(build.retry_access, shutil.copy2, source, target))

        require(artifacts(previous, prior, pool) == stored)
        # Copy only the verified build tree, never prior scripts or the completion report.
        # An interrupted copy is outside the directory recognised by --resume.
        staged = archive_path(build.set_aside(out))
        build.set_aside(staged / "build")
        emit("EE-Phase: copy", flush=True)
        shutil.copytree(previous / "build", staged / "build", symlinks=True, copy_function=schedule)
        for future in pending:
            future.result()
        emit("EE-Phase: verify_copy", flush=True)
        require(artifacts(staged, prior, pool) == stored)
    return staged


def archive_path(path):
    """Keep parked objects accessible when the backup suffix crosses MAX_PATH."""
    if os.name != "nt":
        return path
    require(path.is_absolute() and ".." not in path.parts)
    name = str(path)
    if name.startswith("\\\\?\\"):
        return path
    if name.startswith("\\\\"):
        return Path("\\\\?\\UNC\\" + name[2:])
    return Path("\\\\?\\" + name)


def compatible_profile(out, prior, fresh, jobs, *, parent_env=None):
    # A speed selection changes scheduling only. Never edit either sealed profile.
    comparable = dict(prior, inputs_before=fresh["inputs_before"])
    if comparable == fresh:
        return True
    if dict(comparable, commands=fresh.get("commands")) != fresh:
        return False
    old, new = prior.get("commands"), fresh.get("commands")
    if (fresh.get("generator") != "Ninja" or type(jobs) is not int or jobs not in range(1, 33)
            or not isinstance(old, list) or len(old) != 2 or not isinstance(old[1], list)
            or len(old[1]) != 10 or not isinstance(old[0], list) or not old[0]):
        return False
    cmake, previous = old[0][0], old[1][6]
    tools = fresh["toolchain_inputs_before"]
    ninja = selected_ninja(parent_env)
    compiler = fresh["compiler_sdk_paths"]["compiler"]
    if (not isinstance(cmake, str) or cmake not in tools or compiler not in tools
            or str(ninja) not in tools or previous not in [str(n) for n in range(1, 33)]):
        return False
    # CMake records the spelling returned by MSVC (HostX64), while the pin
    # stores the filesystem spelling (Hostx64). Both profiles must still match exactly.
    flag = "-DCMAKE_CXX_COMPILER="
    if (not isinstance(old[0][-1], str) or not old[0][-1].startswith(flag)
            or old[0][-1][len(flag):].lower() != Path(compiler).as_posix().lower()):
        return False
    configure = [cmake, "-S", str(out), "-B", str(out / "build"), "-G", "Ninja",
                 "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_TRY_COMPILE_CONFIGURATION=Release",
                 "-DCMAKE_MAKE_PROGRAM=" + ninja.as_posix(),
                 old[0][-1]]
    prefix = [cmake, "--build", str(out / "build"), "--target", "ae3_generated", "--parallel"]
    return (old == [configure, prefix + [previous, "--", "-k", "1"]]
            and new == [configure, prefix + [str(jobs), "--", "-k", "1"]])


def restore(out, parked, fresh, emit=print, jobs=1, *, parent_env=None):
    state = build.retry_access(build.read_json, parked / build.STATE_FILE)
    require(isinstance(state, dict) and isinstance(state["completed"], list)
            and "ee-kompilierung" in state["completed"])
    require((parked / out.name).resolve(strict=True) == parked / out.name)
    parked = archive_path(parked)
    previous = parked / out.name
    raw = build.retry_access((previous / RECEIPT).read_bytes)
    require(hashlib.sha256(raw).hexdigest() == state["ee_pin"])
    version, prior, stored = json.loads(raw)
    old, new = prior["inputs_before"], fresh["inputs_before"]
    require(isinstance(old, dict))
    require(version == 1 and old.keys() == new.keys() and compatible_profile(out, prior, fresh, jobs, parent_env=parent_env))
    changed = {n for n in new if old[n] != new[n]}
    # A header or macro can invalidate all users of the PCH. Only individual
    # translation units may differ when restoring the previous object tree.
    require(changed.issubset(fresh["sources_before"]))
    staged = copy_build(previous, out, prior, stored, jobs, emit)
    for name in changed:
        obj = staged / TARGET / fresh["objects"][Path(name).name + ".obj"]
        obj.rename(staged / obj.name)

    # Recreated, byte-identical generated files otherwise invalidate the whole PCH.
    # Never touch the disc, checkout or toolchain.
    work = out.parent
    generated = work / "ee-sources/final/generated"
    for name, digest in new.items():
        path = Path(name)
        if name in changed or not path.is_relative_to(generated):
            continue
        source = parked / path.relative_to(work)
        info = path.lstat()
        require(info.st_nlink == 1 and source.resolve(strict=True) == source
                and build.retry_access(sha, source) == digest)
        os.utime(path, ns=(info.st_atime_ns, source.stat().st_mtime_ns))
    for name, digest in fresh["control_inputs"].items():
        path = Path(name)
        if path.is_relative_to(out):
            source = previous / path.relative_to(out)
            target = staged / path.relative_to(out)
            require(source.resolve(strict=True) == source and build.retry_access(sha, source) == digest
                    and build.retry_access(sha, target) == digest)
            os.utime(target, ns=(target.stat().st_atime_ns, source.stat().st_mtime_ns))
    retry_locked(staged.rename, out)
    return len(changed)


def prepare(step, state, env, log, executor, emit, jobs=1):
    out = step.output
    configure = ["--configure-only" if str(arg) == "--run" else arg for arg in step.command]
    emit("EE-Phase: configure", flush=True)
    if executor(configure, log, env, None):
        return None
    try:
        emit("EE-Phase: inputs", flush=True)
        fresh = profile(out, False, parent_env=env)
    except (CompilerEnvironmentUnavailable, PermissionError):
        raise
    except INVALID as exc:
        emit(f"  EE-Profil nicht bestätigt ({exc}).", flush=True)
        return None
    if state.get("ee_previous"):
        try:
            emit("EE-Phase: previous", flush=True)
            count = restore(out, predecessor(out.parent, state["ee_previous"]), fresh, emit, jobs, parent_env=env)
            emit(f"  EE-Bau geprüft. {count} von {len(fresh['sources_before'])} Quelldateien geändert.",
                 flush=True)
        except (PermissionError, shutil.Error):
            # A locked file or failed copy says nothing about the previous build's validity.
            raise
        except INVALID as exc:
            # schedule() preserves the original worker exception across copytree().
            if isinstance(exc.__cause__, PermissionError):
                raise exc.__cause__
            emit(f"  Keine Wiederverwendung ({exc}). Normaler Neubau.", flush=True)
            if out.exists():
                build.set_aside(out)
    return fresh
