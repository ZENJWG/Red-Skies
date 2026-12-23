#pragma once
// Sparks, embers and smoke of the game's explosions and fires (docs/MODERN_RENDERER.md, "Explosion debris"):
// particles of the renderer's own, added around the game's effects without changing them.
//
// Where they come from: the effect lights (D3D12Backend::FxCollect) already find the game's explosions (a large
// additive flash, "brief") and fires (alpha blended warm sprites) in the world, with their place, size and colour.
// - An explosion, the moment its flash appears: a burst of white-hot sparks thrown out fast, streaked by their
//   motion, falling and cooling to orange; embers that drift up and flutter as they cool from orange to dull red; and
//   a ring of smoke puffs that start lit by the fire inside, rise, grow and darken to grey, and linger for seconds,
//   carried by the wind. A flash that stays (a lamp, not an explosion) takes its smoke away again.
// - A fire that burns on: a column of smoke rising from it and now and then an ember.
// The CPU moves them (at most kMax, a few hundred bytes of work); one instanced draw of camera-facing quads over the
// world (kDebrisHlsl) lights the smoke by the sun and the sky and fades every particle into what is in front of it
// and close behind it (soft against the depth), premultiplied: glowing ones add light, smoke covers.
#include <cstdint>
#include <vector>

#include "gpu/airflow.h"

namespace gpu {

class Debris {
public:
    static constexpr uint32_t kMax = 320;       // particles drawn, 4 float4 each
    static constexpr uint32_t kMaxFireSmoke = 72;  // of them smoke from fires that burn on (the rest the explosions')
    static constexpr uint32_t kHeader = 16;     // float4s before them in the pass's constants

    // an explosion began: its place, size (units across) and colour (linear); id: its light, to take its smoke away
    // if it turns out to stay (Linger). smoke false: its sparks and embers alone (the modern particles make its smoke)
    void Burst(const float pos[3], float size, const float col[3], uint32_t id, float strength, bool smoke = true);
    // a fire burning this frame: its place, size and colour
    void Fire(const float pos[3], float size, const float col[3], float dt, float strength);
    // the light id stayed: not an explosion, its smoke and embers go
    void Linger(uint32_t id);
    void Splash(float x,float z,float strength);
    void ClearFire();
    // an explosion's blast: its ring of air running out pushes the smoke and embers it passes
    struct Blast {
        float pos[3], size, age;
    };
    // move them on by dt (0 while the game is paused); wind in units a second (gpu/wind.h), the planes' wakes in air
    // (null: none), the explosions' blasts
    void Update(float dt, const float wind[3], const airflow::Volume* air = nullptr,
                const std::vector<Blast>* blasts = nullptr);
    // the pass's particles, nearest last (drawn back to front): pos r | stretch kind+seed | rgb a | heat age rot -
    uint32_t Pack(float* out, const float eye[3]) const;
    size_t Count() const { return parts_.size(); }
    uint32_t Bursts() const { return bursts_; }
    void Clear() { parts_.clear(); }

private:
    enum Kind : uint8_t { kSpark, kEmber, kSmoke, kDrop };
    struct Part {
        float pos[3], vel[3];
        float age, life, size, grow, drag, rise, rot, spin, seed, heat;
        float col[3];
        Kind kind;
        uint32_t src;
    };
    std::vector<Part> parts_;
    uint32_t rng_ = 0x2545F491u;
    uint32_t bursts_ = 0;
    float Rand();  // 0..1
    void Add(const Part& p);
};

extern const char* kDebrisHlsl;  // vs (instanced quads, 6 vertices each) and psmain; b0 as DebrisApply writes it

}  // namespace gpu
