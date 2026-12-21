# Source for Ape Escape 3 PC

This repository contains the port sources for Windows v0.2.4. The source files shared with the Windows ZIP retain their package paths and contents.

Windows ZIP SHA-256 `bf8802d9e75bcd06bcae3149518ea97e300944eb2c7ab5ca72505c4d4d9edd4e`.

| Component | Source |
| --- | --- |
| Windows runtime changes and per-object source variants | [Runtime objects](release/host-source/ae3_objects/) |
| Runtime, I/O processor and recompiler | [Runtime](release/host-source/ps2xRuntime/) · [IOP](release/host-source/ps2xIOP/) · [Recompiler recipe](tools/recomp_feasibility_codex/pal_recompiler/README.md) |
| Windows launcher and local build tools | [Launcher](tools/release/) · [Host build recipes](tools/recomp_feasibility_codex/host_release/) |
| Recomp Achievements integration and pinned SDK | [Achievements](tools/recomp_achievements/) |
| Graphics bridge, vector recompilation and component notices | [PCSX2 bridge sources](licenses/PCSX2/source/) · [Notices](licenses/PCSX2/notices/) · [Source offer](licenses/source-offer/) |

## Building the Windows game

Use the extracted [Windows release ZIP](https://github.com/datibrr/ae3-pc/releases/tag/v0.2.4) for setup. It includes the PAL address tables, four additional PAL metadata files, two vector code templates, the pinned upstream tree, prebuilt tools and the Python runtime. Setup checks its inputs against `ae3-build-inputs.json`. The GitHub source archive alone cannot run setup.

The [Windows build script](tools/release/build_from_iso.py) runs 13 steps in this version. Steps 1 to 7 prepare the game sources and build the runtime and interface. Step 8 compiles the game code. Step 9 [optimizes 200 frequently used units](tools/release/ee_hot.py) from a [fixed list](tools/release/ee_hot.json). Step 10 links the executable. Steps 11 to 13 collect licenses, assemble the runtime and check the result.

## Checking the sources

- **PAL recompiler.** Follow the [compiler instructions](tools/recomp_feasibility_codex/pal_recompiler/README.md) to apply 13 patches to the upstream sources in the Windows ZIP. The copy under `release/host-source/ps2xRecomp` is the unpatched base. All 291 Windows files in the prepared tree matched the [compiler build record](licenses/source-offer/recompiler-build-receipt.json).
- **Graphics bridge.** Use the [recipe for the bundled archives](licenses/PCSX2/source/gs/prepare.py) from the extracted Windows ZIP. All 24 files produced by the patch matched the [graphics manifest](licenses/PCSX2/source/gs/manifest.json) and the copies under `prebuilt/gs/source`. The [archive record](licenses/PCSX2/source/archive-recipes.json) explains how the bundled PCSX2 archive differs from the original build input.
- **I/O processor.** The [build manifest](tools/recomp_feasibility_codex/host_release/iop/manifest.json) lists the sources, patches and object files for the [IOP library](licenses/source-offer/iop-build-receipt.json).

For manual source preparation, use a standard Python 3.11 installation and Git for Windows. The launcher includes its own Python runtime for normal setup.

Original game files and game code generated from the disc stay on the player's PC. The project's own code uses the [GNU General Public License v3.0](LICENSE-GPL-3.0.txt). See the third-party notices shipped with the Windows ZIP for the license terms and exact source references for its components. See also [Third-party notices](THIRD_PARTY_NOTICES.md).
