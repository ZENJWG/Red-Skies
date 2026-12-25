> **1.23.0 integration:** For current terrain depth and temporal changes, see [Terrain stability](TERRAIN_STABILITY.md). For local replacement asset setup, see [Asset installation](ASSETS.md). Older implementation notes below may describe superseded paths.

# Modern renderer roadmap

This fork moves the renderer (`sdk/runtime/gpu/d3d12.cpp`, Direct3D 8 drawn with Direct3D 12) toward current PC
techniques: Shader Model 6, HDR, ray tracing, temporal upscaling. The SDK work is on branch
`graphics/modern-renderer` in both this repository and `sdk/`.

The renderer is D3D12 only. There is no Vulkan backend; Proton reaches Vulkan through vkd3d-proton. A native Vulkan
backend would be a second implementation of `gpu::Backend` (`runtime/gpu/backend.h`), not needed for DXR.

## Phase 1: Shader Model 6 base (done, not yet play-tested)

- `runtime/gpu/dxc.{h,cpp}` loads `dxcompiler.dll` and `dxil.dll` from beside the exe and compiles HLSL to signed
  DXIL. The renderer's HLSL was written for FXC, so DXC reads it as HLSL 2018 (`-HV 2018`): HLSL 2021 rejects the
  generator's vector `&&`, `||` and `?:`.
- `D3D12Backend::Compile` maps every `*_5_0` profile to `*_6_0` when DXC is in use. If DXC ever fails on a shader,
  the backend logs it and switches to FXC for the rest of the session. It drops the program-to-shader keys and remakes
  a draw's or pass's other stage, so no pipeline mixes DXIL and DXBC.
- **Shader disk cache** (`shader_cache` in `d3d12.cpp`): every compiled shader is also written to `shadercache\`
  beside the exe, named by the compile's hash (source, entry, model) mixed with the compiler and its version, so a
  new DXC compiles again. `Compile` looks there before compiling. So later runs load the shaders earlier runs compiled
  instead of compiling them on the render thread: the stutter at a mission's start, when the level's shaders and the
  camera effects' all compile at once. Files are written whole under a temporary name and renamed into place; a
  file that is not a DXBC container of the right kind (DXIL or not) is ignored.
  - **Warm-up:** at start (`WarmShaders`), a below-normal thread compiles the full-screen passes' shaders
    (`kPostHlsl`'s 12 entries, spray, lens, boost, effect lights, upscaler depth and motion) into the cache while the
    intro and menus play. So even the first mission start finds them. Log: `d3d12: shaders of the camera effects
    ready on disk: …`, and every 600 frames while it changes `shaders: N compiled this run, M loaded from the disk
    cache`.
  - Delete `shadercache\` to start it again; it refills by itself.
- `QueryCaps` logs the highest feature level, shader model, DXR, mesh shader, VRS and binding tiers, wave ops and
  enhanced barriers. Extensions read them through `Context::Caps()` (`DeviceCaps` in `ext.h`); `RayQuery()` says
  whether inline ray tracing (DXR 1.1 with SM 6.5) is available.
- Setting `shader_compiler = "auto" | "fxc"`; environment variable `XBE_SHADER_COMPILER=fxc` overrides it.
- The build copies both DLLs beside the exe from the Windows SDK's `Redist\D3D\x64`. `tools/make_release.ps1` packs
  them.

Checked without the game: 1,600 shaders from `shaders.cpp` (fixed function and random vertex programs, fixed
function and combiner pixel shaders), plus the blit, FSR, depth-copy, clear and point passes, compiled with FXC 5.0
and with DXC 6.0. DXC compiled every one FXC compiled. On an RTX 4070 SUPER (SM 6.8, DXR 1.2), 169 pipelines with
the renderer's root signature were made from each compiler's output, 169/169 for both. DXC was about as fast (10.4 s
against 11.3 s).

Still to check in game: identical pictures (F3 captures on both compilers), first-run shader compile hitches, and
Proton.

## Phase 2a: how the game draws (measured)

`XBE_CENSUS=1` logs one frame's draws every 600 frames. On its first census frame it also writes each vertex
program's HLSL and the constants of up to 4 of its draws to `logs\census\<program>.txt`. Results from the menu
fly-by scenes (8 frames, about 2,700 3D draws):

- Every 3D draw uses a vertex program: 11 to 19 programs a frame, none fixed function. There are 15 to 75 2D draws
  (HUD, menus) and 43 to 48 draws to a 256x256 shadow map.
- Every program computes the position as `v0 . c0..c3`. The game fills the same registers for every draw, including
  in programs that don't read all of them:

| D3D register | Contents |
|---|---|
| c0-c3 | World x View x Projection, rows |
| c4 / c5 / c6 | sun direction (unit length) / sun colour / ambient |
| c14-c17 | World, rows (3x4 plus `0 0 0 1`): identity for terrain, a translation for placed objects |
| c18 | eye position in world space |

- Check: `c0..c3 x inverse(c14..c17)` gave the same View x Projection for all main-target draws in every frame
  (0 mismatches), and c18 sat on the camera plane (clip w = 0) for all of them.

So world-space geometry comes straight from the constants: object-space `v0` and the World rows c14-c17 for each
draw, with one camera a frame. Vertex-program output needs no capture.

## Phase 2: HDR and scene data

1. Scene targets in `R16G16B16A16_FLOAT` and an HDR10 or scRGB swap chain; tonemapping in place of the 8-bit gamma
   ramp's output.
2. Classify each draw as world, plane, sky, effect or 2D: main target with depth test and not pretransformed is
   world (Phase 2a); 256x256 is the shadow map.
3. World-space geometry: object-space v0 with World from c14-c17 (Phase 2a).
4. Stable per-object identity across frames, for motion vectors.

## Phase 3: DXR

**First step done: ray traced sun shadows** (`runtime/gpu/rt_shadows.{h,cpp}`). Settings `rt_shadows` (on by
default) and `rt_shadow_strength` (0-100, 40 by default); **F4** toggles them in game.

- Each world draw is added on the CPU: main target, z buffer, writing depth, and not mirrored (the water's
  reflection draws the scene again under a mirrored World). Most of this game's world is drawn blended and alpha
  tested, so those draws count as solid unless their texture has cut-out texels: a 1-bit flag per texture
  (`Tex::cutout`), set at upload from BGRA8, DXT1 (3-colour blocks), DXT3 and DXT5 alpha.
- Its v0 goes to world space by c14-c16 and is kept under a key: World and a sample of 16 indices and positions.
  A draw met in 3 frames is static. Once off screen it stays in the scene for 1800 frames (about 30 s), so hills
  and buildings behind and beside the camera still cast shadows into view. A kept draw inside the view frustum that
  the game did not draw (a LOD swap, a moved object) is dropped, up to 3M kept triangles. Measured in the first
  level: 110-280 draws on screen and 220-400 more kept off screen a frame. The frame's drawn and kept triangles go
  into one BLAS (fast build) under an identity TLAS.
- Before the frame's first 2D draw (or at present), one full-screen SM 6.5 pass rebuilds world position from
  reversed depth and `inverse(VP)`, then traces a `RayQuery` toward c4. Shadowed pixels are multiplied by
  `1 - strength`. Surfaces facing away from the sun are skipped; the game's own lighting already darkens them.
- While they are on, the game's own shadow is skipped: the draws of program `13B2B39CA78BD041` into the 256x256
  shadow map, listed in `gpu::g_rt_replaced_programs` by `src/common/game_info.cpp`. The map is still cleared each
  frame, so it stays empty.
- The map's readers are skipped too: world draws that sample it while it is blended or in stage 0.
  - These draws are the game's projected shadow pass, which draws the water under a plane again in its own old look.
  - That had left a lighter or darker disc around the plane over the modern water.
  - The first four are logged as "rt shadows: a draw reads the game's shadow map (...)".
- `XBE_RT_DEBUG=1` tints shadowed pixels red and surfaces facing away blue. `XBE_SHOT_EVERY=n` saves a screenshot
  every n frames.
- With the modern sky (Phase 3b) on and `cloud_shadows` set, the pass also marches the clouds' base density toward
  the sun (10 samples through the layer). Where the ray is not blocked, the colour is multiplied by
  `lerp(1 - strength, 1, cloud transmittance)`.
- Checked in game: the shadows fall on the side away from the sun, and on the water. Distant rocks shade too, since
  the blended draws went in.

### Soft shadows from the sun's disc (`rt_soft_shadows`, `rt_shadow_sun_size`)

A real shadow is sharp where the object touches the ground and widens with the distance between the object and the
ground. The sun is a disc about 0.53 degrees across, not a point. With `rt_soft_shadows` on (the default), the pass is
split in two:

- `pstrace` casts 4 rays a pixel inside the cone of the sun's disc (half angle 0.0046513 rad times
  `rt_shadow_sun_size` / 100, which is 25-1000, 100 by default). The rays follow a Vogel spiral turned each frame by
  interleaved gradient noise. It writes visibility, the mean distance to what blocked the rays, the clouds'
  transmittance and the pixel's kind to an RGBA16F target the size of the screen.
- `psresolve` filters it in PCSS style. The penumbra is the blocker's distance times the cone's angle, in pixels at
  the pixel's depth (at most 40 px). It takes 16 taps on a spiral over that radius, weighted against taps off the
  centre's plane so shadows do not bleed across edges, and multiplies the colour as the hard pass did. The
  upscaler's temporal accumulation removes the per-frame noise that is left.

Off, the single hard ray of the first version runs.

Next: alpha-tested foliage (any-hit with texture alpha), a BLAS per mesh with instances instead of one rebuilt each
frame.

Per-frame bottom-level acceleration structures, cached by vertex data hash, and a top-level one. Inline `RayQuery`
(SM 6.5) for sun shadows (replacing the 256x256 shadow map), AO, and water and metal reflections. Then GI with
ReSTIR, denoised with NRD.

## Phase 3b: modern sky and volumetric clouds

`runtime/gpu/modern_sky.{h,cpp}`, after Guerrilla's Nubis. The research and formulas are in
[NUBIS_CLOUDS.md](NUBIS_CLOUDS.md). Setting `modern_sky` (off by default); **F6** toggles it in game. Settings
`cloud_coverage` (0-100, 65), `cloud_bottom` and `cloud_top` (game units, 1500 and 4000), `cloud_shadows` (on).

- The game's sky is program `162F75947F17F05F` (two draws, first in each frame, z test off), listed in
  `gpu::g_sky_programs` by `src/common/game_info.cpp`. While the modern sky is on, its first draw is replaced by
  one full-screen pass from the same camera, and both are skipped. The projection's near and far planes are about
  0.4 and 50,000 units, with the camera at 14 units over the sea. That fits 1 unit as about 1 metre, so Nubis'
  heights are used as they are.
- **Noise** made once by compute (SM 6.0): a 128³ RGBA8 volume (R Perlin-Worley, G B A Worley fBm at periods 4, 8
  and 16) and a 32³ volume (Worley fBm at periods 2, 4 and 8). Both tile.
- **Atmosphere**: Rayleigh and Mie single scattering (16 view samples by 6 sun samples) on a 6360 km planet, a
  limb-darkened sun disk at c4, and sun irradiance tinted by the game's sun colour c5, so each level's time of day
  carries over. The horizon fades to the fog colour (render state 138), which the game's terrain and sea fade to.
- **Clouds**: a spherical shell between `cloud_bottom` and `cloud_top`. Weather (coverage and type) comes from a
  slow slice of the base noise, moving with a 12 units/s wind. Density uses the 2017 height gradients (stratus to
  cumulus), Perlin-Worley eroded by the Worley fBm, coverage, and detail erosion (billowy at the base, wispy above).
  The march (64-128 steps) is cheap until a hit, then full, and goes back to cheap after 8 empty samples. Light uses
  6 cone samples and one far one toward c4, `max(exp(-d), 0.7 exp(-d/4))`, the dual-lobe Henyey-Greenstein with a
  silver lining, the 2017 in-scatter probability, and ambient c6 by height. Far clouds fade into the sky colour
  (aerial perspective).
- **Two passes.** Pass 1 renders the atmosphere and clouds at half resolution into an RGBA16F target (linear
  colour, alpha = cloud transmittance). The march start is jittered per frame, and each result is blended 20/80 with
  last frame's. To find a pixel's place last frame, the shader projects its first cloud hit (or a far point) through
  last frame's View x Projection, and two targets ping-pong. Pass 2 upsamples at full resolution, adds the sun disk
  behind the clouds, then applies exposure `1 - exp(-x)` and gamma 2.2, since the game's targets hold display
  values.

- **Pass 3, after the world** (where the RT shadows go: before the first 2D draw, or at present). This pass is full
  resolution, blended as `target x T + clouds`. It reads the depth buffer and marches the clouds between the
  camera and each surface, so a mountain can stand inside a cloud and the sea stays under the clouds when flying
  above them. Only pixels whose path crosses the cloud layer pay for it. Then it adds **god rays**: 32 samples
  from each pixel toward the sun on screen, counting sky pixels near the sun that neither the world (depth) nor a
  cloud (the half-resolution alpha) hides. The rays fade out as the sun leaves the screen or sets.
- **GPU time** (RTX 4070 SUPER, 1280x720, timestamp queries, logged every 600 frames as `gpu time:`): sky 0.38-0.45
  ms, overlay and god rays 0.1 ms, RT shadows with cloud shadows 0.45-0.56 ms.

### Sky dome (`sky_dome`, `sky_dome_strength`)

Each level's own painted sky (the game's panorama, the sky draw's texture) is drawn over the modern atmosphere, in its own colours. The modern clouds are tinted to match the panorama's painted clouds. No sky textures of the player's own are read any more: the earlier `textures\skydome\*.png` pictures and `stars.png` are not used. The stars are the procedural ones.

- **The picture:**
  - Level 0 of the sky draw's texture is kept when the level's sky is read (`SkyWeather`): as BGRA, or as the guest's bytes to decode on the dome's thread.
  - When the texture pack (`custom_textures`) holds a copy of the same shape under the dump's name (`textures\replacement\<w>x<h>_<key>_<format>.png`), that copy is used instead.
  - On a thread of its own, it is remapped into the 1024x1024 fisheye the shader reads (2048 from a pack copy 2048 or wider, 4096 from 8192): overhead in the middle, the horizon at radius 0.49. A new level's picture fades in over 1.5 s.
- **How it lies on the sky** (`SkyPanoMap`), fitted once per panorama from the sky draw's own vertices:
  - Each vertex's direction from the eye (World c14-c17, eye c18) is set against its texture coordinate (`v2 x c20.x`, as program `162F75947F17F05F` computes it).
  - Across: the best circular fit of u against the azimuth, at +-1 or +-2 turns.
  - Down: least squares of v against the angle from overhead. The first level fits as v = -1.06 + 0.60 x the angle, so v wraps, as the game's sampler wraps it. Clamping it had painted the whole sky in one row's colour.
  - Log: `sky dome: the game's sky lies as u = ...`. When the vertices do not read or fit, u is the azimuth / 2 pi and v the angle / 90 degrees, top row overhead.
