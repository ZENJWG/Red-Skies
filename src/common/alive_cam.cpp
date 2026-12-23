// The alive camera (alive_camera in settings.toml, "Alive camera" in the launcher and the in-game menu): the flight's
// chase camera answers the plane and what happens to it, the way a camera mounted on a real plane would. The idea is
// the Camera Response mod's for GTA San Andreas (springs, impulses and shake on top of the game's own camera); the
// signals and the tuning here are this game's own.
//
// Where it acts: each camera builds its view (0x2D410) from its viewport's eye (+0x04), target (+0x10) and up (+0x1C),
// read at 0x2D579 (the free camera's hook, free_cam.cpp, calls View there). The main view (the one viewport that
// covers most of the screen: not split screen) and any other pass drawn from the same place (the sky) are moved by a
// small offset: the eye shifted along the camera's right, up and forward, the look turned (yaw, pitch) and the up
// rolled. A view still holding what was written into it last time (the game did not set it again) starts from the
// view it had, so the offset never adds up. The eye is also the place the game hears and draws from; the offset
// stays within a few percent of the camera's distance to the plane.
//
// What drives it, with no guessed game addresses:
// - The camera's own motion (the game's view each frame, before the offset): its turn (yaw), pitch and roll rates,
//   its speed and the change of speed. Turns lean the camera into the turn, swing it out and lead the look a little;
//   pulling up dips it; boosting or diving pulls it back, braking pushes it in; rolling lags. A slow handheld drift
//   and a fast buffet at high speed are added. A cut (a jump of the view) resets the measuring.
// - The game's rumble (feedback.cpp has what it sends) with the buttons held: with the right trigger (main guns)
//   each pulse kicks the camera up and back with a fast buzz; with the left trigger (secondary) a pulse is a heavy
//   thump; with Y (afterburner) the camera pulls back and shakes; a burst of 40,000 or more is a crash; any other
//   rumble (hits, explosions near the plane) is a hit: a shake of trauma that fades (shake = trauma squared).
// - Motion (alive_camera_motion) scales the first, shake (alive_camera_shake) the second.
#include "alive_cam.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "core/input.h"
#include "core/log.h"
#include "kbm.h"

namespace alive_cam {

bool g_on = true;
uint32_t g_motion = 100;
uint32_t g_shake = 100;

bool Enabled() { return g_on && (g_motion > 0 || g_shake > 0); }

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kDeg = kPi / 180.0f;

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float Len(V3 a) { return std::sqrt(Dot(a, a)); }
V3 Norm(V3 a) {
    float l = Len(a);
    return l > 1e-6f ? a * (1.0f / l) : a;
}
bool Finite(V3 a) { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z) && Dot(a, a) < 1e14f; }
V3 Read(uint8_t* base, uint32_t a) {
    V3 v;
    std::memcpy(&v, base + a, 12);
    return v;
}
void Write(uint8_t* base, uint32_t a, V3 v) { std::memcpy(base + a, &v, 12); }
bool Same(V3 a, V3 b) { return std::memcmp(&a, &b, sizeof a) == 0; }

