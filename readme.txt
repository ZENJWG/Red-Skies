Red Skies
=========
Red Skies is a fork by Zeneric of "Crimson Skies High Road To Revenge Repo", nacholuver1's native PC recompilation
of Crimson Skies: High Road to Revenge (Xbox, 2003), renamed Red Skies for this fork. The recompilation, the port
and the launcher are nacholuver1's work; Red Skies adds to it. See Credits at the end.

Original project: https://github.com/nacholuver1/Crimson-Skies-High-Road-To-Revenge-Repo
This fork:        https://github.com/ZENJWG/Red-Skies

You need your own copy of the game (the USA retail disc image or the extracted game folder). Neither the original
project nor this fork contains any game data or code.

Support
-------
If you enjoy Red Skies, you can support Zeneric's work on it on Patreon: https://www.patreon.com/cw/zeneric09

Texture pack (optional)
-----------------------
Zeneric's texture pack (844 MB): Texture Pack download: https://drive.google.com/file/d/1yJA-WTy0qFWqpZ9VVUMopTEYqU_KFTWj/view?usp=sharing
Unzip it into the folder with RedSkies.exe, so the images land in textures\replacement, and keep Texture pack
On (the default). With RecompLauncher, click Logs on the game's page and go up one folder to find it.

Material maps (optional)
------------------------
A material map is a <texture>_rs.png beside the texture pack's image it belongs to (the same name with _rs at the
end), anywhere under textures\replacement:
  R  normal X        G  normal Y (up, as OpenGL)        B  roughness        A  metallic (leave out for none)
pbrtools makes them from the pack:
  pbr_batch.bat "<Red Skies>\textures\replacement" "<Red Skies>\textures\replacement\_rs" --redskies
Settings (modern graphics page, Surfaces and weather): Material maps (PBR) On, Material bumps and Material shine
(0 to 200%). Texture pack must be On. Textures without a map keep Surface detail.

What this fork adds
-------------------

Graphics
- New D3D12 renderer on Shader Model 6, with native HDR10 output.
- Ray tracing: soft sun shadows (including trees and fences), ambient occlusion and global illumination, and
  reflections on the water and in place of the game's old environment maps. Shadows stay put as the camera turns.
  A Status row in the menu shows the GPU's DXR level, the effects running and their GPU time.
- Modern sky with volumetric clouds, stars, fog, terrain mist and level weather. The sun has a soft edge and a glow.
  Fog is light near you and heavy far away, so the distance and the far sea fade into the sky at the horizon.
- New ocean (an FFT simulation) with shallows, spray and foam, and breaking waves along the coasts: they swell, curl
  and roll in to the beach as foam, each wave with its own height and foam, from a map of the coast made from the
  level itself.
- Faster sky, fog and god rays: the light that is the same for the whole screen is worked out once a frame.
- Effect lights with halos through fog, soft particles, explosion sparks, embers and lingering smoke, shockwaves,
  a boost effect, contrails and wingtip vapour, light shafts, a colour grade for each region and camera effects.
- Smoke, fire and explosions react to the planes flying through them: pushed aside and swirled in their wake.
- Glossy planes, caustics and sun glitter on the water, and trees that sway in the wind.
- Smoother play: new shaders are made on worker threads, every pipeline is kept on disk between runs and levels,
  and the texture pack loads onto the GPU a little each frame, so new effects, areas and levels don't stall the
  game.
- Longer draw distance, with trees, smoke, clouds and lights reaching as far.
- Upscaling and anti-aliasing: DLSS/DLAA, FSR and XeSS, plus RCAS sharpening.
- Frame generation: DLSS-G (RTX 40 and later), FSR FG or XeSS-FG.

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
- Texture packs: images in textures\replacement replace the game's textures at any resolution. Loading starts at
  game start, in the background.
- Optional preload: the whole pack loads at start and stays in memory until you quit.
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
  every tab); the mouse wheel changes its speed. Restore or close the menu to stop.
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
