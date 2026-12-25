# Mesh packs

1. Turn on **Graphics → Dump meshes** in the launcher or the Insert menu. This works even with **Mesh pack** off.
2. Play the scene you want to edit. Red Skies writes original OBJ files to `meshes\dumps` beside `RedSkies.exe`. Turn **Dump meshes** off to stop saving.
3. Import a file in Blender. Keep the local origin, scale, face winding and axes. Preserve vertex order for edits that keep the same number of positions. Export only the edited part as OBJ with triangulation, UVs and normals enabled. Use the same axis conversion on import and export.
4. Turn on **Graphics → Mesh pack**. Keep the entire filename, including the number before the underscore. Place the exported file in `meshes\replacement` or a subfolder there. Keep one copy per filename. The renderer checks for changes about once a second and reads the file when that draw next appears. Check `logs\crimsonskies.log` for `mesh pack` messages.
5. Remove the replacement to restore that draw, or turn **Mesh pack** off to disable all replacements.

## What a file represents

Each file is one triangle draw. A plane can use separate draws for moving parts, materials, damage states and levels of detail. Matching instances share the replacement. The filename contains the original draw count and a 16-digit hexadecimal key based on the vertex layout, geometry and index sequence. Original model names from the asset bundles are unavailable at this stage of rendering.

The game still handles movement, collision, culling and materials. OBJ material libraries are ignored. Use the texture pack for new textures. The renderer uses the first recognized UV set and normal when available. Missing and additional attributes come from the original vertices by position index, or from nearby original vertices when the position count changes. This is approximate for skinned models and does not add new bones or animations.

## Build the scenery packs

Use Python 3.10 or later with NumPy installed. Place your extracted game bundles and `airplanes.zip`
in `assets` under the project root. Close the game and back up any previous packs and hand edits
outside `meshes\replacement`. Run these commands from the project root.

```powershell
python tools/build_rock_pack.py
python tools/build_model_details.py
python tools/validate_mesh_packs.py
```

Both builders default to `out\build\release\meshes\replacement`. If you play from another
folder, copy the two generated folders beside each other under `meshes\replacement` there.
Enable **Graphics → Mesh pack**. Keep **Dump meshes** off during normal play.

If you already use a combined Strata pack, replace the second command with
`python tools/build_model_details.py --preserve out/backup/ModelDetails.rsp`, adjusting the path
to your backup. This retains unrelated entries byte for byte and drops the terrain keys now
provided by RockFormations. Use a backup built from the same game. Avoid overlaying a combined
pack on these two folders. A loose mesh takes precedence over the matching indexed draw.

The validator checks draw hashes across both packs and loose overrides, inventory counts, vertex
positions, parent ordering and triangle indices. To compare against an earlier combined pack,
append `--reference out/backup/ModelDetails.rsp`. It then checks changed faces for duplicates
and zero area and prints the number of changed draws per mission bundle.

| Area | Geometry changes |
| --- | --- |
| Sea Haven | Volcanic ridges, narrow gullies, fractured headlands and boulders on ledges above the water |
| Arixo | Sandstone beds cut by vertical fractures, weathered pillars, arches and gravel |
| Lost City | Shallow relief on tunnel walls, fluted stalagmites, broken stone and rubble |
| Chicago and finale | Raised beveled trim on rectangular window panels, with the central pane kept flush |

The US retail bundles have 97 RockFormations draws and 366 additional scenery draws updated
in ModelDetails. These models appear in the bundles for 20 campaign scenes and five multiplayer
maps. The game chooses the visible instances and levels of detail. The counts include every
level of detail. The builders use the original draw and material for each addition. They do
not spawn mission objects or alter flight paths.

## Reuse full-detail geometry for native LOD draws

If you already have the generated mesh packs, run the local [native LOD alias builder](NATIVE_LOD_ALIASES.md). It reads your game data to identify verified source/target pairs, then adds a small alias table referencing the existing refined geometry. It does not regenerate any mesh bodies. Unresolved or ambiguous native draws are not guessed.

## Model details

