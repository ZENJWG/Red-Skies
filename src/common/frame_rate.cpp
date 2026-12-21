// Frame rate unlock: the game's own rate follows the renderer's fps_cap (one setting, Frame pacing and latency > FPS
// cap), taken when the gate loads its period at the device's setup: 30 (the original) to 240 as it is, the monitor's
// refresh as that rate. Unlimited, or a refresh above 240, is unlimited: the gate's period becomes 1 ms, so the
// renderer's fps_cap (or VSync, or frame generation's share of the refresh) alone sets the frame rate, and the shared
// 1/30 constant follows each frame's real time instead of a fixed period.
//
// The game paces itself: a gate (0x12FB70) lets a frame through once the performance-counter time since the last
// one reaches a minimum period, which the device setup (0x1308D9, 0x130B23) loads from the constant 1/30 at 0x2C8368
// into the gate object (+8). The constant itself is left alone, as other code may share it; the hooks change what
// those two loads put in xmm0.
//
// The game then advances by the frame's time in whole milliseconds: the gate truncates it with _ftol2 at 0x12FBCD.
// At 30 fps the dropped fraction is 0.33 of 33.3 ms; at 60 it would be 0.67 of 16.7 ms (a 4% slower game), at 144
// 0.94 of 6.94 ms (14% slower). Above 30 fps the hook before that call puts the fraction back into the gate's time
// base (+0x10, in counter ticks at the frequency in +8), so it counts in the next frame.
//
// That keeps the game's clock right, but each frame still moves the world by whole milliseconds (0x3CFC0 sets the
// frame time 0x3219BC = ms * 0.001): at 144 fps steps of 6 and 7 ms, at 240 of 4 and 5 (a 20% longer step every few
// frames), uneven motion at high frame rates. Above 30 fps the hook at 0x3D044 gives it the
// frame's exact time instead.
//
// One spinning part (0x16B17A) turns by its speed times the constant 1/30 each frame, so it spun faster with the
// frame rate: the constant is set to the frame period too.
//
// Found by crazyriddler's frame rate patches for this game in xbased (tools/mods/crimsonskies_*fps*); written
// here from their description, as hooks.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "app/app.h"
#include "cpu/x86_context.h"
#include "frame_rate.h"
#include "gpu/post_fx.h"
#include "kernel/memory.h"

namespace frame_rate {
uint32_t g_fps = 240;
uint32_t g_sway = 100;

bool Unlimited() { return g_fps == 0; }
uint32_t Fps() { return Unlimited() ? kUnlimitedGate : g_fps < 30 ? 30 : g_fps > 240 ? 240 : g_fps; }

void Init() {
    // the game time (0x3219C0, seconds, advanced by the frame time 0x3219BC each frame)
    gpu::g_game_clock = [] {
        float t;
        std::memcpy(&t, mem::Base() + 0x3219C0, 4);
        return std::isfinite(t) ? double(t) : 0.0;
    };
}

// the game's rate for the renderer's fps_cap
uint32_t FromCap() {
    uint32_t cap = app::Get().fps_cap;
    if (cap == app::kFpsCapRefresh) cap = app::DisplayRefresh();
    if (cap == 0 || cap > 240) return 0;
    return cap < 30 ? 30 : cap;
}
}  // namespace frame_rate

// after "movss xmm0, [0x2C8368]" at 0x1308D9 and 0x130B23
void FrameRate_Period(X86Context& ctx, uint8_t* base) {
    frame_rate::g_fps = frame_rate::FromCap();
    float period = 1.0f / float(frame_rate::Fps());
    ctx.xmm[0].f[0] = period;
    std::memcpy(base + 0x2C8368, &period, 4);
}

namespace {
double g_carry = 0;      // the ms fraction the last frame moved into the next one
double g_exact_ms = 0;   // this frame's exact time
int32_t g_whole_ms = -1; // and what the gate truncates it to
}  // namespace