- **It does not turn.** The dome is laid on once and stays fixed to the world. The slow drift the earlier painted decks had (0.0015 rad/s) was our own, not the game's, and is gone. Whether the game's own sky turns is checked each level from its World matrix's yaw, and logged once: "sky dome: the game turns its own sky ..." or "... did not turn in 60 s".
- **Drawing it** (`SkyAndClouds`): the display colour is taken back to the radiance the composite's exposure shows as that colour (`-log(1 - lin) / exposure`, as `LevelSky` does). The atmosphere is blended toward it by `sky_dome_strength` before the horizon fog. Below the horizon its bottom row is used. The volumetric clouds, altocumulus and cirrus are drawn over it.
- **Cloud colors** (`PaintedCloudTint`) come from the game's original pixels before any texture pack substitution.
  The renderer compares pixels in the upper 85% of the panorama with the 30th percentile of each row's brightness.
  It weights cloud pixels by their brightness above that threshold plus 0.08, averages in linear light and converts
  back to display RGB. Sparse highlights blend toward the sky average to keep stars from lighting a whole bank.
  The log records the result under `painted cloud RGB (display)`.
- **Volumetric and high clouds** use a local sample of the dome at mip 3. The measured color contributes more
  where the artwork shows clear sky. Simulated light and shadow scale all three channels together. Nearby
  cloud banks use the measured color and their own lighting. The strength slider blends each result once.
- **Sun and haze** use the painted cloud mask and local brightness to suppress a second bright disc on dark
  patches. At full strength the painted sky keeps its brightness before horizon haze and camera effects.
  The disc and shaft passes sample the artwork along the light direction. The
  overlay reduces background transmission by the brightest scattered channel
  so that the combined light stays within the display range.
  The default is 100%. Saved profiles retain their existing setting.

- `XBE_RT_DEBUG=1` shows cloud shadow in magenta, beside geometry shadow in red and surfaces facing away from the sun
  in blue. Checked: cloud shadows fall on the first level's beaches.

Not done: the sea's sun glint still comes from the game's own water shader and its idea of the sun, which may sit
elsewhere than c4. Moving it means finding the constant or texture that water program `059DE1AE0934F491` reads.

## Phase 3c: modern water (Sea of Thieves style FFT ocean)

> This section describes the earlier renderer. See [Modern water](OCEAN.md) for the 1.23 spectrum, shoreline solver and foam advection.

Research and sources are in [SEA_OF_THIEVES_WATER.md](SEA_OF_THIEVES_WATER.md). The code is in `sdk/runtime/gpu/modern_water.{h,cpp}`.

- **Settings**: `modern_water` (off by default; F11 toggles it in game), `water_wind` (m/s, 9), `water_choppiness` (%, 100) and
  `water_foam` (%, 50).
- **Replacing the sea**: at the first draw of a frame by `0CF9C60C8E58BBF7` or `92E7D8E443E0C1E7` whose sampled
  vertices lie at sea level on the world's target, the backend does three things. It copies the depth buffer (for
  shore foam), runs the simulation, and draws the ocean grid with reversed depth. Later sea draws in that frame are
  skipped. The ray traced shadows and the cloud overlay then see the new sea in depth, as they saw the old one.
- **Simulation** (compute, each frame): three 256² cascades of 1013, 229 and 53 units. Phillips spectrum per band,
  with A = 0.0017 (significant wave height about 0.2 V²/g). Stockham radix-2 inverse FFTs pack two real fields into
  each complex transform. Choppy displacement, slopes and Jacobian. Foam is injected where J folds, then faded and
  blurred with feedback.
- **Shading**: Schlick Fresnel reflection of the modern sky's environment map. The sun is a Karis sphere light on
  GGX. Rare's deep/subsurface colour blend uses view angle, the sun behind the wave and a peak mask. Shore foam and a
  soft edge come from the depth copy. The game's linear fog is applied last, and the sky's exposure and gamma.
- **F11 shadowing**: F5-F10 are the cheat keys, and their handler runs first. F6 (modern sky) is therefore reached only
  while cheat keys are off, which is why water uses F11.

### Shore: shallows and surf

- **The game's shore water is skipped while the modern water is on.** That is the strip of coloured, foaming water laid over the beaches.
  - Only blended draws that write no depth (overlays) are skipped: the beaches' own ground samples the same textures, opaque or blended with depth, and skipping it had removed the beaches. Each case is logged once ("modern water: a draw samples the game's shore textures ...").
  - A blended draw is skipped when any of its stages samples SH_Shore2 (256x256 DXT5, key `27e108b0de47f96f`), SH_waterRampNarrow (32x512 DXT5, `3337d876fb3a9eb0`) or SH_waterRampNarrow_drk (`ff192bc1f50dd810`).
  - Uploads of textures with those shapes are keyed, as for the propwash.
  - A kept draw with SH_Shore2 in a stage has that stage unbound (it reads as transparent black), and its generated pixel shader is logged once ("the beach strip's foam stage unbound"). In the tutorial the kept beach strip samples only the water ramp, and the game's foam is the skipped overlay.
  - Logged once: "modern water: the game's shore water skipped".
- **The sea's own surf** (`kDrawHlsl`) works from the water's depth straight down to what lies under it, so it does not change with the view's angle. It reaches 3.5 units deep (`fogp.w`).
  - Breaking-wave lines roll in toward the beach along the depth's contours, through a surf zone 4.5 times the shallows' depth (forming faint from about 16 units deep, full by 1.75), six lines across it, about one arriving every 8 s.
  - Only near a shore (`LandNear`): the game's depth before the sea is looked up around the water, 8 directions at 3 distances out to 12.5 units for each unit of depth (at least 25), for ground over the sea's level. None seen: no surf lines and no edge foam, so a sandbar or reef out in open water stays clear. Land at the nearest distance gives full surf, at the farthest 40%; points off the screen are not counted.
  - Each is long (torn only by noise about 20 units across). The foam is see-through and full of holes at two scales: a thin, denser crest (at most 60%) and a thinning wash behind it (35%).
  - The swash's own foam is as soft: its front at most 70%, holed by lace.
  - The waterline moves (`Swash`): each wave runs up past the sea's level and slides back below it. In the sea's shader the water's depth is measured from the sea's level, not the wave over it, plus that offset (`de`), so the waves do not cut the sand along their own jagged lines. Above the waterline (drawn back, or a crest over the sand) the sea discards, writing no depth. Where the water meets the sand along the view it fades over 0.6 units instead of a hard cut.
  - Broken foam rides the moving front, bright as a wave comes in and thin as it slides back, with a trail of lace behind. There is no fixed ring along the sea's own waterline.
  - A lace of old foam lies between.
- **The swash** (`vsswash` / `psswash`, a full-screen pass after the sea) runs each wave's thin sheet of water up the sand above the sea and back.
  - It works from the game's depth before the sea: only ground within about 2 units of the sea's level that lies flat enough to be a beach (not hulls, posts or trunks). It writes the ground's own depth (`SV_Depth`) and is tested against the depth buffer, so it is not drawn where the sea drew nearer. Below the sea's level it covers sand a wave's trough bares, more opaque the lower the sand.
  - `Swash(xz, t)`: each stretch of beach has its own period (6.5–9.5 s), timing, run-up height (30–55% of the surf depth over the sea's level, new for each wave) and draw-back (10–18% under it). The water runs up quickly, over 30% of the cycle, then slides back slowly. Its front is scalloped by noise.
  - Layers: wet sand darkening up to the wave's highest reach; the sheet, clear with a little of the shallows' colour; a foam front while it runs up; lace behind it that thins as it slides back.
  - It takes the game's fog and fades out between 2500 and 5000 units.
  - The shallows are lighter and greener, and see-through: 40% at 0.3 deep, opaque by 2.8, clear at the very edge.
  - The amount follows `water_foam`.

### Sky look: ozone, cloud lighting, cirrus

- **Ozone:** an absorbing layer (peak 25 km, 15 km either side; coefficients 0.650, 1.881 and 0.085 per million
  metres) in the atmosphere's view and light paths. It deepens the blue overhead and gives violet tones at dusk.
- **Sunlight on clouds:** the sun's colour at the cloud layer is filtered by the air between them (`SunTransmittance`,
  12 steps), so a low sun lights clouds gold and pink.
