# Windows build from a European disc

Use the Windows release ZIP for a complete build. The source repository contains the port code for review. The ZIP also supplies the build tools, the Windows source snapshot and the dependency archives. Extract it to a writable folder and run `AE3.cmd`. Select your own European ISO, SCES-53642.

## Follow the build

[build_from_iso.py](../../release/build_from_iso.py) defines the steps and arguments. These are the files to check when investigating a slow or interrupted setup.

| Step | What happens | Main inputs |
| --- | --- | --- |
| 1 | Verify the disc and translate the game code into C++ | [EE preparation](prepare_ee_sources.py), [recompiler](../pal_recompiler/README.md), [assembly checks](../pal_first_delta/assemble_ee_sources.py) |
| 2 to 4 | Prepare macros, vector code and kernel tables | [Macros](prepare_ee_macros.py), [VU0](prepare_vu0.py), [tables](../prepare_copied_lookups.py) |
| 5 to 7 | Compile the runtime, the executable entry points and the interface | [Runtime](runtime/manifest.json), [runner](runner/manifest.json), [interface](ui/build_ui_archives.py) |
| 8 | Compile the translated game code | [Compilation](../compile_generated.py), [restart](../resume_generated.py), [reuse checks](../../release/ee_reuse.py) |
| 9 | Link the game | [Windows linker](link_windows.py) |
| 10 to 12 | Gather licenses, prepare the runtime folder and verify the result | [License collection](licenses/stage_licenses.py), [runtime settings](preview_profile.json), [preflight](../../recomp_release_preflight.py) |

The translated files depend on the disc. Keep your ISO, extracted files, generated sources and compiled game on your own computer.

## Check a build

- `ae3-build-inputs.json` in the ZIP lists the inputs that identify a build. [Package identity](../../release/package_identity.py) also tracks which changes require a new runtime.
- [Runtime sources](../../../release/host-source/) contain the Windows sources and the variants used by individual objects. The runtime manifest records the file paths and hashes for each object.
- The [IOP manifest](iop/manifest.json) identifies the I/O processor library. The [graphics build recipe](../gs_pipelined_presentation_codex/source_build/manifest.json) and [microVU recipe](microvu/README.md) describe their components.
- For a failed setup, check `local/launcher-build.log` in the installation folder. Save a copy before retrying. Remove personal paths before sharing excerpts.

## Updates

The first upgrade from v0.2.3 or earlier needs a full build. Later compatible builds can reuse verified files in the same folder. Changes to shared inputs or missing proof can require a full rebuild. Keep a separate backup of `local/game/profile/slot0.ps2` and check that the new build loads your save.
