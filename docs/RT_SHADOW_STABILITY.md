# Sun shadow stability

## 1.25.0

DXR and Raster use the same sun shadow switch. Check **Graphics > Advanced graphics** and the startup log before investigating missing geometry. F4 toggles the setting for both modes.

The terrain classifier uses original texture identities for Arizona mesas and terrain, Lost City cliffs and Sea Haven's volcano. These opaque, depth-writing surfaces use alpha for material blending. They cast solid shadows even when cutout geometry is disabled. The separate damaged-mip check still applies only to known damaged replacements.

Raster retains the first three 1024-pixel shadow maps and adds a fourth for distant terrain. It blends between cascades near 155, 700 and 3,100 world units and fades the last one out by 9,600. Receiver slope affects depth bias without suppressing shadow lookup on slopes turned away from the sun. The larger atlas uses an additional 4 MiB and adds one geometry pass. Both modes depend on the geometry the game submits and the renderer retains.

## 1.23.0


The supplied Sea Haven screenshot shows dark irregular patches on replacement rocks and the report describes distant flicker. The image cannot isolate direct DXR sun shadows from AO, GI, raster material normals or cloud shadowing. Source inspection identified several independent shadow hazards; this patch addresses those hazards without editing mesh or texture assets.

- Full-detail V3: matched RSM/OBJ replacements always bind, regardless of projected size. The shared DXR scene follows the visible geometry for sun shadows, AO, GI and reflections. Legacy `mesh_rt_original` and `mesh_lod_pixels` settings are no longer read. Existing configuration files need not be edited. Independent coastal and spray geometry selection is unchanged.
- Matched RSM/OBJ draws carry their source identity. Superseded retained geometry with the same source identity and world transform is removed rather than casting overlapping shadows. A replacement pack change or toggle invalidates retained CPU geometry. Other static off-screen casters remain eligible for retention. The generated geometry cache uses the source identity and replacement revision instead of sampling the expanded vertex data again; non-generated geometry still has the existing sampled key. Cutout stream masks retain shared ownership while referenced.
- Shadow-only inverse projection is computed in double precision with camera-relative translation before float upload. Reject invalid or unrelated depth neighbours when estimating the receiver normal. Ray origins now use a small world-coordinate floating-point precision offset rather than camera-distance or projected-pixel-footprint scaling; all other scene users retain the original matrix interface.
- Soft shadows use a fixed sun-disc sample pattern (a single-ray setting points directly toward the sun). The closest blocker determines penumbra width, and blocker distances are clamped to a finite half-float range. Filtering rejects off-screen and depth-discontinuous taps. No new history textures or passes. Fixed sparse directions can show more visible spatial bands than temporally rotated samples. The soft ray's closest-hit traversal can cost more than any-hit traversal; hard shadows retain early exit.
- Full-distance V2: no geometric shadow strength fade, footprint cutoff, or distance-based reduction in the sun ray count. The normal controls the ray origin bias. Only the debug view highlights back-facing surfaces separately. Fixed sun rays and depth-aware filtering are retained.
- AO/GI no longer stops at 6,000 world units or fades between 2,500 and 6,000. Its origin bias is based on world-coordinate precision, and its physical AO radius (5 units) and GI ray range (80 units) no longer grow with camera distance. The separate GI bounce falloff along the ray remains physical, not camera-distance-based. The shared scene includes visible replacement geometry for all DXR effects. AO/GI still uses its configured trace resolution.
- No collision mesh is imported by the DXR collection path: it reads the active raster draw's vertex/index data and world transform. This does not override vanilla visibility, retained off-screen caster limits, unresolved native game LODs (see [native LOD aliases](NATIVE_LOD_ALIASES.md)), screen resolution, or the sun-ray maximum travel distance (1e6 world units). Subpixel detail can still alias, especially with low render resolution; no deliberate camera-distance shadow fade remains. Smaller origin offsets and the removal of the grazing fade may expose numerical self-hits on difficult surfaces. Full-distance processing may increase GPU time.

## V5: intermittent shadow coverage

The report that shadows switch on/off does not establish that the setting is toggling. Source inspection found the following hazards:

