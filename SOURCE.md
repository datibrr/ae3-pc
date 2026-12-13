# Source for Ape Escape 3 PC

This repository contains the port sources for Windows v0.1.0-beta.1. The repository uses descriptive names for diagnostics and the public graphics build path. Its patch and source checksums reflect those edits. The Windows ZIP includes the exact sources used by its installer.

| Component | Source |
| --- | --- |
| Windows runtime changes and per-object source variants | [Runtime objects](release/host-source/ae3_objects/) |
| Runtime, I/O processor and recompiler | [Runtime](release/host-source/ps2xRuntime/) · [IOP](release/host-source/ps2xIOP/) · [Recompiler](release/host-source/ps2xRecomp/) |
| Windows launcher and local build tools | [Launcher](tools/release/) · [Host build recipes](tools/recomp/host_release/) |
| Graphics bridge, vector recompilation and component notices | [PCSX2 bridge sources](licenses/PCSX2/source/) · [Notices](licenses/PCSX2/notices/) · [Source offer](licenses/source-offer/) |

The Windows release asset supplies the complete setup and its build inputs, including the pinned upstream tree, dependency archives, PAL metadata and bundled tools. Use the Windows ZIP to build with your own European PS2 disc image (SCES-53642). The snapshot is provided for reading and reviewing the port code.

Original game files and game code generated from the disc stay on the player's PC. The project's own code uses the [GNU General Public License v3.0](LICENSE-GPL-3.0.txt). See the third-party notices shipped with the Windows ZIP for the license terms and exact source references for its components.
