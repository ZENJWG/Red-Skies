# Renderer performance (1.23.0)

The performance settings apply to existing meshes and textures without modifying the files.

## Settings

Open Advanced graphics and select **Effects Quality**. Manual preserves the selected individual effect settings. Balanced and Performance apply workload ceilings; stricter manual choices remain in effect. The existing Performance category continues to expose coastal collection and particle budgets; the former mesh LOD and original-geometry DXR switches have been removed to prevent geometry mismatches.

| Effective ceiling | Manual defaults | Balanced | Performance |
|---|---:|---:|---:|
| AO/GI trace and cloud march dimensions | 1/2 | 1/3 | 1/4 |
| Bloom/exposure/light-ray pyramid initial dimensions | 1/2 | 1/3 | 1/4 |
| Terrain mist samples | 32 | 20 | 12 |
| Dynamic lights | 48 | 24 | 16 |
| Soft shadow rays (subject to manual cap) | 4 | 2 | 1 |
| Reflection quality | High | Balanced | Low |
| FFT update limit | Every frame | 45 Hz | 30 Hz |
| Coast update limit | Every frame | 30 Hz | 20 Hz |

Rates are upper limits, not exact simulation frequencies. Lower rates may visibly step water animation. Reduced-resolution effects may lose fine detail or exhibit more temporal artifacts. The full-resolution lighting/composite passes are not eliminated. Reflection limits reduce ray reach and filtering; low skips secondary shadow rays. Terrain mist adjusts sample count, not fog target dimensions.

Enable GPU geometry cache and Reuse unchanged RT scene for all profiles. Adaptive effects budget is optional and off by default. It uses delayed GPU timestamps for selected effects, sampled every 120 presents with hysteresis; it does not target total frame time and cannot guarantee a particular FPS. It never changes DLSS, textures or meshes.

## Implementation

- Generated immutable RSM vertex/index buffers live in append-only GPU-local pages (8 MiB each, 128 MiB maximum); idle pages retire through the frame-fence lifetime mechanism. Allocator-local uploads remain the fallback for oversized meshes, full cache or high reported VRAM pressure. Live channel changes invalidate generated content IDs; dynamic vertex attributes are not split into separate streams.
- Exact position/normal and index byte comparison avoids rebuilding mesh identity on eligible layouts. The bounded 32 MiB CPU snapshot cache is conservative and rechecks the live pack mapping, including OBJ precedence.
- Dense index remap reduces ray-tracing collector CPU work. Stable scene ordering allows reuse of the existing collected geometry revision and acceleration structure in an unchanged frame slot. Moving geometry can invalidate this reuse. This is not per-object BLAS instancing; the existing reflection/GI triangle indexing contract is retained.
- AO/GI history and cloud resources resize to the selected divisor, with history reinitialization. FFT and coastal updates are independently throttled; a reset or relevant state change forces an update. Existing wake loops gain a conservative XZ broad-phase rejection. Dynamic light selection is capped; it is not tiled light culling.
- Expanded FPS diagnostics and periodic log records expose mesh CPU cost, RT gathering CPU cost, camera CPU cost, GPU cache hits/misses/reserved bytes, RT scene builds/reuses, and measured GPU effect times. Measurements are delayed/smoothed, and only cover instrumented passes, not an additive full-frame benchmark.

## Benchmark

Use the same mission, camera and output resolution for all tests. Temporarily disable frame generation and VSync and avoid FPS caps when comparing rendered FPS. Warm up shader and texture caches. Begin with Manual, GPU geometry cache on and RT scene reuse on; compare Balanced, then Performance. Collect the expanded FPS readout and log lines containing `effects performance:`. For isolating mesh-cache benefit, compare on/off without changing other settings. Do not change the mesh pack during tests.

## Validation and scope

Portable CPU tests cover terrain depth, HDR, DLSS sizing and foliage, aircraft wakes, coastal/spray exclusion, optimized RSM loading and generated-content invalidation, full-detail replacement selection, adaptive hysteresis and byte-verified identity snapshots. Windows D3D12 compilation, HLSL compilation, GPU resource lifetime and actual in-game performance have not been verified here. Keep a backup and use the new cache/reuse toggles for A/B testing.

Deferred: full object-local BLAS/TLAS instancing, sharing all collector caches, separate dynamic-attribute vertex streams, draw batching/instancing, hierarchical GPU occlusion culling, tiled lights and spatially indexed wakes, and asynchronous compute queues. These need a larger renderer/descriptor/indexing refactor and runtime validation rather than unsafe changes in this patch.
