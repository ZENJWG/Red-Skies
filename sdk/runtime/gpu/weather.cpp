#include "gpu/weather.h"

#include <algorithm>
#include <cmath>

#include "app/app.h"

namespace gpu {

namespace {

float Lum(const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; }
float Sat(const float* c) {
    float hi = std::max({c[0], c[1], c[2]}), lo = std::min({c[0], c[1], c[2]});
    return hi > 1e-4f ? (hi - lo) / hi : 0.0f;
}
float Smooth(float a, float b, float x) {
    float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
void Rgb565(uint16_t v, float* o) {
    o[0] = float((v >> 11) & 31) / 31.0f;
    o[1] = float((v >> 5) & 63) / 63.0f;
    o[2] = float(v & 31) / 31.0f;
}

}  // namespace

SkyStats ComputeSkyStats(Host host, const std::vector<uint8_t>& px, uint32_t w, uint32_t h) {
    SkyStats s;
    if (!w || !h) return s;
    double sum[SkyStats::kBands][3] = {}, n[SkyStats::kBands] = {};
    double l1 = 0, l2 = 0, ln = 0;
    auto add = [&](uint32_t y, const float* c) {
        int b = std::min(int(uint64_t(y) * SkyStats::kBands / h), SkyStats::kBands - 1);
        for (int k = 0; k < 3; k++) sum[b][k] += c[k];
        n[b] += 1;
        if (y * 4 < h * 3) {
            double l = Lum(c);
            l1 += l;
            l2 += l * l;
            ln += 1;
        }
    };
    if (host == Host::BGRA8) {
        if (px.size() < size_t(w) * h * 4) return s;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x += 2) {  // every other texel is plenty
                const uint8_t* p = &px[(size_t(y) * w + x) * 4];
                float c[3] = {p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f};
                add(y, c);
            }
    } else if (host == Host::BC1 || host == Host::BC2 || host == Host::BC3) {
        size_t block = host == Host::BC1 ? 8 : 16, colour = host == Host::BC1 ? 0 : 8;
        uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
        if (px.size() < size_t(bw) * bh * block) return s;
        for (uint32_t by = 0; by < bh; by++)
            for (uint32_t bx = 0; bx < bw; bx++) {
                const uint8_t* p = &px[(size_t(by) * bw + bx) * block + colour];
                float c0[3], c1[3], c[3];
                Rgb565(uint16_t(p[0] | p[1] << 8), c0);
                Rgb565(uint16_t(p[2] | p[3] << 8), c1);
                for (int k = 0; k < 3; k++) c[k] = 0.5f * (c0[k] + c1[k]);
                add(std::min(by * 4 + 2, h - 1), c);
            }
    } else {
        return s;
    }
    double all[3] = {}, total = 0;
    for (int b = 0; b < SkyStats::kBands; b++) {
        if (!n[b]) continue;
        for (int k = 0; k < 3; k++) {
            s.band[b][k] = float(sum[b][k] / n[b]);
            all[k] += sum[b][k];
        }
        total += n[b];
    }
    if (!total || !ln) return s;
    for (int k = 0; k < 3; k++) s.mean[k] = float(all[k] / total);
    s.lum = Lum(s.mean);
    double m = l1 / ln;
    s.lum_sd = float(std::sqrt(std::max(0.0, l2 / ln - m * m)));
    s.ok = true;
    return s;
}

Weather WeatherFromSky(const SkyStats& s) {
    const app::Settings& set = app::Get();
    Weather w;
    w.coverage = float(set.cloud_coverage) / 100.0f;
    w.wind = float(set.water_wind);
    if (!s.ok || set.weather != "auto") return w;
    w.have = true;
    constexpr int top = 0, bottom = SkyStats::kBands - 1;
    for (int k = 0; k < 3; k++) {
        w.zenith[k] = 0.5f * (s.band[top][k] + s.band[top + 1][k]);
        w.horizon[k] = 0.5f * (s.band[bottom][k] + s.band[bottom - 1][k]);
    }
    float lz = Lum(w.zenith);
    w.night = Smooth(0.28f, 0.08f, std::max(lz, s.lum));
    float red = Smooth(0.02f, 0.2f, w.zenith[0] - w.zenith[2]);
    // a painted sky's cloud is bright streaks on blue: the spread of its brightness (0.03 a clear panorama, 0.1 and up
    // one well clouded)
    float broken = Smooth(0.03f, 0.12f, s.lum_sd);
    w.overcast = (1 - Smooth(0.08f, 0.22f, Sat(w.zenith))) * Smooth(0.12f, 0.3f, s.lum) * (1 - broken);
    w.match = std::clamp(0.4f + 0.6f * std::max({w.night, red, w.overcast}), 0.0f, 1.0f);
    w.coverage = std::clamp(w.coverage * (0.7f + 0.7f * broken) + 0.4f * w.overcast, 0.0f, 0.95f);
    w.wind = std::clamp(w.wind * (1.0f + 1.2f * w.overcast + 0.3f * broken), 1.0f, 30.0f);
    return w;
}

void BlendWeather(Weather& a, const Weather& b, float t) {
    if (!a.have || !b.have) {
        a = b;
        return;
    }
    auto mix = [&](float& x, float y) { x += (y - x) * t; };
    for (int k = 0; k < 3; k++) {
        mix(a.zenith[k], b.zenith[k]);
        mix(a.horizon[k], b.horizon[k]);
    }
    mix(a.match, b.match);
    mix(a.night, b.night);
    mix(a.overcast, b.overcast);
    mix(a.coverage, b.coverage);
    mix(a.wind, b.wind);
}

}  // namespace gpu
