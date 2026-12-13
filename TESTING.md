# Ape Escape 3 PC · Beta test checklist

Use a fresh folder and a separate save for testing. A short report on
one reproducible issue is useful even if you cannot finish the checklist.
Mark untested items as **not tested**.

## Setup

- [ ] Record the Windows ZIP filename, Windows version, CPU, RAM, GPU,
      display refresh rate and, on laptops, AC or battery power.
- [ ] Extract the ZIP to a writable path of at most 80 Windows path
      characters. Leave 12 GB free in addition to your ISO. For a Unicode
      setup comparison, repeat with a short folder name containing Unicode.
- [ ] Open `AE3.cmd`. Select your own European SCES-53642 ISO. Note which
      tools were already installed and whether guided installation worked.
- [ ] Record the build preset, parallel jobs, time to the play screen and
      any interruptions. If setup failed, note which step failed and
      whether **Resume build** worked.

## Gameplay

- [ ] Start with 1×, Original (50 FPS), VSync off and sound on.
      Check language selection, the title screen and the options menu.
- [ ] Start a new game. Check movement, camera, first capture, hub arrival,
      Warp Pod instructions and channel selection.
- [ ] Save in a free slot, close the game normally, start it again and load
      that slot. Confirm the stage, progress and ability to move.
- [ ] Test the keyboard and a physical controller if available. Check
      selection by name, reconnection, remapping and reset.
- [ ] Try Esc, F10 and F11. The overlay shows presented FPS, including
      generated frames, alongside PAL speed. Full speed is 100%.
- [ ] Repeat one short route in 4:3 and 16:9. Keep the resolution and
      frame rate fixed for this comparison.
- [ ] If the baseline works, try 2× and then 3×. Separately test a higher
      FPS target and VSync. Restart the game after each launcher change.
      Note artifacts on fast turns, delayed input or sound changes.

## Reporting an issue

[Open an issue](https://github.com/datibrr/ae3-pc/issues/new/choose).
Include the relevant items below. If a save fails, preserve the original
card and session locally and see [the recovery guide](README.md#recovering-a-save-after-a-crash).

- Package name and Windows version
- CPU, RAM, active GPU and refresh rate
- Stage, character and exact steps to reproduce
- Resolution, aspect ratio, target FPS, VSync and input device
- Observed FPS **and** game speed percentage during a slowdown
- Expected result, actual result and whether the problem repeats
- Time since launch and duration of the issue
- Exact error message or a short redacted log excerpt
- For graphics initialization or GPU selection, include the OpenGL renderer
  line from stdout.log and the Direct3D 11 renderer line from stderr.log
  if present. On dual-GPU laptops, record both lines.

Build logs are in `local/launcher-build.log` and `local/release-build/logs/`.
Game logs are in the matching `local/game/session-…` folder. Remove
usernames, personal paths and device identifiers. Never upload an ISO,
extracted files, memory cards, generated game code, memory dumps or
entire session folders.