- **Cloud ambient:** the sky's own zenith colour from above, darkening toward a dim sea bounce at the cloud base, plus a
  little of the game's ambient for its mood.
- **Multiple scattering:** three octaves (Wrenninge 2013; Hillaire 2016), each half as strong as the last, reaching
  0.35x as deep and half as forward. This replaces the single Beer-plus-powder term, and lights the cores while
  keeping the silver lining.
- **Cirrus:** a thin sheet at `max(9000, cloud_top + 3000)` units. The base noise is streaked 3.5:1 along the wind and
  broken up by the detail noise. It is lit mostly in front of the sun and fades toward the horizon. Its amount is
  `cirrus_coverage` (50%).
- **Horizon:** it takes only 45% of the game's fog colour now (`HorizonFog`, shared with the modern fog), so the
  horizon keeps the atmosphere's own colour.

**Measured:** modern sky 0.79 ms, up from about 0.6.

### Native HDR output (HDR10)

`hdr = "auto"` (default) follows Windows **Use HDR** on the game's display; `"off"` requests SDR. The launcher itself
is SDR. The in-game HDR tab reports the actual output mode and effective paper white / peak, rather than only the
requested configuration. `hdr_paper_white` is 80–500 nits (default 300), `hdr_peak` is a ceiling (0 = display-reported
peak, with 1000 nits fallback), and `hdr_highlights` is 0–100% (default 60). Effective paper white cannot exceed peak.

**Detection:** the backend checks immediately when the setting or monitor changes and periodically (120 presents)
for Windows HDR changes. It uses the monitor's DXGI output descriptor independently of the SDR swap chain. The
HDR pass and intermediates are prepared before switching formats; HDR color-space support is checked on the new
R10G10B10A2 swap chain, with checked SDR fallback. Resize reapplies the actual color space. Failed HDR activation is
retried after 600 presents or a mode/monitor change, with an explicit status and HRESULT logs where available.

**Drawing:** the usual 8-bit game frame is converted from sRGB to linear Rec. 709, scaled to paper white, and its
upper range expanded with a smooth cubic knee. Zero Highlights leaves game white at paper white; 100% makes the
brightest game pixel reach the selected peak. This is inverse SDR tone mapping to HDR10, not a fully scene-linear
HDR renderer. ImGui overlays and subtitles are drawn separately into a transparent BGRA target, decoded and
composited at paper white (without highlight expansion). The original game's baked-in HUD is part of the game
frame. The final pass converts to Rec. 2020 and ST.2084 PQ. Screenshots in HDR save the SDR picture as a PNG and the
final pass once more, without the overlays, into 16 bits a channel as a cICP-marked HDR PNG (`screenshot_hdr`).

Calibration is snapshotted before the frame, shared with the HUD-less frame-generation output, and HDR metadata
is refreshed on calibration/format changes (cleared on SDR). Shader luminance is authoritative; Windows or the
monitor may ignore metadata. Frame generation is skipped for a calibration/format transition frame to avoid
interpolating across differing output transforms. The Windows GPU path still needs runtime validation.

See `docs/HDR_VALIDATION.md` for a manual test matrix.

### Ray traced reflections on the water

`rt_reflections` (on by default) works with or without RT shadows: the RT scene is built for either one.

1. The water draw writes a second target (RGBA32F): normal x and z, its reflection weight (Fresnel, less foam, times
   alpha), and its depth.
2. After the RT scene is built (and its shadows drawn), the colour target is copied.
3. A full-screen pass runs on each pixel whose depth still equals the water's. It casts the reflected ray as an
   inline ray query into the same scene.
   - **Hit on screen and not hidden** (checked against the depth buffer): the hit takes the frame's own colour there,
     so islands, planes and zeppelins reflect with their real textures.
   - **Hit off screen or hidden:** the hit is shaded plainly, from the triangle's normal (read from the scene's
     position and index buffers), a sun term with a shadow ray, and the ambient.
   - **Miss:** the water keeps its environment map reflection.
4. The result is blended by the reflection weight.
5. The fog overlay runs afterwards, so reflections fade into the haze too.

**Measured:** 0.06 ms at 1440x1080, because most rays leave for the sky.

### Ray traced reflections in place of the game's environment maps (`gpu/env_reflect.{h,cpp}`)

The game fakes shine on planes, zeppelins and metal with cube maps. Its env shaders (`assets/shaders.zip`,
`ca/res/shaders/`) were disassembled from their D3D8 bytecode:
- `env.h`, shared by `model_env`, `model_emask_env`, `skin_env` and the other env vertex shaders, builds the world
  position from World (c14-c16) and reflects the eye ray from the camera (c18) about the world normal:
  `R = I - 2(I.N)N`. That vector goes to the cube's texture coordinates.
- The bump variants (`model_bump_env*`) do the same per pixel with `texm3x3vspec` through a tangent-to-world matrix,
  with the eye vector in the coordinates' w.

So the lookup direction is a world-space reflection ray, in the same space as the RT scene, which is built from the
same World rows. How strongly each material reflects is the game's own: an env mask in a texture's alpha (`lrp` by
`t1.w` in `model_emask_env`, by `t0.w` in `model_bump_env`), constants (c0, c1 and a fresnel term in
`model_bump_env_fresnel`), the vertex light (`mul r0, r0, v0`) and the fog.

With `rt_reflections` on and DXR 1.1 available:

