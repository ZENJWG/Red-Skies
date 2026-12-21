// The level's own wind for the renderer's (gpu/wind.h): the Weather entity in the world's object list
// ([[0x3219C8]+0x104]+0x8D8, as aircraft.cpp reads it), found by its vtable while the game counts one or more
// (0x32166C, raised by its constructor 0xB7900 and lowered by its destructor 0xB7830). Its fields are those the
// entity's loader (0xB79E0) reads from the level: see gpu/wind.h.
#include "level_wind.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>

#include "core/log.h"
#include "gpu/wind.h"
#include "kernel/memory.h"

namespace level_wind {
namespace {

constexpr uint32_t kGame = 0x3219C8;
constexpr uint32_t kWeatherVtable = 0x29C7A8;
constexpr uint32_t kWeatherCount = 0x32166C;

bool Readable(uint32_t va, uint32_t n) { return va >= 0x10000 && mem::IsCommitted(va) && mem::IsCommitted(va + n - 1); }
bool Read32(uint32_t va, uint32_t& out) {
    if (!Readable(va, 4)) return false;
    std::memcpy(&out, mem::Base() + va, 4);
    return true;
}
float ReadF(uint32_t va) {
    float f = 0;
    if (Readable(va, 4)) std::memcpy(&f, mem::Base() + va, 4);
    return std::isfinite(f) ? f : 0.0f;
}
// a VC7 std::string: its text inline at +4 below 16 characters of capacity (+0x18), else at the pointer there
std::string ReadString(uint32_t s) {
    uint32_t cap = 0, size = 0, text = s + 4;
    if (!Read32(s + 0x18, cap) || !Read32(s + 0x14, size) || size > 64) return {};
    if (cap >= 16 && !Read32(s + 4, text)) return {};
    if (!Readable(text, size ? size : 1)) return {};
    return std::string(reinterpret_cast<const char*>(mem::Base() + text), size);
}

uint32_t g_weather = 0;  // the Weather entity last found
std::string g_reported;

uint32_t FindWeather() {
    uint32_t count = 0;
    if (!Read32(kWeatherCount, count) || count == 0 || count > 16) return 0;
    uint32_t vt = 0;
    if (g_weather && Read32(g_weather, vt) && vt == kWeatherVtable) return g_weather;
    uint32_t game, world, list, n;
    if (!Read32(kGame, game) || !Read32(game + 0x104, world) || !Read32(world + 0x8D8, list) ||
        !Read32(list + 0x8004, n) || n > 0x1FFF || !Readable(list + 4, n * 4))
        return 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t obj;
        std::memcpy(&obj, mem::Base() + list + 4 + i * 4, 4);
        if (Read32(obj, vt) && vt == kWeatherVtable && Readable(obj, 0x184)) return obj;
    }
    return 0;
}

bool Read(gpu::LevelWind& out) {
    out = {};
    g_weather = FindWeather();
    if (!g_weather) {
        if (!g_reported.empty()) LOGR("level wind: no Weather entity: the level's sky sets the wind");
        g_reported.clear();
        return false;
    }
    const uint32_t w = g_weather;
    out.have = true;
    out.gust_interval[0] = ReadF(w + 0x158), out.gust_interval[1] = ReadF(w + 0x15C);
    out.gust_duration[0] = ReadF(w + 0x160), out.gust_duration[1] = ReadF(w + 0x164);
    out.gust_power[0] = ReadF(w + 0x168), out.gust_power[1] = ReadF(w + 0x16C);
    uint32_t h = 0, v = 0;
    Read32(w + 0x174, h), Read32(w + 0x178, v);
    out.horz_deg = float(int32_t(h)), out.vert_deg = float(int32_t(v));
    out.strength = ReadF(w + 0x17C);
    std::string type = ReadString(w + 0x138);
    for (char& c : type) c = char(std::tolower(static_cast<unsigned char>(c)));
    out.rain = type == "rain";
    char line[256];
    std::snprintf(line, sizeof line,
                  "%s, strength %.2f, angle %.0f (vertical %.0f), gusts every %.1f-%.1f s for %.1f-%.1f s at %.0f-%.0f",
                  type.empty() ? "?" : type.c_str(), out.strength, out.horz_deg, out.vert_deg, out.gust_interval[0],
                  out.gust_interval[1], out.gust_duration[0], out.gust_duration[1], out.gust_power[0], out.gust_power[1]);
    if (g_reported != line) {
        g_reported = line;
        LOGR("level wind: the level's Weather entity: %s", line);
    }
    return true;
}

}  // namespace

void Init() { gpu::g_level_wind = Read; }

}  // namespace level_wind
