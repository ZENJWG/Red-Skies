#pragma once
// The game's particle hooks (debris_lifetime.cpp) feeding the modern particle system: each emitter's effect family
// from its texture name, and each particle's birth (gpu/particle_effects.h PushSpawn). With particle_diagnostics on,
// the log says every few seconds which of the game's textures made particles through these hooks (and so which
// effects the hooks see: tracers, ribbons and some explosions are drawn by other routines)
#include <cstdint>

namespace particle_bridge {
// ParticleEffect loaded its texture (the emitter at its address, the name read from the game)
void Emitter(uint32_t emitter, const char* texture);
// the emitter torn down
void Release(uint32_t emitter);
// a particle born from emitter: the particle's address, its place and velocity (12 bytes each, as the game stores
// them) and the lifetime the game gave it in seconds
void Born(uint32_t emitter, uint32_t particle, const float pos[3], const float vel[3], float life);
}  // namespace particle_bridge
