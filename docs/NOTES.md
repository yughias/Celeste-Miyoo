# Technical notes

## Approach

The game's own `Celeste.exe` and `FNA.dll` run on Mono for ARM, translated to machine code ahead of time. FNA sends all graphics through
the native library FNA3D, so replacing that one library is enough; the C# interface does not need rewriting. FMOD and SDL2 are replaced
in the same way.

- The repository contains no game code, decompiled source, art, maps or audio.
- Nothing from the game is run on the computer. The compiler reads the assembly, and the patch tools change a copy of it.
- The build uses the DRM-free Linux build only. It does not get around Steam checks.

## Device

- SigmaStar SSD202D, two Cortex-A7 cores, 128 MB of RAM of which about 85 MB are free at the start, no usable GPU
- 640x480 screen. Gameplay is 320x180, shown at exactly twice the size (640x360) with black bars. The interface is made for 1920x1080,
  shown at exactly one third.
- Swap is a file on the SD card, so memory that does not fit is slow to come back
- Onion preloads `libpadsp.so` into every app; `app/start.sh` unsets `LD_PRELOAD` before starting Mono

## Art

- `tools/convert_textures.py` and `tools/texconv.c` store art as tiles of 64x64 pixels, with palettes where that loses nothing. Gameplay art
  keeps its size, interface art is stored at 1/3, end screens at 1/2 and the mountain at 1/4. Original coordinates stay valid.
- `tools/patch_loader.py` changes the packaged `Celeste.exe` so that `.data` and `.png` files go through FNA's image loader. Those files hold
  a reference to the `.mtx` art, which `libFNA3D` maps from the card.
- Fonts and interface: letters and sprites were one pixel apart on their sheets, so shrinking mixed neighbours. They now have space between them.

## Speed

Frame times on the device in chapter 3:

| Build | Most rooms | Heaviest rooms |
|---|---|---|
| 10 | 42 to 50 ms | |
| 11 | 30 to 36 ms | 40 to 45 ms |
| 12 | 18 to 24 ms | 35 to 41 ms |
| 13 | 17 to 24 ms | not measured on its own |

What made the difference:

