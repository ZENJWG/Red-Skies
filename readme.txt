Red Skies
=========
Red Skies is a fork by Zeneric of "Crimson Skies High Road To Revenge Repo", nacholuver1's native PC recompilation
of Crimson Skies: High Road to Revenge (Xbox, 2003), renamed Red Skies for this fork. The recompilation, the port
and the launcher are nacholuver1's work; Red Skies adds to it. See Credits at the end.

Original project: https://github.com/nacholuver1/Crimson-Skies-High-Road-To-Revenge-Repo
This fork:        https://github.com/ZENJWG/Red-Skies

You need your own copy of the game (the USA retail disc image or the extracted game folder). Neither the original
project nor this fork contains any game data or code.

Aircraft water wakes
--------------------
Low, fast planes leave surface wave packets and foam trails on the modern ocean.
Advanced graphics > Water & effects: Aircraft water wakes and Flyby wake altitude.
Advanced graphics > Performance: Aircraft wake budget. See docs/AIRCRAFT_WATER_WAKES.md.

Support
-------
If you enjoy Red Skies, you can support Zeneric's work on it on Patreon: https://www.patreon.com/cw/zeneric09

Mesh pack (optional)
--------------------
In the launcher or Insert menu, open Graphics and turn on Dump meshes. Play until you see the object.
Original meshes are automatically saved as OBJ files even with Mesh pack off. Turn off Dump meshes to stop.
Open the OBJ files in meshes\dumps beside RedSkies.exe. Each file is one draw, so an aircraft may
have several parts, materials and levels of detail. Edit a copy in Blender and export it with the
same axes, scale, UVs and normals. Triangulate faces and keep the exact filename.
Put the edited OBJ in meshes\replacement. Subfolders work. Turn on Mesh pack to load replacements.
The game checks for changes each second. Remove a replacement to restore the original.
Only supported depth-writing 3D triangles are saved. The original textures and collision remain.

Optional asset packs
--------------------
Open the pre-game launcher > Graphics > Download asset packs, then choose either pack.
RecompLauncher also offers optional setup checkboxes. Nothing downloads unless selected.
Mesh replacements: https://drive.google.com/file/d/1X1_m_gFlclwi-FTThhgcoydqnrSYLuSp/view?usp=sharing
Texture + PBR replacements: https://drive.google.com/file/d/1qUoh5kB0__B4w8zE8b-AdBAzVJjFKAp0/view?usp=sharing
The installer extracts into meshes\replacement or textures\replacement beside RedSkies.exe.
Matching asset keys are replaced; unrelated local files are preserved. The pack is enabled on success.
If Drive blocks automatic download, open its page and choose Install archive from file after downloading.
Windows tar.exe must support the archive (ZIP, 7z or RAR). Close other Red Skies instances first.
Allow space for the archive and extracted files. Turn off the corresponding Graphics setting to disable.

Material maps (optional)
------------------------
A material map is a <texture>_rs.png beside the texture pack's image it belongs to (the same name with _rs at the
end), anywhere under textures\replacement:
  R  normal X        G  normal Y (up, as OpenGL)        B  roughness        A  metallic (leave out for none)
pbrtools makes them from the pack:
  pbr_batch.bat "<Red Skies>\textures\replacement" "<Red Skies>\textures\replacement\_rs" --redskies
Settings (modern graphics page, Surfaces and weather): Material maps (PBR) On, Material bumps and Material shine
(0 to 200%). Texture pack must be On. Textures without a map keep Surface detail.

New in 1.24.0
  Modern Sky adds branching lightning and sparks during storms. Strikes light
  clouds, aircraft, buildings and terrain. Thunder keeps its original timing.
  Rain spreads outward in forward flight and follows turns and rolls.
  Reduced DXR shadow popping when turning back toward scenery and corrected
  dark triangles caused by damaged Lost City texture mip levels.
  When the cinematic bars retract, the renderer can briefly reuse the last
  lit scene to cover a blank frame.
  Open Graphics > Advanced graphics > Lighting mode in the launcher or the
  Insert menu. Auto selects DXR on GPUs with DXR 1.1 and Shader Model 6.5.
  Other GPUs use Raster for shadows, ambient occlusion, indirect lighting
  and water reflections. Restart after changing modes in game.
  Waves now wash up the beach and recede. Foam and wet sand follow the waterline.
  Precompiled sky and water shaders reduce compilation work at mission start.
  Fixed a free camera issue that sent movement to an invisible view. During a
  mission, press Insert and choose Minimize to fly. Press Insert to hold the
  view and reopen the menu, then Insert again to return to the plane.

