// Draw distance. Each frame the camera (0x2D410) builds its projection with 0x31190 (out, fov, aspect, near, far),
// reading near and far from its viewport, [camera+0xE3C]: +0x4C near, +0x50 far. The game's other distance checks
// read the same far value: what is drawn and what is culled (0x9A747, 0xA8825, 0xB14F1, 0xB62E5, 0x16CEE9,
// 0x18B25B). Before the projection reads it (0x2D53C), the hook scales the level's far value by the draw_distance
// setting, so the projection and those checks see further together.
//
// The level sets the value once; the hook remembers the value it wrote for each viewport, and a value that differs
// is the level's new one (a new level, a cutscene camera), scaled again from there. The game's fog is left as it is;
// the modern fog (with the modern sky) reaches the same factor further (gpu/d3d12.cpp).
//
// Some things have their own distances besides the far value, and those are scaled by the same factor:
// - detail objects (the trees, bushes and rocks on the ground): each detail type's MaxDistance from detail.db, read at
//   0x9B0FA into [type+0x28], clamped to at least 100; at 0x9B1A3 the type derives its cull distance squared (+0x2C)
//   and fade start (+0x30, +0x34) from it, which the instances' draw (0x9AC50) compares with their distance.
// - particle clouds (the Cloud entity): their fade between MinDistance (500) and MaxDistance (1500), [+0x654] and
//   [+0x650], read at 0x99748 and used at 0x9A21C.
// - particle systems (smoke, fire, trails): their fade between MinDistance and MaxDistance, [+0xC8] and [+0xCC], read
//   at 0x1841E6 and 0x1841FA and used at 0x183D50; the values derived from them follow at 0x184257.
// - light glows and strobes (0x18B9F0): drawn up to a view depth of 1500 ([0x2CE5F8]) and faded from 1000
//   ([0x2CE5F4]), constants only that function reads; the fade's slope (0.002, [0x29CEB0], shared) is kept and the
//   depth past the fade's start divided by the factor instead (0x18BBB6).
#include <cstdint>
#include <cstring>
#include <unordered_map>

#include "app/app.h"
#include "cpu/x86_context.h"

namespace {
struct Seen {
    float original = 0, written = 0;
};
std::unordered_map<uint32_t, Seen> g_viewports;

float Scale() { return float(app::Get().draw_distance) / 100.0f; }

float GetF(uint8_t* base, uint32_t at) {
    float v;
    std::memcpy(&v, base + at, 4);
    return v;
}

void SetF(uint8_t* base, uint32_t at, float v) { std::memcpy(base + at, &v, 4); }

// a distance just read from the level's data, scaled in place (each is read again at each load)
void ScaleAt(uint8_t* base, uint32_t at, float scale) {
    float v = GetF(base, at);
    if (v > 0.0f && v < 1e7f) SetF(base, at, v * scale);
}
}  // namespace

// at 0x2D53C (mov eax, [ebp+0xE3C]) in the camera's update: ebp = the camera
void DrawDistance_Far(X86Context& ctx, uint8_t* base) {
    uint32_t vp;
    std::memcpy(&vp, base + ctx.ebp + 0xE3C, 4);
    if (!vp) return;
    float far_now;
    std::memcpy(&far_now, base + vp + 0x50, 4);
    if (!(far_now > 0.0f && far_now < 1e7f)) return;
    Seen& s = g_viewports[vp];
    if (far_now != s.written) s.original = far_now;  // the level's own value: a new one, or the first
    float scale = float(app::Get().draw_distance) / 100.0f;
    float want = s.original * scale;
    s.written = want;
    std::memcpy(base + vp + 0x50, &want, 4);
}

// at 0x9B1A3 (movss xmm0, [esi+0x28]) in the detail type's load: esi = the type, [+0x28] its MaxDistance
void DrawDistance_Detail(X86Context& ctx, uint8_t* base) { ScaleAt(base, ctx.esi + 0x28, Scale()); }

// at 0x99767 in the Cloud entity's load, after its MaxDistance (+0x650) and MinDistance (+0x654): esi = the cloud
void DrawDistance_Cloud(X86Context& ctx, uint8_t* base) {
    const float scale = Scale();
    ScaleAt(base, ctx.esi + 0x650, scale);
    ScaleAt(base, ctx.esi + 0x654, scale);
}

// at 0x184200 in the particle system's load, after its MinDistance (+0xC8) and MaxDistance (+0xCC): edi = the system
void DrawDistance_Particles(X86Context& ctx, uint8_t* base) {
    const float scale = Scale();
    ScaleAt(base, ctx.edi + 0xC8, scale);
    ScaleAt(base, ctx.edi + 0xCC, scale);
}

// at 0x18BA42 (comiss xmm1, [0x2CE5F8]) in a glow's draw: its cutoff and fade start, from the original values
void DrawDistance_Glow(X86Context&, uint8_t* base) {
    const float scale = Scale();
    SetF(base, 0x2CE5F4, 1000.0f * scale);
    SetF(base, 0x2CE5F8, 1500.0f * scale);
}

// at 0x18BBB6 (mulss xmm1, [0x29CEB0]): xmm1 = the depth past the fade's start, over the same factor so that the fade
// spans 500 times the factor
void DrawDistance_GlowFade(X86Context& ctx, uint8_t*) { ctx.xmm[1].f[0] /= Scale(); }
