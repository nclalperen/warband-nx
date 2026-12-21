<div align="center">

# Warband NX

**A native Nintendo Switch port of Mount & Blade: Warband.**
Not an emulator, not Wine, not a translator running at runtime: the game's own Linux x86-64 code, statically recompiled to ARM64 and running on the Switch at full speed.

![A Nord town on Nintendo Switch](docs/media/town-day.jpg)

**60 FPS on the world map, in towns and in typical battles · 57 FPS in 75 vs 75 · MSAA 4x · HD textures · ~1 s save loads**

[Quick start](#quick-start) · [Build guide](docs/BUILDING.md) · [How it was made](#how-we-did-it) · [Technical deep dive](docs/TECHNICAL.md)

</div>

> **No game files are included and no prebuilt binaries are distributed.**
> You need your own copy of Mount & Blade: Warband (Linux version, from Steam). The build turns *your* copy into a Switch homebrew app on *your* PC.

---

## Performance

Handheld mode, 1280×720, MSAA 4x, HD textures on, vsync 60. Measured on a Switch OLED with the Horizon OC default handheld profile: CPU 1224 MHz in battles (stock is 1020 MHz), 1020 MHz on the map and in towns, GPU 614 MHz. The port itself never changes clocks; at stock clocks expect battles to be somewhat slower.

| Scene | Average FPS | 1% low | GPU time per frame |
|---|---|---|---|
| World map | 60.0 | 58.1 | 8.3 ms |
| Town / castle | 60.0 | 58.0–58.7 | 7.9–8.3 ms |
| Town street (Sargoth) | 60.0 | 41.1 | 13.2 ms |
| Custom battle (Oasis) | 60.1 | 54.5 | 9.7 ms |
| Battle, 60 vs 60 | 59.8 * | 44.2 * | 14.5 ms * |
| Battle, 75 vs 75 | 57.0 | 49.6 | 10.0 ms |
| Battle, 100 vs 100 (stress test) | 37.7 * | 32.6 * | 14.9 ms * |
| Battle, 150 vs 150 (stress test) | 24.7 * | 18.8 * | 16.2 ms * |

\* Measured on the Dec 12 build. The final build is faster in every scene that was re-measured (75 vs 75: 51.8 → 57.0 FPS, GPU 14.3 → 10.0 ms).

| Loading | Time |
|---|---|
| Launch → main menu | 28.7 s (menu usable after 18.7 s) |
| Load a save | 1.05 s |
| Enter a battle | 0.79 s first time, ~0.37 s after that |
| Enter a town street | 1.19 s |

Peak memory use is about 2.3 GB of the ~3.2 GB available to homebrew in title mode.

---

## Screenshots

All screenshots are taken on the console in handheld mode (1280×720, MSAA 4x, HD textures).

| | |
|---|---|
| ![Launcher home screen](docs/media/launcher.jpg) | ![Graphics settings](docs/media/graphics.jpg) |
| **Launcher.** Switch-style start screen with Play, Controls and Graphics; the status line shows the active control layout and anti-aliasing mode. | **Graphics.** Anti-aliasing (MSAA 4x), HD textures, texture smoothing, the game's own detail, shadow and grass settings, and the game language. |
| ![Controls settings](docs/media/controls.jpg) | ![Nord town in the evening](docs/media/town-evening.jpg) |
| **Controls.** Pick a Steam layout or your own `.vdf`, face buttons by position or by label, mouse speed, and remap every button, here with d-pad army orders. | **A Nord town at dusk.** Riding through the streets with a crossbow, MSAA 4x and HD textures. |
| ![Nord town by day](docs/media/town-day.jpg) | |
| **The same town by day.** Palisade, longhouse and pines under a clear sky. | |

<!-- More screenshots (battles, world map) coming soon. -->

---

## What works

- The full game: campaign, world map, towns, castles, sieges, custom battles, saves
- Native renderer on **deko3d** (the Switch's own low-level graphics API), with a Mesa/OpenGL build as a fallback
- **MSAA 4x** anti-aliasing, the same edge quality as the PC version
- **HD textures** (`TexturesHD`), on by default, switchable in the launcher
- Full sound and music, including 3D positional sound
- All game languages: English, German, French, Spanish, Polish, Czech, Hungarian, Turkish, Russian, Chinese (simplified and traditional), Italian, Portuguese, Japanese
- A Switch-style **launcher** for graphics and controls, driven by stick, d-pad or touch
- **Fully remappable controls**, based on the official Steam controller layouts; any Steam `.vdf` layout can be dropped in
- Button combos (hold one button, press another), e.g. **L + click** = Ctrl + click in menus, **L + d-pad** = select troop groups 1–4 in battle
- Touch screen: tap to move the cursor and click
- The Switch on-screen keyboard opens automatically for text fields (character name, party name, …)
- Uses all three CPU cores available to games

---

## Quick start

> 📖 **Full build guide: [docs/BUILDING.md](docs/BUILDING.md)**

You need:

1. A Nintendo Switch running [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere) custom firmware
2. Mount & Blade: Warband **on Steam**, Linux version 1.174 (Steam can download the Linux depot on any OS, see the build guide)
3. A PC with Docker (Linux; Windows with WSL2 should work too)

Then:

1. **Get the game files** from your Steam copy
2. **Build** the port with one script, inside the devkitPro Docker image. The script recompiles the game code, compiles the shaders and packs the game data
3. **Copy** `out/sd/` to the root of your SD card (it already holds the game files from your copy)
4. **Launch** it from the homebrew menu in **title mode** (hold R while starting any game), not from the album

Step-by-step instructions: **[docs/BUILDING.md](docs/BUILDING.md)**.

---

## How we did it

> 🔧 **Full technical write-up: [docs/TECHNICAL.md](docs/TECHNICAL.md)**

Warband was never released for any ARM device. Getting it to run, and then to run well on a handheld from 2017, took a long list of problems and fixes. Here is each one, in short.

### 1. Recompiling the game instead of emulating it
**Problem.** The only versions of Warband are x86 (Windows, macOS, Linux). Running x86 code on the Switch's ARM CPU through an emulator or a runtime translator (Box64, FEX) costs a large part of the CPU, and the CPU is exactly what large battles need.
**Solution.** We wrote a static recompiler (the "lifter"). It reads the Linux `mb_warband_linux` binary and turns all **15,281 functions** into C code, which the regular Switch compiler then turns into native ARM64 code. Virtual calls, jump tables, C++ exceptions and thread-local storage are all handled.
**Result.** The recompiled game logic runs only 7–10% slower than the original binary on the same x86 PC. On the Switch it is simply a native program. [Details →](docs/TECHNICAL.md#the-recompiler)

### 2. A runtime for the Switch
**Problem.** The game expects Linux: glibc, pthreads, a case-sensitive file system, SDL2 and a closed-source sound library (FMOD Ex).
**Solution.** A runtime layer that provides all of this on top of libnx: C library and C++ runtime functions, threads, files on the SD card with Windows-style case-insensitive names, memory layout, Steam and network stubs.
**Result.** The game boots straight into its own main menu, unmodified. [Details →](docs/TECHNICAL.md#the-runtime)

### 3. Our own sound engine instead of FMOD
**Problem.** FMOD Ex 4.44 is a closed x86 library, there is no ARM build of it.
**Solution.** We reimplemented the 41 FMOD functions the game uses: our own mixer on SDL2 audio, 3D positioned sounds, and streamed Ogg Vorbis music with stb_vorbis.
**Result.** All sound and music work. Later we also removed every lock between the mixer and the game, so sound never holds up a frame. [Details →](docs/TECHNICAL.md#sound)

### 4. Rendering on deko3d instead of OpenGL
**Problem.** The game draws with OpenGL. On the Switch the only OpenGL is Mesa, and in a big battle the driver alone burned about 38 ms of CPU per frame just to submit ~3,500 draw calls. That is more than a whole frame at 30 FPS.
**Solution.** A translation layer from the ~64 OpenGL functions the game uses to **deko3d**, the Switch's native low-level graphics API. Shaders are compiled ahead of time on the PC. Compressed DXT textures go to the GPU as they are.
**Result.** The same 3,500 draw calls cost 1.2 ms instead of 38. Battles became 21–24% faster than on Mesa at the same moment, and the gap grew to 34–38% as the renderer matured. [Details →](docs/TECHNICAL.md#the-renderer)

### 5. A crash inside deko3d
**Problem.** Battles on deko3d stopped with a GPU error.
**Solution.** We found an off-by-one in deko3d itself: binding vertex buffers reserves 5 words per buffer in the command memory but writes 6. We work around it with a safety margin in every command memory block, and audited the ~25 other deko3d command functions we use for the same kind of bug.
**Result.** No more GPU errors. [Details →](docs/TECHNICAL.md#a-bug-in-deko3d)

### 6. A better shader compiler
**Problem.** On deko3d some horses turned bright yellow and shadows had flickering dots. Textures, shaders and shadow maps were all byte-identical to the PC version.
**Solution.** The culprit was the shader compiler. deko3d's compiler (uam) is built on a 2019 version of Mesa's NVIDIA code generator, which produced wrong code for some of Warband's shaders. We ported uam onto the code generator of **Mesa 20.1**.
**Result.** Yellow horses and shadow dots disappeared at once, with no change to the game's shaders. [Details →](docs/TECHNICAL.md#shaders)

### 7. MSAA 4x anti-aliasing
**Problem.** Edges of characters, buildings and weapons had visible jaggies. On PC the graphics driver applies anti-aliasing for the game; on the Switch nobody does.
**Solution.** The renderer draws every frame into its own multisampled buffer (MSAA 4x) and resolves it at the end. FXAA and texture smoothing are available too, but look blurrier.
**Result.** The picture matches the PC version, for about 0.9 ms per frame. [Details →](docs/TECHNICAL.md#image-quality)

### 8. Clean dust and particles
**Problem.** Dust clouds and particle effects showed colored noise.
**Solution.** The largest mip level of some compressed particle textures contained garbage that the PC drivers never sample but the Switch GPU does. The renderer now uploads those levels correctly.
**Result.** Particles look exactly as on PC. [Details →](docs/TECHNICAL.md#image-quality)

### 9. Using all three CPU cores
**Problem.** Originally the whole game ran on one core. In large battles the game logic (AI, skeletons, physics) is the bottleneck.
**Solution.** The game logic, the render thread and helper work are pinned to separate cores. Skeleton animation and the preparation of render buffers are split across all three cores. Every parallel step was checked first on the PC to make sure the result does not depend on the order of work, so the game behaves exactly as before.
**Result.** +14% from skeletons alone; 75 vs 75 went from 49.8 to 51.8 FPS from the buffer work, with identical pictures and AI behavior. [Details →](docs/TECHNICAL.md#multi-core)

### 10. Removing stalls between threads
**Problem.** The game logic and the renderer often waited for each other, or for the sound mixer.
**Solution.** We filtered redundant graphics state changes, replaced a slow sort with a native one, moved music decoding and opening of music files out of the frame, and removed locks from sound channel selection.
**Result.** 100 vs 100 went from 30.9 to 35.9 FPS in one day; the worst frame in a battle dropped from 37 ms to 25 ms. [Details →](docs/TECHNICAL.md#frame-pacing)

### 11. Compiler tuning: -O3, LTO and profile-guided optimization
**Problem.** Recompiled code is large (10 MB of x86 code) and has many branches.
**Solution.** We build with `-O3` and link-time optimization, and use **PGO**: a special build records which code paths are hot during real play on the console, and the final build is optimized for that profile. The recorded profile ships with this repository and `build.sh` uses it by default, so your build gets the same speed.
**Result.** +3.5% from -O3 and another +7–9% from PGO. [Details →](docs/TECHNICAL.md#compiler-tuning)

### 12. Water without grain
**Problem.** Water looked grainy and was covered in small dots.
**Solution.** Two bugs. First, when the game loads a texture it also tries a path from a buffer it never fills; on PC that finds nothing, but the recompiled code reused an earlier texture's path, so the 20 animated water ripple frames loaded as the wrong texture. Second, a bug in the game's own code: when it loads DXT5 textures it flips them vertically, and the code that flips the alpha part of each block mixed the new rows into leftover bytes instead of clearing them first. Some pixels ended up with wrong alpha values, which showed as dots. We fixed both in the port.
**Result.** Clean, smooth water. The same fix also cleaned up other DXT5 textures. [Details →](docs/TECHNICAL.md#image-quality)

### 13. Fast loading
**Problem.** Reading from the SD card is slow: each file open costs ~2 ms, and loading a scene opened 500–600 texture files plus ~110 model files. A battle took over a second to load and the game ~35 s to start.
**Solution.** Game data is packed into one zstd-compressed file, laid out in the exact order the game reads it (140 reads / 280 MB at startup instead of 545 / 1,075 MB). Havok collision data, which the game rebuilds on every scene load, is cached. The world map got an index of its faces. A fast memory allocator replaces the default one. Rendering starts executing work while the screen is not yet ready.
**Result.** Start 35.4 → 28.7 s, save load 3.5 → 1.05 s, battle load 1.1–1.5 → 0.37 s, town street 2.9 → 1.2 s. [Details →](docs/TECHNICAL.md#loading)

### 14. Smooth frames, not just high FPS
**Problem.** Opening windows (inventory, character screen) froze the game for 50–120 ms; coats of arms and music changes caused hitches in battles.
**Solution.** Profiling of every hitch with an automatic tour of the game, then fixes one by one: coats of arms are drawn without stopping the GPU, music opens outside the frame, the data pack is read in order.
**Result.** Window hitches cut roughly in half; the worst frame in a battle is ~25 ms. [Details →](docs/TECHNICAL.md#frame-pacing)

### 15. A launcher and controls made for the Switch
**Problem.** Warband is a mouse-and-keyboard game with dozens of hotkeys.
**Solution.** A Switch-style launcher (stick, d-pad and touch) for graphics and controls. Controls start from the official Steam controller layouts and every button and stick can be remapped, including button combos. Touch works as a mouse, and the system keyboard opens for text fields. The cursor is the spearhead from the game's own files.
**Result.** The whole game is playable handheld, without a keyboard or mouse. [Details →](docs/TECHNICAL.md#input)

---

## About this fork

A fork of [SazukinPavel/warband-nx](https://github.com/SazukinPavel/warband-nx), which did the port itself. This one works on playing with a controller, closer to the console versions of Warband.

- **Menus with a highlight** (`runtime/nx/wn_nx_uinav.c`): the d-pad or left stick moves between buttons, sliders, selectors, check boxes and inventory slots, A selects, B goes back. In the inventory X gives or takes, Y puts on or takes off, L / R change the side.
- **World map**: the left stick moves the pointer (slower over towns and parties) and scrolls the map at the edge of the screen, the right stick turns and zooms, A travels, B goes back to your party, d-pad down or L / R opens the bar, ZR speeds time up.
- **Orders**: d-pad right opens the order list; choose with the d-pad and A.
- **Layout** `layouts/console.vdf`: buttons after the Xbox One / PS4 versions. Copy it to `switch/warband/controls/` and set `layout=console.vdf` in `switch/warband/controls.txt`.
- **New settings** in `controls.txt`: `menunav`, `touch`, `gyro`, `gyro_x`, `gyro_y`.
- **Black screen on a Switch Lite**: SDL reports a 1920x1080 display in handheld mode too; the game is now told 1280x720 there.
- **Log**: the log thread asked for a priority the homebrew loader does not allow and never started.

The menu navigation was tested on the PC build with a simulated controller; testing on the console is still under way. B in the town menus looks for the English texts ("Leave", "Go back").

---

## Good to know

- All performance numbers are from handheld mode. Docked mode (TV over HDMI) works as well.
- Battles up to about 75 soldiers per side run close to 60 FPS. Very large battles (100+ per side) are limited by the CPU and run at 25–40 FPS.
- Some busy town streets are limited by the GPU and can dip to around 41 FPS for a moment.
- The build needs the Steam Linux version 1.174 of the game, because the recompiler is made for that exact binary.
- This release is built and tuned for the Native game (other modules and mods may be added in the future).
- Single-player only.
- Launch it in title mode (hold R while starting any game); the album (applet mode) does not give homebrew enough memory.

---

## Legal

This is an unofficial fan project. It is not affiliated with, authorized or endorsed by TaleWorlds Entertainment or Nintendo. "Mount & Blade" and "Warband" are trademarks of TaleWorlds Entertainment.

**This repository contains only original code** (the recompiler, the Switch runtime, the renderer, the launcher and tools). It contains no game code, no game assets and no recompiled output. To use it you must own a legitimate copy of the game; the build generates everything game-specific on your own computer from your own copy. Please do not share built `.nro` files or packed game data, because they contain TaleWorlds' code and assets.

The original code in this repository is released under the [MIT License](LICENSE). Third-party components are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

---

## Thanks

- [devkitPro](https://devkitpro.org/) for devkitA64, libnx and the Switch packages
- [fincs](https://github.com/fincs) and contributors for [deko3d](https://github.com/devkitPro/deko3d) and [uam](https://github.com/devkitPro/uam)
- The [Mesa](https://www.mesa3d.org/) project for the NVIDIA shader code generator and the Switch OpenGL driver
- [SDL](https://www.libsdl.org/), [zstd](https://github.com/facebook/zstd), [stb](https://github.com/nothings/stb), [Capstone](https://www.capstone-engine.org/), [pyelftools](https://github.com/eliben/pyelftools)
- The [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere) team
- TaleWorlds Entertainment, for a game that is still worth porting fifteen years later
