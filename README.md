# Red Skies — native PC recompilation of Crimson Skies: High Road to Revenge

<a href="https://recomplauncher.com/game/crimson-skies-high-road-to-revenge-repo"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

**Red Skies** is an unofficial native Windows port of **Crimson Skies: High Road to Revenge** (original Xbox, 2003), made by
*static recompilation* with [Xbox XBE Recomp](https://github.com/TGP482/XboxXBERecomp): the game's x86 code is
translated ahead of time into a normal x64 program, with the Xbox kernel, Direct3D 8, DirectSound and input
reimplemented on Windows underneath. No emulator runs at play time.

> **AI-assisted project.** The code, build scripts, debugging and documentation in this repository are written by
> [Claude](https://claude.com/claude-code) (Anthropic's AI, via Claude Code), directed and play-tested by
> [nacholuver1](https://github.com/nacholuver1). Every commit carries a `Co-Authored-By: Claude` trailer. Treat it
> like any community project: read the code, and report problems in Issues.

**This repository contains no game data.** No disc image, no game files, and none of the code translated from the
game's executable: a release translates the game's code on the player's own PC, from their own copy.

**Status: complete.** The campaign runs with sound and saves, at 30 to 240 fps, in true widescreen at any
screen shape (16:9, 21:9, 32:9 ultrawide, 16:10, portrait). Since 1.16.0 the port is feature complete: only bug fixes from here on. Known issue: the main
menu's **Demos** (Microsoft's demo launcher, `cdx.xbe`) is not translated; picking it restarts the game with a note.
[docs/MAINTAINING.md](docs/MAINTAINING.md) is the guide for anyone who works on it later.

## Playing

1. Download the latest `-win64.zip` from [Releases](../../releases) and unzip it anywhere. It is portable.
2. Run `CrimsonSkies.exe`. The launcher opens: on its **Game** tab's **Game** row, pick your own **Crimson Skies: High Road to
   Revenge** disc image (original Xbox, USA retail; `.iso`, a whole dump or an xiso) or the extracted game's
   `default.xbe`, wherever it is. (Or put the `.iso` or the extracted files in the `assets` folder.)
3. Pick your settings and press **START GAME** (bottom right; F5 or the controller's Start work from anywhere).
   The settings are in tabs: Game, Display, Graphics, Controls, Sound & language and Cheats (Tab or LB/RB to
   switch). The box under the list explains the selected setting.
4. The first start translates the game's code for your PC behind a progress window (a few minutes, about 1
   on an 8-core CPU; once). Later starts take a few seconds.

**To quit,** press **Alt+F4** (any display mode); in a window, its close button works too. The game's menus have no
quit option.

**Streaming:** the game restarts itself between the menus and each level (the Xbox rebooted there too), so a stream
of the game window (Discord's **Applications** tab) can stop at a loading screen. Share your whole screen instead
(the **Screens** tab).

Needs Windows 10 or 11, 64-bit, and a Direct3D 12 GPU. The player guide is [release/README.txt](release/README.txt).

### Steam Deck and Linux

There is no native Linux build (the SDK targets Windows), but the Windows build runs under Proton, at a steady
60 fps on the Steam Deck:

1. In Desktop Mode, extract the zip with **Ark** (Extract archive here) and check that `CrimsonSkies.exe` sits
   next to the `assets`, `compiler` and `licenses` folders. Some SteamOS unzip tools flatten the folders.
2. Steam: **Add a Non-Steam Game**, pick `CrimsonSkies.exe`, and in Properties, Compatibility, force Proton
   (Experimental or the newest).
3. In Gaming Mode, start it, pick your game and settings (Fullscreen, 1280x800, 60 fps) and press **START GAME**.
   The first start translates the game's code (several minutes on the Deck, once).

Since 1.9.1 the release carries Microsoft's `d3dcompiler_47.dll` next to the exe, which Proton loads instead of its
own (that one leaves the screen black), so Protontricks and launch options are no longer needed. If shaders still
fail to compile under Wine, the game says so in a message box.

For longer battery life on the Deck: Render resolution 75% with Upscaling FSR 1 and Sharpening 50% looks close to
native at 1280x800 and leaves the GPU more idle.

## Settings

The launcher sets display mode, resolution, render resolution (up to 300%, supersampling above 100%), anti-aliasing (NVIDIA DLAA, AMD FSR Native AA or Intel XeSS Native AA; Auto picks the card maker's), FSR 1 upscaling and sharpening, a 4:3 original aspect,
texture filtering, texture packs, video upscaling, vsync, frame rate, FPS counter, trigger and crash rumble, and audio output. **Insert** opens the same settings in game, in the launcher's own panel, tabs and keys (Tab or LB/RB for the section, RESUME GAME to go back), where most changes apply at once (see [docs/MODERN_RENDERER.md](docs/MODERN_RENDERER.md#launcher-pages)). Every choice is saved in
`settings.toml` beside the executable:

| Key | Values |
|---|---|
| `game_fps` | 30 (the original) to 240; 60 by default. The renderer's `fps_cap` is raised to match. |
| `camera_sway` | the camera's turbulence sway in percent, 0 (off) to 100 (the original, default) |
| `fov` | field of view in percent of the original, 80 to 130 (100 by default). The 3D view fills the window's own shape, whatever it is: wider than 4:3 (16:10, 16:9, 21:9, 32:9) it sees further to the sides (Hor+), narrower (5:4, square, portrait) further up and down (Vert+); nothing stretched, no bars. |
| `fit_hud` | on any screen shape the HUD and menus keep their 4:3 shape and layout, centered (on by default). Loading screens, menu backdrops and movies are fitted: whole and in their shape, with bars at the sides (above and below on a narrow screen), never cropped. Off stretches them to the screen |
| `hud_scale` | the HUD's size in percent (50 to 200, 100 by default), each part in its own shape: parts at the screen's edges (gauges, radar, score) grow from their corner or edge, the rest (target brackets, aim, messages) about their own centre, and what is drawn inside a part follows it; whatever crosses the middle (the title logo, centred text) keeps its centre. Everything in screen space over the 3D is sized, the title screen's logo too; full-screen pictures, the cinematic bars and videos keep their size |
| `show_hud` | the game's HUD in missions (on by default). Off hides the radar, gauges, markers and messages; the game's menus still show |
| `pause_in_menu` | the game pauses while the in-game menu (**Insert**) is open or minimized, and carries on when it closes (on by default). Settings changed there show at once on the paused picture |
| `free_cam_speed`, `free_cam_look`, `free_cam_invert`, `free_cam_pad`, `free_cam_mouse_always` | the free camera: speed in m/s (40), look sensitivity in percent (100), inverted look, the controller's sticks swapped (0 or 1), and the mouse looking without a key held while the menu is minimized. Its keys are in `[free_camera]`. In game, the Game tab: **Minimize menu** folds the menu into a RED SKIES button in the bottom left corner and flies the camera away from the plane, Descent style, over the paused game (in a mission); restoring the menu (the button, Enter or Start) or closing it (Insert) puts the camera back on the plane |
| `show_fps` | performance panel in the corner: frame rate and time, average, worst frame and 1% low, a frame time graph, fps cap / VSync / HDR, output and upscaled resolution, frame generation, draws per frame, GPU and its memory, the process's CPU and memory. **F2** in game steps through full, compact and off |
| `overlay_scale` | the size of the performance panel and the on-screen notes in percent (50 to 300, 100 by default), on top of the screen's own scale |
| `cheat_keys` | on by default: in game **F5** health, **F6** ammo, **F7** boost, **F8** planes, **F9** money, **F10** tokens turn each cheat on or off, with a note on screen (for this session; the launcher's rows are the start state) |
| (key) | **F12** saves the picture, without the FPS counter, as a PNG in `screenshots\` beside the exe |
| `fsr` | AMD FSR 1 upscaling (EASU) of a frame stretched to the output: below 100% render resolution, or the 4:3-wide frame widened to a wide screen (on by default); off is a bilinear stretch |
| `sharpening` | AMD FSR 1 sharpening (RCAS) of the final image, 0 (off, default) to 100 |
| `original_aspect` | 4:3 on any screen with bars at the sides; the game is told of a 4:3 TV, as on the console without widescreen (off by default) |
| `upscale_videos` | cutscenes and stills: bicubic upscaling and deinterlacing (on by default) |
| `replace_movies` | an MP4 in `movies\replacement\` named as a cutscene (`<movie>.mp4`; the launcher's **Dump textures and videos** writes the cutscenes to `movies\dumps\`: by `dump_video_format`, 0 the original Bink files as they are, `<movie>.bik`, or 1 lossless MP4, `<movie>.mp4`, lossless H.264 and ALAC from FFmpeg's fastest settings, about 10 GB for them all; the launcher shows the dump's size before it starts) is played in its place on the Bink file's clock (on by default): the same length at any frame rate, so a 60 fps version made by frame interpolation shows its frames between the Bink ones. Its own sound plays instead of the movie's when it has an audio track (the movie's voices, made in `BinkOpen`, then play on unheard as its clock); without one the movie's sound stays. Any codec Windows decodes: H.264, and HEVC or AV1 with Windows' video extensions. |
| `shader_compiler` | `auto` (default): the renderer's shaders are compiled with DXC to Shader Model 6.0 when the GPU supports it and `dxcompiler.dll` and `dxil.dll` sit beside the exe, falling back to FXC (Shader Model 5.0) by itself; `fxc` keeps FXC. The log's first lines name the compiler and the GPU's feature level, shader model and DXR tier. The environment variable `XBE_SHADER_COMPILER=fxc` overrides it. |
| `render_percent` | of the output height; above 100 renders bigger and averages down |
| `anisotropic_filtering` | 0 (as the game asks), 2, 4, 8, 16 |
| `custom_textures`, `dump_textures`, `texture_dump_format` | texture packs, from the SDK's texture dumper: images in `textures\replacement\` whose names hold a texture's 16-hex-digit key replace it at any resolution (on by default; PNG or DDS, subfolders allowed, reloaded while running); `dump_textures` writes each texture the game uses once to `textures\dumps\` as `<w>x<h>_<key>_<format>.png` (format 0) or `.dds` (1) to edit or upscale. The player README has the steps. |
| `preload_textures` | the whole texture pack (`textures\replacement\`) decoded and put on the graphics card as the game starts, a few images each frame, and kept until you quit, so no texture shows the original first (off by default: images load at their first draw, decoded ahead in the background up to 1.5 GB). The FPS counter (F2) shows the texture memory: the pack's and the game's own textures not replaced |
| `language` | the console language the game sees: 1 English, 3 German, 4 French (text and voices), 7 Korean, 8 Chinese traditional (text) |
| `display_mode`, `width`, `height`, `vsync`, `audio_output` | the SDK's display and audio settings |
| `game_path` | the game: a disc image (`.iso`) or the extracted game's folder; empty uses `assets` |
| `input_device` | 0 auto (keyboard, mouse and controller; the controller only vibrates when used last), 1 controller only, 2 keyboard and mouse (no controller rumble) |
| `keyboard_player` | the player (1-4) the keyboard and mouse fly as; 2 to 4 for local split-screen beside controllers (a controller on the same player number shares that plane) |
| `[controls]` | the keyboard and mouse bindings, set on the launcher's **Key bindings** page, including one key for each of the 14 aerial maneuvers |
| `mouse_mode` | what moving the mouse does: 0 nothing (default: the keys steer, the mouse buttons fire), 1 the left stick (steer), 2 the right stick (roll, speed, maneuvers) |
| `mouse_sensitivity`, `mouse_pitch` | how far the mouse pushes the stick; on the left stick, whether it pitches too |
| `impulse_triggers` | Xbox One / Series trigger motors follow the guns, afterburner and crashes (on by default) |
| `crash_rumble` | crashes held and faded into a strong jolt; false keeps the game's very short one (on by default) |
| `cheat_health`, `cheat_ammo`, `cheat_boost`, `cheat_planes`, `cheat_money`, `cheat_tokens` | cheats, all off by default: the game's own god cheat at every spawn; your secondary weapon never runs out; your boost never runs out; every plane unlocked (the hangar's planes and the plane select) and still upgradable, an upgrade you buy being kept; 999,999 money and 999 upgrade tokens, with buying and upgrades costing nothing. None of them are written to your save, and saving still works with them on; money and tokens earned while those two are on aren't kept. |
| `launcher` | false starts the game directly |

Command line: `--no-launcher` skips the launcher once, `--launcher` shows it even when it is turned off,
`--dump-game` writes every texture in the game's level files to
`textures\dumps\` and every video to `movies\dumps\` without a window (progress lines on stdout) and exits,
`--prepare` is RecompLauncher's setup step (its tick adds `--dump-game`, else nothing). The version is `project(VERSION)` in `CMakeLists.txt`;
`tools/make_release.ps1` packs that version.

## Building from source

Requirements (Windows x64): Visual Studio 2022 with **Desktop development with C++**, **C++ Clang tools for
Windows** and **C++ CMake tools for Windows** (`build.bat` offers to add the last two), Git, Python 3 for the
tools, and your own disc.

```bat
git clone https://github.com/ZENJWG/Red-Skies.git
cd Red-Skies
python tools\extract_xiso.py "path\to\your.iso" assets
build.bat
```

`build.bat` translates the game (about 15 minutes on 8 cores) and writes `out\build\release\CrimsonSkies.exe`.
`powershell -ExecutionPolicy Bypass -File tools\make_release.ps1 -Version 1.0.0` packs the player download into
`dist\`, without any game data or translated code.

`sdk/` is included as plain files: [nacholuver1/XboxXBERecomp](https://github.com/nacholuver1/XboxXBERecomp), branch
`crimson-skies`, with Red Skies' renderer work on top: upstream plus the fixes this game needed (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

## Target build

The retail USA `default.xbe`: title `0x4D530021`, built 2003-09-21, SHA-256
`f923b28f390d0c036cdc7cf3a2d9becd7d9b2e61314a6c7b3278116bc25b98ba`. Other releases and the 2003-12-09 beta have other
addresses and won't run with this config.

## How it was made

[docs/PLAN.md](docs/PLAN.md) is the plan (the recomp SOP translated from the Xbox 360 to the original Xbox), and
[docs/RESEARCH.md](docs/RESEARCH.md) records every bug found on the way, its cause, its fix and the outside
sources. Tools in `tools/`: `extract_xiso.py` (disc images), `xbe_info.py` (executable headers),
`guest_locks.ps1` (critical-section owners of a frozen game).

## Credits

- [Xbox XBE Recomp](https://github.com/TGP482/XboxXBERecomp) by TGP482, the recompiler and runtime, with fixes from
  its open pull requests by maxscipio (XDK 5659 signatures, read from this game), paulohenriquesn and
  yacineolivier-maker.
- crazyriddler's frame rate patches for this game in xbased, which the frame rate unlock follows.
- xemu issue [#2902](https://github.com/xemu-project/xemu/issues/2902) and abaire's fix, which diagnosed the menu
  text; the earlier recomps of this game by saironbusatto and sp00nznet, whose notes were checked against this one.
- [darkuni's recomp menus](https://github.com/darkuni/outrun-arcade-recomp) (MIT), by way of the Blitz recomps,
  for the launcher's design.
- StealthRook's and ROCraiderny's Steam Deck notes in issue [#2](../../issues/2), which the Steam Deck steps
  follow.
- The original Crimson Skies High Road To Revenge Repo: built by Claude (Anthropic) with Claude Code, directed and
  play-tested by nacholuver1.
- Red Skies, the fork (the name, the D3D12 renderer, ray tracing, sky, water, upscalers and frame generation,
  subtitles, texture packs and the rest in `readme.txt`): Zeneric, with Claude (Anthropic) via Claude Code, forked
  from nacholuver1's [Crimson Skies High Road To Revenge Repo](https://github.com/nacholuver1/Crimson-Skies-High-Road-To-Revenge-Repo).

Full notices: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Legal

This project's own code is MIT licensed ([LICENSE](LICENSE)). Crimson Skies and its code, assets and trademarks
belong to Microsoft; this project is not affiliated with or endorsed by Microsoft. Use it only with a copy of the
game you own.
