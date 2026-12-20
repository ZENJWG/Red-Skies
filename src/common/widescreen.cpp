// True 16:9 and a field of view setting. On a widescreen output the runtime tells the game it has a widescreen TV and
// presents the frame 16:9, but the game still draws its 4:3 view, so the picture came out stretched. Before the camera
// builds its projection (0x31190 at 0x2D574) it passes the 4:3 viewport's height over width: times 0.75 (4:3 over
// 16:9) widens the view instead. (This once scaled the view matrix's x and y, at 0x2D6DA; the projection keeps the
// view space square, and the culling frustum below follows it.)
//
// Any shape: the frame is presented in the window's own shape (app::PresentAspect). Wider than 4:3 the view widens at
// the original's height (Hor+); narrower (5:4, square, portrait) it grows taller at the original's width (Vert+), and
// the culling frustum with it.
//
// The fov setting scales tan(fov / 2) of the same projection, which widens (or narrows) the view without touching
// depth, so the draw distance and fog stay as they were.
//
// Found by crazyriddler's "Widescreen 16-9" patch for this game in xbased, which changes the x push; written here
// from what it changes, as a hook. The HUD and menus are drawn in 640x480 screen space: the runtime's fit_hud
// narrows each of those draws back to its shape about the center.
#include "widescreen.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "app/app.h"
#include "cpu/x86_context.h"
#include "gpu/backend.h"

namespace widescreen {
uint32_t g_fov = 110;
uint32_t Fov() { return g_fov < 80 ? 80 : g_fov > 130 ? 130 : g_fov; }
}  // namespace widescreen

// 4:3 over the presented frame's shape: 0.75 at 16:9, 0.57 at 21:9, 1 at 4:3, 2.37 on a 9:16 portrait screen
static float WideK() {
    float k = (4.0f / 3.0f) / app::PresentAspect();
    return k > 0.05f && k < 20.0f ? k : 1.0f;
}

// HUD markers (issue #10): the brackets on planes, the objective markers, the lead indicator and the like are 2D
// draws placed where the camera's world-to-screen (0x2B660, thiscall: out float x,y pairs, in xyz points, count; ret
// 0x0C) puts their target. With the widened view that is right for the stretched frame, but fit_hud then narrows
// every 2D draw toward the center (x' = c + (x - c) * k), which pulled the markers off their targets. For the HUD's
// callers only, the hook spreads x out by 1/k so the narrowing lands them back on target, keeping their shape. Not
// for the plane's boost lens (0xCFF73: a lens centre in the frame, drawn unnarrowed) or the other callers.
// Coordinates are relative to the viewport ([camera+0xE3C]+0x34: left, top, right, bottom; split-screen halves);
// -1, -1 means behind the camera and stays. A target in the wide screen's side bands now projects outside the
// 4:3 frame's 0..w, so a caller that tests on-screen-ness may treat it as off screen (to check in game).
static bool HudCaller(uint32_t ret) {
    switch (ret) {
        case 0x121189:  // the unit indicators (enemy / friend brackets): 0x121120
        case 0x121490:  // 0x1213B0, same class
        case 0x1215BD:  // 0x121540, same class
        case 0x115E6F:  // the HUD's activity / offscreen arrows (0x115E30)
        case 0x116BCB:  // ScenePromptUI::Render2D (0x1169D0)
        case 0xD013E:   // the plane's HUD element at +0xAB8 (0xD00E0)
        case 0xD3656:   // the plane's HUD marker sprite at +0xAEC (0xD3350)
            return true;
    }
    return false;
}

// The unit brackets never check for the behind-the-camera result: they round -1, -1 and draw the bracket at the
// viewport's top-left corner (issue #12). A unit counts as visible by its bounding sphere, so a wingman alongside and
// a little behind (its centre behind the camera plane, its sphere still in the wide view) left a bracket stuck there.
// For those callers a point behind the camera is moved far off screen, so the bracket is drawn outside the frame.
static bool BracketCaller(uint32_t ret) { return ret == 0x121189 || ret == 0x121490 || ret == 0x1215BD; }

