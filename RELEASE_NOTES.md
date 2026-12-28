# Ape Escape 3 PC for Windows · v0.2.5

## Gameplay performance

We reduced the work the CPU does when the game reads and writes memory and processes geometry. On our test laptop, the biggest improvement so far was in the snow festival scene at 3× resolution. **Twelve seconds of gameplay took 12.9 seconds, down from 14.8 seconds.** Across both runs, the number of fields taking 30 ms or more dropped from 26 to zero.

| Test scene | Internal resolution | v0.2.4 baseline | Update candidate | Slowest second of gameplay, before → after |
| --- | ---: | ---: | ---: | ---: |
| Snow festival | 3× | 81.1% | 92.9% | 76.7% → 86.1% |
| Harbor | 1× | 87.2% | 97.8% | 82.4% → 93.7% |
| Studio D, facing the video wall | 3× | 71.8% | 79.1% | 68.2% → 75.3% |

These percentages measure game speed relative to the original PAL game. At 100%, one second of gameplay takes one second on your PC. Press **F10** and watch the speed percentage. The FPS counter includes generated frames and can stay high even when the game slows down. If you see slowdowns at 2× or 3×, try 1× under **Display** in the launcher. Some areas can still slow down at 1×.

Studio D still ran below full speed throughout the test. Of the 400 fields in each version, 86 took at least 30 ms before the update and 30 did after. All 400 still exceeded the 20 ms target.

We tested internal Windows builds on one laptop with the same inputs twice per version, reversing the order on the second pass. We measured 12 seconds of gameplay per run in the snow, 5.6 seconds in the harbor and 4 seconds in Studio D. We excluded time spent saving test data. **You may still see slowdowns depending on your hardware, settings and the area you're playing in.** We're continuing to work on performance.

## Achievements

The game now tracks **Behind the Scenes** when you collect all 20 scene books from the bookshop on one save. The game now reports the installed package version to RecompLauncher when it connects.

## Updating

Keep your European ISO (SCES-53642) available. If you use RecompLauncher, leave v0.2.4 in its original folder and keep `local/release-build` and your compiler. Setup can now reuse previously generated source files and unchanged parts of the PC runtime. It checks the files and build settings first. If it cannot verify them, it rebuilds the affected parts. Updating from v0.2.3 or earlier requires a full build. Moving or renaming the folder can trigger a full rebuild. A fresh ZIP installation always needs a full build.

1. Save in game, exit normally and wait for the launcher to finish. Back up `local/game/profile/slot0.ps2` outside the installation folder. This file holds all your save slots.
2. If you use RecompLauncher, update in place. If you use the ZIP, extract it to a new empty folder and run `AE3.cmd`. After setup, close both launchers and copy your backup to the same relative path in the new installation. Back up any existing card separately first.
3. Load your save and confirm your progress before removing the old installation. Keep your backup.

### Resuming setup

If setup stops, keep your ISO and build folder in place. Close any other app using the folder. Choose **Try again** if the launcher cannot read your progress. Select **Resume build** or choose **Yes** when prompted. If an update stopped before the first step and no resume option appears, select the same ISO again. Setup checks the previous build before reusing its files.

Setup checks completed steps and can restart at the first one with missing or damaged files. For example, if the final executable is incomplete, setup can link it again without recompiling the game when the existing build files pass verification. Checking those files can take a little while.

Setup uses the Visual Studio installation it found, including Community if you have the required components. If Visual Studio cannot report its settings, fix the reported error and resume setup.

If an update fails while replacing the game folder, setup now tries to put your previous installation back. If the game folder is missing and a previous update left a saved card behind, the launcher explains how to restore it before starting a new build.

## Known issues

**Monkey Movie Studio, Monkey See, Monkey Throw and Mesal Gear Solid can still crash.** Save, exit normally and relaunch before trying these modes. A crash can discard progress from the current session, even after an in-game save.
