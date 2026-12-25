# Local assets

In the launcher or **Insert** menu, open **Packs > Pack settings and tools**. Choose your own game folder or disc image before starting a build. Red Skies no longer downloads prebuilt game assets. Manual replacements remain supported.

## First build

Setup looks for compatible 64-bit Python 3.11 or newer on PATH. If needed, it downloads a private runtime with NumPy and Pillow under `refine/` beside the executable. Texture and material builds may download additional packages. Setup leaves system Python and PATH unchanged. Model weights are supplied separately by the player.

| Task | Python packages for offline use |
| --- | --- |
| Meshes | NumPy and Pillow |
| Local materials | NumPy and Pillow |
| ONNX textures | NumPy, Pillow and ONNX Runtime |
| Spandrel textures | NumPy, Pillow, PyTorch, torchvision, Spandrel, safetensors and their dependencies |

**Keep the launcher or Insert menu open.** Minimize it to keep working in the background. Closing it ends the worker processes. A texture job with the same game texture keys and model weights reuses completed images in `textures/refine-progress/`. The interrupted image starts over. Mesh and material builds restart from the beginning.

Check `refine.log` beside the executable for setup errors, device selection and processing details. If private setup is damaged, close Red Skies and rename the versioned Python folder inside `refine/` before retrying. Leave the worker scripts in place.

## Meshes

Choose **Normal models** for nearby objects and a lower **LOD models** preset for distant objects, or select **Off** to use normal detail everywhere. **LOD switch distance** sets one boundary in game units. The overall draw distance still controls visibility. A missing LOD section uses the normal model.

**Refine game meshes** builds missing or older selections. When both are ready, it rebuilds only the normal preset. Low, Medium and High stay available for switching without rebuilding.

The builder reads the original textures from the selected game, including aircraft bundles. It uses NumPy and Pillow and works independently of the upscaler and PBR generator. Every preset rounds smooth and faceted curves on all supported models with curved PN triangles, more finely on higher presets. Medium and High also bevel the sharp convex edges of boxy parts, and round detected circular sections on player and AI aircraft, airships and boats. Presets made by an older generator are rebuilt by **Refine game meshes**. NPC aircraft use their own geometry and paint. The builder checks for smaller rings and separate engine housings on these models. Props, vegetation and animals keep their original meshes across presets. Window panels get raised borders and terrain gets relief. The builder uses the first texture layer and the UV scale of the model to place additional geometry. Transparent padding, paint changes and repeated tiles are filtered to limit false relief. Ambiguous texture assignments fall back to shape-based refinement. Higher presets add more subdivisions and can increase CPU, GPU and memory use.

OriginalModels.csv lists excluded model sections. Each preset also contains ModelDetails.csv and RockFormations.csv. These list the model sections, diffuse materials, texture files, refinement methods and triangle counts. Unsupported geometry, sky and effects stay original. Loose model edits and the original collision geometry are unchanged.

With **Packs > Mesh pack** enabled, loose OBJ edits take priority. **Use refined meshes** prefers generated geometry over matching manual RSM and RSP files. Disable it to use only manual meshes.

## Textures

1. Choose **Open models folder** and add trusted image restoration models to `models/`.
2. Browse or use Left and Right on **Clean** and **Upscale**. Either stage can be Off. Select at least one.
3. Choose **Process game textures**. The worker extracts supported level and aircraft textures into `textures/local-source/`. It processes overlapping RGB tiles and scales alpha separately. Palette textures and images outside these bundles stay unchanged.

ONNX Runtime uses the CPU. ONNX models need a single dynamic NCHW RGB input with values from 0 to 1, and an RGB output at an integer scale. Spandrel supports compatible `.pth`, `.pt` and `.safetensors` image models. PyTorch prefers CUDA when available. Check the device next to the stage, texture and tile counts. An NVIDIA driver alone does not guarantee CUDA-enabled PyTorch.

Enable **Texture replacements** to load replacement colors. **Use processed textures** gives generated images priority over matching manual files. Disable it to use only manual images.

## Materials, normals and parallax

**Materials > Build local materials** estimates normals, roughness and exposed metal. With **AI materials** set to Off it needs no AI weights or external PBR pack. By default it reads the original textures. Enable **Build from replacements** before building to prefer matching PNG or DDS files. The builder falls back to original artwork for missing or unsupported images. Rebuild after changing sources.

The estimates use original texture names, local contrast and color. Painted aircraft, bare metal, glass and terrain use different rules. A mixed atlas can still be misclassified. Tune **Metallic scale**, **Roughness scale**, **Bump strength**, **Shine** and **Gloss** live. **Gloss** lets smooth paint, glass and bare metal show the sun's highlight and the sky across the whole surface, not only on its bumps. Rough rock and masonry are unaffected, so low-poly terrain stays free of faceting. Higher roughness broadens highlights. Zero metallic scale treats surfaces as dielectric.

**AI materials** (Off, Standard, High, Ultra) improves accuracy when building. Every model is an open download: no Hugging Face account is needed (gated models such as SAM 3 are deliberately not used).

| Level | Models (downloaded once into `models\materials`, SHA-256 checked) | Adds |
|---|---|---|
| Standard | PBRify Remix NormalV3 and RoughnessV2 (CC0, 18 MB); CLIP ViT-L/14 (MIT, 1.7 GB) | learned normals and per-pixel roughness; CLIP picks the material where the texture name says little (atlases, unnamed aircraft textures) |
| High | Marigold IID appearance v1.1 (OpenRAIL++, 2.6 GB) | per-pixel metal and roughness for mixed atlases and coloured metal (needs an NVIDIA card) |
| Ultra | adds SigLIP 2 So400m (Apache 2.0, 4.6 GB) and CLIPSeg (Apache 2.0, 0.6 GB); SigLIP 2 votes alongside CLIP | a material per region: CLIPSeg finds where each material is, the regions are snapped to the texture's edges and SigLIP 2 checks each one. Canopy glass, engine metal, tyres and logos on an aircraft sheet, and the parts of an atlas, each get their own roughness, metal and relief |