New in 1.23.0
  Distant meshes and ray-traced shadows now share a depth calculation on matching
  draws. Fog and mist follow the same camera jitter to reduce visible flicker.
  Matching replacement meshes stay active at every distance. Dump meshes is off
  by default. Optional LOD aliases can extend coverage to lower-detail models.
  Effects Quality offers Manual, Balanced and Performance profiles.
  Aircraft leave wakes on water and stir nearby smoke, clouds and mist.
  Real-time cinematics use synchronized side bars and reset history on camera cuts.
  Updated HDR calibration, DLSS sizing, sky lighting and loading-screen textures.
  Normal startup is restored. World textures load on demand; matching loading-screen art is prioritized.
  Optional scenery meshes add coastal ridges, layered mesas, cave walls, rubble and
  window trim. Build them from your own extracted game with the tools in the source
  repository. See docs/MESH_PACKS.md and enable Graphics > Mesh pack. Collision stays
  the same. Extra triangles may affect performance, especially with ray tracing.
  During single-player, open Insert > Cheats > Campaign missions. The first tab
  shows five Sea Haven entries. Click another region or press Tab, Shift+Tab,
  Page Down, Page Up or LB/RB to see the other scenes. Select one of the 20 entries
  with Enter or A. Resume or press Insert to start it from the beginning.
  Clear selection cancels the jump. The selection applies once.
  Save first. Unsaved progress is lost and normal autosaves may affect the active pilot.
  Subsequent achievements in this session count as Casual.
  Press Insert during a mission and choose Minimize. Only the winged Red Skies badge stays
  in the lower left. Press Insert once to restore the menu and again to close it.
  Modern water combines wind waves and swell with a GPU simulation of shallow water
  and drifting foam. Adjust wind, choppiness and foam in Graphics.

Optional frame generation
  Keep an upscaler or native AA active, select Auto for the generator and restart.
  Available multipliers depend on your GPU and driver.
  For the experimental RTX 20/30 option, see the requirements and limitations at
  https://github.com/sdli1995/dlssg_for_sm86/blob/main/README.en.md
  Use only for offline play on Windows x64 with hardware-accelerated GPU scheduling
  enabled and NVIDIA driver R580 or newer. Close the game. In the extracted release
  folder review Install-SM86.ps1 and use PowerShell to run it.

  To disable it, close Red Skies and move the installed version.dll, dlssg_sm86.ini
  and dlssg_sm86 folder out of the game directory.

What this fork adds
-------------------

Graphics
- New D3D12 renderer on Shader Model 6, with native HDR10 output. Auto follows Windows
  HDR; the in-game HDR tab reports actual output and effective white/peak. Brightness
  changes apply live in HDR; see docs/HDR_VALIDATION.md.
- Ray tracing: soft sun shadows (including trees and fences), ambient occlusion and global illumination, and
  reflections on the water and in place of the game's old environment maps. Shadows stay put as the camera turns.
  A Status row in the menu shows the GPU's DXR level, the effects running and their GPU time.
- Modern sky with volumetric clouds, stars, fog, terrain mist and level weather. The sun has a soft edge and a glow.
  Fog is light near you and heavy far away, so the distance and the far sea fade into the sky at the horizon.
- The new ocean combines three FFT wave bands with terrain-driven shallows, spray, wakes and foam
  that travels with the local current and fades as waves recede.
- Faster sky, fog and god rays: the light that is the same for the whole screen is worked out once a frame.
- Effect lights with halos through fog, soft particles, explosion sparks, embers and lingering smoke, shockwaves,
  a boost effect, subtle cloud/smoke/mist wingtip vapour (not clear air or low altitude alone), light shafts, a colour grade for each region and camera effects.
  Moving aircraft and eligible nearby airships/assets stir local clouds, fog and smoke; see docs/ATMOSPHERIC_WAKES.md.
