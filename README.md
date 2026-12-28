# Celeste for the Miyoo Mini

Plays your own copy of [Celeste](https://www.celestegame.com/) on a Miyoo Mini with
[Onion OS](https://onionui.github.io/). The Mini Plus has the same processor, but nobody has tried it yet.

One script takes your copy of the game and makes a zip that you extract onto the SD card.

**This repository contains no part of Celeste:** no code, art, music, text or maps. You need to own the game.
This is an unofficial project, not connected with or endorsed by the makers of Celeste.

## Status

Playable, with sound, vibration and saves. Played by hand on the device up to the Summit (chapter 7).

Known limits:

- Short stutters when something is loaded from the card for the first time
- The 3D mountain in the chapter menu moves less smoothly than the levels
- Some visual effects are missing or simpler: distortion, colour grading and fog, among others
- Sound is close to the original but not identical, mainly in the reverb
- What comes after the Summit, and the B-sides and C-sides, have not been tested yet

## What you need

- The **DRM-free Linux build** of Celeste from [itch.io](https://maddymakesgamesinc.itch.io/celeste).
  The Steam build is not supported, and the script says so.
  Recommended version: **1.4.0.0**, the only one tested. With another version the build may stop with "this version of the
  game is not recognised". To check your copy, `sha1sum game/Celeste.exe` gives `8db8fca0d2cc8a03afa9a5b50e1f0c63e2f66785`.
- Linux, or Windows with [WSL](https://learn.microsoft.com/windows/wsl/install)
- Python 3.8 or newer
- About 2.2 GB of free space while building, and an internet connection (about 120 MB of downloads)
- A Miyoo Mini with Onion OS and its Ports collection

An x86 computer is needed for sound. On ARM computers the build works, but without sound.

## Build

```sh
./build.sh /path/to/Celeste --audio-24khz --audio-mono
```

The two audio options are recommended: the sound files take 252 MB on the card instead of 641 MB, and there is less to read from
it while playing. Leave them out for full quality with headphones.

On Windows, run it inside WSL. Your drives are under `/mnt`, for example `/mnt/c/Users/you/Downloads/celeste`.

The script downloads its tools into a temporary folder, checks each one against a fixed checksum, and removes everything at
the end. It installs nothing on your system. Your copy of the game is only read, and the game is never run on your computer.

The result is `dist/celeste-miyoo.zip`. It contains files from your copy of the game: **do not share it**.

| Option | Effect |
|---|---|
| `--language NAME` | Adds a language to English, for example `Italian`. `all` adds every language and uses more memory |
| `--audio-24khz` | Recommended. Smaller sound files, slightly duller |
| `--audio-mono` | Recommended. Halves the sound files. The Miyoo's speaker is mono, so only headphones show the difference |
| `--no-audio` | Leaves the sound out |
| `--keep-downloads` | Keeps the tools in `downloads/` for the next build |

Size of the sound files on the card:

| Options | Size |
|---|---|
| none | 641 MB |
| `--audio-24khz` | 481 MB |
| `--audio-mono` | 335 MB |
| both (recommended) | 252 MB |

## Install

1. Extract `dist/celeste-miyoo.zip` onto the root of the SD card, so that its `Roms` folder merges with the one there.
2. On the Miyoo, open Ports and run **Import ports** once.
3. Start **Celeste** from the Ports list.

To update, extract the new zip over the old one. Your saves are in `Roms/PORTS/Games/Celeste/home` and stay as they are.

## Controls

These are the game's default controls. You can change them in its options.

| Miyoo | Action |
|---|---|
| D-pad | Move |
| B, X | Jump |
| A, Y | Dash |
| L1, R1, L2, R2 | Grab |
| Start | Pause |
| Menu | Quit; hold it if the game does not answer |

The game's own pictures of the buttons show the Miyoo's letters.

## Settings on the card

Create an empty file with one of these names in `Roms/PORTS/Games/Celeste`:

| File | Effect |
|---|---|
| `hide_fps.txt` | Hides the frame counter in the top black bar |
| `no_sound.txt` | Plays without sound |

If something goes wrong, `log.txt` in the same folder says what happened during the last run. It is written when the game ends; if the device was switched off instead, there is no log of that run.

## How it works

The game's code stays the original. The build translates it to ARM machine code, and this project supplies what is around it:

| Part | Files |
|---|---|
| Software renderer behind FNA's graphics interface, as the Miyoo has no usable GPU | `runtime/fna3d.c`, `runtime/raster.c` |
| Sound player behind the FMOD Studio calls the game makes | `runtime/audio.c`, `runtime/player.c` |
| Input, screen and timing in place of SDL2 | `runtime/sdl2_min.c` |
| Faster drawing of scenery, and only one map in memory at a time | `runtime/*.cs`, `tools/patch_game.cs` |
| Conversion of art and sound for a device with 128 MB of memory | `tools/` |

[docs/NOTES.md](docs/NOTES.md) has the details, the measurements and what did not work.

## Tests

```sh
tests/run.sh [GAME_DIR [AUDIO_DIR]]
```

They need gcc and NumPy. With Zig and `qemu-arm-static` installed, they also run on an emulated ARM processor. `AUDIO_DIR`
is the folder with `events.bin` and `sounds.bin` from a build (`Roms/PORTS/Games/Celeste/game/audio` in the zip).

## Thanks

- [FNA](https://fna-xna.github.io/) and [Mono](https://www.mono-project.com/), which the game runs on
- [Onion OS](https://github.com/OnionUI/Onion)
- [FModBankParser](https://github.com/Masusder/FModBankParser) (Apache License 2.0), the reference for the layout of the sound banks
- [vgmstream](https://github.com/vgmstream/vgmstream), which decodes the original sounds during the build
- [Zig](https://ziglang.org/), [QEMU](https://www.qemu.org/) and [Mono.Cecil](https://github.com/jbevain/cecil), used by the build
