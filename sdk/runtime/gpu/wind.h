#pragma once
// The wind the grass, the moss and the ground cover's painted blades move in (gpu/grass_blades.h): the level's, varied
// as real wind varies.
//
// Crimson Skies has wind of its own: a level may hold a Weather entity (the class at vtable 0x29C7A8, loaded by
// 0xB79E0) with WindStrength (+0x17C), HorzWindAngle and VertWindAngle in degrees (+0x174, +0x178), its gusts' interval,
// duration and power, each a minimum and a maximum (+0x158 to +0x16C, the power 1000 at most by default), and its
// WeatherType (+0x138, "Normal" or "Rain"). The game reads it for itself (src/common/level_wind.cpp finds it); most
// levels have none, the storm levels one of type Rain.
//
// The model: a level's direction (its Weather's, else one of its own from the level's sky) that wanders slowly, a
// speed (the sea's wind, gpu/weather.h, raised in the rain) that swells and eases, and gusts: each one begins, swells
// and dies away over its duration, and sweeps across the ground as a front at about one and a half times the wind's
// speed, so a gust is seen coming over a meadow. The shaders get the direction, the speed and the last three gusts.
// Three settings shape it (Vegetation > Wind): wind_strength scales the speed, wind_variation how far the direction
// swings over time (and, in the shaders, swirls across the ground), wind_gusts how strong and how often the gusts
// come. Each gust blows from a direction of its own, off the wind's by up to 50 degrees at full variation.
#include <cmath>
#include <cstdint>
#include <functional>

namespace gpu {

// what the level says of its wind (set by the game: src/common/level_wind.cpp)
struct LevelWind {
    bool have = false;   // the level has a Weather entity
    bool rain = false;   // its WeatherType is Rain
    float strength = 0;  // WindStrength
    float horz_deg = 0, vert_deg = 0;
    float gust_interval[2] = {}, gust_duration[2] = {}, gust_power[2] = {};
};
using LevelWindSource = std::function<bool(LevelWind&)>;
inline LevelWindSource g_level_wind;

class WindModel {
public:
    struct Gust {
        float start = -1e4f, duration = 1, power = 0;  // seconds on the shaders' clock, a fraction of the wind added
        float angle = 0;                               // its direction off the wind's (radians)
    };
    static constexpr int kGusts = 3;

