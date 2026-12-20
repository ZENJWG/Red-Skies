#pragma once

namespace gpu {
struct Assembled;
struct State;

namespace meshpack {
// Render thread only. Refresh settings and the list of mesh files once per frame.
void Update();
// Changes only when replacement availability/content changes, not on each scan.
unsigned long long Generation();
// Select the authored leaf region from the native model identity, including with replacements off.
unsigned FoliageProfile(const Assembled& a);
// Startup only: bounded decode of loose terrain replacements, with live layout validation deferred to Apply.
void PrewarmLooseTerrain();
// Replace a depth-tested triangle draw in place. Only save depth-writing originals.
void Apply(Assembled& a, bool depth_write, const State& state, bool programmable);
}  // namespace meshpack
}  // namespace gpu