With **Graphics → Mesh pack** on, the renderer also looks for `meshes\replacement\ModelDetails\ModelDetails.rsp`. Move that folder outside `replacement` to disable these refinements independently of RockFormations. The pack is indexed by original draw key. Individual matching OBJ and RSM files take priority.

Run `python tools/build_model_details.py --objects out/ModelDetails-OBJ.zip` in the project root with NumPy installed to rebuild the pack, the model inventory and the optional Blender archive from the extracted game and `airplanes.zip`. The Blender files contain local positions and normals for individual draws. Only the runtime pack transfers all four original texture channels. Keep the archive outside `replacement`.

The generator turns every smooth or faceted curve into curved PN triangles (Vlachos et al. 2001) and subdivides them until the facets lie within the preset's tolerance of the curve: two levels on Low, three on Medium and four on High, within a triangle budget per section. Parts the game shades flat (tanks, pipes, columns, domes, wheels, cowlings) are smoothed across edges whose faces meet at under 40 degrees, or 50 on aircraft, airships and vehicles. Steeper edges stay sharp. On Medium and High, a boxy section's sharp convex edges get a narrow rounded bevel, 0.6% or 1% of the section's size and at most a quarter of the edge's length, so corners catch a highlight. Open edges, inside corners and UV seams whose sides disagree stay in place, so attachments and modular pieces still meet. The generator also folds foliage and recesses selected single-panel windows, doors and signs. It adjusts corner normals on flat or angular parts to soften highlights without adding triangles. These appearance changes do not affect animation timing or collision. The CSV lists the source models for each key and gives triangle counts before and after. Unchanged counts indicate shading-only changes. Model names can share parts, and a given model may have draws that remain unchanged.

## Rock formations

The generated pack lives in `meshes\replacement\RockFormations` beside the rebuilt executable. **Mesh pack** controls it. Leave **Dump meshes** off for normal play. Move RockFormations outside `replacement` to disable its 97 draws. Cave walls, rubble and window trim belong to ModelDetails. Each subfolder is named after an original model. The included `models.csv` maps draw keys to models, materials, source bundles and triangle counts.

The pack refines the original surfaces. The game still uses its own textures, lighting and collision geometry. Close to a cliff the visible relief can extend a little past the collision boundary. Drawing the extra triangles also adds work for the renderer, including ray tracing.

`tools/build_rock_pack.py` reads the local `assets` bundles using Python and NumPy. Run `python tools/build_rock_pack.py --objects out/RockFormations-OBJ.zip` from the project root to regenerate both the installed pack and the optional geometry archive. The OBJ archive contains positions and normals for viewing in Blender. Keep it outside the replacement folder, where an OBJ with the same key would override the RSM and lose the interpolated terrain channels.

The loader accepts `<count>_<key>.rsm` for the original 32-byte terrain layout. The little-endian RSM1 header contains the four ASCII magic bytes and three unsigned 32-bit counts for original vertices, final vertices and indices. Each final vertex stores three floats and one packed normal. Every added vertex then has a pair of unsigned 16-bit parent indices, followed at the end of the file by a 16-bit triangle list. The renderer averages all four short2 channels from the two parents using the original instance's values. Embedded boulders sample their host triangle through the same parent links.

## Scope and limits

- Capture covers depth-tested, depth-writing triangle draws with float XYZ positions. HUD elements, many transparent effects and custom renderer passes are excluded. Changing geometry can generate many keys. Capture briefly and switch saving off when done.
- Saving stops after 4,096 distinct keys per session of saving. Existing files are kept and count toward the limit. Keep a copy of edits in the replacement folder.
- OBJ input supports positions, texture coordinates, normals, separate and negative face indices, and triangle fans for polygon faces. Triangulate concave faces before export.
- Limits per replacement are 32 MiB of OBJ text, 262,144 vertices after splitting UV and normal seams, 1,048,576 triangle indices and 32 MiB of vertex buffers. Unreadable or rejected files leave the original draw in place.
- In `settings.toml`, `custom_meshes` enables replacement by default. `dump_meshes` enables saving and defaults to false. The bulk texture and video export command does not capture meshes.
