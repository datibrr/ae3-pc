# Ape Escape 3 PC · v0.2.2-beta.1

- Improvements to log scrolling and clearer feedback during the local build.
- Launcher-only updates can reuse a compatible local game installation. This
  update changes the game runtime, so it requires a one-time rebuild.
- Added an opt-in setting for controller input when the game window is out of
  focus. Keyboard input still requires the game window to have focus.
- Normal area transitions no longer signal that a save was loaded to the
  Recomp Achievements SDK. The game signals a load when you use the load menu.

Finish saving and close the game before updating. For manual ZIP updates,
use a fresh folder and follow the [save instructions](README.md#saves-and-updates).