    // t: the shaders' clock (seconds, wrapping at 2000 pi); sky_speed: the sea's wind, m/s; seed: the level's;
    // strength, variation and gustiness: the settings, 1 as the level gives them (0 to 2)
    void Update(double t, const LevelWind& lw, float sky_speed, uint32_t seed, float strength = 1, float variation = 1,
                float gustiness = 1) {
        variation_ = variation;
        if (seed != seed_ || lw.have != level_.have || lw.horz_deg != level_.horz_deg) {
            seed_ = seed;
            rng_ = seed * 2654435761u + 0x9E3779B9u;
            base_angle_ = lw.have ? float(lw.horz_deg * 3.14159265358979 / 180.0) : Rand() * 6.2831853f;
            phase_[0] = Rand() * 6.28f, phase_[1] = Rand() * 6.28f, phase_[2] = Rand() * 6.28f;
            next_gust_ = t + 2.0 + Rand() * 4.0;
        }
        level_ = lw;
        if (t < last_t_ - 1.0) {  // the clock wrapped (or a new session): start the gusts over
            for (Gust& g : gusts_) g = Gust{};
            next_gust_ = t + 2.0;
        }
        last_t_ = t;
        // the direction wanders: a slow swing of up to 25 degrees, and a quicker one of 7 (by the variation)
        const float tf = float(t);
        angle_ = base_angle_ + variation * (0.44f * (0.6f * std::sin(tf / 47.0f + phase_[0]) + 0.4f * std::sin(tf / 19.0f + phase_[1])) +
                                            0.12f * std::sin(tf / 7.3f + phase_[2]));
        dir_[0] = std::cos(angle_), dir_[1] = std::sin(angle_);
        // the speed: the level's, swelling and easing by a quarter over half a minute
        float base = sky_speed;
        if (lw.have && lw.strength > 0) {
            // WindStrength: as m/s when it reads like a speed, else on the gusts' scale (1000 the strongest)
            base = lw.strength <= 40.0f ? lw.strength : std::fmin(lw.strength / 1000.0f, 2.0f) * 22.0f;
            base = std::fmax(base, sky_speed * 0.5f);
        }
        if (lw.rain) base *= 1.3f;
        base = std::fmin(std::fmax(base, 0.5f), 35.0f);
        speed_ = strength * base * (0.82f + 0.18f * std::sin(tf / 31.0f + phase_[1] * 2.0f) + 0.07f * std::sin(tf / 5.1f + phase_[0]));
        // gusts, from the level's ranges where it has them
        if (t >= next_gust_ && gustiness > 0) {
            float imin = 3.0f, imax = 10.0f, dmin = 1.2f, dmax = 3.5f, pmin = 0.25f, pmax = 0.9f;
            if (lw.have) {
                if (lw.gust_interval[1] > 0) imin = std::fmax(lw.gust_interval[0], 0.5f), imax = std::fmax(lw.gust_interval[1], imin);
                if (lw.gust_duration[1] > 0) dmin = std::fmax(lw.gust_duration[0], 0.3f), dmax = std::fmax(lw.gust_duration[1], dmin);
                if (lw.gust_power[1] > 0) {
                    // the default maximum is 1000: a full gust doubles the wind
                    pmin = std::fmin(std::fmax(lw.gust_power[0], 0.0f) / 1000.0f, 1.5f);
                    pmax = std::fmin(std::fmax(lw.gust_power[1], 0.0f) / 1000.0f, 1.5f);
                    if (pmax < pmin) pmax = pmin;
                }
            }
            if (lw.rain) pmin *= 1.25f, pmax *= 1.25f;
            for (int i = kGusts - 1; i > 0; i--) gusts_[i] = gusts_[i - 1];
            const float power = (pmin + (pmax - pmin) * Rand()) * gustiness;
            gusts_[0] = {tf, dmin + (dmax - dmin) * Rand(), power, (Rand() * 2.0f - 1.0f) * 0.87f * variation * 0.5f};
            // more gusts, sooner, the gustier
            next_gust_ = t + (imin + (imax - imin) * Rand()) / std::fmax(0.5f + 0.5f * gustiness, 0.25f);
        }
    }
    const float* Dir() const { return dir_; }
    float Angle() const { return angle_; }
    float Speed() const { return speed_; }
    float BaseAngle() const { return base_angle_; }
    float Variation() const { return variation_; }
    const Gust* Gusts() const { return gusts_; }
    // the gusts at the camera now: what the painted blades (one wind for the whole ground) add to the speed
    float GustNow(double t) const {
        float sum = 0;
        for (const Gust& g : gusts_) {
            float u = (float(t) - g.start) / g.duration;
            if (u > 0 && u < 1) sum += g.power * std::sin(3.14159265f * u) * std::sin(3.14159265f * u);
        }
        return sum;
    }

private:
    float Rand() {
        rng_ ^= rng_ << 13, rng_ ^= rng_ >> 17, rng_ ^= rng_ << 5;
        return float(rng_ & 0xFFFFFF) / float(0x1000000);
    }
    LevelWind level_;
    uint32_t seed_ = ~0u, rng_ = 1;
    float base_angle_ = 0.6435f, angle_ = 0.6435f, phase_[3] = {}, variation_ = 1;
    float dir_[2] = {0.8f, 0.6f}, speed_ = 9;
    double next_gust_ = 0, last_t_ = 0;
    Gust gusts_[kGusts];
};

}  // namespace gpu