1. **Choosing the draws.** `EnvStage` picks draws with a vertex program that read a cube (not the sky's programs),
   drawn with a depth test into the world's target, and not under the mirrored World of the planar water pass. The
   cube's stage goes into `PixelKey::env`.
   - Only a cube that is a reflection is taken: `texm3x3vspec` / `texm3x3spec` through a bump map, or a plain cube
     lookup from a vertex program that reads the eye position c18 (`env.h` reflects the eye ray). The title also
     lights models with cubes looked up by the normal (`diffuse.h`; `texm3x3tex` in `model_bump_env_diffuse`, the
     plain normal in `model_detail_env_diffuse`), multiplied in with a 2x modulating blend. Those are the place's
     diffuse light, not a reflection, and are kept; the log counts them as lighting cube draws kept. Taking them
     had turned the planes black.
   - Much of the shine is a pass of its own over the base (the `_add` and `_p2` shaders). These are additive or
     alpha blended, without depth writes, at the same depth, and are taken too. With alpha blending the weight is
     scaled by the pass's alpha (`kEnvAlphaBlend`).
   - Other blends are taken by how much of the draw's colour lands: one minus alpha (`kEnvInvAlphaBlend`), whole
     for `ONE` and the rest. A source factor of `ZERO` with a destination that does not read the source colour
     never shows, and is left alone.
   - Modulating passes multiply the target by the draw's colour: `ZERO`/`SRCCOLOR` and `DESTCOLOR`/`ZERO`
     (`kEnvModulate`), and `DESTCOLOR`/`SRCCOLOR`, twice it (`kEnvModulate2x`; the planes' metal). Black is not
     neutral there: drawn with a black cube the plane turned black. They are drawn with the cube at its neutral
     instead (white; mid grey for 2x), which keeps the target's colour, and the pass then multiplies the target by
     `1 + m x weight x (reflection - neutral)`.
   - `ZERO`/`INVSRCCOLOR`, other `DESTCOLOR` blends, min, max and reverse subtract keep the game's cube. The log
     lists them as `src/dst op`.
   - Every 600 frames the log reports `env reflections: N env map draws, M ray traced; left: ...` with the reason
     each remaining draw was left alone.
2. **Taking the shine out.** The pixel shader runs the game's combiners (or fixed-function stages) twice: once with
   the cube texel white, once black (`envpick`, `kEnvHlsl` in `shaders.cpp`). The black result is drawn, so the fake
   shine is gone. The difference is the game's per-pixel reflection weight, with every mask, constant, fresnel, light
   and fog term honoured exactly, since the combiners are linear in the texel.
3. **The info target.** A second target (`R32G32B32A32_UINT`, cleared once a frame) gets the reflection direction
   (octahedral, 2 x 16 bits), the weight (3 x 10 bits over 0 to 2), the game's cube texel (3 x 10 bits) and the
   pixel's depth.
4. **The trace.** After the world, `EnvApply` runs a full-screen pass, after the water's reflections. Each pixel
   where nothing nearer was drawn since casts the game's own reflection ray into the RT scene (opaque instance), starting a little
   off the surface.
   - **Hit on screen and not hidden:** the frame's own colour there.
   - **Hit off screen or hidden:** plain shading under the game's sun (c4, c5) with a shadow ray, plus its ambient (c6).
   - **Miss:** the sky: the modern sky's own map (`ModernSky::Env`, mapped to display colour with its exposure),
     mirrored and darkened for rays going down. Without the modern sky, a plain sky in the level's ambient and sun.
     The game's cube map is never shown.

   The colour is added at the game's weight.

The mirrored-World planar pass of the
original water is left alone: it cannot be told apart from mirrored model parts, and the modern water covers it.

### Stars

The sky's composite pass adds a procedural star field:
- **Layers:** two cube-mapped grids, a dense faint one and a sparse bright one, each about a pixel across, with colour
  temperature and twinkle.
- **When:** they fade in as the sun drops below about 8 degrees (sun y 0.14 to -0.1).
- **Light:** they are added as radiance before exposure, dimmed by the atmosphere's transmittance and by the clouds,
  so a lit sky hides them naturally.
- **First level:** its sun is 30 degrees up (warm coloured, but daytime), so no stars show there.

### Modern fog (with the modern sky)

`modern_fog` (on by default) and `fog_distance` (0 means 15000 units). Once the modern sky has drawn in a frame, that
frame's draws leave out the game's fog. The sky's post-world overlay then fogs every world pixel by its depth:
- **Density:** exponential height fog with a 1500-unit scale. At sea level it keeps 4% of a level ray at
  `fog_distance`; a thin floor of density stays at all heights.
- **Colour:** in each direction, the atmosphere's colour as the sky shows it at the horizon, so the far world fades
  into the sky behind it.
- **Order:** clouds in front of the world are blended over the fog.
- **Water:** the modern water skips the game's fog and is fogged by the same pass.

The game fogs in its vertex programs (fog table mode 0). Its render state holds only 0 to 1 for fog start and end,
and those values are ignored. That range is what made the first modern water a flat, fully fogged mauve plane
(fog colour 0.49 0.41 0.41).

**Measured** (1440x1080): modern water 0.19-0.31 ms. The overlay with fog, clouds and god rays takes 0.18-0.37 ms.

## Phase 4: materials, lights, upscaling

PBR materials keyed by the texture packs' 16-hex-digit keys. The game's D3D lights, the sun and emissive surfaces
as RT lights. DLSS, FSR 3 or XeSS with frame generation, once motion vectors exist.

## Temporal upscaling (DLSS, FSR, XeSS)

`gpu/upscaler.{h,cpp}`. The world is drawn at the output size divided by the quality ratio (quality 1.5, balanced 1.7,
performance 2.0, ultra performance 3.0, native 1.0). A Halton (2, 3) sub-pixel jitter of 8 × ratio² phases is added
in the vertex shaders' epilogue (`DrawConstants::jitter`), but only for 3D draws to the world target. After the
post-world passes (RT shadows, effect lights, water reflections, sky overlay), the renderer:

1. copies the depth to R32_FLOAT;
2. draws the camera's motion vectors from depth and last frame's View × Projection (`kUpscaleHlsl`, render pixels,
   last frame's place minus this frame's);
3. hands colour, depth and motion to the vendor library;
4. swaps the output, at the output size, in for the world target until the present, so the HUD is drawn sharp on top
   of the upscaled frame.

| setting | values |
|---|---|
| `upscaler` | `auto` (NVIDIA → DLSS, AMD → FSR, Intel → XeSS, else FSR), `dlss`, `fsr`, `xess`, `off` |
| `upscaler_quality` | `native` (the default: anti-aliasing at full resolution, DLAA / FSR Native AA / XeSS Native AA; the launcher's Anti-aliasing row), `quality`, `balanced`, `performance`, `ultra_performance` |
| `upscaler_sharpness` | 0–100 (FSR's RCAS) |

Each library is loaded from the exe's folder at run time:

- **DLSS**: Streamline 2.14 with manual hooking. `slInit` runs before the device is made, and only an NVIDIA-signed
  `sl.interposer.dll` is loaded. The swap chain is made through Streamline's proxy factory, so it sees every present.
- **FSR**: FidelityFX SDK 2.4 through `amd_fidelityfx_loader_dx12.dll`. FSR 4 on RDNA 4, FSR 3.1 elsewhere.
- **XeSS**: XeSS SDK 3 through `libxess.dll`. XMX on Arc, DP4a elsewhere.

If the chosen library can't run, the others are tried in turn. If none can, `render_percent` applies as before.
`XBE_JITTER_SIGN=sx,sy` flips the jitter handed to the library, for checking a sign convention.

On an RTX 4070 SUPER, 960×720 to 1440×1080 costs 0.50 ms with DLSS and 0.28 ms with FSR 3.1.6.

DLSS-G, FSR FG and XeSS-FG use the selected provider and its reported limits. See [Frame generation](../README.md#frame-generation).

## Level weather

`gpu/weather.{h,cpp}`. Every level paints its sky in a panorama texture: dusk over the sea, night over Chicago
(`CH_sky_Dk_02`), the volcano's red sky (`MP_Redsky`), twilight (`CH_Sky_Twilight`). The sky draw's texture is decoded
once per level and averaged into eight bands. From those, with `weather = "auto"`:

- **Colour:** the modern sky takes on the panorama's overhead and horizon colours, 40% at least and more as the sky
  strays from a clear day (dark, red or overcast).
- **Darkness:** a dark panorama dims the sun's light on the sky and clouds and brings out the stars.
- **Clouds:** cloud cover is `cloud_coverage` scaled by how streaked the panorama is (its brightness spread), plus more
  for overcast.
- **Wind:** the sea's wind is `water_wind` raised for overcast and cloudy skies. It changes in 0.5 m/s steps, because
  each change rebuilds the spectrum.

Changes are eased over a few seconds. Each new level's values are logged (`weather: level sky …`).
`weather = "fixed"` keeps the settings as they are.

## Effect lights

The game's additive world draws are gathered as point lights each frame. These are its fire, explosions, tracers,
muzzle flashes and navigation lights, found by blend: destination ONE, no depth write. For each draw:

- **Place and size:** sampled vertices taken through World.
- **Colour:** the texture's mean colour, worked out at upload for textures up to 256², times the vertices' colour.
- **Merging:** lights close together become one.

After the world, one full-screen pass (`kFxLightHlsl`) lights every pixel from the strongest 48 lights. It rebuilds
each pixel's position and normal from depth and adds a windowed inverse-square diffuse term and a highlight, so the
sea and metal glint. The pass runs before the water's ray-traced reflections, so the reflections show the lit world.
It costs about 0.02 ms. Settings: `effect_lights` (on), `effect_light_strength` (100%).

**Natural light on rocks, sand and the hangar (1.25.0).** Three fixes to `kFxLightHlsl`:
- **Normals:** each axis takes the neighbour whose depth continues the surface (`SideStep`), not `ddx`/`ddy`. The
  2x2 quad derivatives mixed foreground and background at silhouettes, so rock, hangar and hull edges lit up as
  bright rims, and curved ground looked faceted.
- **Reflectance:** the frame holds sun and sky light, not the surface's colour. The pass keeps its hue and compresses
  its brightness to 5% to 50% reflectance (`0.62 L / (L + 0.15)`). Before, a flash blew out sunlit sand and a lamp
  hardly lit a shaded wall.
- **Falloff:** `1 / (1 + 69 x²)` (a source of 12% of the reach), windowed at the reach. The old `1 / (1 + 42 x²)`
  spread a near-flat disc of light.

Alpha blended effects (destination INVSRCALPHA, no depth write) are gathered too when they look like fire: the
texture's mean colour times the vertices' bright and warm (red over 0.4, red over 1.6 x blue, green over 1.1 x blue).
That takes in fire drawn with ordinary blending, such as the boost's afterburner flame and burning wrecks, and leaves
out smoke, dust, clouds and spray. The log line counts them ("N alpha blended fire").

**Smooth and occluded (2026-12-13).** Each frame's gathered lights used to be drawn as they were, so a flickering,
merging or briefly hidden effect stepped its light from frame to frame. They now feed lights that last (`FxSmooth`):
each of this frame's (the strongest 96) eases the nearest shown light within 0.6 of their reach toward it (about
70 ms), a new one fades in over 60 ms, and one no longer met fades out over 250 ms; the pass keeps running for the
fading ones when no effect is drawn. The light no longer reaches through what is in its way:
- No light on a surface facing away from it (the old wrap of 0.2 lit the far side of rocks and hills).
- With the ray traced scene of the frame built (for the shadows, reflections or GI) and DXC, the pass compiles at
  SM 6.5 with the scene's TLAS in t3 (`PassN`'s new `tlas`) and casts a ray from each surface to each light in
  reach (opaque instance, first hit ends it). The last fifth or 2 units before the light are not tested, since its
  centre is often inside what burns. The log line says "occluded by the ray traced scene".

**Light glows (2026-12-13).** The game's coronas (lamps, runway and navigation lights, strobes; 0x18B9F0) draw
with an occlusion query, not as a world effect the gather sees. Two hooks (`src/common/glow_lights.cpp`) take each one
just before its visible draw (0x18BBEF): its place, colour (+0x44) and strength (+0x1C), which the game has already
faded by distance and by the share of its pixels the query saw, so a lamp behind a building gives no light. Its
unscaled size sets the reach (4 times, 10 to 600 units). They join the frame's lights in `FxGlows`, and the glow's
own draw is not gathered again. The log line counts them ("N light glows").

## Terrain mist (`gpu/terrain_mist.{h,cpp}`, `terrain_mist`, `terrain_mist_strength`)

Mist and low cloud around mountains, rock stacks and ridges, and fog in the valleys, found from each level's own
shape. It needs the modern sky and the ray traced scene.
- **The height field.** Every 3 s, the RT scene's static draws within about 4.4 km of the camera
  (`RtShadows::StaticTriangles`) go to a thread that draws them from above into a 256 x 256 grid of 24-unit cells
  (each keeping its highest point, triangles rasterised by barycentrics), sea level where nothing is. It is smoothed
  twice by a 5x5 binomial blur, so a roof or a lamp post does not count as a peak. Each cell also gets how much it
  stands out: its height over the mean of the 17 x 17 cells around it (over 40 units) or its height in the level's
  terms (squared). Checked offline: a 300-unit cone stands out 1.0 at its top and 0.71 halfway down; a 20-unit box
  building 0.06.
- **The mist.** The sky's overlay marches it (24 steps, jittered) in front of everything, from the eye to the
  world's depth (6 km on the sky) through the slab from the sea to the highest ground plus four thicknesses. Density:
  - on high ground, falling off with the height above the ground (thickness 25 units, more with grey weather and
    night, more over what stands out);
  - in valleys, over land only, low over low ground;
  - both shaped by the clouds' base noise drifting with a third of the wind, the field's edges faded out.
  It is lit like the clouds (the sun through the air with a forward phase, half lost in the bank, and the sky's
  ambient) with an extinction of 0.025 a unit at full density.
- **By the weather** (`gpu/weather.h`, so it varies by level, time of day and the clouds): on the high ground
  `0.10 + 0.45 overcast + 0.30 cover + 0.20 night`; in the valleys `0.30 night + 0.25 overcast`; both times the
  strength (100%, 0 to 300%).
- The log says `terrain mist: a 256x256 field of 6144 units over N triangles, the highest ground H` for the first few
  fields. The launcher's **Mountain mist** rows (Advanced graphics, Sky and fog) switch it and set its strength, also
  in game (Insert).

## Soft particles

Every blended world draw that writes no depth (smoke, fire, explosions, spray, glows) fades where it meets the scene
behind it instead of cutting a hard line into the ground, the sea or a hull (`soft_particles`, on).

- Which: depth test on, blending on, depth write off, not 2D; source SRCALPHA over INVSRCALPHA or ONE fades the
  alpha (`kSoftAlpha`), ONE + ONE the colour (`kSoftColour`), ONE over INVSRCALPHA both (premultiplied).
- Depth: the first such draw of a frame copies the depth target (D32_FLOAT_S8X24) into a texture of the same typeless
  format (CopyResource), read at t4 through an R32_FLOAT_X8X24 view; a fifth root parameter holds it. A world draw
  that writes depth (or a clear) since then makes the next soft draw copy again, at most 4 times a frame; after that
  the last copy serves.
- Distance: the renderer stores depth reversed. For a z buffer d = 1 - z/w, close to near/w, so the scene's distance
  at the pixel is w x d / d_scene, with w and d the particle's own (SV_Position.w and .z); for a w buffer
  d = zparams.x (zparams.y / w - 1), so w = x y / (d + x). The fade runs over 2% of the distance (2 to 40 units). The
  sky (d 0) does not fade anything.

## Explosion debris and casings

**Graphics > Advanced graphics > Effects > Debris lifetime** sets
`debris_lifetime` from 1x to 10x (default 4x). New debris uses the current setting.
The game hooks in `src/common/debris_lifetime.cpp` extend the countdown of each
physical fragment and both lifetime fields of ejected `shell_70mm.tga` particles.
The emitter and projectile clocks keep their original timing. Collision cleanup
and particle limits still apply.

The renderer adds sparks, embers and smoke through `gpu/debris.cpp` when
`explosion_debris` and effect lights are on. The times below are for 1x.
Smoke expands more slowly at longer lifetimes to limit screen coverage.

- **Sources:** `FxSmooth` already tracks the effect lights from frame to frame. A large additive flash (`brief`) that
  has just appeared is an explosion: one burst, its size the light's reach / 5, its id kept. If that flash is still
  there after 2.5 s it was a lamp, not an explosion, and its particles are removed (`Linger`). An alpha blended fire
  light (`fire`) that burns on emits smoke puffs (about 3 a second) and embers (about 1 a second), within 4000 units.
- **Burst:** about 42 sparks (fast, falling, drag, 0.45 to 1.35 s), 20 embers (slower, rising a little, fluttering,
  2 to 4.8 s) and 14 smoke puffs (in a ring around the centre, rising and growing, 7 to 13 s), times
  `debris_amount`. Their speeds and sizes follow the explosion's size.
- **Time:** the game's clock (`g_game_clock`), so they stop while it is paused; a clock that goes back (a new level)
  clears them. The smoke and embers drift with the level's wind.
- **Drawing:** `DebrisApply` in `PostWorld`, after the sky's overlay (fog), one instanced draw of camera-facing quads
  (6 vertices each) into the world's target, at most `Debris::kMax` (480) particles. They are sorted back to front and
  read from the constant buffer (16 header float4s, then 4 per particle). Sparks are drawn as streaks along their
  motion. The blend is premultiplied: sparks and embers add light (alpha 0), smoke covers.
- **Look:** smoke is lit in linear light by the sun (a sphere's normal across the puff), the sky's light, and the sun
  through its thin edge, and glows from the fire inside while it is young. Every particle fades softly against the
  depth (a wider fade for smoke), near the camera, and toward the fog's distance.

### Debris physics (`gpu/debris_world.{h,cpp}`, `debris_physics`, on)

Fragments, ejected casings and the renderer's sparks collide with the world, each other, the sea and the air.
- **World snapshot:** at the end of each frame the render thread publishes a `shards::Scene`. It holds the RT scene's
  cached meshes (or the coast geometry without RT) within `effects_distance`, the aircraft with their velocities, the
  wake air volume, the wind and whether the level has sea. Only immutable mesh streams are shared. The solver never
  reads live game memory or GPU buffers. Meshes are only gathered while debris moved in the last 240 frames
  (`Busy`), so a quiet frame pins nothing. A new burst sees the world from its second step.
- **Hooks:** `src/common/debris_lifetime.cpp` sweeps each fragment's final translation (0x17B77A) and each casing's
  move (0x183976). After a bounce the fragment's native damping restarts in the new direction.
- **Collision:** a swept ray against each mesh's triangles, with 96-triangle block bounds built on first contact.
  Moving meshes (aircraft, boats, vehicles) are swept in their own frame and lend their velocity on contact. The
  piece is placed at the contact on the mesh's current pose.
  Restitution 0.49 for casings and 0.31 for fragments, none for slow contacts, with tangential friction. A spatial
  hash pushes apart pieces that touch.
- **Air:** casings take the aircraft's forward speed when ejected (`Eject`), then drag toward the local air, which
  is wind plus the aircraft wakes. They trail behind a moving plane.
- **Sea:** crossing height 0 queues a splash (`TakeImpacts`, drawn as droplets with `water_spray`), keeps 13% of the
  speed and sinks slowly (casings 0.8, fragments 1.65 units a second). Sparks go out.

### PhysX and Blast debris (`gpu/debris_physx.{h,cpp}`, `physx_debris`, `blast_wreckage`, on; Red Skies particles)

How the debris is divided, with the Red Skies particle system (`particle_system = "redskies"`):
- **Large: NVIDIA PhysX 5 rigid bodies.** The game's thrown wreck pieces and the wreckage panels.
- **Breaking: NVIDIA Blast.** The panels are cut into cells and break apart along their bonds.
- **Small: GPU mesh particles.** The tumbling 3D fragments (`F_SHARD`) stay with the MiniEngine-design system.
- **Micro: GPU sprites.** Sparks, chips, dust, embers and ash, also MiniEngine-design.
- **Volumetrics: Flow.** Fire and smoke grids stay with NVIDIA Flow or Red Skies' own solver.
- **Water: the FFT ocean.** Spray and foam come from the ocean and the GPU particles.
- **Casings:** stay with the swept collision above.

With the Enhanced or Vanilla particle system nothing here runs: debris keeps the swept collision.

- **Build:** `cmake/PhysXBlast.cmake` compiles the CPU parts as static libraries with the game's clang and `/MD`
  runtime: `rs_physx` (foundation, geometry and cooking, low level, scene, queries, extensions) and `rs_blast` (low
  level and damage shaders). PhysX's own presets and Blast's packman are not used.
  - Excluded: PVD, serialization, GPU and CUDA. Nothing needs CUDA or Vulkan.
  - The sources are the `physx` and `blast` folders of the PhysX repository; build.bat fetches them sparse beside
    `flow`. Without them the game builds as before (`Built()` is false).
- **Threads:** PhysX steps on the render thread right after the world snapshot is published (`shards::Publish`).
  - The step uses the game's clock (none while paused, at most 0.1 s), split into steps of at most 1/60 s.
  - It uses PhysX's CPU dispatcher with 2 worker threads.
  - The game thread's hooks read the poses the last step left. They take a mutex, never the scene.
- **Fragments** (hooks in `src/common/debris_lifetime.cpp`):
  - The spawn hook (0x17BA52) resets an address that is used again.
  - The move hook (0x17B77A) records the throw, the spin (+0x44, scaled by the game's constant at 0x28EC70) and the
    pivot (+0x78).
  - The pose hook (0x17B7A3) records the final transform at esp+0x84.
  - Not made a body: a transform whose place is not the fragment's own (a parent's transform after it), and a mirrored
    or degenerate one. These are left to the game.
  - **Shape:** the next step makes a body whose hull is a 32-vertex convex hull of the smallest moving snapshot mesh
    that holds the pivot. Without one it is a small box. Density 450, mass about the pivot.
  - **Driving:** PhysX then places the fragment (`FragmentStep`, moved on by the game's step) and turns it
    (`FragmentPose`, its axes keeping the game's scale). The game keeps its life, its drawing and its cleanup.
  - At most 96 bodies. One unseen for 30 steps is released.
- **Wreckage:** an explosion of size 12 or more not over the sea calls `Explosion`, which throws 1 to 4 panels.
  - **Templates:** 5, made at start. Each is a bent plate of 7 to 12 Voronoi cells (half-plane clipping), the cells
    extruded into prisms.
  - **Blast asset:** a root chunk; the cells are support chunks, bonded along their shared edges (area, centroid and
    normal).
  - **Bodies:** each actor is one PhysX body of its cells' hulls, density 1100.
  - **Fire:** 60% start burning; heat cools over about 14 s.
  - **Life:** 25 to 40 s times `debris_lifetime`. Released past it when 120 units from the camera, past twice it
    anywhere, past 2500 units, or 8 units under the sea. At most 160 bodies.
- **Breaking:** hard contacts (change of speed over 5) and explosions within twice their size queue damage.
  - Blast's radial falloff shaders (`NvBlastExtFalloffGraphShader`) work at the hit in the panel's frame:
    `NvBlastActorGenerateFracture`, `ApplyFracture`, then `Split`. One break per actor per step.
  - Each new actor becomes a body with the old one's pose and motion, plus a kick away from the hit.
  - Explosions also push every body within reach.
- **World:** the snapshot's static meshes near the bodies are cooked into double-sided PhysX triangle meshes.
  - A mesh over 20000 triangles is cooked in 64-unit cells. At most 4 cooks or 5 ms per step.
  - Kept by (owner, cell) with the owner pinned. Dropped after 600 steps unused.
  - While bodies are alive the snapshot gathers meshes every frame (`Active()`).
- **Moving world:** each step, up to 6 moving snapshot meshes near the bodies (aircraft, boats, vehicles) become
  kinematic convex hulls about their middle.
  - Each is moved there from where it was a step ago. Its velocity is the snapshot's (its aircraft's), else from the
    last step's hull of its size nearest. So a plane or boat going through the wreckage throws it aside.
  - Skipped: a mesh holding one of our own fragment bodies (its own picture) and a moving piece under 2 units.
  - The wreckage's own triangles are never in the snapshot (`RtShadows::AddTriangles` marks them).
- **New level:** the game's clock going back clears every body, as does turning both options off or leaving the Red
  Skies particle system.
- **Sea and air:** buoyancy at height 0 by the share of the body under it (0.75 of its weight for panels, 0.6 for
  fragments), so they float a while and sink. Water drag and angular damping. Air drag against the level's wind.
- **Events to the particles** (`TakeEvents`, read in `ModernParticlesApply`):
  - Hard contacts become impact emitters: stone chips and dust on the world, metal sparks on hard hits and body
    on body.
  - Entries into the sea become water impacts (spray, and foam over the ocean).
  - Burning panels give off smoke and, while hot, flames (`Family::Smoke`, `Family::Fire`).
- **Drawing:** pipeline kinds 19 and 20 (`vspanel`, `pspanel` in `kDraw`), after the fragments' meshes.
  - Triangles come from the CPU each frame: 3 float4 a vertex (place and heat; normal and seed; velocity, the body's
    plus its turn), in the upload ring, read through t11.
  - Kind 19 writes the frame's depth; kind 20 tests against it in the shader.
  - **Look:** scorched sheet metal lit as `psmesh`, sooted in patches, torn edges glowing as a blackbody while hot.
  - **Motion:** drawn again into the upscaler's and frame generator's motion (`EffectsMotion`, kind 21, `pspanelmv`)
    with each vertex's own velocity.
  - **Shadows:** the triangles are a moving caster in the RT (or raster) shadow scene each frame
    (`RtShadows::AddTriangles`, replaced by the next frame's).
- **Stats:** with `particle_diagnostics`, every 600 frames: fragments, panels, bodies, cooked static meshes, splits,
  CPU ms.

## GPU particles: how they move and look (Red Skies particles, `gpu_particles.h cssim`, `psgpu`)

- **The wind by height** (`WindAt`): the 1/7 power law of the atmosphere's boundary layer, measured up from
  `tier.w` (the sea's level; the particle viewer's stage). The whole of the effects' wind (1.5 times the level's,
  as every effect has it) from 100 units up, 0.72 of it at 10 and 0.6 at the ground, where NVIDIA Flow's boxes take
  the same 0.6. The grass clippings' lift keeps the flat wind it was tuned on.
- **Drag through the air, not the ground:** sparks, embers and water drops relax toward the local air (wind, shared
  air) at their speed-dependent rates, and a spark's or ember's carried source motion (`carry`) is braked with them,
  so sparks off a plane at 70 units/s trail about 25 units behind it within a second. Their streaks, ribbons and
  motion vectors use the whole motion (`vel + carry`). Fragments keep their ground-relative drag (it is stronger
  than a solid chunk's: relative to the wind it would blow them sideways).
- **Hot smoke is a thermal:** buoyancy 2.2 x sqrt(size, 1 to 25) fading at 0.25 a second, so a fire's or blast's
  smoke rises about 5 to 20 units in 6 s by its size (it rose 1.6 whatever its size); cool smoke keeps 1.1, fading at
  0.5 a second.
- **Blasts counted once:** smoke, dust, mist, flames, embers, leaves, ash and grit inside the shared air's grid take
  the blast's air from the field alone; outside it, and for sparks, drops and fragments, the direct push stays.
- **Puffs still shrink as they go** (`PuffScale`): kept on purpose. Left spreading, the game's smoke flipbook's last,
  soft frames were drawn large and showed as flat grey discs over the fireballs.
- **Embers** are burning char and fuel: 1450 K (1700 hot) cooling to 800 K, orange to deep red, as bright at birth as
  before (their light against 1500 K). Their trail ribbons (psribbon) are drawn the same way, with the ember's
  flicker and fade, at about half a spark trail's width and soft edged. Sparks' trails keep their gold.

## GPU particles: culling, distance field, bindless batches, async compute (Red Skies particles)

- **Tiled occlusion culling** (`cstiles` in `gpu/gpu_particles.h`). Before the update, one 16 by 16 thread group a
  tile finds the farthest scene distance over each 16 by 16 pixel tile of this frame's depth (a groupshared
  `InterlockedMax`). `cssim` then skips listing a particle for drawing when its nearest point is beyond that distance
  for every tile it covers. `cshzb` keeps the farthest of those over 64 and 256 pixel tiles as well, so a particle of
  any size up to 640 pixels' radius is tested against a handful of tiles. Trailed particles are always listed. The tiles hold
  frames up to 8192 by 4352 (`kCullTiles`); above that the pass is off. `tier.y` says it ran.
- **Distance field collision** (`gpu/particle_sdf.{h,cpp}`). With collision by depth (no ray traced scene, or none
  wanted), a worker thread builds an unsigned distance field of the static world round the camera from the RT
  scene's (or the coast geometry's) static triangles. The field is 128 by 48 by 128 cells of 2.5 units, narrow band 3
  cells, Ericson's closest point per triangle. It is rebuilt when the camera moves over 80 units across or 24 up, or
  every 4 s, uploaded as an R16F 3D texture (`t6`) and read by `cssim`. A particle hits where its next position is
  inside the band and its current one is not, and bounces along the field's gradient. `tier.z` says the field is
  made; `sdfo` gives its corner and cell size.
- **Bindless batches (SM 6.6).** With DXC, Shader Model 6.6 and resource binding tier 3, the particle root signature
  is version 1.1 with `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`. The captured quads' pixel shaders read their texture from
  `ResourceDescriptorHeap[qbase.x + 2 * batch]` (the batch number in the vertex's `info` bits 16 up), so
  `DrawBatches` merges consecutive batches into one draw. Without 6.6, or if a bindless pipeline fails, it is one draw
  a batch, as before.
- **Async compute** (`async_particles`, off). The frame's simulation is recorded at the end of the frame into a
  compute command list. The compute queue waits on the frame's graphics fence, runs it, and signals its own fence. The
  next frame's graphics are split at the particle stage (`SplitSubmit`): the world already recorded runs beside the
  simulation, and the rest waits on the compute fence (`AsyncSettle`) before the pools swap and the particles draw.
  So they are drawn one frame after they were simulated. That frame writes its own depth and sea, so the simulation
  reads copies of them, made on the graphics queue. Buffers are handed over in compute-legal states, and a frame's
  uploads and descriptors are reused only after its compute work is done (`Frame::cfence`). World collision (the TLAS)
  and the tall grass's clippings (the grass field) are remade by the next frame before it waits, so with either the
  simulation runs in line.
- **GPU PhysX** is not used: PhysX's GPU simulation needs CUDA (NVIDIA only). The debris runs on the CPU (above).

## Shared air (`gpu/air_field.h`, `air_field`, on; Red Skies particles)

One velocity field that the effects move in, so aircraft, explosions and weather push smoke, dust, embers, spray and
NVIDIA Flow's smoke and fire the same way.

- **The field.** 96 x 32 x 96 cells of 6 units (576 x 192 x 576 units, 64 below the camera), R16G16B16A16F, two
  textures in turn. It follows the camera in whole cells, so what it holds stays put in the world. xyz is the air's
  motion apart from the level's wind (which every reader adds itself); w is how stirred it is.
- **`csairfield`** (Shader Model 6.6 with DXC, else 5.0; one source). Each frame, last frame's air is carried along
  by itself and the wind (semi-Lagrangian) and settles (0.6 a second). Then the sources are stirred in:
  - *Propeller wash:* the 8 nearest moving aircraft, from the wake tracker's velocities. Each is a slipstream
    behind it, 0.3 of its size across, widening by 0.15 of its length (12 radii) and fading along it. The air is
    pushed straight back at the core and turned about the axis toward the rim. The push is 6 + 0.12 of the speed
    units/s, at most 30, scaled by `airflow::SpeedFactor` and `effect_wake`.
  - *Blasts:* each explosion's blast (the grass's and particles' list) sends a front out at 70 units/s, as wide as
    the blast and at least two cells. It pushes the air before it, weaker with distance and age (2.5 s). The air it
    leaves is carried on and settles.
- **The planes' wakes stay analytic.** `gpu/airflow.h`'s capsules (wingtip vortices, turbulence, the cleared core)
  are sharper than 6-unit cells could hold, and every effect already reads them. `airflow::kWakeAtHlsl` is now their
  single `WakeAt`, shared by the GPU particles, the grass, the world's blended draws and the probes (it was three
  identical copies).
- **Readers.**
  - *GPU particles:* `cssim` adds `AirAt` (t12, the compute root's 18th parameter) to the wind each particle relaxes
    toward. The stirring also strengthens its curl turbulence. It works on the async compute path too: the field is
    made after the frame's settle, the other texture is written next frame, and both reads are compute-legal.
  - *NVIDIA Flow:* `csairprobe` reads the whole air (field plus wakes) at the Flow boxes' middles and copies it back.
    kFrames later it is added to each box's wind, so a plane passing a burning wreck bends its smoke.
  - *Grass and moss:* the bending (`VegetationInteractionCS`) adds last frame's field (`GrassAir`: t11, a linear
    clamp sampler; `airo` in the constants) to its own wind, blasts and wakes: 0.045 of the air's sideways motion
    (at most 30 units/s), flattened where it is stirred. The motion pass reads the same field, so the upscalers
    follow the sway.
  - *Volumetric clouds and terrain mist:* `SkyAir` (`modern_sky.cpp`) adds `FieldAir` (t10, the sky root's fifth
    parameter; `air_flo`, `air_fhi` in the cloud constants) to the planes' wake capsules: 0.8 of the air's motion as a
    displacement, and 0.35 of its stirring thins the cloud. The sky's Draw and its overlay read the same field, which
    is left readable by pixel shaders. With Async particle simulation on, the clouds go without it: a texture the
    compute queue reads cannot also be in the pixel shader state. The sky's shaders are precompiled: after changing
    them, run `sdk/runtime/gpu/raster/compile.py sky`.
  - The grass and the clouds both fade the field out over its last two cells, so the grid's edge never shows.
  - Both skip the field in calm air: 8 s after the last propeller wash or blast it has settled to under 1%, and
    from then until the next one they read no texture.

## Effects library: where each effect lives

The effects extend MiniEngine's GPU particle design, NVIDIA Flow and PhysX instead of using their defaults. The
shaders are HLSL embedded in the runtime and compiled at start (DXC for Shader Model 6.x, FXC 5.0 where DXC or the
GPU lacks it; pipelines cached, `gpu/pso_cache.h`). No custom effect needs Vulkan or CUDA. (Flow itself runs on a
Vulkan device beside the game; Red Skies' own solver stands in without it.) Each effect has one home. The shared
pieces are single copies: `airflow::kKernelHlsl` and `kWakeAtHlsl` for the wakes, `modern_particles::kHead` and
`kBody` for the particles' constants, hashing, noise and projection.

| Effect | Where | Built on |
|---|---|---|
| Spawn | `csemit`, `csgrass` (`gpu_particles.h kSim`) | MiniEngine `ParticleSpawnCS` |
| Simulate | `cssim` (gravity, drag toward the air, buoyancy, curl turbulence, wakes, blasts, shared air) | MiniEngine `ParticleUpdateCS` |
| Collision | `cssim`: depth buffer, ray traced world (TLAS), distance field (`particle_sdf`), FFT sea surface | |
| Compact | `cssim` packs survivors into the other pool; `csargs`, `csfinal` | MiniEngine pools |
| Cull | `cstiles`, `cshzb` (tiled occlusion, 16, 64 and 256 pixel tiles), sub-pixel and distance culling in `cssim` | |
| Sort | `cssortinit` to `cssortout` (bitonic) | MiniEngine `BitonicSort` |
| Sparks | `vsgpu`/`psgpu`: velocity-stretched, blackbody HDR; trails `vsribbon`/`psribbon` | |
| Dust, smoke | `vsgpu`/`psgpu`, `vsquad`/`psquad`: soft (linear depth), lit, flipbook, eroded | |
| Mesh debris | `vsmesh`/`psmesh` (GPU fragments, PBR by material), `vspanel`/`pspanel` (Blast wreckage) | PhysX, Blast |
| Shockwave | `post_fx.cpp pscomposite`: world shell, depth-tested | |
| Heat distortion | `vsheat`/`psheat` (fire, explosions), `pshaze` (engine exhaust) | |
| Wind field, wake, propeller wash | `air_field.h csairfield`, `airflow.h` capsules, `wind.h` | |
| Water impact | `cssim` sea crossing: foam, droplets, sinking; `aircraft_water_wake.h` | modern water |
| Condensation | `post_fx` contrails (`pscontrail`), wingtip vortices in the wake kernel | |
| Volumetric lighting | moment shadow maps, `particle_volume.h` (fluid boxes), RT shadows | Flow |
| Composite | `psoitresolve`, `psoittemporal`, `pscomposite` (moments OIT, HDR) | |
| Motion vectors | `psquadmv`, `psgpumv`, `psmeshmv`, `pspanelmv` | |
| Fluid smoke and fire | `flow_fluid.cpp` (combustion, decay, lobed blasts), `FlowExportCS.hlsl` | NVIDIA Flow 2 |
| Rigid debris | `debris_physx.cpp` (kinematic aircraft hulls, buoyancy, contacts to GPU events) | PhysX 5, Blast |

## Pipelines kept between runs (`gpu/pso_cache.h`)

Every level is a new process, so every pipeline was made again at each level's start. `PsoLibrary` (an
`ID3D12PipelineLibrary` saved as `shadercache/pipelines.bin`) already kept the game's own draws' pipelines.
`CreatePipelineCached` and `CreateComputeCached` put the renderer's own passes through it too: sky, water, shadows,
GI, reflections, camera effects, blits and debris. Each is keyed by its shaders' bytes and its description's states,
and `LoadGraphicsPipeline` checks the rest. The library is written on a worker a few seconds after the last new one.

The world texture pack goes onto the GPU at most 16 MB and 3 ms a frame (`LatchPackImage`). Until then the game's own copy is drawn. Known loading-screen art and large non-linear 2D pictures bypass that budget and decode on the first matched draw; see [Loading screens and vapour](LOADING_VAPOUR.md).

## Boost effect

The game's boost draws `shimmer.psh` over a boosting plane: a pretransformed quad, stage 0 a bump map, stage 1
`texbem` into a 256x256 copy of the screen, stage 2 the shape, alpha = shape x vertex alpha (texture modes 0x4C1).
At high resolutions the 256x256 copy smeared into blocks over the plane. With `modern_boost` (on) the quad is skipped
and `BoostApply` draws `kBoostHlsl` (gpu/spray.cpp) over the frame at the output's resolution instead:

- heat haze inside an ellipse over the quad's area, refracting the frame itself with two layers of rising noise,
  as strong as the quad's vertex alpha (the game's own fade in and out);
- for the player's plane (the quad's middle within 0.2 of the screen's horizontally, 0.3 to 0.85 down, over 2% of the
  screen), a radial speed blur from just above the screen's middle, 10 jittered taps, none in the middle and full
  toward the edges. Once a frame.

The game's droplets (`water_droplet.psh`, texture modes 0xC1, stages 0 and 1 only) stay with the lens water.

The sea spray is `kSprayHlsl` (gpu/spray.cpp), ray marched through each piece of a low, fast object's track.

- **Height:** it rises from a plane about two wingspans above the sea (25 to 70 units, by size), more the lower it flies.
- **Its parts:**
  - Two sheets are blown out to the sides. They rise, lean outward, arc over and fall back as they spread.
  - From a skim, a rooster tail climbs on the track.
  - A low mist is left behind.
- **Look:** droplet noise is streaked down by the fall and torn into wisps with age.
- **The game's own propwash** (`ripples.tga`, 128x128 DXT5, key `3a67c96143db8b90`) is not drawn while `water_spray` is on.
  - Each upload of a texture of that shape is keyed, and the draw is skipped when stage 0 or 1 holds it.
  - Both had been drawn at once.

The lens water itself is `kLensHlsl` (gpu/spray.cpp). Every drop lives on its own clock: no two move in step.

- **Resting beads:** three layers of sizes. Each layer's grid is turned and shifted its own way, so the layers never line up. Most beads are fine; now and then there is a big one.
- **Running drops (`Runners`):** columns along the flow, each column's cells offset at random.
  - Each drop has its own size (cubed hash, so mostly small), lifetime (3 to 12 s) and start.
  - It moves stick-slip: it clings, lets go at its own moment, lurches on and wanders sideways.
  - It is stretched along its motion while moving, with a fuller leading edge.
  - Bigger drops leave a broken trail of tiny beads that dries from its far end.
- **What drives them:** below about 0.9 of top speed, two layers run down under gravity. Above 0.1, a polar layer is dragged outward by the airflow, faster with speed.
- **Settings:**
  - `lens_water_density` (0 to 300%, default 100) scales how many beads and running drops a wet lens holds. At 0, only the splash of a sudden soaking is left.
  - `spray_strength` (0 to 400%, default 100) scales the sea spray under low, fast planes: how high and wide it rises, and how much it wets the lens. In the launcher these are "Lens droplet density" and "Sea spray strength".

## Ray traced ambient occlusion and global illumination

This is `runtime/gpu/rt_gi.{h,cpp}`. It needs DXR 1.1 and DXC. It traces into the scene the RT shadow pass builds each frame. That scene is now also built while AO or GI is on with the shadows off (`RtScene()`).

It runs as three full-screen passes, right after the shadow pass and before the effect lights, water reflections and upscaler:

1. **Trace, at half resolution.**
   - Each pixel's position comes from reversed depth. Its normal comes from the nearer of each pair of neighbours in depth.
   - One cosine-weighted hemisphere ray per pixel. The noise is interleaved gradient noise stepped each frame.
   - **AO** is the hit distance within `5 m × (1 + 0.004 × distance)`.
   - **GI** is the light leaving the hit point:
     - if the hit is on screen, the frame's own colour there;
     - otherwise a grey albedo under the sun (with its own shadow ray) and the ambient.
   - The ray reaches 80 m, scaled with distance, and fades out over its last 40%.
   - The sky and the game's flat sea are skipped.
2. **Temporal, at half resolution.** A depth-aware 3×3 prefilter of the new sample, then up to 16 frames of history.
   - The history is reprojected through last frame's View × Projection.
   - It is rejected where the distance from last frame's eye does not match (disocclusion).
   - The history is kept only across consecutive presents.
3. **Composite, at full resolution.** A depth-aware 4×4 upsample, then the pixel is relit:
   - The trace, temporal history and upsample share the same sample centres at each resolution.
   - Both DXR and Raster apply filtered visibility to diffuse colour and bounced light. Direct lighting retains a minimum contribution, and a zero ambient constant no longer cancels AO on lightmapped surfaces.
   - The bounce estimate uses the game's ambient and sun colours and is limited to half the scene colour at 100% strength.
   - The colour target is gamma-encoded, so the composite works in linear space (2.2).

Settings:

| Setting | Default | Range |
|---|---|---|
| `rt_ao` | on | on / off |
| `rt_gi` | on | on / off |
| `rt_ao_strength` | 100% | 0–300%; above 100% the occlusion curve gets stronger |
| `rt_gi_strength` | 100% | 0–300% |

The GPU time is logged every 600 presents (`gpu time: rt ambient occlusion and global illumination`). Built and shader-checked offline; not yet looked at in game.

## Alpha tested shadows (trees, foliage, fences)

Draws that are alpha tested and whose texture has cut-out texels used to be left out of the ray traced scene, so
trees cast no shadow. They now go into a second, non-opaque instance (`InstanceMask` 0x02) with their texture
coordinates and a `CutoutMask`: level 0's alpha reduced to at most 64 × 64, built when the texture is uploaded
(BGRA8, BC1, BC2, BC3). The shadow pass's ray query tests each candidate triangle against its mask at the hit's
texture coordinate and passes through the cut-out texels. Reflections and GI trace only the opaque instance (mask
0x01).

The texture coordinate is what the draw's vertex program writes to oT0 (`FindTexcoordSource`): one instruction
writing oT0.xy from an input register, as a mov, mul, add or mad with one constant register (the game's tiling and
scrolling), evaluated with that draw's constants. When oT0 comes another way (a temporary, a texture matrix), it falls
back to v9, then the lowest other 2 component register. Any vertex format the assembler makes is read
(`ReadVertexElement`), including the float4 layout of draws converted on the CPU.

Before 2026-12-12 only 2 component float/snorm/half registers were read, and only a guessed register: every alpha
tested draw in this game failed (the logs showed 0 alpha tested and 70 to 250 draws not read a frame), so trees,
fences and much of the alpha tested scenery cast no shadow. The shadow log line now splits the draws not read by
reason: no texture coordinate, texture coordinate or position format, empty mask.

## Camera effects (`gpu/post_fx.{h,cpp}`)

After the world's other passes and the upscale, before the lens water and the HUD (`PostFxApply`, in `PostWorld`).
They run at the output's size. The depth stays at the render size and is read scaled. The world's colour is 8-bit
display referred, so each pass works in linear light (^2.2) and converts back. The Advanced graphics page's
**Camera and light** section sets them.

- **Contrails** (`contrails`): `src/common/aircraft.cpp` reads the mission's units each frame, the way the subtitles'
  speaker lookup does: the world's object list, the units by their vtable, the model's node at `[[unit+0x118]+0x3C]`.
  - **What is read:** the place is the node's `+0x68`. The node's rows at `+0x38`… never followed the flight, so they
    are not the plane's turn.
  - **Finding the axes:** each unit's flight direction is checked against every 3x3 block of floats that is a rotation.
    The search covers the unit (`+0x0` to `+0x400`), its model and its node (to `+0x100`), as rows or columns, 12 or 16
    bytes apart. A check counts only after the flight has turned about 5°.
    - A block whose one axis lies along the flight in over 90% of at least 300 checks is the plane's turn.
    - That axis is forward. Of the other two, the one that stays level in level flight (200 votes) is the wings.
    - Log: `aircraft: the planes' turn found at …`, or `aircraft: looking for …` with the best block so far.
  - **The turn:** `Contrails` follows each unit for its velocity, and the acceleration across its path in g. Only
    frames where the game moved the unit count. The time of frames where it did not move is carried to the next step,
    so the game's own frame rate does not show up as false g.
  - **When it trails:** only inside sufficiently dense cloud, or (with wingtip vapour enabled) local visible mist or intersecting smoke. No low-altitude sea trigger. Emission stops on exit, previously emitted points fade within 0.75 s. Strength increases smoothly with flight speed and load.
  - **Where the clouds are:** the modern sky's volumetric clouds. Once the noise is made, its 128^3 base volume is
    copied back to the CPU. `ModernSky::DensityAt` then runs the coarse cloud density on the CPU (`CloudWeather` and
    `CloudDensity` without the detail; keep it the same as the HLSL) at each plane. A density over 0.12 counts as in
    cloud (full at 0.40). With the modern sky off, cloud and terrain mist triggers are disabled; intersecting smoke may still trigger wingtip vapour.
  - **The wings:** the found axes, used as read, with no lag. Until they are found, the wings lie across the lift (the
    pull across the path plus gravity's share), eased over about 1/16 s.
  - **The trail:** a point per tip every 1/20 s, living 0.75 s and widening to about 0.68 units in radius. `pscontrail` draws the strongest pairs within the effects budget as soft tubes with noise, depth clipping, and restrained opacity.
  - **Log:** `contrails: N units, M followed, K trailing, fastest …/s, hardest turn … g, … wings …; N in clouds`, every
    600 frames. Once at the start: `modern sky: cloud noise copied for the contrails`.
- **Motion blur** (`motion_blur`, `motion_blur_strength`): each pixel's place now and on last frame's camera, from the
  depth.
  - **Length:** 12 taps along the difference. At 100% it is as long as the motion over a 60 fps frame, at any frame
    rate, at most 5% of the screen.
  - **The followed plane:** what is within 25 units of the eye stays sharp, fully blurred from 70. A tap on something
    near is left out, so the followed plane does not smear over the background.
  - **Cuts:** the eye moving over 80 units in a frame, or turning over about 30°, is a cut and is not blurred.
- **Bloom** (`bloom`, `bloom_strength`): the frame at half size (`psbright`), then halved five times (`psdown`). The
  first step keeps what is over 0.75 linear luminance, with a soft knee. Then it goes back up with a tent filter
  (`psup`), each level added to the one above.
- **God rays** (`god_rays`, `god_rays_strength`):
  - **Source:** the half-size pass marks the bright sky around the sun in its alpha. Sky means a far depth, or farther
    than 2500 units.
  - **Rays:** `psrays` sums that mask over 48 steps toward the sun, at quarter size. Clouds, smoke and terrain in
    front of the bright sky leave gaps: the shafts.
- **Lens flare** (`lens_flare`): ghosts on the line from the sun through the middle, a halo, a glare and a streak.
  They are dimmed by how much of the sun is in view (`psrays`' alpha, from the mask around the sun's place).
- **Auto exposure** (`auto_exposure`): `psexpose` takes the log-average brightness of the half-size frame (the middle
  weighted). Its exposure goes half way toward a key of 0.22 (the square root), within 0.85 to 1.5, eased over about
  a second. A frame as bright as the game usually is stays as it is; dark canyons brighten, bright sky tones down.
  Above 1 a soft shoulder keeps highlights from clipping.
- `pscomposite`: the frame times the exposure, then the bloom, rays and flare screen-blended on top.
- **Frame generation:** its copy of the world without the HUD is taken again after these passes.

Pass order: contrails, exhaust haze, rain, depth of field, motion blur, then the bloom chain and `pscomposite` (which
also does the film look, grain and vignette).

### Surfaces, weather and look

Set on the Advanced graphics page's **Surfaces and weather** and **Look** sections.

- **Surface detail** (`surface_detail`, `surface_detail_strength`): relief shading from the textures themselves.
  - **Which draws:** opaque, depth-writing world draws whose stage 0 is a plain 2D texture on texcoord 0 (`PixelKey::relief`).
  - **How:** five `SampleGrad` taps of the texture's brightness give a slope, shaded against the sun's direction on
    screen (`DrawConstants::sunfx.xy`), within 0.65 to 1.35, faded out with the fog.
  - **The sun on screen** is worked out once per frame in `PostFxApply` from the view matrix and used on the next frame.
    The strength drops when the sun is straight ahead or behind.
- **Parallax occlusion mapping** (`pom`, `pom_depth`, `pom_steps`, `pom_invert`) traces the active stage 0 texture on eligible nearby opaque surfaces. The shader estimates height from luminance and offsets the UVs used for color and material lighting together. No separate height map is required.
- **Local materials** (`local_materials`, `material_replacements`) use the [local asset builder](ASSETS.md#materials-normals-and-parallax). `roughness_scale` and `metal_scale` adjust both generated and manual maps. `normal_only` bypasses material lighting.
- **Material maps (PBR)** (`material_maps`, `material_bumps`, `material_shine`): a local or manual `<name>_rs` image is
  a packed material map for the texture with the same key: R and G the normal's x and y (tangent space, green up as
  in OpenGL), B roughness, A metallic. A PNG without alpha (or a BC1 DDS) has no metal: its alpha reads 0.
  - **Loading** (`gpu/texturedumper.cpp`): `ListImages` files a `_rs` image under its key XOR `kMaterialSalt`, so it
    decodes on demand and uses the same upload budget as any pack image. `_ps`, `_hs` and
    `_src` images and `_maps` folders (other tools' outputs) are skipped. `MaterialKey` gives a texture's map key.
  - **Which draws:** the same as surface detail (opaque, depth-writing, stage 0 a plain 2D texture on texcoord 0), when
    stage 0's texture has a map (`PixelKey::material`, `kMaterialOn`); they get it in place of surface detail. The map
    is bound at t4, which only soft particles use otherwise (never the same draw).
  - **How** (`kMaterialHlsl`, in the draw's pixel shader): the pixel's place in the camera's axes comes from its `w`
    and the projection's scale (`DrawConstants::matcam`, worked out in `PostFxApply` with the sun on screen); its facing
    from that place's slopes; the map's tangents from the texture coordinates' slopes (a cotangent frame, with its sign
    kept, so mirrored mappings bump the right way). The game's own lighting is kept and scaled by how much more or less
    sun and sky the bumped normal takes than the flat one (0.5 to 1.7, no sun in the game's baked shadows). Added on
    top: the sun's GGX highlight sized by roughness and the sky's reflection (the fog colour, brighter upward), both
    tinted by the surface colour on metal. Fog fades it all.
  - **Effect lights:** while they light the frame, the material mapped draws also write `kMaterialOut`: a
    `R32G32B32A32_UINT` target (RTV `kMaterialRtv`, cleared at the frame's first such draw) with the bumped world
    normal (octahedral), roughness, metallic and depth. `FxApply` reads it at t4 and, where the depth still matches
    (nothing drawn over it later), lights the bumped normal, with a GGX highlight from each fire, flash and tracer.
  - **Making maps:** pbrtools' `--redskies` mode reads the pack's PNGs (or the dumps) and writes `<name>_rs.png`
    beside them in a folder of its own. Material detection is by CLIP alone, as the names are hashes.
- **Smoke lighting** (`smoke_lighting`): alpha-blended particles (`SRCALPHA`/`INVSRCALPHA`, `PixelKey::smoke`) get a
  lit side and a shadowed side from their alpha's screen gradient (`ddx_fine`) against the sun, tinted by the sun's
  colour, with a forward-scattering glow when the camera faces the sun. Bright, fiery pixels are left alone.
- **Exhaust heat haze** (`exhaust_haze`): the 16 nearest flying planes within 250 units (from the contrails' tracker,
  which runs for this even with contrails off) each get a tube of hot air from 2.5 to 14 units behind them. `pshaze`
  shimmers the scene through each tube, stronger with speed, cut by the depth.
- **Storm lightning** runs with Modern Sky when the game draws a lightning flash or a large storm bolt
  in SH_Boss, SH_Seacave, Final_Boss or mp_SS1. Small electrical effects and impact sprites keep their
  original rendering. The renderer records a strike at the frame boundary so the volumetric cloud march
  and the visible surfaces brighten together. The original audio timing stays intact.
  - A world-space bolt supplies the horizontal anchor. A screen-only flash uses a point ahead of the
    camera under the cloud base. The channel and branches stay fixed during the weaker return stroke.
  - Scene depth hides the arc and sparks behind opaque objects. Surface lighting uses normals reconstructed
    from visible depth, with distance falloff and a specular highlight. The flash does not trace shadows.
  - Look for `weather: lightning at` in the runtime log to check which strikes were captured.
- **Rain** (`rain`: `auto`, `on`, `off`): `auto` rains under overcast skies (the sky match's overcast from 0.5, full at
  0.8). The amount eases over a few seconds.
  - `psrain` uses three depth layers. Forward flight spreads streaks outward from the direction of travel.
    Sideways motion and camera roll change their direction, and nearby streaks move faster. Overlapping fields
    fade between cycles. Scene depth limits streak visibility, and the ground darkens when wet.
  - The lens water is kept at least at 12% of the rain's amount.
- **Depth of field** (`depth_of_field`): only for close-ups. `psfocus` reads the depth at the screen's middle into a
  1x1 target, eased over about a quarter second (two targets ping-pong, RTV slots 13 and 14). `psdof` blurs what lies
  away from that focus when it is nearer than 12 units, fully from 8.
  - **Never in flight:** low over the sea, the water under the plane is that near and passed for a close-up, which
    blurred everything beyond. So `psdof` is skipped while a plane flies (over 20 units/s) within 60 units of the
    camera, and for 1.5 s after. The planes come from the contrails' tracker, which runs for this even with contrails
    off.
- **Film look** (`film_look`: `off`, `technicolor`, `newsreel`, `noir`, `vivid`), **film grain** (`film_grain`,
  0-100) and **vignette** (`vignette`, 0-100): applied in `pscomposite`. Any of them turns the bloom chain on, even
  with bloom, flare, rays and exposure off.

## Draw distance

`draw_distance` (100 to 500%, default 500%) scales the camera's far value, `[[camera+0xE3C]+0x50]`, at 0x2D53C
before the camera builds its projection (`src/common/draw_distance.cpp`). The game's distance checks read the same
value. The game's fog (start, end and density), the modern fog's default distance and the modern water's fog scale by
the same factor, so the extra distance is not hidden in fog.

Some things keep their own distance besides the far value, and those scale by the same factor:
- Detail objects (trees, bushes, rocks): each detail type's `MaxDistance` (detail.db), at 0x9B1A3.
- Particle clouds: their `MinDistance`/`MaxDistance` fade, at 0x99767.
- Particle systems (smoke, fire, trails): their `MinDistance`/`MaxDistance` fade, at 0x184200.
- Light glows and strobes: the hard-coded 1000–1500 fade, at 0x18BA42 and 0x18BBB6.

The D3D12 sampler uses the same setting on mipmapped world cutouts and source-alpha blends. At 200% it retains one extra level of detail, and at 500% about 2.32 levels. This applies to the original textures and their replacements. The camera, menu and Insert settings share the same value. Screens, movies, shadow maps and known solid terrain layers keep their own filtering.

Averaging the alpha of thin girders or railings can leave a whole mip below the alpha-test threshold. When those texels become smaller than a pixel, alpha-tested surfaces use fractional coverage and blended cutouts keep their opacity. At 100% the original sampler and alpha test apply. This changes rendering of submitted geometry. It cannot restore a mesh omitted from a level or an authored lower-detail model.

## Launcher pages

The pre-game launcher (`src/common/launcher.cpp`) has a **Draw distance** row and two pages. **Advanced graphics** has
the upscaler and frame generation, ray tracing, the sky and fog, the water and effects, and HDR. **Subtitles** has the
subtitles and captions. The pages scroll when their rows do not fit, and each change is saved at once.

**In game, Insert** opens the same settings over the game (`launcher::DrawOverlay`, drawn with the game's own ImGui
inside `GameInfo::ui`). The Settings page holds the main panel's rows that make sense while playing, and Advanced
graphics and Subtitles open from it. Keyboard, mouse or controller work as in the launcher; Esc / B goes back; Insert
closes it. While it is up the game gets no input (the pads are let go but stay connected, and the cursor is shown and
free). After it closes, nothing reaches the game until the closing key or button is let go.

The renderer reads its settings every frame, so changes apply at once: the upscaler and its quality, render
resolution, sharpening, draw distance, filtering, HDR (within about two seconds), every ray tracing, sky, water, effect and
camera option, and the subtitles. The ray traced shadows, modern sky and modern water switch with their settings
(F4 / F6 / F11 switch the setting too). Audio output reopens the device in the new mode. Rows marked
**next start** are read only at startup: frame generation and the frame generator, display mode, resolution, the 4:3
aspect and the language.

## Live upscaler sizing and foliage sway (1.23.0)

See [UPSCALE_FOLIAGE_VALIDATION.md](UPSCALE_FOLIAGE_VALIDATION.md) for the SDK sizing path, foliage classifier, runtime diagnostics and test plan.


## Coastal contact and performance controls

See [effects performance and validation](EFFECTS_PERFORMANCE.md) for the coastal
geometry filter, wake contact requirements, and live renderer workload settings.

## Aircraft flyby water interaction (1.23.0)

See [Aircraft water wakes](AIRCRAFT_WATER_WAKES.md) for controls, implementation, limitations and testing.

### Local atmospheric wakes (1.23.0)

Aircraft/airship airflow now affects volumetric cloud density, terrain mist, local height haze and alpha-blended cloud/smoke cards using a shared compact capsule field. See [Atmospheric wakes](ATMOSPHERIC_WAKES.md) for settings, performance limits and validation.

## Vegetation (gpu/vegetation.h)

The grass, moss and other plants. `gpu::Vegetation` holds nothing of the renderer: a device, a command list and a few
callbacks, so `tools/vegetation_validation` runs the same code without the game, under the debug layer. Its shaders are
the files of `gpu/shaders/vegetation`, joined by `cmake/VegetationShaders.cmake` and compiled on a worker the first time
(Shader Model 6.5). Mesh shaders and wave operations are needed; without them the ground's shader paints blades.

A frame, in `GrassApply` after the world and before the ray traced shadows and the upscale:

| Pass | What it does |
| --- | --- |
| `VegetationClassifyPS`, `MossMaterial` | in the terrain's own pixel shader (`shaders.cpp`): what grows there by the class of its texture (`terrain::ClassOf`), written to an R32G32_UINT mask; moss and lichen as a surface: triplanar height, micro normals, blended by height, darker and glossier when wet |
| `VegetationHiZCS` | the depth, halved again and again |
| `VegetationFieldCS` | the mask into the field: 9 levels of 512 x 512 texels of 16 bytes round the camera (height, normal, colour, cover, class, wetness), one pixel in four a frame; the steep faces into a hash of 262,144 cells. The terrain's own triangles, kept as they are drawn, are drawn from above into each level as its window moves, so ground not yet seen has its height |
| `VegetationWindCS`, `VegetationInteractionCS`, `VegetationDamageCS` | the bending: a damped spring a patch (3 levels of 256 x 256, from 0.5 units), pushed by the wind and its gusts, the shared air, the aircraft's wakes and the blasts; flattening and scorching kept and healed. Stepped at `vegetation_wind_rate` |
| `GrassCanopyCS` | how much sun reaches the roots; one level a frame |
| `VegetationCullCS` | the patches in range, in view, not hidden (Hi-Z) and not bare |
| `VegetationScatterCS` | their blades and plants: spread evenly, gathered into Voronoi clumps, the species by `VegetationBiome`; each sorted into a list by its size on the screen |
| `GrassNearMS`, `GrassMediumMS`, `GrassFarMS`, `FlowerMS`, `FernMS`, `ShrubMS`, `IvyMS`, `ReedMS`, `MossMicroLeafMS`, `MossShellMS` | the lists drawn, each by an indirect mesh dispatch |
| `GrassLightingPS` | two sided light, light through the blade, the roots' and the canopy's shade, gloss, wetness; solid parts first, then the soft edges: their depth, then their colour where that depth holds, so their order cannot change |
| `GrassMotionPS` | the blades' own motion for the upscalers |

- *Budget.* The time a frame took (a few frames old) and how full the lists were scale the blades' share between 25 and
  100%, slowly. The renderer's own guard (`kGrassLoads`) is separate: it only keeps the GPU from hanging.
- *Shadows.* No blade goes into an acceleration structure. The blades lie under the frame's ray traced shadows and
  occlusion through the depth and a flag target with the ground's normal; their shade on each other is the canopy's.
- *Work graph.* `VegetationWorkGraph` runs the culling and the scatter as two nodes (Shader Model 6.8, D3D12 Work Graphs
  tier 1.0), with the same functions; the drawing stays indirect mesh dispatch, as mesh nodes are not in a released
  Direct3D. In the harness it costs what the compute passes cost.
- *Particles.* The particle simulation reads the same field for clippings, leaves blown off by the wind and pollen.
- *Trees.* `leafLight` (`shaders.cpp`) lets the sun through the cut out leaves of the game's own trees.
- *Tests.* `check_shaders.py` compiles every entry point; `vegetation_test.py` draws scenes of each ground offline, times
  each pass and counts the debug layer's messages; `terrain_shaders.cpp` with `check_terrain.py` compiles the game's
  own terrain and leaf shaders for every class.
