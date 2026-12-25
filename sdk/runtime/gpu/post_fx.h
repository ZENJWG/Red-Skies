#pragma once
// The camera's effects, after the world and before the HUD (docs/MODERN_RENDERER.md, "Camera effects"):
//
// - Contrails (kPostHlsl pscontrail): vapour trails from the wingtips of the planes while they fly through clouds
//   (and briefly after), stronger in hard turns.
//   The planes come from the game's units (g_craft_source, src/common/aircraft.cpp): their place and axes each frame;
//   Contrails follows each one for its speed and the g of its turn and lays a trail of points behind each wingtip.
//   The pass draws each pair of points as a soft tube, lit by the sun, cut by the world's depth.
// - Motion blur (psblur): the frame smeared along the camera's motion of each pixel (its place now and on last frame's
//   camera, from the depth). What is close to the camera (the plane it follows) stays sharp.
// - Bloom (psbright, psdown, psup): the frame at half size, then halved five times with bright parts kept, and added
//   back up; lens flare (pscomposite): ghosts, a halo and a glare on the sun when it is in view, as much as clouds and
//   the ground leave of it; god rays (psrays): the bright sky around the sun streaked toward it, so clouds, smoke and
//   terrain cast shafts of light; auto exposure (psexpose): the frame's mean brightness eased toward a key.
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace gpu {

// a unit in the world this frame, for the contrails
struct Craft {
    uint32_t id = 0;            // the same each frame for the same unit
    float pos[3] = {};          // its place
    float axes[3][3] = {};      // its own axes when axes_ok: forward, along the wings, up (unit length; the signs of
                                // the wings and up not known)
    bool axes_ok = false;
    float size = 0;             // across its box, 0 when not known
};
// fills out with up to max units; set by the game (src/common/aircraft.cpp)
using CraftSource = std::function<size_t(Craft* out, size_t max)>;
extern CraftSource g_craft_source;
// the game's own clock in seconds (set by the game, src/common/frame_rate.cpp), for the frame generation report:
// whether the game runs at real time; empty when unknown
using GameClock = std::function<double()>;
extern GameClock g_game_clock;

// The game's light glows (coronas: lamps, runway and navigation lights, strobes) as lights on the world around them
// (the effect lights, docs/MODERN_RENDERER.md). The game (src/common/glow_lights.cpp) adds each glow as it draws it,
// already faded by distance and by how much of it its occlusion query saw; the renderer takes them at its effect
// light pass. Any thread.
struct GlowLight {
    float pos[3];  // its place in the world
    float col[3];  // linear light, times its strength now (0 hidden)
    float size;    // across, in world units, before the game's scaling for distance
    uint8_t kind = 0;  // 0 a lamp the game tests for being hidden (its occlusion query), 1 any other glow (beacons,
                       // blinking and running lights)
};
// a glow's light and the draws of its sprite, through the renderer's queue in order with the draws (the game's thread
// runs ahead of them): mode 1 its sprite's draws follow until mode 2, mode 3 the next draw is its sprite; light null
// for a glow that gives none (its draw is still its sprite)
void StreamGlow(uint32_t mode, const GlowLight* light);
// for the log: a glow the game drew (kind as GlowLight's), lit or not, and those since the last take
void NoteGlowSeen(int kind);
void TakeGlowSeen(uint32_t out[2]);

class Contrails {
public:
    static constexpr uint32_t kSegments = 96;  // to the pass, 3 float4 each
    static constexpr float kLife = 0.75f;       // seconds a point of condensation lives, at 100%
    static constexpr float kTrailLife = 1.5f;   // one of the game's own wing trails

    // the settings, 1 is 100%: contrails (the game's wing trails, and condensation in clouds) and vapour (condensation
    // in mist and smoke). A wingtip leaves one trail, whichever of them make it. dynamic: thicker, wider and longer in
    // clouds, mist and smoke, thinned and cut short by the hot dry air of fire and explosions
    struct Tune {
        bool contrails = true, dynamic = false;
        float width = 1, density = 1, length = 1;
        float vapour_width = 1, vapour_density = 1, vapour_length = 1;
    };
    void SetTune(const Tune& t) { tune_ = t; }
    // the game trails its own ribbon from this unit's wingtip (side 0 or 1): the ribbon's end in the frame being drawn.
    // (Taken as it is: the unit's place is the game's newest, a step ahead of the plane drawn)
    void GameTip(uint32_t id, int side, const float end[3], double now) {
        Tip& t = game_tips_[id].side[side & 1];
        for (int k = 0; k < 3; k++) t.end[k] = end[k];
        t.at = now;
    }
    // fires and explosions near: x y z radius strength each, for the next Update
    void SetHot(const float* hot, size_t n) { hot_.assign(hot, hot + n * 5); }
    int GameTrails() const { return game_trails_; }

    // cloud: the clouds' density at each unit (ModernSky::DensityAt), below 0 when not known; null: none known.
    // Vapour trails only in clouds, and for a moment after leaving one.
    // damp (with the wingtip vapour on): at each unit 2 floats, the terrain mist around it (0 to 1) and
    // a reserved zero; null: none. smoke: the frame's smoke proxies, x y z radius each
    void Update(const Craft* c, size_t n, double now, float dt, const float* cloud, const float* damp = nullptr,
                const float* smoke = nullptr, size_t smokes = 0);
    // Wingtip vapour adds local smoke and terrain mist; below 0 off. Sea height never enables vapour.
    void SetTurnVapour(float humid) { turn_vapour_ = humid; }
    int InDamp() const { return in_damp_; }
    int OverSea() const { return over_sea_; }
    int InCloud() const { return in_cloud_; }
    float turn_vapour_ = -1.0f;
    // the pass's tubes, nearest and densest first: p0 r0 | p1 r1 | alpha0 alpha1 age0 age1
    uint32_t Segments(float* out, const float eye[3]) const;
    size_t Tracked() const { return tracks_.size(); }
    float FastestSpeed() const { return fastest_; }
    float HighestG() const { return highest_g_; }
    int Emitting() const { return emitting_; }
    // for the log: where the wings' roll comes from
    const char* WingSource() const { return with_axes_ ? "the planes' own axes" : "from the flight (axes not found yet)"; }
    // the followed units flying (over 20 units/s): place, flight direction, speed; for the exhaust haze
    struct Flyer {
        float pos[3], dir[3], speed;
    };
    size_t Flyers(Flyer* out, size_t max) const;

private:
    struct Point {
        float p[3];
        double t;
        float a;
        float water = 0;  // water vapour (low over the sea) rather than a cloud's
        float life = kLife, wide = 1;
    };
    struct Tip {
        float end[3] = {};
        double at = -1e9;
    };
    struct GameTips {
        Tip side[2];
    };
    float HeatAt(const float p[3]) const;
    Tune tune_;
    std::unordered_map<uint32_t, GameTips> game_tips_;
    std::vector<float> hot_;
    int game_trails_ = 0;
    struct Track {
        float pos[3] = {}, vel[3] = {}, acc[3] = {};
        bool have_pos = false, have_vel = false;
        double seen = 0;
        float g = 0, speed = 0, intensity = 0;
        float bank_wing[3] = {};  // the wings from the flight (across the lift), smoothed; zero until known
        float wait = 0;           // seconds since its place last changed (the game moves it on its own frames)
        float wet = 0;            // in a cloud: 1, easing off after it leaves (the air it carries out)
        float water = 0;          // how much of that is the sea's spray and damp, easing as wet does
        double last_emit = 0;
        std::vector<Point> tips[2];
        float tip[2] = {};        // each tip's strength, eased
        Point head[2];            // where each tip is now: its trail reaches the wing between two points
        bool head_on[2] = {};
        float out[2] = {}, back[2] = {};  // where the game's ribbon had its end: out along the wing (0 not known), and behind
    };
    std::unordered_map<uint32_t, Track> tracks_;
    std::vector<std::vector<Point>> orphans_;  // trails of units no longer seen, until they fade
    double now_ = 0;
    bool with_axes_ = false;  // a unit this frame had its own axes
    int in_cloud_ = 0;        // units in a cloud this frame
    int in_damp_ = 0;         // units in smoke or mist this frame
    int over_sea_ = 0;        // units low over the sea this frame
    float fastest_ = 0, highest_g_ = 0;
    int emitting_ = 0;
};

// PassN entries: pscontrail, pshaze, pslightning, psrain, psfocus, psdof, psblur, psbright, psdown, psup, psrays, psexpose,
// pscomposite; constants as D3D12Backend::PostFxApply writes them
//
// - Exhaust haze (pshaze): a short tube of hot air behind each plane near the camera, the frame refracted through it
//   by noise; only what is behind the tube moves.
// - Lightning (pslightning) uses the storm emitter shared with the cloud march. The depth buffer hides the
//   bolt and particles behind the scene and supplies surface normals for the flash.
// - Rain (psrain): surfaces facing up (their facing from the depth) darkened and given a sheen of the sky's colour at
//   grazing angles; three layers of falling streaks, slanted by the camera's motion, each behind what is nearer.
// - Depth of field (psfocus, psdof): the distance at the middle of the screen, eased (1 x 1); in a close-up (under
//   12 units, fully at 8) what is beyond the focus is blurred with a disc of 16 taps. In flight the followed plane
//   is farther, so it never applies.
// - Film looks, grain and vignette: the last step of pscomposite.
extern const char* kPostHlsl;

}  // namespace gpu
