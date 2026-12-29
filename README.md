# Code: Veronica X Co-op for Nintendo Switch 2

<img src="pc/switch/icon.jpg" alt="Icon" width="160" align="right">

*Resident Evil Code: Veronica X* (PS2) as a native Switch 2 homebrew game, with **online co-op** and support for the
console's built-in **120 Hz display**. It is not an emulator: the game is built from its community decompilation and
runs directly on the console, from your own disc image.

**Download:** [Releases](https://github.com/ya-v-ia/recvx-enhanced-port/releases)

> [!IMPORTANT]
> **No game data is included.** You need your own disc image of the PS2 US release (**SLUS-20184**).

## TL;DR: what is new compared to the PS2 game

- **Online co-op** for two players through the whole story, with other Switch 2 consoles or with PC.
- **Up to 120 FPS** on the built-in display, instead of 30.
- **Widescreen at 1080p output** with anti-aliasing, instead of 480i in 4:3.
- **New cameras:** over the shoulder with free aim, or first person. The original fixed cameras are still there.
- **Modern controls:** twin-stick movement, moving while aiming, **gyro aiming** and full rebinding.
- **BioRand built in:** randomized items, doors and enemies, generated on the console from a seed.
- **Enemy and character options:** enemy randomizer, extra enemies, other playable characters, random cutscene casts.
- **Less waiting:** skip door animations, fast loading, quick knife, weapon shortcuts.
- **Easier saving:** as many saves as you like, and typewriter saves without ink ribbons if you want.
- **Optional extras:** health and ammo HUD, difficulty select, cheats, teleport and an item box anywhere.

The gameplay changes are optional. Turn them off for the original experience.

## Tested on real hardware

- Played on a real Switch 2 in a **public online co-op game**, from the start to the **first typewriter at the Antartic base**.
- Holds **120 frames per second throughout most of the game** on the built-in display.

The game's own logic runs at its original 30 steps per second. The extra frames are smooth in-between images, so the
game's speed and timing do not change.

## Install

You need a Switch 2 capable of running kaihen.

1. Unpack the release zip to the root of the SD card.
2. Copy your disc image (`.iso` or `.chd`) to `/switch/recvx-coop/`.
3. Start the game from the homebrew menu with full memory

Settings, saves and logs are kept in `/switch/recvx-coop/`

## 120 Hz

The game switches the built-in display to 120 Hz by itself. To utilize it, open **SETTINGS > GRAPHICS** and set:

- **Smoother Motion** to on
- **Smoother Motion Rate** to **Display Rate**

On a TV the picture stays at 60 Hz.

## Playing co-op

1. The host picks **MULTIPLAYER > HOST GAME** on the title menu and shares the room code.
2. The partner picks **MULTIPLAYER > JOIN GAME** and enters the code.

Both players need their own copy of the game and the same co-op version (protocol 64). On PC that is
[recvx-enhanced-port](https://github.com/aikatore/recvx-enhanced-port/releases#release-v0.10.0) 0.10.0. **SETTINGS > CO-OP** has the region, your own server, or none. Trading, shared loot and the rules
are explained in [docs/COOP.md](docs/COOP.md).

## Leaving the game

Open the pause menu, choose **RETURN TO TITLE**, then **EXIT** on the title menu to return to hbmenu.

## Known limits

- A TV shows 60 Hz, not 120 Hz.
- Dynamic Resolution and Adaptive Smoother Motion do nothing on the console.
- Importing languages or characters from other discs does not work on the console, which has no file selector.
- The game does not look for updates. New versions appear under
  [Releases](https://github.com/ya-v-ia/recvx-enhanced-port/releases).

## Reporting a problem

CHECK OTHER ISSUES FOR DUPLICATES FIRST!! 

Open an [issue here](https://github.com/ya-v-ia/recvx-enhanced-port/issues), do NOT open an issue on the original enhanced port repo. Describe in best detail the issue you are experiencing and specify whether you are using the console docked or in handheld mode. Attach logs found at `/switch/recvx-coop/recvx.log`, and `recvx-crash.log` if there are any.

## Building

Docker is required, documentation can be found at [docs/SWITCH2.md](docs/SWITCH2.md) 

The rest of `docs/` comes from the original project and mostly describes the PC version. The
[user guide](docs/USER_GUIDE.md) covers the settings and features in detail.

## Credits

- **Yavia**: Ounce branch of the port
- **[aikatore](https://github.com/aikatore/recvx-enhanced-port)** and contributors: recvx-enhanced-port, the port this
  is based on, with its co-op, cameras, randomizers and menus.
- **[gerisson1996 (RECOMP-GUTO)](https://github.com/gerisson1996/RESIDENT-CODE-VERONICA-NX-PORT)**: the Switch port
  whose Switch layer this uses.
- **[AshfordFamily](https://github.com/AshfordFamily/recvx-decomp)** and contributors: the decompilation behind it all.
- **[ouncebrew](https://github.com/ouncebrew)**: ounce-devkit and drako3d.
- The libraries are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## License and legal

The code is released under the [MIT License](LICENSE). Third-party components keep their own licenses.

This is an unofficial fan project, not affiliated with or endorsed by Capcom, Sony Interactive Entertainment, Nintendo,
Sega or CRI Middleware. *Resident Evil* and *Code: Veronica* are trademarks of Capcom. No game assets are distributed.
Files you generate from your copy contain game data and must not be shared.