- Drawing runs on a second thread, and the game thread helps while it waits. A third thread copies the picture to the screen.
- Build 11: scenery is drawn in whole pieces instead of tile by tile (`runtime/MiyooTiles.cs`, `Miyoo_SetGrid`).
- SpriteBatch declares its vertices as single bytes, and each byte was copied with its own function call: about a sixth of the game thread's time. Now it is one copy.
- Blending took half of the render thread. Rows of fewer than 8 pixels, such as the dust's, went channel by channel; they now go by whole pixels. Small turned sprites are read, faded and blended in one pass. Light subtraction and light shapes have their own fast paths.
- A clear is only noted, and skipped when the next draw covers the target (`pending` in `runtime/raster.h`). A whole copy shares the pixels until one side changes (`users`). Clears took 9% of the render thread, and the blur makes 4 copies per frame.
- `tools/patch_game.cs` turns 571 `foreach` loops over lists into counted loops (three calls into shared generic code per item before) and makes component lists look for waiting changes only when there are any. `tests/LoopsTest.cs` compares changed and unchanged loops.
- `runtime/MiyooView.cs`: pictures and decorations outside the screen are not sent to the renderer, and the player is no longer looked up in a table by each object (185 places).
- `runtime/MiyooWater.cs`: the game works out the waves of all water of a room in every frame, each point twice, and in the wide rooms of chapter 6 this took most of the 47 to 88 ms per frame. Now only the water near the screen is worked out and sent. `tests/WaterTest.cs` compares the waves with the plain formula and checks that nothing on the screen is left out.
- `runtime/MiyooTentacles.cs`: the tentacles of chapter 6 were worked out and sent whole in every frame, four layers of up to a hundred. In the second half of the chapter frames took 40 to 63 ms. The same pieces are now made with about a third of the arithmetic, and only those near the screen. All vertices of a layer have one colour, so leaving some out does not mix colours up.
- Small shapes spent most of their time on getting each row ready. `runtime/raster.c` now has shorter ways for textured triangles with a colour per corner (the northern lights of chapter 6 took 10 ms per frame), for tinted and turned sprites such as the black outlines of crystals, and for scaled sprites such as text. `tests/strip_test.c` compares them with the plain way. Small turned pieces with a coloured tint, such as those tentacles, now also go pixel by pixel without a row in between: a quarter to a third less time on an emulated processor, with the same pixels.
- Celeste's art is cut out: nearly every pixel is clear or solid. Each cached tile now knows whether it has half-clear pixels (`half`), and without them a row is copied through a mask instead of blended. On an emulated processor backgrounds take half the time.
- Crystals: the game draws each of their pictures five times, four of them in black for the outline. In the rooms of chapter 7 with hundreds of crystals this was most of the frame. `MiyooView.Border` now sends one sprite in a colour that nothing else uses (`RASTER_OUTLINE`), and the renderer draws the picture aside once and fills what is next to its pixels: 7.8 to 2.2 ms for fifty crystals, emulated, with the same pixels. On the device, with the other changes of that day, the typical frame of the last part of chapter 7 went from 32 to 22 ms, although the two runs did not visit exactly the same rooms.
- Snow in the wind (chapter 7) looked its picture up by name for each of 240 flakes per frame, three quarters of them outside the screen. `Atlas[name]` now remembers the last answers by the string object, `MapData.Get` remembers the current room, and flakes outside the screen are skipped.
- Vertices of flat drawing (`simple` in `fna3d.c`) skip the arithmetic for perspective.
- Each layer knows which part of it is used (`bounded`, `part` in `runtime/raster.h`), so a nearly empty HUD is no longer blended over the whole screen.
- `app/start.sh` makes Linux read 32 KB instead of 128 KB around each missing page while the game runs. A read of 128 KB took about 7 ms and pushed other code out of memory.
- Art is unpacked in tiles of 64x64 pixels, and each drawing thread keeps 256 of them. Large rooms with many layers (chapter 2) need more. The tile
  unused for longest was replaced, which is always the next one needed, so about 300 tiles were unpacked in every frame: 40% of the render thread.
  Now such a frame replaces tiles it has just finished with (`place` in `runtime/raster.c`). The log says how many tiles were `loaded of` those used.
- `profile.txt` counts what runs after a slow frame once more, as `game-slow` and `render-slow`. Code that Mono compiled while playing is listed as `compiled:` with its name. The profiler interrupts each thread at most about a hundred times per second for a few memory accesses; its share has not been measured, but should be well under 1%.
- Menus: the mountain's billboards rewrote a fixed vertex buffer every frame, which forced the picture to be finished each time. Such buffers now count as dynamic.
- From the seventh build: one map in memory at a time (`tools/patch_game.cs`), one language, background fetch of swapped memory, lower swappiness, the mountain drawn in pieces (`FNA3D_SPLIT=0` turns that off).

Optimisations should help the whole game, not single rooms or chapters.

Freezes, after a log of chapter 7. On the device, entering the chapter went from 7.6 to 1.7 s and stops of half a second or more from 22 to 14; shorter ones stayed as they were:

- A level that was over stayed in memory, so entering a chapter a second time kept two of them, and some 25 MB went to the card. Finished timers wait in lists (`Tween.cached`, `Alarm.cached`, `Wiggler.cache`) and still point to what they did last. These lists are now emptied between scenes, and `MiyooMaps.Between` takes the scenery out of a level that is over and cleans up memory once, where a loading screen follows. The log shows it as `CLEAN-UP`.
- `SmallerGrids` in `tools/patch_game.cs`: maps are kept in blocks of 25x25 squares instead of 50x50, and only where there is something. Calculated from the maps, chapter 7 goes from 10.9 to 7.0 MB, chapter 6 from 6.8 to 4.3 MB.
- Some freezes of about a second came with one or two reads and 9 KB written, which is about what writing a piece of the log takes. The log now stays in memory until the game ends.
- `watermark_scale_factor` 10 to 100: Linux starts to make room about a megabyte earlier, in the background.
- `MEMORY` lines in the log say every minute or so what takes up memory.

