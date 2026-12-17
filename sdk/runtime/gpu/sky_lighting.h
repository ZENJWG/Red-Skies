#pragma once
#include <algorithm>
#include <cmath>
#include "water_lighting.h"

namespace gpu {
struct SkyLightingPolicy { float night, direct, ambientFloor; };
// Keep the same time-of-day classification as V4 water. Unlike water, cloud
// tops can still receive sunlight in overcast weather, so do not attenuate by cover.
inline SkyLightingPolicy EvaluateSkyLighting(float sunY, float guestSun, float guestAmbient, float skyNight) {
    const auto w = EvaluateWaterLighting(sunY, guestSun, guestAmbient, skyNight, 0.0f, 0.0f);
    const float day = 1.0f - w.night;
    const float source = WaterSmooth(0.015f, 0.65f, guestSun);
    // Retain twilight scattering just below the horizon; the atmospheric planet test
    // handles whether direct rays reach any particular cloud altitude.
    const float direct = 22.0f * source * day * day * WaterSmooth(-0.18f, 0.02f, sunY);
    const float floor = (0.002f + 0.018f * std::clamp(guestAmbient, 0.0f, 1.0f)) * w.night;
    return {w.night, direct, floor};
}
}
