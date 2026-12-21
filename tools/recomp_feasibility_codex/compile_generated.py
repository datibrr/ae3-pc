"""Prepare, or optionally compile, sealed PS2Recomp output as MSVC x64 objects.

The default and --prepare-only create a new isolated CMake project and report.
--configure-only produces the Ninja build description without compiling its objects.
--run additionally configures and compiles it; generated game code is never run.
Successful compilation does not establish linkage, supported instructions, boot,
or gameplay. Generated unsupported-instruction throws can compile successfully.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time


HEADER_SUFFIXES = {'.h', '.hpp', '.hh', '.hxx', '.inc', '.inl'}
# MSVC appends or prepends these options outside the recorded build commands.
FOREIGN_TOOL_FLAGS = frozenset({'CL', '_CL_', 'LINK', '_LINK_'})
# Der Release-Treiber setzt AE3_VS_INSTALL auf die gefundene VS-2022-Installation (auch Community usw.).
VS_BUILD_TOOLS = Path(os.environ.get('AE3_VS_INSTALL')
                      or 'C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools')
VS_DEV_CMD = VS_BUILD_TOOLS / 'Common7/Tools/VsDevCmd.bat'
NINJA = VS_BUILD_TOOLS / 'Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe'


_final_name = None
if os.name == "nt":
    import ctypes
    from ctypes import wintypes
    import msvcrt

    _final_name = getattr(ctypes.WinDLL("kernel32"), "GetFinalPathNameByHandleW", None)
    if _final_name is not None:
        _final_name.argtypes = [wintypes.HANDLE, wintypes.LPWSTR, wintypes.DWORD, wintypes.DWORD]
        _final_name.restype = wintypes.DWORD


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def _snapshot_paths(generated, upstream, harness, template, runtime_macros):
    sources = sorted(generated.rglob('*.cpp'))
    paths = set(sources)
    paths.update(path for path in generated.rglob('*')
                 if path.is_file() and path.suffix.lower() in HEADER_SUFFIXES)
    for folder in ('ps2xRuntime/include', 'ps2xRuntime/src/lib/Kernel', 'ps2xIOP/include'):
        paths.update(path for path in (upstream / folder).rglob('*')
                     if path.is_file() and path.suffix.lower() in HEADER_SUFFIXES)
    paths.update((harness, template))
    if runtime_macros is not None:
        paths.add(runtime_macros)
    return sources, paths


def snapshot(generated, upstream, harness, template, runtime_macros):
    sources, paths = _snapshot_paths(generated, upstream, harness, template, runtime_macros)
    resolved = {}
    hashes = {}
    for path in sorted(paths):
        name = str(path.resolve())
        resolved[path] = name
        hashes[name] = sha(path)
    return [resolved[path] for path in sources], hashes


def _read_block(paths):
    buf = ctypes.create_unicode_buffer(264)
    prefix = "\\\\?\\"
    pairs = []
    for path in paths:
        text = str(path)
        # Reuse the open file for the canonical name only for ordinary short paths.
        if (path.is_absolute() and len(path.drive) == 2 and path.drive[0].isascii()
                and path.drive[0].isalpha() and ":" not in text[2:]
                and len(text.encode("utf-16-le", "surrogatepass")) < 496
                and not any(part.endswith((" ", ".")) for part in path.parts)):
            with path.open("rb") as stream:
                size = _final_name(msvcrt.get_osfhandle(stream.fileno()), buf, len(buf), 0)
                if 0 < size < len(buf) and buf.value == prefix + text:
                    pairs.append((path, text, hashlib.file_digest(stream, "sha256").hexdigest()))
                    continue
        name = str(path.resolve())
        pairs.append((path, name, sha(path)))
    return pairs


def verification_snapshot(generated, upstream, harness, template, runtime_macros, jobs=1):
    if _final_name is None:
        return snapshot(generated, upstream, harness, template, runtime_macros)
    sources, paths = _snapshot_paths(generated, upstream, harness, template, runtime_macros)
    resolved = {}
    hashes = {}
    ordered = sorted(paths)
    workers = min(4, jobs) if type(jobs) is int and jobs in range(1, 33) else 1
    # Each worker owns its name buffer. Merge in compiler order even when reads finish out of order.
    if workers == 1:
        blocks = [_read_block(ordered)]
    else:
        stride = (len(ordered) + workers - 1) // workers
        chunks = (ordered[i:i + stride] for i in range(0, len(ordered), stride))
        with ThreadPoolExecutor(max_workers=workers) as pool:
            blocks = list(pool.map(_read_block, chunks))
    for block in blocks:
        for path, name, digest in block:
            resolved[path] = name
            hashes[name] = digest
    return [resolved[path] for path in sources], hashes


def stage_headers(upstream, dest, inputs, controls):
    # Reinstalling a package can refresh every header timestamp. Keep Ninja's
    # dependencies local so only verified copies need their timestamps restored.
    for name, digest in inputs.items():
        source = Path(name)
        if not source.is_relative_to(upstream) or source.suffix.lower() not in HEADER_SUFFIXES:
            continue
        target = dest / source.relative_to(upstream)
        target.parent.mkdir(parents=True, exist_ok=True)
        with source.open('rb') as src, target.open('xb') as dst:
            shutil.copyfileobj(src, dst)
        if sha(target) != digest:
            raise RuntimeError(f'Header changed during preparation: {source}')
        controls[str(target)] = digest


def changes(before, after):
    return {
        'added': sorted(after.keys() - before.keys()),
        'removed': sorted(before.keys() - after.keys()),
        'changed': sorted(path for path in before.keys() & after.keys()
                          if before[path] != after[path]),
    }


def cmake_literal(value):
    if any(char in value for char in ';\r\n'):
        raise ValueError('CMake paths must not contain semicolons or line breaks')
    delimiter = '='
    while ']' + delimiter + ']' in value:
        delimiter += '='
    return '[' + delimiter + '[' + value + ']' + delimiter + ']'


def toolset_pin(value):
    parts = value.split('.')
    if len(parts) not in (3, 4) or not all(part.isdigit() for part in parts):
        raise argparse.ArgumentTypeError('expected a dotted numeric version such as 14.44.35207')
    return value


def without_foreign_flags(env):
    """Return a copy without the four MSVC flag variables, in any letter case."""
    return {name: value for name, value in env.items() if name.upper() not in FOREIGN_TOOL_FLAGS}


def environment_script_text(vcvars_ver=None, winsdk=None):
    """Return the fixed VsDevCmd child script; pins are appended only when requested."""
    pins = ''.join(f' -{name}={value}' for name, value in (('vcvars_ver', vcvars_ver), ('winsdk', winsdk))
                   if value is not None)
    return (f'@echo off\ncall "{VS_DEV_CMD}" -no_logo -arch=x64 -host_arch=x64{pins} >nul\n'
            'if errorlevel 1 exit /b %errorlevel%\nset\n')


def msvc_environment_command():
    cmd = Path(os.environ.get("SystemRoot", "C:/Windows")) / "System32/cmd.exe"
    # Run the fixed script in its working directory. cmd never parses the build path.
    return [str(cmd), "/d", "/v:off", "/u", "/c", r".\msvc_environment.cmd"]


def parse_msvc_environment(data, *, preserve_case=False):
    try:
        text = data.decode("utf-16-le").removeprefix("\ufeff")
    except UnicodeError:
        raise ValueError("VsDevCmd did not return a valid UTF-16LE environment") from None
    env = {}
    for line in text.split("\n"):
        name, separator, value = line.removesuffix("\r").partition("=")
        if separator and name:
            env[name if preserve_case else name.upper()] = value
    return env


def log_tail(path):
    with path.open('rb') as stream:
        stream.seek(0, 2)
        stream.seek(max(0, stream.tell() - 6000))
        return stream.read().decode('utf-8', errors='replace')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True, help='New output directory; must not exist')
    parser.add_argument('--generated', type=Path, required=True, help='Completed generator output directory')
    parser.add_argument('--stage-headers', action='store_true',
                        help='Compile against verified build-local copies of the upstream headers')
    parser.add_argument('--upstream', type=Path, required=True, help='Pinned PS2Recomp source directory')
    parser.add_argument('--cmake', help='CMake executable; otherwise use PATH or the local VS2022 copy')
    parser.add_argument('--generator', choices=('Visual Studio 17 2022', 'Ninja'),
                        default='Visual Studio 17 2022')
    parser.add_argument('--pch', action='store_true', help='Precompile the two shared headers for every TU')
    parser.add_argument('--grouped-ninja', action='store_true',
                        help='Use experimental grouped MSVC invocations with the Ninja generator and PCH')
    parser.add_argument('--no-runtime-logs', action='store_true',
                        help='Omit the three EE logging and function tracker definitions')
    parser.add_argument('--runtime-macros', type=Path,
                        help='Use a sealed replacement for ps2_runtime_macros.h in this build')
    parser.add_argument('--parallel', type=int, choices=range(1, 33), default=1)
    parser.add_argument('--vcvars-ver', type=toolset_pin,
                        help='Ninja only: require this MSVC toolset version from VsDevCmd')
    parser.add_argument('--winsdk', type=toolset_pin,
                        help='Ninja only: require this Windows SDK version from VsDevCmd')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--prepare-only', action='store_true', help='Prepare without starting CMake (default)')
    mode.add_argument('--configure-only', action='store_true', help='Configure Ninja without building the target')
    mode.add_argument('--run', action='store_true', help='Configure and compile objects; never execute game code')
    args = parser.parse_args()
    if (args.vcvars_ver or args.winsdk) and args.generator != 'Ninja':
        parser.error('--vcvars-ver and --winsdk apply to the Ninja generator only')
    if args.configure_only and args.generator != 'Ninja':
        parser.error('--configure-only requires the Ninja generator')
    if args.grouped_ninja and (args.generator != 'Ninja' or not args.pch):
        parser.error('--grouped-ninja requires Ninja and --pch')
    phases = 2 if args.run else int(args.configure_only)
    out, generated, upstream = args.out.resolve(), args.generated.resolve(), args.upstream.resolve()
    runtime_macros = args.runtime_macros.resolve() if args.runtime_macros is not None else None
    harness = Path(__file__).resolve()
    template = harness.with_name('compile_generated.cmake')
    if not generated.is_dir() or not upstream.is_dir():
        parser.error('--generated and --upstream must be existing directories')
    if out.exists() or out.is_relative_to(generated) or out.is_relative_to(upstream):
        parser.error('--out must be new and outside the generator and upstream directories')
    required = (generated / 'ps2_recompiled_functions.h', generated / 'ps2_recompiled_stubs.h',
                generated / 'register_functions.cpp', upstream / 'ps2xRuntime/include/ps2_runtime.h',
                upstream / 'ps2xRuntime/include/ps2_runtime_macros.h',
                upstream / 'ps2xRuntime/src/lib/Kernel/Stubs/Unimplemented.h',
                upstream / 'ps2xIOP/include/ps2x/iop/iop_types.h', template)
    if runtime_macros is not None:
        required += (runtime_macros,)
    missing = [str(path) for path in required if not path.is_file()]
    if missing:
        parser.error('Missing required input: ' + ', '.join(missing))
    cmake = args.cmake or shutil.which('cmake')
    if not cmake:
        cmake = str(VS_BUILD_TOOLS / 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe')
    resolved_cmake = shutil.which(cmake)
    if not resolved_cmake:
        parser.error('CMake executable not found; pass --cmake')
    cmake = str(Path(resolved_cmake).resolve())
    if args.generator == 'Ninja' and (not NINJA.is_file() or not VS_DEV_CMD.is_file()):
        parser.error('Ninja requires the existing VS2022 BuildTools Ninja and VsDevCmd.bat')
    out.mkdir(parents=True, exist_ok=False)
    configure = [cmake, '-S', str(out), '-B', str(out / 'build'), '-G', args.generator]
    build = [cmake, '--build', str(out / 'build'), '--target', 'ae3_generated']
    if args.generator == 'Ninja':
        configure.extend(['-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_TRY_COMPILE_CONFIGURATION=Release',
                          '-DCMAKE_MAKE_PROGRAM=' + NINJA.as_posix()])
        build.extend(['--parallel', str(args.parallel), '--', '-k', '1'])
    else:
        configure.extend(['-A', 'x64'])
        build.extend(['--config', 'Release', '--parallel', str(args.parallel), '--', '/nodeReuse:false'])
    if args.grouped_ninja:
        from compile_ninja_groups import command
        build = command(out)
    commands = [configure, build]
    sources, inputs_before, control_inputs = [], {}, {}
    report = dict(complete=False, prepared=False, prepare_only=phases == 0,
                  generated=str(generated), upstream=str(upstream), output=str(out),
                  generator=args.generator, parallel=args.parallel, pch=args.pch,
                  **{key: value for key, value in (('vcvars_ver', args.vcvars_ver), ('winsdk', args.winsdk))
                     if value is not None},
                  runtime_logs=not args.no_runtime_logs,
                  runtime_macros=str(runtime_macros) if runtime_macros is not None else None,
                  pch_headers=['ps2_recompiled_functions.h', 'ps2_runtime_macros.h'] if args.pch else [],
                  sources_before=sources, inputs_before=inputs_before,
                  control_inputs=control_inputs,
                  commands=commands, runs=[], compiled=False, game_executions=0,
                  linked=False, compilation_proves_execution=False,
                  unsupported_instruction_throws_may_compile=True, errors=[])
    if args.grouped_ninja:
        report['grouped_ninja'] = True
        control_inputs[build[2]] = sha(Path(build[2]))
    report_path = out / 'report.json'
    exit_code = 0

    def record_error(stage, error):
        nonlocal exit_code
        report['errors'].append(dict(stage=stage, type=type(error).__name__, message=str(error)))
        report.setdefault('error', str(error))
        if exit_code == 0:
            exit_code = 1

    def save_report():
        report_path.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')

    def emit_message(message):
        try:
            encoding = sys.stdout.encoding or 'utf-8'
            printable = message.encode(encoding, errors='replace').decode(encoding)
            print(printable, flush=True)
        except Exception as error:
            record_error('output', error)
            try:
                sys.stderr.write(message.encode('ascii', errors='backslashreplace').decode('ascii') + '\n')
                sys.stderr.flush()
            except Exception as fallback_error:
                record_error('output-fallback', fallback_error)

    stage = 'prepare'
    child_environment = without_foreign_flags(os.environ)
    toolchain_inputs = {}
    report['toolchain_inputs_before'] = toolchain_inputs
    try:
        save_report()
        toolchain_inputs[str(Path(cmake))] = sha(Path(cmake))
        sources, inputs_before = verification_snapshot(generated, upstream, harness, template, runtime_macros, jobs=args.parallel)
        if len(sources) < 2:
            raise ValueError('Expected generated function code as well as register_functions.cpp')
        report.update(sources_before=sources, inputs_before=inputs_before,
                      cmake_sha256=sha(Path(cmake)))
        if args.generator == 'Ninja':
            toolchain_inputs.update({str(path): sha(path) for path in (NINJA, VS_DEV_CMD)})
            if phases:
                stage = 'toolchain-environment'
                # The fixed, local VS script runs only in a child. Its full `set`
                # output stays in memory and is never printed or written to disk.
                environment_script = out / 'msvc_environment.cmd'
                with environment_script.open('x', encoding='ascii', newline='\r\n') as stream:
                    stream.write(environment_script_text(args.vcvars_ver, args.winsdk))
                control_inputs[str(environment_script)] = sha(environment_script)
                environment_command = msvc_environment_command()
                environment_run = dict(command=environment_command, exit_code=None)
                report['environment_setup'] = environment_run
                save_report()
                started = time.monotonic()
                setup_environment = child_environment
                setup_environment.pop('VSCMD_DEBUG', None)  # VS debug mode writes full environment logs.
                setup_environment['VSCMD_SKIP_SENDTELEMETRY'] = '1'
                try:
                    environment_result = subprocess.run(
                        environment_command, cwd=out, env=setup_environment,
                        capture_output=True, check=False)
                    environment_run['exit_code'] = environment_result.returncode
                    if environment_result.returncode:
                        exit_code = environment_result.returncode
                        raise RuntimeError(f'VsDevCmd exited with status {exit_code}; environment output withheld')
                finally:
                    environment_run['seconds'] = time.monotonic() - started
                child_environment = without_foreign_flags(parse_msvc_environment(environment_result.stdout))
                if child_environment.get('VSCMD_ARG_TGT_ARCH') != 'x64':
                    raise RuntimeError('VsDevCmd did not select the x64 target')
                if args.vcvars_ver and child_environment.get('VCTOOLSVERSION') != args.vcvars_ver:
                    raise RuntimeError('VsDevCmd did not select the requested MSVC toolset')
                if args.winsdk and child_environment.get('WINDOWSSDKVERSION', '').rstrip('\\') != args.winsdk:
                    raise RuntimeError('VsDevCmd did not select the requested Windows SDK')
                compiler = shutil.which('cl.exe', path=child_environment.get('PATH', ''))
                if not compiler or not Path(compiler).resolve().is_relative_to(VS_BUILD_TOOLS.resolve()):
                    raise RuntimeError('VsDevCmd did not resolve the trusted VS2022 MSVC compiler')
                toolchain_inputs[str(Path(compiler).resolve())] = sha(Path(compiler))
                configure.append('-DCMAKE_CXX_COMPILER=' + Path(compiler).as_posix())
                report['compiler_sdk_paths'] = dict(
                    compiler=str(Path(compiler).resolve()),
                    vc_tools_install_dir=child_environment.get('VCTOOLSINSTALLDIR'),
                    windows_sdk_dir=child_environment.get('WINDOWSSDKDIR'),
                    windows_sdk_version=child_environment.get('WINDOWSSDKVERSION'))
                del environment_result
        report['toolchain_inputs_before'] = toolchain_inputs
        stage = 'prepare'
        include_root = upstream
        if args.stage_headers:
            include_root = out / 'headers'
            stage_headers(upstream, include_root, inputs_before, control_inputs)
        source_text = ['set(AE3_GENERATED_DIR ' + cmake_literal(generated.as_posix()) + ')',
                       'set(AE3_PS2RECOMP_ROOT ' + cmake_literal(include_root.as_posix()) + ')',
                       'set(AE3_GENERATED_PCH ' + ('ON' if args.pch else 'OFF') + ')',
                       'set(AE3_GENERATED_NO_LOGS ' + ('ON' if args.no_runtime_logs else 'OFF') + ')']
        if runtime_macros is not None:
            overlay = out / 'runtime_include' / 'ps2_runtime_macros.h'
            overlay.parent.mkdir()
            shutil.copyfile(runtime_macros, overlay)
            control_inputs[str(overlay)] = sha(overlay)
            if control_inputs[str(overlay)] != inputs_before[str(runtime_macros)]:
                raise RuntimeError('Runtime macro header changed during preparation')
            source_text.append('set(AE3_GENERATED_RUNTIME_MACROS ' + cmake_literal(overlay.as_posix()) + ')')
        source_text.append('set(AE3_GENERATED_SOURCES')
        source_text.extend('    ' + cmake_literal(Path(path).as_posix()) for path in sources)
        source_text.append(')')
        cmakelists = out / 'CMakeLists.txt'
        with cmakelists.open('xb') as stream:
            stream.write(template.read_bytes())
        source_list = out / 'generated_inputs.cmake'
        with source_list.open('x', encoding='utf-8', newline='\n') as stream:
            stream.write('\n'.join(source_text) + '\n')
        control_inputs.update({str(path): sha(path) for path in (cmakelists, source_list)})
        report.update(control_inputs=control_inputs, prepared=True)
        save_report()
        for index, command in enumerate(commands[:phases]):
            stage = 'configure' if index == 0 else 'compile'
            current_sources, current_inputs = verification_snapshot(generated, upstream, harness, template, runtime_macros, jobs=args.parallel)
            if current_sources != sources or current_inputs != inputs_before:
                raise RuntimeError('Compiler input set or hashes changed before the next command')
            if any(sha(Path(path)) != expected for path, expected in control_inputs.items()):
                raise RuntimeError('Prepared CMake inputs changed before the next command')
            if any(sha(Path(path)) != expected for path, expected in toolchain_inputs.items()):
                raise RuntimeError('Compiler toolchain changed before the next command')
            log = out / ('configure.log' if index == 0 else 'compile.log')
            run = dict(command=command, cwd=str(out), log=str(log), exit_code=None)
            report['runs'].append(run)
            save_report()
            started = time.monotonic()
            try:
                with log.open('x', encoding='utf-8') as stream:
                    result = subprocess.run(command, cwd=out, env=child_environment,
                                            stdout=stream, stderr=subprocess.STDOUT)
                    # Keep the actual process failure even if logging or reporting fails next.
                    if result.returncode:
                        exit_code = result.returncode
                    run['exit_code'] = result.returncode
            finally:
                run['seconds'] = time.monotonic() - started
            if result.returncode:
                record_error(stage, RuntimeError(f'Command exited with status {result.returncode}'))
            save_report()
            emit_message(f'Phase {index}: exit {result.returncode}; log {log}')
            if result.returncode:
                emit_message(log_tail(log))
            if exit_code:
                break
    except Exception as error:
        record_error(stage, error)
    except KeyboardInterrupt:
        report['interrupted'] = True
        exit_code = 130
    finally:
        try:
            sources_after, inputs_after = verification_snapshot(generated, upstream, harness, template, runtime_macros, jobs=args.parallel)
            report.update(sources_after=sources_after, inputs_after=inputs_after,
                          input_changes=changes(inputs_before, inputs_after))
            control_after = {path: sha(Path(path)) for path in control_inputs if Path(path).is_file()}
            report['control_changes'] = changes(control_inputs, control_after)
            toolchain_after = {path: sha(Path(path)) for path in toolchain_inputs if Path(path).is_file()}
            report['toolchain_inputs_after'] = toolchain_after
            report['toolchain_changes'] = changes(toolchain_inputs, toolchain_after)
            report['inputs_unchanged'] = (sources_after == sources and inputs_after == inputs_before
                                          and control_after == control_inputs
                                          and toolchain_after == toolchain_inputs)
            if not report['inputs_unchanged']:
                record_error('post-manifest', RuntimeError('Compiler input set or hashes changed'))
        except Exception as error:
            report['post_manifest_error'] = str(error)
            report['inputs_unchanged'] = False
            record_error('post-manifest', error)
        report['compiled'] = args.run and len(report['runs']) == 2 and all(
            run['exit_code'] == 0 for run in report['runs'])
        emit_message(f'Compile probe: {len(sources)} translation units; report {report_path}')
        report['complete'] = (exit_code == 0 and report['prepared'] and report['inputs_unchanged']
                              and not report['errors'] and len(report['runs']) == phases
                              and all(run['exit_code'] == 0 for run in report['runs']))
        if not report['complete'] and exit_code == 0:
            exit_code = 1
        report['exit_code'] = exit_code
        try:
            save_report()
        except Exception as error:
            record_error('report', error)
            report.update(complete=False, exit_code=exit_code)
            try:
                save_report()
            except Exception as retry_error:
                record_error('report-retry', retry_error)
    return exit_code


if __name__ == '__main__':
    sys.exit(main())
