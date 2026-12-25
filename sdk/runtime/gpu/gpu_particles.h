#pragma once
// The Red Skies particle system (particle_system "redskies", docs/GUIDE.md, Particles): the game keeps its particles'
// gameplay (when they start, where, how they move and how long they live); this draws them, and throws off its own
// GPU simulated particles. After the upscale, beside the explosion debris, at the output's size:
//   1. The game's particle draws of a replaced family (particle_effects.h Replaced: smoke, fire, explosions, dust,
//      mist, spray, sparks, tracers) are captured instead of drawn: their quads (world positions, texture
//      coordinates, colours) and textures. Each is drawn again here (vsquad, psquad) with its own texture: soft where
//      it meets the scene, lit by the sun, the sky and the effects' lights, smoke and dust marched as small volumes
//      that shade themselves (volumetric_smoke, particle_shadows), fire and explosions as burning, glowing volumes
//      (volumetric_explosions), sparks and tracers as bright light.
//   2. GPU particles, on Microsoft MiniEngine's GPU particle architecture (ParticleEffectManager, ParticleSpawnCS,
//      ParticleUpdateCS, ParticleDispatchIndirectArgsCS; MIT, vendor/miniengine): two persistent pools of particles,
//      the live ones packed at the front of one. Each frame csbegin resets the counts; each game particle born (the
//      hooks, particle_effects.h Spawn), each explosion and burning wreck the effect lights find, emits particles of
//      its family onto the end of the live pool (csemit: sparks, embers and smoke from fire and explosions, dust, mist,
//      water droplets); csargs turns the pool's count into the indirect dispatch's thread groups, so cssim runs over
//      the live particles alone (not the whole pool); cssim moves them (gravity, drag, buoyancy, the level's wind and
//      gusts, curl noise turbulence, the planes' wakes, the explosions' blasts, bounces off the depth buffer or the
//      world) and packs the survivors into the other pool (appended by a counter, as MiniEngine's update does), culls
//      them to the view and their size on screen and appends the visible ones to the draw lists, counted into indirect
//      draw arguments; csfinal leaves the live count for the budget. The pools then swap. A full pool drops births
//      (never live particles). The budget: the pools' size by particle_quality; adaptive eases emission near it.
//   3. Blended particles (smoke, dust, mist, spray, and fire and explosions as emitted light) are composited in depth
//      order per pixel by moment based order independent transparency (Muenstermann et al. 2018): a first pass sums
//      four power moments of each fragment's warped depth weighted by its absorbance, the second reconstructs from them
//      how much lies in front of each fragment, so fire behind smoke is hidden by it and fire in front of it is not (at
//      a reduced size by quality, composited over the frame: pscomposite). The same moments drawn from the sun (a
//      moment shadow map) shade the whole cloud by itself: lit tops, dark undersides, smoke shadowing smoke and fire.
//      Additive ones (sparks, embers, tracers) go straight onto the frame.
//      The soft GPU particles (smoke, fire, dust, mist, spray) are drawn by the effects volume instead (volume_fx.h): one
//      sparse volume of all of them, lit once and marched once a pixel, put into the same moments and layer.
//   4. Heat distortion: the frame copied, then the air over fire and explosions bent through it (vsheat, psheat).
#include <cstdint>

#include "particle_shaders.gen.h"

