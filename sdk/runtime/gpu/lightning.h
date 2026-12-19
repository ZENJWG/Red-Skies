#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gpu {
// Collect the original storm draws, then start at the frame boundary so the sky
// (drawn first) and the world see exactly the same discharge.
struct Lightning {
    bool pending = false, held = false;
    float anchorX = 0, anchorZ = 0, span = 0;
    float x = 0, z = 0, height = 0, nx = 0, nz = 1;
    float age = 1, energy = 0;
    uint32_t seed = 0;

    void Observe(float cx, float cz, float vertical) {
        pending = true;
        if (vertical > span) {
            span = vertical;
            anchorX = cx;
            anchorZ = cz;
        }
    }

    bool Advance(float dt, const float* eye, const float* forward, float base) {
        age += std::clamp(dt, 0.f, 0.1f);
        const bool start = pending && !held && age > 0.55f;
        held = pending;
        pending = false;
        if (start) {
            seed = (seed * 1664525u + 1013904223u) & 65535u;
            float angle = std::atan2(forward[0], forward[2]) + (float(seed)/65535.f - 0.5f)*1.28f;
            float range = 850.f + float(seed % 701);
            x = eye[0] + std::sin(angle)*range;
            z = eye[2] + std::cos(angle)*range;
            float dist = std::hypot(anchorX-eye[0], anchorZ-eye[2]);
            if (span > 0 && dist > 100 && dist < 6000) {
                x = anchorX;
                z = anchorZ;
                range = dist;
            }
            nx = (x-eye[0])/range;
            nz = (z-eye[2])/range;
            height = std::max(base, 250.f);
            age = 0;
        }
        span = 0;
        // A short return stroke and a softer afterglow on the same channel.
        float delay = 0.095f + float(seed % 55)*0.001f;
        float t = age-delay;
        energy = age >= 0.46f ? 0.f : std::exp(-age*24.f) +
            (t > 0 ? 0.48f*(1.f-std::exp(-t*160.f))*std::exp(-t*16.f) : 0.f);
        return start;
    }
};
} // namespace gpu
