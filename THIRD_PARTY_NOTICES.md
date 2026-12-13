# Third-party notices

The port uses the GNU General Public License v3.0
([license text](LICENSE-GPL-3.0.txt)). The components below retain their own
copyright notices and terms.

| Component | Notices and source |
| --- | --- |
| Recomp Achievements by Ripalda | [SDK source and license](https://github.com/elripalda/RecompAchievements/tree/3b95f14d195a56e24cc12608d52b408398bd561a). Builds with achievement support include the source and notices for the SDK, cJSON and rcheevos in `tools/recomp_achievements/upstream/`. |
| PS2Recomp by ran-j and contributors | License (Windows ZIP, `external/PS2Recomp/LICENSE`), pinned source (Windows ZIP, `external/PS2Recomp/`), [patched runtime source](release/host-source/), and [build recipes](tools/recomp_feasibility_codex/host_release/). |
| PCSX2 and linked libraries | [GPLv3](licenses/PCSX2/COPYING.GPLv3), [LGPLv3](licenses/PCSX2/COPYING.LGPLv3), and [notices for fmt, WIL, fast_float, XZ Utils, Zstandard, libpng, IJG JPEG, zlib, and Xbyak](licenses/PCSX2/notices/). See the source archives (Windows ZIP, `prebuilt/pcsx2-archives/`) and [graphics bridge recipe](tools/recomp_feasibility_codex/gs_pipelined_presentation_codex/source_build/). |
| PCSX2 IPU and libmpeg2 VLC tables | [License texts and attribution](release/host-source/ps2xRuntime/third_party/pcsx2_bdec/LICENSES/), alongside the [source](release/host-source/ps2xRuntime/third_party/pcsx2_bdec/). |
| ARMSX2 contributors | The port uses their work on EE and VU arithmetic. [License](licenses/ARMSX2-COPYING.GPLv3). |
| FFmpeg 8.1 | [LGPLv2.1 text](licenses/ffmpeg/COPYING.LGPLv2.1), source archive (Windows ZIP, `prebuilt/ffmpeg-source/ffmpeg-8.1.tar.xz`), and [Windows build recipe](tools/recomp_feasibility_codex/host_release/deps/build_mpeg2_msvc.sh). |
| raylib, Dear ImGui, rlImGui, and Font Awesome Free | Notices in the dependency trees (Windows ZIP, `prebuilt/host-deps/`) and source archives (Windows ZIP, `prebuilt/ui-archives/`). |
| Python | Python Software Foundation and bundled notices (Windows ZIP, `python/LICENSE.txt`); [CPython source](https://github.com/python/cpython/tree/v3.11.9). |
| Tcl and Tk 8.6.12 | [Tcl terms](licenses/Tcl-8.6.12.terms), Tk terms (Windows ZIP, `python/tcl/tk8.6/license.terms`), [Tcl source](https://github.com/tcltk/tcl/tree/core-8-6-12), and [Tk source](https://github.com/tcltk/tk/tree/core-8-6-12). |
| OpenSSL 3.0.13 | Copyright 1998–2024 The OpenSSL Authors. [Apache 2.0 text](licenses/OpenSSL-3.0.13.txt) and [source](https://github.com/openssl/openssl/tree/openssl-3.0.13). |
| Microsoft Visual C++ runtime | The Windows CPython distribution includes Microsoft runtime libraries under Microsoft's terms. See the [CPython Windows distribution documentation](https://docs.python.org/3.11/using/windows.html#the-embeddable-package). |
| pycdlib 1.21.0 and pyelftools 0.33 | pycdlib license (Windows ZIP, `python/site-packages/pycdlib-1.21.0.dist-info/licenses/COPYING`) and pyelftools license (Windows ZIP, `python/site-packages/pyelftools-0.33.dist-info/licenses/LICENSE`). Their Python source is in site-packages (Windows ZIP, `python/site-packages/`). |
| PS2Recomp build dependencies and IOP archive | [Release build provenance](licenses/source-offer/README.md), [dependency notices](licenses/source-offer/recompiler-dependencies/), and the [pinned compiler build recipe](tools/recomp_feasibility_codex/pal_recompiler/README.md). |
| SQLite 3.45.1 | Bundled with the CPython Windows runtime. [SQLite 3.45.1 release information](https://sqlite.org/releaselog/3_45_1.html). |
| AMD FidelityFX CAS | License and attribution in the included shader source (Windows ZIP, `prebuilt/gs-resources/shaders/common/ffx_a.h`). |

## PS2Recomp sources for Windows

The Windows package includes a verified snapshot of the pinned PS2Recomp
source tree and the patched host sources used by the port. The upstream
Git database and five binary modules for the Vita build are omitted.
The local build checks the remaining sources and the original source-tree
fingerprints before preparing the recompiler.

## Rebuild the graphics bridge and microVU

The included PCSX2 source archive omits WinPixEventRuntime. The graphics
bridge builds the Direct3D 11 target and does not use WinPix. The [archive
and recipe receipt](licenses/PCSX2/source/archive-recipes.json) records the
filtered archive and the recipe changes that select it. Use the recipes in
`licenses/PCSX2/source` with the archives in `prebuilt/pcsx2-archives`.

Run these commands from the package root in an x64 Visual Studio developer
shell with MSVC 14.44.35207, Windows SDK 10.0.26100.0, CMake and Ninja.

```powershell
python -B licenses/PCSX2/source/gs/build.py --archives prebuilt/pcsx2-archives --out local/gs-build
python -I -B licenses/PCSX2/source/microvu/build.py --archives prebuilt/pcsx2-archives --out local/microvu-build
```

The shipped binaries were built from the original archives. The standalone
Direct3D 11 graphics bridge has also been rebuilt on Windows from the filtered
archive included here. The rebuild did not replace the shipped binary.
