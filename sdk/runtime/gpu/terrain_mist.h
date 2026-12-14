#pragma once
// Mist and low cloud around the land (docs/MODERN_RENDERER.md, Terrain mist): a height field of the level, made on
// the CPU from the static draws the ray traced scene keeps (RtShadows::StaticTriangles), that the modern sky's overlay
// marches a low volume over. The mist hugs high ground (mountains, rock stacks, ridges) and, at night and in grey
// weather, lies in the valleys; how much follows the level's weather (gpu/weather.h)
#include <cstdint>
#include <vector>

namespace gpu {

struct MistField {
    static constexpr int kN = 256;  // cells a side
    float x0 = 0, z0 = 0;           // the grid's corner (world x, z)
    float cell = 24;                // world units a cell
    float hmax = 0;                 // the highest smoothed ground in it
    uint32_t triangles = 0;         // drawn into it
    // kN x kN x 2, rows along z: the ground's height (smoothed, sea level 0 where nothing is), and how much it
    // stands out from what is around it (0 flat, 1 a peak or a ridge)
    std::vector<float> rg;
};

// the field centred near (cx, cz), from world space triangles (9 floats each)
MistField BuildMistField(const std::vector<float>& tris, float cx, float cz, float cell = 24.0f);

// The sea's shore map, for the modern water's surf: from the same static triangles, finer and not smoothed, fixed to
// the world rather than read from the screen, so the surf does not come and go as the camera turns
struct ShoreField {
    static constexpr int kN = 1024;  // cells a side
    float x0 = 0, z0 = 0;            // the grid's corner (world x, z)
    float cell = 6;                  // world units a cell
    uint32_t triangles = 0;
    uint32_t land = 0, seabed = 0, empty = 0;  // cells over the sea level, under it, with nothing drawn
    // kN x kN x 2, rows along z: the ground's height (the highest point over the cell; where nothing is, a gentle
    // slope down from the nearest land, to 60 under the sea level), and the distance to the nearest land over the sea level, in world units
    std::vector<float> rg;
};
ShoreField BuildShoreField(const std::vector<float>& tris, float cx, float cz, float sea_level, float cell = 6.0f);

}  // namespace gpu
