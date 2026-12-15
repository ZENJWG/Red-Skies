// The game's light glows (coronas) as lights on the world around them (gpu::StreamGlow, gpu/post_fx.h).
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

// at 0x18BBEF (push 0x00), before the glow's draw: esi = the glow; [esp+0xC], [esp+0x10] its width and height as set.
// Sent in order with the draws (gpu::StreamGlow): the draws until Glow_Drawn are its sprite, with its light
void Glow_Light(X86Context& ctx, uint8_t* base) {
    gpu::NoteGlowSeen(0);
    uint32_t g = ctx.esi;
    float strength = F(base, g + 0x1C);
    uint32_t argb;
    std::memcpy(&argb, base + g + 0x44, 4);
    float size = std::max(F(base, ctx.esp + 0xC), F(base, ctx.esp + 0x10));
    gpu::GlowLight l{};
    l.size = size > 0.0f && size < 1e4f ? size : 0.0f;
    bool lit = app::Get().effect_lights && strength > 0.0f && size > 0.0f && strength < 100.0f;
    for (int c = 0; c < 3 && lit; c++) {
        l.pos[c] = F(base, g + 0x8 + uint32_t(c) * 4);
        float v = float((argb >> (16 - 8 * c)) & 0xFF) / 255.0f;  // red, green, blue
        l.col[c] = std::pow(v, 2.2f) * std::min(strength, 1.0f);
    }
    lit = lit && std::abs(l.pos[0]) < 1e7f && std::abs(l.pos[1]) < 1e7f && std::abs(l.pos[2]) < 1e7f;
    gpu::StreamGlow(1, lit ? &l : nullptr);
}

// at 0x18BC04, after the glow's draw
void Glow_Drawn(X86Context&, uint8_t*) { gpu::StreamGlow(2, nullptr); }

// at 0x18B2F0, the draw of every kind of glow: ecx = the glow (the same place, size and strength as above; +0x24 its
// blend), [esp] the return, [esp+0x4] the renderer, [esp+0x8] a flag, [esp+0xC] the colour as ARGB, [esp+0x10] the
// occlusion query's count for the black test sprite, else 0. The lamps tested by their query (0x18B9F0) come in by
// Glow_Light above, with their size before the game's scaling; this is the rest: the glows drawn without a query
// (0x18B9B0, 0x18B990: the planes' running and blinking lights, beacons), which had given no light at all. The next
// draw is its sprite (not an effect light of its own: it had lit white, far around it)
void Glow_Any(X86Context& ctx, uint8_t* base) {
    uint32_t ret, argb, query;
    std::memcpy(&ret, base + ctx.esp, 4);
    if (ret == 0x18BB0Eu || ret == 0x18BC04u) return;  // 0x18B9F0's test sprite and its lamp: Glow_Light's
    std::memcpy(&argb, base + ctx.esp + 0xC, 4);
    std::memcpy(&query, base + ctx.esp + 0x10, 4);
    if (query) return;  // an occlusion test: not a sprite seen (and its depth test must stay)
    uint32_t g = ctx.ecx;
    float strength = F(base, g + 0x1C);
    float size = std::max(F(base, g + 0x14), F(base, g + 0x18));
    gpu::GlowLight l{};
    l.size = size > 0.0f && size < 1e4f ? size : 0.0f;
    l.kind = 1;
    bool lit = (argb & 0xFFFFFFu) != 0;
    if (lit) gpu::NoteGlowSeen(1);
    lit = lit && app::Get().effect_lights && strength > 0.0f && size > 0.0f && strength < 100.0f && size < 1e4f;
    for (int c = 0; c < 3 && lit; c++) {
        l.pos[c] = F(base, g + 0x8 + uint32_t(c) * 4);
        float v = float((argb >> (16 - 8 * c)) & 0xFF) / 255.0f;  // red, green, blue
        l.col[c] = std::pow(v, 2.2f) * std::min(strength, 1.0f);
    }
    lit = lit && std::abs(l.pos[0]) < 1e7f && std::abs(l.pos[1]) < 1e7f && std::abs(l.pos[2]) < 1e7f;
    gpu::StreamGlow(3, lit ? &l : nullptr);
}
