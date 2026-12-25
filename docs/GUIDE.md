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
| `fov` | field of view in percent of the original, 80 to 130 (110 by default). The 3D view fills the window's own shape, whatever it is: wider than 4:3 (16:10, 16:9, 21:9, 32:9) it sees further to the sides (Hor+), narrower (5:4, square, portrait) further up and down (Vert+); nothing stretched, no bars. |
| `fit_hud` | on any screen shape the HUD and menus keep their 4:3 shape and layout, centered (on by default). Loading screens, menu backdrops and movies are fitted: whole and in their shape, with bars at the sides (above and below on a narrow screen), never cropped. Off stretches them to the screen |
| `hud_scale` | the HUD's size in percent (50 to 200, 80 by default), each part in its own shape: parts at the screen's edges (gauges, radar, score) grow from their corner or edge, the rest (target brackets, aim, messages) about their own centre, and what is drawn inside a part follows it; whatever crosses the middle (the title logo, centred text) keeps its centre. Everything in screen space over the 3D is sized, the title screen's logo too; full-screen pictures, the cinematic bars and videos keep their size |
| `debris_lifetime` | Graphics > Advanced graphics > Effects > Debris lifetime. New fragments, ejected casings and extra sparks, embers and smoke last 7x longer by default. Choose 1x for original timing or up to 10x. Collisions and particle limits can remove debris earlier. |
| `debris_physics` | Graphics > Advanced graphics > Effects > Debris physics (on by default). Fragments, casings and sparks bounce off nearby surfaces, moving aircraft, boats and vehicles, and each other. Casings carry the plane's speed and fall away behind it; fragments, casings and sparks fly through still air, not blown by wind or wakes. Debris splashes into the sea and sinks slowly. Water spray controls the splash visuals. |
| `vegetation_quality` | Advanced graphics > Vegetation > Vegetation quality: `performance`, `balanced`, `high` or `ultra` sets all of the vegetation's settings at once: 50, 75, 100 or 150% grass, moss as a surface, hybrid, hybrid or leaves, and 0.5, 1, 2 or 3 ms of GPU time. In the file, a preset's name replaces the values beside it; `custom` (the default: Red Skies' own mix of taller, denser plants) keeps them. It turns to `custom` when one of them is changed by hand |
| `ground_cover` | Grass and moss (on by default): plants on the terrain, chosen by the ground's texture (coast, jungle floor, meadow, desert, mesa, cliff, ruin, boulder), not by how green it looks. No rebuild needed. Off: the game's bare ground |
| `grass_blades` | Tall grass (on by default, needs `ground_cover` and a GPU with mesh shaders): real blades and plants on flat and steep ground, bent by the wind, aircraft and explosions. Off, or without mesh shaders: grass painted onto the ground close by |
| `grass_height` | Grass height in percent, 25 to 1500 (600 by default, 3 to 6 m; 100 is natural, about 0.5 to 1.1 m by the species) |
| `grass_density` | Grass density in percent, 25 to 800 (150 by default; 100 is about 60 blades a square metre near the camera) |
| `grass_distance` | How far away blades are drawn in metres, 40 to 10000 (500 by default). Past it the ground itself carries the grass's colour on |
| `grass_width` | Blade thickness in percent, 25 to 1000 (100 by default) |
| `grass_coverage` | How fully plants fill the ground they can grow on, in percent, 50 to 300 (100 by default) |
| `grass_detail` | Blade detail: `simple`, `medium` or `detailed` (the default): how large a blade must be on the screen to be drawn with all of its bend |
| `grass_species` | Grass species (on by default): coastal, meadow, dry, forest floor and cliff grasses, in clumps. Off: one grass everywhere |
| `vegetation_flowers` | Wildflowers and ground cover: `off`, `sparse`, `medium` or `high` (the default): flowers, ferns, clover, shrubs, reeds by the water, ivy on walls, and algae afloat in calm shallows |
| `grass_transmission` | Light through leaves: `off`, `approximate` or `on` (the default): blades and tree leaves glow with the sun behind them |
| `vegetation_shadows` | Grass shade: `analytical` (darker toward the roots), `cached` (how much sun the grass around lets through as well) or `detailed` (the default: the clumps' own shade too) |
| `grass_propwash` | Propeller wash (on by default): aircraft and airships flying low press and stir the grass. Follows `effect_wake` and `air_field` |
| `grass_blast` | Explosion interaction (on by default): explosions push the grass outward in a ring |
| `vegetation_damage` | Lasting damage (on by default): blasts and crashes flatten and scorch the grass near you; it rises again in under a minute, burnt ground takes minutes |
| `vegetation_budget` | Vegetation GPU budget in ms, 0 to 16 (3 by default): fewer blades are drawn when a frame's vegetation takes longer, down to a quarter of those asked for. 0: always all of them |
| `vegetation_wind_rate` | Bending rate, 15 to 60 steps a second (30 by default); the blades move smoothly between the steps |
| `vegetation_season` | Season: `summer` (the default), `spring`, `autumn` or `winter`: the plants' colours and flowers |
| `vegetation_backend` | `auto` (the default) and `mesh`: compute culling and indirect mesh dispatch. `work_graph` (experimental): the culling and placement as a D3D12 work graph, on GPUs that have them, else as `mesh`. The picture is the same |
| `wind_strength` | Advanced graphics > Vegetation > Wind strength, 0 to 200% (25 by default): how hard the level's wind blows on grass, moss, trees, the sea, smoke, clouds and rain |
| `wind_variation` | Wind variation, 0 to 200% (150 by default): how far the wind turns from its main direction, over time and from place to place. 0 is one steady direction; higher makes grass and trees sway in varied directions |
| `wind_gusts` | Wind gusts, 0 to 200% (50 by default): how strong and how frequent gusts are. Each gust comes from its own direction and sweeps over the grass in travelling waves |
| `moss_blades` | Moss and lichen (on by default, needs `ground_cover`) on rock and damp ground, drawn as `moss_mode` says |
| `moss_mode` | Moss rendering: `material` (the rock's own surface, at every distance), `hybrid` (that, with cushions standing out of it close by) or `leaves` (the default: small leaves too, twice as far) |
| `moss_height` | Moss height in percent, 25 to 1500 (150 by default; 100 is about 4 to 10 cm) |
| `moss_density` | Moss density in percent, 25 to 800 (100 by default) |
| `moss_distance` | How far away moss has a shape of its own, in metres, 10 to 10000 (5000 by default); past it, it is the rock's surface |
| `moss_width` | Leaf thickness in percent, 25 to 1000 (100 by default) |
| `modern_target_markers` | HUD > HD 2D draws the HUD with shaders at the screen's resolution in the original colours: tracking brackets, pointers, gunsights, gauges, radar and map frames, map symbols, numerals, weapon icons and panels; text, level maps and the menus' pictures (the title screen's logo, rating and start prompt included) are redrawn sharp. On by default. Turn it off to use the original sprites or custom texture replacements. |
| `hud_texture_override` | HUD > HUD texture override lets a texture pack's HUD images (upscaled or PBR) replace the shader-drawn HUD. Off by default. |
| `show_hud` | the game's HUD in missions (on by default). Off hides the radar, gauges, markers and messages; the game's menus still show |
| `pause_in_menu` | the game pauses while the in-game menu (**Insert**) is open or minimized, and carries on when it closes (on by default). Settings changed there show at once on the paused picture |
| `free_cam_speed`, `free_cam_look`, `free_cam_invert`, `free_cam_pad`, `free_cam_mouse_always` | the free camera: speed in m/s (2; the mouse wheel changes it), look sensitivity in percent (100), inverted look, the controller's sticks swapped (0 or 1), and the mouse looking without a key held while the menu is minimized. Its keys are in `[free_camera]`. Use **Minimize** at the top right during a mission. Only the Red Skies badge remains in the lower left. **Insert**, Enter, Start or clicking the badge restores the menu and holds the current view. Minimize again to keep exploring, or press **Insert** again to return to your plane. |
| `modern_water` | Enable the [FFT ocean and shoreline simulation](OCEAN.md). Tune `water_wind`, `water_choppiness`, `water_foam`, `water_spray` and `water_caustics`. |
| `frame_generation`, `frame_generator` | Request Off or 2x through 6x and choose Auto or a provider. Restart after changing either option. |
| `fps_cap` | Display > Frame pacing and latency > FPS cap: 0 unlimited, 1 the display's refresh, or a number (unlimited by default). The game's own timer follows it from the start: 30 (the original) to 240 as set, the display's refresh as that rate, and Unlimited (or a refresh above 240) frame by frame, where VSync and frame generation then set the rate. |
| `low_latency` | Display > Frame pacing and latency > Low latency: `off`, `on` (default) or `boost`. Runs the graphics card's own technology: NVIDIA Reflex (Boost keeps the clocks up), AMD Anti-Lag 2 (RX 5000 and newer, Adrenalin 24.7.1 or later) or Intel XeLL. Frame generation keeps it on. |
| `frame_limiter` | `auto` (default): when low latency runs, its driver holds the FPS cap at the frame's start, one pacer for the game and the renderer. `precise`: Red Skies' own limiter, a high resolution timer that sleeps, then spins the last moment, on absolute deadlines that skip missed slots instead of rushing. |
| `vrr_cap` | With VSync on, caps a few frames under the refresh (refresh - refresh²/3600: 157 at 165 Hz) so frames never queue behind VSync. For G-SYNC / FreeSync displays (on by default); on a fixed refresh display it judders, so turn it off there. |
| `max_frame_latency` | 1 to 3 (2 by default): frames the CPU may queue with DXGI's own waitable swap chain, used on AMD and Intel cards without frame generation. |
| `timer_resolution`, `mmcss`, `high_priority` | On by default: the finest Windows timer (0.5 ms) with power throttling off; the game's and renderer's threads in MMCSS's Games task; above normal CPU priority and a high priority GPU queue (the queue at the next start). |
| `show_fps` | performance panel in the corner (off by default): frame rate and time, average, worst frame and 1% low, a frame time graph, fps cap / VSync / HDR, output and upscaled resolution, frame generation, draws per frame, GPU and its memory, the process's CPU and memory. **F2** in game steps through full, compact and off, and turns this setting on or off with it (saved, and shown in the menu at once) |
| `diagnostics` | Display > Diagnostics and logs (on by default). Writes the session logs and `game_vars.log` in `logs\` and runs the renderer's timing diagnostics (pass and draw timers, frame pacing, hitch reports). Off writes no logs, leaves existing ones untouched and skips the timers for a little more speed; the performance panel's CPU timings then read 0. Turn it on before reporting a problem |
| `overlay_scale` | the size of the performance panel and the on-screen notes in percent (50 to 300, 75 by default), on top of the screen's own scale |
| `cheat_keys` | off by default; on: in game **F5** health, **F6** ammo, **F7** boost, **F8** planes, **F9** money, **F10** tokens turn each cheat on or off, with a note on screen (for this session; the launcher's rows are the start state) |
| `screenshot_key` | Display > Screenshot key: **F3** by default (Print Screen, Scroll Lock, Pause, Home, End, Page Up, Page Down or Delete in the menu; any Windows virtual key code in the file). It and **F12** save the picture, without the FPS counter or menu, as a PNG in `screenshots\` beside the exe. While F3 is the screenshot key, the threads' stack dump is Ctrl+F3 |
| `screenshot_hdr` | Display > HDR screenshots, with HDR output on: 0 (default) an SDR PNG, the game's own SDR picture, and `<name>_hdr.png`, a lossless 16-bit PNG of the picture as the HDR screen shows it (Rec. 2020 and PQ, marked by its cICP chunk, so HDR viewers such as Chrome, Edge or Windows Photos show it in HDR); 1 the HDR file only; 2 the SDR PNG only |
| `screenshot_hdr_format` | Display > HDR screenshot format: 0 (default) both an HDR PNG and `<name>.jxr`, a lossless JPEG XR in scRGB (Windows' own HDR stills format: Windows Photos and the Xbox Game Bar show it as HDR); 1 the PNG only; 2 the JPEG XR only. A viewer without HDR support shows either washed out |
| `fsr` | AMD FSR 1 upscaling (EASU) of a frame stretched to the output: below 100% render resolution, or the 4:3-wide frame widened to a wide screen (on by default); off is a bilinear stretch |
| `upscaler_sharpness` | Advanced graphics > Upscaling > Upscaler sharpness: AMD RCAS, 0 (off) to 100 (10 by default). FSR sharpens with it itself; with DLSS, XeSS or no upscaler it is a pass on the final image. (The old `sharpening` key is read once into it.) |
| `original_aspect` | 4:3 on any screen with bars at the sides; the game is told of a 4:3 TV, as on the console without widescreen (off by default) |
| `upscale_videos` | cutscenes and stills: bicubic upscaling and deinterlacing (on by default) |
| `replace_movies` | an MP4 in `movies\replacement\` named as a cutscene (`<movie>.mp4`; the launcher's **Dump textures and videos** writes the cutscenes to `movies\dumps\`: by `dump_video_format`, 0 the original Bink files as they are, `<movie>.bik`, or 1 lossless MP4, `<movie>.mp4`, lossless H.264 and ALAC from FFmpeg's fastest settings, about 10 GB for them all; the launcher shows the dump's size before it starts) is played in its place on the Bink file's clock (on by default): the same length at any frame rate, so a 60 fps version made by frame interpolation shows its frames between the Bink ones. Its own sound plays instead of the movie's when it has an audio track (the movie's voices, made in `BinkOpen`, then play on unheard as its clock); without one the movie's sound stays. Any codec Windows decodes: H.264, and HEVC or AV1 with Windows' video extensions. **Process game videos** (Insert > Asset packs, beside **Process game textures**) makes these from the cutscenes with the selected Clean and Upscale models: each frame through the models, as H.264 at a whole multiple of the original size (at most 4096x2304), in `movies\replacement\_local\`, the game's own sound kept. A file of your own in `movies\replacement\` is played before it. It fetches FFmpeg once, keeps lossless sources in `movies\local-source\`, and resumes a stopped build from the last 240-frame piece in `movies\refine-progress\`. |
| `shader_compiler` | `auto` (default): the renderer's shaders are compiled with DXC to Shader Model 6.0 when the GPU supports it and `dxcompiler.dll` and `dxil.dll` sit beside the exe, falling back to FXC (Shader Model 5.0) by itself; `fxc` keeps FXC. The log's first lines name the compiler and the GPU's feature level, shader model and DXR tier. The environment variable `XBE_SHADER_COMPILER=fxc` overrides it. |
| `render_percent` | of the output height (75 by default, used when no upscaler runs); above 100 renders bigger and averages down |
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

## Particles

Advanced graphics > **Particles** picks the particle system (`particle_system`):

- **Red Skies** (default, `redskies`, labelled Red Skies (MiniEngine GPU); the former GPU particles and Realistic, merged, and
  the old `modern` and `realistic` values read as it): a GPU particle system (`sdk/runtime/gpu/gpu_particles.h`) built
  on Microsoft MiniEngine's design draws the game's smoke, fire, explosions, dust, mist, spray and sparks itself, and
  simulates its own on top.
  - **The GPU pipeline (MiniEngine's).** Two persistent particle pools on the GPU. Each frame new particles are
    appended to the live pool by an atomic counter (`csemit`, MiniEngine's `ParticleSpawnCS`), the live count becomes
    the update's thread groups on the GPU (`csargs`), and the update (`cssim`, `ParticleUpdateCS`, run by
    `ExecuteIndirect`) moves every live particle and packs the survivors into the other pool, appending each to its
    draw list (additive, blended, 3D fragments, trails) with the draws' instance counts. The pools then swap. The CPU
    never reads the particles; only the alive count comes back, for the adaptive budget. Emitters are GPU-driven: the
    CPU uploads one record per effect (an explosion, a fire, an impact), and the tall grass's clippings are emitted by
    a compute pass reading the grass field itself (`csgrass`).
  - **What it draws.** Its own effects in place of the game's pictures: smoke, fire, dust, mist and spray are 3D
    volumes that take only the colour, fade and timing of the game's particles. Sparks are hot
    metal, coloured and as bright as a blackbody at their temperature, stretched along their motion, with glowing
    ribbon trails (a slot pool with a free list, `cstrailinit`) and secondary sparks off hard hits. Rain is faint streaks
    of the sky's own light; spray is clumped into drops that glint; dust surges along the ground; tracers burn white at
    the heart and red round it. Tracers, muzzle flashes and rocket flames stay the game's own draws with their shapes
    drawn by the shader. The rest of the game's particles stay its own draws with a Red Skies look
    (`particles::RedSkiesLook`).
  - **Material impacts.** Bullet and debris hits throw what the surface is made of (`particles::ImpactMaterial`, from
    the game's impact texture): metal (sparks, fragments, a puff of smoke), wood (splinters and dust), stone (chips,
    dust, grit), sand (dust and grit), water (spray and mist), glass (shards and grit) and grass (dust, clippings in the
    grass's own colour, grit).
  - **Fragments, embers, ash and leaves.** Explosions throw tumbling 3D fragments, drawn instanced from the GPU's mesh
    list with lighting, specular and Fresnel. They fall with drag, bounce by material, come to rest, burn (shedding
    embers) and sink in the sea with a splash. Fires shed embers and ash. Leaves, ash and grass clippings flutter down
    in the wind with curl-noise turbulence. Blasts, low aircraft wakes and strong wind tear clippings from the tall grass.
  - **The sea.** Where the simulated ocean is drawn, particles collide with its actual wave surface (the FFT
    displacement). Sparks and embers go out, droplets fall back in, fragments sink, and leaves and ash float and drift.
    Hard hits leave patches of foam spreading and fading on the water.
  - **Transparency.** Blended particles use moment-based order-independent transparency (no sorting pops; fire never
    shows through the smoke in front of it).
  - **Motion and light.** Gravity, buoyancy, drag, the level's wind and gusts, curl-noise turbulence, the planes' wakes
    and the explosions' blasts move them. They bounce off the depth buffer and the ray traced world, are soft where they
    meet the scene, and are lit by the sun, the sky and nearby fires. Smoke and fire volumes shadow themselves and each
    other from the sun. The air over fire and explosions shimmers.
  - **Speed and precision.** Particles hidden behind the world are culled on the GPU (tiled occlusion culling: the
    farthest depth over 16, 64 and 256 pixel tiles, by the particle's size). With collision by depth, particles also bounce off a distance field
    of the static world round the camera, where the depth buffer shows nothing ahead of them. On Shader Model 6.6 GPUs
    the game's own particle batches are drawn with bindless textures, so neighbouring batches merge into one draw. With
    Async particle simulation (`async_particles`, on by default) the simulation runs on a D3D12 compute queue beside
    the next frame's world, and its particles are drawn one frame later. Mesh-shader fragments are not used.
- **Enhanced** (`enhanced`): the game's own particles with the Red Skies touches: soft particles, smoke lighting, explosion debris,
  shockwaves and 3D particles (smoke, fire, sparks and glows drawn as lit, moving volumes in place of flat cards), always on.
- **Vanilla**: the game's particles as they were; soft particles, smoke lighting, explosion debris and shockwaves off.

| Key | Values |
|---|---|
| `particle_system` | `redskies` (default; Red Skies, MiniEngine GPU), `enhanced` or `vanilla` |
| `particle_quality` | `low`, `medium`, `high`, `ultra` (default), `cinematic`: the GPU particles' budget (16384, 32768, 65536, 131072, 262144), how many each effect throws off (40% to 200%), the resolution smoke and fire are marched at (25%, 50%, 50%, 75%, 100%) and their march steps (8, 16, 24, 32, 48), the fluid's steps a second (15, 20, 30, 30, 30), the resolution the other blended particles are drawn at (half at low and medium, full from high), spark trails (none, one per 128 particles, per 64, per 64, per 32), fragments (flat cards at low and medium, 3D meshes from high), PhysX bodies at once (16, 32, 64, 128, 160) and the GPU budget (0.75, 1.5, 2.5, 4, 6 ms) |
| `gpu_particles` | the GPU-simulated particles thrown off effects (on by default) |
| `particle_budget` | `adaptive` (default) eases emission down as the budget fills; `fixed` lets new particles replace the oldest |
| `particle_draw_distance` | how far GPU particles are drawn, 250 to 8000 units (5000 by default) |
| `volumetric_explosions`, `volumetric_smoke` | 0 off to 4 ultra (4 by default): volume steps for fire and explosions, and for smoke, dust and mist |
| `particle_lighting` | sun, sky and fire light on particles (on by default) |
| `particle_shadows` | 0 off to 4 ultra (3 by default): how strongly smoke shades itself away from the sun |
| `heat_distortion` | air shimmering over fire and explosions (on by default) |
| `particle_collision` | `hybrid` (default): GPU sparks, embers, droplets and dust bounce off what is on screen, and off the ray traced world (when the RT scene is built) where the screen cannot tell (at medium quality the world's distance field in place of rays, at low the screen alone); `depth`: the screen only; `world`: the ray traced world only; `off` |
| `fluid_simulation` | `full` (default), `selective` (at most four sources at once) or `off`: explosions on land and burning fires near the camera are simulated: fuel burning into heat, soot and swelling gas, carried by the wind and stirred by the planes' wash. It flows round hills and buildings near the camera (to about 2.5 units' detail, once their distance field is built) |
| `fluid_solver` | `native` (default): Red Skies' own sparse solver, wholly on the GPU with the renderer; `flow`: NVIDIA Flow on a Vulkan device of the same GPU, its results read back a frame or two behind (needs Vulkan and `nvflow.dll` and `nvflowext.dll` beside the exe). Replaces `nvidia_flow` |
| `particle_turbulence` | the planes' wakes stir GPU particles (on by default; needs aircraft wakes) |
| `contrails`, `contrail_width`, `contrail_density`, `contrail_length` | the planes' wing trails and the condensation at their wingtips in clouds (on); width and length 25 to 400%, density 0 to 400% (100) |
| `vapour_trails`, `vapour_width`, `vapour_density`, `vapour_length` | wingtip vapour in smoke and terrain mist (on); the same ranges |
| `trail_dynamic` | both denser, wider and longer in clouds, mist and smoke, thinned by the hot air of fire and explosions (on) |
| `cloud_wisps` | the game's cloud puffs round the plane drawn as GPU cloud wisps streaking past (on by default) |
| `tracer_smoke` | tracers leave a thin, wavering trail of smoke along their path (on by default) |
| `tracer_smoke_amount` | how thick the trails are, 0 to 300% (25 by default) |
| `tracer_smoke_width` | how wide the trails' puffs are, 25 to 300% (25 by default) |
| `cloud_wisp_amount` | how many wisps, a multiplier of the game's cloud puffs, 0 to 400% (25 by default) |
| `cloud_wisp_dynamic` | more wisps the faster the plane flies and while boosting, most inside clouds, terrain mist and smoke, few when slow in clear air (on by default) |
| `cloud_wisp_streaks` | how far the wisps draw out along the plane's flight past them, 0 (round puffs) to 300% (25 by default) |
| `cloud_wisp_width` | how wide the wisps' streaks are, 25 to 200% (50 by default) |
| `particle_environment` | wind, gusts, turbulence and blasts move GPU particles (on by default) |
| `particle_upscale` | `before` (default): the particles are drawn into the frame the upscaler takes, so DLSS, FSR or XeSS upscale and anti-alias them, with a reactive mask (what the particles changed this frame) so moving effects do not smear; `after`: drawn over the upscaled frame |
| `air_field` | Shared air (Red Skies particles): one GPU air field round the camera carries each aircraft's propeller wash and each explosion's blast of air; the GPU particles, NVIDIA Flow's smoke and fire, the grass and the volumetric clouds and mist move in it with the wind and the planes' wakes (the clouds not with Async particle simulation on; on by default) |
| `async_particles` | Async particle simulation (Red Skies particles): the GPU particles are simulated on a separate D3D12 compute queue alongside the next frame's world, then drawn one frame later; it falls back to the in-line simulation with world (ray traced) collision and over tall grass (on by default) |
| `physx_debris` | PhysX debris (Red Skies particles): the pieces explosions tear off aircraft and buildings are NVIDIA PhysX 5 rigid bodies on the CPU, shaped like the piece, colliding with the world and each other, floating and sinking in the sea, with sparks, chips and spray where they strike (on by default) |
| `blast_wreckage` | Blast wreckage (Red Skies particles): large explosions throw out plates of scorched, often burning metal, broken apart by NVIDIA Blast when they land hard or another blast reaches them (on by default) |
| `particle_temporal` | Temporal volumes: smoke and fire volumes march from a point that changes each frame and build up over frames, reprojected and clamped (on by default) |
| `particle_diagnostics` | particle counts, GPU time, the budget step, the collision mode and the game's particle textures seen, in the log every five seconds (on by default) |

Soft particles, explosion debris (with its amount) and shockwaves keep their own switches under Effects. Debris
amount also scales the GPU particles.

**The effects volume.** Smoke, fire, dust, mist and spray larger than about a third of a unit are not drawn one by one: all of them, the simulated fire and smoke and the smoke trails are put into one sparse volume round the camera (`volume_fx.h`), lit once and marched once a pixel, however many overlap. A damaged aircraft, a rocket and a burning fragment each leave one unbroken trail of smoke that the wind carries, bends and spreads (`fx_ribbons.h`). `tools/particle_validation/volume_test.py` draws, times and checks all of it without the game.

**GPU budget.** The particles' passes are timed on the GPU (each part in the log with `particle_diagnostics`). With `particle_budget` adaptive, past the quality's budget (0.75, 1.5, 2.5, 4, 6 ms) they step down every half second, in order: distant emission halved, fewer volume steps and coarser detail, fewer secondary embers and debris, fewer fluid sources. They step back up below 60% of it. Besides, the GPU thins Red Skies' own extra particles (never the game's) when the pool fills or the blended ones cover the screen more than four times over, and the volume's cells grow coarser when its bricks run short.

**Weather and the world.** With `particle_environment`, rain falls round the camera as GPU drops, drifting with the wind and ending where they land; rain thins dust and embers and thickens mist and spray. Thick smoke and dust shade the world under them (`particle_shadows`). A rocket's trail is the game's own smoke and flame ribbon, drawn whole. A rocket shimmers once it has left the
plane that fired it. Engines shimmer behind nearby planes in flight (`heat_distortion`), and embers cool from white through orange to red. Explosions the game reports through its particle hooks are preferred to those found from effect lights, each burst thrown once.

**Dependencies.** `build.bat` installs missing build tools with winget (Git, CMake, Ninja, LLVM) and fetches NVIDIA
Flow (the PhysX repository's `flow` folder) into `vendor\nvflow`, then the shader compilers Flow pins, each only when
missing: slang v2025.6.1 into `vendor\nvflow\slang` and DXC 1.7.2308 into `vendor\nvflow\dxc`. `cmake\NvFlow.cmake`
builds Flow's shader tools, its shaders and `nvflow.dll` and `nvflowext.dll` (copied beside the exe), plus Red Skies'
export shader (`sdk\runtime\gpu\nvflow_export`). Without the compilers it uses the Vulkan SDK's (`VULKAN_SDK`).
All of it is optional: without Flow or a slang, the game builds without it and the fluid grids use Red Skies' own solver.

## Target build

The retail USA `default.xbe`: title `0x4D530021`, built 2003-09-21, SHA-256
`f923b28f390d0c036cdc7cf3a2d9becd7d9b2e61314a6c7b3278116bc25b98ba`. Other releases and the 2003-12-09 beta have other
addresses and won't run with this config.
