# Red Skies guide

Details moved out of the [README](../README.md): campaign mission selection, frame generation, performance tools and
every setting in `settings.toml`.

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
without turning off the entire modern renderer. See [effects tuning and validation](EFFECTS_PERFORMANCE.md).

In Advanced graphics, check **Upscaler status** for the actual provider and render/output
resolution, and **Foliage status** for animated draw counts. The expanded FPS counter also
shows input pixel percentage and GPU upscale-stage time. DLSS uses the NVIDIA SDK's optimal
input size, while DLAA renders at the fitted output's full resolution. See
[the validation guide](UPSCALE_FOLIAGE_VALIDATION.md) for benchmarking and limitations.

**RT shadow stability:** matched refined meshes stay enabled at every distance, and all DXR effects use the same geometry as rasterization. Stable ray directions and depth-aware filtering are retained without deliberate camera-distance shadow or AO/GI fading. See [shadow validation](RT_SHADOW_STABILITY.md) for quality/performance tradeoffs. The V5 follow-up retains confirmed static refined casters through brief draw gaps, preserves traces at depth discontinuities, and reports actual shadow submissions/misses in the log.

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
texture filtering, texture packs, video upscaling, vsync, frame rate, FPS counter, trigger and crash rumble, and audio output. **Insert** opens the same settings in game, in the launcher's own panel, tabs and keys (Tab or LB/RB for the section, RESUME GAME to go back), where most changes apply at once (see [docs/MODERN_RENDERER.md](MODERN_RENDERER.md#launcher-pages)). Every choice is saved in
`settings.toml` beside the executable:

