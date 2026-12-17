# Renderer performance V2 (1.23.0)

Build using `build.bat`. Keep GPU geometry cache and Reuse unchanged RT scene enabled. The latter now allows independent opaque/cutout reuse; switch it off to force previous full-build behavior for comparison or troubleshooting.

## Findings from the supplied December 17 log

- Sea Haven tutorial: 601 frames in 10 seconds, 16.7 ms average, 24.6 ms 99th percentile, 42.2 ms worst. Later DLSS FG intervals report 63–64 rendered FPS; 2x FG gives about 126–128 presented frames/s if all generated frames are presented. VSync/FG cap is 78 rendered FPS at 165 Hz.
- CPU samples: RT gathering 3.82–3.90 ms, camera effects 1.48–1.75 ms, mesh replacement 0.96–1.26 ms. GPU sample: RT 1.06, sky 1.21, AO/GI 0.16, DLSS 1.72 ms. CPU/GPU measurements overlap and are not a full-frame breakdown.
- 1,033 RT builds, zero complete-scene reuses. 620 of 966 RT draws are cutout draws in the final sample. Cutouts are used for shadows only, not the opaque reflection/GI ray mask.
- All 15 logged mesh load triangle counts exactly match the unoptimized pack's CSV, e.g. 542f52439d35cafd 39,955 vs optimized 13,983. This patch does not alter that pack. Verify the mesh folder next to the running exe rather than extracting into the source tree or nesting replacement/replacement. Check logged triangle counts after any intentional pack installation.
- The settings are Manual, adaptive off, 500% draw distance, 4 shadow rays, every-frame FFT/coastal updates, coastal spray on. Balanced preset is a useful A/B test, not a requirement.

## Implementation

- Cache shader program analysis (byte-verified, bounded); cache immutable generated mesh UV checks by existing upload content ID. Preserve dynamic draw handling and actual sampler selection.
- Share the per-present aircraft snapshot across water, contrails and air wakes. The guest orientation-discovery code samples once per frame rather than multiple times. No changes to craft simulation.
- Skip RT/coastal collection when neither can consume the draw; avoid copying the world matrix for rejected draws. Keep diagnostic census behavior.
- Independent opaque and cutout serial lists and geometry revisions avoid reconstructing the unchanged CPU stream. For each fenced frame slot, reuse the corresponding BLAS when its stream revision is unchanged, even when the other stream changes. Rebuild TLAS when needed; refresh packed vertex/index/mask upload for the current layout. Preserve primitive IDs for existing ray queries. Does not implement per-object instancing. Entry identity still uses the existing sampled geometry key, not an exact comparison of all guest vertices. Both components may change every frame, so gains are scene dependent.
- Every ten seconds log `frame CPU averages` and `frame CPU nested averages` including ordinary frame waits, rendering and the aircraft snapshot; periodic `RT component reuse` reports partial BLAS reuse counts. Nested spans overlap. CPU partitions are render-thread wall times, not independent GPU timings.

## Test plan

1. Repeat same flight for at least 60 seconds with identical settings. Compare rendered FPS, CPU averages and partial BLAS reuse. Warm up shader/texture caches first.
2. Compare Balanced preset; optionally use DLSS Balanced, draw distance 300%, cutout geometry off (removes alpha-tested RT shadows only), coastal spray off, shore collection interval 4, and 2 soft shadow rays. No mesh file changes. Disable FG/VSync and cap for an uncapped diagnostic run only; restore for normal play. Test one variable at a time if identifying a bottleneck.
3. If visual artifacts occur, disable Reuse unchanged RT scene and retest. Verify shadows, foliage masks, reflection/GI geometry, coast and aircraft wakes.

## Validation limitations

Portable test runs the actual CPU Gather method against a small test double, checking separate revisions, stable index/mask streams, cutout disable/enable and reuse-off behavior. It does not execute DXR or compile the complete Windows renderer. Windows compilation, runtime GPU resource usage and FPS impact require verification on the target PC. No guaranteed FPS increase or claim of full DXR instancing.
