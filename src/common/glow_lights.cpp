// The game's light glows (coronas) as lights on the world around them (gpu::AddGlowLight, gpu/post_fx.h).
//
// A glow (0x18B9F0, this = the glow: place +0x8..+0x10, width +0x14, height +0x18, strength +0x1C, colour +0x44 as
// ARGB) is drawn twice a frame: first a black test sprite inside an occlusion query (0x18BB09), then, with the query's
// count of visible pixels, the glow itself (0x18BBFF, 0x18B2F0). Before that second draw the game has faded its
// strength (+0x1C) by distance and by the share of its pixels the query saw, so a lamp behind a building or past the
// fade gives no light. Its unscaled size is on the stack (the game grows far glows to keep their size on screen).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "app/app.h"
#include "cpu/x86_context.h"
#include "gpu/post_fx.h"

namespace {
float F(uint8_t* base, uint32_t at) {
    float v;
    std::memcpy(&v, base + at, 4);
    return v;
}
}  // namespace

// at 0x18BBEF (push 0x00), before the glow's draw: esi = the glow; [esp+0xC], [esp+0x10] its width and height as set
void Glow_Light(X86Context& ctx, uint8_t* base) {
    gpu::SetGlowDrawing(true);
    if (!app::Get().effect_lights) return;
    uint32_t g = ctx.esi;
    float strength = F(base, g + 0x1C);
    uint32_t argb;
    std::memcpy(&argb, base + g + 0x44, 4);
    float size = std::max(F(base, ctx.esp + 0xC), F(base, ctx.esp + 0x10));
    if (!(strength > 0.0f) || !(size > 0.0f) || !(strength < 100.0f)) return;
    gpu::GlowLight l{};
    for (int c = 0; c < 3; c++) {
        l.pos[c] = F(base, g + 0x8 + uint32_t(c) * 4);
        float v = float((argb >> (16 - 8 * c)) & 0xFF) / 255.0f;  // red, green, blue
        l.col[c] = std::pow(v, 2.2f) * std::min(strength, 1.0f);
    }
    if (!(std::abs(l.pos[0]) < 1e7f && std::abs(l.pos[1]) < 1e7f && std::abs(l.pos[2]) < 1e7f)) return;
    l.size = size;
    gpu::AddGlowLight(l);
}

// at 0x18BC04, after the glow's draw
void Glow_Drawn(X86Context&, uint8_t*) { gpu::SetGlowDrawing(false); }
