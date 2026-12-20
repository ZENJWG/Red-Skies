# Upscaler sizing and foliage sway — 1.23.0

Overlay for the 1.23.0 GitHub source plus the preceding HDR fix. Build with `build.bat`.

## DLSS

NVIDIA's Streamline programming guide (sections 3, 5 and 6):
https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS.md

Query `slDLSSGetOptimalSettings` with selected quality and fitted output size before allocating render targets. Use the returned width and height independently, with DLAA equal to output size. Query again when settings or fitted output change, not every frame. DLSS initialization validates the actual input size; if SDK initialization fails the existing provider fallback is retained and the actual provider is displayed. Both axes change together, history resets and the first frame's jitter uses the new dimensions. Old DLSS resources are released after draining submitted GPU work. Streamline SR initializes at device creation on NVIDIA even if the initial selection was not DLSS. HDR output remains a separate presentation conversion; DLSS receives the existing SDR input. FSR and XeSS retain the existing generic ratio sizing; their vendor-specific sizing is not validated by this change.

## Benchmark

1. In the same mission and view, turn off Frame generation (restart required), VSync and any renderer FPS cap. Set the game's frame rate to 240 (the supported maximum). Do not change the RT/sky/water settings between captures.
2. Enable the expanded FPS counter. Check Advanced graphics > Upscaling > Upscaler status. On a supported NVIDIA GPU it should show DLAA/DLSS, actual input/output dimensions and `(SDK)`. If another vendor is shown or status is unavailable, inspect `logs/crimsonskies.log` for `upscaler plan`, `DLSS:` and `upscaler:` messages.
3. Compare Native, Quality, Balanced, Performance and Ultra performance, allowing shader/setup hitches to settle. Record rendered FPS, world dimensions, pixel percentage and upscale-stage GPU time. The stage includes preparation of depth and motion. At 3840x2160 output, typical modes use about 100%, 44%, 34%, 25%, and 11% of native pixels. Actual values come from the SDK.
4. If internal pixels drop but rendered FPS stays similar, the CPU/recompiled guest, geometry and ray-tracing acceleration structure builds, fixed-cost ocean/weather effects, VSync or a cap can dominate. Frame generation also explicitly limits base FPS to approximately 95% of refresh divided by the total multiplier. These safety/pacing policies are unchanged. Do not infer that lower render resolution guarantees higher FPS.

## Foliage

The original classifier ignored larger textures and averaged transparent padding and BC endpoints. The new classifier samples the original alpha mask and actual selected palette colors, allows dark green/olive texels and rejects opaque or nearly empty textures. Only alpha-tested, depth-writing 3D triangle draws qualify; known cliff, clouds, shore, propwash and propeller materials remain excluded. Both vertex shader paths share the same stronger, wind-dependent perspective displacement with object-specific phase for guest programs and a near-camera displacement limit. No texture replacement assets are required. Sway requires a recognized native mesh identity. Sea Haven palms, Chicago trees and Lost City trees use the original texture coordinates to anchor bark and weight the leaves. Arizona sage uses height. Other sections, including crates and barrels sharing the same atlas, remain rigid. Depth-writing leaf cards use a coverage test and fully opaque surviving samples to avoid showing sky through their edges. Ray-traced geometry remains static and foliage has no independent motion vectors.

In a tree-heavy mission compare 0%, 100% and 200% at the same close view. Check **Foliage status** for nonzero draw counts with sway enabled. If it stays zero while visible vegetation is in view, a draw/texture capture from that scene is needed to identify its original material and render states. Check cliffs and propellers for unchanged geometry and look for temporal artifacts in motion.

## Portable test

`clang++ -std=c++17 -I sdk/runtime tools/upscale_foliage_validation/test.cpp -o test && ./test`

Tests synthetic foliage samples, BC palette selection, amplitude scaling, fitted viewports, generic input-size ordering and scale rounding. These do not execute Streamline or HLSL. Windows C++ build, shader compilation, actual GPU performance and foliage visual confirmation remain pending.
