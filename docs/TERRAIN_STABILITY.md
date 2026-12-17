# Distant terrain and depth precision

The renderer stores reversed depth. Separately rounding the clip-space Z and W rows of each mesh transform can move a distant surface behind its own ray-traced geometry. At grazing angles this can change the shadow as the camera moves.

For draws on the same color and depth targets, the renderer checks the mesh transform against the ray-tracing camera. It subtracts the camera rows in double precision before applying the object transform. Vertex programs that use the matching position and projection rows can use that result. Other projections retain their original depth path.

Fog and mist read reversed depth directly. When the targets match, they use the same jittered inverse as ray-traced lighting. The renderer also identifies Sea Haven cliff material by its original texture and vertex layout, filters mip transitions and excludes foliage motion and soft particle effects.

## Regression check

Run from a Visual Studio developer shell with Clang available.

```powershell
clang++ -std=c++20 -O2 -I sdk/runtime tools/terrain_validation/test_depth_precision.cpp -o terrain_depth_test.exe
.\terrain_depth_test.exe
```

The translated mesh test measures a point 3,237.25 units from the camera. Across three far planes the original reconstruction error was 0.41 to 0.83 units. The shared row reduced it below 0.00025 units. This numerical test cannot establish visual stability in gameplay.

## Flight check

Repeat the Sea Haven opening at 500% draw distance with the same mesh pack, DLSS Quality, frame generation and ray-traced lighting. Watch the left cliff face and the coastline during approach. Check `logs/crimsonskies.log` for `Sea Haven mesh depth matched RT camera`. This confirms the CPU transform check. Compare shadows, AO/GI, mesh replacements and upscaling individually if flicker persists. Record the settings and shadow coverage counters with the clip.
