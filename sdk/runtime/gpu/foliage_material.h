#pragma once
#include <algorithm>
#include <cstdint>

namespace gpu::foliage {
struct Color { float r, g, b; };
inline Color RGB565(uint16_t c) {
    return {float((c >> 11) & 31) / 31.f, float((c >> 5) & 63) / 63.f, float(c & 31) / 31.f};
}
inline Color BcColor(uint16_t c0, uint16_t c1, uint32_t i, bool bc1) {
    const Color a = RGB565(c0), b = RGB565(c1);
    if (i == 0) return a;
    if (i == 1) return b;
    if (bc1 && c0 <= c1) {
        if (i == 3) return {0,0,0};
        return {(a.r+b.r)*.5f,(a.g+b.g)*.5f,(a.b+b.b)*.5f};
    }
    const float t = i == 2 ? 1.f/3.f : 2.f/3.f;
    return {a.r+(b.r-a.r)*t,a.g+(b.g-a.g)*t,a.b+(b.b-a.b)*t};
}
struct Samples {
    unsigned total = 0, solid = 0, green = 0;
    void Add(bool opaque, float r, float g, float b) {
        ++total;
        if (!opaque) return;
        ++solid;
        // Olive/green leaves, including dark conifers and yellow-green palms. Reject gray, blue and red.
        if (g > .055f && g >= r * .93f && g > b * 1.12f && g - b > .035f) ++green;
    }
    bool IsFoliage() const {
        return total && solid * 20 >= total && solid * 100 <= total * 97 && green * 100 >= solid * 40;
    }
};
inline float Amplitude(unsigned percent, float wind) {
    return 1.15f * float(std::min(percent, 200u)) / 100.f * (.65f + .75f * std::clamp(wind / 12.f, 0.f, 1.f));
}
} // namespace gpu::foliage