- Smoke, fire and explosions react to the planes flying through them: pushed aside and swirled in their wake.
- Glossy planes, caustics and sun glitter on the water, and trees that sway in the wind.
- Worker threads compile new shaders and the renderer caches pipelines on disk between runs and levels.
- Longer draw distance, with trees, smoke, clouds and lights reaching as far.
- Upscaling and anti-aliasing: DLSS/DLAA, FSR and XeSS, plus RCAS sharpening.
- Frame generation: DLSS-G (native or optional third-party compatibility package), FSR FG or XeSS-FG.

Screen and aspect
- Native widescreen at any shape: ultrawide, narrow, portrait. Field of view is correct, with no stretching.
- Full-screen pictures and videos keep their own shape, with bars at the sides.
- Real time cutscenes show everything across the wide screen, with no pop-in at the old 4:3 edges.

Alive camera
- The flight camera reacts to your plane: it leans into turns, kicks with your guns, thumps with rockets, shakes
  when you are hit or crash, pulls back when you boost and drifts gently like a real camera. Motion and shake each
  have their own strength, or turn it off.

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
- Material maps (PBR): a texture pack can carry a material map for any texture (<name>_rs.png: normal, roughness
  and metallic in one image). Those textures get real bumps lit by the sun, the sky and every fire, explosion and
  tracer, a sun highlight sized by how rough they are, and metal that reflects. pbrtools makes them from the pack
  (see "Material maps" below).
- Replacement cutscenes: an MP4 in movies\replacement plays in place of the original, with its own sound. 60 fps
  (frame interpolated) versions play smoothly too.
- Sorted texture dumps (on by default): textures go into particles, hud, menus and world folders by what the game
  draws with them; the launcher's whole-disc dump sorts the rest by their original names.
- Dump textures and videos (in the launcher): writes every texture as a PNG, and every cutscene either raw (.bik) or
  as lossless MP4. The launcher shows the dump's estimated size and the free disk space first.

Launcher and in-game menu
- Free camera: minimise the in-game menu to fly the camera (the Minimize button in the menu's top right corner, on
  every tab); the mouse wheel changes its speed. Press Insert to restore the menu and again to close.
- HUD size (50-200%): each part keeps its shape; corner gauges grow from their corner.
- RedSkies.exe has the Red Skies badge as its icon.
- FPS counter (F2: full, compact, off), sized for the screen's DPI and in the menu's font. It shows average, worst
  and 1% low fps with a graph, frame pacing, VSync, HDR, frame generation, resolution and upscaler, draw calls,
  texture memory, GPU and VRAM, and CPU and RAM use.

Removed
- The old on-PC AI upscaling of textures and cutscenes. Texture packs and replacement videos take its place.

Notes
-----
- Settings are in the launcher. README.md has the full list of settings and how to build.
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

Advanced graphics > Performance: tune aircraft effects distance and segment budget,
shore collection interval, coastal simulation/spray, soft shadow rays and ray traced
cutout geometry. See docs/EFFECTS_PERFORMANCE.md.


Mesh performance: see docs/MESH_PERFORMANCE.md for optimized RSM/RSP assets, stable full-distance replacements, matching DXR geometry and benchmarking.


Renderer performance
--------------------
Advanced graphics > Effects Quality adds Manual, Balanced and Performance profiles, GPU-local geometry caching, unchanged RT scene reuse, adjustable AO/GI, clouds, mist, water, reflections, lighting and post-processing workload. Adaptive effects budgeting is optional. Existing meshes and textures are unchanged. See docs/RENDERER_PERFORMANCE.md for controls, benchmarking and validation limits.

Realtime cinematics: gentle 1.20x bar fade-in, synchronized edge-sliding 4:3 pillarboxes, original fade-out,
continuous frame generation on valid cinematic frames, and actual camera-cut history resets. See docs/CINEMATIC_TRANSITIONS.md.

Native LOD reuse: see docs/NATIVE_LOD_ALIASES.md for a one-time local alias builder
that reuses your installed refined RSM/RSP meshes without generating new meshes.
