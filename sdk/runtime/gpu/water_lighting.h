#pragma once
// Portable lighting policy shared by the D3D12 ocean and its regression tests.
#include <algorithm>
#include <cmath>

namespace gpu {
struct WaterLighting {
    float night;
    float direct;
    float ambientScale;
};
inline float WaterSmooth(float a, float b, float x) {
    const float t = std::clamp((x-a)/(b-a), 0.0f, 1.0f);
    return t*t*(3.0f-2.0f*t);
}
inline WaterLighting EvaluateWaterLighting(float sunY, float guestSun, float guestAmbient,
                                           float skyNight, float overcast, float coverage,
                                           float nightOverride = -1.0f) {
    // All inputs except sunY are display-space strengths or weather weights, not HDR radiances.
    const float skyDark = WaterSmooth(0.05f, 0.75f, skyNight);
    const float belowHorizon = 1.0f-WaterSmooth(-0.18f, -0.015f, sunY);
    const float dimRegisters = (1.0f-WaterSmooth(0.08f, 0.36f, guestSun))
                             *(1.0f-WaterSmooth(0.10f, 0.38f, guestAmbient));
    const float night = nightOverride >= 0.0f ? std::clamp(nightOverride,0.0f,1.0f)
                        : std::max({skyDark, belowHorizon, dimRegisters});
    const float daylight = 1.0f-night;
    const float sunVisible = WaterSmooth(-0.025f, 0.09f, sunY);
    // Preserve the original full-brightness clear-day calibration, but don't normalize a dim light into it.
    const float source = WaterSmooth(0.015f, 0.65f, guestSun);
    const float cloud = 1.0f-0.82f*std::clamp(overcast,0.0f,1.0f);
    const float cover = 1.0f-0.20f*WaterSmooth(0.55f, 0.95f, coverage);
    return {night, 22.0f*source*sunVisible*daylight*daylight*daylight*daylight*cloud*cover,
            22.0f*(0.14f+0.86f*daylight)};
}
} // namespace gpu