Stops while playing, after the log of that build. They matter most, as they kill the character. With all of this, in 8 minutes of chapter 7 three frames took 80 ms or more while the player steered, the longest 135 ms; 9 of 18,600 pictures were incomplete, and memory for objects stayed below 31 MB:

- After a stop, `Game.Tick` in FNA makes up for up to half a second: 30 steps in a row without a picture, so the character ran on blindly. `MiyooTime.Skip` leaves out the rest, so the game goes on from where it stopped. The limit follows the last nine pictures (one step more than the middle one needed, at least 3 and at most 12), so a place that is slow all the time still runs at full speed, down to five pictures per second.
- A button pressed and let go between two steps was lost, as only its state at that moment was reported. `runtime/sdl2_min.c` now reports one change per button and step, and keeps one tap (`tests/input_test.c`).
- At the end of a run, 29 of the 50 MB of objects belonged to rooms already left: Mono cleans up only after 16 MB more. Meanwhile Linux moved other memory to the card, and stops of 0.3 to 1.4 s came with that. `MiyooTime.Made` cleans up whenever a room is made: everything after a death, and on the way to the next room only the new objects, or everything once 8 MB have come together. The log shows it as `ROOM`.
- Art that is not in memory is read by a second thread (`there` in `runtime/raster.c`). While the player steers the character, drawing waits for it for at most 20 ms per frame and then leaves the tile out until it is there. Only in pictures that are drawn again in every frame (cleared in this frame and the last one); others are always complete. In menus, during a room change and for 40 steps after it, drawing waits for up to a second: before that, nine out of ten late tiles were seen there, where a longer picture does no harm. The log counts late tiles as `late` and the pictures without them as `incomplete`. `tests/card_test.c` draws with a slow stand-in for the card.
- One new object, such as each picture of the trail behind a dash, made the game sort up to 3,000 objects. `MiyooTime.Sort` only puts the new ones in place.
- Artwork, sound and the game read from the card at the same time, and Linux may let one of them wait for the others. `start.sh` selects the `deadline` or `noop` scheduler while the game runs (`deadline` was already in use on Onion OS) and lets the readers take turns after every request.
- `SLOW` lines in the log say where the game was (`play` only while the player steers, `room change`, `just arrived`, `no player` after a death, ...), and `game-making` in `profile.txt` counts what runs while a room is made.

What remains or did not work:

- Data loaded for the first time and code that Linux dropped are still read by the thread that needs them, and the card sometimes stops by itself: one stop of 257 ms had two reads, and during one of 1.6 s with six reads the sound player, another program, waited 2 s for a single read.
- Mono still translates some functions on first use. `--aot=full` and `hybrid` do not help.
- Locking the game's code in memory, and reading back lists of recently used pages, caused longer freezes.

`profile.txt` lists the functions that ran most. The kernel samples less often than asked, so read it as shares, not as seconds. `SYMBOLS=FOLDER ./build.sh ...`
keeps libraries with function names, and `tests/profile.py` uses them to name the functions in the profile.

## Audio

- `tools/banks.py` reads the FMOD banks of the user's copy to the last byte. `tools/convert_audio.py` turns them into `events.bin` (977 events, 1.8 MB) and, with vgmstream and `tools/audioconv.c`, `sounds.bin` (4,645 sounds, 32 kHz 4-bit ADPCM, 641 MB).
- `runtime/audio.c` implements the FMOD Studio calls the game makes: timelines, loops, jumps with conditions, parameters, layers, fades, random choices, nested events, snapshots, buses, volume groups, 3D position, equalisers, compressors with sidechains, echo and a simple reverb. The other calls stay silent stand-ins.
- Memory: 3.25 MB of sound pages and the event file, both locked. A reader thread fetches 16 KB pages; the game never waits for the card.
- `runtime/player.c` is a separate process, because Onion's `libpadsp.so` needs the system's C library. If it stops or does not answer for 10 s, it is started again, up to 10 times, and the log says why.
- `libpadsp.so` crashes a program whose first opened file is `/dev/dsp` (it calls a pointer it has not looked up yet). The player opens `/dev/null` first. Reproduced and checked with the real library on emulated ARM and a stand-in for the audio server.
- The strength of a snapshot is a percentage. Until the twelfth build automation multiplied it by 100, so 61 gradual fades were switches, such as the music near the PICO-8 console in chapter 3. In the original the music fades out there too, over about 90 pixels.
- Fixed in the fourteenth build: three ways in which a sound could be lost until the next start. The first was found by playing, and the music now stays on the device too; the others were found by the tests.
  - Loops that play on their own time but fade by the place on the timeline (`play.at`) used the time since they began. The music of the clean-up part of chapter 3 (`lvl3/clean`) went silent after one to two minutes and stayed so.
  - An event whose last sound ended exactly at its loop point was taken for finished: the first music of Farewell after 200 s.
  - An event stopped while paused never ended, and any snapshot in it stayed active.
  - `tests/audio_test.c` plays the long loops for minutes, and starts, pauses and stops random events and checks that nothing is left.