// at "ret 0x0C" (0x2B7A9) of 0x2B660: ecx = the camera, [esp] = the caller, [esp+4] = out, [esp+0xC] = count
void Widescreen_HudProject(X86Context& ctx, uint8_t* base) {
    uint32_t ret, out, count, vp;
    std::memcpy(&ret, base + ctx.esp, 4);
    if (!HudCaller(ret)) return;
    std::memcpy(&out, base + ctx.esp + 4, 4);
    std::memcpy(&count, base + ctx.esp + 12, 4);
    if (!out || count > 64) return;
    if (BracketCaller(ret)) {
        for (uint32_t i = 0; i < count; i++) {
            float x, y;
            std::memcpy(&x, base + out + i * 8, 4);
            std::memcpy(&y, base + out + i * 8 + 4, 4);
            if (x == -1.0f && y == -1.0f) {
                const float far_off = -100000.0f;
                std::memcpy(base + out + i * 8, &far_off, 4);
                std::memcpy(base + out + i * 8 + 4, &far_off, 4);
            }
        }
    }
    const float k = app::Get().fit_hud ? WideK() : 1.0f;
    const bool fit = std::fabs(k - 1.0f) >= 1e-3f;
    const bool track = app::Get().hud_scale != 100 && gpu::g_hud_scaling.load(std::memory_order_relaxed);
    if (!fit && !track) return;
    std::memcpy(&vp, base + ctx.ecx + 0xE3C, 4);
    if (!out || !vp || count > 64) return;
    int32_t left, top;
    std::memcpy(&left, base + vp + 0x34, 4);
    std::memcpy(&top, base + vp + 0x38, 4);
    // the frame's center: HudFit narrows about the middle of the 4:3 frame the 2D is drawn on, whose width the UI
    // code reads at [0x3219CC]+0x19178 (640)
    uint32_t screen;
    std::memcpy(&screen, base + 0x3219CC, 4);
    int32_t w = 640;
    if (screen) std::memcpy(&w, base + screen + 0x19178, 4);
    if (w <= 0 || w > 8192) w = 640;
    const float c = float(w) / 2, cy = float(w) * 3.0f / 8.0f;  // the 4:3 frame's middle (240 of 480)
    const float kx = std::min(k, 1.0f), ky = std::min(1.0f / k, 1.0f);  // the 2D narrowed across, or down
    for (uint32_t i = 0; i < count; i++) {
        float x, y;
        std::memcpy(&x, base + out + i * 8, 4);
        std::memcpy(&y, base + out + i * 8 + 4, 4);
        if ((x == -1.0f && y == -1.0f) || !std::isfinite(x) || !std::isfinite(y)) continue;  // -1, -1: behind
        if (fit) {
            x = c + (float(left) + x - c) / kx - float(left);
            y = cy + (float(top) + y - cy) / ky - float(top);
            std::memcpy(base + out + i * 8, &x, 4);
            std::memcpy(base + out + i * 8 + 4, &y, 4);
        }
        // The guest rounds these coordinates and adds the viewport origin
        // before drawing the sprite. Keep the same pre-fit space as HudFit.
        if (track && x != -100000.0f) gpu::StreamHudProjection(x + float(left), y + float(top));
    }
}

// before "push eax" at 0x2D56C in the camera's update, about to call the projection 0x31190 (out, fov, aspect, near,
// far; aspect is height over width, x = aspect / tan(fov / 2)): [esp] = the aspect, eax = the viewport's fov
// ([vp+0x44], radians, vertical). The wider frame is a smaller aspect; the fov setting scales tan(fov / 2).
void Widescreen_Projection(X86Context& ctx, uint8_t* base) {
    float aspect, fov;
    std::memcpy(&aspect, base + ctx.esp, 4);
    std::memcpy(&fov, &ctx.eax, 4);
    if (!(aspect > 0.01f && aspect < 100.0f) || !(fov > 0.01f && fov < 3.1f)) return;
    // wider than 4:3 (k < 1) the view widens, its height as the original's (Hor+); narrower (k > 1: 5:4, square,
    // portrait) it grows taller, its width as the original's (Vert+). Never cropped, never stretched
    const float k = WideK();
    aspect *= k;
    float t = std::tan(fov * 0.5f) * float(widescreen::Fov()) / 100.0f;
    if (k > 1.0f) t *= k;
    fov = 2.0f * std::atan(t);
    std::memcpy(base + ctx.esp, &aspect, 4);
    std::memcpy(&ctx.eax, &fov, 4);
}

// The culling frustum (0x7AEB0, called by the camera's update at 0x2D7C3) is built from the viewport's fov and shape
// alone, so it covered only the 4:3 view at the original fov: whatever lay in the wider view's side bands, or above
// and below it at a fov over 100, was culled (the black bars). At 0x7AF2E: [esp+0x18] = the half height at the far
// plane (far * tan(fov / 2)), xmm0 = the width over height that makes the half width; [esp+0x2C] = the caller.
//
// It has one other caller, 0x682E0 (in 0x67EE0): a frustum from a camera's viewport that a list of objects is then
// tested against by their bounding spheres (+0x54), the game's own "in view" pass. Left at 4:3, an object in the
// side bands counted as out of view until it crossed into the 4:3 area, so in the real time cutscenes planes and
// props popped in near the old frame's edges. It is widened the same way.
void Widescreen_Frustum(X86Context& ctx, uint8_t* base) {
    uint32_t ret;
    std::memcpy(&ret, base + ctx.esp + 0x2C, 4);
    if (ret != 0x2D7C8 && ret != 0x682E5) return;
    float half;
    std::memcpy(&half, base + ctx.esp + 0x18, 4);
    const float k = WideK();
    half *= float(widescreen::Fov()) / 100.0f * std::max(k, 1.0f);  // Vert+: taller as the projection
    std::memcpy(base + ctx.esp + 0x18, &half, 4);
    ctx.xmm[0].f[0] /= k;
}