float Smooth(float a, float b, float x) {
    float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
// toward target with a time constant: rate per second
float Follow(float v, float target, float rate, float dt) { return v + (target - v) * (1 - std::exp(-rate * dt)); }

// smooth noise in -1..1: value noise along t, one channel per seed
float Hash(int32_t i, uint32_t seed) {
    uint32_t h = uint32_t(i) * 0x9E3779B1u ^ seed * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return float(h & 0xFFFFFF) / float(0x7FFFFF) - 1.0f;
}
float Noise(float t, uint32_t seed) {
    float f = std::floor(t);
    int32_t i = int32_t(f);
    float u = t - f;
    u = u * u * (3 - 2 * u);
    return Hash(i, seed) + (Hash(i + 1, seed) - Hash(i, seed)) * u;
}
// two octaves
float Noise2(float t, uint32_t seed) { return Noise(t, seed) * 0.7f + Noise(t * 2.3f + 17.0f, seed + 101) * 0.3f; }

uint32_t g_rng = 0x1234567u;
float Rand() {  // -1..1
    g_rng = g_rng * 1664525u + 1013904223u;
    return float(g_rng >> 8) / float(1 << 23) - 1.0f;
}

// ------------------------------------------------------------------------------------- what the pads and rumble say
constexpr uint16_t kCrashLevel = 40000;
std::mutex g_in_mutex;
struct Input {
    bool rt = false, lt = false, y = false;  // held
    uint16_t level = 0;                      // the rumble now
    // events since the camera last took them
    int guns = 0, secondary = 0;
    float hit = 0, crash = 0;  // strength 0..1
    double boost_until = 0;    // the afterburner's rumble seen until then
} g_in;
uint32_t g_count_guns = 0, g_count_secondary = 0, g_count_hits = 0, g_count_crashes = 0;  // for the log

double Now() {
    static LARGE_INTEGER freq{};
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(freq.QuadPart);
}

bool OurPort(int port) {
    int kb = int(std::clamp(kbm::g_player, 1u, 4u)) - 1;
    return port == 0 || port == kb;
}

// ------------------------------------------------------------------------------------------------- the camera
// one spring per channel: side, up and forward (in camera distances), yaw, pitch and roll (degrees)
enum { kSide, kUp, kFwd, kYaw, kPitch, kRoll, kChannels };
struct Spring {
    float x = 0, v = 0;
};
Spring g_spring[kChannels];

struct Motion {
    bool have = false;
    V3 eye, fwd, up;
    float yaw = 0, pitch = 0, roll = 0;  // rates, radians a second, smoothed
    float speed = 0, typical = 0, accel = 0;  // speed (units a second), its slow average, change of speed / typical
    float jolt = 0;                           // a sudden change of velocity, for the shake
    V3 vel;
} g_m;

float g_time = 0;           // the camera's own clock, seconds of flight
float g_weight = 0;         // 0..1: eases the whole effect in and out
float g_trauma = 0;         // hits and crashes: shake = trauma squared
float g_buzz = 0;           // guns and boost: a fast, fine vibration
float g_boost = 0;          // 0..1 afterburner
bool g_flight = false;
bool g_stepped = false;     // the main view stepped this frame
uint32_t g_main_cam = 0, g_main_vp = 0;
V3 g_main_eye;              // the main view's own eye (before the offset), for the passes drawn from the same place
double g_next_log = 0;
// for the log, since its last line: frames, of them in flight, with a main view found, measured (the game's time
// moving), and the largest view seen (console pixels, the main view needs 60% of 640 x 480)
uint32_t g_d_frames = 0, g_d_flight = 0, g_d_main = 0, g_d_measured = 0, g_d_still = 0;
int64_t g_d_area = 0;

// the offset this frame, in the main view's frame
float g_off[kChannels] = {};

// what was written into each view: the view the game had, and what replaced it
struct Written {
    uint32_t vp = 0;
    V3 orig_eye, orig_at, orig_up;
    V3 eye, at, up;
};
constexpr int kMaxWritten = 8;
Written g_written[kMaxWritten];
int g_nwritten = 0;

// the views drawn in the last frame, to find the main one
struct Seen {
    uint32_t cam = 0, vp = 0;
    int64_t area = 0;
};
constexpr int kMaxSeen = 16;
Seen g_seen[kMaxSeen];
int g_nseen = 0;

float GameDt(uint8_t* base) {
    float dt;
    std::memcpy(&dt, base + 0x3219BC, 4);
    return std::isfinite(dt) ? dt : 0.0f;
}

// the camera's motion from the game's own view
void Measure(V3 eye, V3 fwd, V3 up, V3 right, float dt) {
    if (!g_m.have || dt <= 0) {
        g_m = {};
        g_m.have = true;
        g_m.eye = eye, g_m.fwd = fwd, g_m.up = up;
        return;
    }
    V3 d = eye - g_m.eye;
    float moved = Len(d);
    // a cut: the view jumped or turned too far for one frame
    if (moved > std::max(60.0f, g_m.typical * dt * 4.0f) || Dot(fwd, g_m.fwd) < 0.9f) {
        float typical = g_m.typical;
        g_m = {};
        g_m.have = true;
        g_m.typical = typical;
        g_m.eye = eye, g_m.fwd = fwd, g_m.up = up;
        return;
    }
    V3 df = fwd - g_m.fwd, du = up - g_m.up;
    float yaw = Dot(df, right) / dt, pitch = Dot(df, up) / dt, roll = Dot(du, right) / dt;
    V3 vel = d * (1.0f / dt);
    float speed = Len(vel);
    float smooth = 7.0f;
    g_m.yaw = Follow(g_m.yaw, std::clamp(yaw, -4.0f, 4.0f), smooth, dt);
    g_m.pitch = Follow(g_m.pitch, std::clamp(pitch, -4.0f, 4.0f), smooth, dt);
    g_m.roll = Follow(g_m.roll, std::clamp(roll, -6.0f, 6.0f), smooth, dt);
    float last_speed = g_m.speed;
    g_m.speed = Follow(g_m.speed, speed, 10.0f, dt);
    if (g_m.typical <= 0) g_m.typical = g_m.speed;
    else if (g_m.speed > 1) g_m.typical = Follow(g_m.typical, g_m.speed, 0.08f, dt);
    float typ = std::max(g_m.typical, 1.0f);
    g_m.accel = Follow(g_m.accel, std::clamp((g_m.speed - last_speed) / dt / typ, -3.0f, 3.0f), 3.0f, dt);
    // a jolt: the velocity changed far more than flight does in one frame (a crash, a bounce)
    float dv = Len(vel - g_m.vel);
    if (Len(g_m.vel) > 0 && dv > typ * 6.0f * std::max(dt * 30.0f, 0.5f)) g_m.jolt = std::min(dv / (typ * 12.0f), 1.0f);
    g_m.vel = vel;
    g_m.eye = eye, g_m.fwd = fwd, g_m.up = up;
}

void Simulate(float dt) {
    const float motion = std::min(g_motion, 200u) / 100.0f;
    const float shake = std::min(g_shake, 200u) / 100.0f;

    // the pads and rumble since last frame
    Input in;
    {
        std::lock_guard<std::mutex> lock(g_in_mutex);
        in = g_in;
        g_in.guns = g_in.secondary = 0;
        g_in.hit = g_in.crash = 0;
    }
    const double now = Now();
    const bool boosting = in.y && now < in.boost_until;
    g_boost = Follow(g_boost, boosting ? 1.0f : 0.0f, boosting ? 4.0f : 2.0f, dt);

    // impulses (velocities of the springs: degrees or camera distances a second)
    for (int i = 0; i < in.guns && i < 4; i++) {
        g_spring[kPitch].v += 4.5f * shake;
        g_spring[kYaw].v += Rand() * 2.0f * shake;
        g_spring[kFwd].v -= 0.10f * shake;
        g_buzz = std::min(g_buzz + 0.35f, 1.0f);
    }
    for (int i = 0; i < in.secondary && i < 2; i++) {
        g_spring[kPitch].v += 16.0f * shake;
        g_spring[kRoll].v += Rand() * 10.0f * shake;
        g_spring[kFwd].v -= 0.45f * shake;
        g_trauma = std::min(g_trauma + 0.25f, 1.0f);
    }
    if (in.hit > 0) {
        float h = in.hit;
        g_spring[kYaw].v += Rand() * 30.0f * h * shake;
        g_spring[kPitch].v += Rand() * 30.0f * h * shake;
        g_spring[kRoll].v += Rand() * 45.0f * h * shake;
        g_spring[kSide].v += Rand() * 0.5f * h * shake;
        g_spring[kUp].v += Rand() * 0.5f * h * shake;
        g_trauma = std::min(g_trauma + 0.55f * h, 1.0f);
    }
    float crash = std::max(in.crash, g_m.jolt);
    g_m.jolt = 0;
    if (crash > 0) {
        g_spring[kYaw].v += Rand() * 60.0f * crash * shake;
        g_spring[kPitch].v += (Rand() * 0.5f - 0.6f) * 70.0f * crash * shake;
        g_spring[kRoll].v += Rand() * 90.0f * crash * shake;
        g_spring[kUp].v += Rand() * 1.2f * crash * shake;
        g_spring[kFwd].v += 1.0f * crash * shake;
        g_trauma = std::min(g_trauma + 0.9f * crash, 1.0f);
    }

    // where each spring rests: what the plane is doing
    const float typ = std::max(g_m.typical, 1.0f);
    const float fast = Smooth(1.05f, 1.6f, g_m.speed / typ);
    float rest[kChannels] = {};
    rest[kRoll] = std::clamp(g_m.yaw * 2.4f - g_m.roll * 1.2f, -4.5f, 4.5f) * motion;  // lean into turns, lag rolls
    rest[kYaw] = std::clamp(g_m.yaw * 1.6f, -3.0f, 3.0f) * motion;                     // look into the turn
    rest[kPitch] = std::clamp(g_m.pitch * 1.1f, -2.5f, 2.5f) * motion;
    rest[kSide] = std::clamp(-g_m.yaw * 0.045f, -0.07f, 0.07f) * motion;  // swung out of the turn
    rest[kUp] = std::clamp(-g_m.pitch * 0.04f, -0.06f, 0.06f) * motion;   // dips as the nose comes up
    rest[kFwd] = (std::clamp(-g_m.accel * 0.10f, -0.06f, 0.08f) - 0.05f * g_boost) * motion;  // pulled back speeding up

    // the springs, in steps short enough to stay steady at any frame rate
    const float w = 2 * kPi * 1.5f, zeta = 0.72f;
    float left = dt;
    while (left > 0) {
        float h = std::min(left, 1.0f / 240.0f);
        left -= h;
        for (int c = 0; c < kChannels; c++) {
            Spring& s = g_spring[c];
            s.v += (w * w * (rest[c] - s.x) - 2 * zeta * w * s.v) * h;
            s.x += s.v * h;
        }
    }

    // shake: trauma (hits, crashes), buzz (guns, boost, speed), drift (always, slow)
    g_time += dt;
    g_trauma = std::max(g_trauma - 1.4f * dt, 0.0f);
    g_buzz = std::max(g_buzz - 6.0f * dt, 0.0f);
    float buzz = std::max(g_buzz, std::max(g_boost * 0.55f, fast * 0.25f));
    float t2 = g_trauma * g_trauma * shake;
    float bz = buzz * buzz * shake;
    float dr = motion * (0.6f + 0.4f * std::min(g_m.speed / typ, 1.5f));
    const float tt = g_time;
    for (int c = 0; c < kChannels; c++) g_off[c] = g_spring[c].x;
    g_off[kYaw] += t2 * 3.0f * Noise2(tt * 14.0f, 1) + bz * 0.12f * Noise(tt * 31.0f, 11) + dr * 0.30f * Noise2(tt * 0.22f, 21);
    g_off[kPitch] += t2 * 3.0f * Noise2(tt * 14.0f, 2) + bz * 0.16f * Noise(tt * 29.0f, 12) + dr * 0.22f * Noise2(tt * 0.18f, 22);
    g_off[kRoll] += t2 * 5.0f * Noise2(tt * 12.0f, 3) + bz * 0.18f * Noise(tt * 27.0f, 13) + dr * 0.45f * Noise2(tt * 0.15f, 23);
    g_off[kSide] += t2 * 0.04f * Noise2(tt * 13.0f, 4) + dr * 0.006f * Noise2(tt * 0.2f, 24);
    g_off[kUp] += t2 * 0.04f * Noise2(tt * 13.0f, 5) + bz * 0.003f * Noise(tt * 33.0f, 15) + dr * 0.006f * Noise2(tt * 0.25f, 25);

    // never more than a gentle move, eased in and out
    const float lim[kChannels] = {0.12f, 0.12f, 0.15f, 6.0f, 6.0f, 9.0f};
    for (int c = 0; c < kChannels; c++) g_off[c] = std::clamp(g_off[c], -lim[c], lim[c]) * g_weight;

    if (now >= g_next_log) {
        g_next_log = now + 15.0;
        LOGR("alive camera: speed %.0f (typical %.0f), turn %.2f, pitch %.2f, roll %.2f rad/s, boost %.2f, trauma %.2f; "
             "rumble seen as guns %u, secondary %u, hits %u, crashes %u; last %u frames: %u in flight, %u with the main "
             "view, %u measured, %u with the game's time still, the largest view %lld pixels, weight %.2f",
             g_m.speed, g_m.typical, g_m.yaw, g_m.pitch, g_m.roll, g_boost, g_trauma, g_count_guns, g_count_secondary,
             g_count_hits, g_count_crashes, g_d_frames, g_d_flight, g_d_main, g_d_measured, g_d_still,
             static_cast<long long>(g_d_area), g_weight);
        g_d_frames = g_d_flight = g_d_main = g_d_measured = g_d_still = 0;
        g_d_area = 0;
    }
}

void Reset() {
    for (auto& s : g_spring) s = {};
    for (float& o : g_off) o = 0;
    g_m = {};
    g_trauma = g_buzz = g_boost = 0;
}

}  // namespace

