# SPDX-License-Identifier: GPL-3.0-only
"""Prepare exactly two local copied lookups. No build, native execution or game boot.

The Runtime bridge patch and this generator contain no original instruction bytes.
Original bytes and generated source are emitted only below the explicit local root.
"""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import time

ELF_SHA = 'aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f'
EXE_SHA = '22755762cc3104031c82be671c7daae925d8a1ca9c238bd09b9cbadbaeb867d5'
BUILD_SHA = '7f848340b0e1e817330dfe7b3b47b6cb756f612fb0a39e45780fb2080477ac46'
TEST_SHA = 'a946a4c3062eb6e17abc4fe57901330bd9b74d2f2d2c590e5d6d9a5466b85de4'
NATIVE_TEST_SHA = '1eec4ff0a5eded6a05fdad7cd338268d803a5fa4c358a10fd8aead7d2ed1f4d5'
PROVIDER_SHA = 'f297bd86dcdc1940ed26c26e073d155a8db217412862b8083f976f4de82dfa09'
LOOKUPS = [
    dict(name='CopiedSyscallLookup', source=0x6a1c00, entry=0x80075000, copied=816,
         copy_sha='3812e2924e67b94a294d790deee44b51e4ee7b6eb2bb9aa9899380ce006cd5a2',
         body_sha='54f62b154c338983a808a7dce0b8261c215f125b1342e4016b9213654eb8e817',
         cpp_sha='0f477119ed6f3179267ac565f70d92738d43fd430ac1c8ed36a6d7b9e0dc2692'),
    dict(name='CopiedTimerLookup', source=0x6a2a38, entry=0x80076000, copied=1856,
         copy_sha='91fea21c5fbac87ffaa363b2810520e72a916b9dcd79f35033036a548e19c914',
         body_sha='1e32a3d914e753d748421bdc583316f2c07ac090cacf3d7e6bd8f178ec3632bf',
         cpp_sha='49a3bd5a94cb70d686a5707b417c772c75c60ea6e9403b6971a1e03405a64809'),
]


def seal(path):
    return dict(bytes=path.stat().st_size, sha256=hashlib.sha256(path.read_bytes()).hexdigest())


