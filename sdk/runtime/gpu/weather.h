#pragma once
// The level's weather, read from its own sky: each Crimson Skies level paints its sky in a panorama texture (1024 x 256,
// its top row overhead, its bottom row the horizon): a clear day, dusk over the sea, night over Chicago, the red sky
// of a volcano, an overcast storm. The modern sky, clouds and water follow it (docs/MODERN_RENDERER.md, Level
// weather): the sky takes on the panorama's colours as far as it strays from a clear day, its clouds and the sea's
// wind grow with how overcast and stormy it is, and a dark one brings out the stars
#include <cstdint>
#include <vector>

#include "gpu/texture.h"

namespace gpu {

// a texture's colours by horizontal band, display values 0 to 1
struct SkyStats {
    static constexpr int kBands = 8;
    bool ok = false;
    float band[kBands][3] = {};  // mean colour of each band, top first
    float mean[3] = {};
    float lum = 0;     // mean luminance
    float lum_sd = 0;  // its spread over the top three quarters: broken cloud is bright on blue
};

// level 0 of a texture decoded for upload (BGRA8, or BC1 to BC3 by their blocks' end colours)
SkyStats ComputeSkyStats(Host host, const std::vector<uint8_t>& px, uint32_t w, uint32_t h);

struct Weather {
    bool have = false;
    float zenith[3] = {0.35f, 0.5f, 0.75f}, horizon[3] = {0.75f, 0.7f, 0.65f};  // the level's sky, display values
    float match = 0;     // how much of the modern sky's colour is the level's, 0 to 1
    float night = 0;     // how dark the level's sky is, 0 to 1: dims the sun's light on the clouds, shows the stars
    float overcast = 0;  // grey and even, 0 to 1
    float coverage = 0;  // cloud cover 0 to 1
    float wind = 0;      // the sea's wind, m/s
};

// what the level's sky says, under the settings: weather "auto" (else the settings' coverage and wind as they are)
Weather WeatherFromSky(const SkyStats& s);
// t of the way from a to b: levels change at a load, the eye should not see a jump mid flight
void BlendWeather(Weather& a, const Weather& b, float t);

}  // namespace gpu
