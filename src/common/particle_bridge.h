#pragma once
// The game's particle hooks (debris_lifetime.cpp) feeding the modern particle system: each emitter's effect family
// from its texture name, and each particle's birth (gpu/particle_effects.h PushSpawn). With particle_diagnostics on,
// the log says every few seconds which of the game's textures made particles through these hooks (and so which
// effects the hooks see: tracers, ribbons and some explosions are drawn by other routines)
#include <cstdint>

#include "gpu/particle_effects.h"

namespace particle_bridge {
// ParticleEffect loaded its texture (the emitter at its address, the name read from the game)
void Emitter(uint32_t emitter, const char* texture);
// the emitter torn down
void Release(uint32_t emitter);
// a particle born from emitter: the particle's address and its record as the game just filled it (183840; moved each
// tick by 183910): +0x00 place, +0x0C velocity, +0x18 acceleration, +0x24 its top speed, +0x28 size (its quad's whole
// width), +0x2C the size it grows or shrinks to, +0x30 its growth (size times this less 1 a second), +0x34 turn, +0x38
// spin, +0x3C seconds left, +0x40 its life, +0x44 fading in, +0x48 fading out, +0x4C its colour now, +0x50 +0x54 +0x58
// its colours at birth, between and at its end (ARGB)
inline constexpr uint32_t kRecord = 0x5C;
void Born(uint32_t emitter, uint32_t particle, const uint8_t* record);
// an emitter about to be drawn (186020), base the game's memory: every particle on its list (+0x154, the next at
// +0x60) whose birth was never told is told now, as it stands. The emitter's family, Unknown for one not known
gpu::particles::Family Drawn(uint32_t emitter, const uint8_t* base);
}  // namespace particle_bridge