def mini_elf(body, address):
    names = b'\0.text\0.shstrtab\0'
    data_at = 0x100
    names_at = data_at + len(body)
    shoff = (names_at + len(names) + 3) & ~3
    image = bytearray(shoff + 3 * 40)
    ident = b'\x7fELF' + bytes((1, 1, 1, 0, 0)) + bytes(7)
    struct.pack_into('<16sHHIIIIIHHHHHH', image, 0, ident, 2, 8, 1, address, 52, shoff, 0, 52, 32, 1, 40, 3, 2)
    struct.pack_into('<IIIIIIII', image, 52, 1, data_at, address, address, len(body), len(body), 5, 0x100)
    image[data_at:data_at + len(body)] = body
    image[names_at:names_at + len(names)] = names
    struct.pack_into('<IIIIIIIIII', image, shoff + 40, 1, 1, 6, address, data_at, len(body), 0, 0, 4, 0)
    struct.pack_into('<IIIIIIIIII', image, shoff + 80, 7, 3, 0, 0, names_at, len(names), 0, 0, 1, 0)
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('elf', 'recompiler', 'local-root', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    historical_options = ('build-report', 'cli-test-report', 'native-test-report',
                          'tlb-saved-evidence', 'timer-saved-evidence')
    for name in historical_options:
        parser.add_argument('--' + name, type=Path)
    parser.add_argument('--source-only', action='store_true',
                        help='Generate the exact release sources without the archived research probes')
    parser.add_argument('--source-snapshot', action='append', default=[], metavar='ORIGINAL=SNAPSHOT',
                        help='Explicit exact historical snapshot of prepare_whole_call.py or whole_call_probe.cpp only')
    args = parser.parse_args()
    supplied_history = [name for name in historical_options if getattr(args, name.replace('-', '_')) is not None]
    if args.source_only:
        if supplied_history or args.source_snapshot:
            parser.error('--source-only does not take historical evidence or source overrides')
    elif len(supplied_history) != len(historical_options):
        missing = [name for name in historical_options if name not in supplied_history]
        parser.error('the historical mode requires ' + ', '.join('--' + name for name in missing))
    root, output = args.local_root.resolve(strict=True), args.output.resolve()
    if args.source_only and root != (Path(__file__).resolve().parents[2] / 'local').resolve():
        parser.error('--source-only needs the current checkout’s local/ as --local-root')
    if not root.is_dir() or not args.output.is_absolute() or output == root or not output.is_relative_to(root):
        parser.error('--output must be an absolute new directory strictly below --local-root')
    output.mkdir(parents=True, exist_ok=False)
    report = dict(complete=False, commands=[], errors=[], generated_code_compiled=False,
                  generated_code_executed=False, game_starts=0, g4b_gate_passed=False,
                  native_test_is_prior_component_evidence=not args.source_only,
                  provenance=('PAL ELF and exact checked generated sources' if args.source_only
                              else 'Existing exact EXE plus exact successful build/test snapshots; no Git commit is a build proof'))
    if args.source_only:
        report['source_only'] = True
    inputs = {}
    source_snapshots = {}
    substitutions = {}
    report['requested_source_snapshots'] = args.source_snapshot
    bodies = []
    sources = []

    def remember(path, expected=None, historical=False):
        original = path.resolve()
        if historical and original in source_snapshots:
            snapshot = source_snapshots[original]
            if expected is None:
                raise ValueError('Historical source snapshot has no expected fingerprint: ' + str(original))
            current = remember(snapshot, expected)
            replacement = dict(original=str(original), snapshot=str(snapshot), expected=expected,
                               snapshot_fingerprint=current, scope='Historical tool-source substitution only')
            if str(original) in substitutions and substitutions[str(original)] != replacement:
                raise ValueError('Historical source snapshot has conflicting expectations: ' + str(original))
            substitutions[str(original)] = replacement
            return current
        path = path.resolve(strict=True)
        current = seal(path)
        if expected is not None and current != expected:
            raise ValueError('Input fingerprint differs: ' + str(path))
        if str(path) in inputs and inputs[str(path)] != current:
            raise ValueError('Input changed during preparation: ' + str(path))
        inputs[str(path)] = current
        return current

    try:
        remember(Path(__file__))
        allowed_sources = {Path(__file__).resolve().with_name(name)
                           for name in ('prepare_whole_call.py', 'whole_call_probe.cpp')}
        for specification in args.source_snapshot:
            original, separator, snapshot = specification.partition('=')
            if not separator or not original or not snapshot:
                raise ValueError('--source-snapshot requires ORIGINAL=SNAPSHOT')
            original, snapshot = Path(original).resolve(), Path(snapshot).resolve(strict=True)
            if original not in allowed_sources or original in source_snapshots or not snapshot.is_file():
                raise ValueError('Duplicate, unavailable or disallowed historical tool-source snapshot: ' + str(original))
            source_snapshots[original] = snapshot
        if remember(args.elf)['sha256'] != ELF_SHA:
            raise ValueError('Pinned PAL ELF hash differs: ' + str(args.elf))
        translator = remember(args.recompiler)
        if not args.source_only:
            for path, expected in ((args.build_report, BUILD_SHA), (args.cli_test_report, TEST_SHA),
                                   (args.native_test_report, NATIVE_TEST_SHA)):
                if remember(path)['sha256'] != expected:
                    raise ValueError('Pinned artifact hash differs: ' + str(path))
            if translator['sha256'] != EXE_SHA:
                raise ValueError('Pinned translator hash differs: ' + str(args.recompiler))
            build = json.loads(args.build_report.read_text())
            tests = json.loads(args.cli_test_report.read_text())
            native = json.loads(args.native_test_report.read_text())
            if (build['exit_code'] != 0 or not build['sources_unchanged']
                    or build['source_hashes_before'] != build['source_hashes_after']
                    or build['executable']['sha256'] != EXE_SHA):
                raise ValueError('Pinned build snapshot is not successful/unchanged for this EXE')
            if (not tests['complete'] or len(tests['cases']) != 13
                    or not all(case['passed'] and case['inputs_unchanged'] for case in tests['cases'])
                    or not any(row['sha256'] == EXE_SHA for row in tests['inputs_before'].values())):
                raise ValueError('Pinned thirteen-case recompiler test gate differs')
            if not native['complete'] or native['exit_code'] != 0 or native['timedout'] or not native['inputs_unchanged']:
                raise ValueError('Pinned prior native lookup component test is incomplete')
            evidences = []
            for path, lookup in zip((args.tlb_saved_evidence, args.timer_saved_evidence), LOOKUPS):
                remember(path)
                evidence = json.loads(path.read_text())
                if evidence['source_copy_sha256'] != lookup['copy_sha'] or len(evidence['checkpoints']) != 8:
                    raise ValueError('Saved copy evidence has the wrong source/extent/count')
                if not all(row['copied_equal_original'] for row in evidence['checkpoints']):
                    raise ValueError('Saved copied bytes differ')
                if lookup['entry'] == 0x80075000:
                    if not (evidence['inputs_stable'] and evidence['all_copy_regions_byte_equal']
                            and evidence['all_slot91_point_to_lookup']):
                        raise ValueError('TLB lookup Saved evidence is incomplete')
                    declared = [(row['path'], dict(bytes=row['bytes'], sha256=row['sha256'])) for row in evidence['inputs']]
                else:
                    if not evidence['complete'] or not evidence['inputs_unchanged']:
                        raise ValueError('Timer lookup Saved evidence is incomplete')
                    declared = list(evidence['inputs_before'].items())
                for path, expected in declared:
                    remember(Path(path), expected, historical=True)
                evidences.append(evidence)
            unused = set(source_snapshots) - {Path(name) for name in substitutions}
            if unused:
                raise ValueError('Unused historical source snapshot: ' + ', '.join(map(str, sorted(unused))))
        raw = args.elf.read_bytes()
        if raw[:6] != b'\x7fELF\x01\x01' or struct.unpack_from('<H', raw, 18)[0] != 8:
            raise ValueError('Expected ELF32 little-endian MIPS')
        ph = struct.unpack_from('<I', raw, 28)[0]
        size, count = struct.unpack_from('<HH', raw, 42)
        for number, lookup in enumerate(LOOKUPS):
            matches = []
            for index in range(count):
                kind, offset, virtual, _, length = struct.unpack_from('<IIIII', raw, ph + index * size)
                if kind == 1 and virtual <= lookup['source'] <= virtual + length - lookup['copied']:
                    start = offset + lookup['source'] - virtual
                    matches.append(raw[start:start + lookup['copied']])
            if len(matches) != 1 or len(matches[0]) != lookup['copied']:
                raise ValueError('Copied source not uniquely file-backed')
            copied = matches[0]
            body = copied[:56]
            if (hashlib.sha256(copied).hexdigest() != lookup['copy_sha']
                    or hashlib.sha256(body).hexdigest() != lookup['body_sha']):
                raise ValueError('Pinned source/body hashes differ')
            bodies.append(body)
            directory = output / f'lookup_{number}'
            directory.mkdir()
            view = directory / 'view.elf'
            view.write_bytes(mini_elf(body, lookup['entry']))
            mapping = directory / 'functions.csv'
            with mapping.open('x', encoding='utf-8', newline='') as stream:
                writer = csv.writer(stream)
                writer.writerow(['Name', 'Start', 'End', 'Size', 'BodyRanges'])
                writer.writerow([lookup['name'], hex(lookup['entry']), hex(lookup['entry'] + 56), 56,
                                 f'{lookup["entry"]:#x}:{lookup["entry"] + 56:#x}'])
            generated = directory / 'generated'
            config = directory / 'config.toml'
            config.write_text('[general]\n' + f'input = {json.dumps(view.as_posix())}\n'
                f'ghidra_output = {json.dumps(mapping.as_posix())}\noutput = {json.dumps(generated.as_posix())}\n'
                'single_file_output = false\noutput_worker_threads = 1\nimplicit_name_stubs = false\n'
                'patch_syscalls = false\npatch_cop0 = false\npatch_cache = false\nstubs = []\nskip = []\nentry_points = []\n', encoding='utf-8')
            for path in (view, mapping, config):
                remember(path)
            command = [str(args.recompiler.resolve()), str(config)]
            started = time.monotonic()
            attempt = dict(command=command, cwd=str(directory), exit_code=None)
            report['commands'].append(attempt)
            with (directory / 'stdout.log').open('xb') as stdout, (directory / 'stderr.log').open('xb') as stderr:
                process = subprocess.run(command, cwd=directory, stdout=stdout, stderr=stderr, timeout=30)
            attempt.update(exit_code=process.returncode, elapsed_seconds=time.monotonic() - started)
            if process.returncode:
                raise RuntimeError('Copied lookup translation failed')
            cpp_files = list(generated.glob('*.cpp'))
            functions = [path for path in cpp_files if path.name != 'register_functions.cpp']
            if len(functions) != 1 or len(cpp_files) != 2:
                raise ValueError('Exactly one real function TU and an excluded registry are required')
            function = functions[0]
            source = function.read_text()
            actual = {int(pc, 16): int(word, 16) for pc, word in re.findall(
                r'(?m)^\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]+)', source)}
            expected = {lookup['entry'] + i: struct.unpack_from('<I', body, i)[0] for i in range(0, 56, 4)}
            counters = re.findall(r'Functions processed:\s*(\d+),\s*recompiled:\s*(\d+),\s*stubs:\s*(\d+),\s*skipped:\s*(\d+),\s*decode failures:\s*(\d+)', (directory / 'stdout.log').read_text())
            if (actual != expected or re.search(r'throw\s|TODO|Unsupported|Unimplemented', source)
                    or not counters or any(tuple(map(int, row)) != (1, 1, 0, 0, 0) for row in counters)):
                raise ValueError('Exact-word/placeholder/counter gate failed')
            registry = (generated / 'register_functions.cpp').read_text()
            bindings = re.findall(r'g_ps2RecompiledFunctionTable\[\d+\] = (\w+); // 0x([0-9a-fA-F]+)', registry)
            symbol = lookup['name'] + f'_0x{lookup["entry"]:08x}'
            if set(bindings) != {(symbol, f'{lookup["entry"]:08x}'), (symbol, f'{lookup["entry"] + 16:08x}')} or len(bindings) != 2:
                raise ValueError('Callable/resume exports differ from the proven two entries')
            if seal(function)['sha256'] != lookup['cpp_sha']:
                raise ValueError('TU differs from the exact source used in prior native probes')
            sources.append(dict(path=str(function), role='actual generated lookup', **seal(function)))
        provider = output / 'copied_lookup_provider.cpp'
        text = PROVIDER_TEMPLATE
        for number, body in enumerate(bodies):
            text = text.replace('@BODY' + str(number) + '@', ','.join(f'0x{byte:02x}' for byte in body))
        provider.write_text(text, encoding='utf-8', newline='\r\n')
        if seal(provider)['sha256'] != PROVIDER_SHA:
            raise ValueError('Provider differs from the exact prior native-tested source')
        sources.append(dict(path=str(provider), role='immutable byteguard provider', **seal(provider)))
        report.update(complete=True, additional_runtime_sources=sources,
                      excluded_registries=[str(output / f'lookup_{i}/generated/register_functions.cpp') for i in range(2)],
                      lookups=LOOKUPS, required_definition='PS2X_VERIFIED_COPIED_LOOKUP=1',
                      required_abi='Same x64/C++20/MD flags and runtime definitions; PS2X_STRICT_RETURN_DIAGNOSTICS=0',
                      expected_body_guard_bytes_each=56, mutable_tables_guarded=False,
                      returned_timer_or_tlb_bodies_bound=False, original_public_headers_modified=0)
    except Exception as error:
        report['errors'].append(dict(type=type(error).__name__, message=str(error)))
    finally:
        after = {}
        for name in inputs:
            try:
                after[name] = seal(Path(name))
            except Exception as error:
                report['errors'].append(dict(type=type(error).__name__, message=str(error), input=name))
        report.update(inputs_before=inputs, inputs_after=after, inputs_unchanged=inputs == after,
                      historical_source_substitutions=list(substitutions.values()),
                      unused_source_snapshots=sorted(str(path) for path in source_snapshots if str(path) not in substitutions))
        report['complete'] = report['complete'] and not report['errors'] and inputs == after
        report['artifacts'] = {str(path.relative_to(output)): seal(path) for path in output.rglob('*') if path.is_file()}
        (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(json.dumps({key: report.get(key) for key in ('complete', 'inputs_unchanged', 'errors', 'additional_runtime_sources')}))
    return 0 if report['complete'] else 1


# PROVIDER_TEMPLATE is inserted below from the native-tested provider, with all
# copyrighted byte-array elements removed. The local ELF supplies those bytes.
PROVIDER_TEMPLATE = '#include "copied_lookup_provider.h"\n#include "ps2x/iop/research_failure.h"\n#include <array>\n#include <sstream>\nvoid CopiedSyscallLookup_0x80075000(uint8_t *,R5900Context *,PS2Runtime *);\nvoid CopiedTimerLookup_0x80076000(uint8_t *,R5900Context *,PS2Runtime *);\nnamespace copied_lookup {\nnamespace {\nstruct ImmutableBody {\n    uint32_t entry, resume, physical;\n    const std::array<uint8_t,56> *expected;\n    PS2Runtime::RecompiledFunction native;\n};\n// These private generated bytes are local game data. Never publish them.\nstatic constexpr std::array<uint8_t,56> bytes_0={@BODY0@};\nstatic constexpr std::array<uint8_t,56> bytes_1={@BODY1@};\nstatic const ImmutableBody bodies[]={\n    {0x80075000u,0x80075010u,0x75000u,&bytes_0,CopiedSyscallLookup_0x80075000},\n    {0x80076000u,0x80076010u,0x76000u,&bytes_1,CopiedTimerLookup_0x80076000},\n };\n}\nPS2Runtime::RecompiledFunction resolve(const PS2Runtime &runtime,uint32_t address) {\n    for(const auto &body:bodies) {\n        if(address!=body.entry&&address!=body.resume) continue;\n        // The pinned public API lacks a const RDRAM getter; this view never writes.\n        const uint8_t *ram=const_cast<PS2Memory &>(runtime.memory()).getRDRAM();\n        size_t mismatch=0;\n        while(ram&&mismatch<body.expected->size()&&ram[body.physical+mismatch]==(*body.expected)[mismatch]) ++mismatch;\n        if(!ram||mismatch!=body.expected->size()) {\n            std::ostringstream error;\n            error<<"Copied lookup code mismatch target_pc=0x"<<std::hex<<address\n                 <<" body_entry=0x"<<body.entry<<" code_offset=0x"<<mismatch;\n            throw ps2x::iop::research::UnimplementedService(error.str());\n        }\n        return body.native;\n    }\n    return nullptr;\n}\n}\n'

if __name__ == "__main__":
    raise SystemExit(main())
