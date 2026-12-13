# PCSX2 BDEC: source and license notices

This directory accompanies the imported BDEC kernel in
`ps2xRuntime/src/lib/bdec_import.h` and `original_mpeg2_vlc.h`.
The kernel has a separate per-InitState adapter; Memory owns DMA registers,
RAM/scratchpad writes, and output commits. It is not an unchanged PCSX2 runtime.

Upstream: [PCSX2](https://github.com/PCSX2/pcsx2), tag
[`v1.7.4988`](https://github.com/PCSX2/pcsx2/tree/v1.7.4988), Git tree
`8552a8983835612169a05398dac97b58c38bd983` (a tree ID).
The relative upstream paths and exact file SHA-256 values are in
[provenance.json](provenance.json); each source entry has a public raw-file URL.

| Upstream path at that tag | Imported or referenced material |
| --- | --- |
| `pcsx2/IPU/IPU_MultiISA.cpp` | Integer IDCT, clip/scan construction, DC/AC decoding, inverse quantization, BDEC resume/output machine |
| `pcsx2/IPU/IPU_MultiISA.h` | Macroblock and decoder-state declarations |
| `pcsx2/IPU/IPU.cpp` | BDEC parameter setup and nonlinear quantizer table |
| `pcsx2/IPU/IPU.h` | BDEC command fields |
| `pcsx2/IPU/mpeg2_vlc.h` | VLC/scan tables; retained as `original_mpeg2_vlc.h` |
| `pcsx2/Dmac.cpp`, `pcsx2/Dmac.h`, `pcsx2/IPU/IPUdma.cpp` | Reference for the separately written normal DMA3/SPR adapter |

The imported combined kernel is marked `GPL-3.0-or-later`. Retain the original
source-specific notices, including their LGPL-3.0-or-later and MPEG/libmpeg2
GPL-2.0-or-later wording; they are reproduced verbatim in:

- [PCSX2 source notice](LICENSES/PCSX2_IPU_MultiISA_NOTICE.txt):
  Copyright (C) 2002-2022 PCSX2 Dev Team; the source also credits Michel
  Lespinasse, Aaron Holtzman and modifications by Florin.
- [MPEG/libmpeg2 notice](LICENSES/MPEG2_VLC_NOTICE.txt):
  Copyright (C) 2000-2002 Michel Lespinasse;
  Copyright (C) 1999-2000 Aaron Holtzman; modified by Florin for PCSX2.
- [GNU GPL version 3](../../../../../LICENSE-GPL-3.0.txt) and
  [GNU LGPL version 3](../../../../../licenses/PCSX2/COPYING.LGPLv3), unchanged license texts.

Project adaptations move mutable globals into one kernel instance and route
external bit-buffer, FIFO, control and scheduling operations through a Port.
The adapter owns no second input cursor. Two explicit strict guards stop before
an indeterminate non-intra IDCT argument or an out-of-range intra clip-LUT read;
they do not invent saturation or decoder output. These adaptations are listed
separately from upstream sections in the provenance file.

This package contains source notices and import metadata only. It contains no
Ape Escape 3 executable, generated game code, media or other disc data.