void Frame(uint8_t* base, bool flight) {
    // the game's own views back between frames: the move is for the picture only. Left in the game's camera, its
    // flight and aim (which steer toward where the camera looks) read it, and each gun kick and lean turned the plane
    // the player flies (it leaned off to one side while firing)
    for (int i = 0; i < g_nwritten; i++) {
        const Written& w = g_written[i];
        if (Same(Read(base, w.vp + 0x04), w.eye) && Same(Read(base, w.vp + 0x10), w.at) &&
            Same(Read(base, w.vp + 0x1C), w.up)) {
            Write(base, w.vp + 0x04, w.orig_eye);
            Write(base, w.vp + 0x10, w.orig_at);
            Write(base, w.vp + 0x1C, w.orig_up);
        }
    }
    g_nwritten = 0;
    flight = flight && Enabled();
    // the main view: the one that covers most of the screen (not split screen)
    g_main_cam = g_main_vp = 0;
    int64_t best = 0;
    for (int i = 0; i < g_nseen; i++)
        if (g_seen[i].area > best) best = g_seen[i].area, g_main_cam = g_seen[i].cam, g_main_vp = g_seen[i].vp;
    g_d_frames++;
    g_d_flight += flight;
    g_d_area = std::max(g_d_area, best);
    if (best < int64_t(640 * 480 * 6 / 10)) g_main_cam = g_main_vp = 0;
    g_d_main += g_main_cam != 0;
    g_nseen = 0;
    g_stepped = false;
    if (!g_main_cam && !flight) g_weight = 0;  // no flight view (a menu, a load): start afresh next time
    if (flight != g_flight) {
        g_flight = flight;
        if (flight && g_weight <= 0) Reset();
    }
}

