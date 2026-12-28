<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="tools/release/beacon-2-5d.svg">
    <img src="tools/release/beacon-inverse.svg" width="88" height="88" alt="">
  </picture>
  <br>
  Ape Escape 3 PC
</h1>

<p align="center">
  <a href="https://github.com/datibrr/ae3-pc/releases/tag/v0.2.5"><img src="https://img.shields.io/badge/Windows-v0.2.5-0969da" alt="Windows v0.2.5"></a>
</p>

An unofficial native Windows port of *Ape Escape 3*. Play the single-player campaign with a keyboard or controller using **your own European PS2 disc image (SCES-53642)**.

**[Download the Windows beta](https://github.com/datibrr/ae3-pc/releases/tag/v0.2.5)** · **[Open in RecompLauncher](https://recomplauncher.com/game/ae3-pc)**

[Setup](#play-the-windows-beta) · [Saves and updates](#saves-and-updates) · [Known issues](#known-issues) · [Planned features](#planned-features) · [Source code](SOURCE.md)

## Campaign progress

| Story | Monkeys captured | Overall progress |
| :---: | :---: | :---: |
| **All Clear** | **442 / 442** | **90%** |

These results come from a full campaign playthrough across several Windows development builds.

- Unlocked **Free Play** and caught every monkey, including those unlocked by passwords.
- Collected **22 films in Simian Cinema**, including all 20 stage recordings and both *Mesal Gear Solid* bonuses.
- Reloaded the **90% save** after a full restart and resumed play.

Testing continues for Time Attack, Survival and the three minigames.

## PC features

- Choose **4:3 or 16:9**, adjust internal resolution from 1× to 3× and switch between windowed and borderless fullscreen.
- Pick from **13 frame rate targets up to 250 FPS** and toggle VSync. Targets above 50 FPS use frame generation while the game keeps its original PAL timing.
- **Remap controls** for keyboard and controller, invert individual stick axes and choose which controller to use.
- Play in **British English, French, German, Italian or Spanish** using the European disc.
- Use the **English or German launcher** to check for updates, change settings or skip straight to the game after setup.
- **RecompLauncher settings** let you adjust internal resolution, target frame rate, VSync, performance stats and background controller input.
- **Easy Setup** lets you select your European PS2 ISO in RecompLauncher. **Verified Copies** checks whether it matches the known European disc image.
- **Automatic save transfer** keeps all your save slots when you [update in place](#saves-and-updates) through RecompLauncher.

## Play the Windows beta

1. Download **ApeEscape3PC-v0.2.5-Windows-x64.zip** from the [release assets](https://github.com/datibrr/ae3-pc/releases/tag/v0.2.5). GitHub’s automatic source archives lack the setup tools.
2. Extract the ZIP to an empty, writable folder such as `C:\Games\AE3`. Keep the full path within 80 Windows path characters. Unicode folder names are supported.
3. Open **AE3.cmd**, select your PAL ISO and follow the prompts. The first build can take tens of minutes. Use **AE3.cmd** again for future launches.
4. Open **Display** to choose your target frame rate, then select **Play**.

In [RecompLauncher](https://recomplauncher.com/game/ae3-pc), choose **Play** and select your European PS2 ISO in Easy Setup. Check [What you need](#what-you-need) for the Visual Studio components. Before updating, read the [release notes](RELEASE_NOTES.md) and back up your memory card.

**Esc** opens PC settings · **F10** shows FPS and game speed · **F11** toggles borderless fullscreen

### What you need

| Component | Requirements and setup notes |
| --- | --- |
| **Game** | Your own European *Ape Escape 3* PS2 ISO (`SCES-53642`). |
| **PC** | An x64 CPU with AVX2. Windows 11 has been tested. Windows 10 remains unverified. |
| **Graphics** | Drivers supporting Direct3D 11 feature level 11_0 for rendering and OpenGL 3.3 for the game window. |
| **Storage** | Allow at least 12 GB beyond the ISO for setup. Installing missing build tools takes extra space. |

<details>
<summary><strong>Build tools for setup</strong> · Git for Windows and Visual Studio 2022 Build Tools</summary>

The first build requires Git and the C++ build tools. The launcher checks for both and offers to install missing components. The free **Build Tools** package is enough. An existing Visual Studio 2022 installation also works with the following components.

- MSVC x64/x86 toolset `14.44.35207`
- Windows SDK `10.0.26100.0`
- C++ CMake tools for Windows, including Ninja

Git applies source patches during setup. You don’t need a GitHub account.

</details>

## Known issues

**Performance depends on your hardware.** The game may stutter or run below full PAL speed (50 Hz) in menus and during gameplay, even at **1× internal resolution**. Press **F10** to check game speed. We’re working to improve performance on lower-end hardware and make higher resolutions run more smoothly.

**Save and exit normally before trying optional modes.** A crash can discard progress from the current session, even after an in-game save.

| Where | What to expect |
| --- | --- |
| **Simian Cinema** | You can watch recorded movies. Opening **Monkey Movie Studio** can crash the game immediately. |
| **Monkey See, Monkey Throw** and **Mesal Gear Solid** | The game can stop when entering either minigame. |
| **Saving** | Audio may briefly crackle. |
| **Frame generation** | Generated frames can introduce visual artifacts and input delay. |

[Report a problem](https://github.com/datibrr/ae3-pc/issues) with your stage, steps to reproduce it, display settings and input device. Keep disc files, game code, saves and personal information private.

## Saves and updates

**One memory card holds all save slots.** Save in-game, close the game normally and wait for the launcher to finish. Back up `local/game/profile/slot0.ps2` outside the installation.

The launcher can check for updates, including betas, and open the GitHub release page for a manual download.

**Updating through RecompLauncher?** Keep your European ISO, compiler and existing installation folder. When updating from v0.2.4, setup checks which parts it can reuse. Moving the installation, renaming it or removing `local/release-build` can trigger a full rebuild. An update from v0.2.3 or earlier requires a full build.

If an update stops while replacing the game folder, retry the same version first. If setup reports a saved card in a `local/game.before-…` folder, close both launchers. Copy the `slot0.ps2` you want from its `profile` folder into `local/game/profile/`. Create the folders if needed. Keep all backups until you have loaded and checked your save.

For a manual ZIP update:

1. Install the update in a fresh folder and finish setup.
2. Back up any existing card in the new folder, then transfer only `slot0.ps2`.
3. Load your save and check your progress before removing the old installation.

### Recovering a save after a crash

If the launcher reports a crash, keep the session folder and your existing card. Close the game and open PowerShell in the extracted Windows ZIP folder. Replace `session-NAME` with the session folder shown by the launcher.

```powershell
.\python\python.exe -B .\tools\recover_preview_save.py --root .\local\game --session .\local\game\session-NAME
```

This checks the slots without changing your profile. If the check finds a complete save and a matching card receipt, run the same command with `--apply` to restore it. The tool backs up the previous card first. If the receipt is missing, keep the previous card.

## Planned features

The immediate priorities are smoother gameplay, stability and support for the remaining optional modes.

- **Save editor** for viewing and editing progress on PC
- **US English and Japanese** voices and text for players who own the corresponding editions
- **Campaign randomizer** for a different experience on each playthrough
- **Modding tools** for creating and sharing custom changes
- **Co-op** with local split-screen and online multiplayer

## How the port works

The setup translates the original PS2 executable from MIPS to C++ and compiles it on your PC. The game’s own routines drive the player, gadgets, enemies and scripts. The PC runtime handles graphics, audio, input and memory cards. Your disc image, assets and generated game code stay on your machine.

[Browse the port source](SOURCE.md) for the launcher, runtime, recompiler and graphics bridge. The Windows ZIP includes the additional tools and build inputs needed for setup.

## Credits and license

This port builds on [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and contributors and uses components from [PCSX2](https://pcsx2.net/). See the [project license](LICENSE-GPL-3.0.txt) and the sources, build recipes and third-party notices in the Windows ZIP.

<sub>AI coding assistants contributed substantially to the reverse engineering, implementation and testing.</sub>

*Ape Escape 3 PC is an independent fan project unaffiliated with Sony Interactive Entertainment. Ape Escape and its original content belong to their respective rights holders.*
