# Sea of Thieves style ocean: research notes

This file records how Rare's Sea of Thieves renders its ocean, as far as Rare has published it, and the sources
behind each technique. It is the reference for this project's modern water (see
[MODERN_RENDERER.md](MODERN_RENDERER.md), Phase 3c). Rare published only a short talk paper, so this file marks
three kinds of statement:
- **Rare**: from Rare's own paper.
- **Secondhand**: reported by other people.
- **Ours**: a technique this project adds or a value this project chose.

This project reuses the *techniques* only: an FFT ocean, scattering colour, foam and the sun highlight. It uses none
of Sea of Thieves' assets, textures or code.

## Sources

| Source | What it gives |
|--------|---------------|
| Nigel Ang, Andrew Catling, Francesco Cifariello Ciardi, Valentine Kozin (Rare): *The Technical Art of Sea of Thieves*, SIGGRAPH 2018 Talks, [doi 10.1145/3214745.3214820](https://dl.acm.org/doi/10.1145/3214745.3214820), [PDF](https://history.siggraph.org/wp-content/uploads/2022/09/2018-Talks-Ang_The-Technical-Art-of-Sea-of-Thieves.pdf) | **Rare**: the primary source, section 1 "Water rendering" |
| Jerry Tessendorf: *Simulating Ocean Water*, SIGGRAPH 2001 course notes | The FFT ocean Rare's paper says it implements |
| Brian Karis: *Real Shading in Unreal Engine 4*, SIGGRAPH 2013 course, [PDF](https://cgvr.informatik.uni-bremen.de/teaching/cg_literatur/Brian%20Karis%20-%20Real%20Shading%20in%20Unreal%20Engine%204,%202013%20Siggraph%20Course.pdf) | The "closest point on sphere" area light Rare's paper cites for the sun highlight |
| MCV/Develop, *Rare's Sea of Thieves started with photorealistic water* (2016), [link](https://mcvuk.com/development-news/rares-sea-of-thieves-started-with-photorealistic-water/) | **Secondhand** (Mark Lucas, Rare): a photorealistic base with stylisation on top |
| [konstantinkz.github.io/blog/water](https://konstantinkz.github.io/blog/water/), [alozionn/ocean-renderer-godot-csharp](https://github.com/alozionn/ocean-renderer-godot-csharp) | **Secondhand**: open re-creations. Starting values for cascades, foam and subsurface scattering (Atlas GDC 2019 model) |
| Mark Lucas (Rare), quoted in press | **Secondhand**: FFT with a Phillips spectrum, plus "large, high amplitude, low frequency waves" for swells |

## 1. What Rare's paper says (section 1.1, Ocean)

Rare's own words, condensed:

1. **Simulation**: "The underlying ocean water simulation is an implementation of the FFT technique described in
   [Tessendorf 2001]."
2. **Colour**: "based on scattering approximations. We blend between a deep water colour and a sub-surface water
   colour based on a combination of view angle, sun direction and a wave peak mask. The wave peak mask is generated
   from the FFT choppiness vertex offsets." Peaks show more subsurface colour "due to shorter distance traveled by
   light through the water".
3. **Foam**:
   - It is "generated at wave peaks using the method described in the reference paper" (Tessendorf's Jacobian).
   - It is also added "around objects that intersect the water surface within a camera centered window using depth
     buffer comparisons".
   - "We progressively blur the result of the foam buffer with feedback to simulate the foam dispersing and to give
     us a softer mask." The mask is "blended with artist-authored textures to give a more stylized appearance".
4. **Sea states**: foam generation, dispersion and texture blending change with calm, normal or stormy water.
   "Stormy water will have more foam ... whereas calm water will only show foam generation around intersecting
   objects."
5. **Sun**: "an area specular highlight to allow for a large low sun reflection using the closest point on sphere
   approximation [Karis and Games 2013]".
6. **Underwater**: a Snell's window shows the scene above the surface.

Section 1.2 (not used here) covers a GPU shallow water simulation for splashes on deck (Mei et al. 2007), and depth
buffer projection for waterfalls and streams.

Secondhand: the team started "from a photorealistic base" and stylised on top. Wave behaviour differs by place
(calm ripples near a beach, rolling waves at sea). The water is reported as not using physically based shading.

## 2. Tessendorf's FFT ocean (2001)

The ocean surface is a sum of sinusoids, synthesised by an inverse FFT over a square patch of side L, with N × N
samples. The patch tiles.

- Wave vector: `k = 2π (n, m) / L`, where n and m run from −N/2 to N/2−1. `k = |k|`.
- Dispersion (deep water): `ω(k) = sqrt(g k)`, with g = 9.81.
- Phillips spectrum, for wind speed V in direction ŵ:
  - `P(k) = A · exp(−1 / (k L_w)²) / k⁴ · |k̂ · ŵ|²`, where `L_w = V² / g` is the largest wave from that wind.
  - A small-wave damping is commonly added: `· exp(−k² l²)`, with l much smaller than L_w.
- Initial amplitudes, with ξr and ξi independent Gaussian random numbers (mean 0, variance 1):
  `h̃0(k) = (ξr + i ξi) · sqrt(P(k) / 2)`.
- Height spectrum at time t: `h̃(k, t) = h̃0(k) e^{iωt} + conj(h̃0(−k)) e^{−iωt}`, so the height field is real.
- Height: `h(x, t) = Σ_k h̃(k, t) e^{i k·x}`. That is one inverse 2D FFT.
- Choppy waves (horizontal displacement): `D(x, t) = Σ_k −i (k / k) h̃(k, t) e^{i k·x}`, applied as `x + λ D`.
  λ is the choppiness (around 1 to 2).
- Slope (for normals): `∇h = Σ_k i k h̃(k, t) e^{i k·x}`.
- Jacobian of the horizontal mapping:
  `J = (1 + λ ∂Dx/∂x)(1 + λ ∂Dz/∂z) − (λ ∂Dx/∂z)²`. J < 1 means the surface is compressed, and J < 0 means it has
  folded over. That is where waves break: **foam goes where J falls below a threshold**. This is the "method
  described in the reference paper" that Rare used for foam at wave peaks.

**Cascades** (secondhand, common practice): one patch repeats visibly. Two to four patches of very different sizes
(the open re-creation uses about 400 m, 73 m and 13.7 m, a ratio of about 5.5) are summed. Each keeps only its own
band of wavelengths, so the large swell and the small chop do not tile together.

## 3. Sun highlight: closest point on a sphere (Karis 2013)

A low sun on a wavy sea needs a wide, bright streak, which a point light cannot give. Karis' representative point
method treats the sun as a sphere and lights from the point on it nearest the reflection ray (equations 10, 11 and
14 in the notes):

```hlsl
// L: shading point to the light's centre (for the sun: dir * distance); r: the view reflected about the normal
float3 centerToRay = dot(L, r) * r - L;        // the course notes print L - (L.r)r: a known sign error
float3 closestPoint = L + centerToRay * saturate(sourceRadius / length(centerToRay));
float3 l = normalize(closestPoint);
// energy: the distribution was widened by the sphere's angle. Equation 10 widens roughness...
float alphaWide = saturate(alpha + sourceRadius / (3.0 * distance));
// ...and equation 14 keeps only its normalization: multiply GGX by
float sphereNormalization = (alpha / alphaWide) * (alpha / alphaWide);
```

For the sun, `sourceRadius / distance` is the tangent of its angular radius. A stylised sun can be made larger.

## 4. Scattering colour, in practice (secondhand)

Rare gives the inputs (view angle, sun direction, wave peak mask) but not the formula. The open re-creation uses the
Atlas GDC 2019 model. Terms below use L for the sun direction, V toward the eye, N the normal, and Λ (Λl) the Smith
masking term toward the light:

- crest = max(height, 0) · 0.6
- k1 = 2 · crest · pow(saturate(L · −V), 4) · pow(saturate(0.5 − 0.5 (L · N)), 3): light through the back of a wave
- k2 = 0.4 · pow(saturate(V · N), 2): looking into the water
- k3 = 0.1 · (N · L)
- result = ((k1 + k2) / (1 + Λl) + k3) · scatter colour (0.08, 0.22, 0.24) · sun / π · (1 − Fresnel)

Rare's "wave peak mask from the choppiness offsets" fits the crest term. **Ours**: we use the horizontal
displacement length (the choppiness offset) as the mask, as the paper describes.

## 5. Foam with feedback blur (Rare + secondhand)

Rare's paper describes a camera-centred foam buffer. Each frame:
1. New foam is injected where J is low (wave peaks) and where objects meet the water (depth comparison).
2. The previous buffer is blurred and faded ("progressively blur ... with feedback"), so foam disperses and
   softens.
3. The mask is blended with a foam texture for a stylised look. Rare (via the re-creation's transcription) used "a
   high-frequency foam texture at the crest of the wave, and then we blend to a lower-frequency texture as it blends
   out".

Secondhand values from the re-creation: decay about 0.35 per second for the trails and 2.5 per second for fresh
whitecaps. Injection is `clamp((bias − J) · gain, 0, 1)`, with bias about 0.6 and gain 5.

## 6. How this project uses it

| Sea of Thieves | Crimson Skies modern water (Phase 3c) |
|----------------|----------------------------------------|
| FFT ocean (Tessendorf 2001), Phillips spectrum | Compute shader FFT, 256² per cascade, 3 cascades (about 1000, 230 and 53 units). Phillips spectrum with small-wave damping. Choppy displacement, slopes and Jacobian |
| Deep / subsurface colour by view, sun, peak mask | Deep and subsurface colours blended by `pow(1 − N·V)`, the sun behind the wave, and the choppiness mask |
| Foam at J < threshold, blurred with feedback | Jacobian foam accumulated in each cascade's texture with exponential fade (a feedback buffer in texture space: it follows the waves rather than the camera) |
| Foam around objects (depth comparison) | Shoreline foam where the water's depth over the world (from the depth buffer) is small |
| Area sun highlight, closest point on sphere | Karis sphere light on GGX, sun from c4, colour c5 |
| Reflections | The modern sky's environment map (256x128 lat-long, atmosphere and clouds, made each frame by the sky). Without the modern sky, a gradient from the game's fog and ambient colours |
| Stylised, not PBR | Fresnel (Schlick, f0 0.02) for the reflection, plus stylised scattering colour |
| Snell's window | Not used: the player's plane does not go under water |

Mesh: a camera-centred grid in world space, rings of growing cells out to the game's draw distance. It is drawn in
place of the game's sea, with the game's depth convention, so the game's objects, the ray traced shadows and the
cloud overlay all treat it like the old sea.

### Which of the game's draws are the sea

Found with the draw census's per-program world extents and `XBE_SKIP_PROGRAMS` (docs/MODERN_RENDERER.md):

| Vertex program | What it draws |
|----------------|---------------|
| `0CF9C60C8E58BBF7` | The far sea: a plane at y 0 about 4 km across, 7 draws. Skipped alone, the distant sea shows the pale seabed |
| `92E7D8E443E0C1E7` | The near water's textured detail layer, on the same tile grid as the terrain (its extents reach y 142, so it may also draw land) |

Both are in `g_water_programs` (src/common/game_info.cpp). Because 92E7 may also draw land, a draw is replaced only when
16 sampled vertices all lie within 3 units of sea level in the world. Draws to targets other than the world's own
(reflections and other off-screen passes) are left alone.
