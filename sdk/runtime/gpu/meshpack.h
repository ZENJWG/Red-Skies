#pragma once

namespace gpu {
struct Assembled;

namespace meshpack {
// Render thread only. Refresh settings and the list of mesh files once per frame.
void Update();
// Changes only when replacement availability/content changes, not on each scan.
unsigned long long Generation();
// Startup only: bounded decode of loose terrain replacements, with live layout validation deferred to Apply.
void PrewarmLooseTerrain();
// Replace a depth-tested triangle draw in place. Only save depth-writing originals.
void Apply(Assembled& a, bool depth_write);
}  // namespace meshpack
}  // namespace gpu
