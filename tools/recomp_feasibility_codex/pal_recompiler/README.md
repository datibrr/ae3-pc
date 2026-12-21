# PAL recompiler

The Windows package includes a ready-to-use `prebuilt/recompiler/ps2_recomp.exe`. To inspect its sources, start at [manifest.json](manifest.json). It records the upstream PS2Recomp commit, the 13 patches in application order, line endings and file hashes. The corresponding build record is in [the source offer](../../../licenses/source-offer/recompiler-build-receipt.json).

## Prepare the Windows sources

From the extracted Windows ZIP, choose a new output directory under `local`. This step only prepares the tool sources. It requires no game image.

```powershell
$recipe = './tools/recomp_feasibility_codex/pal_recompiler/prepare_recompiler.py'
python -B $recipe --upstream ./external/PS2Recomp --output ./local/recomp-cli-source
```

The Windows snapshot contains 291 source files. The manifest covers an upstream tree with 296 entries. The five omitted Vita modules are listed in the build record. They are unused by the Windows tool.

## Rebuild the recompiler

In an x64 Visual Studio developer shell with CMake and Ninja, provide the five dependency checkouts described by `tool_dependencies` in the manifest. Use their recorded commits and initialize the toml11 submodules. The cache directory must contain `elfio-src`, `toml11-src`, `fmt-src`, `libdwarf-src` and `rabbitizer-src`.

```powershell
python -B $recipe --upstream ./external/PS2Recomp --deps ./local/recompiler-deps --output ./local/recomp-cli --build-tool
```

The build runs the [synthetic CLI tests](../test_body_ranges.py). For a game build, [the preparation script](../host_release/prepare_ee_sources.py) uses the player's own disc and the [assembly checks](../pal_first_delta/assemble_ee_sources.py). The [VU0 input list](../pal_first_delta/vu0_columns.json) specifies nine operations across six generated source files.
