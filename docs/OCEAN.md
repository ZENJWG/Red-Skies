# Modern water — shoreline and whitewater revision

Enable **Modern water** in Graphics. Wind controls the sea state, choppiness controls horizontal displacement and foam controls the amount of whitewater. Spray and caustics have separate switches. Modern water off restores the original surface. Flight, collision and mission logic remain unchanged.

## What changed

- Corrected the sign of horizontal FFT displacement and its derivatives so positive choppiness compresses crests, not troughs. Whitecaps build and decay over time, and lighting slopes account for displacement.
- Kept three 256×256 JONSWAP/TMA FFT cascades. Added filtered specular roughness and limited excessively sharp sun glints.
- Coastal flow keeps the existing 1024×1024, approximately 3 m/cell staggered height field. Closed faces block flux into tall solids and outside the grid. Wet-cell foam backtracing rejects dry/solid samples. Compression, crest steepness, Froude number and curl drive foam rather than simply being near land. The solver remains a height-field approximation with bounded velocity and time steps.
- The terrain atlas distinguishes large land from tiny obstacles. Small rocks remain in the distance field, without inventing broad shoals around offshore objects. Diagonal vertical geometry no longer fills its entire rectangular footprint. Same-size geometry changes trigger atlas rebuilds using a triangle fingerprint.
- Broken traveling surf fronts add sub-grid visual detail in shallow water; these are analytic shading, not separately simulated water mass. Procedural Voronoi cell edges plus larger-scale breakup render open foam webs. Detail is filtered by pixel footprint; static contact white bands are deliberately reduced. No new texture assets are needed.
- Depth-dependent Beer–Lambert transmission approximation, diffuse foam lighting, restricted wet beach film, and correct premultiplied swash fading. Shoreline fallback uses the world atlas when the pre-water depth buffer misses terrain. The original reflection system remains in place.
- Optional coastal spray: a small, camera-local, world-aligned grid of procedural ballistic billboards gated by coastal foam and breaker strength. Uses the existing spray toggle/strength, does not allocate additional particle buffers, does not write depth or reflection info, and is omitted at high altitude. It is not a persistent 3D fluid-particle simulation. The original aircraft and boat spray is retained; slow vessel wake generation and wake ranking were corrected.
- Original water is retained when the modern ocean cannot create its mandatory draw pipeline/target. Shore atlas uploads retry after allocation/map failure; coastal simulation history and wakes reset after large time discontinuities.

## Starting settings

Suggested initial calm-to-moderate sea state: `modern_water = true`, `water_wind = 9`, `water_choppiness = 100`, `water_foam = 65`, `water_spray = true`, `water_caustics = true`. These are tuning recommendations, not visually calibrated or benchmarked settings. Existing weather logic can override the fixed wind speed. Compare screenshots from identical locations before tuning higher.

## Limits and performance

Cellular shading is evaluated only for foam and fades to an average at distance. The old expensive screen-space land search is removed. The optional spray draws at most 4096 candidate billboards near the camera. The additional CPU distance transform only runs if small obstacles are present. No GPU timings were measured; the richer shader and foam backtrace may add cost. The existing camera-relative grid and limited geometry cache still constrain distant and small-scale interactions. Inferred seabed is not surveyed terrain. Actual rolling breakers, persistent 3D spray, individual bubbles, fully resolved ship hull dynamics, dynamic obstacle masks, and full wetness history are not implemented. Gameplay physics is unchanged.

## Validation

Run `python tools/water_validation/validate_shaders.py --dxc path/to/dxc.exe` to compile the simulation, drawing and reflection shaders. Check shoreline foam, spray, vessel wakes and camera transitions in gameplay. See [aircraft water wakes](AIRCRAFT_WATER_WAKES.md) for altitude and budget controls.

The implementation draws on [Gasgiant FFT Ocean](https://github.com/gasgiant/FFT-Ocean) and [Crest](https://github.com/wave-harmonic/crest).
