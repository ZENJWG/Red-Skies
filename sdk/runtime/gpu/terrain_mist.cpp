// The terrain mist's height field (terrain_mist.h): the static world's triangles drawn from above into a grid, each
// cell keeping the highest point over it, then smoothed so a building or a lamp post does not stand out like a peak.
#include "gpu/terrain_mist.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gpu {

namespace {

// the triangles drawn from above into an N x N grid at (x0, z0): each cell its highest point, -1e9 where none is
template <class F>
void Raster(const std::vector<float>& tris, int N, F& f, std::vector<float>& raw, bool conservativeWalls = false, float sea_cutoff = 4.0f) {
    const float cell = f.cell;
    raw.assign(size_t(N) * N, -1e9f);
    const float inv = 1.0f / cell;
    for (size_t t = 0; t + 8 < tris.size(); t += 9) {
        const float* a = &tris[t];
        const float* b = a + 3;
        const float* c = a + 6;
        if (conservativeWalls && std::min({a[1], b[1], c[1]}) > sea_cutoff) continue;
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
                    // A vertical diagonal wall projects to a line, not its entire bounding rectangle.
                    if (conservativeWalls) {
                        auto segment = [&](float ux, float uz, float vx, float vz) {
                            float dx = vx-ux, dz = vz-uz;
                            float t = std::clamp(((px-ux)*dx+(pz-uz)*dz)/std::max(dx*dx+dz*dz,1e-8f),0.0f,1.0f);
                            float ex = px-ux-t*dx, ez = pz-uz-t*dz;
                            return ex*ex+ez*ez;
                        };
                        if (std::min({segment(ax,az,bx,bz),segment(bx,bz,cxx,czz),segment(cxx,czz,ax,az)}) > 0.51f) continue;
                    }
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
}

}  // namespace

MistField BuildMistField(const std::vector<float>& tris, float cx, float cz, float cell) {
    constexpr int N = MistField::kN;
    MistField f;
    f.cell = cell;
    // whole cells, so a field made a little further on lines up with the last
    f.x0 = std::floor(cx / cell) * cell - cell * N / 2;
    f.z0 = std::floor(cz / cell) * cell - cell * N / 2;
    std::vector<float> raw;
    Raster(tris, N, f, raw);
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

ShoreField BuildShoreField(const std::vector<float>& tris, float cx, float cz, float sea_level, float cell) {
    constexpr int N = ShoreField::kN;
    ShoreField f;
    f.cell = cell;
    f.x0 = std::floor(cx / cell) * cell - cell * N / 2;
    f.z0 = std::floor(cz / cell) * cell - cell * N / 2;
    std::vector<float> raw;
    Raster(tris, N, f, raw, true, sea_level + 4.0f);
    // Label substantial land and smaller obstacles separately. Both are solid, but only
    // substantial land is used to infer missing bathymetry.
    constexpr size_t kMinLand = 12;
    std::vector<uint8_t> land(size_t(N) * N, 0);
    for (size_t i = 0; i < land.size(); i++) land[i] = raw[i] >= sea_level - 0.02f ? 1 : 0;
    {
        std::vector<uint32_t> stack, piece;
        for (size_t i = 0; i < land.size(); i++) {
            if (land[i] != 1) continue;
            piece.clear();
            stack.assign(1, uint32_t(i));
            land[i] = 2;
            while (!stack.empty()) {
                uint32_t c = stack.back();
                stack.pop_back();
                piece.push_back(c);
                int x = int(c % N), z = int(c / N);
                const int nx[4] = {x - 1, x + 1, x, x}, nz[4] = {z, z, z - 1, z + 1};
                for (int k = 0; k < 4; k++) {
                    if (nx[k] < 0 || nx[k] >= N || nz[k] < 0 || nz[k] >= N) continue;
                    size_t n = size_t(nz[k]) * N + nx[k];
                    if (land[n] == 1) {
                        land[n] = 2;
                        stack.push_back(uint32_t(n));
                    }
                }
            }
            uint8_t keep = piece.size() >= kMinLand ? 3 : 4;
            for (uint32_t c : piece) land[c] = keep;
        }
    }
    // the distance to that land, exact (Euclidean: Felzenszwalb and Huttenlocher's squared distance transform, rows
    // then columns), in cells squared: a chamfer distance drew octagons round every island
    constexpr double kFar = 1e12, kInf = 1e20;
    auto distanceField = [&](bool includeSmall, bool toWater = false) {
        std::vector<double> d(size_t(N) * N);
        for (size_t i = 0; i < d.size(); i++) d[i] = (toWater ? land[i] == 0 : (land[i] == 3 || (includeSmall && land[i] == 4))) ? 0.0 : kFar;
        std::vector<double> fv(N), out(N), zv(size_t(N) + 1);
        std::vector<int> v(N);
        auto pass = [&]() {  // the lower envelope of the parabolas (q - p)^2 + fv[p], read back at each q
            int k = 0;
            v[0] = 0;
            zv[0] = -kInf;
            zv[1] = kInf;
            for (int q = 1; q < N; q++) {
                double s = ((fv[q] + double(q) * q) - (fv[v[k]] + double(v[k]) * v[k])) / (2.0 * (q - v[k]));
                while (s <= zv[k]) {
                    k--;
                    s = ((fv[q] + double(q) * q) - (fv[v[k]] + double(v[k]) * v[k])) / (2.0 * (q - v[k]));
                }
                k++;
                v[k] = q;
                zv[k] = s;
                zv[size_t(k) + 1] = kInf;
            }
            k = 0;
            for (int q = 0; q < N; q++) {
                while (zv[size_t(k) + 1] < double(q)) k++;
                double dq = double(q - v[k]);
                out[q] = dq * dq + fv[v[k]];
            }
        };
        for (int z = 0; z < N; z++) {
            for (int x = 0; x < N; x++) fv[x] = d[size_t(z) * N + x];
            pass();
            for (int x = 0; x < N; x++) d[size_t(z) * N + x] = out[x];
        }
        for (int x = 0; x < N; x++) {
            for (int z = 0; z < N; z++) fv[z] = d[size_t(z) * N + x];
            pass();
            for (int z = 0; z < N; z++) d[size_t(z) * N + x] = out[z];
        }
        return d;
    };
    const bool haveLand = std::find(land.begin(),land.end(),uint8_t(3)) != land.end();
    const auto coastDistance = haveLand ? distanceField(false) : std::vector<double>(size_t(N)*N,kFar);
    const bool haveSmall = std::find(land.begin(),land.end(),uint8_t(4)) != land.end();
    // Continue wave phase inland. Keep the obstacle distance unsigned for the flow solver.
    const auto inland = haveLand ? distanceField(false, true) : std::vector<double>{};
    const auto d = haveSmall ? distanceField(true) : coastDistance;
    f.rg.resize(size_t(N) * N * 4);
    for (size_t i = 0; i < d.size(); i++) {
        if (raw[i] < -1e8f) f.empty++;
        else if (d[i] == 0) f.land++;
        else f.seabed++;
        float dist = std::min(float(std::sqrt(d[i])) * cell, 1e5f);
        // Missing seabed: infer the shelf from substantial coastline only. A buoy or rock
        // remains a solid/contact obstacle without creating a fake circular beach around itself.
        float coastDist = std::min(float(std::sqrt(coastDistance[i])) * cell, 1e5f);
        f.rg[i * 4] = raw[i] < -1e8f ? sea_level - std::min(60.0f, 0.25f + coastDist * 0.065f) : raw[i];
        f.rg[i * 4 + 1] = dist;
        f.rg[i * 4 + 2] = land[i] == 3 ? -std::min(24.0f, (float(std::sqrt(inland[i]))-0.5f)*cell)
                                         : std::max(0.0f, coastDist-0.5f*cell);
        f.rg[i * 4 + 3] = raw[i] < -1e8f ? 0.0f : 1.0f;
    }
    return f;
}

}  // namespace gpu
