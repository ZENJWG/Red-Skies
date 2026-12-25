#pragma once
// The particle viewer (the in-game menu's Cheats tab): the game paused, the free camera flying, and one effect at a
// time played in front of it, again and again, so the modern particle system's effects can be looked at, browsed,
// slowed down, paused and screenshotted. The menu (src/common/launcher.cpp) sets what is wanted here; the renderer
// (D3D12Backend::FxViewer, in ModernParticlesApply) plays it and hands back what it measured.
#include <atomic>
#include "gpu/particle_effects.h"
#include <cstdint>
#include <mutex>
#include <string>

namespace gpu::fx_viewer {

// what an effect is: a burst played once a loop, or a source that keeps going while it is chosen
enum class Kind : uint8_t { Burst, Continuous };

struct Effect {
    const char* group;  // the catalog's sections, in order
    const char* name;
    const char* about;  // what it should look like, for judging it
    Kind kind;
    float size;  // the game's units at scale 1 (a plane is about 10 across)
};

inline constexpr Effect kEffects[] = {
    {"Explosions", "Small explosion", "A rocket or a light plane: a short fireball, sparks, then smoke that rolls out and greys.", Kind::Burst, 8},
    {"Explosions", "Large explosion", "A heavy plane or a building: a big fireball rising and cooling into a dark, billowing cloud.", Kind::Burst, 24},
    {"Explosions", "Huge explosion", "A zeppelin or a fuel depot: a towering fireball, a long shower of embers, smoke for many seconds.", Kind::Burst, 60},
    {"Explosions", "Flak burst", "An anti-aircraft shell in the sky: a sharp flash, a black puff that hangs, a few sparks.", Kind::Burst, 5},
    {"Fire", "Small fire", "A burning fuel spill: licks of flame, a flickering glow, a thin dark smoke rising.", Kind::Continuous, 2},
    {"Fire", "Burning wreck", "A large wreck on fire: tall flames, embers carried up, a thick column of black smoke.", Kind::Continuous, 6},
    {"Smoke", "Smoke column", "Grey smoke rising and drifting with the wind, leaning further as it climbs into the stronger wind aloft, lit by the sun, darker underneath.", Kind::Continuous, 4},
    {"Smoke", "Damage smoke trail", "A wounded plane's trail: smoke left along its path, spreading and thinning behind it.", Kind::Continuous, 2},
    {"Smoke", "Tracer smoke", "A burst of tracers leaving thin wavering lines of smoke.", Kind::Burst, 1},
    {"Ground and sea", "Dust burst", "A shell into dry ground: a brown cloud thrown out low, settling.", Kind::Burst, 6},
    {"Ground and sea", "Water splash", "A shell into the sea: a white plume of spray thrown up and falling back.", Kind::Burst, 5},
    {"Sparks", "Bullet sparks", "Bullets striking metal: bright hot sparks flying out, falling and bouncing.", Kind::Burst, 1},
    {"Sparks", "Embers", "Glowing embers drifting up on the heat and cooling from orange to deep red.", Kind::Continuous, 2},
    {"Air", "Heat shimmer", "The air bending over something hot, with no flame.", Kind::Continuous, 4},
    {"Air", "Rain", "Rain falling around the camera, streaked by its fall.", Kind::Continuous, 40},
    // the Red Skies system's material impacts (gpu_particles.h kImpact): a burst of what the surface is made of
    {"Impacts", "Metal impact", "Bullets on metal: white-hot sparks with glowing trails, a few spinning metal fragments, a wisp of smoke.", Kind::Burst, 2},
    {"Impacts", "Wood impact", "Bullets into wood: splinters tumbling out and falling, a puff of brown sawdust.", Kind::Burst, 2},
    {"Impacts", "Stone impact", "Bullets on stone or concrete: grey chips, a cloud of grey dust, grit falling out of it.", Kind::Burst, 2},
    {"Impacts", "Sand impact", "Bullets into sand or dirt: a spray of sand and a low tan dust cloud settling.", Kind::Burst, 2},
    {"Impacts", "Water impact", "Bullets into water: a spray of droplets thrown up and fine mist (foam where they fall on the simulated sea).", Kind::Burst, 2},
    {"Impacts", "Glass impact", "Bullets through glass: glinting shards and fine grit.", Kind::Burst, 2},
    {"Impacts", "Grass impact", "Bullets into grass: green clippings fluttering down, a little dust and grit.", Kind::Burst, 2},
};
inline constexpr int kCount = int(sizeof(kEffects) / sizeof(kEffects[0]));
// the list: the modern composites above, then every one of the game's particle textures (particles::AllParticleKinds),
// each played as the game's sprites: vanilla (flat, its own picture and blend) beside ours (the modern system's)
inline int KindCount() {
    size_t n = 0;
    particles::AllParticleKinds(n);
    return int(n);
}
inline int Total() { return kCount + KindCount(); }
inline const particles::ParticleKind* KindAt(int entry) {
    size_t n = 0;
    const particles::ParticleKind* k = particles::AllParticleKinds(n);
    return entry >= kCount && entry - kCount < int(n) ? &k[entry - kCount] : nullptr;
}
// an entry's size (the camera frames it): a game texture's by its family
inline float EntrySize(int entry) {
    if (entry < kCount) return kEffects[entry < 0 ? 0 : entry].size;
    const particles::ParticleKind* k = KindAt(entry);
    using particles::Family;
    switch (k ? k->family : Family::Unknown) {
    case Family::Explosion: return 12;
    case Family::Smoke: case Family::Dust: return 8;
    case Family::Mist: return 14;
    case Family::Fire: return 4;
    case Family::Water: return 5;
    default: return 4;
    }
}
// a composite's vanilla counterpart: the family of the game's own sprites it stands for (Count: the game has none, as
// for the heat shimmer and the rain), shown with the first of the game's textures of that family that can be found
inline particles::Family PresetFamily(int entry) {
    using particles::Family;
    static const Family kF[] = {Family::Explosion, Family::Explosion, Family::Explosion, Family::Explosion,
                                Family::Fire, Family::Fire, Family::Smoke, Family::Smoke, Family::Smoke, Family::Dust,
                                Family::Water, Family::Spark, Family::Spark, Family::Count, Family::Count};
    return entry >= 0 && entry < int(sizeof(kF) / sizeof(kF[0])) && entry < kCount ? kF[entry] : Family::Count;
}
// the comparison: 0 vanilla beside ours (when the entry has ours), 1 ours alone, 2 vanilla alone
inline std::atomic<int> g_compare{0};
// the renderer's: the shown entry has a version of ours (a family the modern system redraws, or a texture pack image),
// and whether the screen is split now; the game texture found (resident or dumped)
inline std::atomic<bool> g_has_custom{false}, g_split{false}, g_tex_found{false};
// the vanilla textures read from the game's own files while a viewer is open (both viewers'): 0 not yet, 1 reading,
// 2 read, 3 the game could not be read. Let go of when both viewers close (the level's own stay as they are)
inline std::atomic<int> g_disc{0};

// the menu's (any thread may read)
inline std::atomic<bool> g_on{false};
inline std::atomic<int> g_effect{0};
inline std::atomic<float> g_scale{1.0f};     // the effect's size against its own
inline std::atomic<float> g_speed{1.0f};     // playback: 1 real time, below it slow motion
inline std::atomic<bool> g_paused{false};    // time stopped: what is in the air stays as it is
inline std::atomic<float> g_loop{4.0f};      // seconds between a burst's plays
inline std::atomic<float> g_distance{60.0f}; // how far ahead of the camera an effect is placed
inline std::atomic<uint32_t> g_replay{0};    // counted up: play again now
inline std::atomic<uint32_t> g_place{0};     // counted up: placed again in front of the camera
// the viewer's own camera, orbiting the effect on a black screen (radians; zoom 1 frames the effect)
inline std::atomic<float> g_yaw{0.6f};
inline std::atomic<float> g_pitch{0.15f};
inline std::atomic<float> g_zoom{1.0f};
inline std::atomic<bool> g_turntable{false};  // the camera turning slowly round by itself
inline void ResetView() { g_yaw = 0.6f, g_pitch = 0.15f, g_zoom = 1.0f; }

// the wind while the viewer is open: the level's as it blows, or one set here, which every system the viewer shows
// moves in (D3D12Backend::WindTick: the GPU particles and the fluid smoke drift with it, Enhanced's 3D volumes and
// their noise lean and stream with it). Direction: where it blows toward, degrees round from the world's +x to +z;
// speed m/s; gusts and variation 0 to 200% (100: the level's way)
inline std::atomic<bool> g_wind_custom{false};
inline std::atomic<int> g_wind_dir{0};
inline std::atomic<float> g_wind_speed{8.0f};
inline std::atomic<int> g_wind_gusts{100};
inline std::atomic<int> g_wind_variation{100};
inline bool WindCustom() { return g_on.load(std::memory_order_relaxed) && g_wind_custom.load(std::memory_order_relaxed); }

inline constexpr float kSpeeds[] = {1.0f, 0.5f, 0.25f, 0.1f};
inline constexpr float kScales[] = {0.25f, 0.5f, 1.0f, 1.5f, 2.0f, 3.0f};

// the renderer's, for the menu's readout
struct Stats {
    bool placed = false;       // an anchor in front of the camera
    float distance = 0;        // from the camera to it
    float clock = 0;           // seconds into the current play
    uint32_t plays = 0;
    uint32_t alive = 0, capacity = 0, emitted = 0;  // GPU particles
    uint32_t captured = 0;     // the game's own particle draws drawn by the modern system
    uint32_t sources = 0;      // emitters and hot sources this frame
    float gpu_ms = 0, budget_ms = 0;
    uint32_t degrade = 0, degrade_max = 0;
    std::string system;        // particle_system, and why nothing shows when it is not the modern one
    float wind_speed = 0;      // the wind now, its gusts in (m/s)
    float wind_right = 0, wind_away = 0;  // its direction against the viewer's camera: right and away from it
};
inline std::mutex g_stats_lock;
inline Stats g_stats;
inline Stats ReadStats() {
    std::lock_guard<std::mutex> lock(g_stats_lock);
    return g_stats;
}

}  // namespace gpu::fx_viewer