The first AI build also installs PyTorch (CUDA on NVIDIA cards), Transformers and, for High and Ultra, Diffusers into the private runtime under `refine`. On an RTX 4070 SUPER, Standard takes about 0.3 s per texture and High about 1 s. Each build writes `textures\replacement\_materials\materials_report.csv`, which lists each texture's material, whether its name or the image decided it, and (Ultra) the share of each material in its regions. If the AI tools cannot load, the build continues with rules only and says so in `refine.log`.

The builder also runs outside the game on any folder of keyed PNG or DDS textures, using the private runtime:

```bat
refine\python-3.13.17-numpy-2.4.4\python.exe -B refine\skies_materials.py <images> <output> --names textures\dumps\names.txt --ai 3
```

Building enables **Material lighting** and **Use local materials** and switches off **Normals only**. Generated maps work with vanilla colors. To use hand-authored `_rs` maps, enable **Texture replacements** and turn off **Use local materials**. For live relief without material lighting, enable **Normals only** and **Surface detail**, then adjust strength, sample radius and height inversion.

**Parallax > Parallax occlusion mapping** works independently of material generation. Start at 2% depth and 16 steps. More steps cost GPU time. Invert height if grooves appear raised. Height comes from the active color texture, so markings and painted shadows may appear embossed. The effect fades with distance and leaves silhouettes and collision unchanged.

## Where files go

**Delete source PNGs** defaults to **On**. BC7 is lossy. Switch this off before using a pack to keep editable originals. Automatic conversion handles replacement PNGs with dimensions divisible by four. With deletion off, automatic conversions use `textures/cache/bc7-v1/`. Other sizes keep uncompressed mipmaps during play.

For standalone conversion, select **Textures > Open generated folder** and add PNGs under `textures/replacement/generated/`. Select **Convert PNGs to BC7 DDS**. This works without game assets, Python or AI models. The batch converter rounds each dimension up to a multiple of four when necessary. It also runs after texture and material builds in their respective output folders.

Each batch DDS keeps the source name and directory. Conversion accepts any filename. In-game replacements require the original 16-digit hexadecimal key. The converter checks all mip levels and the original file before removal. Standalone conversion keeps both files if a different DDS already exists. Rebuilding game textures or materials replaces matching PNG and DDS basenames throughout `generated/`, including subfolders. The delete setting controls whether matching PNGs remain. Unrelated files are preserved. Move that DDS aside to reconvert an edited PNG.

Keep manual assets in `meshes/replacement/` and `textures/replacement/` outside the managed folders. Each successful build replaces its own output folder. Keep generated game assets private.

| Managed folder | Contents |
| --- | --- |
| `meshes/replacement/_local/` | Separate low, medium and high mesh packs and LOD data |
| `textures/replacement/_local/` | Processed color textures |
| `textures/replacement/_materials/` | Generated `_rs` material maps |

## Mesh packs

With your own extracted US retail game in `assets/`, including the original bundles and `airplanes.zip`, run from the repository root:

```powershell
python -m pip install numpy
python tools/build_rock_pack.py
python tools/build_model_details.py
python tools/validate_mesh_packs.py
```

The default output is `out/build/release/meshes/replacement/`, with `RockFormations/` and `ModelDetails/` subfolders. Copy both folders into `meshes/replacement/` beside the executable if playing elsewhere. Enable **Packs > Mesh pack** and keep Dump meshes off. See [Mesh packs](MESH_PACKS.md) for Blender export, optional OBJ archives and how to preserve earlier custom work. The generated meshes incorporate original game geometry and should be generated locally, not committed or bundled with a public release under this project's existing policy.

## GPU vendors

The 14 original vendor DLLs are included byte-for-byte with their SDK headers and accompanying notices: NVIDIA Streamline/DLSS (8), AMD FidelityFX (3) and Intel XeSS (3). See [vendor manifest](VENDOR_SHA256.txt) for integrity checks and [third-party notices](../THIRD_PARTY_NOTICES.md) for the applicable terms. The Windows build/release script handles the separate Microsoft redistributables and compiler toolchain; those are not prebuilt in this source archive. Review the original vendor license terms before public redistribution. No optional SM86 binary package is bundled.


## Modern HUD and fonts

Enable **Packs > Texture pack** and restart to load the replacement fonts. **HUD > HD 2D** draws the HUD with shaders (markers, gauges, map frames, symbols, numerals, weapon icons and panels) and redraws text, level maps and the menus' pictures (the title screen's logo, rating and start prompt included) sharp. A texture pack's HUD images, including `modern_hud`, replace those drawings only with **HUD > HUD texture override** on (off by default). Audio, language, subtitles and captions are under **Game**.

From the project root, run `python tools/build_modern_hud.py` with Pillow and NumPy installed. The generator reads `assets/fonts.zip`, the HUD dumps and `names.txt` under `out/build/release/textures/dumps`, and the Windows Segoe UI fonts. The generated pack lives in `textures/replacement/modern_hud` beside RedSkies.exe. This folder takes priority over automatic upscales and is excluded from automatic PNG cleanup. Move it out of the replacement tree and restart to restore the previous pack.

The charts retain the original coordinates. The renderer filters live text as it changes. Latin letters and numbers use the existing game metrics. Regional glyphs outside the supported range and lettering embedded in illustrations retain their original artwork.
