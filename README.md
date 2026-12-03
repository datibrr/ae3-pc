# Ape Escape 3 PC

An unofficial native Windows port of *Ape Escape 3*. The original single-player campaign is the starting point. The long-term goal is to make it just as natural to revisit the game in your own language, play a randomized campaign, or catch monkeys with a friend.

**In development · December 3, 2026**  
The Windows build is playable internally. This repository is the public project page and will become the open-source home of the port. The first public source release is planned for when the single-player build is stable enough for others to test and build on. Original game assets will continue to come from each player’s own disc.

## Planned PC features

- **Quality of life.** Remappable controls, in-game settings, and a save editor.
- **Multiple languages.** Support for the European disc’s British English, French, German, Italian, and Spanish. Optional US English and Japanese voices and text are also under consideration for players who own the corresponding discs.
- **Widescreen and higher frame rates.** Smoother camera and character movement while preserving the original timing of jumps, gadget swings, and enemy attacks.
- **Randomizer and modding.** New ways to replay the campaign, change its rules, and build on the native port.
- **Multiplayer.** Local split-screen and, eventually, online co-op are long-term goals. Faithful single-player gameplay comes first.

<img width="1920" height="1004" alt="Ape Escape 3 PC" src="https://github.com/user-attachments/assets/e8af8519-802b-40bc-b944-4a60b74c848e" />

## Development progress

| Milestone | Current result |
| --- | --- |
| **100% of the initial function map translated** | All **21,147 functions** identified in the first analysis of the European executable were translated into C++. The current Windows build compiles **more than 25,000 original game functions**. |
| **~99.8% of original PAL speed** | A continuous run from startup into the forest, with audio enabled, averaged **49.9 of 50 PAL fields per second** over nearly seven minutes. |
| **Full PAL speed on measured gameplay routes** | The hub and forest averaged **19.26 ms per field**, and the castle gate averaged **18.04 ms**. All three met the original 20 ms target on average, with occasional slower frames. |

Internal playtests cover monkey captures, gadget training, transformations, boss combat, and progress that carries across sessions. A run that began with a blank memory card cleared the forest, saved through the in-game menu, and loaded that progress after a full restart. In a separate Free Play test, the Knight transformation defeated the first boss and caught White.

Current development is focused on verifying a full campaign playthrough, smoothing out the remaining frame-time spikes, and checking that saves, audio, and controls behave consistently throughout the game.

## How the native port works

Early prototypes recreated individual systems by hand. The current port uses **static recompilation**. The original PS2 executable is translated from MIPS machine code into C++ and compiled for Windows. The game’s own routines drive the player, gadgets, enemies, and scripts. A PC runtime supplies the graphics, audio, input, and memory-card services those routines expect.

Recorded inputs let the same sequence run across different builds. Game state and images can then be compared at the same moment, down to where a character resurfaces after swimming or which catches survive a checkpoint restart.

## Original game data

Development targets the **European PlayStation 2 release (SCES-53642)**. The port reads models, textures, animation, music, and scripts from the player’s own disc image. Original assets and generated game code stay local.

## Credits

The port builds on [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and contributors. It also uses graphics components from [PCSX2](https://pcsx2.net/), which serves as a reference for checking the European game’s original behavior.

<sub>AI coding assistants have contributed substantially to the reverse engineering, implementation, and testing. A project of this scale would have been out of reach without their help.</sub>

*Ape Escape 3 PC is an independent fan project unaffiliated with Sony Interactive Entertainment. Ape Escape and its original content belong to their respective rights holders.*
