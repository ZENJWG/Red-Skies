#pragma once
// Water thrown up by what moves low and fast over the sea, and water on the camera's lens (docs/MODERN_RENDERER.md,
// "Spray and lens water").
//
// Spray: the world's draws each frame give boxes in world space; boxes near one another are one object, matched to
// last frame's objects for a velocity. An object fast and close enough to the sea leaves a trail of points on the
// water; each pair of points is a plume (kSprayHlsl) whose height, width and density follow its age: thrown up behind
// the object, highest about a second later, falling and spreading as mist. The closer and faster, the stronger: a
// plane skimming the waves throws a rooster tail up over itself, one a few metres higher only stirs mist and ripples
// under it. The same trail, where it touches the water, is foam and ripples on the modern sea (ModernWater wakes).
//
// Lens water (kLensHlsl): replaces the game's water_droplet draws (a bump map refracting a copy of the screen) with
// beads that refract and flip the view behind them (around 150 on a soaked lens, not thousands; each its own shape: turned, stretched, a
// wobbling outline, sag, lens strength and slide), streaks the airflow drags outward from the centre faster with
// speed, and a sheet of water right after a splash that breaks up into beads; it dries over seconds, faster at speed.
#include <cstdint>
#include <vector>

namespace gpu {

class Spray {
public:
    static constexpr uint32_t kSegments = 48;  // plumes to the spray pass, 3 float4 each
    static constexpr uint32_t kWakes = 24;     // trail pieces to the water, 2 float4 each
    static constexpr float kLife = 3.0f;       // seconds a trail point lives

    // a world draw this frame: its box in world space
    void AddDraw(const float lo[3], const float hi[3]);
    // at the present: this frame's boxes as objects, matched to last frame's, trails moved on
    void EndFrame(double seconds, float dt, float sea_level, float strength);
    // the spray pass's plumes, strongest first: x0 z0 x1 z1 | age0 age1 strength size | dir x, dir z, speed, clearance
    uint32_t Segments(float* out) const;
    // the water's wakes: x0 z0 x1 z1 | age0 age1 strength width
    uint32_t Wakes(float* out) const;
    // spray around the eye this frame, 0 to 1: water on the lens
    float AtEye(const float eye[3]) const;
    size_t Objects() const { return objects_.size(); }
    size_t Trails() const;
    float Strongest() const { return strongest_; }

private:
    struct Box {
        float lo[3], hi[3];
    };
    struct Point {
        float x, z;
        double t;
        float strength, size, clearance, speed, dx, dz;
    };
    struct Object {
        float pos[3], vel[3], lo[3], hi[3];
        float size = 0;
        int missing = 0;
        bool seen = false;
        uint32_t id = 0;
        std::vector<Point> trail;
    };
    struct Piece {
        const Point* a;
        const Point* b;
        float weight;
    };
    void Pieces(std::vector<Piece>& out, double now) const;
    std::vector<Box> boxes_;
    std::vector<Object> objects_;
    std::vector<std::vector<Point>> orphans_;  // trails of objects no longer seen, until they fade
    double now_ = 0;
    float sea_ = 0;
    float strongest_ = 0;
    uint32_t next_id_ = 1;
};

extern const char* kSprayHlsl;  // PassN: t0 scene colour, t1 depth, t2 plumes; constants as SprayApply writes them
extern const char* kLensHlsl;   // PassN: t0 scene colour; constants as LensApply writes them
// The boost (kBoostHlsl): replaces the game's shimmer.psh quad (stage 0 a bump map, stage 1 texbem into a 256x256 copy
// of the screen, stage 2 its shape; texture modes 0x4C1) laid over a boosting plane, whose copy stretched over a
// full resolution frame smeared into blocks. In its place, at the output's resolution: heat haze over the quad's
// area (an ellipse, the vertex alpha as its strength), refracting the frame itself; and for the player's own plane
// (a quad around the screen's middle) a radial speed blur toward the edges
extern const char* kBoostHlsl;  // PassN: t0 scene colour; constants as BoostApply writes them

}  // namespace gpu
