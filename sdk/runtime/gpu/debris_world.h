#pragma once
#include "gpu/airflow.h"
#include <memory>
#include <mutex>
#include <vector>

namespace gpu {
struct Craft;
namespace shards {
struct Vec {
    float x=0,y=0,z=0;
    Vec operator+(Vec a) const { return {x+a.x,y+a.y,z+a.z}; }
    Vec operator-(Vec a) const { return {x-a.x,y-a.y,z-a.z}; }
    Vec operator*(float s) const { return {x*s,y*s,z*s}; }
};
inline Vec Read(const float* a) { return {a[0],a[1],a[2]}; }
inline float Dot(Vec a,Vec b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
struct Bounds { Vec lo,hi; };
struct Blocks { std::once_flag ready; std::vector<Bounds> boxes; };
struct Mesh {
    Bounds box;
    std::shared_ptr<const void> owner;
    const float* vertices;
    const std::vector<uint32_t>* indices;
    std::shared_ptr<Blocks> blocks;
    bool moving;
    Vec velocity;
};
struct Mover { uint32_t id; Vec pos,velocity; float radius; };
struct Scene {
    std::vector<Mesh> meshes;
    std::vector<Mover> movers;
    airflow::Volume air{};
    Vec wind;
    bool sea=false;
    double time=0;
    uint64_t frame=0;
};
void Publish(std::shared_ptr<Scene> scene, const Craft* craft, size_t count);
Vec Eject(Vec p,Vec v);
bool Sea();  // the last published snapshot has open water at height 0
// no surface of the world's meshes (land, a rock, a ship's deck) at p or above the sea under it: where the sea is,
// a hit at p is in the water. True when the snapshot holds no meshes (nothing in flight: none were pinned)
bool OpenWater(Vec p);
// a piece moved within the last few seconds: the next snapshot needs the world's meshes
bool Busy(uint64_t frame);
// the wind at p: the level's, and the planes' wakes in the air volume (their downwash, swirl and pull)
Vec AirFlow(const airflow::Volume& air,Vec wind,Vec p);
enum class Kind { Casing, Fragment, Spark };
// Sweep a single simulation step. True means we replaced the native trajectory.
bool Step(Vec from,Vec& to,Vec& velocity,float dt,Kind kind,uint32_t id=0);
struct Impact { Vec pos; float strength; };
std::vector<Impact> TakeImpacts();
} // namespace shards
} // namespace gpu
