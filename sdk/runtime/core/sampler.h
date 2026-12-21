#pragma once

// cpu_profile = true in settings.toml: a sampling profiler. About a thousand times a second every registered thread
// is paused for a moment and its call stack recorded; every 15 seconds the log gets, per thread, the functions the
// samples were in (self) and the functions on their stacks (inclusive). Off, Register costs nothing.
namespace sampler {

// called by the thread itself, once, near its start
void Register(const char* name);

}  // namespace sampler
