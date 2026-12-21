Red Skies
=========
<img width="3397" height="1898" alt="RedSkies_PE7fwUI4LG" src="https://github.com/user-attachments/assets/735bbe7b-67b8-4b39-880d-152c3a8bab48" />

<img width="3411" height="1634" alt="image" src="https://github.com/user-attachments/assets/8f4a58fc-2623-4ee5-8fc5-8e6932a5b2c5" />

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

## What's new in 1.25.0

Rendering and performance
- Raster shadows now skip geometry outside each cascade. Shadows and planar
  water reflections share GPU-cached geometry and reuse transformed vertices
  within each draw. Soft shadow setup starts during loading.
- Reduced vertex buffer waits and texture loading work. DXR reuses static
  scenery. Close clouds use a lower tracing resolution.
- Modern sky follows mission colors and fog. Restored coastal water and
  fixed water appearing over the Arixo desert.
- Improved terrain shadows, ambient occlusion and distant cutouts. Press F4
  to toggle sun shadows in Raster or DXR.
- Refined aircraft, boats, vehicles and props are built once and stay on the
  GPU instead of being rebuilt and uploaded every frame. Medium and High
  presets no longer drag the frame rate down.
- Ray traced scenes reuse moving models' shapes and copy only changed world
  geometry. Large refined levels rebuild their static scenery less often.
  Fewer stutters in dogfights and while flying over new ground.
- Light from rockets, gunfire, explosions and hangar lamps falls off more
  naturally. Rocks, sand and hangar walls no longer show bright rims at their
  edges, and sunlit sand no longer blows out.
- Fixed striped shadows on the title screen and menu backgrounds in DXR and
  Raster. The waving title banner's ray traced copy stayed flat, and the cloth
  dipped behind it in rows. Menu shadows now follow the scene as drawn, from a
  lamp just off the top right of the screen, so the banner's folds shade each
  other softly. Ray traced ambient occlusion and bounce light now also work in
  menus.
- Ray traced shadows, occlusion and bounce light follow meshes that the game
  animates in its vertex shaders, such as the waving title banner, instead of
  their unmoved shape. This applies in DXR and Raster, in menus and missions.

Debris physics
- Fragments, shell casings and sparks bounce off rocks, beaches, buildings,
  aircraft, boats and vehicles, and off each other.
- Casings carry the plane's speed, then trail behind it in the wind and in
  aircraft wakes.
- Debris splashes into the sea and sinks slowly. Sparks go out.
- Turn it off under Advanced graphics > Effects > Debris physics.

Launcher and Insert menu
- Asset packs > Process game videos upscales the cutscenes with the same
  Clean and Upscale models as the textures. The results play in place of the
  original videos with the game's own sound, and your own replacement videos
  still take priority. A stopped build resumes where it left off.
- Closed captions cover sound effects, places and scenes, not only
  dialogue and music: gunfire, explosions, engines, landings, doors, storms,
  pickups and menu clicks, in English, German and French. They appear in the
  menus, loading screens, cutscenes and play. Turn on Subtitles > Sound
  captions; Interface sound captions hides the menu and pickup ones.
- Sound captions stay up at least 3 seconds, longer for longer captions,
  even for a short click or shot.
- Captions now come from a written table instead of an automatic sound
  classifier that often named the wrong sound. The level and menu files' own
  effects are now recognized too, in every audio format. Their index is
  cached, so later levels load it at once.
- Display > Diagnostics and logs turns all logging and timing diagnostics on
  or off at once. On by default. Off writes no log files and skips the
  renderer's timers.
- Fixed the FPS counter turning itself on. F2 now lasts for the session only;
  the FPS counter setting decides how each level and start begins.
- The log reports how many texture pack images are in use every 20 seconds.
- Logging no longer slows the game. Log lines are written in the background,
  in batches, instead of being saved to disk one at a time. Errors are still
  written immediately, so a crash keeps them. The two most frequent periodic
  reports now come every 10 seconds. A log stops at 64 MB per session apart
  from errors, and console output can no longer stall the game.