// before "call _ftol2" at 0x12FBCD: st0 = the frame's time in ms, esi = the gate's timer
void FrameRate_CarryMs(X86Context& ctx, uint8_t* base) {
    if (frame_rate::Fps() <= 30) return;
    double ms = ctx.st[ctx.top & 7];
    if (!(ms > 0) || ms > 1000) return;
    double fraction = ms - std::floor(ms);
    int64_t freq, time_base;
    std::memcpy(&freq, base + ctx.esi + 8, 8);
    std::memcpy(&time_base, base + ctx.esi + 0x10, 8);
    if (freq <= 0) return;
    g_exact_ms = ms - g_carry;  // the time base was moved back by the last fraction: take it out again
    g_whole_ms = int32_t(std::floor(ms));
    g_carry = fraction;
    time_base -= int64_t(std::llround(fraction * double(freq) / 1000.0));
    std::memcpy(base + ctx.esi + 0x10, &time_base, 8);
}

// at 0x3D044 in 0x3CFC0: xmm0 = min(ms * 0.001, 0.5), about to become the frame time (0x3219BC) and be added to the
// game time (0x3219C0); 0x3219AC = the whole ms the gate gave this frame (another value, such as the fixed 500 of a
// paused game, is left alone)
//
// The gate is asked twice a frame: at the end of the frame's work (0x13066C) and in the limiter before the present
// (0x130399). Each call measures from the one before and overwrites the result, so only the limiter's reaches here:
// the time from the last present to the end of the frame's work is dropped. On the console the limiter waited out
// 1/30 s and that hardly mattered; here a frame slower than the period lost it, and with frame generation on
// (Reflex's wait at the start of each frame, inside the dropped part) the game ran at 60 to 95% of real time. So above
// 30 fps the frame's time is the real time since the last frame's, at most 0.25 s (a load is not played through)
void FrameRate_Dt(X86Context& ctx, uint8_t* base) {
    static LARGE_INTEGER freq{}, last{};
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    double real = last.QuadPart ? double(now.QuadPart - last.QuadPart) / double(freq.QuadPart) : 0.0;
    last = now;
    if (frame_rate::Fps() <= 30 || g_whole_ms < 0) return;
    int32_t whole;
    std::memcpy(&whole, base + 0x3219AC, 4);
    if (whole != g_whole_ms || !(g_exact_ms > 0)) return;  // paused (500), or the game's own time scale
    double secs = real > 0 ? std::min(real, 0.25) : g_exact_ms * 0.001;
    float dt = float(std::min(secs, 0.5));
    ctx.xmm[0].f[0] = dt;
    std::memcpy(base + 0x3219B4, &dt, 4);
    // unlimited: no fixed period, so what reads the 1/30 constant as "one frame" (the spinning part) gets this
    // frame's real time; the gate only loaded it at the device's setup, where FrameRate_Period writes it again
    if (frame_rate::Unlimited()) std::memcpy(base + 0x2C8368, &dt, 4);
}

// at 0xD41B2 in the chase camera's update (0xD3E40): [esp+0x30..0x38] = this frame's view sway (0x626B0: sines of the
// game time at ViewSwayFreq, scaled by ViewSwayDist), about to be added to the camera's angles (+0xB24..0xB2C). The
// game adds it once per frame while the camera's own steering back runs on the frame time, so the sway grew with the
// frame rate (a nauseating circling at 144). Scaled by the frame time over 1/30 it matches the console's 30 fps.
// camera_sway then scales it down further for players it makes motion sick (0 turns it off).
void FrameRate_ViewSway(X86Context& ctx, uint8_t* base) {
    float k = std::min(frame_rate::g_sway, 100u) / 100.0f;
    if (frame_rate::Fps() > 30) {
        float dt;
        std::memcpy(&dt, base + 0x3219BC, 4);
        if (dt > 0) k *= std::min(dt * 30.0f, 1.0f);
    }
    if (k == 1.0f) return;
    float v[3];
    std::memcpy(v, base + ctx.esp + 0x30, 12);
    for (float& x : v) x *= k;
    std::memcpy(base + ctx.esp + 0x30, v, 12);
}
