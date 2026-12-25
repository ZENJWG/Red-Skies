#include "gpu/particle_sdf.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gpu {

namespace {

struct V3 { float x, y, z; };
V3 Sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 Add(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 Mul(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// the closest point of triangle abc to p (Ericson, Real-Time Collision Detection 5.1.5), its squared distance
float Dist2(V3 p, V3 a, V3 b, V3 c) {
    const V3 ab = Sub(b, a), ac = Sub(c, a), ap = Sub(p, a);
    const float d1 = Dot(ab, ap), d2 = Dot(ac, ap);
    V3 q;
    if (d1 <= 0 && d2 <= 0) q = a;
    else {
        const V3 bp = Sub(p, b);
        const float d3 = Dot(ab, bp), d4 = Dot(ac, bp);
        if (d3 >= 0 && d4 <= d3) q = b;
        else {
            const float vc = d1 * d4 - d3 * d2;
            if (vc <= 0 && d1 >= 0 && d3 <= 0) q = Add(a, Mul(ab, d1 / (d1 - d3)));
            else {
                const V3 cp = Sub(p, c);
                const float d5 = Dot(ab, cp), d6 = Dot(ac, cp);
                if (d6 >= 0 && d5 <= d6) q = c;
                else {
                    const float vb = d5 * d2 - d1 * d6;
                    if (vb <= 0 && d2 >= 0 && d6 <= 0) q = Add(a, Mul(ac, d2 / (d2 - d6)));
                    else {
                        const float va = d3 * d6 - d5 * d4;
                        if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0)
                            q = Add(b, Mul(Sub(c, b), (d4 - d3) / ((d4 - d3) + (d5 - d6))));
                        else {
                            const float den = 1.0f / (va + vb + vc);
                            q = Add(a, Add(Mul(ab, vb * den), Mul(ac, vc * den)));
                        }
                    }
                }
            }
        }
    }
    const V3 d = Sub(p, q);
    return Dot(d, d);
}

uint16_t Half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int32_t e = int32_t((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return uint16_t(sign);  // (tiny: 0)
    if (e >= 31) return uint16_t(sign | 0x7BFFu);  // (huge: the largest half)
    return uint16_t(sign | uint32_t(e) << 10 | (m + 0x1000u) >> 13);
}

}  // namespace

ParticleSdf::ParticleSdf() { worker_ = std::thread([this] { Run(); }); }

ParticleSdf::~ParticleSdf() {
    {
        std::lock_guard l(mu_);
        quit_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool ParticleSdf::Wanted(const float eye[3], double now) const {
    std::lock_guard l(mu_);
    if (busy_) return false;
    const float dx = eye[0] - last_eye_[0], dy = eye[1] - last_eye_[1], dz = eye[2] - last_eye_[2];
    // moved a quarter of the grid's width, or a fifth of its height; else every 4 s (more of the world kept by then)
    return dx * dx + dz * dz > 80.0f * 80.0f || std::abs(dy) > 24.0f || now - last_time_ > 4.0;
}

void ParticleSdf::Build(std::vector<float>&& tris, const float eye[3], double now) {
    {
        std::lock_guard l(mu_);
        if (busy_) return;
        busy_ = true;
        tris_ = std::move(tris);
        std::memcpy(eye_, eye, 12);
        std::memcpy(last_eye_, eye, 12);
        last_time_ = now;
    }
    cv_.notify_all();
}

bool ParticleSdf::Take(std::vector<uint16_t>& cells, float origin[3]) {
    std::lock_guard l(mu_);
    if (!done_) return false;
    done_ = false;
    cells.swap(cells_);
    std::memcpy(origin, origin_, 12);
    return true;
}

void ParticleSdf::Reset() {
    std::lock_guard l(mu_);
    done_ = false;
    last_eye_[0] = last_eye_[1] = last_eye_[2] = 1e9f;
    last_time_ = -1e9;
}

void ParticleSdf::Run() {
    for (;;) {
        std::vector<float> tris;
        float eye[3];
        {
            std::unique_lock l(mu_);
            cv_.wait(l, [&] { return quit_.load() || busy_; });
            if (quit_) return;
            tris.swap(tris_);
            std::memcpy(eye, eye_, 12);
        }
        // the grid round the camera; its height from the ground below the camera when that is far down (a plane high
        // over land: the ground's debris is what falls there), else round the camera
        const float wx = kNx * kCell, wy = kNy * kCell, wz = kNz * kCell;
        float ground = -1e30f;
        for (size_t i = 0; i + 8 < tris.size(); i += 9) {
            for (int k = 0; k < 3; k++) {
                const float* v = &tris[i + k * 3];
                if (std::abs(v[0] - eye[0]) < 60 && std::abs(v[2] - eye[2]) < 60 && v[1] < eye[1]) ground = std::max(ground, v[1]);
            }
        }
        float o[3];
        o[0] = std::floor((eye[0] - wx * 0.5f) / kCell) * kCell;
        o[2] = std::floor((eye[2] - wz * 0.5f) / kCell) * kCell;
        const float low = ground > -1e29f && eye[1] - ground > wy * 0.75f ? ground - 15.0f : eye[1] - wy * 0.5f;
        o[1] = std::floor(low / kCell) * kCell;
        const float band = kBand * kCell;
        std::vector<float> d(size_t(kNx) * kNy * kNz, band * band);
        // each triangle's distance to the cells within the band of it
        for (size_t i = 0; i + 8 < tris.size(); i += 9) {
            const V3 a{tris[i], tris[i + 1], tris[i + 2]}, b{tris[i + 3], tris[i + 4], tris[i + 5]},
                c{tris[i + 6], tris[i + 7], tris[i + 8]};
            const float lo[3] = {std::min({a.x, b.x, c.x}) - band, std::min({a.y, b.y, c.y}) - band,
                                 std::min({a.z, b.z, c.z}) - band};
            const float hi[3] = {std::max({a.x, b.x, c.x}) + band, std::max({a.y, b.y, c.y}) + band,
                                 std::max({a.z, b.z, c.z}) + band};
            const int n[3] = {int(kNx), int(kNy), int(kNz)};
            int i0[3], i1[3];
            bool out = false;
            for (int k = 0; k < 3; k++) {
                i0[k] = std::max(0, int(std::ceil((lo[k] - o[k]) / kCell - 0.5f)));
                i1[k] = std::min(n[k] - 1, int(std::floor((hi[k] - o[k]) / kCell - 0.5f)));
                out = out || i0[k] > i1[k];
            }
            if (out) continue;
            // (a huge triangle (the sea's floor, a far plane) over most of the grid: its cells still within the band)
            for (int z = i0[2]; z <= i1[2]; z++)
                for (int y = i0[1]; y <= i1[1]; y++) {
                    float* row = &d[(size_t(z) * kNy + size_t(y)) * kNx];
                    for (int x = i0[0]; x <= i1[0]; x++) {
                        const V3 p{o[0] + (float(x) + 0.5f) * kCell, o[1] + (float(y) + 0.5f) * kCell,
                                   o[2] + (float(z) + 0.5f) * kCell};
                        const float q = Dist2(p, a, b, c);
                        if (q < row[x]) row[x] = q;
                    }
                }
            if (quit_.load(std::memory_order_relaxed)) return;
        }
        std::vector<uint16_t> cells(d.size());
        for (size_t k = 0; k < d.size(); k++) cells[k] = Half(std::sqrt(d[k]));
        std::lock_guard l(mu_);
        cells_.swap(cells);
        std::memcpy(origin_, o, 12);
        done_ = true;
        busy_ = false;
    }
}

}  // namespace gpu