- Added Debris lifetime under Advanced graphics > Water and effects. New
  fragments, casings and extra explosion particles last 4x as long by default.
  Choose 1x for original timing or up to 10x.
- Advanced graphics > Grass and moss adds terrain detail that fades with
  distance. Grass bends in wind and aircraft wakes. Off by default.
- HUD > Modern target markers smooths brackets, pointers and gunsights.
  Turn it off for original or custom sprites. Improved scaled HUD tracking.
- HUD > Interface animations offers Full (default), Reduced and Off.

Packs > Pack settings and tools
- Keep Low, Medium and High presets together. Choose normal and distant
  models and set one switch distance. Rebuild older presets for this update.
- Refine terrain, buildings, boats, airships and player or AI aircraft.
  Improved rounding on Medium and High. Props, trees and animals retain
  their original meshes.
- Upscale textures and generate material maps locally. Rebuilds replace
  matching filenames throughout generated/. Fixed intermittent changes in
  aircraft shine when automatic materials selected the wrong map.
- Refinement downloads and uses its own Python, packages and models in the
  game folder. Nothing on the system is needed or changed. NVIDIA cards run
  the models on CUDA in half precision. Other cards use DirectML.
- Faster refinement on multi-core CPUs and modern GPUs. Mesh presets build
  about 5x faster. Texture upscaling is about 2.5x faster. BC7 compression
  uses every core. Videos encode on NVIDIA NVENC when present.
- Mesh refinement smooths the title screen's waving banner: 4x the
  triangles on Low, 16x on Medium and High.
- Material maps now include the title banner as printed cloth. Other menu
  art remains 2D and is skipped.
- Refinement removes its work folders when it finishes, fails or is
  stopped, including folders older versions left behind (often several GB).
  Progress and extracted sources are cleared once results are in place.
- Convert custom PNGs to mipmapped BC7 DDS without Python or AI models.
  Standalone conversion preserves conflicts. BC7 is lossy. Delete source
  PNGs defaults to On, including automatic conversions during play.
  Turn it off before loading replacements to keep editable originals.

## Playing

