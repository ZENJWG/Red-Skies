#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace gpu {
// Absolute luminance in nits; 0 peak selects the current monitor. Keep the
// effective paper white below the selected peak even for hand-edited settings.
struct HdrCalibration {
    float paper = 300, peak = 1000, highlights = 0.6f;
    bool operator==(const HdrCalibration&) const = default;
    float ContentPeak() const { return paper + (peak - paper) * highlights; }
    std::array<float, 8> Constants(bool overlay = false) const {
        return {paper, peak, highlights, 0.55f, overlay ? 1.0f : 0.0f, 0, 0, 0};
    }
};
inline HdrCalibration ResolveHdr(uint32_t paper, uint32_t peak, uint32_t highlights, float display_peak) {
    const float detected = std::isfinite(display_peak) && display_peak >= 80 ? display_peak : 1000.0f;
    const float limit = std::clamp(peak ? float(peak) : detected, 80.0f, 10000.0f);
    return {std::min(float(std::clamp(paper, 80u, 500u)), limit), limit,
            float(std::min(highlights, 100u)) / 100.0f};
}
} // namespace gpu