- Confirmed static refined casters that are temporarily absent from a draw stream were removed immediately if their bounds were on screen. Keep them for up to three missing frames, unless their geometry family is superseded by a current draw. Other static off-screen casters follow the existing retention policy. A truly removed static refined object may briefly leave a shadow during this grace period.
- The 3 Mi-triangle retained-geometry limit previously counted current visible triangles too. Count only retained triangles toward this limit; visible geometry is never dropped by this budget. Memory and acceleration-structure work can increase in dense scenes. The retained geometry budget remains finite, and unmapped native LODs are not invented.
- A valid depth receiver with an unreliable reconstructed normal was treated as fully lit. Trace it using an eye-facing bias instead, without borrowing filter taps from a different surface. A narrow, fixed angular transition around the direct-light terminator (dot product -0.025 to +0.025) avoids the hard facing switch; it is independent of camera distance. The original game still supplies base lighting. No new temporal blur, distance fade or lower-detail shadow geometry is introduced.
- Use the source vertex declaration when classifying a replaced cliff's layered material. Preserve its opaque caster classification instead of treating its material alpha as foliage. If the first eligible draw lacks a valid sun direction, accept a later valid direction from the same colour/depth target. Gather retained casters even when no current triangles were accepted.
- The log now reports `RT shadow coverage: ... submitted, ... missing, ... frames with late depth draws` every 120 presents when world draws were seen. Up to eight initial missing-pass events identify the failed stage. “Submitted” means a shadow draw was recorded, not proof of correct GPU output. Late depth draws are diagnostic only; the world/HUD boundary has not been rewritten. If the pass is consistently submitted but visual flicker persists, capture a short recording with FG and then AO/GI/cloud shadows disabled separately to isolate the cause.

## Validation

V5: production Keep/Gather CPU test passed, including the three-frame grace, supersession and retained-only budget with a dense visible scene. Updated shadow source-contract, depth reconstruction and native LOD production Apply tests passed. No Windows/DXC/GPU execution.

V3: production `meshpack::Apply` CPU test passed on a synthetic RSM (cold and cached paths, 100 repeated draws, live-channel changes, cache disabled and unmatched geometry). The V2 source contract, actual Gather CPU test and depth reconstruction test passed again. No GPU or Windows test.

V2 rerun: Linux CPU depth reconstruction test passed for far planes 5,000 / 25,000 / 100,000, including jittered eye-relative reconstruction. Actual `Gather` method portable test passed component reuse, superseded terrain LOD removal, unrelated retained geometry and mask lifetime. The RSM loader test passed on an existing optimized rock sample in V1 (not rerun in V2). Updated shadow and AO/GI source-contract checks passed (not HLSL compilation).

Windows application build, DXC compilation, actual GPU execution and in-game visual/performance validation were not available. This is a targeted fix, not a verified screenshot match. The complete previous 20-group test suite was not rerun. No asset files or vendor DLLs changed.

## In-game check

1. Rebuild over the latest integrated GitHub source. Keep custom meshes on. The obsolete original-geometry and distance-threshold options have been removed; all DXR effects follow visible detail.
2. Compare the same rocks with RT shadows on/off, holding RT AO/GI and cloud shadows constant (then test those independently if needed). Fly toward and away from the rocks and check the LOD transition and distant silhouettes.
3. Compare hard shadows and soft shadows (two to four rays) with FG temporarily off; re-enable FG for the final visual test. Watch RT gather/build/GPU times. Near-field high-poly meshes can increase ray tracing work; use the existing effect-quality controls for performance, not a mismatched caster surface. No actual FPS gain is asserted.
4. If the issue persists with RT shadows disabled, provide a fresh screenshot and log: it is not solely caused by the sun-shadow pass. If it occurs only with RT shadows enabled, compare hard/soft and custom meshes on/off.

## Camera re-entry

The latest caster retention change extends the three-frame grace period to native scenery after three unchanged observations. Time outside the inner view no longer consumes the grace period. When a retained caster returns to view, the game has three frames to draw it again before it leaves the ray tracing scene. A superseding mesh revision or the absolute retention limit still removes it immediately. A removed object that previously appeared stationary can cast a shadow for three extra frames.

The coverage log reports the peak number of casters in grace per 120 presents. This count measures continuity of submitted geometry. It cannot establish what appeared on screen. To reproduce, turn the camera away from a shadow-casting ridge for several seconds and sweep back across it with mesh replacements off. Repeat with replacements enabled.
