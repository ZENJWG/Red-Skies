#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gpu::upscale_resolution {
struct Size { uint32_t w, h; };
inline Size Fit(uint32_t width, uint32_t height, float aspect) {
    const double a = std::clamp(double(aspect), .2, 8.0);
    const double w = std::min(double(width), double(height) * a);
    return {uint32_t(std::max(1l, std::lround(w))), uint32_t(std::max(1l, std::lround(w / a)))};
}
inline Size Generic(Size output, float ratio) {
    return {uint32_t(std::max(1l, std::lround(output.w / ratio))),
            uint32_t(std::max(1l, std::lround(output.h / ratio)))};
}
inline double PixelPercent(Size render, Size output) {
    return 100.0 * double(render.w) * render.h / (double(output.w) * output.h);
}
} // namespace gpu::upscale_resolution
