# Ape Escape 3 PC · v0.2.1

This Windows beta updates the installer. It retries temporary Windows file
locks that could interrupt a build, including the vector-code setup step
during a RecompLauncher update. If setup is still blocked, the launcher
explains where it stopped and how to continue.

## Updating

Finish saving and close the game before updating. Setup rebuilds the game
locally from your European PS2 disc image (SCES-53642). For manual ZIP
updates, use a fresh folder and follow the [save instructions](README.md#saves-and-updates).

Hardware and scene complexity affect performance. The game can still run
below full PAL speed (50 Hz), even at 1× internal resolution. We are working
to improve performance across hardware and resolution settings.
