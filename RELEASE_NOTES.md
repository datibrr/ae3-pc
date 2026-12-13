# Ape Escape 3 PC · v0.2.0-beta.1

This Windows beta updates the first-run setup and how the launcher handles
an interrupted build.

## Setup

- **Play** in RecompLauncher opens the AE3 launcher directly. The blank
  Command Prompt that stayed open during setup is gone.
- Setup accepts short, writable folder paths with Unicode characters.
- Setup tests Visual Studio before the build starts. If VsDevCmd returns
  status 255, setup retries with a private search path and checks that MSVC
  can compile and link a Windows program. Your system PATH stays unchanged.
- When you resume a build, setup checks the outputs of steps it already
  completed. It repeats steps whose outputs are missing. If the source or
  header contents have changed, it saves the old compiler output and starts
  that stage again.
- The launcher detects runtime files that belong to a different package
  and directs you to set up the current version.

## Recomp Achievements

The game can report 43 achievements to RecompLauncher when the launcher
provides an achievement session. Loading an existing save reports earlier
progress separately. Availability depends on the list being enabled in
RecompLauncher. You can play without an achievement session.

## Updating from the first beta

Save in the game and close it normally before updating. For an in-place
RecompLauncher update, select your European PS2 ISO (SCES-53642) again
to rebuild. Setup copies the previous memory card into the new installation
and keeps the previous game folder as a backup. For a manually downloaded
ZIP, follow the [save transfer instructions](README.md#saves-and-updates).

## Known issues

The film editor can still close the game on entry. Some optional modes,
including the monkey throwing minigame and Mesal Gear Solid, may stop on entry. Some menus
and stages can stutter, particularly above 1× internal resolution.
Audio can briefly crackle while saving.

For system requirements, setup and reporting an issue, see
[README.md](README.md) and [TESTING.md](TESTING.md).