namespace gpu::modern_particles {

// the budget by particle_quality: low, medium, high, ultra, cinematic
inline constexpr uint32_t kCapacity[5] = {16384, 32768, 65536, 131072, 262144};
// the effects volume (volume_fx.h) by particle_quality: its march's size against the output's, its march steps, the cells
// across a puff's radius, the light's steps toward the sun
inline constexpr float kVolScale[5] = {0.25f, 0.5f, 0.5f, 0.75f, 1.0f};
inline constexpr float kVolSteps[5] = {8, 16, 24, 32, 48};
inline constexpr float kVolDetail[5] = {5, 7, 9, 11, 13};
inline constexpr float kVolLight[5] = {3, 4, 5, 6, 8};
// their light worked out afresh each frame (else half of it a frame, the rest kept from the last)
inline constexpr bool kVolDetailed[5] = {false, false, false, true, true};
// the bodies of wreckage and fragments simulated at once by PhysX (the small pieces are the GPU's)
inline constexpr uint32_t kDebris[5] = {16, 32, 64, 128, 160};
inline constexpr float kEmission[5] = {0.4f, 0.7f, 1.0f, 1.5f, 2.0f};
// the order independent targets' size against the output's: half resolution smoke at low and medium, full from high
// up (drawn smaller and scaled up, the smoke had come out soft and blocky edged)
inline constexpr float kOitScale[5] = {0.5f, 0.5f, 1.0f, 1.0f, 1.0f};
// the GPU time a frame the particles may take, ms, by particle_quality (their passes, timed). Past it,
// with particle_budget adaptive, they step down in turn (kDegrade...) and back up once well under it
inline constexpr float kGpuBudgetMs[5] = {0.75f, 1.5f, 2.5f, 4.0f, 6.0f};
// trails (ribbons behind sparks and embers): a slot for every so many particles of the budget, by particle_quality
// (0: none at low); fragments as instanced 3D meshes from high up (below: flat tumbling cards in the sprite pass)
inline constexpr uint32_t kTrailEvery[5] = {0, 128, 64, 64, 32};
inline constexpr bool kMeshFragments[5] = {false, false, true, true, true};
inline constexpr uint32_t TrailSlots(uint32_t capacity) {
    for (uint32_t i = 0; i < 5; i++)
        if (kCapacity[i] == capacity) return kTrailEvery[i] ? capacity / kTrailEvery[i] : 0;
    return capacity / 64;
}
inline constexpr uint32_t kDegradeDistant = 1;    // emission past 40% of the draw distance halved
inline constexpr uint32_t kDegradeSteps = 2;      // smoke and fire marched in half the steps
// (no step lowers the blended particles' resolution: scaled up, the smoke was blocky edged just when it filled the
// view; none draws them flat: far smoke had turned to flat cards)
inline constexpr uint32_t kDegradeSecondary = 3;  // embers, debris and thrown sparks halved (the game's own kept)
inline constexpr uint32_t kDegradeFluid = 4;      // the fluid simulation down to one instance
inline constexpr uint32_t kDegradeMax = 4;
// volume steps by volumetric_smoke / volumetric_explosions (0 off: flat, lit cards)
inline constexpr uint32_t kSteps[5] = {0, 3, 5, 8, 12};
inline constexpr uint32_t kMaxEmitters = 4096;
// an impact emitter's family (kSim F_IMPACT), its material at bits 8 to 11
inline constexpr uint32_t kImpactFamily = 32;
inline constexpr uint32_t kMaxQuadVerts = 196608;  // captured game particles' vertices a frame (32768 quads)
inline constexpr uint32_t kMaxHeat = 64;
inline constexpr uint32_t kParticleBytes = 56;
// the counts and indirect arguments (kSim's A_ offsets)
inline constexpr uint32_t kArgsBytes = 256;
// the trails (ribbons): points each (TRAIL_PTS in the shaders); their slots by quality (kTrailEvery)
inline constexpr uint32_t kTrailPts = 8;
// the blended list's sort (particle_sorted): its keys for a power of two at least the budget, and the count after them
inline constexpr uint32_t SortKeys(uint32_t capacity) {
    uint32_t n = 1024;
    while (n < capacity) n <<= 1;
    return n;
}
// the constants' rows before the wakes: vp 4, inv 4, eye, scr, dsz, sun, suncol, amb, wind, sim, opts, camr, camu,
// misc, lim, lights 16, blasts 16, camv, pvp 4, wisp, mom, shm 4, mcr, mcu, grassc, ocean, tier, sdfo
inline constexpr uint32_t kHeadRows = 71;
// the tiled occlusion culling's tiles (cstiles): pixels a side, and the most tiles kept (an 8K frame's)
inline constexpr uint32_t kCullTile = 16;
inline constexpr uint32_t kCullTiles = (8192 / kCullTile) * (4352 / kCullTile);
inline constexpr uint32_t kCullPyramid = kCullTiles + kCullTiles / 4;  // with its two coarser levels
// the sun's moment shadow map: its size, and the half width of the space it covers (units)
inline constexpr uint32_t kSunMap = 512;
inline constexpr float kSunReach = 220.0f;

// an emitter (upload): where, how big, its velocity, its family, its first new particle and how many
struct Emitter {
    float pos[3];
    float size;
    float vel[3];
    uint32_t family;
    uint32_t first, count;
    float seed;
    float heat;  // 0 cold, 1 burning (fire's smoke darker, its embers hotter); -1 (-2 hot): moves as the game's own;
                 // kGameBorn: ours in place of one of the game's particles, as the game would move it (below)
    float accel[3];   // (kGameBorn alone, these)
    float top_speed;  // below 0 not held
    float grow;       // its size at its end over its size at birth, less 1
    float life;       // seconds
    float tint;       // its smoke's colour (PackTint: r << 16 | g << 8 | b, a whole number)
    float pad;
};
static_assert(sizeof(Emitter) == 80, "Emitter is an 80 byte structured element");
inline constexpr float kGameBorn = 10.0f;
// a captured game particle's vertex (upload): world position, colour (RGBA8), texture coordinate, the corner's place
// on its quad (-1 to 1, 0 when it is not part of a quad), its family and blend, its quad's size; its velocity (units
// a second: the aircraft it rides on, for the motion pass), or for a tracer's streak (hw above 0) pos its middle, vel
// its axis (half its length) and hw half its width, built facing the camera in vsquad, pad[1] half its texture's
// span along its length
struct QuadVertex {
    float pos[3];
    uint32_t col;
    float uv[2];
    float loc[2];
    uint32_t info;  // family | additive << 8 | premultiplied << 9 | the streak along loc.x (not loc.y) << 10 |
                    // a long streak of spray or smoke << 11 | long along loc.x << 12 | a ring of fire << 13 |
                    // a smoke trail's ribbon << 14 | a puff grown kSpill times about its middle << 15
    float size;
    float pad[2];
    float vel[3];
    float hw;
};
static_assert(sizeof(QuadVertex) == 64, "QuadVertex is a 64 byte structured element");

// kHead: shaders/particles/*.hlsl (particle_shaders.gen.h, cmake/ParticleShaders.cmake)

// the noise's bake (compute, once): u0 and u1 the two volumes, NOISE_N texels a side
inline constexpr uint32_t kNoiseSize = 128;
// kNoise: shaders/particles/*.hlsl (particle_shaders.gen.h, cmake/ParticleShaders.cmake)

// kBody: shaders/particles/*.hlsl (particle_shaders.gen.h, cmake/ParticleShaders.cmake)

// emission and simulation (compute)
// kSim: shaders/particles/*.hlsl (particle_shaders.gen.h, cmake/ParticleShaders.cmake)

// the draws
// kDraw: shaders/particles/*.hlsl (particle_shaders.gen.h, cmake/ParticleShaders.cmake)

}  // namespace gpu::modern_particles
