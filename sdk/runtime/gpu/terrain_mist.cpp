// The terrain mist's height field (terrain_mist.h): the static world's triangles drawn from above into a grid, each
// cell keeping the highest point over it, then smoothed so a building or a lamp post does not stand out like a peak.
#include "gpu/terrain_mist.h"

#include <algorithm>
#include <cmath>

namespace gpu {

MistField BuildMistField(const std::vector<float>& tris, float cx, float cz, float cell) {
    constexpr int N = MistField::kN;
    MistField f;
    f.cell = cell;
    // whole cells, so a field made a little further on lines up with the last
    f.x0 = std::floor(cx / cell) * cell - cell * N / 2;
    f.z0 = std::floor(cz / cell) * cell - cell * N / 2;
    std::vector<float> raw(size_t(N) * N, -1e9f);
    const float inv = 1.0f / cell;
    for (size_t t = 0; t + 8 < tris.size(); t += 9) {
        const float* a = &tris[t];
        const float* b = a + 3;
        const float* c = a + 6;
        // in cells, cell centres at whole numbers + 0.5
        float ax = (a[0] - f.x0) * inv, az = (a[2] - f.z0) * inv;
        float bx = (b[0] - f.x0) * inv, bz = (b[2] - f.z0) * inv;
        float cxx = (c[0] - f.x0) * inv, czz = (c[2] - f.z0) * inv;
        int x0 = std::max(0, int(std::floor(std::min({ax, bx, cxx}))));
        int x1 = std::min(N - 1, int(std::floor(std::max({ax, bx, cxx}))));
        int z0 = std::max(0, int(std::floor(std::min({az, bz, czz}))));
        int z1 = std::min(N - 1, int(std::floor(std::max({az, bz, czz}))));
        if (x0 > x1 || z0 > z1) continue;
        float hi = std::max({a[1], b[1], c[1]});
        if (x0 == x1 && z0 == z1) {  // smaller than a cell: its highest point
            float& r = raw[size_t(z0) * N + x0];
            r = std::max(r, hi);
            f.triangles++;
            continue;
        }
        float den = (bz - czz) * (ax - cxx) + (cxx - bx) * (az - czz);
        bool flat = std::fabs(den) < 1e-6f;  // edge on from above (a wall): its top along its cells
        for (int z = z0; z <= z1; z++)
            for (int x = x0; x <= x1; x++) {
                float px = x + 0.5f, pz = z + 0.5f, y;
                if (flat) {
                    y = hi;
                } else {
                    float wa = ((bz - czz) * (px - cxx) + (cxx - bx) * (pz - czz)) / den;
                    float wb = ((czz - az) * (px - cxx) + (ax - cxx) * (pz - czz)) / den;
                    float wc = 1 - wa - wb;
                    const float e = -0.02f;  // a little over the edges: no cracks between triangles
                    if (wa < e || wb < e || wc < e) continue;
                    y = wa * a[1] + wb * b[1] + wc * c[1];
                }
                float& r = raw[size_t(z) * N + x];
                r = std::max(r, y);
            }
        f.triangles++;
    }
    // nothing drawn over a cell: the sea (0)
    for (float& r : raw)
        if (r < -1e8f) r = 0;
    for (float& r : raw) r = std::max(r, 0.0f);  // below the sea: the sea
    // smoothed: a 5 x 5 binomial blur, twice (about 2 cells), so the mist follows the land's shape, not each roof
    auto blur = [&](std::vector<float>& v) {
        static const float k[5] = {1 / 16.0f, 4 / 16.0f, 6 / 16.0f, 4 / 16.0f, 1 / 16.0f};
        std::vector<float> t(v.size());
        for (int z = 0; z < N; z++)
            for (int x = 0; x < N; x++) {
                float s = 0;
                for (int i = -2; i <= 2; i++) s += k[i + 2] * v[size_t(z) * N + std::clamp(x + i, 0, N - 1)];
                t[size_t(z) * N + x] = s;
            }
        for (int z = 0; z < N; z++)
            for (int x = 0; x < N; x++) {
                float s = 0;
                for (int i = -2; i <= 2; i++) s += k[i + 2] * t[size_t(std::clamp(z + i, 0, N - 1)) * N + x];
                v[size_t(z) * N + x] = s;
            }
    };
    std::vector<float> h = raw;
    blur(h);
    blur(h);
    // what is around each cell: the mean over 17 x 17 cells (about 400 units), from a summed area table
    std::vector<double> sat(size_t(N + 1) * (N + 1), 0.0);
    for (int z = 0; z < N; z++)
        for (int x = 0; x < N; x++)
            sat[size_t(z + 1) * (N + 1) + x + 1] = h[size_t(z) * N + x] + sat[size_t(z) * (N + 1) + x + 1] +
                                                   sat[size_t(z + 1) * (N + 1) + x] - sat[size_t(z) * (N + 1) + x];
    f.hmax = 0;
    for (float v : h) f.hmax = std::max(f.hmax, v);
    f.rg.resize(size_t(N) * N * 2);
    const int R = 8;
    for (int z = 0; z < N; z++)
        for (int x = 0; x < N; x++) {
            int xa = std::max(0, x - R), xb = std::min(N, x + R + 1), za = std::max(0, z - R), zb = std::min(N, z + R + 1);
            double sum = sat[size_t(zb) * (N + 1) + xb] - sat[size_t(za) * (N + 1) + xb] - sat[size_t(zb) * (N + 1) + xa] +
                         sat[size_t(za) * (N + 1) + xa];
            float mean = float(sum / double((xb - xa) * (zb - za)));
            float hv = h[size_t(z) * N + x];
            // standing out: above what is around it, and high in this level's terms
            float prom = std::clamp((hv - mean) / 40.0f, 0.0f, 1.0f);
            float elev = f.hmax > 1 ? std::clamp(hv / f.hmax, 0.0f, 1.0f) : 0.0f;
            f.rg[(size_t(z) * N + x) * 2] = hv;
            f.rg[(size_t(z) * N + x) * 2 + 1] = std::max(prom, elev * elev * 0.8f);
        }
    return f;
}

}  // namespace gpu
