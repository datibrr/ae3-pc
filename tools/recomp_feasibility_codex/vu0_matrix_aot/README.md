# VU0 whole matrix block

This portable form of CLAUDE1's AOT2 generator reproduces the exact native-checked
Core and private include. Pass an unchanged Owner Core and your own local
4096-byte VU0 code image explicitly:

```powershell
python tools/recomp_feasibility_codex/vu0_matrix_aot/make_vu0_matrix_aot2.py `
  --core $ownerCore --vu0-code $vu0Code --out $newOutput
```

Inputs must match the hashes in `manifest.json`; the output directory must be
new. Input, instruction-shape and output-hash checks finish before any output is
created. The tool emits a Core, one include, a patch and a source-only receipt.
It neither edits its inputs nor compiles or runs the result.

The block contains 17 original pairs: four columns of MULAx/MADDAy/MADDAz/MADDw,
then a delay NOP. E is set on pair 15. Values and flags still use the existing
Unit0 `Ps2VuFmacCalculate` arithmetic. With no stalls in this proven shape, the
generator derives the final pipeline/ready/latest-writer state instead of
maintaining it one cycle at a time. Completion is at entry cycle +19, PC 0x88.
Full 4096-byte code memory is required: a shorter image changes the original
PC-wrap behavior. Unsupported entries decline before committing local results;
the original interpreter then starts from the untouched state.

The generated source retains the exact native-tested `matrixAotHits` scalar
witness. It adds no diagnostic environment profile, changes no VU1 adapter,
Runtime, public header, Engine11 configuration, EE scheduling or device timing.

Local evidence records 12 real VU0 entry/ACC-overflow combinations with identical
functional endpoints and one AOT hit each. Additional controls cover Unit1,
budget 18, repeated execution, changed code and start PC 8. Repeated `execute()`
covers a nonzero entry cycle but resets the write sequence to zero; a nonzero
entry write sequence remains a separate, untested case. Existing Owner
regressions passed: 35 prefix cases, eight real VU1 calls, 14 real-Memory checks
per Core, 23 lifecycle checks and nine foreign-write assertions.

Warm ABBA measurements on two inputs observed 2.25–2.29× for `execute()` alone
(about 2.7–2.8 µs versus 1.2 µs). Reset, EE-context copies, startup and complete
game frames were excluded. This is a component result; the live short/full RAM
gate and whole-frame performance are not claimed by this package.

Source reproduction produced byte-identical Core/include/patch outputs and
rejected changed Core and full-image inputs before creating their output
directories. `manifest.json` records the evidence hashes. Captured code bytes,
generated sources, native objects and executables remain local and untracked.

The optional [normal-column patch](normal_columns.patch) follows
[form13_arithmetic.patch](form13_arithmetic.patch). Apply both with
`git apply -p0` in the same source copy before running the generator.
The patch uses four binary32 lanes at once for exponents 96 through 157
and maps denormals to signed zero. Other magnitudes use the existing
Form13 arithmetic. The emitted block keeps the original cycle, register,
pipeline and flag commit. Build the Core with strict floating-point
semantics, as in the verified native link.

The resulting include was reproduced byte for byte. On the native Core,
38 archived endpoints and 48 synthetic edge states matched. The component
ABBA measured 0.90 to 0.30 µs on two archived inputs. This variant has
yet to be measured in-game.

The optional [shared matrix subroutine](normal_clip_subroutine.patch)
applies to the generated `ps2_vu0_hot_blocks.inc` after the straight
`0348` and `04b0` bodies are generated. Use LF line endings in the
generated include before applying this patch. The patch checks the
input magnitudes and retains the existing sequence for other inputs.
It places the three pending FMAC flag writes in their original slots
and preserves the JR return and its delay pair. The code is shared by
both callers. The compiled include matched all 23 hot-block fixtures
and 14 additional boundary states. Game timing remains to be verified.