void View(uint8_t* base, uint32_t cam, uint32_t vp, int64_t area) {
    if (g_nseen < kMaxSeen) g_seen[g_nseen++] = {cam, vp, area};

    // the view as the game set it: what was written into it last time stands for the game's own
    V3 eye = Read(base, vp + 0x04), at = Read(base, vp + 0x10), up = Read(base, vp + 0x1C);
    int wi = 0;
    while (wi < g_nwritten && g_written[wi].vp != vp) wi++;
    if (wi < g_nwritten) {
        Written& w = g_written[wi];
        if (Same(eye, w.eye) && Same(at, w.at) && Same(up, w.up)) eye = w.orig_eye, at = w.orig_at, up = w.orig_up;
    }
    if (!Finite(eye) || !Finite(at) || !Finite(up)) return;

    const bool main = cam == g_main_cam && vp == g_main_vp && cam;
    if (main && !g_stepped) {
        g_stepped = true;
        // the game's own frame time (what the world moved by): 0 while it is paused, when the camera holds still too
        const float dt = std::clamp(GameDt(base), 0.0f, 0.1f);
        V3 fwd = Norm(at - eye);
        V3 right = Norm(Cross(up, fwd));
        V3 cup = Cross(fwd, right);
        if (dt <= 0) g_d_still++;
        if (dt > 0) {
            g_weight = std::clamp(g_weight + (g_flight ? dt : -dt) * 2.0f, 0.0f, 1.0f);
            if (g_flight) Measure(eye, fwd, cup, right, dt), g_d_measured++;
            else g_m.have = false;
            Simulate(dt);
        }
        g_main_eye = eye;
    }

    // the main view and any pass drawn from the same place
    const bool follows = main || (g_main_cam && Len(eye - g_main_eye) < 3.0f);
    bool any = false;
    for (float o : g_off) any |= o != 0;
    if (!follows || !any || g_weight <= 0) {
        if (wi < g_nwritten) {  // nothing to add: the game's own view back
            Write(base, vp + 0x04, eye);
            Write(base, vp + 0x10, at);
            Write(base, vp + 0x1C, up);
            g_written[wi] = g_written[--g_nwritten];
        }
        return;
    }

    V3 d = at - eye;
    float dist = Len(d);
    if (dist < 1e-3f) return;
    V3 fwd = d * (1.0f / dist);
    float ul = Len(up);
    V3 right = Norm(Cross(up, fwd));
    V3 cup = Cross(fwd, right);
    // the camera's distance to what it looks at sets the scale of the moves (the plane, for the chase camera)
    float scale = std::clamp(dist, 2.0f, 40.0f);
    V3 neye = eye + right * (g_off[kSide] * scale) + cup * (g_off[kUp] * scale) + fwd * (g_off[kFwd] * scale);
    V3 nf = Norm(fwd + right * std::tan(g_off[kYaw] * kDeg) + cup * std::tan(g_off[kPitch] * kDeg));
    V3 nr = Norm(Cross(cup, nf));
    V3 nu = Cross(nf, nr);
    float r = g_off[kRoll] * kDeg;
    nu = (nu * std::cos(r) + nr * std::sin(r)) * (ul > 1e-6f ? ul : 1.0f);
    V3 nat = neye + nf * dist;

    Write(base, vp + 0x04, neye);
    Write(base, vp + 0x10, nat);
    Write(base, vp + 0x1C, nu);
    if (wi == g_nwritten) {
        if (g_nwritten == kMaxWritten) return;
        g_nwritten++;
    }
    g_written[wi] = {vp, eye, at, up, neye, nat, nu};
}

