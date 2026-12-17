# Mesh replacement performance (1.23.0)

The reference pack used for testing had 97 RSM rock sections and 7,175 sections in ModelDetails.rsp. It is not the original geometry: the inventory lists 41,741 original rock triangles and 655,638 original model-detail triangles. Before optimization the replacement totals were 1,238,592 and 1,927,095 respectively. These are stored unique sections, not per-frame draw counts.

The optimized test pack keeps all draw keys and original source vertex counts, positions, normals, live short2 interpolation ancestry, and unchanged open/non-manifold boundary edges. Endpoint-only quadric edge collapse locks original vertices and position seams, tests triangle orientation and link conditions, and rejects sections failing boundary or duplicate-face validation. Rock triangles: 442,794 (-64.2%); model details: 1,267,583 (-34.2%); total: 1,710,377 (-46.0%). Thirty proposed changes were rejected by the strict post-check and the original blobs retained. The algorithm is lossy: fine sculpted relief and internal triangulation change. It does not alter the game's collision meshes or texture files.

## Install

1. Back up `meshes/replacement` beside RedSkies.exe. Move that backup outside the `meshes/replacement` directory (the loader searches recursively).
2. Follow [Reproduce offline](#reproduce-offline) to optimize and validate a local pack in a separate directory.
3. Close the game and install the validated replacement folder beside the executable under `meshes/`. Keep the original backup outside the scan path. Restart and check the mesh counts in the log.

## Advanced graphics > Performance

- Matched RSM and OBJ replacements remain active at every projected size, including distant draws and secondary passes. The previous hard pixel threshold could oscillate around its cutoff; it is removed from settings. Old `mesh_lod_pixels` entries are ignored.
- The shared DXR scene uses the actual raster draw for shadows, AO, GI and reflections. Old `mesh_rt_original` entries are ignored. The independent coast/spray collection still uses original RSM geometry; it does not supply DXR casters. Native game LODs can reuse full-detail RSM geometry through locally generated [native LOD aliases](NATIVE_LOD_ALIASES.md). Unresolved keys continue to use their own geometry.
- Keep GPU geometry caching and RT scene reuse enabled. Immutable generated buffers can be reused across frames; live channel changes produce a new upload ID. A pack change invalidates retained CPU casters, and GPU resources remain managed by their existing fence lifetimes. Higher-detail distant meshes may increase CPU/GPU work.

## Test

Use the same mission/camera, disable FG/VSync/caps for throughput testing, then compare original high-density and optimized packs only if desired; both remain enabled at every distance. Compare rendered FPS, GPU frame time, `mesh replacements`, ray traced scene gathering, upload bytes and visual seams. Restore desired frame pacing afterwards. Portable format/index/boundary validation and a Linux compile/run of the runtime RSM loader with a DXGI-format shim passed. Verify GPU timing and visual fidelity on the target system.

## Reproduce offline

Requires Python 3 + NumPy and a C++20 compiler. From `tools/mesh_optimization`, compile `simplify_rsm.cpp` with `g++ -O3 -std=c++20 simplify_rsm.cpp -o simplify_rsm` (or equivalent). Run `python run_opt.py /path/to/original/replacement /path/to/optimized/replacement ./simplify_rsm` with distinct directories, then `python validate_pack.py /path/to/original/replacement /path/to/optimized/replacement`. It produces per-section counts in optimization.csv. The `dxgiformat.h` shim is for the portable test only, never used by the Windows game build. Linux loader test: `g++ -std=c++20 -O2 -I. -I../../sdk/runtime test_mesh_runtime.cpp -pthread -o mesh_test` then `./mesh_test /path/to/an/optimized.rsm`.
