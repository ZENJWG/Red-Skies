#pragma once
// The Red Skies particles' distance field of the world (docs/MODERN_RENDERER.md, "Particle distance field"): the
// static world's triangles round the camera (the RT scene's kept draws: land, rocks, buildings, ships at anchor) as
// the distance to the nearest surface at each cell of a grid, for the GPU particles to collide with where the frame's
// depth cannot show the surface (off screen, behind the camera, behind what hides it) on a GPU without ray tracing.
// Unsigned, within a band of a few cells of a surface (the rest the band's width). Built on a worker thread from a
// copy of the triangles, a few times a second at most, uploaded by the renderer once made.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace gpu {

class ParticleSdf {
public:
    static constexpr uint32_t kNx = 128, kNy = 48, kNz = 128;  // cells (x, y, z)
    static constexpr float kCell = 2.5f;                       // units a cell: 320 across, 120 high
    static constexpr float kBand = 3.0f;                       // cells: the distances kept (beyond: kBand cells)

    ParticleSdf();
    ~ParticleSdf();
    ParticleSdf(const ParticleSdf&) = delete;
    ParticleSdf& operator=(const ParticleSdf&) = delete;

    // a build wanted round eye: true when one is not running and the last is old or far from here
    bool Wanted(const float eye[3], double now) const;
    // a build of these triangles (9 floats each, world space) round eye; taken (moved) by the worker
    void Build(std::vector<float>&& tris, const float eye[3], double now);
    // the last build done: its distances (half floats, x fastest, then y, then z) and its lowest corner; true once
    bool Take(std::vector<uint16_t>& cells, float origin[3]);
    void Reset();  // a new level: what was made forgotten

private:
    void Run();
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> quit_{false};
    bool busy_ = false, done_ = false;
    std::vector<float> tris_;
    float eye_[3] = {}, last_eye_[3] = {1e9f, 1e9f, 1e9f};
    double last_time_ = -1e9;
    std::vector<uint16_t> cells_;
    float origin_[3] = {};
    std::thread worker_;  // (last: started once the rest is made)
};

}  // namespace gpu