void Pad(int port, const input::Pad& pad) {
    if (!OurPort(port)) return;
    std::lock_guard<std::mutex> lock(g_in_mutex);
    g_in.lt = pad.analog[6] > 0x40;
    g_in.rt = pad.analog[7] > 0x40;
    g_in.y = pad.analog[3] > 0x40;
}

void Rumble(int port, uint16_t left, uint16_t right) {
    if (!OurPort(port) || !Enabled()) return;
    std::lock_guard<std::mutex> lock(g_in_mutex);
    const uint16_t level = std::max(left, right);
    const uint16_t last = g_in.level;
    g_in.level = level;
    if (g_in.y && level >= 24000) g_in.boost_until = Now() + 0.25;
    // a new pulse: up from quiet, or a clear step up
    if (!(level >= 5000 && (last < level * 6 / 10 || level >= last + 9000))) return;
    if (level >= kCrashLevel) {
        g_in.crash = std::max(g_in.crash, std::min(float(level) / 60000.0f, 1.0f));
        g_count_crashes++;
    } else if (g_in.rt && level < 18000) {
        g_in.guns++;
        g_count_guns++;
    } else if (g_in.lt && level >= 16000) {
        g_in.secondary++;
        g_count_secondary++;
    } else if (g_in.y && level >= 24000) {
        // the afterburner starting: held above
    } else {
        g_in.hit = std::max(g_in.hit, std::clamp(float(level) / 36000.0f, 0.2f, 1.0f));
        g_count_hits++;
    }
}

}  // namespace alive_cam
