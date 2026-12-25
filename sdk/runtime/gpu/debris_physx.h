#pragma once
// Large debris as rigid bodies (docs/MODERN_RENDERER.md, "PhysX and Blast debris"): NVIDIA PhysX 5 (CPU, any GPU)
// moves the game's own thrown wreck pieces and Red Skies' wreckage panels; NVIDIA Blast breaks the panels apart.
// Beside the other debris: the Red Skies particle system (gpu_particles.h) keeps the small and micro debris (sparks,
// dust, embers, mesh fragments), the swept collision (debris_world) keeps the casings, Flow keeps the fire and smoke.
//
// - The game's fragments (src/common/debris_lifetime.cpp): its debris objects, thrown from explosions with a spin.
//   Each becomes a PhysX body the first frame it moves: its shape a convex hull of its own mesh (the world snapshot's
//   moving mesh round it), its mass about the game's pivot, its throw and spin the game's. From then on PhysX places
//   it (FragmentStep) and turns it (FragmentPose: the matrix the game is about to store); the game still owns its
//   life, its drawing and its cleanup. One whose transform is not in the world (a parent's) is left to the game.
// - Wreckage panels (Explosion): at a large explosion, plates of scorched metal thrown out, some burning. Each is a
//   Blast asset (a plate cut into Voronoi cells, bonded along their shared edges) with a family and actors; each actor
//   is a PhysX body of its cells' convex prisms. A hard landing or a blast damages it (Blast's radial falloff shader at
//   the contact), its broken bonds split it, and each new actor flies on as a body of its own.
// - The world: the snapshot debris_world publishes (the RT scene's meshes, world space), its static meshes cooked into
//   PhysX triangle meshes near the bodies only (a big one in 64 unit cells), a few a frame, kept while used. The sea at
//   height 0 holds them up as they sink, the air brakes them.
// - What it tells the particles (TakeEvents): hard contacts (sparks, chips and dust), entries into the sea (spray and
//   foam), burning pieces' smoke and fire.
//
// Threads: Step, Explosion and the renderer's calls on the render thread, after each frame's world snapshot; the
// Fragment calls on the game's thread, reading the poses the last Step left (moved on by the game's step).
#include <cstdint>
#include <memory>
#include <vector>

#include "gpu/debris_world.h"

namespace gpu::physx_debris {

bool Built();  // compiled with PhysX and Blast (cmake/PhysXBlast.cmake)

struct Settings {
    bool fragments = true;  // the game's fragments as bodies (physx_debris)
    bool wreckage = true;   // wreckage panels at large explosions, broken by Blast (blast_wreckage)
    uint32_t most = 160;    // bodies of wreckage at once (particle_quality), the oldest and farthest gone first
    float lifetime = 1;     // debris_lifetime: how long the panels last
};
// render thread, each frame after the world snapshot: dt seconds of game time (0 paused)
void Step(const std::shared_ptr<const shards::Scene>& scene, float dt, const Settings& settings, const float eye[3]);
// render thread: a large explosion began (size: units across): panels thrown, and those near pushed and broken
void Explosion(const float pos[3], float size);
bool Active();  // bodies alive: the world snapshot is wanted each frame
void Clear();   // everything gone (a new level)

// game thread: a fragment made (0x17BA52) at this address, a new one if the address was used before
void FragmentSpawned(uint32_t id);
// its move this step: from and to its place before and after the game's step, velocity; PhysX's place and velocity
// written and true once it is a body. spin: its turn rates (the game's, degrees a second), pivot: what it turns round
bool FragmentStep(uint32_t id, const float spin[3], const float pivot[3], shards::Vec from, shards::Vec& to,
                  shards::Vec& velocity, float dt, float spin_scale);
// its transform about to be stored (3 rows of axes, then its place): PhysX's turn written and true once it is a body
bool FragmentPose(uint32_t id, float m[12], const float place[3]);

// the wreckage drawn this frame: 3 float4 a vertex, triangles (place, heat; normal, seed; velocity, 0)
void Wreckage(std::vector<float>& out);

struct Event {
    enum Kind : uint8_t { Impact, Splash, Smoke, Fire } kind;
    uint8_t material;  // particles::ImpactMaterial's for an impact
    float pos[3], vel[3];
    float strength;    // 0 to 1
};
std::vector<Event> TakeEvents();

struct Stats {
    uint32_t fragments = 0, panels = 0, actors = 0, statics = 0, splits = 0;
    float ms = 0;  // the last step's CPU time
};
Stats GetStats();

}  // namespace gpu::physx_debris
