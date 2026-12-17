# Local atmospheric airflow wakes

Red Skies 1.23.0 now uses a shared, bounded world-space field for air disturbed by moving mission units. Previously only some blended particle vertices were shifted, the volumetric sky and terrain mist never read wake data, and the local cloud-bank shader deliberately excluded the effect.

## Settings

- **Advanced graphics > Camera & light > Wake through effects** (0–200%, existing control): master strength for local atmospheric disturbances. Off disables them. The default 100% is a sensible starting point.
- **Advanced graphics > Performance > Atmospheric wake budget** (4, 8, 12; default 8): total active capsule segments shared by sky, fog and particles. Set 4 if additional GPU workload is noticeable.
- **Advanced graphics > Performance > Moving scenery airflow** (default On): conservatively observe elevated nearby rigid draws that are missing from the game's unit list. Turn off if false detections or CPU costs are observed. Known units still affect the atmosphere.
- Existing aircraft water wakes, spray, contrails and vapour settings are independent and unchanged.

## Implementation

* Unit positions use the existing once-per-rendered-frame guest craft snapshot, sampled early enough for the sky and particles. Broad slower movers have a lower speed threshold and wider wake; stationary objects and implausible jumps do not generate trails. Existing trail segments expand and fade over up to 3.5 seconds, with at most three selected capsules per emitter. The shared camera basis is prepared from the current view-projection rather than a previous frame's post-processing data.
* The bounded fallback observes at most 64 rigid mesh-buffer identities, with up to 96 new extent estimates per frame (at most eight vertex reads each). Candidates must be elevated, close to the camera, opaque, non-cutout, and have consistent motion over multiple frames. Shared buffers seen at different origins are rejected; existing known units and overlapping fallback sources are deduplicated. No guest object offsets have been guessed. This path has one frame of observation latency, uses an approximate mesh extent, and does not guarantee recognition of every asset or airship.
* A float4-packed capsule field provides outward displacement, opposing swirl and modest depletion with compact support. Volumetric cloud primary density queries inverse-advect their samples; terrain mist deforms its noise and decreases density only in intersecting regions; analytic local height haze receives a bounded optical-depth correction. Local cloud banks and alpha-blended smoke/dust both deform their vertices and thin their per-pixel alpha. Additive flashes, glow sprites, the sea, shore foam, propeller discs, HUD and opaque scenery do not use the blended wake variant.
* Far distance/horizon fog, the painted panorama, night/day lighting, cloud coverage, sea effects and the clear-air wingtip-vapour policy are unchanged. Cirrus and secondary cloud illumination/shadow rays retain their original unmodified density. The effect is a bounded analytical density warp, not a persistent fluid simulation or exact aerodynamic model.
* No additional render targets, dispatches or rendering passes. The GPU field has a broad-phase union AABB; individual capsules have compact support. Only the blended wake pixel variant adds particle wake sampling; the fast-cloud checkerboard, existing cloud resolution, AO/GI and other effects-quality controls are preserved. Affected cloud samples prefer the newest history contribution. Real GPU cost still needs measurement.

## Validation

From a complete checkout on a portable C++20 toolchain:

```sh
g++ -std=c++20 -O2 -I sdk/runtime tools/airflow_validation/test.cpp sdk/runtime/gpu/shaders.cpp -o airflow_test
./airflow_test
```

The test exercises the real CPU field/asset helpers and generated HLSL strings. It is not a DirectX shader compilation or visual test. The C++ renderer includes Windows-only dependencies; full Windows build and GPU testing remain required.

In game, use the same mission and camera path with Wake through effects Off, 100%, and 150%. Fly through a visible cloud bank, a smoke plume, and terrain fog; test a nearby moving zeppelin. In clear air no new cloud/smoke/vapour should be created by the wake field. Confirm that static scenery, the distant horizon, and water foam remain unchanged. Compare the same flight with Moving scenery airflow Off and budget 4 vs 8. Log entries `airflow field: ...` show known unit snapshots, fallback movers and packed capsule count. A nonzero capsule count does not mean visible cloud density intersects the field. Shader source changes cause affected cached shaders to compile again on their first use; benchmark after warm-up.
