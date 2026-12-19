Red Skies
=========

<a href="https://recomplauncher.com/game/red-skies"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

[Changelog](changelog.txt) · [Ocean](docs/OCEAN.md) · [Mesh packs](docs/MESH_PACKS.md) · [Terrain stability](docs/TERRAIN_STABILITY.md)

Red Skies is a fork by Zeneric of "Crimson Skies High Road To Revenge Repo", nacholuver1's native PC recompilation
of Crimson Skies: High Road to Revenge (Xbox, 2003), renamed Red Skies for this fork. The recompilation, the port
and the launcher are nacholuver1's work; Red Skies adds to it. See Credits at the end.

Original project: https://github.com/nacholuver1/Crimson-Skies-High-Road-To-Revenge-Repo

You need your own copy of the game (the USA retail disc image or the extracted game folder). Neither the original
project nor this fork contains any game data or code.

Support
-------
If you enjoy Red Skies, you can support Zeneric's work on it on Patreon: [patreon.com/cw/zeneric09](https://www.patreon.com/cw/zeneric09)

Optional asset packs
--------------------
In the pre-game launcher, select **Graphics → Download asset packs** and choose the mesh pack or textures + PBR. RecompLauncher also offers both as optional setup checkboxes. Nothing downloads automatically unless selected.

