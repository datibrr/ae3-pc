# Release build provenance

`recompiler-build-receipt.json` records the build of the prebuilt PAL command-line tool. Every admitted source path is relative to the patched compiler source tree. The build arguments use placeholders for the source, dependencies and outputs. The original build used the repository's `prepare_recompiler.py` recipe. Its instructions are in `tools/recomp_feasibility_codex/pal_recompiler/README.md`. The receipt gives the exact source revision and tree fingerprint for every compiler dependency.

`iop-build-receipt.json` is the original receipt for the prebuilt IOP archive. Its object names are relative to the IOP build directory. The source inputs are documented by `tools/recomp_feasibility_codex/host_release/iop/manifest.json`.

`recompiler-dependencies/` contains the root notices from the five dependency trees used by the compiler. Each notice is linked to its source revision and byte hash in the compiler receipt. The libdwarf root notice references further notices in the pinned source tree, including `src/lib/libdwarf/LIBDWARFCOPYRIGHT` and `src/lib/libdwarf/LGPL.txt`. The source recipe expects the pinned dependency checkouts, including toml11 submodules.
