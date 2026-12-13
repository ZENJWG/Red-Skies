# Nubis volumetric clouds: research notes

This file records what Guerrilla Games published about Nubis, the volumetric cloud system in Horizon Zero Dawn and
Horizon Forbidden West. It is the reference for this project's modern sky (see [MODERN_RENDERER.md](MODERN_RENDERER.md),
Phase 4). Formulas are copied from the slides and talk notes. Where a slide only shows a formula as an image, or where we
changed something for this game, the note says so.

## Sources

| Year | Talk | Link |
|------|------|------|
| 2015 | Andrew Schneider, Nathan Vos: *The Real-time Volumetric Cloudscapes of Horizon: Zero Dawn* (SIGGRAPH Advances) | [PDF](https://www.advances.realtimerendering.com/s2015/The%20Real-time%20Volumetric%20Cloudscapes%20of%20Horizon%20-%20Zero%20Dawn%20-%20ARTR.pdf) |
| 2016 | Andrew Schneider: *Real-Time Volumetric Cloudscapes*, GPU Pro 7, chapter 4.4 (book; the 2015 talk in more detail) | CRC Press |
| 2017 | Andrew Schneider: *Nubis: Authoring Real-Time Volumetric Cloudscapes with the Decima Engine* (SIGGRAPH Advances) | [PDF](https://advances.realtimerendering.com/s2017/Nubis%20-%20Authoring%20Realtime%20Volumetric%20Cloudscapes%20with%20the%20Decima%20Engine%20-%20Final%20.pdf) |
| 2022 | Andrew Schneider: *Nubis, Evolved* (SIGGRAPH Advances, Horizon Forbidden West) | [PDF](https://advances.realtimerendering.com/s2022/SIGGRAPH2022-Advances-NubisEvolved-NoVideos.pdf), [Guerrilla page](https://www.guerrilla-games.com/read/nubis-evolved) |
| 2023 | Andrew Schneider: *Nubis Cubed* (SIGGRAPH Advances) | [PDF](https://advances.realtimerendering.com/s2023/Nubis%20Cubed%20(Advances%202023).pdf), [Guerrilla page](https://www.guerrilla-games.com/read/nubis-cubed) |

## 1. Modeling (2015, 2017)

### Noise

| Texture | Size | Channels |
|---------|------|----------|
| Base shape | 128³ | R: Perlin-Worley. G, B, A: Worley at rising frequencies (fBm octaves) |
| Detail | 32³ | R, G, B: Worley at rising frequencies |
| Curl | 128² | 2D curl noise, used to distort the detail lookup (turbulence) |

The base shape (2017 form) is built like this:

```hlsl
float Remap(float v, float lo, float hi, float new_lo, float new_hi) {
    return new_lo + (v - lo) / (hi - lo) * (new_hi - new_lo);
}
// Perlin-Worley: Perlin dilated by inverted Worley
perlin_worley   = Remap(perlin, 1.0 - worley, 1.0, 0.0, 1.0);
// the Worley octaves erode the base
low_freq_fbm    = worley_g * 0.625 + worley_b * 0.25 + worley_a * 0.125;
base_cloud      = Remap(perlin_worley, low_freq_fbm - 1.0, 1.0, 0.0, 1.0);   // GPU Pro 7: Remap(r, -(1 - fbm), 1, 0, 1)
// coverage from the weather map (2017 slide)
cloud_with_coverage = Remap(base_cloud * height_gradient, coverage, 1.0, 0.0, 1.0);
```

The 2017 slides write the coverage step as `remap(noise, coverage, 1, 0, 1)`, which leaves "coverage" working as a
threshold. Open re-implementations differ on whether they pass coverage or `1 - coverage` there, and some also multiply
by coverage afterward. **This project** uses `Remap(base, 1 - coverage, 1, 0, 1) * coverage`, so that coverage 1 is a
full sky and coverage 0 is clear.

### Height: cloud types (2015, 2017)

- Low clouds sit between 1500 m and 4000 m and are volumetric. Alto and cirrus above 4000 m are 2D (scrolling
  textures).
- The atmosphere is spherical: the cloud layer bends down to the horizon. The draw radius is 35 km. Beyond 15 km the
  cloud type moves toward cumulus at about 50% coverage, so the horizon stays interesting.
- Height gradients by cloud type, where h is the height fraction in [0, 1]:
  `stratus = Remap(h, 0, 0.1, 0, 1) * Remap(h, 0.2, 0.3, 1, 0)`. Stratocumulus and cumulus use the same form with
  later and higher ramps. The 2017 deck blends the three by the weather map's type channel (0 stratus, 0.5
  stratocumulus, 1 cumulus).

### Weather map (2015, 2017)

A 2D texture about 100 km² in size (2017):
- **R**: coverage, low clouds
- **G**: coverage, high clouds (2017). In 2015, G was precipitation.
- **B**: cloud type, 0 stratus to 1 cumulus

Rain clouds are darkened by precipitation.

### Wind and anvils (2017)

```hlsl
p += wind_dir * time;                       // the layer moves with the wind
p += height_fraction * wind_dir * 500.0;    // tops are pushed ahead of the bases (shear)
coverage = pow(coverage, Remap(h, 0.7, 0.8, 1.0, lerp(1.0, 0.5, anvil_bias)));  // anvil tops spread out
```

### Detail erosion (2015)

Sample the 32³ Worley at a high frequency, with the position offset by curl noise. Blend from billowy (high fBm) at the
base to wispy (1 − fBm) higher up. Use the result to erode the base edges:
`final = Remap(base, detail * 0.2, 1.0, 0.0, 1.0)`. The 0.2 amount is tuned per scene.

## 2. Lighting (2015, 2017, 2022)

### Beer-Lambert transmittance

`T = exp(-d)`, where d is the optical depth (density summed along the ray times the step).

### Beer-Powder (2015)

The dark edges of dense cloud facing the light ("powdered sugar look") come from in-scatter probability rising with
depth. The 2015 slide image gives `E = 2 * exp(-d) * (1 - exp(-2 * d))`. The talk text only describes it in words.

### Multiple scattering approximation (2017)

```hlsl
Energy = max(exp(-d), exp(-d * 0.25) * 0.7);
```

The second, softer Beer term stands in for light that scattered many times and so reached deeper into the cloud.

### Phase function: Henyey-Greenstein with a silver lining (2017)

```hlsl
float HenyeyGreenstein(float cos_angle, float g) {   // 2022 form
    float num = 1.0 - g * g;
    float denom = 1.0 + g * g - 2.0 * g * cos_angle;
    float r = rsqrt(denom);
    return num * r * r * r * (1.0 / (4.0 * PI));
}
phase = max(HenyeyGreenstein(cos_angle, 0.6), silver_intensity * HenyeyGreenstein(cos_angle, 0.99 - silver_spread));
```

The 2017 slide writes the normalisation as `/ 4.0 * PI`. That is a typo: the 2022 code divides by 4π.

### In-scatter probability (2017)

```hlsl
depth_probability    = 0.05 + pow(lodded_density, Remap(h, 0.3, 0.85, 0.5, 2.0));
vertical_probability = pow(Remap(h, 0.07, 0.14, 0.1, 1.0), 0.8);
in_scatter_probability = depth_probability * vertical_probability;
```

Here lodded_density is the density from a lower mip of the noise, a cheap "how deep in the cloud" signal.

### Light model (2022)

```
Light Energy     = Direct Scattering + Ambient Scattering
Direct Scattering = Transmittance * Primary Phase + Multiple Scattering * Secondary Phase
```

```hlsl
ms_volume  = Remap(dimensional_profile * step_size, 0.1, 1.0, 0.0, 1.0) * pow(cloud_coverage * cloud_type, 0.25);
ms_volume *= pow(attenuated_light, cMultipleScatteringDepthPower);
ms_volume *= pow(height_fraction,  cMultipleScatteringHeightPower);
ambient_scattering = pow(1.0 - dimensional_profile, 0.5);                // vertical profile model
// envelope model:
ambient_scattering = pow(1.0 - saturate(cloud_coarse_density), 0.25) * height_fraction;
direct_scattering  = transmittance * long_distance_shadow_sample;        // clouds shadowing clouds far away
```

The values of the two `c...Power` constants are not published.

### Colour (2015)

- Ambient rises with height (sky colour at the top, darker at the base).
- Direct light is the sun colour.
- Over distance, blend toward the atmosphere colour (aerial perspective).
- Output is HDR, not clamped (2017).

### Accumulating along the view ray (2022)

```hlsl
light_absorption += density * (1.0 - light_absorption);   // alpha
light_intensity  += energy  * density * (1.0 - light_absorption);
```

## 3. Ray marching (2015, 2017, 2022)

- **Steps**: 64 to 128 (2015). In 2017, 54 looking up to 96 at the horizon, where the path through the layer is long.
- **Cheap then full** (2015): march with large steps and only the base shape. On the first hit, step back one step and
  switch to full samples (detail noise and light). After several zero-density samples in a row, go back to cheap steps.
  Stop when alpha reaches 1.
- **Step size by distance** (2022): `step_size = 3.0 + 60.0 * distance_from_camera / 16384.0` (metres).
- **Light samples** (2015): 6 cone samples toward the sun, spread inside a cone and growing in step length. The sixth is
  far away (about 3000 m in GPU Pro 7), so distant clouds can shadow the sample. Once alpha passes 0.3, the light samples
  use only the base shape, which makes them about twice as fast.
- **Cost** (2017): 22 ms naive → 8.1 ms (adaptive step size and noise LOD) → 3.34 ms (light samples only inside cloud)
  → 1.81 ms (no march below the horizon) → 1.2 ms (depth culling against the terrain).
- **Temporal reprojection** (2015): march at quarter resolution, and each frame update 1 of every 16 pixels (a 4×4
  pattern). Reproject the rest from the last frame. About 2 ms on PS4, 20 MB of memory.
- **Sphere tracing / SDF** (2022 envelope model, 2023): an SDF lets the march skip empty space. In 2023, cone step
  mapping on 128³ voxel clouds took the march from 4.2 ms to 1.3 ms.

## 4. Later systems (2022, 2023)

- **Vertical profile model** (2022): density comes from vertical profile NDFs, with a cloud minimum of 256 m, a maximum
  of 2048 m, and a bottom and top type:
  `dimensional_profile = vertical_profile * coverage`,
  `cloud_density = saturate(noise_composite - (1 - dimensional_profile))`.
- **2.5D model** (2022), for distant and cirrus layers:
  `density = ValueRemap(type, ...)` over streaky, wispy and round shapes, then
  `pow(density, 1 - ValueRemap(coverage, 0, 1, -0.9, 0.9))`, then `*= ValueRemap(pow(coverage, 3), 0, 0.5, 0, 1)`.
- **Envelope model** (2022): authored envelopes (Houdini) give the min and max height per cell, so storm and hero
  clouds can be shaped by hand.
- **Nubis Cubed** (2023): 128³ voxel clouds made in Houdini (fluid sims, metaballs, voxelized meshes), stored with an
  SDF for cone step mapping. Guerrilla moved away from 2.5D for flyable clouds.

## 5. Cloud shadows on the ground

Nubis darkens the world with a **long distance shadow map**. This is a 2D top-down texture of cloud transmittance
toward the sun, made by marching the cloud density along the sun direction from each texel. It covers a large area
around the camera. The ground lighting multiplies by it, and so does the cloud lighting
(`direct_scattering = transmittance * long_distance_shadow_sample`, 2022).

## 6. How this project uses it

Crimson Skies draws its sky as a textured dome (vertex program `162F75947F17F05F`, the frame's first draws). Its sun
is the light direction in c4 and its colour is in c5 (see MODERN_RENDERER.md, Phase 2a). The modern sky (Phase 4)
works as follows:

| Nubis | Here |
|-------|------|
| Base 128³ / detail 32³ noise | Generated once at start by compute shaders (Perlin-Worley + Worley fBm, tiling) |
| Weather map | Procedural (`CloudWeather`): a low-frequency field for coverage and type, and a second field four times larger that gathers clouds into clusters with open sky between them. Towering cumulus grow inside the clusters |
| Vertical profile (2022) | `VerticalProfile`: a flat, crisp base, and a rounded top whose height rises with cloud type and coverage, so dense cumulus tower over thin stratocumulus. Density is lower near the base for soft undersides |
| Curl distortion | Approximated: the detail lookup is offset by a slower sample of the detail noise, most strongly at the base. The detail blends from billowy to wispy at a height set by the cloud type (2022: `Remap(h, type + 0.1, type - 0.1)`). Here the height is `lerp(0.45, 1.05, type)`, so every cloud keeps a billowed body: with the published range most of our clouds (low type) went wispy all through and read as smoke beside the cumulus. Within 2.5 km of the camera a finer detail octave keeps edges sharp |
| Spherical layer 1500–4000 m | A spherical shell around a planet radius, layer heights in game units (settings `sky_cloud_bottom`, `sky_cloud_top`) |
| Cheap / full march, early out | As in 2015: base-only steps until a hit, then full; exit at alpha 0.99 |
| Step size by distance (2022) | `min(layer / steps, 8 + 0.02 t)` game units: fine near the camera (sharp when flying through a cloud), coarse far away. 2022 uses 3 m + 60 m per 16 km; ours grows faster so that 256 steps still reach 60 km |
| 6 cone light samples + 1 far | As in 2015 |
| HG dual lobe + silver | As in 2017, sun from c4, plus a weak back-scatter lobe (g = -0.3) on the side facing the sun |
| Beer-Powder (2015) | Applied only when looking away from the sun: it darkens the sunlit edges and outlines the crevices between billows, and keeps the silver lining when looking toward the sun |
| Sun colour | The sun through the air at the layer's base and at its top, mixed by height, so at dusk the tops turn warm before the bases |
| Beer + `max(exp(-d), 0.7 exp(-d/4))` | As in 2017 |
| In-scatter probability | As in 2017, from the coarse (base-only) density as Nubis' lodded density, with a floor of 0.3, so thin cloud is sunlit like its neighbours instead of showing only the ambient |
| Ambient (2022) | Sky colour from our atmosphere model, scaled by height and by how open the sky is above the point (one cheap density sample overhead), plus a bounce from the sea or land below. Cores and undersides go deep; tops glow |
| 2.5D high layers (2022) | Cirrus: streaky fibres along the wind, bent by the large shape, `pow(density, 1 - remap(coverage))`. Altocumulus: rows of small puffs (Worley cells squashed across the wind, rippled), between the cumulus tops and the cirrus, with darker cores. Both thin toward the horizon, and both use the `cirrus_coverage` setting |
| Atmosphere | Single-scattering Rayleigh + Mie with a sun disk (not in Nubis; standard Preetham/Nishita-style physics) |
| Long distance shadow map | A 2D transmittance map around the camera, read by the ray traced shadow pass, so clouds shadow the ground and water |
| Temporal reprojection | Simpler than Nubis: half resolution every pixel every frame, with a jittered start and a 20% blend into last frame's result (reprojected by the cloud's hit point). 0.4 ms on an RTX 4070 SUPER, so the 1/16 update scheme is not needed yet |