- Found later by playing chapter 6: a sound that ends exactly where the timeline goes back could be over one step early. The jump found its instrument still listed, took it for one that goes on, and the layer stayed silent for a whole round. In chapter 6 (`lvl6/main`) that was the only layer heard from room 07 on: no music for two minutes. Eight pieces of music were affected; `over()` now tells such instruments apart. The test tries every such loop from twelve places.
- Several jumps can follow each other at once: a line of dialogue picks its section by the portrait, then the length of its first syllable, then the syllable. They are all taken in the same mixer step; taking one per step made voices start half a second late or not at all.
- A parameter that an event shares with an event inside it is one parameter: the inner one follows (`lvl9/main`, the mirror and webcam voices, cassette previews).
- An instrument's own fade is a curve over the event's timeline, not over the time since the instrument began: wherever the two differ, the curve starts exactly at the instrument's place. Before that was known, the parts of `lvl3/clean` changed over in the middle of its loops.
- `--audio-24khz` and `--audio-mono` make the sound smaller: 641 MB full, 481 MB at 24 kHz, 335 MB mono, 252 MB both. The event file says which rate it is, and the mixer follows.
- A sound chosen by a random group plays into the group's bus. Until the ninth build about 1,700 of them went straight to the output, 5 to 36 dB too loud and without distance (the birds at the start of chapter 3). The test now checks for this.
- Known differences: the chorus on the music bus is left out, reverb is simpler, the order of snapshots and the curves of fades are partly guesses.
- `no_sound.txt` in the game's folder turns sound off. `./build.sh --no-audio` leaves it out. Computers with ARM processors cannot convert sound yet.
- Log lines start with `AUDIO`: load of the sound thread, blocks that came too late, card times.
- Test: `tests/run.sh GAME_DIR AUDIO_DIR`. `tests/audio_test.c` also saves any event as a WAV file.

## Input

- Vibration: motor on GPIO 48, on or off only, so weak effects become pulses. Follows the game's own setting.
- Button pictures: A/B and X/Y show the Miyoo's letters, and shoulders show L1, L2, R1, R2. The controls themselves are unchanged.
- Leaving the game: Mono unloaded our libraries while their threads ran, which could crash. They are now linked with `nodelete`.

## Still missing

Distortion, colour grading, fog, blending between the two mountain textures, and linear filtering.

## Build

`tools/downloads.json` pins every download by version and checksum: Zig, QEMU, Mono for ARM, the C# compiler, Mono.Cecil and vgmstream.
The zip puts the game in `Roms/PORTS/Games/Celeste`, a shortcut in `Shortcuts/Action` and an icon, made from the user's copy, in `Imgs`.
Saves from the earlier place, `App/Celeste/home`, are copied at the first start.

`tests/run.sh` covers the renderer, the buttons and the sound player. The C# tests (`LoopsTest`, `TilesTest`, `WaterTest`, `TentaclesTest`, `TimeTest`, `FnaTest`, `GcTest`) are run by hand with Mono.

## Prior art

- PortMaster lists the full game for aarch64 with a Mono 6.12 runtime. The Miyoo Mini needs a 32-bit build, much less memory and software
  rendering, so that port cannot be used directly.
- `ccleste-wii` is a Wii port of Celeste Classic, the small PICO-8 game.
- `steward-fu/sdl2` provides SDL2 for the Miyoo Mini.