1. Download the latest `-Windows-x64.zip` from [Releases](https://github.com/ZENJWG/Red-Skies/releases) and unzip it anywhere. It is portable.
2. Run `RedSkies.exe`. The launcher opens: on its **Game** tab's **Game** row, pick your own **Crimson Skies: High Road to
   Revenge** disc image (original Xbox, USA retail; `.iso`, a whole dump or an xiso) or the extracted game's
   `default.xbe`, wherever it is. (Or put the `.iso` or the extracted files in the `assets` folder.)
3. Pick your settings and press **START GAME** (bottom right; F5 or the controller's Start work from anywhere).
   The settings are in tabs: Game, Display, Graphics, HUD, Camera, Controls, Packs and Cheats (Tab or LB/RB to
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
| `delete_source_pngs` | Delete the source after verifying a sibling BC7 DDS (default true). |
| `game_fps` | 30 (the original) to 240; 60 by default. The renderer's `fps_cap` is raised to match. |
| `camera_sway` | the camera's turbulence sway in percent, 0 (off) to 100 (the original, default) |
| `fov` | field of view in percent of the original, 80 to 130 (100 by default). The 3D view fills the window's own shape, whatever it is: wider than 4:3 (16:10, 16:9, 21:9, 32:9) it sees further to the sides (Hor+), narrower (5:4, square, portrait) further up and down (Vert+); nothing stretched, no bars. |
| `fit_hud` | on any screen shape the HUD and menus keep their 4:3 shape and layout, centered (on by default). Loading screens, menu backdrops and movies are fitted: whole and in their shape, with bars at the sides (above and below on a narrow screen), never cropped. Off stretches them to the screen |
| `hud_scale` | the HUD's size in percent (50 to 200, 100 by default), each part in its own shape: parts at the screen's edges (gauges, radar, score) grow from their corner or edge, the rest (target brackets, aim, messages) about their own centre, and what is drawn inside a part follows it; whatever crosses the middle (the title logo, centred text) keeps its centre. Everything in screen space over the 3D is sized, the title screen's logo too; full-screen pictures, the cinematic bars and videos keep their size |
| `debris_lifetime` | Graphics > Advanced graphics > Effects > Debris lifetime. New fragments, ejected casings and extra sparks, embers and smoke last 4x longer by default. Choose 1x for original timing or up to 10x. Collisions and particle limits can remove debris earlier. |
| `debris_physics` | Graphics > Advanced graphics > Effects > Debris physics (on by default). Fragments, casings and sparks bounce off nearby surfaces, moving aircraft, boats and vehicles, and each other. Casings carry the plane's speed and drift in wind and wakes. Debris splashes into the sea and sinks slowly. Water spray controls the splash visuals. |
| `ground_cover` | Advanced graphics > Surfaces and weather > Grass and moss (off by default). Adds shader grass and moss on green parts of recognized terrain. Foliage sway controls wind and flyby motion. Detail fades with model quality and LOD distance. No rebuild needed. |
| `modern_target_markers` | HUD > Modern target markers draws smooth tracking brackets, pointers and gunsights at the HUD resolution. On by default. Turn it off to use the original sprites or custom texture replacements. |
| `show_hud` | the game's HUD in missions (on by default). Off hides the radar, gauges, markers and messages; the game's menus still show |
| `pause_in_menu` | the game pauses while the in-game menu (**Insert**) is open or minimized, and carries on when it closes (on by default). Settings changed there show at once on the paused picture |
| `free_cam_speed`, `free_cam_look`, `free_cam_invert`, `free_cam_pad`, `free_cam_mouse_always` | the free camera: speed in m/s (40), look sensitivity in percent (100), inverted look, the controller's sticks swapped (0 or 1), and the mouse looking without a key held while the menu is minimized. Its keys are in `[free_camera]`. Use **Minimize** at the top right during a mission. Only the Red Skies badge remains in the lower left. **Insert**, Enter, Start or clicking the badge restores the menu and holds the current view. Minimize again to keep exploring, or press **Insert** again to return to your plane. |
| `modern_water` | Enable the [FFT ocean and shoreline simulation](docs/OCEAN.md). Tune `water_wind`, `water_choppiness`, `water_foam`, `water_spray` and `water_caustics`. |
| `frame_generation`, `frame_generator` | Request Off or 2x through 6x and choose Auto or a provider. Restart after changing either option. |
| `fps_cap` | Display > Frame pacing and latency > FPS cap: 0 unlimited, 1 the display's refresh, or a number (240 by default). A number below `game_fps` is raised to it at start. |
| `low_latency` | Display > Frame pacing and latency > Low latency: `off`, `on` (default) or `boost`. Runs the graphics card's own technology: NVIDIA Reflex (Boost keeps the clocks up), AMD Anti-Lag 2 (RX 5000 and newer, Adrenalin 24.7.1 or later) or Intel XeLL. Frame generation keeps it on. |
| `frame_limiter` | `auto` (default): when low latency runs, its driver holds the FPS cap at the frame's start, one pacer for the game and the renderer. `precise`: Red Skies' own limiter, a high resolution timer that sleeps, then spins the last moment, on absolute deadlines that skip missed slots instead of rushing. |
| `vrr_cap` | With VSync on, caps a few frames under the refresh (refresh - refresh²/3600: 157 at 165 Hz) so frames never queue behind VSync. For G-SYNC / FreeSync displays only (off by default); it judders on a fixed refresh display. |
| `max_frame_latency` | 1 to 3 (2 by default): frames the CPU may queue with DXGI's own waitable swap chain, used on AMD and Intel cards without frame generation. |
| `timer_resolution`, `mmcss`, `high_priority` | On by default: the finest Windows timer (0.5 ms) with power throttling off; the game's and renderer's threads in MMCSS's Games task; above normal CPU priority and a high priority GPU queue (the queue at the next start). |
| `show_fps` | performance panel in the corner: frame rate and time, average, worst frame and 1% low, a frame time graph, fps cap / VSync / HDR, output and upscaled resolution, frame generation, draws per frame, GPU and its memory, the process's CPU and memory. **F2** in game steps through full, compact and off for that session only; each level and start begins with this setting |
| `diagnostics` | Display > Diagnostics and logs (on by default). Writes the session logs and `game_vars.log` in `logs\` and runs the renderer's timing diagnostics (pass and draw timers, frame pacing, hitch reports). Off writes no logs, leaves existing ones untouched and skips the timers for a little more speed; the performance panel's CPU timings then read 0. Turn it on before reporting a problem |
| `overlay_scale` | the size of the performance panel and the on-screen notes in percent (50 to 300, 100 by default), on top of the screen's own scale |
| `cheat_keys` | on by default: in game **F5** health, **F6** ammo, **F7** boost, **F8** planes, **F9** money, **F10** tokens turn each cheat on or off, with a note on screen (for this session; the launcher's rows are the start state) |
| (key) | **F12** saves the picture, without the FPS counter, as a PNG in `screenshots\` beside the exe |
| `fsr` | AMD FSR 1 upscaling (EASU) of a frame stretched to the output: below 100% render resolution, or the 4:3-wide frame widened to a wide screen (on by default); off is a bilinear stretch |
| `sharpening` | AMD FSR 1 sharpening (RCAS) of the final image, 0 (off, default) to 100 |
| `original_aspect` | 4:3 on any screen with bars at the sides; the game is told of a 4:3 TV, as on the console without widescreen (off by default) |
| `upscale_videos` | cutscenes and stills: bicubic upscaling and deinterlacing (on by default) |
| `replace_movies` | an MP4 in `movies\replacement\` named as a cutscene (`<movie>.mp4`; the launcher's **Dump textures and videos** writes the cutscenes to `movies\dumps\`: by `dump_video_format`, 0 the original Bink files as they are, `<movie>.bik`, or 1 lossless MP4, `<movie>.mp4`, lossless H.264 and ALAC from FFmpeg's fastest settings, about 10 GB for them all; the launcher shows the dump's size before it starts) is played in its place on the Bink file's clock (on by default): the same length at any frame rate, so a 60 fps version made by frame interpolation shows its frames between the Bink ones. Its own sound plays instead of the movie's when it has an audio track (the movie's voices, made in `BinkOpen`, then play on unheard as its clock); without one the movie's sound stays. Any codec Windows decodes: H.264, and HEVC or AV1 with Windows' video extensions. **Process game videos** (Insert > Asset packs, beside **Process game textures**) makes these from the cutscenes with the selected Clean and Upscale models: each frame through the models, as H.264 at a whole multiple of the original size (at most 4096x2304), in `movies\replacement\_local\`, the game's own sound kept. A file of your own in `movies\replacement\` is played before it. It fetches FFmpeg once, keeps lossless sources in `movies\local-source\`, and resumes a stopped build from the last 240-frame piece in `movies\refine-progress\`. |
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

Credits
-------
- Crimson Skies High Road To Revenge Repo, the recompilation Red Skies is forked from: nacholuver1, with Claude
  (Anthropic) via Claude Code.
  MIT License, Copyright (c) 2026 nacholuver1 (see LICENSE-MIT).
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

Red Skies is copyright (c) 2026 Zeneric and licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE):
free to use, share and change for any noncommercial purpose (personal play, hobby projects, study, research,
nonprofit and educational use), not for commercial use. For a commercial license, contact Zeneric. Releases
published before this change stay under the MIT License they shipped with.

Code that Red Skies is built on keeps its own license: the Crimson Skies High Road To Revenge Repo by nacholuver1
([LICENSE-MIT](LICENSE-MIT)), Xbox XBE Recomp by TGP482 in `sdk/` ([sdk/LICENSE](sdk/LICENSE)), and the libraries and
SDKs listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Crimson Skies and its code, assets and trademarks
belong to Microsoft; this project is not affiliated with or endorsed by Microsoft. Use it only with a copy of the
game you own.
