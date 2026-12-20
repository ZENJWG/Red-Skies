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

- Generated RSM meshes use frame-local uploads on first use. Meshes seen again on a later frame can enter GPU-local memory in 8 MiB pages. The limit follows 1/32 of the reported VRAM budget, rounded down to whole pages and clamped to 128?384 MiB. Pages are allocated on demand. Under memory pressure the renderer stops allocating pages and retires excess pages after their GPU work completes.
- The 32 MiB CPU cache looks up meshes by sampled geometry and verifies all position, normal and index bytes before reuse. This keeps queued vertex copies reusable across different addresses. Each section can retain two expanded lighting and UV variants, with an exact channel comparison before reusing either upload. Live pack changes and OBJ precedence still apply.
- Dense index remap reduces ray-tracing collector CPU work. Stable scene ordering allows reuse of the existing collected geometry revision and acceleration structure in an unchanged frame slot. Moving geometry can invalidate this reuse. This is not per-object BLAS instancing; the existing reflection/GI triangle indexing contract is retained.
- AO/GI history and cloud resources resize to the selected divisor, with history reinitialization. FFT and coastal updates are independently throttled; a reset or relevant state change forces an update. Existing wake loops gain a conservative XZ broad-phase rejection. Dynamic light selection is capped; it is not tiled light culling.
- **OBJ replacements (1.25.0).** Aircraft, boats, vehicles and props from Local refinement used to be expanded
  (every corner copied over the original's channels, normals packed) and uploaded on every draw. The cost grew with
  the preset's triangle count, not with GPU work. `Replacement::Bind` keeps up to three expanded variants per model,
  keyed by a hash of the original's bytes and layout. Each has its own `mesh_upload_id` and 16-bit indices when
  they fit, so the GPU mesh cache above keeps it resident. `Assembled::mesh_terrain` now marks RSM sections, so OBJ
  models with an upload id are not classed as cliff surfaces or fed to the coast collector as source geometry.
- **RT collector shapes (1.25.0).** A moving draw is a new RT cache entry each frame, because World is in its key.
  `RtShadows` keeps the object-space positions, indices and UVs of any shape met under a second World
  (`shapes_`, unused for 600 frames it goes). Later frames transform it with one matrix a vertex. The log's
  `RT component reuse` line counts `moving shapes`.
- **Static BLAS refresh (1.25.0).** The static part is one BLAS, rebuilt whole when its set changes. It now refreshes
  every 30 frames below 250k triangles, up to every 120 frames above 1M. DXR upload slots keep the unchanged prefix
  of the vertex and index streams, as the raster path already did, instead of re-copying the whole static part.
- **Hitch reading.** "its thread held up ... resources" in a `hitch:` line is the game waiting for the render thread
  to finish a batch that still reads a resource it wants to lock. Vertex refills are already copied (`vertex
  refills: ... 0 left fenced`), so these waits measure render thread backlog. Check that hitch's `passes:`.
- Logging (`sdk/runtime/core/log.cpp`) formats a line on the calling thread and queues it. A `log writer` thread
  writes queued lines in batches about 20 ms apart and flushes after each batch. Error lines drain the queue, are
  written straight away and are flushed. `logx::Flush()` (crash handler, relaunch, exit) drains the queue synchronously
  and waits at most 500 ms for a writer caught mid-batch. Up to 4 MB can be queued; beyond that, lines are counted and
  a `(N log lines dropped ...)` note is written. After 64 MB in one session, only errors are written. stderr receives
  a copy only when it is a console or a file, or a pipe in an `XBE_LOG=1` run. The coverage and airflow reports
  accumulate over a 600-frame window.
- Expanded FPS diagnostics and periodic log records expose mesh CPU cost, RT gathering CPU cost, camera CPU cost, GPU cache hits/misses/reserved bytes, RT scene builds/reuses, and measured GPU effect times. Measurements are delayed/smoothed, and only cover instrumented passes, not an additive full-frame benchmark.

## Benchmark

Use the same mission, camera and output resolution for all tests. Temporarily disable frame generation and VSync and avoid FPS caps when comparing rendered FPS. Warm up shader and texture caches. Begin with Manual, GPU geometry cache on and RT scene reuse on; compare Balanced, then Performance. Collect the expanded FPS readout and log lines containing `effects performance:`. For isolating mesh-cache benefit, compare on/off without changing other settings. Do not change the mesh pack during tests.

## Validation and scope

Portable CPU tests cover terrain depth, HDR, DLSS sizing and foliage, aircraft wakes, coastal/spray exclusion, optimized RSM loading and generated-content invalidation, full-detail replacement selection, adaptive hysteresis and byte-verified identity snapshots. Windows D3D12 compilation, HLSL compilation, GPU resource lifetime and actual in-game performance have not been verified here. Keep a backup and use the new cache/reuse toggles for A/B testing.

Deferred: full object-local BLAS/TLAS instancing, sharing all collector caches, separate dynamic-attribute vertex streams, draw batching/instancing, hierarchical GPU occlusion culling, tiled lights and spatially indexed wakes, and asynchronous compute queues. These need a larger renderer/descriptor/indexing refactor and runtime validation rather than unsafe changes in this patch.
