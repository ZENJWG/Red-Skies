# Coastal contact and effects performance (1.23.0)

## Diagnosis

The supplied RTX 4070 SUPER / Ryzen 5800X log shows native 3413x1920 and valid
NVIDIA SDK sizes for all DLSS modes, including Balanced 1980x1114. The requested
4x frame generation is limited to 2x; the renderer caps base FPS at 78 on the 165 Hz
monitor. Later 10-second averages range from 52–77 FPS (including menus/quality
changes), and individual stalls include CPU scene gathering 10.6 ms and camera
effects 35.9 ms. These are hitch samples, not average GPU times. Reported GPU
pass times do not account for all raster, copies, CPU work or presentation.
The log reports no spray trails in its periodic samples, so the image alone
cannot prove that the patches were wakes rather than shoreline artifacts or shadows.

## Water contact

The old static-draw cache could classify a hovering or paused blimp as static.
The shore raster retained the maximum triangle height, projecting airborne
geometry into the bed atlas. Both cache extraction and raster now reject triangles
wholly above sea level + 4 units (the current level's sea is 0). This is a shoreline
approximation, not an actor-ID system or exact collision mesh. It may omit raised
shore meshes that do not reach the coastal elevation band. Terrain mist retains
its old height field. Real lighting shadows/reflections are not disabled.
The optical depth path rejects clearly elevated or foreground depth samples.

Airborne spray requires appropriate horizontal speed and proximity; foam wake
segments require both endpoints near water, not the previous minimum 35% emission
at arbitrary clearance. Slow boats at the surface still produce wakes. Spray
tracking has a 512-box limit, and turning spray off clears its state. Draw bounds
and velocity remain heuristic; actor identifiers are not available in this path.

## Live performance controls (Advanced graphics > Performance)

| Setting | Default | Suggested starting value for 4070 SUPER | Trade-off |
| --- | --- | --- | --- |
| Aircraft effects distance | 1500 | 1000 | Far trails and air wakes may disappear. |
| Vapour and spray budget | 48 | 24 | Fewer full-screen trail segments; wakes and spray have existing lower maxima. |
| Shore collection interval | 2 frames | 4 frames | Less duplicate CPU scene collection, slower discovery of new coastline. |
| Coastal simulation | On | On; test Off if needed | Off skips the shallow-water solver, retains analytical surf and FFT waves. |
| Coastal spray | On | Off | Removes GPU coastal spray particles, not boat wakes. |
| Soft shadow rays | 4 | 2 | Fewer rays, potentially noisier shadows. |
| Ray traced cutout geometry | On | On; test Off if CPU-bound | Off removes alpha-tested objects from shared DXR scene (shadows, reflections and GI). |

Settings persist in the usual TOML settings file; no restart intended for these
controls. Do not confuse strength sliders with workload controls. To reduce CPU
geometry further use existing Draw distance 200–300% (down from 500%). Disable
frame generation and VSync temporarily and set an uncapped renderer FPS for a
repeatable benchmark. Compare identical camera, scene, and game speed. Re-enable
2x FG and VSync as preferred after benchmarking. Test all changes separately.

## Validation

Portable C++ tests compile the actual spray and terrain raster implementation:

```
clang++ -std=c++20 -O2 -I sdk/runtime tools/effects_validation/test.cpp sdk/runtime/gpu/spray.cpp sdk/runtime/gpu/terrain_mist.cpp -o effects_test
./effects_test
```

Tests cover airborne triangles, land preservation, unchanged mist, empty coast,
slow blimps, low planes, high planes, boats and disabling spray. Prior portable
HDR/depth/upscaler/foliage tests also pass. Windows compilation and HLSL execution
are not available here. Verify at the tutorial blimps (including a paused camera),
shoreline, and boat/low-flight wake scenarios. Compare true base FPS and hitch
logs before/after; no measured FPS improvement is claimed. If the dark marks
remain, compare with RT shadows/reflections toggled to distinguish genuine shadows
or a separate water lighting bug from foam/atlas placement.
