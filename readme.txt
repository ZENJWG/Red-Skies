Red Skies
=========
Red Skies is a fork by Zeneric of "Crimson Skies High Road To Revenge Repo", nacholuver1's native PC recompilation
of Crimson Skies: High Road to Revenge (Xbox, 2003), renamed Red Skies for this fork. The recompilation, the port
and the launcher are nacholuver1's work; Red Skies adds to it. See Credits at the end.

Original project: https://github.com/nacholuver1/Crimson-Skies-High-Road-To-Revenge-Repo
This fork:        https://github.com/ZENJWG/Red-Skies

You need your own copy of the game (the USA retail disc image or the extracted game folder). Neither the original
project nor this fork contains any game data or code.

New in 1.25.0
  Raster shadows and water reflections now share cached geometry.
  Enable Grass and moss under Advanced graphics. Display controls modern
  target markers and interface animations in the launcher and Insert menu.
  Local refinement keeps all mesh presets and converts PNGs to BC7 DDS.
  To keep editable PNGs, turn off Delete source PNGs before playing.
  See changelog.txt for details.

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

Local refinement
----------------
Open Graphics > Local refinement in the launcher or Insert menu.

Textures
  Delete source PNGs is ON by default. Turn it off before playing or
  converting to keep originals. BC7 is lossy. Back up editable artwork.
  This applies to replacement PNGs loaded during play and generated images.

  1. Select Open generated folder (textures\replacement\generated).
  2. Add PNGs, including subfolders. Any name works for conversion.
  3. Select Convert PNGs to BC7 DDS. No model or Python setup is needed.
     Each DDS is saved beside its PNG with mipmaps. Dimensions round up to
     multiples of four. Conflicts and failed conversions keep the source.

  For in-game use, enable Texture replacements and include the original
  16-digit hexadecimal texture key in the filename. A supplied DDS takes
  priority. Move it aside before converting edited artwork with the same name.

Game asset builds
  Select your game first. Setup may download private Python tools. Keep
  the menu open or minimized until processing finishes.
  - Meshes. Choose Normal models and optional lower-detail LOD models.
    Set LOD switch distance in game units. Refine game meshes builds missing
    presets or rebuilds only the normal preset. Low, Medium and High persist.
  - Textures. Put trusted weights in models, choose Clean or Upscale or both,
    then Process game textures. Repeat with the same models to resume.
  - Materials. Build local materials uses original textures unless Build
    from replacements is enabled. Normals only bypasses material maps.
  Rebuilding textures or materials replaces matching PNGs and DDS files
  anywhere under generated. Other filenames stay untouched. Keep custom
  files outside the managed _local and _materials folders.

Material maps (optional)
------------------------
A material map is a <texture>_rs.png beside the texture pack's image it belongs to (the same name with _rs at the
end), anywhere under textures\replacement:
  R  normal X        G  normal Y (up, as OpenGL)        B  roughness        A  metallic (leave out for none)
pbrtools makes them from the pack:
  pbr_batch.bat "<Red Skies>\textures\replacement" "<Red Skies>\textures\replacement\_rs" --redskies
Settings (modern graphics page, Surfaces and weather): Material maps (PBR) On, Material bumps and Material shine
(0 to 200%). Turn on Texture pack for manual maps. Textures without a map keep Surface detail.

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

Playing
-------
Choose your disc image or extracted default.xbe in RedSkies.exe and start
the game. The first launch translates the game code locally. Press Insert
for settings during play. See README.md for setup, controls and diagnostics.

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
