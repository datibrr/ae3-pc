# Ape Escape 3 PC v0.2.4

**Updating from v0.2.3 or earlier requires one full rebuild.** Save in game, close the game and back up `local/game/profile/slot0.ps2` outside the installation folder. Keep your European ISO (SCES-53642) and enough free space for both installations.

## Gameplay

- Reduced CPU work during gameplay and reused image buffers to cut down on memory allocations at higher resolutions.
- On one laptop with an RTX 4070, a separate performance build averaged **99.9% of PAL speed** on a 30-second seaside route at 1×. The same laptop averaged **82.2%** with v0.2.3. We ran the route twice per version, with VSync off. Frame times still varied.
- Performance still varies by scene and hardware. Press **F10** to check game speed. If the game slows down, try a lower internal resolution under **Display** in the launcher before your next session.

## Setup and updates

- Step 8 now shows when setup is checking files, copying reusable files or compiling the game. Compilation progress appears once the compiler reports its workload.
- Future compatible updates in the same folder can reuse verified parts of this build. If the checks fail, setup rebuilds them.
- RecompLauncher settings now include internal resolution, target frame rate, VSync, performance stats and background controller input.

After updating, load your save before removing any backup. For a separate manual installation, follow [Saves and updates](README.md#saves-and-updates).