| Key | Values |
|---|---|
| `delete_source_pngs` | Delete the source after verifying a sibling BC7 DDS (default true). |
| `camera_sway` | the camera's turbulence sway in percent, 0 (off) to 100 (the original, default) |
| `fov` | field of view in percent of the original, 80 to 130 (100 by default). The 3D view fills the window's own shape, whatever it is: wider than 4:3 (16:10, 16:9, 21:9, 32:9) it sees further to the sides (Hor+), narrower (5:4, square, portrait) further up and down (Vert+); nothing stretched, no bars. |
| `fit_hud` | on any screen shape the HUD and menus keep their 4:3 shape and layout, centered (on by default). Loading screens, menu backdrops and movies are fitted: whole and in their shape, with bars at the sides (above and below on a narrow screen), never cropped. Off stretches them to the screen |
| `hud_scale` | the HUD's size in percent (50 to 200, 100 by default), each part in its own shape: parts at the screen's edges (gauges, radar, score) grow from their corner or edge, the rest (target brackets, aim, messages) about their own centre, and what is drawn inside a part follows it; whatever crosses the middle (the title logo, centred text) keeps its centre. Everything in screen space over the 3D is sized, the title screen's logo too; full-screen pictures, the cinematic bars and videos keep their size |
| `debris_lifetime` | Graphics > Advanced graphics > Effects > Debris lifetime. New fragments, ejected casings and extra sparks, embers and smoke last 10x longer by default. Choose 1x for original timing or up to 10x. Collisions and particle limits can remove debris earlier. |
| `debris_physics` | Graphics > Advanced graphics > Effects > Debris physics (on by default). Fragments, casings and sparks bounce off nearby surfaces, moving aircraft, boats and vehicles, and each other. Casings carry the plane's speed and drift in wind and wakes. Debris splashes into the sea and sinks slowly. Water spray controls the splash visuals. |
| `ground_cover` | Advanced graphics > Surfaces and weather > Grass and moss (on by default). Adds shader grass and moss on green parts of recognized terrain. Foliage sway controls wind and flyby motion. Detail fades with model quality and LOD distance. No rebuild needed. |
| `grass_blades` | Advanced graphics > Surfaces and weather > Tall grass (on by default, needs `ground_cover`): real blades of grass on green terrain, tall, dense and curved, bent by the level's wind and its gusts, the planes' wakes and explosions, coloured from the ground they grow from. Drawn after the world from a mask the terrain writes, on a grid fixed in the world (coarser further away), with depth, so they take the ray traced shadows and the upscaler. |
| `grass_height` | Grass height in percent, 25 to 1500 (100 by default: about 0.5 to 1.1 m) |
| `grass_density` | Grass thickness in percent, 25 to 800 (100 by default: 12 blades a clump, about 120 a square metre near the camera; past 200 the clumps grow closer together) |
| `grass_distance` | How far away blades are drawn in metres, 40 to 1000 (160 by default) |
| `moss_blades` | Advanced graphics > Surfaces and weather > 3D moss (on by default, needs `ground_cover`): low, dense cushions of small round leaves on mossy ground and rocks, some in flower, drawn like the tall grass and moved by the same wind, wakes and explosions |
| `moss_height` | Moss height in percent, 25 to 1500 (100 by default: about 4 to 10 cm) |
| `moss_density` | Moss thickness in percent, 25 to 800 (100 by default: 20 leaves a cushion; past 200 the cushions grow closer together) |
| `moss_distance` | How far away moss is drawn in metres, 10 to 500 (50 by default) |
| `modern_target_markers` | HUD > High quality HUD draws the HUD with shaders at the screen's resolution in the original colours: tracking brackets, pointers, gunsights, gauges, radar and map frames, map symbols, numerals, weapon icons and panels; text and level maps are redrawn sharp. On by default. Turn it off to use the original sprites or custom texture replacements. |
| `hud_texture_override` | HUD > HUD texture override lets a texture pack's HUD images (upscaled or PBR) replace the shader-drawn HUD. Off by default. |
| `show_hud` | the game's HUD in missions (on by default). Off hides the radar, gauges, markers and messages; the game's menus still show |
| `pause_in_menu` | the game pauses while the in-game menu (**Insert**) is open or minimized, and carries on when it closes (on by default). Settings changed there show at once on the paused picture |
| `free_cam_speed`, `free_cam_look`, `free_cam_invert`, `free_cam_pad`, `free_cam_mouse_always` | the free camera: speed in m/s (40), look sensitivity in percent (100), inverted look, the controller's sticks swapped (0 or 1), and the mouse looking without a key held while the menu is minimized. Its keys are in `[free_camera]`. Use **Minimize** at the top right during a mission. Only the Red Skies badge remains in the lower left. **Insert**, Enter, Start or clicking the badge restores the menu and holds the current view. Minimize again to keep exploring, or press **Insert** again to return to your plane. |
| `modern_water` | Enable the [FFT ocean and shoreline simulation](OCEAN.md). Tune `water_wind`, `water_choppiness`, `water_foam`, `water_spray` and `water_caustics`. |
| `frame_generation`, `frame_generator` | Request Off or 2x through 6x and choose Auto or a provider. Restart after changing either option. |
| `fps_cap` | Display > Frame pacing and latency > FPS cap: 0 unlimited, 1 the display's refresh, or a number (the display's refresh by default). The game's own timer follows it from the start: 30 (the original) to 240 as set, the display's refresh as that rate, and Unlimited (or a refresh above 240) frame by frame, where VSync and frame generation then set the rate. |
| `low_latency` | Display > Frame pacing and latency > Low latency: `off`, `on` (default) or `boost`. Runs the graphics card's own technology: NVIDIA Reflex (Boost keeps the clocks up), AMD Anti-Lag 2 (RX 5000 and newer, Adrenalin 24.7.1 or later) or Intel XeLL. Frame generation keeps it on. |
| `frame_limiter` | `auto` (default): when low latency runs, its driver holds the FPS cap at the frame's start, one pacer for the game and the renderer. `precise`: Red Skies' own limiter, a high resolution timer that sleeps, then spins the last moment, on absolute deadlines that skip missed slots instead of rushing. |
| `vrr_cap` | With VSync on, caps a few frames under the refresh (refresh - refresh²/3600: 157 at 165 Hz) so frames never queue behind VSync. For G-SYNC / FreeSync displays (on by default); on a fixed refresh display it judders, so turn it off there. |
| `max_frame_latency` | 1 to 3 (2 by default): frames the CPU may queue with DXGI's own waitable swap chain, used on AMD and Intel cards without frame generation. |
| `timer_resolution`, `mmcss`, `high_priority` | On by default: the finest Windows timer (0.5 ms) with power throttling off; the game's and renderer's threads in MMCSS's Games task; above normal CPU priority and a high priority GPU queue (the queue at the next start). |
| `show_fps` | performance panel in the corner: frame rate and time, average, worst frame and 1% low, a frame time graph, fps cap / VSync / HDR, output and upscaled resolution, frame generation, draws per frame, GPU and its memory, the process's CPU and memory. **F2** in game steps through full, compact and off for that session only; each level and start begins with this setting |
| `diagnostics` | Display > Diagnostics and logs (on by default). Writes the session logs and `game_vars.log` in `logs\` and runs the renderer's timing diagnostics (pass and draw timers, frame pacing, hitch reports). Off writes no logs, leaves existing ones untouched and skips the timers for a little more speed; the performance panel's CPU timings then read 0. Turn it on before reporting a problem |
| `overlay_scale` | the size of the performance panel and the on-screen notes in percent (50 to 300, 100 by default), on top of the screen's own scale |
| `cheat_keys` | on by default: in game **F5** health, **F6** ammo, **F7** boost, **F8** planes, **F9** money, **F10** tokens turn each cheat on or off, with a note on screen (for this session; the launcher's rows are the start state) |
| (key) | **F12** saves the picture, without the FPS counter, as a PNG in `screenshots\` beside the exe |
| `fsr` | AMD FSR 1 upscaling (EASU) of a frame stretched to the output: below 100% render resolution, or the 4:3-wide frame widened to a wide screen (on by default); off is a bilinear stretch |
| `upscaler_sharpness` | Advanced graphics > Upscaling > Upscaler sharpness: AMD RCAS, 0 (off, default) to 100. FSR sharpens with it itself; with DLSS, XeSS or no upscaler it is a pass on the final image. (The old `sharpening` key is read once into it.) |
| `original_aspect` | 4:3 on any screen with bars at the sides; the game is told of a 4:3 TV, as on the console without widescreen (off by default) |
| `upscale_videos` | cutscenes and stills: bicubic upscaling and deinterlacing (on by default) |
| `replace_movies` | an MP4 in `movies\replacement\` named as a cutscene (`<movie>.mp4`; the launcher's **Dump textures and videos** writes the cutscenes to `movies\dumps\`: by `dump_video_format`, 0 the original Bink files as they are, `<movie>.bik`, or 1 lossless MP4, `<movie>.mp4`, lossless H.264 and ALAC from FFmpeg's fastest settings, about 10 GB for them all; the launcher shows the dump's size before it starts) is played in its place on the Bink file's clock (on by default): the same length at any frame rate, so a 60 fps version made by frame interpolation shows its frames between the Bink ones. Its own sound plays instead of the movie's when it has an audio track (the movie's voices, made in `BinkOpen`, then play on unheard as its clock); without one the movie's sound stays. Any codec Windows decodes: H.264, and HEVC or AV1 with Windows' video extensions. **Process game videos** (Insert > Asset packs, beside **Process game textures**) makes these from the cutscenes with the selected Clean and Upscale models: each frame through the models, as H.264 at a whole multiple of the original size (at most 4096x2304), in `movies\replacement\_local\`, the game's own sound kept. A file of your own in `movies\replacement\` is played before it. It fetches FFmpeg once, keeps lossless sources in `movies\local-source\`, and resumes a stopped build from the last 240-frame piece in `movies\refine-progress\`. |
| `shader_compiler` | `auto` (default): the renderer's shaders are compiled with DXC to Shader Model 6.0 when the GPU supports it and `dxcompiler.dll` and `dxil.dll` sit beside the exe, falling back to FXC (Shader Model 5.0) by itself; `fxc` keeps FXC. The log's first lines name the compiler and the GPU's feature level, shader model and DXR tier. The environment variable `XBE_SHADER_COMPILER=fxc` overrides it. |
| `render_percent` | of the output height; above 100 renders bigger and averages down |
| `anisotropic_filtering` | 0 (as the game asks), 2, 4, 8, 16 |
| `custom_meshes`, `dump_meshes` | **Mesh pack** loads matching OBJ files and RSM terrain files from `meshes\replacement\` beside the executable. Turn on **Dump meshes** independently to save original 3D draws as OBJ files during play in `meshes\dumps\`. See [editing meshes](MESH_PACKS.md) for the Blender workflow and limitations. |
| `custom_textures`, `dump_textures`, `texture_dump_format` | texture packs, from the SDK's texture dumper: images in `textures\replacement\` whose names hold a texture's 16-hex-digit key replace it at any resolution (on by default; PNG or DDS, subfolders allowed, reloaded while running); `dump_textures` writes each texture the game uses once to `textures\dumps\` as `<w>x<h>_<key>_<format>.png` (format 0) or `.dds` (1) to edit or upscale. The player README has the steps. |
| `skip_intro` | the logo movies and the attract movie are skipped the first time each would play, so the game boots straight to the start menu (on by default; the launcher's Game tab). Only that first time: a later play, such as the attract movie on an idle menu, is not skipped. |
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

## Target build

The retail USA `default.xbe`: title `0x4D530021`, built 2003-09-21, SHA-256
`f923b28f390d0c036cdc7cf3a2d9becd7d9b2e61314a6c7b3278116bc25b98ba`. Other releases and the 2003-12-09 beta have other
addresses and won't run with this config.