- [Mesh replacements](https://drive.google.com/file/d/1X1_m_gFlclwi-FTThhgcoydqnrSYLuSp/view?usp=sharing) — installed under `meshes/replacement/`.
- [Texture and PBR replacements](https://drive.google.com/file/d/1qUoh5kB0__B4w8zE8b-AdBAzVJjFKAp0/view?usp=sharing) — installed under `textures/replacement/`.

The installer downloads and extracts the archive, replaces matching asset keys, preserves unrelated local files, and enables the corresponding graphics settings. If Drive requires a browser confirmation, open the download page and use **Install mesh/texture archive from file**. ZIP, 7z and RAR support depends on Windows' built-in `tar.exe`. Close other running Red Skies instances first and allow space for both the archive and extracted files. The packs are not included in the release. Disable them from Graphics (including the in-game Insert menu) without deleting them.

## What's new in 1.24.0

- **Storms** — With **Modern Sky** enabled, branching lightning and sparks light up clouds, aircraft, buildings and terrain. Thunder keeps its original timing. Rain spreads outward during forward flight and follows turns and rolls.
- **Terrain and shadows** — The renderer skips damaged Lost City texture mip levels and briefly keeps stationary scenery in the DXR shadow calculation as it comes back into view.
- **Cutscene exits** — If the scene goes black as the bars retract, the renderer can briefly show the last lit scene. See [cinematic transitions](docs/CINEMATIC_TRANSITIONS.md) for details.

- **Lighting** — Open **Graphics > Advanced graphics > Lighting mode** in the launcher or the **Insert** menu. **Auto** (default) selects **DXR** when the active GPU supports DXR 1.1 and Shader Model 6.5. Otherwise it selects **Raster**. You can also choose a mode manually. Raster provides cascaded sun shadows, XeGTAO ambient occlusion, indirect lighting and water reflections without hardware ray tracing. Restart after changing modes in game. **Active effects** shows which effects are running and their GPU time.
- **Shorelines** — Waves advance up the beach and recede. Foam and wet sand follow the waterline, and underwater light patterns fade near the edge.
- **Mission startup** — The game now ships with 19 precompiled sky and water shaders and prepares more lighting pipelines during loading to reduce first-frame stalls.
- **Free camera** — Fixed a case where controls moved an invisible camera. During a mission, press **Insert** and choose **Minimize** to fly. Press **Insert** to hold the view and reopen the menu, then **Insert** again to return to the plane.

## What's new in 1.23.0

- Select a campaign mission from the Cheats tab. Restoring the free-camera menu now holds your view.
- [Distant terrain](docs/TERRAIN_STABILITY.md) uses a shared depth calculation for matching meshes and ray-traced lighting. Fog and mist follow the same camera jitter. The change targets flickering patches on Sea Haven cliffs.
- [Mesh replacements](docs/MESH_PACKS.md) stay active at every distance where the game draws a matching mesh. Optional [LOD aliases](docs/NATIVE_LOD_ALIASES.md) extend coverage to verified lower-detail models.
- [Aircraft wakes](docs/AIRCRAFT_WATER_WAKES.md) disturb the ocean, and [airflow](docs/ATMOSPHERIC_WAKES.md) moves nearby smoke, clouds and mist.
- [Cinematic transitions](docs/CINEMATIC_TRANSITIONS.md) keep the picture centered in 4:3 and reset temporal history on camera cuts.
- Tune [effects quality](docs/RENDERER_PERFORMANCE.md), [HDR output](docs/HDR_VALIDATION.md) and [upscaling](docs/UPSCALE_FOLIAGE_VALIDATION.md). Geometry caching and [ray-tracing scene reuse](docs/PERFORMANCE_V2.md) reduce repeated work.

See the [changelog](changelog.txt) for all changes and the [asset guide](docs/ASSETS.md) for optional texture and mesh packs.

## Cloud rendering

Set **Sky dome strength** to **100%** for the closest match to the mission artwork.
This is the default for new settings. Existing profiles keep their saved value.
The volumetric clouds sample the sky in the direction you look. Nearby cloud banks
use the mission's measured cloud colors. Exposure, fog and regional grading can
still affect the final image.

With Modern sky enabled, the renderer uses the original cloud puff and Sea Haven storm
textures as masks for local ray marching. The game still controls placement, scale and
movement. The first matching draw for each layer logs `marching original cloud layer`
in `logs/crimsonskies.log`. Disabling Modern sky restores the original cloud draws.

## Optional scenery meshes

Sea Haven has fractured sea stacks, ridges and scattered boulders. Arixo has layered sandstone
and eroded pillars. Lost City has more detailed cave walls, stalagmites and rubble. Chicago
and the finale have raised trim around selected window panels.

[Build and check the mesh packs](docs/MESH_PACKS.md#build-the-scenery-packs) from your own extracted game.
Enable **Graphics → Mesh pack**. The new geometry uses the original placements, materials and collision.
Extra triangles can increase rendering time, especially with ray tracing. The GitHub source and Windows
release omit the generated meshes.

## Playing

1. Download the latest `-Windows-x64.zip` from [Releases](https://github.com/ZENJWG/Red-Skies/releases) and unzip it anywhere. It is portable.
2. Run `RedSkies.exe`. The launcher opens: on its **Game** tab's **Game** row, pick your own **Crimson Skies: High Road to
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

1. In Desktop Mode, extract the zip with **Ark** (Extract archive here) and check that `RedSkies.exe` sits
   next to the `assets`, `compiler` and `licenses` folders. Some SteamOS unzip tools flatten the folders.
2. Steam: **Add a Non-Steam Game**, pick `RedSkies.exe`, and in Properties, Compatibility, force Proton
   (Experimental or the newest).
3. In Gaming Mode, start it, pick your game and settings (Fullscreen, 1280x800, 60 fps) and press **START GAME**.
   The first start translates the game's code (several minutes on the Deck, once).

Since 1.9.1 the release carries Microsoft's `d3dcompiler_47.dll` next to the exe, which Proton loads instead of its
own (that one leaves the screen black), so Protontricks and launch options are no longer needed. If shaders still
fail to compile under Wine, the game says so in a message box.

For longer battery life on the Deck: Render resolution 75% with Upscaling FSR 1 and Sharpening 50% looks close to
native at 1280x800 and leaves the GPU more idle.

## Campaign mission selection

During single-player, press **Insert → Cheats → Campaign missions**. The first tab shows five Sea Haven scenes.
There are 20 entries across five tabs, including the tutorial and free flight. Click a region or switch with
**Tab / Shift+Tab**, **Page Down / Page Up** or **RB / LB**.
Click a mission or press Enter/A. The Cheats tab shows the queued title beside **Clear selection**.
Choose **Resume game** or press **Insert** to start that mission from the beginning.
Use **Clear selection** before closing the menu to cancel. The choice applies once and is available only in game.

**Save first.** Jumping discards unsaved progress. Normal campaign saves and autosaves can still affect the active pilot.
Mission selection makes subsequent achievements Casual for the session.

| Region | Missions in campaign order |
| --- | --- |
| Sea Haven | The Morning After (Tutorial) · A Ship Without a Captain · Man Overboard · Send 'Em Packing · A Dark Night |
| Arixo | A Mine in the Desert · A Desert Mirage · A Gift for the Navajo · Soloho and the Three Trials · The Mystery of the Mine |
| Chicago | A Spider to the Fly · Finding Brooklyn in Chicago · Jail Break · Payback · The Spider Menace |
| Lost City | The Lost City · The Puzzle of the Sun Circle · Darkness Within · Escape! |
| Finale | The Windy City |

## Mission startup

The renderer prepares the enabled sky, water, ray tracing and upscaling pipelines
during startup. The audio device opens in parallel. This can add time before the
first frame and reduces setup work when a mission begins. To investigate a pause,
compare the `mission pipelines` and `hitch:` entries in `logs/crimsonskies.log`.

## Renderer performance and diagnostics

Open **Advanced graphics → Effects Quality** for Manual, Balanced and Performance presets, optional adaptive budgeting and individual effect limits. Use **Advanced graphics → Performance** for CPU-side coastal geometry collection,
aircraft effects distance and segment budget, soft shadow ray count, alpha-tested
DXR geometry, coastal simulation and coastal spray. Lower budgets can reduce cost
without turning off the entire modern renderer. See [effects tuning and validation](docs/EFFECTS_PERFORMANCE.md).

In Advanced graphics, check **Upscaler status** for the actual provider and render/output
resolution, and **Foliage status** for animated draw counts. The expanded FPS counter also
shows input pixel percentage and GPU upscale-stage time. DLSS uses the NVIDIA SDK's optimal
input size, while DLAA renders at the fitted output's full resolution. See
[the validation guide](docs/UPSCALE_FOLIAGE_VALIDATION.md) for benchmarking and limitations.

**RT shadow stability:** matched refined meshes stay enabled at every distance, and all DXR effects use the same geometry as rasterization. Stable ray directions and depth-aware filtering are retained without deliberate camera-distance shadow or AO/GI fading. See [shadow validation](docs/RT_SHADOW_STABILITY.md) for quality/performance tradeoffs. The V5 follow-up retains confirmed static refined casters through brief draw gaps, preserves traces at depth discontinuities, and reports actual shadow submissions/misses in the log.

## Frame generation

Start with **Auto** and an active upscaler or native AA mode such as DLAA. Restart the game after changing the generator.
The renderer limits the requested multiplier to what the provider reports. FSR FG runs at 2x. If no compatible
generator starts, the game can still render regular frames. The log in `logs/crimsonskies.log` identifies the active provider.

### Optional RTX 20 and 30 series support

Review the [dlssg_for_sm86 instructions and limitations](https://github.com/sdli1995/dlssg_for_sm86/blob/main/README.en.md) first.
This experimental third-party option is for offline single-player on Windows x64 with D3D12, NVIDIA R580 or newer
and hardware-accelerated GPU scheduling enabled. Other GPUs can use the built-in provider selection directly.

Close Red Skies. Review `Install-SM86.ps1` in the extracted release folder and run it with PowerShell.

For a source build, use the installer in `release` with `-GameDirectory` pointing to your build folder.
The installer downloads v0.4.3-bugfix2, checks its SHA-256 and refuses conflicting proxy files.
You can supply a local ZIP with `-Archive`. The package loads on the next launch.
In `dlssg_sm86.ini`, `MaxGeneratedFrames` counts extra frames. A value of 3 permits up to 4x total,
and 5 permits up to 6x if supported. To remove the package, close the game and move its
`version.dll`, `dlssg_sm86.ini` and `dlssg_sm86` folder outside the game directory.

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
| `free_cam_speed`, `free_cam_look`, `free_cam_invert`, `free_cam_pad`, `free_cam_mouse_always` | the free camera: speed in m/s (40), look sensitivity in percent (100), inverted look, the controller's sticks swapped (0 or 1), and the mouse looking without a key held while the menu is minimized. Its keys are in `[free_camera]`. Use **Minimize** at the top right during a mission. Only the Red Skies badge remains in the lower left. **Insert**, Enter, Start or clicking the badge restores the menu and holds the current view. Minimize again to keep exploring, or press **Insert** again to return to your plane. |
| `modern_water` | Enable the [FFT ocean and shoreline simulation](docs/OCEAN.md). Tune `water_wind`, `water_choppiness`, `water_foam`, `water_spray` and `water_caustics`. |
| `frame_generation`, `frame_generator` | Request Off or 2x through 6x and choose Auto or a provider. Restart after changing either option. |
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
| `custom_meshes`, `dump_meshes` | **Mesh pack** loads matching OBJ files and RSM terrain files from `meshes\replacement\` beside the executable. Turn on **Dump meshes** independently to save original 3D draws as OBJ files during play in `meshes\dumps\`. See [editing meshes](docs/MESH_PACKS.md) for the Blender workflow and limitations. |
| `custom_textures`, `dump_textures`, `texture_dump_format` | texture packs, from the SDK's texture dumper: images in `textures\replacement\` whose names hold a texture's 16-hex-digit key replace it at any resolution (on by default; PNG or DDS, subfolders allowed, reloaded while running); `dump_textures` writes each texture the game uses once to `textures\dumps\` as `<w>x<h>_<key>_<format>.png` (format 0) or `.dds` (1) to edit or upscale. The player README has the steps. |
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

`build.bat` translates the game (about 15 minutes on 8 cores) and writes `out\build\release\RedSkies.exe`.
`powershell -ExecutionPolicy Bypass -File tools\make_release.ps1` packs the player download into
`dist\`, without any game data or translated code. See [release checklist](docs/RELEASE_CHECKLIST.md) before publishing.

`sdk/` is included as plain files: [nacholuver1/XboxXBERecomp](https://github.com/nacholuver1/XboxXBERecomp), branch
`crimson-skies`, with Red Skies' renderer work on top: upstream plus the fixes this game needed (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

## Target build

The retail USA `default.xbe`: title `0x4D530021`, built 2003-09-21, SHA-256
`f923b28f390d0c036cdc7cf3a2d9becd7d9b2e61314a6c7b3278116bc25b98ba`. Other releases and the 2003-12-09 beta have other
addresses and won't run with this config.

What this fork adds
-------------------

Graphics
- New D3D12 renderer on Shader Model 6, with native HDR10 output. In Advanced graphics > HDR, Auto follows Windows Use HDR on the game display; Output status reports the active mode and effective white/peak. Paper white, peak and highlight strength apply live in HDR. See [HDR validation](docs/HDR_VALIDATION.md).
- Ray tracing: soft sun shadows (including trees and fences), ambient occlusion and global illumination, and
  reflections on the water and in place of the game's old environment maps. Shadows stay put as the camera turns.
  The Active effects row shows the current renderer, enabled effects and GPU time.
- Modern sky with volumetric clouds, stars, fog, terrain mist and level weather. The sun has a soft edge and a glow.
  Fog is light near you and heavy far away, so the distance and the far sea fade into the sky at the horizon.
- The new ocean combines three FFT wave bands with terrain-driven shallows, spray, wakes and foam
  that travels with the local current and fades as waves recede.
- Faster sky, fog and god rays: the light that is the same for the whole screen is worked out once a frame.
- Effect lights, soft particles, a boost effect, subtle local cloud/smoke/mist wingtip vapour and camera effects. Loading-screen texture replacements resolve on their first matched draw.
- Worker threads compile new shaders encountered during play.
- Longer draw distance, with trees, smoke, clouds and lights reaching as far.
- Upscaling and anti-aliasing: DLSS/DLAA, FSR and XeSS, plus RCAS sharpening.
- Frame generation: DLSS-G (native or optional third-party compatibility package), FSR FG or XeSS-FG.

Screen and aspect
- Native widescreen at any shape: ultrawide, narrow, portrait. Field of view is correct, with no stretching.
- Full-screen pictures and videos keep their own shape, with bars at the sides.

Achievements
- 24 achievements on RecompLauncher (680 points): each region and the campaign, the harder difficulties, every
  hidden upgrade, every plane found and upgraded, side jobs, aces, the race records and more. An in-game popup in
  the menu's look shows each one as it unlocks; progress already in your save counts too.

Subtitles
- Subtitles for in-game dialogue, styled after Crimson Skies (a crimson panel with brass trim). A pointer shows where the
  speaker is.

Textures and videos
- Replacement textures in textures\replacement load on demand. The original image may appear
  briefly while the replacement decodes.
- Replacement cutscenes: an MP4 in movies\replacement plays in place of the original, with its own sound. 60 fps
  (frame interpolated) versions play smoothly too.
- Dump textures and videos (in the launcher): writes every texture as a PNG, and every cutscene either raw (.bik) or
  as lossless MP4. The launcher shows the dump's estimated size and the free disk space first.

Launcher and in-game menu
- Free camera: minimise the in-game menu to fly the camera (the Minimize button in the menu's top right corner, on
  every tab); the mouse wheel changes its speed. Press Insert to hold the view in the menu and again to return to your plane.
- HUD size (50-200%): each part keeps its shape; corner gauges grow from their corner.
- RedSkies.exe has the Red Skies badge as its icon.
- FPS counter (F2: full, compact, off), sized for the screen's DPI and in the menu's font. It shows average, worst
  and 1% low fps with a graph, frame pacing, VSync, HDR, frame generation, resolution and upscaler, draw calls,
  texture memory, GPU and VRAM, and CPU and RAM use.

Removed
- The old on-PC AI upscaling of textures and cutscenes. Texture packs and replacement videos take its place.

Notes
-----
- Settings are in the launcher. See [Settings](#settings) and [Building from source](#building-from-source).
- Lossless MP4 dumps are for editing and upscaling. Save edited videos as normal H.264 or HEVC MP4 to use them as
  replacements.
- Only techniques were borrowed from other games, never their assets.

Credits
-------
- Crimson Skies High Road To Revenge Repo, the recompilation Red Skies is forked from: nacholuver1, with Claude
  (Anthropic) via Claude Code.
  MIT License, Copyright (c) 2026 nacholuver1 (see LICENSE, which this fork keeps).
- Xbox XBE Recomp, the recompiler and runtime: TGP482, with fixes from pull requests by maxscipio,
  paulohenriquesn and yacineolivier-maker.
- crazyriddler's frame rate patches (xbased), which the frame rate unlock follows.
- xemu issue #2902 and abaire's fix, which diagnosed the menu text. The earlier recomps of this game by
  saironbusatto and sp00nznet, whose notes were checked.
- darkuni's recomp menus (MIT), by way of the Blitz recomps, for the launcher's design.
- Dear ImGui (MIT), for the launcher and the in-game menu.
- Recomp Achievements (Ripalda), with rcheevos and cJSON (MIT), for RecompLauncher's achievements.
- AMD FidelityFX (FSR, RCAS), NVIDIA Streamline (DLSS, DLSS-G) and Intel XeSS, the upscalers and frame
  generators, loaded from their makers' own DLLs.
- FFmpeg (downloaded on demand, never bundled), for the lossless MP4 video dump.
- Techniques studied from published talks and papers, no code or assets taken: Guerrilla Games' Nubis clouds,
  Rare's Sea of Thieves water, Jerry Tessendorf's FFT ocean and Brian Karis's sphere lights.
- StealthRook's and ROCraiderny's Steam Deck notes.
- Red Skies, this fork: Zeneric, with Claude (Anthropic) via Claude Code.

Full notices: THIRD_PARTY_NOTICES.md. Crimson Skies and Crimson Skies: High Road to Revenge are trademarks of
Microsoft. Neither project is affiliated with or endorsed by Microsoft.

## Legal

This project's own code is MIT licensed ([LICENSE](LICENSE)). Crimson Skies and its code, assets and trademarks
belong to Microsoft; this project is not affiliated with or endorsed by Microsoft. Use it only with a copy of the
game you own.
