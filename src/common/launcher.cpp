// Pre-game launcher: a window before the game boots, where the settings that only apply at startup are picked.
// Shown unless launcher = false in settings.toml or --no-launcher is on the command line, and never on the game's own
// relaunches (it restarts its executable to load a mission).
//
// Look and behaviour follow the Blitz recomps' launcher, itself adapted from darkuni's recomp menus
// (https://github.com/darkuni/outrun-arcade-recomp, MIT License, Copyright (c) 2026 darkuni), since reworked for
// ease: the settings in tabs (Tab or the shoulder buttons), each value drawn as what it is (a switch, a picker with
// arrows, an Open button), a description box for the selected row, and a START GAME button always in view (F5 or
// the controller's Start from anywhere). Up/Down to pick, Left/Right/Enter or a click to change; keyboard, mouse or
// controller. Drawn with Dear ImGui on Direct3D 11 in a window of its own, gone before the game's
// opens. The device and window setup follow Dear ImGui's example_win32_directx11 (MIT License).
#include "launcher.h"
#include "game_dump.h"
#include "kbm.h"
#include "download.h"
#include "asset_packs.h"
#include "widescreen.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include <d3d11.h>
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>
#include <imgui.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

#include "app/app.h"
#include "audio/audio.h"
#include "cheats.h"
#include "campaign.h"
#include "core/input.h"
#include "core/log.h"
#include "feedback.h"
#include "fps_overlay.h"
#include "gpu/backend.h"
#include "gpu/fx_viewer.h"
#include "gpu/model_viewer.h"
#include "frame_rate.h"
#include "free_cam.h"
#include "alive_cam.h"
#include "steam_shortcut.h"

namespace launcher {

bool g_show = true;  // settings.toml launcher

namespace {

// colours: the game's 1930s pulp-aviation look, brass and cream on dark walnut under a crimson dusk
const ImU32 kWhite = IM_COL32(246, 234, 206, 255);   // cream: the selected row
const ImU32 kGrey = IM_COL32(184, 162, 128, 255);    // faded tan: the other rows
const ImU32 kAccent = IM_COL32(236, 84, 56, 255);    // crimson: warnings, key capture
const ImU32 kGold = IM_COL32(222, 178, 96, 255);     // brass: titles, borders
const ImU32 kGoldDim = IM_COL32(150, 112, 58, 255);
const ImU32 kHint = IM_COL32(132, 112, 88, 255);
const ImU32 kShadow = IM_COL32(0, 0, 0, 170);

constexpr float kMenuFontSize = 23.1f;  // 21 px + 10%: the text, rows and layout all scale from it
ImFont* g_title_font = nullptr;  // Segoe UI Bold when Windows has it, else the default font

// Both ImGui contexts advance on elapsed time. Only the visible page owns
// control history, so scrolling or reopening cannot animate unrelated rows.
bool FullMotion() { return app::Get().interface_animations == 2; }
bool Animated() { return app::Get().interface_animations != 0; }

float Ease(double t) {
    float x = float(std::clamp(t, 0.0, 1.0));
    return x * x * (3 - 2 * x);
}

struct Tween {
    float value = 0;
    int frame = -2;
    float To(float target) {
        int now = ImGui::GetFrameCount();
        if (!Animated() || now != frame + 1) value = target;
        else value += (target - value) * (1.f - std::exp(-ImGui::GetIO().DeltaTime * (FullMotion() ? 22.f : 38.f)));
        frame = now;
        return value;
    }
};
struct RowMotion { Tween focus, knob, level; };
struct MenuMotion {
    int page = -1, tab = -1;
    double opened = 0, changed = 0, closing = -1;
    float alpha = 1, direction = 1;
    std::vector<RowMotion> rows;
    Tween button, press, bar, left, right;

    void Open() {
        *this = {};
        opened = ImGui::GetTime();
    }
    bool Finished() const {
        return !Animated() || ImGui::GetTime() - closing >= (FullMotion() ? .12 : .07);
    }
    void Layout(int next, int section, ImVec2& a, ImVec2& b) {
        const double now = ImGui::GetTime();
        bool first = page < 0;
        if (next != page || section != tab) {
            if (next != page) left = right = {};
            direction = (next == page ? section < tab : next < page) ? -1.f : 1.f;
            page = next;
            tab = section;
            changed = now;
            rows.clear();
            button = press = {};
        }
        const float entry = Ease((now - opened) / (FullMotion() ? .25 : .09));
        const float reveal = Ease((now - changed) / (FullMotion() ? .17 : .08));
        const float exit = closing < 0 ? 0.f : Ease((now - closing) / (FullMotion() ? .12 : .07));
        alpha = Animated() ? (.12f + .88f * entry) * (.65f + .35f * reveal) * (1 - exit) : 1.f;
        if (FullMotion()) {
            const float fs = ImGui::GetFontSize();
            float dx = changed == opened || first ? 0 : std::round(direction * fs * .62f * (1 - reveal));
            float dy = std::round(fs * .72f * (1 - entry + exit));
            a.x += dx; b.x += dx; a.y += dy; b.y += dy;
        }
    }
    RowMotion& Row(int index) {
        if (rows.size() <= size_t(index)) rows.resize(size_t(index) + 1);
        return rows[size_t(index)];
    }
} motion;

// Custom draw-list colors bypass ImGui style alpha. Limit the fade to
// vertices emitted by this menu, leaving HUD and other overlays alone.
struct MenuFade {
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    int first = bg->VtxBuffer.Size, front = fg->VtxBuffer.Size;
    static void Fade(ImDrawList* dl, int begin) {
        for (int i = begin; i < dl->VtxBuffer.Size; ++i) {
            auto& c = dl->VtxBuffer[i].col;
            c = (c & ~IM_COL32_A_MASK) | (ImU32((c >> IM_COL32_A_SHIFT) * motion.alpha) << IM_COL32_A_SHIFT);
        }
    }
    ~MenuFade() {
        if (motion.alpha < 1.f && Animated()) { Fade(bg, first); Fade(fg, front); }
    }
};

void Glint(ImDrawList* dl, ImVec2 a, ImVec2 b, float phase, float width, int opacity) {
    if (!FullMotion() || b.x <= a.x || phase > 1) return;
    float x = a.x - width + (b.x - a.x + width * 2) * phase;
    ImU32 light = IM_COL32(255, 237, 179, opacity), clear = IM_COL32(255, 237, 179, 0);
    dl->PushClipRect(a, b, true);
    dl->AddRectFilledMultiColor({x-width,a.y}, {x,b.y}, clear, light, light, clear);
    dl->AddRectFilledMultiColor({x,a.y}, {x+width,b.y}, light, clear, clear, light);
    dl->PopClipRect();
}

// A narrow dusk panorama behind the ribbon. Draw with the font atlas white
// pixel, without extra textures or a second rendering pass.
void DrawFlight(ImDrawList* dl, ImVec2 a, ImVec2 b, float fs) {
    if (!FullMotion()) return;
    const double clock = ImGui::GetTime() - motion.opened;
    const float w = b.x - a.x, h = b.y - a.y;
    auto cycle = [clock](double rate, double offset) { return float(std::fmod(clock * rate + offset, 1.0)); };
    dl->PushClipRect(a, b, true);
    ImU32 dusk = IM_COL32(190, 60, 30, 48), clear = IM_COL32(190, 60, 30, 0);
    dl->AddRectFilledMultiColor(a, {b.x,a.y+h*.64f}, clear,clear,dusk,dusk);
    dl->AddRectFilledMultiColor({a.x,a.y+h*.64f}, b, dusk,dusk,clear,clear);
    for (int i = 0; i < 9; ++i) {
        float x = a.x + cycle(.004 + .001 * (i%3), i*.382) * (w+16*fs) - 8*fs;
        float y = a.y + h * (.37f + .09f * (i*7%6));
        for (int j = 0; j < 4; ++j) {
            float radius = fs * (4.8f - j*.86f);
            dl->AddEllipseFilled({x + fs * (j-2)*.63f, y-j*fs*.095f},
                                 {radius, fs*(.105f + .053f*j)}, IM_COL32(249,157,92,10), 0, 20);
        }
    }
    for (int i = 0; i < 30; ++i) {
        float x = a.x + w * cycle(.008, i*.618);
        float p = cycle(.07 + i%4*.011, i*.437);
        dl->AddCircleFilled({x,b.y-p*h}, fs*(.035f+.012f*(i%3)),
                            IM_COL32(255,207,115,int(115*std::sin(3.14159f*p))), 6);
    }
    float lead = a.x - 5*fs + cycle(.037, .20)*(w + 15*fs);
    for (int i = 2; i >= 0; --i) {
        float x = lead - fs * (i == 1 ? 2.7f : i == 2 ? 4.f : 0.f);
        float y = a.y + h*(.34f + .045f*std::sin(float(clock*.65))) + fs*(i == 1 ? -.67f : i == 2 ? .84f : 0.f);
        float u = fs * (i ? .062f : .091f);
        auto pt = [=](float px, float py) { return ImVec2(x+px*u, y+(py-.075f*px)*u); };
        ImU32 ink = IM_COL32(15, 7, 5, i ? 135 : 215);
        dl->AddQuadFilled(pt(-12,-1), pt(9,-2), pt(12,0), pt(-9,1), ink);
        dl->AddTriangleFilled(pt(-11,0), pt(-12,-5), pt(-6,0), ink);
        dl->AddQuadFilled(pt(-7,-8), pt(-4,-8), pt(5,0), pt(0,0), ink);
        dl->AddQuadFilled(pt(-1,0), pt(5,0), pt(-5,8), pt(-9,8), ink);
        dl->AddLine(pt(11,-4),pt(11,4), IM_COL32(255,210,128,75),u*.6f);
        dl->AddLine(pt(-4,-8),pt(5,-1), IM_COL32(255,188,96,110),u*.5f);
    }
    dl->PopClipRect();
}

// the backdrop: a dusk sky fading from crimson to near black, with art-deco sunburst rays rising from below
void DrawBackdrop(ImDrawList* dl, ImVec2 size) {
    ImU32 top = IM_COL32(58, 16, 12, 255), mid = IM_COL32(28, 12, 10, 255), bottom = IM_COL32(10, 7, 6, 255);
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(size.x, size.y * 0.55f), top, top, mid, mid);
    dl->AddRectFilledMultiColor(ImVec2(0, size.y * 0.55f), size, mid, mid, bottom, bottom);
    ImVec2 c(size.x * 0.5f, size.y * 1.15f);
    float r = std::max(size.x, size.y) * 1.6f;
    const int kRays = 36;
    for (int i = 0; i < kRays; i += 2) {
        float a0 = 3.14159265f * (1.0f + float(i) / kRays), a1 = 3.14159265f * (1.0f + float(i + 1) / kRays);
        dl->AddTriangleFilled(c, ImVec2(c.x + std::cos(a0) * r, c.y + std::sin(a0) * r),
                              ImVec2(c.x + std::cos(a1) * r, c.y + std::sin(a1) * r), IM_COL32(255, 170, 90, 9));
    }
    // a vignette darkens the edges
    float e = size.x * 0.18f;
    ImU32 dark = IM_COL32(0, 0, 0, 150), clear = IM_COL32(0, 0, 0, 0);
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(e, size.y), dark, clear, clear, dark);
    dl->AddRectFilledMultiColor(ImVec2(size.x - e, 0), size, clear, dark, dark, clear);
}

// a panel: dark walnut, a double brass border with stepped art-deco corners
void DrawPanel(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float fs, float scale) {
    float t = std::max(1.0f, scale);
    dl->AddRectFilled(ImVec2(p0.x + fs * 0.4f, p0.y + fs * 0.5f), ImVec2(p1.x + fs * 0.4f, p1.y + fs * 0.5f),
                      IM_COL32(0, 0, 0, 110));  // drop shadow
    dl->AddRectFilledMultiColor(p0, p1, IM_COL32(40, 25, 18, 245), IM_COL32(40, 25, 18, 245),
                                IM_COL32(20, 12, 9, 245), IM_COL32(20, 12, 9, 245));
    dl->AddRect(p0, p1, kGold, 0, 0, t * 2);
    float in = fs * 0.35f;
    dl->AddRect(ImVec2(p0.x + in, p0.y + in), ImVec2(p1.x - in, p1.y - in), kGoldDim, 0, 0, t);
    // stepped corners: three brass steps at each corner
    float s = fs * 0.45f;
    for (int corner = 0; corner < 4; corner++) {
        float sx = corner & 1 ? -1.0f : 1.0f, sy = corner & 2 ? -1.0f : 1.0f;
        ImVec2 o(corner & 1 ? p1.x - in : p0.x + in, corner & 2 ? p1.y - in : p0.y + in);
        for (int k = 1; k <= 3; k++) {
            ImVec2 pts[3] = {ImVec2(o.x + sx * s * k, o.y), ImVec2(o.x + sx * s * k, o.y + sy * s * (4 - k)),
                             ImVec2(o.x, o.y + sy * s * (4 - k))};
            dl->AddPolyline(pts, 3, k == 3 ? kGold : kGoldDim, 0, t);
        }
    }
}

// a brass rule with a diamond in the middle
void DrawRule(ImDrawList* dl, float x0, float x1, float y, float fs, float scale) {
    float t = std::max(1.0f, scale), m = (x0 + x1) / 2, d = fs * 0.28f;
    dl->AddLine(ImVec2(x0, y), ImVec2(m - d * 2, y), kGoldDim, t);
    dl->AddLine(ImVec2(m + d * 2, y), ImVec2(x1, y), kGoldDim, t);
    dl->AddQuadFilled(ImVec2(m, y - d), ImVec2(m + d, y), ImVec2(m, y + d), ImVec2(m - d, y), kGold);
}

// the selected row: a crimson bar fading to the right, a brass edge on the left
void DrawHighlight(ImDrawList* dl, ImVec2 a, ImVec2 b, float fs, float scale, float strength) {
    ImU32 l = IM_COL32(150, 30, 22, int(235*strength)), r = IM_COL32(70, 16, 12, int(200*strength));
    dl->AddRectFilledMultiColor(a, b, l, r, r, l);
    float edge = FullMotion() ? .65f + .35f * strength : 1.f;
    dl->AddRectFilled(a, ImVec2(a.x + std::max(2.0f, fs * .18f)*edge, b.y), IM_COL32(222,178,96,int(255*strength)));
    dl->AddLine(ImVec2(a.x, b.y - 1), ImVec2(b.x, b.y - 1), IM_COL32(222, 178, 96, int(90*strength)), std::max(1.0f, scale));
    Glint(dl, a, {b.x,a.y+std::max(1.f,scale)}, float(std::fmod(ImGui::GetTime(), 3.6)/2.5), fs*7, int(190*strength));
}

// letter-spaced capitals, centred on x
void DrawSpaced(ImDrawList* dl, ImFont* font, float size, float cx, float y, ImU32 col, const char* text, float gap) {
    float w = 0;
    for (const char* c = text; *c; c++) w += font->CalcTextSizeA(size, FLT_MAX, 0, c, c + 1).x + gap;
    float x = cx - (w - gap) / 2;
    for (const char* c = text; *c; c++) {
        dl->AddText(font, size, ImVec2(x, y), col, c, c + 1);
        x += font->CalcTextSizeA(size, FLT_MAX, 0, c, c + 1).x + gap;
    }
}

// the title block: the title (RED SKIES) in brass on a crimson ribbon with deco wings, the subtitle below
void DrawTitle(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float fs, float scale, const char* title, const char* sub) {
    ImFont* tf = g_title_font ? g_title_font : ImGui::GetFont();
    float ts = fs * 1.9f, cx = (p0.x + p1.x) / 2, y = p0.y + fs * 0.75f;
    float tw = 0;
    for (const char* c = title; *c; c++) tw += tf->CalcTextSizeA(ts, FLT_MAX, 0, c, c + 1).x + fs * 0.25f;
    float rh = ts * 1.2f, rw = tw / 2 + fs * 1.4f;
    ImVec2 r0(cx - rw, y - ts * 0.1f), r1(cx + rw, y - ts * 0.1f + rh);
    float notch = rh * 0.5f;
    DrawFlight(dl, {p0.x + fs*.6f,p0.y + fs*.6f}, {p1.x - fs*.6f,p0.y + fs*4.4f}, fs);
    // the ribbon's tails with a notch, then its band
    ImU32 deep = IM_COL32(96, 16, 12, 255), band = IM_COL32(150, 26, 20, 255);
    for (int side = -1; side <= 1; side += 2) {
        float x0 = side < 0 ? r0.x : r1.x, x1 = x0 + side * fs * 1.6f;
        float top = r0.y + rh * 0.2f, bot = r1.y + rh * 0.2f, mid = (top + bot) / 2, xn = x1 - side * notch * 0.7f;
        ImVec2 upper[4] = {ImVec2(x0, top), ImVec2(x1, top), ImVec2(xn, mid), ImVec2(x0, mid)};
        ImVec2 lower[4] = {ImVec2(x0, mid), ImVec2(xn, mid), ImVec2(x1, bot), ImVec2(x0, bot)};
        dl->AddConvexPolyFilled(upper, 4, deep);
        dl->AddConvexPolyFilled(lower, 4, deep);
        // the wings: three brass lines sweeping out from the ribbon
        for (int k = 0; k < 3; k++) {
            float wy = r0.y + rh * (0.35f + k * 0.15f), len = fs * (5.0f - k * 1.2f);
            dl->AddLine(ImVec2(x1 + side * fs * 0.5f, wy), ImVec2(x1 + side * (fs * 0.5f + len), wy), k == 0 ? kGold : kGoldDim,
                        std::max(1.0f, scale) * (k == 0 ? 2.0f : 1.0f));
        }
    }
    dl->AddRectFilledMultiColor(r0, r1, band, band, deep, deep);
    dl->AddRect(r0, r1, kGold, 0, 0, std::max(1.0f, scale));
    DrawSpaced(dl, tf, ts, cx + fs * 0.06f, y + fs * 0.08f, kShadow, title, fs * 0.25f);
    DrawSpaced(dl, tf, ts, cx, y, kGold, title, fs * 0.25f);
    Glint(dl, r0, r1, float(std::fmod(ImGui::GetTime() - motion.opened, 7.0) / 1.35), fs*1.65f, 56);
    DrawSpaced(dl, ImGui::GetFont(), fs * 0.85f, cx, r1.y + fs * 0.45f, kWhite, sub, fs * 0.22f);
}

struct Choice {
    uint32_t value;
    const char* label;
};

const Choice kDisplay[] = {{uint32_t(app::DisplayMode::Borderless), "Borderless"},
                           {uint32_t(app::DisplayMode::Fullscreen), "Fullscreen"},
                           {uint32_t(app::DisplayMode::Windowed), "Windowed"}};
const uint32_t kResolutions[][2] = {{0, 0},       {1280, 720},  {1600, 900},  {1920, 1080}, {2560, 1080},
                                    {2560, 1440}, {3440, 1440}, {3840, 1600}, {3840, 2160}, {5120, 1440}};
const Choice kRender[] = {{50, "50%"},  {75, "75%"},   {100, "100% (native)"}, {150, "150% (1.5x supersampling)"},
                          {200, "200% (2x supersampling)"}, {300, "300% (3x supersampling)"}};
const Choice kAniso[] = {{0, "Game default"}, {2, "2x"}, {4, "4x"}, {8, "8x"}, {16, "16x"}};
const Choice kAnimations[] = {{0, "Off"}, {1, "Reduced"}, {2, "Full"}};
const Choice kFovs[] = {{80, "80%"}, {90, "90%"}, {100, "100% (original)"}, {110, "110%"}, {120, "120%"}, {130, "130%"}};
const Choice kSways[] = {{0, "Off"}, {25, "25%"}, {50, "50%"}, {75, "75%"}, {100, "100% (original)"}};
const Choice kAlives[] = {{0, "Off"}, {25, "25%"}, {50, "50%"}, {75, "75%"}, {100, "100%"}, {150, "150%"}, {200, "200%"}};
const Choice kDevices[] = {{0, "Auto"}, {1, "Controller"}, {2, "Keyboard and mouse"}};
const Choice kKeyPlayers[] = {{1, "Player 1"}, {2, "Player 2"}, {3, "Player 3"}, {4, "Player 4"}};
const Choice kMouseModes[] = {{0, "Off"}, {1, "Left stick (steer)"}, {2, "Right stick (roll, maneuvers)"}};
// the screenshot key's choices: keys the game leaves free (F2 the FPS counter, F4 ray traced shadows, F5 to F10 the
// cheats and the sky, F11 the water, Insert the menu); F12 always saves one too
const Choice kShotKeys[] = {{VK_F3, "F3"},          {VK_SNAPSHOT, "Print Screen"}, {VK_SCROLL, "Scroll Lock"},
                            {VK_PAUSE, "Pause"},    {VK_HOME, "Home"},             {VK_END, "End"},
                            {VK_PRIOR, "Page Up"},  {VK_NEXT, "Page Down"},        {VK_DELETE, "Delete"}};
// the vanilla visuals key's choices: keys the game leaves free, as the screenshot key's
const Choice kVanillaKeys[] = {{VK_DELETE, "Delete"},  {VK_HOME, "Home"},   {VK_END, "End"},
                               {VK_PRIOR, "Page Up"},  {VK_NEXT, "Page Down"}, {VK_PAUSE, "Pause"},
                               {VK_SCROLL, "Scroll Lock"}, {VK_F3, "F3"}};
const Choice kShotHdrs[] = {{0, "SDR and HDR"}, {1, "HDR only"}, {2, "SDR only"}};
const Choice kShotHdrFormats[] = {{0, "PNG and JPEG XR"}, {1, "PNG"}, {2, "JPEG XR (lossless)"}};
const Choice kMice[] = {{50, "50%"}, {75, "75%"}, {100, "100%"}, {150, "150%"}, {200, "200%"}, {300, "300%"}};
const Choice kLanguages[] = {{1, "English"}, {3, "German (text and voices)"}, {4, "French (text and voices)"},
                             {7, "Korean (text)"}, {8, "Chinese, traditional (text)"}};
const Choice kDraws[] = {{100, "100% (original)"}, {150, "150%"}, {200, "200%"}, {250, "250%"}, {300, "300%"},
                         {400, "400%"}, {500, "500%"}};
// anti-aliasing: the upscalers at native resolution (quality "native"), or none
struct AaMode {
    const char* upscaler;
    const char* label;
};
const AaMode kAaModes[] = {{"auto", "Auto (best for your GPU)"},
                           {"dlss", "NVIDIA DLAA"},
                           {"fsr", "AMD FSR Native AA"},
                           {"xess", "Intel XeSS Native AA"},
                           {"off", "Off"}};
// the mode the settings make, or -1 while an upscaler renders below native (set on the Advanced graphics page)
int AaIndex(const app::Settings& s) {
    if (s.upscaler != "off" && s.upscaler_quality != "native") return -1;
    for (size_t i = 0; i < std::size(kAaModes); i++)
        if (s.upscaler == kAaModes[i].upscaler) return int(i);
    return 0;
}
const Choice kAudio[] = {{0, "Automatic"}, {1, "Stereo"}, {2, "5.1 surround"}, {3, "Mono"}};

// every setting and action of the main panel; the tabs (Tabs) group them
enum Row {
    kStart, kGame,
    // CHEATS
    kCheatPlanes, kCheatKeys, kCheatAmmo, kCheatBoost, kCheatHealth, kCheatMoney, kCheatTokens,
    // CONTROLS
    kCrash, kDevice, kBindings, kFreeCamPage, kKeyPlayer, kMouseMode, kMousePitch, kMouse, kTriggers,
    // DISPLAY
    kAspect, kDisplayMode, kFpsCounter, kFpsScale, kShotKey, kVanillaKey, kShotHdr, kShotHdrFormat, kDiagnostics, kHud, kHudScale, kTargetMarkers, kHudOverride, kShowHud, kRenderRes, kResolution,
    kVsync, kAnimationsRow, kPacingPage,
    // GRAPHICS
    kDumpGame, kDumpCodec, kAntiAlias, kSway, kAliveCam, kAliveMotion, kAliveShake, kDrawDistance, kFov, kModernPage, kFiltering, kTextures,
    kMeshes, kDumpMeshes, kVideoUpscale, kDumpSort, kPacksPage,
    // LAUNCHER
    kLauncherAtStart, kAddToSteam, kReset,
    // SOUND AND LANGUAGE
    kAudioOut, kLanguage, kSubsPage, kSkipIntro,
    kQuit, kRows };

template <size_t N>
int IndexOf(const Choice (&c)[N], uint32_t v) {
    for (size_t i = 0; i < N; i++)
        if (c[i].value == v) return int(i);
    return 0;
}
template <size_t N>
uint32_t Step(const Choice (&c)[N], uint32_t v, int d) {
    return c[(IndexOf(c, v) + d + int(N)) % int(N)].value;
}

HWND g_hwnd = nullptr;
int g_input_cooldown = 0;  // frames that ignore input after the file dialog closes
bool g_reset_armed = false;  // Reset settings: the first Enter asks, the second resets

// a path as UTF-8 in a std::string (C++20's u8string is std::u8string)
std::string Utf8(const std::filesystem::path& p) {
    std::u8string u = p.u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

// the game the player chose (game_path); nothing is assumed: blank until they pick one. Probed once per change
struct GameState {
    std::filesystem::path path;
    app::GameProbe probe = app::GameProbe::Missing;
    bool probed = false;
} g_game;

void ProbeGame() {
    const app::Settings& s = app::Get();
    g_game.path = s.game_path.empty() ? std::filesystem::path() : std::filesystem::path(std::u8string(s.game_path.begin(), s.game_path.end()));
    g_game.probe = g_game.path.empty() ? app::GameProbe::Missing : app::ProbeGame(g_game.path);
    g_game.probed = true;
}

bool GameReady() { return g_game.probe != app::GameProbe::Missing; }

// the Dump row: whether a run wrote everything, looked at again after each run
struct DumpState {
    bool running = false, done = false;
};
DumpState DumpRow() {
    static bool was_running = true, done = false;
    bool running = game_dump::Running();
    if (was_running && !running) done = game_dump::Done();
    was_running = running;
    return {running, done};
}

// a file dialog for the disc image or the extracted game's default.xbe; true when a game was picked
bool BrowseGame() {
    wchar_t file[MAX_PATH] = {};
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = g_hwnd;
    of.lpstrFilter = L"Crimson Skies disc image or default.xbe\0*.iso;default.xbe\0Disc image (*.iso)\0*.iso\0All files\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH;
    of.lpstrTitle = L"Choose your Crimson Skies: High Road to Revenge disc image (.iso) or default.xbe";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    bool picked = GetOpenFileNameW(&of) != 0;
    // the key or click that closed the dialog (Enter, the double-click's second click) must not reach the launcher:
    // it would select the Game row again and reopen the dialog
    MSG m;
    while (PeekMessageW(&m, g_hwnd, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE)) {}
    while (PeekMessageW(&m, g_hwnd, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE)) {}
    ImGuiIO& io = ImGui::GetIO();
    io.ClearEventsQueue();
    io.ClearInputKeys();
    io.ClearInputMouse();
    g_input_cooldown = 15;
    if (!picked) return false;
    std::filesystem::path chosen(file);
    if (chosen.filename() == L"default.xbe") chosen = chosen.parent_path();  // an extracted game: its folder
    app::Get().game_path = Utf8(chosen);
    app::Save();
    ProbeGame();
    return true;
}

std::string ShortPath(const std::filesystem::path& p, size_t max) {
    std::string s = Utf8(p);
    return s.size() <= max ? s : "..." + s.substr(s.size() - (max - 3));
}

int ResolutionIndex(const app::Settings& s) {
    for (size_t i = 0; i < std::size(kResolutions); i++)
        if (kResolutions[i][0] == s.width && kResolutions[i][1] == s.height) return int(i);
    return 0;
}

const char* Label(int row) {
    switch (row) {
        case kStart: return "START GAME";
        case kGame: return "Game";
        case kDisplayMode: return "Display mode";
        case kResolution: return "Resolution";
        case kAspect: return "Aspect ratio";
        case kRenderRes: return "Render resolution";
        case kAntiAlias: return "Anti-aliasing";
        case kFiltering: return "Texture filtering";
        case kMeshes: return "Mesh pack";
        case kPacksPage: return "Pack settings and tools";
        case kDumpMeshes: return "Dump meshes";
        case kTextures: return "Texture pack";
        case kDumpSort: return "Sort dumped textures";
        case kVideoUpscale: return "Video upscaling";
        case kDumpGame: return "Dump textures and videos";
        case kDumpCodec: return "Dump videos as";
        case kDrawDistance: return "Draw distance";
        case kModernPage: return "Advanced graphics";
        case kPacingPage: return "Frame pacing and latency";
        case kSubsPage: return "Subtitles and captions";
        case kAnimationsRow: return "Interface animations";
        case kVsync: return "VSync";
        case kFov: return "Field of view";
        case kHud: return "HUD shape";
        case kTargetMarkers: return "HD 2D";
        case kHudOverride: return "HUD texture override";
        case kHudScale: return "HUD size";
        case kFpsScale: return "FPS counter size";
        case kShotKey: return "Screenshot key";
        case kVanillaKey: return "Vanilla visuals key";
        case kShotHdr: return "HDR screenshots";
        case kShotHdrFormat: return "HDR screenshot format";
        case kShowHud: return "HUD";
        case kSway: return "Camera sway";
        case kAliveCam: return "Alive camera";
        case kAliveMotion: return "Alive camera motion";
        case kAliveShake: return "Alive camera shake";
        case kFpsCounter: return "FPS counter";
        case kDiagnostics: return "Diagnostics and logs";
        case kDevice: return "Input device";
        case kKeyPlayer: return "Keyboard player";
        case kBindings: return "Key bindings";
        case kFreeCamPage: return "Free camera settings";
        case kMouseMode: return "Mouse moves";
        case kMouse: return "Mouse sensitivity";
        case kMousePitch: return "Mouse pitch";
        case kTriggers: return "Trigger rumble";
        case kCrash: return "Crash rumble";
        case kCheatHealth: return "Unlimited health";
        case kCheatAmmo: return "Unlimited ammo";
        case kCheatBoost: return "Unlimited boost";
        case kCheatPlanes: return "All planes";
        case kCheatMoney: return "Unlimited money";
        case kCheatTokens: return "Unlimited tokens";
        case kCheatKeys: return "Cheat keys in game";
        case kAudioOut: return "Audio output";
        case kLanguage: return "Language";
        case kLauncherAtStart: return "Launcher at startup";
        case kSkipIntro: return "Skip intro";
        case kAddToSteam: return "Add to Steam";
        case kReset: return "Reset settings";
        case kQuit: return "Quit";
    }
    return "";
}


// The dump's progress, shown on every page above the note while it runs and for a few seconds after it ends: a bar,
// percent, time so far and time left, and what it is doing now
struct DumpStrip {
    bool shown = false, running = false, failed = false;
    double p = 0, start_t = 0, start_p = 0, ended_t = -1e9;
};
DumpStrip g_strip;

void UpdateDumpStrip() {
    DumpStrip& s = g_strip;
    double now = ImGui::GetTime();
    bool running = game_dump::Running();
    if (running && !s.running) {
        s.start_t = now;
        s.start_p = game_dump::Progress();
    }
    if (!running && s.running) s.ended_t = now;
    s.running = running;
    s.failed = !running && game_dump::Failed();
    if (running) s.p = std::clamp(game_dump::Progress(), 0.0, 1.0);
    s.shown = running || now - s.ended_t < (s.failed ? 30.0 : 8.0);
}

// a page's note under its rule: wrapped to the panel's width, at most three lines
void DrawNote(ImDrawList* dl, float x0, float x1, float y, float y_end, const char* text) {
    dl->PushClipRect(ImVec2(x0, y), ImVec2(x1, y_end), true);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(x0, y), kGrey, text, nullptr, x1 - x0);
    dl->PopClipRect();
}

float DumpStripHeight(float fs) { return g_strip.shown ? fs * 3.4f : 0.0f; }

std::string Duration(double sec) {
    char b[48];
    long s = long(sec + 0.5);
    if (s >= 86400) std::snprintf(b, sizeof b, "%ldd %ldh", s / 86400, s % 86400 / 3600);
    else if (s >= 3600) std::snprintf(b, sizeof b, "%ldh %02ldm", s / 3600, s % 3600 / 60);
    else if (s >= 60) std::snprintf(b, sizeof b, "%ldm %02lds", s / 60, s % 60);
    else std::snprintf(b, sizeof b, "%lds", s);
    return b;
}

void DrawDumpStrip(ImDrawList* dl, float x0, float x1, float y, float fs, float scale) {
    const DumpStrip& s = g_strip;
    if (!s.shown) return;
    const char* name = "Dumping textures and videos";
    dl->PushClipRect(ImVec2(x0, y), ImVec2(x1, y + fs * 3.4f), true);
    char head[160];
    double now = ImGui::GetTime(), elapsed = (s.running ? now : s.ended_t) - s.start_t;
    if (s.running) std::snprintf(head, sizeof head, "%s  -  %d%%", name, int(s.p * 100));
    else std::snprintf(head, sizeof head, "%s  -  %s", name, s.failed ? "stopped" : "done");
    dl->AddText(ImVec2(x0, y + fs * 0.2f), s.failed ? kAccent : kGold, head);
    std::string times = Duration(std::max(0.0, elapsed));
    double gained = s.p - s.start_p;
    if (s.running && elapsed > 15 && gained > 0.002)
        times += "  -  about " + Duration(elapsed * (1 - s.p) / gained) + " left";
    else if (s.running) times += "  -  working out the time left";
    float tw = ImGui::CalcTextSize(times.c_str()).x;
    dl->AddText(ImVec2(x1 - tw, y + fs * 0.2f), kGrey, times.c_str());
    // the bar: a dark track, a brass fill, a thin edge
    float by = y + fs * 1.45f, bh = std::max(3.0f, fs * 0.45f), t = std::max(1.0f, scale);
    dl->AddRectFilled(ImVec2(x0, by), ImVec2(x1, by + bh), IM_COL32(30, 18, 12, 220));
    float fill = s.running ? float(s.p) : s.failed ? float(s.p) : 1.0f;
    fill = motion.bar.To(std::clamp(fill, 0.f, 1.f));
    if (fill > 0) dl->AddRectFilled(ImVec2(x0, by), ImVec2(x0 + (x1 - x0) * fill, by + bh), s.failed ? kAccent : kGold);
    if (s.running) Glint(dl, {x0,by}, {x0+(x1-x0)*fill,by+bh}, float(std::fmod(now,1.6)/1.6), fs*4, 165);
    dl->AddRect(ImVec2(x0, by), ImVec2(x1, by + bh), kGoldDim, 0, 0, t);
    dl->AddText(ImVec2(x0, by + bh + fs * 0.3f), kGrey, game_dump::Message().c_str());
    dl->PopClipRect();
}

// a size for people: 850 MB, 1.4 GB
std::string SizeText(uint64_t b) {
    char t[32];
    if (b >= (1ull << 30)) std::snprintf(t, sizeof t, "%.1f GB", double(b) / (1ull << 30));
    else std::snprintf(t, sizeof t, "%.0f MB", std::max(1.0, double(b) / (1 << 20)));
    return t;
}

// what the dump writes and what is there: textures, videos in the chosen format, disk space
std::string DumpSizes() {
    game_dump::Sizes z = game_dump::Estimate();
    if (!z.ready) return "Measuring what the dump writes...";
    if (z.textures == 0 && z.videos == 0) return z.error;
    bool mp4 = app::Get().dump_video_format == 1;
    uint64_t videos = mp4 ? z.videos_mp4 : z.videos_raw;
    char t[512];
    std::snprintf(t, sizeof t,
                  "Size: about %s in all. Textures: %zu PNGs, about %s (%zu written). Videos: %zu, %d min, %s%s as %s "
                  "(%zu written). In the dumps folders now: %s. Free on the drive: %s.",
                  SizeText(z.textures_bytes + videos).c_str(), z.textures, SizeText(z.textures_bytes).c_str(),
                  z.textures_written, z.videos, int(z.video_seconds / 60 + 0.5), mp4 ? "about " : "",
                  SizeText(videos).c_str(), mp4 ? "lossless MP4" : "Bink files", z.videos_written,
                  SizeText(z.written_bytes).c_str(), SizeText(z.free_bytes).c_str());
    std::string s = t;
    if (z.free_bytes && z.free_bytes < z.textures_bytes + videos) s += " Not enough free space for all of it.";
    return s;
}

// the Add to Steam row: Steam's state, looked at again every 2 seconds (the registry and the shortcuts files)
steam_shortcut::State g_steam = steam_shortcut::State::Unknown;
double g_steam_at = 0;
steam_shortcut::State SteamState() {
    double now = ImGui::GetTime();
    if (g_steam == steam_shortcut::State::Unknown || now >= g_steam_at) {
        g_steam = steam_shortcut::Check();
        g_steam_at = now + 2.0;
    }
    return g_steam;
}
// Enter or a click on Add to Steam
void SteamAction() {
    g_steam = steam_shortcut::Add();
    g_steam_at = ImGui::GetTime() + 2.0;
}

const char* Note(int row) {
    switch (row) {
        case kStart:
            return GameReady() ? "Start Red Skies with these settings."
                               : "Choose your game first: the Game row on the Game tab.";
        case kGame:
            switch (g_game.probe) {
                case app::GameProbe::Match: return "Your disc image or game folder. Enter or a click picks another.";
                case app::GameProbe::OtherRelease: return "A different release than this build was made for: it may crash. Enter to pick another.";
                default: return "No game chosen yet. Enter or a click: pick your disc image (.iso), or default.xbe in your extracted game folder.";
            }
        case kDisplayMode: return "Borderless fullscreen, exclusive fullscreen or a window.";
        case kResolution: return "The window's size. Desktop follows your screen.";
        case kAspect: return "Fill uses your screen's shape. Original 4:3 shows the game as on a 4:3 TV, bars at the sides.";
        case kRenderRes: return "Of the output height. Above 100% renders bigger and scales down: smooth edges, more GPU.";
        case kAntiAlias:
            return "Temporal anti-aliasing at full resolution from your graphics card's maker: NVIDIA DLAA (RTX), AMD FSR "
                   "Native AA (FSR 4 on RX 9000, FSR 3.1 on any card) or Intel XeSS Native AA (any card). Auto picks yours; "
                   "one that can't run on your card falls back to another. Upscaling instead is on the Advanced graphics page.";
        case kFiltering: return "Anisotropic filtering: sharper textures at an angle, like the ground below you.";
        case kPacksPage: return "Configure meshes, texture processing, materials, normals and parallax.";
        case kMeshes: return "Load matching OBJ and RSM files from meshes\\replacement beside RedSkies.exe.";
        case kDumpMeshes: return "Automatically save original 3D meshes as OBJ files in meshes\\dumps during play. Works with Mesh pack off.";
        case kTextures: return "Use replacement textures, HD 2D and fonts. Restart to reload fonts. Save also captures original textures.";
        case kVideoUpscale: return "Cutscenes and stills: bicubic upscaling and deinterlacing instead of a plain stretch.";
        case kDumpSort:
            return "On: dumped textures go into four folders in textures\\dumps by what the game draws with them: "
                   "particles (smoke, fire, sparks, glows), hud (the flight's 2D), menus (other 2D: menus, text) and "
                   "world (on 3D models). The disc dump above sorts by what the game was seen drawing, else by each "
                   "texture's original name. Off: all in one folder.";
        case kDumpCodec: {
            static std::string note;  // the returned pointer outlives this frame's call
            game_dump::Sizes z = game_dump::Estimate();
            std::string raw = z.ready && z.videos ? " (" + SizeText(z.videos_raw) + ")" : "";
            std::string mp4 = z.ready && z.videos ? " (about " + SizeText(z.videos_mp4) + ")" : "";
            note = "Raw" + raw + ": each cutscene's Bink file (.bik) copied as it is, in seconds. MP4" + mp4 +
                   ": converted with nothing lost (lossless H.264 and ALAC sound, FFmpeg's fastest settings; FFmpeg, "
                   "119 MB, downloaded once), for editing and upscaling. Videos already in movies\\dumps stay: delete "
                   "them to write them again.";
            return note.c_str();
        }
        case kDumpGame: {
            static std::string note;  // the returned pointer outlives this frame's call
            DumpState st = DumpRow();
            if (st.running) note = game_dump::Message() + "   Enter stops; what is written stays.";
            else if (game_dump::Failed()) note = game_dump::Message() + "   Enter carries on.";
            else if (st.done)
                note = "Every texture is in textures\\dumps and every cutscene in movies\\dumps. An edited copy under the same name in textures\\replacement or movies\\replacement is used instead, a cutscene's with its own sound if it has a track. Enter writes what is missing again. " + DumpSizes();
            else
                note = "Writes every texture in the game's level files as a PNG into textures\\dumps, and every cutscene into movies\\dumps: as it is (its Bink .bik file) or as lossless MP4 (Dump videos as). Edited copies go into textures\\replacement (same names) and movies\\replacement (as <name>.mp4). " + DumpSizes();
            return note.c_str();
        }
        case kDrawDistance: return "Extends world visibility, fog and detail on transparent surfaces such as railings and foliage. 100% uses the original range. Higher settings can reduce performance.";
        case kModernPage: return "Lighting, XeGTAO, reflections, shadows, upscaling, sky, water and HDR.";
        case kPacingPage: return "FPS cap, NVIDIA Reflex, AMD Anti-Lag 2 or Intel XeLL, the frame limiter, timer and thread priority.";
        case kSubsPage: return "Subtitles under the speaker's plane or on the screen's edge toward them, captions for sounds and music.";
        case kAnimationsRow: return "Full adds moving skies, aircraft and sliding panels. Reduced keeps short fades and control feedback. Off makes changes instant.";
        case kVsync: return "Wait for the monitor's refresh. Off can tear.";
        case kSway: return "The camera's turbulence sway. Lower it if the motion makes you feel sick.";
        case kAliveCam: return "The camera reacts to your plane: it leans into turns, kicks with your guns, shakes when you are hit or crash, and pulls back when you boost.";
        case kAliveMotion: return "How much the camera leans, swings and drifts with your turns, pitch and speed.";
        case kAliveShake: return "How hard your guns, rockets, hits, crashes and the afterburner shake the camera.";
        case kFov: return "How much of the world you see. Wider can help with motion sickness.";
        case kHud: return "On wide screens: Fit keeps the HUD and menus in shape, centered. Stretch fills the width.";
        case kTargetMarkers: return "Draws the HUD with shaders at your screen's resolution, in the originals' colours: target brackets, pointers and gunsights, the dials and gauges, radar and map frames, map symbols, numerals, weapon icons, the boss meter, the threat arrow and the pause panel. Text, the level maps and the menus' pictures (the title screen's logo, rating and start prompt, panels and icons) are drawn sharp from their own textures. Off uses the original sprites or your texture pack.";
        case kHudOverride: return "With HD 2D on: On lets a texture pack's (upscaled or PBR) HUD images replace the shader-drawn HUD where the pack has them. Off keeps the shader-drawn HUD.";
        case kShowHud: return "The game's HUD in missions: the radar, gauges, markers and messages. Off hides them for a clean view; the game's menus still show.";
        case kFpsCounter: return "Frame rate in the corner. F2 in game steps it through full, compact and off, and turns this setting on or off with it.";
        case kHudScale:
            return "Makes the HUD bigger or smaller, every part in its own shape. Gauges, the radar and the score grow "
                   "from their own corner or edge and stay on screen; target brackets, the aim and messages grow where "
                   "they are; centred titles keep their centre. Full-screen pictures and videos keep their size.";
        case kDiagnostics: return "Session logs in logs\\ and the renderer's timing diagnostics. Off writes no logs and skips the timers for a little more speed. Turn it on before reporting a problem.";
        case kVanillaKey: return "Switches between the original game's visuals and Red Skies' in game, as the button in the menu's top left corner does. Your settings are kept and come back when you switch again.";
        case kShotKey: return "Saves the picture, without the FPS counter or this menu, in the screenshots folder beside the exe. F12 always does too.";
        case kShotHdr: return "With HDR on: the SDR PNG is the game's SDR picture; the HDR file is the picture as your HDR screen shows it.";
        case kShotHdrFormat: return "The HDR picture's file, both lossless: the HDR PNG (_hdr.png) shows as HDR in Chrome and Edge; the JPEG XR (.jxr) in Windows Photos and the Xbox Game Bar. Other viewers show either washed out.";
        case kFpsScale: return "The size of the FPS counter and the on-screen notes (screenshots and the like), on top of your screen's scale.";
        case kDevice: return "Auto: both work, and the controller only vibrates when you used it last.";
        case kKeyPlayer: return "Local multiplayer: Player 2 puts the keyboard and mouse beside controller 1 (player 1).";
        case kBindings: return "Enter or a click: choose the keys for every control, and one for each aerial maneuver.";
        case kFreeCamPage: return "The free camera flies away from your plane while the game is paused by the in-game menu (Insert): its speed, look and keys.";
        case kMouseMode: return "Right stick: a quick mouse move down does the Immelmann. Ctrl (rebindable) holds it.";
        case kMouse: return "How far moving the mouse pushes the stick.";
        case kMousePitch: return "With the mouse on the left stick: moving it up and down pitches the nose too.";
        case kTriggers: return "Xbox One / Series controllers: the triggers vibrate with the guns, afterburner and crashes.";
        case kCrash: return "Makes crashes a strong jolt; the game's own crash rumble is very short.";
        case kCheatHealth: return "The game's own god cheat, on from the next time you spawn.";
        case kCheatAmmo: return "Your secondary weapon (rockets and the like) never runs out.";
        case kCheatBoost: return "Your afterburner never runs out.";
        case kCheatPlanes: return "Every plane unlocked and upgradable. Your save keeps its own unlocks, plus any upgrades you buy.";
        case kCheatMoney: return "999,999 money and buying costs nothing. Your save keeps its real money.";
        case kCheatTokens: return "999 upgrade tokens and upgrades cost none. Your save keeps its real tokens.";
        case kCheatKeys: return "F5 health, F6 ammo, F7 boost, F8 planes, F9 money, F10 tokens turn each cheat on or off while you play.";
        case kAudioOut: return "Automatic follows your Windows speaker setup.";
        case kLanguage: return "The game's language. Korean and Chinese have English voices.";
        case kLauncherAtStart: return "Off starts the game directly. Back on: launcher = true in settings.toml.";
        case kSkipIntro: return "On goes straight to the start menu: no logo or attract movies when the game starts.";
        case kAddToSteam: SteamState(); return steam_shortcut::Detail().c_str();
        case kReset:
            return g_reset_armed ? "Enter again: every setting back to its default. Your game, key bindings and saves stay."
                                 : "Every setting back to its default. Your game, key bindings and saves stay.";
        case kQuit: return "Close without starting the game.";
    }
    return "";
}

std::string Value(int row) {
    const app::Settings& s = app::Get();
    char b[64];
    switch (row) {
        case kGame:
            if (g_game.probe == app::GameProbe::Missing) return "";  // blank until the player picks their game
            return ShortPath(g_game.path, 44) + (g_game.probe == app::GameProbe::Match ? "" : "  (other release)");
        case kDisplayMode: return kDisplay[IndexOf(kDisplay, uint32_t(s.display_mode))].label;
        case kResolution: {
            int i = ResolutionIndex(s);
            if (!s.width || !s.height) return "Desktop";
            if (i == 0) std::snprintf(b, sizeof b, "%ux%u", s.width, s.height);
            else std::snprintf(b, sizeof b, "%ux%u", kResolutions[i][0], kResolutions[i][1]);
            return b;
        }
        case kAspect: return s.original_aspect ? "Original 4:3" : "Fill the screen";
        case kRenderRes: return kRender[IndexOf(kRender, s.render_percent)].label;
        case kAntiAlias: {
            int i = AaIndex(s);
            return i >= 0 ? kAaModes[i].label : "Upscaling (Advanced graphics)";
        }
        case kFiltering: return kAniso[IndexOf(kAniso, s.aniso)].label;
        case kMeshes: return s.custom_meshes ? "On" : "Off";
        case kDumpMeshes: return s.dump_meshes ? "On" : "Off";
        case kTextures: return !s.custom_textures ? "Off" : s.dump_textures ? "On + save originals" : "On";
        case kDumpSort: return s.texture_dump_sorted ? "On (4 folders)" : "Off (one folder)";
        case kVideoUpscale: return s.upscale_videos ? "On" : "Off";
        case kDumpCodec: return s.dump_video_format == 1 ? "MP4 (lossless)" : "Raw (.bik)";
        case kDumpGame: {
            DumpState st = DumpRow();
            if (st.running) {
                std::snprintf(b, sizeof b, "Dumping... %d%%", int(game_dump::Progress() * 100));
                return b;
            }
            if (!GameReady()) return "Needs the game";
            if (game_dump::Failed()) return "Stopped - carry on";
            if (st.done) return "Done - dump again";
            game_dump::Sizes z = game_dump::Estimate();
            if (!z.ready || (!z.textures && !z.videos)) return "Dump";
            uint64_t all = z.textures_bytes + (s.dump_video_format == 1 ? z.videos_mp4 : z.videos_raw);
            std::snprintf(b, sizeof b, "Dump - about %s", SizeText(all).c_str());
            return b;
        }
        case kDrawDistance: return kDraws[IndexOf(kDraws, s.draw_distance)].label;
        case kModernPage:
        case kPacingPage:
        case kPacksPage:
        case kSubsPage: return ">";
        case kAnimationsRow: return kAnimations[IndexOf(kAnimations, s.interface_animations)].label;
        case kVsync: return s.vsync ? "On" : "Off";
        case kSway: return kSways[IndexOf(kSways, std::min(frame_rate::g_sway, 100u))].label;
        case kAliveCam: return alive_cam::g_on ? "On" : "Off";
        case kAliveMotion: return kAlives[IndexOf(kAlives, alive_cam::g_motion)].label;
        case kAliveShake: return kAlives[IndexOf(kAlives, alive_cam::g_shake)].label;
        case kFov: return kFovs[IndexOf(kFovs, widescreen::Fov())].label;
        case kTargetMarkers: return s.modern_target_markers ? "On" : "Off";
        case kHudOverride: return s.hud_texture_override ? "On" : "Off";
        case kHud: return s.fit_hud ? "Fit" : "Stretch";
        case kHudScale:
            std::snprintf(b, sizeof b, s.hud_scale == 100 ? "%u%% (original)" : "%u%%", s.hud_scale);
            return b;
        case kFpsScale:
            std::snprintf(b, sizeof b, "%u%%", s.overlay_scale);
            return b;
        case kShotKey:
            if (IndexOf(kShotKeys, s.screenshot_key) == 0 && s.screenshot_key != VK_F3) {  // set by hand in the file
                std::snprintf(b, sizeof b, "%s", kbm::NameOfKey(int(s.screenshot_key)).c_str());
                return b;
            }
            return kShotKeys[IndexOf(kShotKeys, s.screenshot_key)].label;
        case kVanillaKey:
            if (IndexOf(kVanillaKeys, s.vanilla_key) == 0 && s.vanilla_key != VK_DELETE) {  // set by hand in the file
                std::snprintf(b, sizeof b, "%s", kbm::NameOfKey(int(s.vanilla_key)).c_str());
                return b;
            }
            return kVanillaKeys[IndexOf(kVanillaKeys, s.vanilla_key)].label;
        case kShotHdr: return kShotHdrs[IndexOf(kShotHdrs, s.screenshot_hdr)].label;
        case kShotHdrFormat: return kShotHdrFormats[IndexOf(kShotHdrFormats, s.screenshot_hdr_format)].label;
        case kShowHud: return free_cam::g_show_hud ? "On" : "Off";
        case kFpsCounter: return fps_overlay::g_show ? "On" : "Off";
        case kDiagnostics: return s.diagnostics ? "On" : "Off";
        case kDevice: return kDevices[IndexOf(kDevices, kbm::g_device)].label;
        case kKeyPlayer: return kKeyPlayers[IndexOf(kKeyPlayers, kbm::g_player)].label;
        case kMouseMode: return kMouseModes[IndexOf(kMouseModes, kbm::g_mouse_mode)].label;
        case kMouse: return kMice[IndexOf(kMice, kbm::g_mouse ? kbm::g_mouse : 100)].label;
        case kMousePitch: return kbm::g_mouse_pitch ? "On" : "Off";
        case kTriggers: return feedback::g_triggers ? "On" : "Off";
        case kCrash: return feedback::g_crash ? "Stronger" : "Original";
        case kCheatHealth: return cheats::g_health ? "On" : "Off";
        case kCheatAmmo: return cheats::g_ammo ? "On" : "Off";
        case kCheatBoost: return cheats::g_boost ? "On" : "Off";
        case kCheatPlanes: return cheats::g_planes ? "On" : "Off";
        case kCheatMoney: return cheats::g_money ? "On" : "Off";
        case kCheatTokens: return cheats::g_tokens ? "On" : "Off";
        case kCheatKeys: return cheats::g_keys ? "On" : "Off";
        case kAudioOut: return kAudio[IndexOf(kAudio, s.audio_output)].label;
        case kLanguage: return kLanguages[IndexOf(kLanguages, s.language)].label;
        case kLauncherAtStart: return g_show ? "On" : "Off";
        case kSkipIntro: return s.skip_intro ? "On" : "Off";
        case kAddToSteam:
            switch (SteamState()) {
                case steam_shortcut::State::Present: return "In Steam";
                case steam_shortcut::State::Missing: return "Add";
                case steam_shortcut::State::SteamRunning: return "Close Steam first";
                case steam_shortcut::State::NoSteam: return "Steam not found";
                case steam_shortcut::State::Failed: return "Failed - see below";
                default: return "...";
            }
        case kReset: return g_reset_armed ? "Press again to reset" : "";
    }
    return "";
}

void Change(int row, int d) {
    app::Settings& s = app::Get();
    switch (row) {
        case kDisplayMode: s.display_mode = app::DisplayMode(Step(kDisplay, uint32_t(s.display_mode), d)); break;
        case kResolution: {
            int n = int(std::size(kResolutions)), i = (ResolutionIndex(s) + d + n) % n;
            s.width = kResolutions[i][0];
            s.height = kResolutions[i][1];
            break;
        }
        case kAspect: s.original_aspect = !s.original_aspect; break;
        case kRenderRes: s.render_percent = Step(kRender, s.render_percent, d); break;
        case kAntiAlias: {
            const int n = int(std::size(kAaModes));
            int i = AaIndex(s);
            i = i < 0 ? (d > 0 ? 0 : n - 1) : (i + d + n) % n;
            s.upscaler = kAaModes[i].upscaler;
            if (s.upscaler != "off") s.upscaler_quality = "native";
            break;
        }
        case kFiltering: s.aniso = Step(kAniso, s.aniso, d); break;
        case kMeshes: s.custom_meshes = !s.custom_meshes; break;
        case kDumpMeshes: s.dump_meshes = !s.dump_meshes; break;
        case kTextures: {  // Off, On, On + dump
            int i = !s.custom_textures ? 0 : s.dump_textures ? 2 : 1;
            i = (i + d + 3) % 3;
            s.custom_textures = i > 0;
            s.dump_textures = i == 2;
            break;
        }
        case kDumpSort: s.texture_dump_sorted = !s.texture_dump_sorted; break;
        case kVideoUpscale: s.upscale_videos = !s.upscale_videos; break;
        case kDumpCodec: s.dump_video_format = s.dump_video_format ? 0 : 1; break;
        case kDrawDistance: s.draw_distance = Step(kDraws, s.draw_distance, d); break;
        case kAnimationsRow: s.interface_animations = Step(kAnimations, s.interface_animations, d); break;
        case kVsync: s.vsync = !s.vsync; break;
        case kSway: frame_rate::g_sway = Step(kSways, std::min(frame_rate::g_sway, 100u), d); break;
        case kAliveCam: alive_cam::g_on = !alive_cam::g_on; break;
        case kAliveMotion: alive_cam::g_motion = Step(kAlives, alive_cam::g_motion, d); break;
        case kAliveShake: alive_cam::g_shake = Step(kAlives, alive_cam::g_shake, d); break;
        case kFov: widescreen::g_fov = Step(kFovs, widescreen::Fov(), d); break;
        case kTargetMarkers: s.modern_target_markers = !s.modern_target_markers; break;
        case kHudOverride: s.hud_texture_override = !s.hud_texture_override; break;
        case kHud: s.fit_hud = !s.fit_hud; break;
        case kHudScale: s.hud_scale = std::clamp(s.hud_scale + uint32_t(d * 10), 50u, 200u); break;
        case kFpsScale: s.overlay_scale = std::clamp(s.overlay_scale + uint32_t(d * 25), 50u, 300u); break;
        case kShotKey: s.screenshot_key = Step(kShotKeys, s.screenshot_key, d); break;
        case kVanillaKey: s.vanilla_key = Step(kVanillaKeys, s.vanilla_key, d); break;
        case kShotHdr: s.screenshot_hdr = Step(kShotHdrs, s.screenshot_hdr, d); break;
        case kShotHdrFormat: s.screenshot_hdr_format = Step(kShotHdrFormats, s.screenshot_hdr_format, d); break;
        case kShowHud: free_cam::g_show_hud = !free_cam::g_show_hud; break;
        case kFpsCounter: fps_overlay::g_show = !fps_overlay::g_show; break;
        case kDiagnostics:
            s.diagnostics = !s.diagnostics;
            logx::SetEnabled(s.diagnostics);
            break;
        case kDevice: kbm::g_device = Step(kDevices, kbm::g_device, d); break;
        case kKeyPlayer: kbm::g_player = Step(kKeyPlayers, kbm::g_player, d); break;
        case kMouseMode: kbm::g_mouse_mode = Step(kMouseModes, kbm::g_mouse_mode, d); break;
        case kMouse: kbm::g_mouse = Step(kMice, kbm::g_mouse ? kbm::g_mouse : 100, d); break;
        case kMousePitch: kbm::g_mouse_pitch = !kbm::g_mouse_pitch; break;
        case kTriggers: feedback::g_triggers = !feedback::g_triggers; break;
        case kCrash: feedback::g_crash = !feedback::g_crash; break;
        case kCheatHealth: cheats::g_health = !cheats::g_health; break;
        case kCheatAmmo: cheats::g_ammo = !cheats::g_ammo; break;
        case kCheatBoost: cheats::g_boost = !cheats::g_boost; break;
        case kCheatPlanes: cheats::g_planes = !cheats::g_planes; break;
        case kCheatMoney: cheats::g_money = !cheats::g_money; break;
        case kCheatTokens: cheats::g_tokens = !cheats::g_tokens; break;
        case kCheatKeys: cheats::g_keys = !cheats::g_keys; break;
        case kAudioOut:
            s.audio_output = Step(kAudio, s.audio_output, d);
            audio::SetOutputMode(s.audio_output);  // live: the output reopens in the new mode
            break;
        case kLanguage: s.language = Step(kLanguages, s.language, d); break;
        case kLauncherAtStart: g_show = !g_show; break;
        case kSkipIntro: s.skip_intro = !s.skip_intro; break;
        default: return;
    }
    app::Save();
}

// Enter or a click on Dump: stop a run, else dump what is missing
void DumpAction() {
    if (game_dump::Running()) game_dump::Stop();
    else if (GameReady()) game_dump::Start();
}

bool HasOption(int row) {
    return row != kStart && row != kGame && row != kQuit && row != kBindings && row != kFreeCamPage && row != kReset &&
           row != kModernPage && row != kPacingPage && row != kPacksPage &&
           row != kSubsPage && row != kDumpGame && row != kAddToSteam;
}

// the second press of Reset settings; the launcher's own rows show the defaults at once
void ResetSettings() {
    app::ResetToDefaults({"launcher"});
    app::Save();
    g_reset_armed = false;
}

enum class Result { Pending, Start, Quit };

// the key bindings page: every keyboard and mouse control, chosen by pressing the key
bool g_bindings = false;      // the page is open
int g_bsel = 0;               // its row: the actions, then Reset, then Back
int g_capture = -1;           // the action waiting for a key
bool g_wait_release = false;  // a press that just acted must be let go before the next one counts
bool g_prev_down[256] = {};

std::vector<kbm::Action>* g_bind_list = nullptr;  // the page's actions: the plane's or the free camera's
void (*g_bind_reset)() = nullptr;
const char* g_bind_title = "KEY BINDINGS";

void OpenBindings(std::vector<kbm::Action>& list = kbm::Actions(), void (*reset)() = kbm::ResetBindings,
                  const char* title = "KEY BINDINGS") {
    g_bind_list = &list;
    g_bind_reset = reset;
    g_bind_title = title;
    g_bindings = true;
    g_bsel = 0;
    g_capture = -1;
    g_wait_release = true;
}

// a key or mouse button pressed since the last frame, or 0
int NewKey() {
    int found = 0;
    for (int vk = 1; vk < 255; vk++) {
        if (vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LMENU ||
            vk == VK_RMENU)
            continue;  // the generic Shift / Ctrl / Alt are bound instead
        bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        if (down && !g_prev_down[vk] && !found) found = vk;
        g_prev_down[vk] = down;
    }
    return found;
}

bool AnyKeyDown() {
    for (int vk = 1; vk < 255; vk++)
        if (GetAsyncKeyState(vk) & 0x8000) return true;
    return false;
}

// ------------------------------------------------------------ value widgets, shared by the main panel and the pages
// What a row's value is, so it looks like what it does: a switch for On / Off, a picker with arrows on both sides for a
// list of choices, "Open" for a page of its own, plain text for an action or a status.
enum class Kind { Toggle, Choice, Open, Text };

Kind KindOfValue(const std::string& v) {
    return v == "On" || v == "Off" ? Kind::Toggle : v == ">" ? Kind::Open : Kind::Choice;
}

// a filled triangle pointing left (dir -1) or right (dir 1), centred on c
void DrawArrow(ImDrawList* dl, ImVec2 c, float s, int dir, ImU32 col) {
    dl->AddTriangleFilled(ImVec2(c.x + dir * s * 0.5f, c.y), ImVec2(c.x - dir * s * 0.5f, c.y - s * 0.6f),
                          ImVec2(c.x - dir * s * 0.5f, c.y + s * 0.6f), col);
}

// Reserve room for the row label, picker arrows and restart indicator.
void FitValue(std::string& value, const char* label, float width, float fs, bool hover, bool restart) {
    if (value.empty()) return;
    float available = width - ImGui::CalcTextSize(label).x - fs*5.5f;
    if (restart) available -= ImGui::CalcTextSize("next start").x + fs;
    if (ImGui::CalcTextSize(value.c_str()).x <= available) return;
    if (hover) ImGui::SetTooltip("%s", value.c_str());
    const char* end = nullptr;
    const float limit = std::max(1.f, available - ImGui::CalcTextSize("...").x);
    ImGui::GetFont()->CalcTextSizeA(fs, limit, 0, value.c_str(), nullptr, &end);
    if (end) value.resize(size_t(end-value.c_str()));
    value += "...";
}

// the value right-aligned at `right`, vertically centred on cy. Returns where it starts; *back_x: a click left of it
// steps back (the picker's left arrow), else -FLT_MAX
float DrawValue(ImDrawList* dl, float right, float cy, const std::string& v, Kind kind, bool sel, ImU32 text_col,
                float fs, float scale, int row, float* back_x, float level = -1.f) {
    float t = std::max(1.0f, scale);
    if (back_x) *back_x = -FLT_MAX;
    ImVec2 ts = ImGui::CalcTextSize(v.c_str());
    switch (kind) {
        case Kind::Toggle: {
            bool on = v == "On";
            float w = fs * 2.3f, h = fs * 1.15f, x1 = right, x0 = x1 - w, y0 = cy - h / 2, r = h / 2;
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y0 + h), on ? IM_COL32(150, 30, 22, 255) : IM_COL32(24, 15, 11, 255), r);
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y0 + h), on ? kGold : sel ? kGoldDim : IM_COL32(90, 68, 44, 255), r, 0, t);
            float kx = x0 + r + (w-h)*motion.Row(row).knob.To(on ? 1.f : 0.f);
            dl->AddCircleFilled(ImVec2(kx, cy), r - std::max(2.0f, fs * 0.16f), on ? kWhite : IM_COL32(120, 100, 76, 255));
            const char* word = on ? "On" : "Off";
            float ww = ImGui::CalcTextSize(word).x;
            dl->AddText(ImVec2(x0 - fs * 0.6f - ww, cy - fs / 2), on ? (sel ? kWhite : kGold) : text_col, word);
            return x0 - fs * 0.6f - ww;
        }
        case Kind::Choice: {
            float aw = fs * 1.3f, w = ts.x + aw * 2 + fs * 0.6f, x1 = right, x0 = x1 - w;
            float h = fs * 1.45f, y0 = cy - h / 2;
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y0 + h), sel ? IM_COL32(52, 20, 14, 255) : IM_COL32(24, 15, 11, 200), fs * 0.2f);
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y0 + h), sel ? kGoldDim : IM_COL32(70, 52, 34, 255), fs * 0.2f, 0, t);
            ImU32 ac = sel ? kGold : IM_COL32(110, 86, 58, 255);
            DrawArrow(dl, ImVec2(x0 + aw / 2 + fs * 0.1f, cy), fs * 0.55f, -1, ac);
            DrawArrow(dl, ImVec2(x1 - aw / 2 - fs * 0.1f, cy), fs * 0.55f, 1, ac);
            dl->AddText(ImVec2((x0 + x1 - ts.x) / 2, cy - fs / 2), text_col, v.c_str());
            if (level >= 0.f) {
                float progress = motion.Row(row).level.To(level);
                float lo = x0 + aw, hi = x1 - aw, y = y0 + h - t;
                dl->AddLine({lo,y}, {lo + (hi-lo)*progress,y}, sel ? kGold : kGoldDim, 2*t);
            }
            if (back_x) *back_x = x0 + aw + fs * 0.3f;
            return x0;
        }
        case Kind::Open: {
            const char* word = "Open";
            float ww = ImGui::CalcTextSize(word).x, x1 = right, x0 = x1 - ww - fs * 2.2f, h = fs * 1.45f, y0 = cy - h / 2;
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y0 + h), sel ? IM_COL32(110, 24, 18, 255) : IM_COL32(24, 15, 11, 200), fs * 0.2f);
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y0 + h), sel ? kGold : IM_COL32(90, 68, 44, 255), fs * 0.2f, 0, t);
            dl->AddText(ImVec2(x0 + fs * 0.6f, cy - fs / 2), sel ? kWhite : kGrey, word);
            DrawArrow(dl, ImVec2(x1 - fs * 0.75f, cy), fs * 0.5f, 1, sel ? kGold : kGoldDim);
            return x0;
        }
        case Kind::Text:
        default:
            dl->AddText(ImVec2(right - ts.x, cy - fs / 2), text_col, v.c_str());
            return right - ts.x;
    }
}

// a row's background: the selected one highlighted, the others on faint alternate stripes for the eye to follow
void DrawRowBack(ImDrawList* dl, ImVec2 a, ImVec2 b, bool sel, bool hover, int stripe, float fs, float scale) {
    float focus = motion.Row(stripe).focus.To(sel ? 1.f : 0.f);
    if (focus > .01f || sel) DrawHighlight(dl, a, b, fs, scale, sel ? .4f + .6f*focus : .6f*focus);
    else if (hover) dl->AddRectFilled(a, b, IM_COL32(255, 220, 160, 14));
    else if (stripe & 1) dl->AddRectFilled(a, b, IM_COL32(255, 220, 160, 6));
}

// a vertical scroll bar at x: the track over [y0, y1], the thumb for rows first..last of total
void DrawScrollBar(ImDrawList* dl, float x, float y0, float y1, int first, int last, int total, float fs) {
    if (total <= 0 || (first == 0 && last >= total)) return;
    float w = std::max(3.0f, fs * 0.25f), h = y1 - y0;
    dl->AddRectFilled(ImVec2(x - w, y0), ImVec2(x, y1), IM_COL32(255, 220, 160, 18), w / 2);
    float t0 = y0 + h * float(first) / total, t1 = y0 + h * float(last) / total;
    dl->AddRectFilled(ImVec2(x - w, t0), ImVec2(x, std::max(t1, t0 + fs)), kGoldDim, w / 2);
}

// the selected row's description: its name in brass over the note, in an inset box
void DrawNoteBox(ImDrawList* dl, ImVec2 a, ImVec2 b, const char* title, const char* text, float fs, float scale) {
    dl->AddRectFilled(a, b, IM_COL32(12, 8, 6, 170), fs * 0.25f);
    dl->AddRect(a, b, IM_COL32(90, 68, 44, 200), fs * 0.25f, 0, std::max(1.0f, scale));
    float x0 = a.x + fs * 0.8f, x1 = b.x - fs * 0.8f;
    if (title && *title) dl->AddText(ImVec2(x0, a.y + fs * 0.45f), kGold, title);
    float ty = a.y + fs * (title && *title ? 1.75f : 0.5f);
    DrawNote(dl, x0, x1, ty, b.y - fs * 0.3f, text);
}

// the settings pages (Advanced graphics, Subtitles): the same rows as the main panel, in sections, scrolled when they
// do not fit. Each option reads and changes its setting itself; every change is saved at once
struct PageOpt {
    const char* section;  // select a tab, or continue the preceding one
    const char* label;
    const char* note;
    std::function<std::string()> value;
    std::function<void(int)> change;
    bool restart = false;  // in game: takes effect at the next start
    bool action = false;   // a button: its value drawn as text, Enter or a click acts
    int row = -1;          // a launcher row: its note is read each frame (some say what is going on)
    std::function<float()> level = {};
    bool choice = false;  // a picker can have an option named Off
};

PageOpt Toggle(const char* section, const char* label, const char* note, bool& v) {
    return {section, label, note, [&v] { return std::string(v ? "On" : "Off"); }, [&v](int) { v = !v; }};
}
// a number stepped through values, shown as text by fmt (%u), with special labels for some values
PageOpt Steps(const char* section, const char* label, const char* note, uint32_t& v, std::vector<uint32_t> values,
              const char* fmt, std::vector<std::pair<uint32_t, const char*>> named = {}) {
    auto shown = [&v, fmt, named] {
        for (auto& [val, name] : named)
            if (val == v) return std::string(name);
        char b[64];
        std::snprintf(b, sizeof b, fmt, v);
        return std::string(b);
    };
    auto step = [&v, values](int d) {
        size_t i = 0;
        uint32_t best = ~0u;
        for (size_t k = 0; k < values.size(); k++) {
            uint32_t dist = values[k] > v ? values[k] - v : v - values[k];
            if (dist < best) best = dist, i = k;
        }
        v = values[(i + values.size() + size_t(d + int(values.size()))) % values.size()];
    };
    PageOpt opt{section, label, note, shown, step};
    opt.choice = true;
    if (named.empty() && values.size() > 2 && values.front() < values.back()) {
        opt.level = [&v, lo = float(values.front()), hi = float(values.back())] {
            return std::clamp((float(v) - lo) / (hi - lo), 0.f, 1.f);
        };
    }
    return opt;
}
std::vector<uint32_t> Range(uint32_t lo, uint32_t hi, uint32_t step) {
    std::vector<uint32_t> r;
    for (uint32_t x = lo; x <= hi; x += step) r.push_back(x);
    return r;
}
// a text setting stepped through choices
PageOpt Pick(const char* section, const char* label, const char* note, std::string& v,
             std::vector<std::pair<const char*, const char*>> choices) {
    auto shown = [&v, choices] {
        for (auto& [val, name] : choices)
            if (v == val) return std::string(name);
        return v;
    };
    auto step = [&v, choices](int d) {
        int n = int(choices.size()), i = 0;
        for (int k = 0; k < n; k++)
            if (v == choices[size_t(k)].first) i = k;
        v = choices[size_t((i + d + n) % n)].first;
    };
    PageOpt opt{section, label, note, shown, step};
    opt.choice = true;
    return opt;
}


bool g_page_dirty = true;
bool g_in_game = false;                                 // drawn over the game (Insert), not in the launcher's window

// Format only visible rows, after releasing the renderer's statistics lock.
enum class Live { Display, Graphics, GpuFrame, Generation, Raster, Sky, Water, Effects, Particles, Vegetation, Lens,
                  Flight, Quality, Meshes, Textures, Materials, Surfaces };

std::string LiveValue(Live which) {
    if (!g_in_game) return "Shown in game";
    gpu::FrameStats f;
    {
        std::lock_guard lock(gpu::g_stats_mutex);
        f = gpu::g_stats;
    }
    if (!f.out_w) return "Waiting for first frame";
    const auto& e = f.effects;
    std::string result;
    auto add = [&](bool active, const std::string& name) {
        if (!active) return;
        if (!result.empty()) result += ", ";
        result += name;
    };
    auto count = [&](uint32_t n, const char* unit) {
        if (n) add(true, std::to_string(n) + " " + unit);
    };
    float ms = 0;
    switch (which) {
        case Live::Display:
            return std::to_string(f.out_w) + "x" + std::to_string(f.out_h) + (f.hdr ? " HDR10" : " SDR") +
                   (f.vsync ? ", VSync on" : ", VSync off");
        case Live::Graphics:
            if (!f.vram_budget) return f.gpu[0] ? f.gpu : "Unavailable";
            return SizeText(f.vram_used) + " of " + SizeText(f.vram_budget) + " GPU memory";
        case Live::GpuFrame: {
            if (f.gpu_frame_ms <= 0) return "Measuring";
            char b[160];
            std::snprintf(b, sizeof b, "%.2f ms a frame (%.0f fps if the GPU limits it): own work %.2f ms, between frames %.2f ms",
                          f.gpu_frame_ms, 1000.0 / f.gpu_frame_ms, f.frame_gpu_ms, std::max(f.gpu_frame_ms - f.frame_gpu_ms, 0.0f));
            return b;
        }
        case Live::Generation: {
            if (!f.generated) return "Inactive";
            std::string g = std::string(f.framegen) + " " + std::to_string(f.generated+1) + "x";
            // the GPU time between the rendered frames: the generator's in-between frames (with the present)
            if (f.gpu_frame_ms > 0) {
                char b[64];
                std::snprintf(b, sizeof b, " - about %.2f ms a frame", std::max(f.gpu_frame_ms - f.frame_gpu_ms, 0.0f));
                g += b;
            }
            return g;
        }
        case Live::Raster:
            if (!e.raster) return "Raster inactive";
            add(e.ao, "XeGTAO");
            add(e.gi, "indirect light");
            add(e.hiz, "Hi-Z");
            add(e.reflections, "water reflections");
            ms = (e.ao || e.gi ? f.gi_gpu_ms : 0) + (e.reflections ? f.water_reflect_gpu_ms : 0);
            break;
        case Live::Sky:
            add(e.sky, "sky");
            add(e.clouds, "clouds");
            add(e.fog, "fog");
            add(e.mist, "mist");
            add(e.rain, "rain");
            ms = e.sky ? f.sky_gpu_ms + f.fog_gpu_ms : 0;
            break;
        case Live::Water:
            add(e.water, "ocean");
            add(e.reflections, "reflections");
            count(e.water_wakes, "wake segments");
            ms = f.water_gpu_ms + (e.reflections ? f.water_reflect_gpu_ms : 0);
            break;
        case Live::Effects:
            add(e.boost, "boost");
            add(e.shockwave, "shockwaves");
            count(e.debris, "debris particles");
            count(e.lights, "dynamic lights");
            count(e.particles, "soft particle draws");
            ms = e.lights ? f.light_gpu_ms : 0;
            break;
        case Live::Particles:
            count(e.modern_replaced, "game particle draws replaced");
            count(e.modern_particles, "GPU particles");
            count(e.debris, "debris particles");
            ms = f.particles_gpu_ms;
            break;
        case Live::Vegetation:
            count(e.blades, "blades");
            count(e.plants, "plants");
            if (e.grass && e.veg_share < 0.995f) add(true, std::to_string(int(e.veg_share * 100 + 0.5f)) + "% of those asked for");
            ms = e.grass ? f.grass_gpu_ms : 0;
            break;
        case Live::Lens:
            add(e.blur, "blur");
            add(e.focus, "DoF");
            add(e.bloom, "bloom");
            add(e.rays, "rays");
            add(e.flare, "flare");
            add(e.exposure, "exposure");
            add(e.film, "film");
            ms = f.post_gpu_ms;
            break;
        case Live::Flight:
            add(e.haze, "heat haze");
            count(e.trails, "trail segments");
            count(e.air_wakes, "air wakes");
            break;
        case Live::Quality:
            result = f.effects_tier == 0 ? "Manual" : f.effects_tier == 1 ? "Balanced" : "Performance";
            ms = f.effects_ms;
            break;
        case Live::Meshes:
            result = std::to_string(e.meshes) + " replacement draws";
            if (f.mesh_gpu_bytes) add(true, SizeText(f.mesh_gpu_bytes) + " cache");
            break;
        case Live::Textures:
            result = std::to_string(f.pack_count) + " of " + std::to_string(f.pack_files) + " loaded";
            count(f.pack_decoding, "decoding");
            if (f.pack_bytes) add(true, SizeText(f.pack_bytes));
            break;
        case Live::Materials:
            count(e.mapped, "mapped draws");
            count(e.fallback, "fallback draws");
            break;
        case Live::Surfaces:
            count(e.relief, "relief draws");
            count(e.parallax, "parallax draws");
            break;
    }
    if (result.empty()) return "Idle this frame";
    if (ms > 0) {
        char timing[32];
        std::snprintf(timing, sizeof timing, " - %.2f ms", ms);
        result += timing;
    }
    return result;
}

PageOpt LiveRow(Live which, const char* label, const char* note) {
    return {nullptr, label, note, [which] { return LiveValue(which); }, {}, false, true};
}

std::vector<PageOpt> ModernOptions() {
    app::Settings& s = app::Get();
    std::vector<PageOpt> o;
    o.push_back(Pick("Upscaling", "Upscaler", "Temporal upscaling of the 3D world. Auto picks your graphics card maker's own: DLSS, FSR or XeSS.", s.upscaler,
                     {{"auto", "Auto"}, {"dlss", "NVIDIA DLSS"}, {"fsr", "AMD FSR"}, {"xess", "Intel XeSS"}, {"off", "Off"}}));
    o.push_back(Pick(nullptr, "Upscaler quality", "Native is anti-aliasing at full resolution (DLAA on NVIDIA). Other modes render fewer pixels; FPS gains depend on CPU, GPU and frame caps.", s.upscaler_quality,
                     {{"native", "Native (DLAA)"}, {"quality", "Quality"}, {"balanced", "Balanced"}, {"performance", "Performance"}, {"ultra_performance", "Ultra performance"}}));
    o.push_back({nullptr, "Upscaler status", "Actual successful provider, input and output resolution. SDK means NVIDIA's optimal sizing. Check the FPS overlay for frame pacing and GPU time.",
                 [] {
                     if (!g_in_game) return std::string("Shown in game");
                     std::lock_guard lock(gpu::g_stats_mutex);
                     const auto& gs = gpu::g_stats;
                     if (app::Get().upscaler == "off") return std::string("Off");
                     if (gs.up_failed) return std::string("Unavailable (see log)");
                     if (!gs.upscaler[0]) return std::string("Waiting for 3D world");
                     char b[128];
                     std::snprintf(b, sizeof b, "%s %ux%u -> %ux%u%s", gs.upscaler, gs.world_w, gs.world_h,
                                   gs.up_w, gs.up_h, gs.up_sdk_size ? " (SDK)" : "");
                     return std::string(b);
                 }, {}, false, true});
    o.push_back(Steps(nullptr, "Upscaler sharpness (AMD RCAS)", "AMD RCAS sharpening: FSR's own, or with DLSS, XeSS or no upscaler a pass on the final picture.", s.upscaler_sharpness, Range(0, 100, 10), "%u%%", {{0, "Off"}}));
    o.push_back(Pick(nullptr, "Frame generation", "Needs an upscaler. The generator limits the multiplier to what it supports. FSR uses 2x. Read at start.", s.frame_generation,
                     {{"off", "Off"}, {"auto", "Auto (2x)"}, {"2x", "2x"}, {"3x", "3x"}, {"4x", "4x"}, {"5x", "5x"}, {"6x", "6x"}}));
    o.back().restart = true;
    o.push_back(Pick(nullptr, "Frame generator", "Auto uses DLSS-G where supported (including the optional SM86 package), XeSS-FG on Intel or FSR. Read at start.", s.frame_generator,
                     {{"auto", "Auto"}, {"dlss", "NVIDIA DLSS-G"}, {"fsr", "AMD FSR"}, {"xess", "Intel XeSS-FG"}}));
    o.back().restart = true;
    o.push_back(LiveRow(Live::Generation, "Active generator",
        "Provider and frame multiplier in use, and about how much GPU time a rendered frame it costs (the time the GPU "
        "spends between the game's frames). Frame generation can pause in menus and during loading."));
    // Before device creation Auto exposes both sets of controls. In game
    // the active device determines which controls apply until restart.
    const bool automatic = !g_in_game && s.lighting_mode == "auto";
    const bool raster = g_in_game ? s.raster_lighting : s.lighting_mode == "raster";
    o.push_back(Pick("Lighting", "Lighting mode",
        "Auto selects DXR with DXR 1.1 and Shader Model 6.5 support, otherwise Raster. Changes apply on restart.",
        s.lighting_mode, {{"auto", "Auto"}, {"dxr", "DXR"}, {"raster", "Raster"}}));
    o.back().restart = true;
    o.back().change = [change = o.back().change](int d) { change(d); g_page_dirty = true; };
    o.push_back({nullptr, "Active effects", "The current renderer, active effects and measured GPU time during play.",
        [] { auto status = app::RtStatus(); return status.empty() ? std::string("Shown in game") : status; },
        {}, false, true});
    o.push_back(Toggle(nullptr, automatic ? "Ambient occlusion (DXR or XeGTAO)" : raster ? "XeGTAO ambient occlusion" : "DXR ambient occlusion",
        "Darken creases and contacts between nearby surfaces.", s.rt_ao));
    o.push_back(Steps(nullptr, "AO strength", "Controls contact shading.", s.rt_ao_strength, Range(0,300,25), "%u%%"));
    o.push_back(Toggle(nullptr, automatic ? "Indirect lighting (DXR GI or SSILVB)" : raster ? "Indirect lighting (SSILVB, probes, sky IBL)" : "DXR global illumination",
        automatic ? "Enables bounced light. Probe and sky options apply in Raster mode." : raster ? "Master switch for SSILVB, world probes and sky lighting." : "Trace diffuse light bounced from nearby surfaces.", s.rt_gi));
    o.push_back(Steps(nullptr, "Indirect light strength", "Controls the combined bounce light.", s.rt_gi_strength, Range(0,300,25), "%u%%"));
    if (automatic || raster) {
        o.push_back(Toggle("Raster", "SSILVB color bounce", "Use visible surfaces to add colored bounce light. Requires Indirect lighting.", s.raster_ssilvb));
        o.push_back(LiveRow(Live::Raster, "Active effects",
            "Raster passes this frame. GPU time covers ambient occlusion, indirect lighting and water reflections."));
        o.push_back(Toggle(nullptr, "World irradiance probes", "Remember sampled lighting in a moving 3D grid. Requires Indirect lighting.", s.raster_probes));
        o.push_back(Toggle(nullptr, "Dynamic sky IBL", "Light surfaces from the current sky. Requires Indirect lighting and Physical sky (Nubis clouds).", s.raster_sky_ibl));
        o.push_back(Toggle(nullptr, "XeGTAO bent normals", "Steer sky and probe samples toward open space. Requires Indirect lighting.", s.raster_bent_normals));
    }
    o.push_back(Steps("Lighting", "AO / GI resolution", "Smaller fractions reduce GPU work.", s.rt_light_divisor, {2,3,4}, "1/%u"));
    o.push_back(Toggle(nullptr, automatic ? "Sun shadows (DXR or cascaded maps)" : raster ? "Cascaded sun shadows" : "DXR sun shadows",
        automatic ? "Shared by DXR and Raster. F4 toggles sun shadows for both modes." : raster ? "Four stabilized shadow maps cover nearby objects and distant terrain. F4 toggles shadows in both modes." : "Ray traced sun shadows. F4 toggles sun shadows.", s.rt_shadows));
    o.push_back(Steps(nullptr, "Sun shadow strength", "Controls shadow darkness.", s.rt_shadow_strength, Range(0,100,5), "%u%%"));
    o.push_back(Toggle(nullptr, automatic ? "Soft sun shadows (DXR or PCSS)" : raster ? "PCSS soft shadows" : "DXR soft sun shadows", "Widen the penumbra as the blocker moves away from the receiving surface.", s.rt_soft_shadows));
    o.push_back(Steps(nullptr, "Sun size for shadows", "A larger sun creates softer shadow edges.", s.rt_shadow_sun_size, Range(25,400,25), "%u%%"));
    o.push_back(Steps(nullptr, "Shadow ray bias", "How far each shadow ray starts off the surface. Lower keeps small contact shadows but can speckle; higher cures speckles and acne but can float shadows off their casters.", s.rt_shadow_bias, {25,50,75,100,150,200,300,400}, "%u%%"));
    o.push_back(Steps(nullptr, "Shadow edge filter", "How widely shadow edges are smoothed. 0 shows the raw trace; higher is smoother but can wash out small shadows.", s.rt_shadow_filter, {0,25,50,75,100,150,200}, "%u%%", {{0, "Off"}}));
    o.push_back(Steps(nullptr, "Shadow caster grace", "Frames a hill or building the game briefly stops drawing keeps its shadow. Too low cuts patches out of shadows; too high can leave a destroyed object's shadow for a moment.", s.rt_shadow_grace, {3,8,15,30,60,120,240}, "%u frames"));
    o.push_back(Steps(nullptr, "Off-screen shadow memory", "Seconds that scenery behind or beside the camera keeps casting shadows into view.", s.rt_shadow_memory, {5,10,20,30,60,120,300}, "%u s"));
    o.push_back(Steps(nullptr, "Off-screen shadow budget", "Millions of triangles kept for off-screen shadow casters. Higher keeps more distant shadows at some GPU memory and build time.", s.rt_shadow_memory_tris, {1,2,3,4,6,8,12,16,24,32}, "%u M"));
    o.push_back(Steps(nullptr, "Foliage shadow detail", "Resolution of the leaf, fence and rigging cut-outs the shadows use. Applies to textures loaded after the change.", s.rt_cutout_detail, {64,128,256,512}, "%u px"));
    o.push_back(Toggle(nullptr, "Cloud shadows", "Requires Physical sky (Nubis clouds) and sun shadows.", s.cloud_shadows));
    o.push_back(Toggle("Lighting", automatic ? "Reflections (DXR or SSSR + planar)" : raster ? "Water reflections (SSSR + planar)" : "DXR reflections",
        automatic ? "Enables water reflections. SSSR and planar options apply in Raster mode." : raster ? "Master switch for FidelityFX SSSR and planar reflections. Requires FFT ocean (JONSWAP + shallow water)." : "Trace reflections on water and reflective materials.", s.rt_reflections));
    if (automatic || raster) {
        o.push_back(Toggle("Raster", "FidelityFX SSSR", "Trace reflections in the screen depth buffer. Requires Water reflections.", s.raster_sssr));
        o.push_back(Toggle(nullptr, "Planar reflections", "Mirror opaque geometry across the sea, including when SSSR is off. Requires Water reflections.", s.raster_planar));
        o.push_back(Toggle(nullptr, "Shared Hi-Z pyramid", "Build five depth levels for XeGTAO and SSSR. Off uses the original depth buffer only.", s.raster_hiz));
        o.push_back(Toggle(nullptr, "Temporal filtering", "Accumulate AO, indirect lighting and water reflections across frames to reduce shimmer.", s.raster_temporal));
    }
    o.push_back(Steps("Lighting", "Reflection quality", automatic ? "Adjusts reflection range or screen-space tracing quality." : raster ? "Higher quality gives FidelityFX SSSR more steps to find a hit." : "Higher quality increases ray range and filtering.", s.reflection_quality, {0,1,2}, "%u", {{0,"Low"},{1,"Balanced"},{2,"High"}}));
    o.push_back(Toggle(nullptr, "Anisotropic GGX metals", "Stretch highlights along the grain on mapped metallic surfaces. Requires material maps.", s.anisotropic_ggx));
    if (automatic || !raster) o.push_back(Toggle(nullptr, "Glossy planes", "Increase reflections at grazing angles.", s.glossy_planes));
    o.push_back(Toggle("Sky", "Physical sky (Nubis clouds)", "A physically based atmosphere (Rayleigh and Mie scattering) with Nubis style volumetric clouds over the game's sky. F6 in game.", s.modern_sky));
    o.push_back(LiveRow(Live::Sky, "Active effects",
        "Sky and weather passes used this frame. GPU time covers the sky and atmospheric overlay. Rain runs in post-processing."));
    o.push_back(Pick(nullptr, "Weather", "Auto: each level's own sky sets the clouds, colours and wind. Fixed: the settings below.", s.weather,
                     {{"auto", "Each level's own"}, {"fixed", "Fixed"}}));
    o.push_back(Steps(nullptr, "Cloud coverage", "How much of the sky is under cloud.", s.cloud_coverage, Range(0, 100, 5), "%u%%"));
    o.push_back(Steps(nullptr, "High clouds", "The cirrus and altocumulus above the main clouds.", s.cirrus_coverage, Range(0, 100, 5), "%u%%"));
    o.push_back(Toggle(nullptr, "Sky dome", "With the physical sky: each level's own painted sky from the game (your texture pack's copy when there is one), laid on the sky as the game lays it, with the Nubis clouds tinted to match its painted clouds.", s.sky_dome));
    o.push_back(Steps(nullptr, "Sky dome strength", "How much of the level's painted sky shows over the physical atmosphere, and how far the Nubis clouds take on its colours.", s.sky_dome_strength, Range(0, 100, 10), "%u%%"));
    o.push_back(Steps(nullptr, "Cloud base", "The height of the cloud layer's base, about metres.", s.cloud_bottom, Range(500, 4000, 250), "%u"));
    o.push_back(Toggle(nullptr, "Faster clouds", "Traces half of the sky's pixels each frame in a checkerboard and carries the rest over from the last frame: the sky and clouds cost about half the GPU time, for a little softness on fast moving cloud edges.", s.fast_clouds));
    o.push_back(Steps(nullptr, "Cloud top", "The height of the tallest clouds' tops.", s.cloud_top, Range(2000, 9000, 500), "%u"));
    o.push_back(Toggle(nullptr, "Aerial perspective fog", "With the physical sky: haze lit and coloured by the same atmosphere (aerial perspective) in place of the game's fog.", s.modern_fog));
    o.push_back(Toggle(nullptr, "Mountain mist", "With the physical sky and ray tracing: banks of mist on mountains, rock stacks and ridges, found from the level's own shape, and fog in the valleys at night and in grey weather. How much follows each level's weather.", s.terrain_mist));
    o.push_back(Steps(nullptr, "Mountain mist strength", "", s.terrain_mist_strength, Range(0, 300, 25), "%u%%"));
    o.push_back(Steps(nullptr, "Fog distance", "How far until the world fades out. Game: the level's own, times the draw distance.", s.fog_distance,
                      {0, 5000, 10000, 15000, 20000, 30000, 40000, 60000, 80000, 120000, 200000}, "%u", {{0, "Game"}}));
    o.push_back(Steps(nullptr, "Light shafts", "With the aerial perspective fog: sunlight falls in shafts through the haze where the clouds open.", s.light_shafts, Range(0, 200, 25), "%u%%", {{0, "Off"}}));
    o.push_back(Steps(nullptr, "Horizon haze", "With the aerial perspective fog: haze over the sky above the horizon, as thick as the fog at the horizon itself and thinning out higher up, so the far sea and land fade into the sky with no line. Higher reaches further up the sky; 0% leaves the sky clear.", s.horizon_haze, Range(0, 100, 10), "%u%%"));
    o.push_back(Toggle("Water", "FFT ocean (JONSWAP + shallow water)", "Directional JONSWAP spectrum FFT swells feed a shallow-water simulation around islands. Currents carry foam around obstacles and up beaches. F11 in game.", s.modern_water));
    o.push_back(LiveRow(Live::Water, "Active effects",
        "Ocean, reflections and wake segments submitted this frame. GPU time covers water and its reflection pass."));
    o.push_back(Steps(nullptr, "Wind", "The wind over the FFT ocean, in m/s: sets the size of the waves.", s.water_wind, Range(1, 30, 1), "%u m/s"));
    o.push_back(Steps(nullptr, "Choppiness", "How sharp the wave crests are.", s.water_choppiness, Range(0, 200, 10), "%u%%"));
    o.push_back(Steps(nullptr, "Foam", "Whitecaps and foam along the shore.", s.water_foam, Range(0, 100, 10), "%u%%"));
    o.push_back(Toggle(nullptr, "Caustics", "Rippling sunlight on the seabed in the shallows, and a sharper glitter of the sun on the waves.", s.water_caustics));
    o.push_back(Toggle(nullptr, "Spray and wakes", "Spray and wakes from planes and boats low over the sea.", s.water_spray));
    o.push_back(Steps(nullptr, "Aircraft water wakes", "Surface waves and foam left by nearby fast, low-flying aircraft. Independent of airborne spray; needs the FFT ocean.", s.aircraft_water_wake, Range(0, 200, 25), "%u%%", {{0, "Off"}}));
    o.push_back(Steps(nullptr, "Flyby wake altitude", "Maximum height above sea in game units. Disturbance fades gradually with altitude.", s.aircraft_wake_height, {5, 10, 15, 20, 25, 30, 40}, "%u"));
    o.push_back(Steps(nullptr, "Sea spray strength", "How much and how high the sea sprays up when you fly low and fast over it, and how wet it gets the lens.", s.spray_strength, Range(0, 400, 25), "%u%%"));
    o.push_back(Toggle(nullptr, "Water on the lens", "Water running off the camera after spray and rain, in place of the game's droplets.", s.lens_water));
    o.push_back(Steps(nullptr, "Lens droplet density", "How many drops gather and run on the lens when it gets wet. 0% leaves only the splash of a soaking.", s.lens_water_density, Range(0, 300, 25), "%u%%"));
    o.push_back(Toggle("Effects", "Heat haze boost effect", "Boosting: heat haze behind the plane and a speed blur at full resolution, in place of the game's low resolution shimmer.", s.modern_boost));
    o.push_back(LiveRow(Live::Effects, "Active effects",
        "Boost, shockwaves, debris, lights and soft particle draws this frame. GPU time covers lights only."));
    o.push_back(Toggle(nullptr, "Soft particles", "Smoke, fire, explosions, spray, dust and scorch marks are drawn as round puffs with depth instead of flat cards: they fade into the ground, the sea or a plane along their own shape instead of cutting a hard edge, and fade as the camera flies into them.", s.soft_particles));
    o.push_back(Steps(nullptr, "Soft particle depth", "How deep each puff is: higher melts effects further into what they touch.", s.soft_particle_depth, Range(25, 400, 25), "%u%%"));
    o.push_back(Toggle(nullptr, "Effect lights", "Fire, explosions, tracers and muzzle flashes light the world around them.", s.effect_lights));
    o.push_back(Steps(nullptr, "Effect light strength", "", s.effect_light_strength, Range(0, 300, 25), "%u%%"));
    o.push_back(Steps(nullptr, "Light halos", "With effect lights: lamps, searchlights and fires glow through fog and haze, most at night.", s.light_halos, Range(0, 200, 25), "%u%%", {{0, "Off"}}));
    o.push_back(Toggle(nullptr, "Explosion shockwaves", "With effect lights: an explosion sends out a ring of bent air.", s.shockwaves));
    o.push_back(Toggle(nullptr, "Explosion debris", "With effect lights: explosions throw sparks and embers and leave smoke that lingers in the wind; burning wrecks smoke.", s.explosion_debris));
    o.push_back(Toggle(nullptr, "Debris physics", "Fragments and casings bounce off nearby surfaces and each other, drift in wind and aircraft wakes, and splash and sink in the sea. Water spray controls splash visuals.", s.debris_physics));
    o.push_back(Steps(nullptr, "Debris lifetime", "How long new fragments, ejected casings and extra explosion particles last. 1x restores original timing. Higher values can fill the particle pool sooner.", s.debris_lifetime, Range(1, 10, 1), "%ux", {}));
    o.push_back(Steps(nullptr, "Debris amount", "How many sparks, embers and smoke puffs each explosion and fire gives.", s.debris_amount, Range(25, 200, 25), "%u%%", {}));
    // the particle system (docs/GUIDE.md, Particles): vanilla, enhanced (the Red Skies touches over the game's own),
    // modern (the GPU particle system drawing the game's effects itself)
    o.push_back(Pick("Particles", "Particle system", "Enhanced: the game's own particles with the Red Skies touches (soft particles, smoke lighting, explosion debris, shockwaves, and smoke, fire, sparks and glows drawn as lit, moving 3D volumes in place of flat cards). Red Skies (MiniEngine GPU, default): the game's effects drawn by a GPU particle system built on Microsoft's MiniEngine design (persistent particle pools compacted on the GPU each frame, emitters and draws counted and dispatched by the GPU itself). It draws the game's smoke, fire, explosions, dust, spray, sparks and tracers as 3D volumes and shapes of its own, in place of the game's pictures, and adds its own: sparks cooling as a blackbody with glowing trails and secondary sparks off hard hits, impacts that throw what the surface is made of (metal sparks, wood splinters, stone chips, sand, water spray, glass, grass clippings), tumbling 3D fragments that bounce, burn and sink, embers, ash and leaves in the wind, smoke that rolls and tears through flipbooks, foam where things strike the sea, and volumetric smoke and flames shadowing themselves from the sun, blended with moment-based transparency or sorted back to front. Vanilla: the game's particles as they were.", s.particle_system,
                     {{"redskies", "Red Skies (MiniEngine GPU)"}, {"enhanced", "Enhanced"}, {"vanilla", "Vanilla"}}));
    o.push_back(LiveRow(Live::Particles, "Active particles",
        "Game particle draws drawn by the GPU particle system, GPU particles alive and debris particles this frame."));
    o.push_back(Pick(nullptr, "Particle quality", "Red Skies particles: the GPU particle preset. Low: 32k particles, no spark trails, fragments as flat cards, half-resolution smoke, 0.75 ms GPU budget. Medium: 64k, some trails, 1.5 ms. High: 128k, trails, 3D mesh fragments, full-resolution smoke, 2.5 ms. Ultra: 256k, 4 ms. Cinematic: 512k, twice the trails, full-resolution smoke, 6 ms. Also how many particles each effect throws off. With Particle budget adaptive, effects step down when over the GPU budget.", s.particle_quality,
                     {{"low", "Low"}, {"medium", "Medium"}, {"high", "High"}, {"ultra", "Ultra"}, {"cinematic", "Cinematic"}}));
    o.push_back(Toggle(nullptr, "GPU particle simulation", "Red Skies particles: fire, explosions, sparks and the game's particles throw off GPU simulated sparks, embers, smoke, dust and droplets. Off: only the game's own particles, drawn by the modern system.", s.gpu_particles));
    o.push_back(Pick(nullptr, "Particle budget", "Red Skies particles: adaptive eases emission down as the budget fills; fixed lets the newest particles replace the oldest.", s.particle_budget,
                     {{"adaptive", "Adaptive"}, {"fixed", "Fixed"}}));
    o.push_back(Steps(nullptr, "Particle draw distance", "Red Skies particles: how far GPU particles are drawn. The game's own particles keep their own distance.", s.particle_draw_distance, Range(500, 8000, 500), "%u units"));
    o.push_back(Steps(nullptr, "Volumetric explosions", "Red Skies particles: fire and explosions drawn as turbulent, glowing volumes; more steps, more detail.", s.volumetric_explosions, Range(0, 4, 1), "%u",
                      {{0, "Off"}, {1, "Low"}, {2, "Medium"}, {3, "High"}, {4, "Ultra"}}));
    o.push_back(Steps(nullptr, "Volumetric smoke", "Red Skies particles: smoke, dust and mist marched as volumes that shade themselves toward the sun.", s.volumetric_smoke, Range(0, 4, 1), "%u",
                      {{0, "Off"}, {1, "Low"}, {2, "Medium"}, {3, "High"}, {4, "Ultra"}}));
    o.push_back(Toggle(nullptr, "Particle lighting", "Red Skies particles: the sun, the sky and nearby fires and explosions light the particles.", s.particle_lighting));
    o.push_back(Steps(nullptr, "Particle shadows", "Red Skies particles: how strongly smoke shades itself away from the sun.", s.particle_shadows, Range(0, 4, 1), "%u",
                      {{0, "Off"}, {1, "Low"}, {2, "Medium"}, {3, "High"}, {4, "Ultra"}}));
    o.push_back(Toggle(nullptr, "Heat distortion", "Red Skies particles: the air shimmers over fire and explosions.", s.heat_distortion));
    o.push_back(Pick(nullptr, "Particle collision", "Red Skies particles: what GPU sparks, embers, droplets and dust bounce off. Depth: what is on screen. World: the ray traced scene, off screen and behind things too (needs ray tracing; else depth). Hybrid: depth where the screen shows it, the world elsewhere.", s.particle_collision,
                     {{"depth", "Depth buffer"}, {"hybrid", "Hybrid"}, {"world", "World"}, {"off", "Off"}}));
    o.push_back(Toggle(nullptr, "Aircraft turbulence", "Red Skies particles: the planes' wakes stir GPU particles (needs Water and wakes' airflow).", s.particle_turbulence));
    o.push_back(Toggle(nullptr, "Cloud wisps", "Red Skies particles: the cloud puffs the game strews round your plane become wisps of cloud streaking past as you fly through them. Off: neither wisps nor puffs.", s.cloud_wisps));
    o.push_back(Steps(nullptr, "Cloud wisp amount", "Red Skies particles: how many cloud wisps appear, as a multiplier of the game's own cloud puffs.", s.cloud_wisp_amount, Range(0, 400, 25), "%u%%", {{0, "None"}}));
    o.push_back(Toggle(nullptr, "Dynamic cloud wisps", "Red Skies particles: cloud wisps come more often the faster you fly and while boosting, and thickest inside clouds, mist and smoke; few when slow in clear air. Off: only the amount above.", s.cloud_wisp_dynamic));
    o.push_back(Steps(nullptr, "Cloud wisp streaks", "Red Skies particles: how far the cloud wisps draw out along your flight past them (left, right, up, down or straight on), longer the faster. Off: round puffs.", s.cloud_wisp_streaks, Range(0, 300, 25), "%u%%", {{0, "Off"}}));
    o.push_back(Toggle(nullptr, "Tracer smoke", "Red Skies particles: tracers leave a thin trail of smoke in the air along their path, wavering and drifting on the wind as it thins.", s.tracer_smoke));
    o.push_back(Steps(nullptr, "Tracer smoke amount", "Red Skies particles: how thick the tracers' smoke trails are.", s.tracer_smoke_amount, Range(0, 300, 25), "%u%%", {{0, "None"}}));
    o.push_back(Steps(nullptr, "Tracer smoke width", "Red Skies particles: how wide the tracers' smoke trails are.", s.tracer_smoke_width, Range(25, 300, 25), "%u%%"));
    o.push_back(Steps(nullptr, "Cloud wisp width", "Red Skies particles: how wide the cloud wisps' streaks are.", s.cloud_wisp_width, Range(25, 200, 25), "%u%%"));
    o.push_back(Toggle(nullptr, "Environmental interaction", "Red Skies particles: the level's wind and gusts carry GPU particles, curling turbulence breaks them up and blasts push them away.", s.particle_environment));
    o.push_back(Pick(nullptr, "Fluid simulation", "Red Skies particles: explosions, burning wrecks and fires near you are simulated as fuel burning into fire and smoke that billows, rises, cools to black smoke and leans with the wind. Selective: the few nearest. Full: all within reach.", s.fluid_simulation,
                     {{"off", "Off"}, {"selective", "Selective"}, {"full", "Full"}}));
    o.push_back(Pick(nullptr, "Fluid solver", "Red Skies particles, with Fluid simulation on. Red Skies: a sparse solver on the game's own GPU device, lit and shadowed with every other effect. NVIDIA Flow: two local grids on a Vulkan device beside the game, one or two frames behind; without Vulkan or the Flow DLLs Red Skies' own is used.", s.fluid_solver,
                     {{"native", "Red Skies"}, {"flow", "NVIDIA Flow"}}));
    o.push_back(Pick(nullptr, "Particles and upscaling", "Red Skies particles, with DLSS, FSR or XeSS: Before: smoke, fire volumes, heat haze and fluid smoke are drawn before the upscaler, which smooths their noise over frames (a reactive mask keeps them from smearing); sparks, tracers and flashes stay after it, sharp. After: every particle after the upscaler.", s.particle_upscale,
                     {{"before", "Before (volumes)"}, {"after", "After"}}));
    o.push_back(Toggle(nullptr, "Temporal volumes", "Red Skies particles: the smoke and fire volumes' noise is shifted each frame and blended with the last frames, smoother at the same cost.", s.particle_temporal));
    o.push_back(Toggle(nullptr, "Shared air", "Red Skies particles: one GPU air field round the camera carries each aircraft's propeller wash (a swirling slipstream behind it) and each explosion's blast of air, which runs outward and settles. Smoke, dust, embers and spray, NVIDIA Flow's smoke and fire, the grass, and the volumetric clouds and mist all move in it with the wind and the planes' wakes (the clouds not with Async particle simulation on).", s.air_field));
    o.push_back(Toggle(nullptr, "Async particle simulation", "Red Skies particles: the GPU particles are simulated on a separate compute queue while the GPU draws the next frame's world, which saves time when the GPU is the limit. The particles are drawn one frame behind (about 17 ms at 60 fps). Off: they are simulated in line, just before they are drawn.", s.async_particles));
    o.push_back(Toggle(nullptr, "PhysX debris", "Red Skies particles: the pieces explosions tear off aircraft and buildings become NVIDIA PhysX rigid bodies (on the CPU, any GPU): shaped like the piece, they tumble, collide with the world and each other, slide, settle, float and sink, and throw sparks, chips and spray where they strike. Off: the swept collision of Debris physics.", s.physx_debris));
    o.push_back(Toggle(nullptr, "Blast wreckage", "Red Skies particles: large explosions throw out plates of scorched, often burning metal that NVIDIA Blast breaks apart along their cracks when they land hard or another blast reaches them.", s.blast_wreckage));
    o.push_back(Toggle(nullptr, "Particle diagnostics", "Particle counts in the log every five seconds.", s.particle_diagnostics));
    o.push_back(Toggle("Lens", "Motion blur", "The world blurs with the camera's speed and turns. The plane you follow stays sharp.", s.motion_blur));
    o.push_back(Steps(nullptr, "Motion blur strength", "", s.motion_blur_strength, Range(0, 200, 25), "%u%%"));
    o.push_back(LiveRow(Live::Lens, "Active effects",
        "Camera effects submitted this frame. GPU time covers the entire post-processing pass, including weather and trails."));
    o.push_back(Toggle(nullptr, "Bloom", "Bright light glows: the sun, explosions, fire, tracers and the boost flame.", s.bloom));
    o.push_back(Steps(nullptr, "Bloom strength", "", s.bloom_strength, Range(0, 200, 25), "%u%%"));
    o.push_back(Toggle(nullptr, "Lens flare", "The sun flares in the lens with ghosts and a halo when it is in view, dimmed when clouds or the ground cover it.", s.lens_flare));
    o.push_back(Toggle(nullptr, "Auto exposure", "The eye adapts: dark canyons and cloud brighten a little, bright sky is toned down.", s.auto_exposure));
    o.push_back(Toggle(nullptr, "God rays", "Shafts of sunlight through gaps in the clouds, smoke and terrain.", s.god_rays));
    o.push_back(Steps(nullptr, "God rays strength", "", s.god_rays_strength, Range(0, 200, 25), "%u%%"));
    o.push_back(Toggle(nullptr, "Depth of field", "Close-ups (the hangar, cutscenes): the background softly out of focus. Never in flight.", s.depth_of_field));
    o.push_back(Pick(nullptr, "Film look", "Colour grading of the whole picture.", s.film_look,
                     {{"off", "Off (the game's own)"}, {"technicolor", "1930s Technicolor"}, {"newsreel", "Sepia newsreel"},
                      {"noir", "Black and white"}, {"vivid", "Vivid"}}));
    o.push_back(Steps(nullptr, "Film grain", "", s.film_grain, Range(0, 100, 10), "%u%%", {{0, "Off"}}));
    o.push_back(Steps(nullptr, "Vignette", "Darker corners, like an old lens.", s.vignette, Range(0, 100, 10), "%u%%", {{0, "Off"}}));
    o.push_back(Steps(nullptr, "Lens softness", "The picture's edges a little soft, like an old lens; the middle stays sharp.", s.lens_softness, Range(0, 100, 10), "%u%%", {{0, "Off"}}));
    o.push_back(Toggle(nullptr, "Region colour grade", "Each region its own mood: warm tropical Sea Haven, dusty amber Arixo, cool smoggy Chicago, humid green Lost City. Grey weather mutes it.", s.region_grade));
    o.push_back(Steps(nullptr, "Region grade strength", "", s.region_grade_strength, Range(0, 100, 10), "%u%%"));
    o.push_back(Toggle(nullptr, "Smoke lighting", "Smoke and dust lit by the sun: bright edges on its side, darker cores, glowing when you look toward the sun. With Enhanced particles, the 3D smoke lights itself.", s.smoke_lighting));
    o.push_back(Pick("Sky", "Rain", "Wet, shiny ground and falling rain, and water on the lens. Auto: in stormy, overcast skies.", s.rain,
                     {{"auto", "Auto (stormy skies)"}, {"on", "Always"}, {"off", "Off"}}));
    o.push_back(Toggle("Flight", "Exhaust heat haze", "The air shimmers behind the planes' engines.", s.exhaust_haze));
    o.push_back(LiveRow(Live::Flight, "Active effects",
        "Heat haze, rendered trail segments and airflow segments tracked this frame. Trails depend on flight and weather."));
    o.push_back(Toggle(nullptr, "Contrails", "The trails planes leave from their wingtips, and condensation there inside clouds. Red Skies particles: the game's own wing trails are drawn this way, as thin vapour. Off: none of them.", s.contrails));
    o.push_back(Steps(nullptr, "Contrail width", "How wide the contrails are.", s.contrail_width, Range(25, 400, 25), "%u%%"));
    o.push_back(Steps(nullptr, "Contrail density", "How thick and visible the contrails are.", s.contrail_density, Range(0, 400, 25), "%u%%", {{0, "None"}}));
    o.push_back(Steps(nullptr, "Contrail length", "How long the contrails stay in the air.", s.contrail_length, Range(25, 400, 25), "%u%%"));
    o.push_back(Toggle(nullptr, "Wingtip vapour", "Condensation from the wingtips inside smoke and visible terrain mist, stronger the faster and harder a plane turns. It joins the contrail where there is one.", s.vapour_trails));
    o.push_back(Steps(nullptr, "Vapour width", "How wide the wingtip vapour is.", s.vapour_width, Range(25, 400, 25), "%u%%"));
    o.push_back(Steps(nullptr, "Vapour density", "How thick and visible the wingtip vapour is.", s.vapour_density, Range(0, 400, 25), "%u%%", {{0, "None"}}));
    o.push_back(Steps(nullptr, "Vapour length", "How long the wingtip vapour stays in the air.", s.vapour_length, Range(25, 400, 25), "%u%%"));
    o.push_back(Toggle(nullptr, "Trails react to the air", "Contrails and wingtip vapour grow denser, wider and longer inside clouds, mist and smoke, and the hot air of fires and explosions thins them out and cuts them short. Off: only the sizes above.", s.trail_dynamic));
    o.push_back({"Vegetation", "Vegetation quality", "Sets every row below it. Performance: half the grass, moss as a surface only, 0.5 ms of GPU time. Balanced: 75%, 1 ms. High: 100%, 2 ms. Ultra: 150%, moss leaves, finer shade, 3 ms. Custom: a row changed by hand.",
                 [&s] {
                     const std::string q = app::VegetationPreset(s);
                     return std::string(q == "performance" ? "Performance" : q == "balanced" ? "Balanced" : q == "high" ? "High" : q == "ultra" ? "Ultra" : "Custom");
                 },
                 [&s](int d) {
                     static constexpr const char* kNames[] = {"performance", "balanced", "high", "ultra"};
                     const std::string q = app::VegetationPreset(s);
                     int i = d > 0 ? -1 : 0;
                     for (int k = 0; k < 4; k++) if (q == kNames[k]) i = k;
                     app::ApplyVegetationPreset(s, kNames[(i + d + 4) % 4]);
                 }});
    o.back().choice = true;
    o.push_back(Toggle(nullptr, "Grass and moss", "Plants on the terrain, placed by what kind of ground it is: coast, jungle, meadow, desert, cliff or ruin. Off: the game's own bare ground.", s.ground_cover));
    o.push_back(Toggle(nullptr, "Tall grass", "Real blades and plants, drawn by mesh shaders. Off: grass painted onto the ground close by.", s.grass_blades));
    o.push_back(LiveRow(Live::Vegetation, "Active vegetation", "Blades and plants drawn this frame, how many of the ones asked for the GPU budget lets through, and their GPU time."));
    o.push_back(Steps(nullptr, "Grass density", "100% is about 60 blades a square metre.", s.grass_density, {25, 50, 75, 100, 150, 200, 300, 400, 600, 800}, "%u%%"));
    o.push_back(Steps(nullptr, "Grass draw distance", "The farthest blade, in metres. Past it the ground itself carries the grass' colour on.", s.grass_distance, {40, 80, 120, 160, 240, 320, 500, 750, 1000, 1500, 2000, 3000, 4000, 5000, 6000, 8000, 10000}, "%u m"));
    o.push_back(Steps(nullptr, "Grass height", "100% is natural: about 0.5 to 1.1 m, by the species. 600% makes blades as tall as a house's first floor.", s.grass_height, {25, 50, 75, 100, 150, 200, 300, 400, 600, 800, 1000, 1200, 1500}, "%u%%"));
    o.push_back(Steps(nullptr, "Grass thickness", "How wide each blade is. 100% is natural.", s.grass_width, {25, 50, 75, 100, 150, 200, 300, 400, 500, 600, 800, 1000}, "%u%%"));
    o.push_back(Steps(nullptr, "Vegetation coverage", "How fully plants fill the ground they can grow on.", s.grass_coverage, {50, 75, 100, 125, 150, 200, 250, 300}, "%u%%"));
    o.push_back(Pick(nullptr, "Blade detail", "How large a blade must be on the screen to be drawn with all of its bend. Blades far away are always simpler.", s.grass_detail, {{"simple", "Simple"}, {"medium", "Medium"}, {"detailed", "Detailed"}}));
    o.push_back(Toggle(nullptr, "Grass species", "Several grasses in clumps by the ground they stand on: coastal, meadow, dry, forest floor, cliff. Off: one grass everywhere.", s.grass_species));
    o.push_back(Pick(nullptr, "Wildflowers and ground cover", "Flowers, ferns, clover, shrubs, reeds at the water and ivy on walls.", s.vegetation_flowers, {{"off", "Off"}, {"sparse", "Sparse"}, {"medium", "Medium"}, {"high", "High"}}));
    o.push_back(Toggle(nullptr, "Moss and lichen", "On rock and damp ground, drawn as Moss rendering says.", s.moss_blades));
    o.push_back(Pick(nullptr, "Moss rendering", "Material: the rock's own surface, at every distance. Hybrid: that, with cushions standing out of it close by. Leaves: small leaves too, twice as far.", s.moss_mode, {{"material", "Material"}, {"hybrid", "Hybrid"}, {"leaves", "Leaves"}}));
    o.push_back(Steps(nullptr, "Moss height", "100% is about 4 to 10 cm.", s.moss_height, {25, 50, 75, 100, 150, 200, 300, 400, 600, 800, 1000, 1200, 1500}, "%u%%"));
    o.push_back(Steps(nullptr, "Moss density", "How closely its leaves stand.", s.moss_density, {25, 50, 75, 100, 150, 200, 300, 400, 600, 800}, "%u%%"));
    o.push_back(Steps(nullptr, "Moss distance", "The farthest cushion with a shape of its own, in metres. Past it moss is the rock's surface.", s.moss_distance, {10, 20, 30, 40, 60, 80, 100, 150, 200, 300, 400, 500, 750, 1000, 1500, 2000, 3000, 5000, 7500, 10000}, "%u m"));
    o.push_back(Steps(nullptr, "Moss thickness", "How wide each leaf is. 100% is natural.", s.moss_width, {25, 50, 75, 100, 150, 200, 300, 400, 500, 600, 800, 1000}, "%u%%"));
    o.push_back(Pick(nullptr, "Light through leaves", "Blades and tree leaves glow when the sun is behind them. Approximate: weaker.", s.grass_transmission, {{"off", "Off"}, {"approximate", "Approximate"}, {"on", "On"}}));
    o.push_back(Pick(nullptr, "Grass shade", "Analytical: darker toward the roots. Cached: how much sun the grass around lets through, too. Detailed: also the clumps' own shade.", s.vegetation_shadows, {{"analytical", "Analytical"}, {"cached", "Cached"}, {"detailed", "Detailed"}}));
    o.push_back(Toggle(nullptr, "Propeller wash", "Aircraft and airships flying low press and stir the grass. Follows Wake through effects.", s.grass_propwash));
    o.push_back(Toggle(nullptr, "Explosion interaction", "Explosions push the grass outward in a ring.", s.grass_blast));
    o.push_back(Toggle(nullptr, "Lasting damage", "Blasts and crashes flatten and scorch the grass. It rises again in under a minute; burnt ground takes minutes.", s.vegetation_damage));
    o.push_back({nullptr, "Vegetation GPU budget", "The GPU time a frame the vegetation keeps to, by drawing fewer blades when it takes longer. Off: every blade asked for.",
                 [&s] {
                     if (s.vegetation_budget <= 0) return std::string("Off");
                     char b[32];
                     std::snprintf(b, sizeof b, "%.1f ms", s.vegetation_budget);
                     return std::string(b);
                 },
                 [&s](int d) {
                     static constexpr float kMs[] = {0, 0.5f, 1, 1.5f, 2, 3, 4, 6, 8};
                     int i = 0, n = int(std::size(kMs));
                     for (int k = 0; k < n; k++) if (s.vegetation_budget >= kMs[k]) i = k;
                     s.vegetation_budget = kMs[std::clamp(i + d, 0, n - 1)];
                 }});
    o.push_back(Steps(nullptr, "Bending rate", "Steps a second of the grass' bending; the blades move smoothly between them.", s.vegetation_wind_rate, {15, 20, 30, 60}, "%u Hz"));
    o.push_back(Pick(nullptr, "Season", "The plants' colours and flowers.", s.vegetation_season, {{"summer", "Summer"}, {"spring", "Spring"}, {"autumn", "Autumn"}, {"winter", "Winter"}}));
    o.push_back(Pick(nullptr, "Vegetation backend", "Mesh shaders: compute culling and indirect mesh dispatch, on every supported GPU. Work graph: the GPU schedules the same work itself (D3D12 Work Graphs), on GPUs that have them; else as Mesh shaders. The picture is the same.", s.vegetation_backend, {{"auto", "Auto (mesh shaders)"}, {"mesh", "Mesh shaders"}, {"work_graph", "Work graph (experimental)"}}));
    o.push_back(Steps(nullptr, "Foliage sway", "Wind response of the grass, plants and trees. 0% is off; 200% doubles it, subject to a near-camera safety limit.", s.foliage_sway, Range(0, 200, 25), "%u%%", {{0, "Off"}}));
    o.push_back(Steps(nullptr, "Wind strength", "How hard the wind blows on everything it moves: grass, moss, trees, the sea, smoke, particles and clouds. 100% is the level's own.", s.wind_strength, Range(0, 200, 25), "%u%%", {{0, "Calm"}}));
    o.push_back(Steps(nullptr, "Wind variation", "How far the wind's direction swings over time and swirls across the ground: one hillside's grass leans another way than the next, and waves sweep through it. 0% is one steady direction.", s.wind_variation, Range(0, 200, 25), "%u%%", {{0, "Steady"}}));
    o.push_back(Steps(nullptr, "Wind gusts", "How strong and how often gusts sweep through, each from a direction of its own. 0% is no gusts.", s.wind_gusts, Range(0, 200, 25), "%u%%", {{0, "Off"}}));
    o.push_back({nullptr, "Foliage status", "Count of animated vegetation draws in the last frame. Zero is normal when no identified foliage is visible or sway is off.",
                 [] {
                     if (!g_in_game) return std::string("Shown in game");
                     if (!app::Get().foliage_sway) return std::string("Off");
                     std::lock_guard lock(gpu::g_stats_mutex);
                     return std::to_string(gpu::g_stats.foliage_draws) + " animated draws";
                 }, {}, false, true});
    o.push_back(Steps("Flight", "Wake through effects", "Nearby moving aircraft and airships stir local clouds, mist, smoke and dust. The air gradually settles.", s.effect_wake, Range(0, 200, 25), "%u%%", {{0, "Off"}}));
    o.push_back(Pick("HDR", "HDR", "Auto: HDR10 when Windows Use HDR is on for this display. Off: SDR. See Output status for the actual mode.", s.hdr, {{"auto", "Auto"}, {"off", "Off"}}));
    o.push_back({nullptr, "Output status", "Live output mode and effective paper white / peak in nits. The launcher itself is SDR. Enable Use HDR in Windows Display settings on the game monitor.",
                 [] {
                     if (!g_in_game) return std::string("Shown in game");
                     std::lock_guard lock(gpu::g_stats_mutex);
                     const auto& gs = gpu::g_stats;
                     if (gs.hdr) {
                         char b[96];
                         std::snprintf(b, sizeof b, "HDR10 (%.0f / %.0f nits)", gs.hdr_effective_paper, gs.hdr_effective_peak);
                         return std::string(b);
                     }
                     if (app::Get().hdr == "off") return std::string("SDR (Off)");
                     if (gs.hdr_failed) return std::string("HDR unavailable (see log)");
                     if (gs.hdr_windows) return std::string("HDR pending");
                     return std::string("SDR (Windows HDR off / unavailable)");
                 }, {}, false, true});
    o.push_back(Steps(nullptr, "Paper white", "Base SDR white brightness, including the settings overlay. Effective paper white cannot exceed peak brightness. Only affects active HDR.", s.hdr_paper_white, Range(80, 500, 10), "%u nits"));
    o.push_back(Steps(nullptr, "Peak brightness", "Highlight ceiling at 100% Highlights. Display uses the current monitor's reported peak (1000 nits if unavailable). Only affects active HDR.", s.hdr_peak,
                      {0, 200, 300, 400, 500, 600, 800, 1000, 1200, 1500, 2000, 3000, 4000, 10000}, "%u nits", {{0, "Display"}}));
    o.back().value = [&s] {
        char b[80];
        if (s.hdr_peak) {
            std::snprintf(b, sizeof b, "%u nits", s.hdr_peak);
        } else {
            std::lock_guard lock(gpu::g_stats_mutex);
            const auto& gs = gpu::g_stats;
            if (g_in_game && gs.hdr && gs.hdr_display_peak > 0)
                std::snprintf(b, sizeof b, "Display (%.0f nits)", gs.hdr_effective_peak);
            else if (g_in_game && gs.hdr)
                std::snprintf(b, sizeof b, "Display (1000 fallback)");
            else
                std::snprintf(b, sizeof b, "Display");
        }
        return std::string(b);
    };
    o.push_back(Steps(nullptr, "Highlights", "0%: no highlight expansion; 100%: brightest game pixels reach the selected peak. Does not boost the settings overlay. Only affects active HDR.", s.hdr_highlights, Range(0, 100, 5), "%u%%"));
    o.push_back(Steps("Quality", "Effects preset", "Manual uses the selected values. Balanced and Performance cap expensive effects without changing meshes, textures or DLSS.", s.effects_profile, {0,1,2}, "%u", {{0,"Manual"},{1,"Balanced"},{2,"Performance"}}));
    o.push_back(LiveRow(Live::Quality, "Effective quality",
        "Current quality tier after adaptive limits and the measured GPU time used by the effects budget. Excludes other frame costs."));
    o.push_back(Toggle(nullptr, "GPU geometry cache", "Keep immutable generated mesh buffers in GPU-local memory across frames, with a bounded cache. Does not change mesh detail.", s.mesh_gpu_cache));
    o.push_back(Toggle(nullptr, "Reuse unchanged geometry", "Reuse geometry buffers while the scene stays unchanged.", s.rt_reuse_scene));
    o.push_back(Steps(nullptr, "Cloud resolution", "Render the sky march at 1/N of each world dimension, with temporal history. 4 saves GPU work.", s.cloud_divisor, {2, 3, 4}, "1/%u"));
    o.push_back(Steps(nullptr, "Terrain mist samples", "Maximum samples along the terrain mist ray. Does not change horizon fog.", s.mist_samples, {8, 12, 16, 24, 32}, "%u"));
    o.push_back(Steps(nullptr, "Ocean simulation rate", "Update FFT waves at this maximum rate; 0 updates each rendered frame. Low rates may show stepped animation.", s.ocean_hz, {0, 30, 45, 60, 90, 120}, "%u Hz", {{0, "Every frame"}}));
    o.push_back(Steps(nullptr, "Coastal simulation rate", "Limit shallow-water solver updates independently. Coast changes force a refresh.", s.coast_hz, {0, 20, 30, 45, 60}, "%u Hz", {{0, "Every frame"}}));
    o.push_back(Steps(nullptr, "Bloom / light rays resolution", "Scale the bloom, exposure and god-ray pyramid. 4 starts at quarter resolution.", s.post_divisor, {2, 3, 4}, "1/%u"));
    o.push_back(Steps(nullptr, "Dynamic light budget", "Maximum selected explosion and glow lights in the full-screen light pass.", s.effect_light_budget, {8, 16, 24, 32, 48}, "%u"));
    o.push_back(Toggle(nullptr, "Adaptive effects budget", "Optional: adjust selected effect workload after sustained measured GPU effect cost. Does not change meshes or DLSS. No guaranteed frame-rate target.", s.adaptive_effects));
    o.push_back(Steps(nullptr, "GPU effects budget", "Target combined measured RT, sky, water and dynamic-light GPU cost, not total frame time.", s.effects_gpu_budget, {4, 6, 8, 10, 12, 16, 20, 24}, "%u ms"));
    o.push_back(Steps("Flight", "Aircraft effects distance", "Track nearby craft for contrails and air wakes. Lower reduces CPU work; distant trails may disappear.", s.effects_distance, {500, 1000, 1500, 2000, 3000}, "%u"));
    o.push_back(Toggle(nullptr, "Moving scenery airflow", "Allow nearby moving rigid assets outside the unit list to stir the air. Off keeps known aircraft and airship units only.", s.air_asset_wakes));
    o.push_back(Steps(nullptr, "Atmospheric wake budget", "Maximum local wake capsules shared by grass, clouds, fog banks and particles. Lower reduces shader work.", s.air_wake_budget, {4, 8, 12}, "%u"));
    o.push_back(Steps(nullptr, "Vapour and spray budget", "Maximum visible contrail and water spray segments. Lower reduces full-screen shader work.", s.effects_segments, {8, 16, 24, 48, 96}, "%u"));
    o.push_back(Steps("Water", "Shore collection interval", "Collect coastal geometry every N rendered frames, not every draw every frame. Higher reduces CPU work but takes longer to discover newly visible coast.", s.coast_collect_interval, {1, 2, 4, 8}, "%u frames"));
    o.push_back(Toggle(nullptr, "Coastal simulation", "GPU shallow-water currents and persistent foam. Off retains FFT ocean and analytical shoreline breakers.", s.coastal_simulation));
    o.push_back(Steps(nullptr, "Aircraft wake budget", "Maximum flyby surface segments. Uses the existing water wake budget; lower reduces shader work.", s.aircraft_wake_budget, {4, 8, 12, 16}, "%u"));
    o.push_back(Toggle(nullptr, "Coastal spray", "Draw simulated coastal spray particles. Independent of aircraft spray and boat wakes.", s.coastal_spray));
    if (!raster) o.push_back(Steps("Lighting", "Soft shadow rays", "Rays per pixel for soft sun shadows. Fewer rays reduce GPU cost but may increase noise.", s.rt_shadow_samples, {1, 2, 4}, "%u"));
    if (!raster) o.push_back(Toggle(nullptr, "Ray traced cutout geometry", "Include alpha-tested foliage and fences in the shared ray-tracing scene. Off reduces scene cost, but these objects lose ray-traced shadows/reflections/GI.", s.rt_cutout_geometry));
    return o;
}

std::vector<PageOpt> SubtitleOptions() {
    app::Settings& s = app::Get();
    std::vector<PageOpt> o;
    o.push_back(Toggle("SUBTITLES", "Subtitles", "Show dialogue as text.", s.subtitles));
    o.push_back(Pick(nullptr, "Subtitle language", "Auto: the language of the voices.", s.subtitles_language,
                     {{"auto", "Auto"}, {"en", "English"}, {"de", "German"}, {"fr", "French"}}));
    o.push_back(Toggle(nullptr, "At the speaker", "A line under the plane it comes from, or on the screen's edge toward it when off screen. Off: at the bottom.", s.subtitles_positional));
    o.push_back(Toggle(nullptr, "Speaker names", "The speaker's name over the line.", s.subtitle_speaker_names));
    o.push_back(Steps(nullptr, "Size", "The text's size. 100%: a line is 2.6% of the screen's height at any resolution, never smaller than your Windows display scale allows.", s.subtitle_size, Range(50, 300, 10), "%u%%"));
    o.push_back(Steps(nullptr, "Background", "The box behind a line.", s.subtitle_background, Range(0, 100, 5), "%u%%", {{0, "None"}}));
    o.push_back(Toggle(nullptr, "Sound captions", "Captions for sounds: [explosion], [engine roars] and the like.", s.closed_captions));
    o.push_back(Toggle(nullptr, "Music captions", "A caption as a music track starts: [Intense battle music].", s.music_captions));
    o.push_back(Toggle(nullptr, "Interface sound captions", "Captions for the menus' own sounds as you move and choose: [menu selection]. Needs Sound captions.", s.ui_captions));
    return o;
}

enum class Page { None, Modern, Subs, Game, FreeCam, Campaign, Packs, Pacing };
Page g_page = Page::None;
Page g_parent = Page::None;  // where Esc / Back goes: the launcher's panel, or in game the Settings page
// the page's place: its tab, the row in the tab (-1: the button at the bottom right), the first row shown
int g_ptab = 0, g_psel = 0, g_pscroll = 0;
int g_game_tab = 0, g_game_sel = 0, g_game_scroll = 0;  // the in-game Settings page's, kept while a page from it is up

void OpenPage(Page p) {
    if (g_page == Page::Game) g_game_tab = g_ptab, g_game_sel = g_psel, g_game_scroll = g_pscroll;
    g_parent = g_page == Page::Game ? Page::Game : Page::None;
    g_page = p;
    g_ptab = g_psel = g_pscroll = 0;
    g_page_dirty = true;
    g_wait_release = true;
}

void ClosePage() {
    g_page = g_parent;
    g_parent = Page::None;
    if (g_page == Page::Game) g_ptab = g_game_tab, g_psel = g_game_sel, g_pscroll = g_game_scroll;
    g_page_dirty = true;
    g_wait_release = true;
}

bool g_minimized = false;  // in game: the menu folded into its button in the corner, the game in view
// in game: the particle viewer (Cheats tab; gpu/fx_viewer.h), the menu's panel put away for its own, the free camera
// flying round the effect it plays
bool g_viewer = false;
bool g_viewer_hidden = false;  // its panel hidden (Y, H): the effect alone on screen
int g_viewer_row = 0;          // its settings' selected row
bool g_viewer_over_panel = false;
int g_viewer_scroll = 0;        // the effects' list's first line shown  // the mouse over its panels last frame: a drag there is no orbit
void OpenViewer() {
    g_viewer = true;
    g_viewer_hidden = false;
    g_wait_release = true;
    gpu::fx_viewer::g_place++;  // in front of the camera as it is now
    // the Red Skies side's system: the one set (Enhanced for Vanilla), the viewer's choice from then on (the setting
    // left as it is)
    if (app::g_particles_view.load() == 0) {
        const std::string& ps = app::Get().particle_system;
        app::g_particles_view = ps == "redskies" ? 1 : 2;
    }
    gpu::fx_viewer::g_on = true;
}
void CloseViewer() {
    g_viewer = false;
    g_wait_release = true;
    gpu::fx_viewer::g_on = false;
    app::g_particles_view = 0;  // the game's own setting again
}
// the model viewer (gpu/model_viewer.h): its own screen, as the particle viewer's
bool g_models = false;
bool g_models_hidden = false;
int g_models_row = 0, g_models_scroll = 0;
void OpenModels() {
    if (g_viewer) CloseViewer();
    g_models = true;
    g_models_hidden = false;
    g_wait_release = true;
    gpu::model_viewer::g_on = true;
}
void CloseModels() {
    g_models = false;
    g_wait_release = true;
    gpu::model_viewer::g_on = false;
}
ImVec2 g_panel0, g_panel1;  // page bounds for the minimize button

// Frame pacing and latency: the fps cap and who holds it, the GPU maker's low latency driver technology, and the
// Windows timer and priorities (app::Pace, gpu/low_latency.h); everything but the GPU queue's priority applies at once
std::vector<PageOpt> PacingOptions() {
    app::Settings& s = app::Get();
    std::vector<PageOpt> o;
    o.push_back(Steps("Frame rate", "FPS cap", "The most frames each second. The game was made for 30; its own timer follows this cap (Unlimited or above 240: frame by frame), changed in game from the next start. With frame generation the rendered frames are also kept under the display's refresh.",
                      s.fps_cap, {0, 1, 30, 60, 90, 120, 144, 165, 240}, "%u fps", {{0, "Unlimited"}, {1, "Display refresh"}}));
    o.push_back(Toggle(nullptr, "G-SYNC / FreeSync cap", "With VSync on, caps a few frames under the refresh (157 at 165 Hz) so frames never queue behind VSync: the lowest latency on a variable refresh display. On a fixed refresh display it judders; leave it off.",
                       s.vrr_cap));
    o.push_back(Pick(nullptr, "Frame limiter", "Auto lets NVIDIA Reflex, AMD Anti-Lag 2 or Intel XeLL hold the FPS cap at the frame's start where it already waits: one pacer, the smoothest with low latency on. Precise uses Red Skies' own high resolution timer, which sleeps, then spins the last moment.",
                     s.frame_limiter, {{"auto", "Auto"}, {"precise", "Precise timer"}}));
    o.push_back(Pick("Latency", "Low latency", "Your graphics card's own: NVIDIA Reflex, AMD Anti-Lag 2 (RX 5000 and newer, Adrenalin 24.7.1+) or Intel XeLL. The CPU waits at the start of each frame so the GPU's queue stays short: less input lag. Boost keeps an NVIDIA card's clocks up. Frame generation keeps it on.",
                     s.low_latency, {{"off", "Off"}, {"on", "On"}, {"boost", "On + Boost"}}));
    o.push_back(Steps(nullptr, "Queued frames", "How far the CPU may get ahead of the screen with DXGI's own swap chain (AMD and Intel cards without frame generation). 1 is the lowest latency; 2 can be smoother when the CPU's frame times vary.",
                      s.max_frame_latency, {1, 2, 3}, "%u"));
    o.push_back({nullptr, "Status", "What runs now: the low latency technology, who holds the FPS cap, and the queue.",
                 [] {
                     auto status = app::LatencyStatus();
                     return status.empty() ? std::string(g_in_game ? "Waiting for the first frame" : "Shown in game") : status;
                 }, {}, false, true});
    o.push_back(Toggle("Windows", "Timer resolution", "The finest Windows timer (0.5 ms) and no power throttling (EcoQoS) for the game, so frame waits end on time.",
                       s.timer_resolution));
    o.push_back(Toggle(nullptr, "Thread priority (MMCSS)", "The game's and the renderer's threads in Windows' multimedia scheduler as Games, so background programs do not delay a frame.",
                       s.mmcss));
    o.push_back(Toggle(nullptr, "High priority", "Above normal CPU priority for the game, and a high priority queue on the GPU (the GPU queue at the next start).",
                       s.high_priority));
    return o;
}

std::vector<PageOpt> FreeCamOptions() {
    std::vector<PageOpt> o;
    o.push_back(Steps("MOVEMENT", "Speed", "How fast it flies. Hold Faster (Shift, or A on a controller) for 4 times, Slower (Z, or X) for a fifth.",
                      free_cam::g_speed, {5, 10, 20, 40, 80, 150, 300, 500}, "%u m/s"));
    o.push_back(Steps(nullptr, "Look sensitivity", "How fast the mouse, the look keys and the stick turn the camera.",
                      free_cam::g_look, Range(25, 300, 25), "%u%%"));
    o.push_back(Toggle(nullptr, "Invert look", "Up and down look the other way, like a plane's stick.", free_cam::g_invert));
    o.push_back(Toggle(nullptr, "Mouse always looks when minimized",
                       "With the menu minimized, moving the mouse turns the camera without holding Mouse look (right "
                       "mouse button).",
                       free_cam::g_mouse_always));
    o.push_back({nullptr, "Keys and mouse buttons",
                 "Enter or a click: choose the free camera's keys.",
                 [] { return std::string(">"); },
                 [](int) { OpenBindings(free_cam::Actions(), free_cam::ResetBindings, "FREE CAMERA KEYS"); }});
    o.push_back(Steps(nullptr, "Sticks",
                      "With the menu minimized: one stick moves (forward, back, sideways), the other looks. LT and RT "
                      "slide down and up, LB and RB roll, hold A to go faster and X slower, Y goes back to your plane.",
                      free_cam::g_pad_layout, {0, 1}, "%u", {{0, "Left moves, right looks"}, {1, "Left looks, right moves"}}));
    return o;
}

// the main panel's sections, as tabs: the rows of each, most used first
struct Tab {
    const char* name;
    std::vector<int> rows;
};
const std::vector<Tab>& Tabs() {
    static const std::vector<Tab> t = {
        {"Game", {kGame, kAudioOut, kLanguage, kSubsPage, kSkipIntro, kAddToSteam, kLauncherAtStart, kReset, kQuit}},
        {"Display", {kDisplayMode, kResolution, kAspect, kVsync, kPacingPage, kShotKey, kVanillaKey, kShotHdr, kShotHdrFormat, kDiagnostics}},
        {"Graphics", {kRenderRes, kModernPage, kAntiAlias, kFiltering, kDrawDistance, kVideoUpscale}},
        {"HUD", {kShowHud, kHud, kHudScale, kTargetMarkers, kHudOverride, kFpsCounter, kFpsScale, kAnimationsRow}},
        {"Camera", {kFov, kSway, kAliveCam, kAliveMotion, kAliveShake, kFreeCamPage}},
        {"Controls", {kDevice, kBindings, kKeyPlayer, kMouseMode, kMouse, kMousePitch, kTriggers, kCrash}},
        {"Packs", {kTextures, kMeshes, kPacksPage, kDumpMeshes, kDumpSort, kDumpCodec, kDumpGame}},
        {"Cheats", {kCheatKeys, kCheatPlanes, kCheatHealth, kCheatAmmo, kCheatBoost, kCheatMoney, kCheatTokens}},
    };
    return t;
}
// Only the in-game Cheats tab offers mission travel. Leaving the subpage
// keeps the choice editable until the whole overlay closes.
const campaign::Mission* g_destination = nullptr;

std::vector<PageOpt> CampaignOptions() {
    std::vector<PageOpt> options;
    const char* region = nullptr;
    for (const auto& mission : campaign::missions) {
        const bool first = !region || std::strcmp(region, mission.region) != 0;
        region = mission.region;
        const auto* m = &mission;
        options.push_back({first ? region : nullptr, m->title,
                           "Choose a mission, then Resume or press Insert to start from the beginning. "
                           "Unsaved progress will be lost. The game can autosave. Achievements become Casual.",
                           [m] { return std::string(g_destination == m ? "Selected" : "Choose"); },
                           [m](int) { g_destination = m; ClosePage(); }, false, true});
    }
    return options;
}


void BrowseModel(std::string& name) {
    auto models = app::ExeDir() / "models";
    std::error_code ec;
    std::filesystem::create_directories(models, ec);
    wchar_t file[32768]{};
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = g_hwnd;
    of.lpstrInitialDir = models.c_str();
    of.lpstrTitle = L"Choose a trusted image model from the Red Skies models folder";
    of.lpstrFilter = L"Image models\0*.onnx;*.pth;*.pt;*.safetensors\0";
    of.lpstrFile = file;
    of.nMaxFile = 32768;
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&of)) return;
    std::filesystem::path chosen(file);
    if (std::filesystem::equivalent(chosen.parent_path(), models, ec))
        name = Utf8(chosen.filename());
    else
        MessageBoxW(g_hwnd, L"Place your model in the models folder beside RedSkies.exe first.", L"Red Skies", MB_OK);
    g_input_cooldown = 15;
}

// ---- what the packs hold beside the game's own: the mesh presets and how many of the game's sections each refines,
// the processed textures, material maps and cutscenes against the game's totals (written by tools/refine.py as
// .redskies-sources), and the hand-made texture replacements. Scanned on a worker every few seconds while the page reads it
namespace packstat {
struct Preset {
    bool built = false, current = false;
    uint32_t sections = 0, detailed = 0, surface = 0, vanilla = 0;
    uint64_t tris_before = 0, tris_after = 0;
};
struct Snapshot {
    bool ready = false;
    Preset mesh[3];
    uint32_t tex = 0, mats = 0, videos = 0, manual = 0;
    int tex_total = -1, mats_total = -1, videos_total = -1;
};
std::mutex g_lock;
Snapshot g_snap;
std::atomic<bool> g_busy{false};
double g_scanned = -1e9;

uint32_t Lines(const std::filesystem::path& p) {
    std::ifstream in(p);
    std::string line;
    uint32_t n = 0;
    while (std::getline(in, line)) n += !line.empty() && line != "\r";
    return n;
}
int Sources(const std::filesystem::path& dir) {
    std::ifstream in(dir / ".redskies-sources");
    int n = -1;
    return in >> n ? n : -1;
}
bool Image(const std::filesystem::path& p) {
    std::string e = p.extension().string();
    for (char& c : e) c = char(std::tolower(static_cast<unsigned char>(c)));
    return e == ".dds" || e == ".png";
}

Snapshot Scan() {
    namespace fs = std::filesystem;
    Snapshot s;
    std::error_code ec;
    const fs::path root = app::ExeDir();
    static constexpr const char* kDirs[] = {"low", "medium", "high"};
    for (int q = 0; q < 3; q++) {
        Preset& p = s.mesh[q];
        const fs::path dir = root / "meshes/replacement/_local" / kDirs[q];
        p.built = fs::is_regular_file(dir / "local.rsp", ec) && fs::is_regular_file(dir / "ModelDetails.csv", ec);
        if (!p.built) continue;
        std::string marker;
        if (std::ifstream in(dir / ".redskies-generated"); in) std::getline(in, marker);
        while (!marker.empty() && (marker.back() == '\r' || marker.back() == ' ')) marker.pop_back();
        p.current = marker == "meshes 2";
        // each refined section: Category, Draw key, Original triangles, New triangles, ..., Method, ...
        std::ifstream in(dir / "ModelDetails.csv");
        std::string line;
        std::getline(in, line);
        while (std::getline(in, line)) {
            if (line.empty() || line == "\r") continue;
            size_t c1 = line.find(','), c2 = c1 == std::string::npos ? c1 : line.find(',', c1 + 1);
            size_t c3 = c2 == std::string::npos ? c2 : line.find(',', c2 + 1);
            if (c3 == std::string::npos) continue;
            const uint32_t before = uint32_t(std::strtoul(line.c_str() + c2 + 1, nullptr, 10));
            const uint32_t after = uint32_t(std::strtoul(line.c_str() + c3 + 1, nullptr, 10));
            const bool relief = line.find(",texture,") != std::string::npos;
            p.sections++;
            p.tris_before += before, p.tris_after += std::max(after, before);
            if (after > before) p.detailed++;
            else if (relief) p.surface++;
            else p.vanilla++;
        }
        // the sections left as the game made them (props, animals, effects)
        const uint32_t kept = Lines(dir / "OriginalModels.csv");
        if (kept) p.sections += kept - 1, p.vanilla += kept - 1;
    }
    const fs::path tex = root / "textures/replacement";
    for (const auto& f : fs::directory_iterator(tex / "_local", ec))
        if (f.is_regular_file(ec) && Image(f.path())) s.tex++;
    s.tex_total = Sources(tex / "_local");
    for (const auto& f : fs::directory_iterator(tex / "_materials", ec))
        if (f.is_regular_file(ec) && Image(f.path())) s.mats++;
    s.mats_total = Sources(tex / "_materials");
    // the hand-made ones: every image in the replacement folders but the generated packs
    for (auto it = fs::recursive_directory_iterator(tex, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        const std::string name = it->path().filename().string();
        if (it.depth() == 0 && it->is_directory(ec) && (name == "_local" || name == "_materials")) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && Image(it->path())) s.manual++;
    }
    const fs::path mov = root / "movies/replacement/_local";
    for (const auto& f : fs::directory_iterator(mov, ec))
        if (f.is_regular_file(ec) && f.path().extension() == ".mp4") s.videos++;
    s.videos_total = Sources(mov);
    s.ready = true;
    return s;
}

// the last scan (a new one started when it is a few seconds old, or a build has just finished)
Snapshot Get() {
    static bool was_busy = false;
    const bool busy = asset_packs::Busy();
    const double now = ImGui::GetTime();
    if (!g_busy.load() && (now - g_scanned > 4.0 || (was_busy && !busy))) {
        g_scanned = now;
        g_busy = true;
        std::thread([] {
            Snapshot s = Scan();
            std::lock_guard<std::mutex> l(g_lock);
            g_snap = std::move(s);
            g_busy = false;
        }).detach();
    }
    was_busy = busy;
    std::lock_guard<std::mutex> l(g_lock);
    return g_snap;
}

std::string Count(uint64_t n) {
    std::string s = std::to_string(n);
    for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), ",");
    return s;
}
std::string OfTotal(uint32_t n, int total, const char* what) {
    if (!n && total < 0) return std::string("None built");
    if (total <= 0) return Count(n) + " " + what;
    return Count(n) + " of " + Count(uint32_t(total)) + " " + what + " (" + std::to_string(int(100.0 * n / total + 0.5)) + "%)";
}
}  // namespace packstat

std::vector<PageOpt> PackOptions() {
    auto& s = app::Get();
    std::vector<PageOpt> o;
    o.push_back({"Status", "Mesh presets",
                 "Which refined mesh presets are built. Old: made by an earlier generator; Refine game meshes rebuilds it. "
                 "Missing presets draw the game's own meshes.",
                 [] {
                     const auto st = packstat::Get();
                     if (!st.ready) return std::string("Checking...");
                     static constexpr const char* names[] = {"Low", "Medium", "High"};
                     std::string v;
                     for (int q = 0; q < 3; q++) {
                         const auto& p = st.mesh[q];
                         if (q) v += "  \xC2\xB7  ";
                         v += names[q];
                         v += !p.built ? " missing" : p.current ? " ready" : " old";
                     }
                     return v;
                 }, {}, false, true});
    auto refined = [&o](const char* label, bool lod) {
        o.push_back({nullptr, label,
                     "The game's mesh sections in this preset: given more detail (more triangles, rounder curves, bevels), "
                     "given surface relief from their texture only, or left as the game made them (flat panels too simple to "
                     "reshape, props, animals and effects). Triangles: the game's total against the preset's.",
                     [lod] {
                         const auto st = packstat::Get();
                         const auto& s = app::Get();
                         const uint32_t q = lod ? s.mesh_lod_quality : s.mesh_quality;
                         if (!st.ready) return std::string("Checking...");
                         if (q > 2) return std::string(lod ? "LOD models off" : "Vanilla: the game's own meshes");
                         const auto& p = st.mesh[q];
                         if (!p.built) return std::string("Not built: the game's own meshes");
                         char b[64];
                         std::snprintf(b, sizeof b, "  \xC2\xB7  triangles x%.1f",
                                       p.tris_before ? double(p.tris_after) / double(p.tris_before) : 1.0);
                         return packstat::Count(p.detailed) + " more detail  \xC2\xB7  " + packstat::Count(p.surface) +
                                " relief only  \xC2\xB7  " + packstat::Count(p.vanilla) + " vanilla  (of " +
                                packstat::Count(p.sections) + ")" + b;
                     }, {}, false, true});
    };
    refined("Refined meshes (normal)", false);
    refined("Refined meshes (LOD)", true);
    o.push_back({nullptr, "Processed textures",
                 "Game textures run through the cleaning and upscaling models (textures\\replacement\\_local), against the "
                 "game's total from the last build. The rest draw the game's own, or a hand-made replacement.",
                 [] {
                     const auto st = packstat::Get();
                     return st.ready ? packstat::OfTotal(st.tex, st.tex_total, "textures") : std::string("Checking...");
                 }, {}, false, true});
    o.push_back({nullptr, "Replacement textures",
                 "Every image in textures\\replacement the game can draw in place of its own: the processed ones "
                 "(_local) and those you add yourself (any other folder, such as generated). Yours win over processed "
                 "ones with the same key. Processed ones are used while Use processed textures is on.",
                 [] {
                     const auto st = packstat::Get();
                     if (!st.ready) return std::string("Checking...");
                     if (!st.tex && !st.manual) return std::string("None");
                     return packstat::Count(st.tex + st.manual) + " images  \xC2\xB7  " + packstat::Count(st.tex) +
                            " processed  \xC2\xB7  " + packstat::Count(st.manual) + " added by you";
                 }, {}, false, true});
    o.push_back({nullptr, "Material maps",
                 "Textures with built normal, roughness and metal maps (textures\\replacement\\_materials), against the game's "
                 "total from the last build. The rest derive their lighting from the colour texture.",
                 [] {
                     const auto st = packstat::Get();
                     return st.ready ? packstat::OfTotal(st.mats, st.mats_total, "textures") : std::string("Checking...");
                 }, {}, false, true});
    o.push_back({nullptr, "Upscaled cutscenes",
                 "Cutscenes processed into movies\\replacement\\_local, against the game's total from the last build. The rest "
                 "play the game's own Bink video.",
                 [] {
                     const auto st = packstat::Get();
                     return st.ready ? packstat::OfTotal(st.videos, st.videos_total, "cutscenes") : std::string("Checking...");
                 }, {}, false, true});
    o.push_back(Toggle("Meshes", "Use refined meshes", "Apply presets to player and AI aircraft, airships, boats, buildings and terrain. Props and animals retain their original meshes. Enable Mesh pack under Packs. Loose OBJ edits win.", s.local_meshes));
    o.push_back(LiveRow(Live::Meshes, "Active meshes",
        "Replacement draws in the last frame and GPU memory reserved for cached meshes."));
    const std::vector<std::pair<uint32_t, const char*>> names = {{0,"Low"}, {1,"Medium"}, {2,"High"}, {3,"Off"}};
    const std::vector<std::pair<uint32_t, const char*>> normal_names = {{0,"Low"}, {1,"Medium"}, {2,"High"}, {3,"Vanilla"}};
    auto normal = Steps(nullptr, "Normal models", "Detail used nearby, or everywhere with LOD models off. Vanilla draws the game's own meshes. Built presets switch without rebuilding.",
                        s.mesh_quality, {0, 1, 2, 3}, "%u", normal_names);
    normal.change = [&s, change = normal.change](int d) {
        change(d);
        if (s.mesh_lod_quality >= s.mesh_quality) s.mesh_lod_quality = 3;
        g_page_dirty = true;
    };
    o.push_back(std::move(normal));
    std::vector<uint32_t> lod{3};
    for (uint32_t q = 0; q < s.mesh_quality && q < 3; ++q) lod.push_back(q);
    o.push_back(Steps(nullptr, "LOD models", "Choose a lower preset for distant models. Low normal models have no lower preset. Missing LOD sections keep normal detail.",
                      s.mesh_lod_quality, lod, "%u", names));
    auto distances = Range(50, 2000, 50);
    for (uint32_t d = 2250; d <= 20000; d += 250) distances.push_back(d);
    o.push_back(Steps(nullptr, "LOD switch distance", "Distance to the model in game units. Normal models end where LOD models begin. Graphics draw distance controls overall visibility.",
                      s.mesh_lod_distance, distances, "%u"));
    o.push_back({nullptr, "Refine game meshes", "Scan original textures and refine all supported models. Builds missing or older presets first. Otherwise rebuilds normal detail. Keep this menu open.",
                 [&s] {
                     if (s.mesh_quality > 2) return std::string("Choose Low, Medium or High");
                     auto ready = [](uint32_t q) {
                         static constexpr const char* dirs[] = {"low", "medium", "high"};
                         std::error_code ec;
                         const auto path = app::ExeDir() / "meshes/replacement/_local" / dirs[q];
                         // made by the current generator (tools/refine.py MESH_GENERATOR): an older preset is rebuilt
                         std::string marker;
                         if (std::ifstream in(path / ".redskies-generated"); in) std::getline(in, marker);
                         while (!marker.empty() && (marker.back() == '\r' || marker.back() == ' ')) marker.pop_back();
                         return std::filesystem::is_regular_file(path / "local.rsp", ec) &&
                                std::filesystem::is_regular_file(path / "ModelDetails.csv", ec) &&
                                std::filesystem::is_regular_file(path / "OriginalModels.csv", ec) && marker == "meshes 2";
                     };
                     const bool have = ready(s.mesh_quality) && (s.mesh_lod_quality >= s.mesh_quality || ready(s.mesh_lod_quality));
                     return std::string(have ? "Rebuild normal" : "Build / update");
                 }, [](int) { asset_packs::Start(true); }, false, true});
    o.push_back(Toggle("Textures", "Use processed textures", "Prefer generated images for matching keys. Off uses manual replacements only.", s.local_textures));
    o.push_back(LiveRow(Live::Textures, "Texture residency",
        "Textures and material maps resident on the GPU, files indexed, pending decodes and memory in use."));
    o.push_back(Toggle(nullptr, "Delete source PNGs", "After conversion, permanently delete each PNG once its DDS is verified. Includes replacement PNGs loaded during play. Turn off to keep originals.", s.delete_source_pngs));
    o.push_back({nullptr, "Open generated folder", "Place custom PNGs here, including subfolders. Use a texture key in the name for in-game replacements.",
                 [] { return std::string("Open"); }, [](int) {
                     auto dir = app::ExeDir() / "textures/replacement/generated";
                     std::error_code ec;
                     std::filesystem::create_directories(dir, ec);
                     if (!ec) ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                 }, false, true});
    o.push_back({nullptr, "Convert PNGs to BC7 DDS", "Convert the generated folder without AI or material tools. Rounds dimensions up to multiples of four. Existing DDS files are protected.",
                 [] { return std::string("Convert"); }, [](int) { asset_packs::ConvertPngs(); }, false, true});
    o.push_back({"Processing", "Open models folder", "Place trusted ONNX or Spandrel image models here. Use Left and Right on either stage to scan and select.",
                 [] { return std::string("Open"); }, [](int) {
                     auto path = app::ExeDir() / "models";
                     std::error_code ec;
                     std::filesystem::create_directories(path, ec);
                     ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                 }, false, true});
    auto stage = [&](const char* label, const char* browse, std::string& name) {
        o.push_back({nullptr, label, "Left and Right browse models. Off skips this step. Select only trusted image models.",
                     [&name] { return name.empty() ? std::string("Off") : name; },
                     [&name](int d) { asset_packs::Cycle(name, d); }});
        o.push_back({nullptr, browse, "Choose a model from the models folder beside RedSkies.exe.",
                     [] { return std::string("Browse..."); }, [&name](int) { BrowseModel(name); }, false, true});
    };
    stage("1. Clean", "Browse cleaning models", s.clean_model);
    stage("2. Upscale", "Browse upscaling models", s.upscale_model);
    o.push_back({nullptr, "Process game textures", "Replaces matching filenames in generated, including subfolders. Keep the menu open. Repeat with the same models to resume.",
                 [] { return std::string("Build"); }, [](int) { asset_packs::Start(false); }, false, true});
    o.push_back({nullptr, "Process game videos", "Upscale the cutscenes, frame by frame, with the same models into movies\\replacement\\_local; the sound stays the game's. Downloads FFmpeg once and needs several GB of free space. Slow: an NVIDIA card with CUDA PyTorch is strongly recommended. Keep the menu open. Build again to resume.",
                 [] { return std::string("Build"); }, [](int) { asset_packs::Start(false, false, true); }, false, true});
    o.push_back({ "Materials", "Build local materials", "Build normal, roughness and metal maps. Replaces matching filenames under generated. Enables local materials and turns off Normals only.",
                  [] { return std::string("Build"); }, [](int) { asset_packs::Start(false, true); }, false, true});
    o.push_back(Toggle(nullptr, "Build from replacements", "When building, use matching replacement PNG or DDS files. Missing images use the original game. Rebuild after changing.", s.material_replacements));
    o.push_back(Steps(nullptr, "AI materials", "Off uses name and colour rules only. Standard downloads PBRify normal and roughness models and CLIP material detection (about 2 GB, plus PyTorch). High adds Marigold metal and roughness (about 2.6 GB more, needs an NVIDIA card). Ultra adds SigLIP 2 and CLIPSeg (about 5.2 GB more) to give each region of an atlas or aircraft sheet its own material. No account needed. Models download once into models\\materials and are checked before use.",
                      s.material_ai, {0, 1, 2, 3}, "%u", {{0, "Off"}, {1, "Standard"}, {2, "High"}, {3, "Ultra"}}));
    o.push_back(Toggle(nullptr, "Use local materials", "Prefer generated maps over manual maps. Works with original and replaced colors. Requires Material lighting and Normals only off.", s.local_materials));
    o.push_back(Toggle(nullptr, "Material lighting (PBR)", "Light eligible opaque surfaces using their local or manual material maps.", s.material_maps));
    o.push_back(LiveRow(Live::Materials, "Active materials",
        "Draws using packed material maps and draws deriving materials from the base texture."));
    o.push_back(Steps(nullptr, "Metallic scale", "Adjust how strongly exposed metal reflects. Zero treats surfaces as dielectric.", s.metal_scale, Range(0, 200, 10), "%u%%"));
    o.push_back(Steps(nullptr, "Roughness scale", "Lower for sharper highlights, higher for a matte surface.", s.roughness_scale, Range(0, 200, 10), "%u%%"));
    o.push_back(Steps(nullptr, "Bump strength", "Adjust relief from material normal maps.", s.material_bumps, Range(0, 200, 25), "%u%%"));
    o.push_back(Steps(nullptr, "Shine", "Adjust the intensity of material highlights.", s.material_shine, Range(0, 200, 25), "%u%%"));
    o.push_back(Steps(nullptr, "Gloss", "Highlights and sky reflections across smooth surfaces such as paint, glass and bare metal, not only on their bumps. Rough rock and masonry are unaffected. Zero restores bump-only highlights.", s.material_gloss, Range(0, 200, 25), "%u%%"));
    o.push_back(Toggle("Surfaces", "Parallax occlusion mapping", "Trace relief from the active texture on nearby opaque surfaces. Works without material maps. Can distort painted markings.", s.pom));
    o.push_back(LiveRow(Live::Surfaces, "Active surfaces",
        "Surface detail and parallax draw counts in the last frame. A draw can use both."));
    o.push_back(Steps(nullptr, "Parallax depth", "Height as a fraction of a texture repeat. Start low to limit stretching.", s.pom_depth, Range(0, 8, 1), "%u%%"));
    o.push_back(Steps(nullptr, "Parallax steps", "More samples improve grazing angles and cost GPU time.", s.pom_steps, {8, 16, 24, 32, 48}, "%u"));
    o.push_back(Toggle(nullptr, "Invert parallax height", "Treat darker pixels as raised instead of bright pixels.", s.pom_invert));
    o.push_back(Toggle(nullptr, "Normals only", "Derive normals from original or replacement surface textures in real time. Bypasses PBR maps. Enable Surface detail below.", s.normal_only));
    o.push_back(Toggle(nullptr, "Surface detail", "Enable texture-derived lighting on opaque world surfaces.", s.surface_detail));
    o.push_back(Steps(nullptr, "Surface detail strength", "Controls the slope of the derived normals.", s.surface_detail_strength, Range(0, 200, 25), "%u%%"));
    o.push_back(Steps(nullptr, "Normal sample radius", "Normals only. Larger radii emphasize broader features.", s.normal_radius, {1,2,3,4}, "%u px"));
    o.push_back(Toggle(nullptr, "Invert normal height", "Normals only. Treat dark areas as raised.", s.normal_invert));
    return o;
}

std::vector<PageOpt> GameOptions() {
    std::vector<PageOpt> o;
    o.push_back(Toggle("Game", "Pause while menu is open",
                       "The game stands still while this menu is open or minimized, and carries on when it closes. "
                       "Settings changed here show at once on the paused picture.",
                       free_cam::g_pause_menu));
    for (const auto& tab : Tabs()) {
        const char* section = tab.name;
        for (int r : tab.rows) {
            PageOpt opt;
            switch (r) {
                case kGame:
                case kLauncherAtStart:
                case kSkipIntro:
                case kAddToSteam:
                case kReset:
                case kQuit:
                case kDumpGame:
                case kDumpCodec:
                    continue;
                case kFreeCamPage: opt = {section, Label(r), Note(r), [] { return std::string(">"); }, [](int) { OpenPage(Page::FreeCam); }}; break;
                case kPacksPage: opt = {section, Label(r), Note(r), [] { return std::string(">"); }, [](int) { OpenPage(Page::Packs); }}; break;
                case kModernPage: opt = {section, Label(r), Note(r), [] { return std::string(">"); }, [](int) { OpenPage(Page::Modern); }}; break;
                case kPacingPage: opt = {section, Label(r), Note(r), [] { return std::string(">"); }, [](int) { OpenPage(Page::Pacing); }}; break;
                case kSubsPage: opt = {section, Label(r), Note(r), [] { return std::string(">"); }, [](int) { OpenPage(Page::Subs); }}; break;
                case kBindings: opt = {section, Label(r), Note(r), [] { return std::string(">"); }, [](int) { OpenBindings(); }}; break;
                default:
                    opt = {section, Label(r), Note(r), [r] { return Value(r); }, [r](int d) { Change(r, d); },
                           r == kDisplayMode || r == kResolution || r == kAspect || r == kLanguage};
            }
            opt.row = r;
            o.push_back(std::move(opt));
            section = nullptr;
            if (r == kDisplayMode)
                o.push_back(LiveRow(Live::Display, "Active output", "Live output resolution, colour format and VSync state."));
            if (r == kRenderRes)
                o.push_back(LiveRow(Live::Graphics, "GPU memory", "Local video memory in use and the budget Windows grants the game."));
            if (r == kRenderRes)
                o.push_back(LiveRow(Live::GpuFrame, "GPU frame",
                    "The GPU's time for a whole frame and the fps it allows, the game's own work in it, and the time "
                    "between frames (frame generation's in-between frames, the present, any idle time)."));
            if (r == kCheatTokens) {
                o.push_back({nullptr, "Campaign missions",
                             "Choose a single-player mission by region. Resume or press Insert to start it. "
                             "Use Clear selection to stay in the current game.",
                             [] { return std::string(">"); }, [](int) { OpenPage(Page::Campaign); }});
                o.push_back({nullptr, "Clear selection",
                             "The title on the right is queued for Resume. Choose this row to cancel the jump.",
                             [] { return std::string(g_destination ? g_destination->title : "None"); },
                             [](int) { g_destination = nullptr; }, false, true});
                o.push_back({nullptr, "Particle viewer",
                             "Plays one effect after another in front of the free camera, again and again: browse "
                             "them, slow them down, pause, change their size and take screenshots. The game stays "
                             "paused. Controller: D-pad, Start, L3, R3, View, Y and B; keyboard and mouse too.",
                             [] { return std::string(">"); }, [](int) { OpenViewer(); }});
                o.push_back({nullptr, "Model viewer",
                             "Every mesh the game has drawn this session, every dumped mesh and every replacement in "
                             "the mesh pack, each alone on a black screen with its texture: turn it, zoom, browse. "
                             "A mesh with a Red Skies version (a replacement mesh or texture) shows Vanilla beside it.",
                             [] { return std::string(">"); }, [](int) { OpenModels(); }});
            }
        }
    }
    return o;
}

int g_tab = 0;
int g_scroll = 0;

int TabOf(int row) {
    const auto& tabs = Tabs();
    for (size_t i = 0; i < tabs.size(); i++)
        for (int r : tabs[i].rows)
            if (r == row) return int(i);
    return -1;
}

// how a main panel row's value is drawn
Kind KindOf(int row) {
    switch (row) {
        case kTextures:
        case kAnimationsRow: return Kind::Choice;
        case kModernPage:
        case kPacingPage:
        case kPacksPage:
        case kSubsPage:
        case kBindings:
        case kFreeCamPage: return Kind::Open;
        case kGame:
        case kReset:
        case kQuit: return Kind::Text;
        case kDumpGame: return Kind::Text;
        case kAddToSteam: return Kind::Text;
        default: return HasOption(row) ? KindOfValue(Value(row)) : Kind::Text;
    }
}

// ------------------------------------------------------------ the panel's parts, shared by every page
// The launcher's main panel, its pages (Advanced graphics, Subtitles, Free camera) and the in-game menu are one look:
// the panel, the RED SKIES ribbon, a row of tabs, the tab's rows, the selected row's description, the hints and a
// big button at the bottom right. In the launcher the panel fills its window; over the game it has the launcher
// window's size (in font heights), centred.
void PanelRect(ImVec2& p0, ImVec2& p1) {
    ImGuiIO& io = ImGui::GetIO();
    const float fs = ImGui::GetFontSize(), m = fs;
    if (!g_in_game) {
        p0 = ImVec2(m, m), p1 = ImVec2(io.DisplaySize.x - m, io.DisplaySize.y - m);
        return;
    }
    float w = std::min(fs * 65.0f, io.DisplaySize.x - 2 * m), h = std::min(fs * 46.0f, io.DisplaySize.y - 2 * m);
    p0 = ImVec2(std::floor((io.DisplaySize.x - w) / 2), std::floor((io.DisplaySize.y - h) / 2));
    p1 = ImVec2(p0.x + w, p0.y + h);
}

// the tabs from x0 to x1 at y, each as wide as its name needs and the rest shared out; the one clicked, or -1
int DrawTabStrip(ImDrawList* dl, float x0, float x1, float y, float h, const std::vector<std::string>& names, int cur,
                 bool input, float fs, float scale) {
    const float t1 = std::max(1.0f, scale);
    const int n = int(names.size());
    if (n < 2 || x1 <= x0) return -1;
    // Shrink padding before scaling text. Long labels keep their share of the strip.
    ImFont* font = ImGui::GetFont();
    float total = 0;
    for (const auto& name : names) total += font->CalcTextSizeA(fs, FLT_MAX, 0, name.c_str()).x;
    const float factor = std::min(1.f, (x1-x0) / (total + n*fs*.8f));
    const float padding = (x1-x0 - total*factor) / n;
    float left = x0, right = x0;
    dl->AddLine(ImVec2(x0, y + h), ImVec2(x1, y + h), kGoldDim, t1);
    int clicked = -1;
    float x = x0;
    for (int i = 0; i < n; i++) {
        const char* name = names[size_t(i)].c_str();
        ImVec2 ts = font->CalcTextSizeA(fs*factor, FLT_MAX, 0, name);
        ImVec2 a(x, y), b(i+1 == n ? x1 : x + ts.x + padding, y + h);
        x = b.x;
        bool on = i == cur;
        if (on) left = a.x, right = b.x;
        bool hover = input && ImGui::IsMouseHoveringRect(a, b, false);
        if (on) {
            dl->AddRectFilledMultiColor(a, b, IM_COL32(150, 30, 22, 235), IM_COL32(150, 30, 22, 235),
                                        IM_COL32(90, 18, 14, 235), IM_COL32(90, 18, 14, 235));

        } else if (hover) {
            dl->AddRectFilled(a, b, IM_COL32(255, 220, 160, 18));
        }
        if (i > 0) dl->AddLine(ImVec2(a.x, a.y + fs * 0.5f), ImVec2(a.x, b.y - fs * 0.5f), IM_COL32(90, 68, 44, 255), t1);
        dl->PushClipRect(a, b, true);
        dl->AddText(font, fs*factor, ImVec2((a.x+b.x-ts.x)/2, (a.y+b.y-ts.y)/2),
                    on ? kWhite : hover ? kGold : kGrey, name);
        dl->PopClipRect();
        if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !on) clicked = i;
    }
    dl->AddRectFilled({motion.left.To(left), y+h-std::max(2.f, fs*.16f)},
                      {motion.right.To(right), y+h}, kGold);
    return clicked;
}

// Keep keyboard focus visible. Wheel scrolling moves focus with the viewport
// so the previously selected row cannot pull the list back to its old position.
int ScrollRows(int& first, int selected, int count, int fit, float wheel) {
    const int limit = std::max(0, count - fit);
    first = std::clamp(first, 0, limit);
    if (wheel != 0) {
        int delta = int(std::round(wheel*2));
        if (!delta) delta = wheel > 0 ? 1 : -1;
        const int next = std::clamp(first - delta, 0, limit);
        if (selected >= 0) selected = std::clamp(selected + next - first, next, std::min(count, next+fit)-1);
        first = next;
    } else if (selected >= 0) {
        first = std::clamp(first, selected-fit+1, selected);
    }
    return selected;
}

// the big crimson button ending at x1, from y, h high: START GAME, RESUME GAME, BACK. *hovered: the mouse is on it,
// *clicked: clicked this frame
void DrawBigButton(ImDrawList* dl, float x1, float y, float h, const char* label, bool sel, bool ready, bool input,
                   float fs, float scale, bool* hovered, bool* clicked) {
    const float t1 = std::max(1.0f, scale);
    ImFont* tf = g_title_font ? g_title_font : ImGui::GetFont();
    float ls = fs * 1.15f;
    ImVec2 ts = tf->CalcTextSizeA(ls, FLT_MAX, 0, label);
    float bw = std::max(fs * 12.0f, ts.x + fs * 3.0f);
    ImVec2 a(x1 - bw, y), b(x1, y + h);
    bool hover = input && ImGui::IsMouseHoveringRect(a, b, false);
    bool on = sel || hover;
    ImU32 top = ready ? (on ? IM_COL32(190, 44, 30, 255) : IM_COL32(150, 30, 22, 255)) : IM_COL32(70, 40, 30, 255);
    ImU32 bot = ready ? (on ? IM_COL32(120, 22, 16, 255) : IM_COL32(90, 18, 14, 255)) : IM_COL32(40, 24, 18, 255);
    float glow = motion.button.To(on && ready ? 1.f : 0.f);
    bool held = hover && ImGui::IsMouseDown(ImGuiMouseButton_Left);
    float inset = motion.press.To(ready && (held || motion.closing >= 0) ? 1.f : 0.f);
    if (FullMotion()) {
        a.x += fs*.12f*inset; b.x -= fs*.12f*inset;
        a.y += fs*.15f*inset; b.y -= fs*.05f*inset;
    }
    if (glow > .01f) {
        float pulse = FullMotion() ? .5f + .5f * std::sin(float(ImGui::GetTime()) * 3.f) : .5f;
        dl->AddRect(ImVec2(a.x - fs * 0.25f, a.y - fs * 0.25f), ImVec2(b.x + fs * 0.25f, b.y + fs * 0.25f),
                    IM_COL32(222, 178, 96, int((60 + 80 * pulse)*glow)), fs * 0.3f, 0, t1 * 2);
    }
    dl->AddRectFilledMultiColor(a, b, top, top, bot, bot);
    dl->AddRect(a, b, on ? kGold : kGoldDim, 0, 0, t1 * 2);
    dl->AddText(tf, ls, ImVec2((a.x + b.x - ts.x) / 2 + fs * 0.05f, (a.y + b.y - ts.y) / 2 + fs * 0.06f), kShadow, label);
    dl->AddText(tf, ls, ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), ready ? (on ? kWhite : kGold) : kGrey, label);
    if (hovered) *hovered = hover;
    if (clicked) *clicked = hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

// two lines of hints at the footer's left
void DrawHints(ImDrawList* dl, float x, float y, float h, const char* line1, const char* line2) {
    float fs = ImGui::GetFontSize(), hy = y + (h - fs * 2.3f) / 2;
    dl->AddText(ImVec2(x, hy), kHint, line1);
    dl->AddText(ImVec2(x, hy + fs * 1.3f), kHint, line2);
}

// the open page's options, split into its tabs at each section; built when the page opens, not every frame
struct BuiltPage {
    std::vector<PageOpt> opts;
    std::vector<std::string> names;
    std::vector<std::vector<int>> tabs;  // indices into opts
};
BuiltPage g_built;

const BuiltPage& CurrentPage() {
    if (!g_page_dirty) return g_built;
    g_page_dirty = false;
    g_built = {};
    g_built.opts = g_page == Page::Modern    ? ModernOptions()
                   : g_page == Page::Pacing  ? PacingOptions()
                   : g_page == Page::Game    ? GameOptions()
                   : g_page == Page::Campaign ? CampaignOptions()
                   : g_page == Page::Packs ? PackOptions()
                   : g_page == Page::FreeCam ? FreeCamOptions()
                                             : SubtitleOptions();
    // A section can resume after a conditional group. Keep the first appearance
    // of each tab and the authored order of its controls, including master switches.
    size_t tab = 0;
    for (int i = 0; i < int(g_built.opts.size()); i++) {
        const char* section = g_built.opts[size_t(i)].section;
        if (section || g_built.tabs.empty()) {
            const char* name = section ? section : "Settings";
            auto it = std::find(g_built.names.begin(), g_built.names.end(), name);
            tab = size_t(it - g_built.names.begin());
            if (it == g_built.names.end()) {
                g_built.names.emplace_back(name);
                g_built.tabs.emplace_back();
            }
        }
        g_built.tabs[tab].push_back(i);
    }
    return g_built;
}

// a page in the panel's look (the pages, and the in-game menu); its button is RESUME GAME in game, else BACK. The
// keys are the launcher's: Up/Down rows (past the ends to the button), Left/Right change, Tab or the shoulder
// buttons the tab, Enter / A acts, Esc / B back (from the in-game menu: back to the game, as Start)
void DrawTabbedPage(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const BuiltPage& pg = CurrentPage();
    if (pg.tabs.empty()) {
        ClosePage();
        return;
    }
    const int ntabs = int(pg.tabs.size());
    const bool main_menu = g_page == Page::Game;

    bool input = !g_wait_release && motion.closing < 0;
    if (g_wait_release && !AnyKeyDown()) g_wait_release = false;
    auto pressed = [input](ImGuiKey a, ImGuiKey b, ImGuiKey c) {
        return input && (ImGui::IsKeyPressed(a, true) || ImGui::IsKeyPressed(b, true) || ImGui::IsKeyPressed(c, true));
    };
    auto pressed_once = [input](ImGuiKey a, ImGuiKey b, ImGuiKey c) {
        return input && (ImGui::IsKeyPressed(a, false) || ImGui::IsKeyPressed(b, false) || ImGui::IsKeyPressed(c, false));
    };
    auto go_tab = [&](int t) {
        g_ptab = (t + ntabs) % ntabs;
        g_psel = 0;
        g_pscroll = 0;
    };
    bool back_tab = pressed_once(ImGuiKey_GamepadL1, ImGuiKey_PageUp, ImGuiKey_PageUp) ||
                    (input && ImGui::IsKeyPressed(ImGuiKey_Tab, false) && io.KeyShift);
    bool next_tab = pressed_once(ImGuiKey_GamepadR1, ImGuiKey_PageDown, ImGuiKey_PageDown) ||
                    (input && ImGui::IsKeyPressed(ImGuiKey_Tab, false) && !io.KeyShift);
    if (ntabs > 1 && back_tab) go_tab(g_ptab - 1);
    else if (ntabs > 1 && next_tab) go_tab(g_ptab + 1);
    g_ptab = std::clamp(g_ptab, 0, ntabs - 1);
    const std::vector<int>& cur = pg.tabs[size_t(g_ptab)];
    const int n = int(cur.size());
    g_psel = std::clamp(g_psel, -1, n - 1);
    auto opt = [&](int i) -> const PageOpt& { return pg.opts[size_t(cur[size_t(i)])]; };
    // a row that opens a page or acts: Enter or a click, never Left/Right
    auto is_action = [&](int i) { return opt(i).action || opt(i).value() == ">"; };
    bool changed_page = false;
    auto change = [&](int i, int d) {
        if (i < 0 || i >= n || !opt(i).change) return;
        opt(i).change(d);
        app::Save();
        changed_page = g_page_dirty || g_bindings || g_minimized;  // it opened a page, the key list or minimized
    };
    if (pressed(ImGuiKey_UpArrow, ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadLStickUp))
        g_psel = g_psel < 0 ? n - 1 : g_psel - 1;
    else if (pressed(ImGuiKey_DownArrow, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadLStickDown))
        g_psel = g_psel < 0 ? 0 : g_psel == n - 1 ? -1 : g_psel + 1;
    if (g_psel >= 0 && !is_action(g_psel)) {
        if (pressed(ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft)) change(g_psel, -1);
        if (pressed(ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight)) change(g_psel, 1);
    }
    bool accept = pressed_once(ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_GamepadFaceDown) ||
                  (input && ImGui::IsKeyPressed(ImGuiKey_Space, false));
    bool leave = pressed_once(ImGuiKey_Escape, ImGuiKey_GamepadFaceRight, ImGuiKey_Escape) ||
                 (main_menu && pressed_once(ImGuiKey_GamepadStart, ImGuiKey_GamepadStart, ImGuiKey_GamepadStart));

    // ---- layout, as the launcher's panel
    const float fs = ImGui::GetFontSize(), pad = fs * 1.6f;
    ImVec2 p0, p1;
    PanelRect(p0, p1);
    motion.Layout(int(g_page), g_ptab, p0, p1);
    g_panel0 = p0, g_panel1 = p1;
    DrawPanel(dl, p0, p1, fs, scale);
    const char* sub = g_page == Page::Modern    ? "ADVANCED GRAPHICS"
                      : g_page == Page::Pacing  ? "FRAME PACING AND LATENCY"
                      : g_page == Page::Game    ? (free_cam::Paused() ? "SETTINGS  -  PAUSED" : "SETTINGS")
                      : g_page == Page::FreeCam ? "FREE CAMERA"
                      : g_page == Page::Campaign ? "CAMPAIGN MISSIONS"
                      : g_page == Page::Packs ? "PACK SETTINGS AND TOOLS"
                                                : "SUBTITLES AND CAPTIONS";
    DrawTitle(dl, p0, p1, fs, scale, "RED SKIES", sub);
    const float x0 = p0.x + pad, x1 = p1.x - pad;
    const float tab_y = p0.y + fs * 4.6f, tab_h = ntabs > 1 ? fs * 1.8f : 0.f;
    // Finish painting this tab before switching, so a click never shows an empty panel.
    const int clickedTab = DrawTabStrip(dl, x0, x1, tab_y, tab_h, pg.names, g_ptab, input, fs, scale);
    const float foot_h = fs * 3.0f, foot_y = p1.y - pad * 0.6f - foot_h;
    UpdateDumpStrip();
    const bool pack_page = g_page == Page::Packs;
    const float strip_h = pack_page ? fs * 3.4f : DumpStripHeight(fs), note_h = fs * 4.2f;
    const float note_y = foot_y - fs * 0.6f - note_h, strip_y = note_y - strip_h;
    const float list_y0 = tab_y + tab_h + fs * 0.6f, list_y1 = strip_y - fs * 0.4f;

    // ---- the tab's rows, scrolled when they do not fit
    const float row_h = fs * 1.75f;
    const int fit = std::max(1, int((list_y1 - list_y0) / row_h));
    const float wheel = input && ImGui::IsMouseHoveringRect({x0, list_y0}, {x1, list_y1}, false) ? io.MouseWheel : 0;
    g_psel = ScrollRows(g_pscroll, g_psel, n, fit, wheel);
    const int last = std::min(n, g_pscroll + fit);
    std::string fullStatus;
    int clippedStatus = -1;
    for (int i = g_pscroll; i < last && !changed_page; i++) {
        const PageOpt& o = opt(i);
        ImVec2 a(x0 - pad * 0.4f, list_y0 + (i - g_pscroll) * row_h), b(x1 - fs * 0.6f, a.y + row_h);
        bool hover = input && ImGui::IsMouseHoveringRect(a, b, false);
        if (hover && (wheel || io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) g_psel = i;
        bool on = i == g_psel;
        DrawRowBack(dl, a, b, on, hover, i, fs, scale);
        const float cy = (a.y + b.y) / 2;
        ImU32 col = on ? kWhite : kGrey;
        dl->AddText(ImVec2(x0, cy - fs / 2), col, o.label);
        std::string v = o.value();
        Kind kind = o.action ? Kind::Text : o.row >= 0 ? KindOf(o.row)
                    : o.choice ? Kind::Choice : KindOfValue(v);
        if (!o.change && (on || hover)) fullStatus = v;
        FitValue(v, o.label, x1-x0, fs, hover, g_in_game && o.restart);
        if (!o.change && (on || hover) && fullStatus != v) clippedStatus = i;
        float back_x = -FLT_MAX;
        float vx = DrawValue(dl, b.x - fs * 0.6f, cy, v, kind, on, kind == Kind::Text ? kGold : col, fs, scale, i, &back_x, o.level ? o.level() : -1.f);
        if (g_in_game && o.restart) {
            const char* tag = "next start";
            dl->AddText(ImVec2(vx - ImGui::CalcTextSize(tag).x - fs, cy - fs / 2), kGoldDim, tag);
        }
        if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            g_psel = i;
            change(i, kind == Kind::Choice && io.MousePos.x < back_x ? -1 : 1);
        } else if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && !is_action(i)) {
            change(i, -1);
        }
    }
    if (changed_page) return;  // the rows belong to the page just left
    DrawScrollBar(dl, x1 + pad * 0.4f, list_y0, list_y0 + fit * row_h, g_pscroll, last, n, fs);

    // ---- the dump's progress, then the selected row's description
    std::string note, title;
    if (g_psel >= 0) {
        const PageOpt& o = opt(g_psel);
        title = o.label;
        note = o.row >= 0 ? Note(o.row) : o.note ? o.note : "";
        if (clippedStatus == g_psel) note = fullStatus + "\n" + note;
        if (g_in_game && o.restart) note = "Takes effect the next time the game starts. " + note;
    } else {
        title = main_menu ? "Resume game" : "Back";
        note = main_menu ? "Back to the game (Insert, Esc or B too). Every change here is saved as it is made."
               : g_parent == Page::Game ? "Back to the settings."
                                        : "Back to the launcher.";
    }
    if (pack_page) {
        auto head = asset_packs::Status();
        if (asset_packs::Busy()) {
            float y = strip_y + fs*1.8f;
            dl->AddRectFilled({x0, y}, {x1, y+fs*.16f}, kGoldDim);
            Glint(dl, {x0,y}, {x1,y+fs*.16f}, float(std::fmod(ImGui::GetTime(),1.65)/1.65), fs*8, 248);
        }
        dl->AddText(ImVec2(x0, strip_y + fs * 0.15f), kGold, head.c_str());
    } else DrawDumpStrip(dl, x0, x1, strip_y, fs, scale);
    DrawNoteBox(dl, ImVec2(x0, note_y), ImVec2(x1, note_y + note_h), title.c_str(), note.c_str(), fs, scale);

    // ---- the footer: the hints, and the button
    bool hovered = false, clicked = false;
    DrawBigButton(dl, x1, foot_y, foot_h, main_menu ? "RESUME GAME" : "BACK", g_psel < 0, true, input, fs, scale,
                  &hovered, &clicked);
    if (hovered && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) g_psel = -1;
    std::string line2 = ntabs > 1 ? "Tab or LB/RB section   -   " : "";
    line2 += "Esc/B back   -   ";
    line2 += g_in_game ? "Insert closes" : std::string("v") + download::Version();
    DrawHints(dl, x0, foot_y, foot_h, "Up/Down select   -   Left/Right or click change   -   Enter/A choose",
              line2.c_str());

    if (clickedTab >= 0) { go_tab(clickedTab); return; }
    if (clicked || leave || (accept && g_psel < 0)) {
        if (!main_menu) ClosePage();
        else if (Animated()) motion.closing = ImGui::GetTime();
        else g_page = Page::None;
        return;
    }
    if (accept) change(g_psel, 1);
}

// the key bindings page: every keyboard and mouse control, chosen by pressing the key
void DrawBindings(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    auto& acts = g_bind_list ? *g_bind_list : kbm::Actions();
    auto reset = [] { (g_bind_reset ? g_bind_reset : kbm::ResetBindings)(); };
    const int n = int(acts.size()), rows = n + 2, kReset = n, kBack = n + 1;
    const int per_col = (n + 1) / 2;

    bool idle = false;
    if (g_wait_release) {
        if (!AnyKeyDown()) {
            g_wait_release = false;
            NewKey();  // take in the current state
        }
    } else if (g_capture >= 0) {
        if (int vk = NewKey()) {
            if (vk == VK_DELETE) acts[g_capture].keys.clear();
            else acts[g_capture].keys = {vk};
            g_capture = -1;
            g_wait_release = true;
            app::Save();
        }
    } else {
        idle = true;
        auto pressed = [](ImGuiKey a, ImGuiKey b) { return ImGui::IsKeyPressed(a, false) || ImGui::IsKeyPressed(b, false); };
        if (pressed(ImGuiKey_UpArrow, ImGuiKey_GamepadDpadUp)) g_bsel = (g_bsel + rows - 1) % rows;
        if (pressed(ImGuiKey_DownArrow, ImGuiKey_GamepadDpadDown)) g_bsel = (g_bsel + 1) % rows;
        if (pressed(ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight)) {
            if (g_bsel < per_col && g_bsel + per_col < n) g_bsel += per_col;
            else if (g_bsel == kReset) g_bsel = kBack;
        }
        if (pressed(ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft)) {
            if (g_bsel >= per_col && g_bsel < n) g_bsel -= per_col;
            else if (g_bsel == kBack) g_bsel = kReset;
        }
        if (pressed(ImGuiKey_Escape, ImGuiKey_GamepadFaceRight)) {
            g_bindings = false;
            g_wait_release = true;
            return;
        }
        if (pressed(ImGuiKey_Enter, ImGuiKey_GamepadFaceDown)) {
            g_wait_release = true;
            if (g_bsel < n) {
                g_capture = g_bsel;
            } else if (g_bsel == kReset) {
                reset();
                app::Save();
            } else {
                g_bindings = false;
                return;
            }
        }
    }

    // the panel's frame and footer, as every page's; the actions in two columns, Reset under them, BACK the button
    const float fs = ImGui::GetFontSize(), pad = fs * 1.6f;
    ImVec2 p0, p1;
    PanelRect(p0, p1);
    motion.Layout(-2, 0, p0, p1);
    DrawPanel(dl, p0, p1, fs, scale);
    DrawTitle(dl, p0, p1, fs, scale, "RED SKIES", g_bind_title);
    const float x0 = p0.x + pad, x1 = p1.x - pad;
    const float foot_h = fs * 3.0f, foot_y = p1.y - pad * 0.6f - foot_h;
    UpdateDumpStrip();
    const float strip_h = DumpStripHeight(fs), note_h = fs * 3.6f;
    const float note_y = foot_y - fs * 0.6f - note_h, strip_y = note_y - strip_h;
    const float list_y0 = p0.y + fs * 4.6f, list_y1 = strip_y - fs * 0.4f;
    const float row_h = std::min(fs * 1.75f, (list_y1 - list_y0) / (per_col + 1.4f));
    const float col_w = (x1 - x0 - pad) / 2;
    for (int i = 0; i < kBack; i++) {
        int col = i < n ? i / per_col : 0;
        float r = i < n ? float(i % per_col) : per_col + 0.4f;
        float x = x0 + col * (col_w + pad);
        ImVec2 a(x - pad * 0.3f, list_y0 + r * row_h), b(x + col_w, a.y + row_h);
        bool hover = idle && ImGui::IsMouseHoveringRect(a, b, false);  // not clipped to ImGui's default window
        if (hover && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) g_bsel = i;
        DrawRowBack(dl, a, b, i == g_bsel, hover, i, fs, scale);
        float ty = a.y + (row_h - fs) / 2, tx = a.x + pad * 0.3f;
        ImU32 col_c = i == g_bsel ? kWhite : kGrey;
        if (i < n) {
            dl->AddText(ImVec2(tx, ty), col_c, acts[i].label);
            std::string v = g_capture == i ? std::string("press a key...") : kbm::KeysText(acts[i].keys);
            float vw = ImGui::CalcTextSize(v.c_str()).x;
            dl->AddText(ImVec2(b.x - pad * 0.3f - vw, ty), g_capture == i ? kAccent : i == g_bsel ? kWhite : kGold,
                        v.c_str());
        } else {
            dl->AddText(ImVec2(tx, ty), col_c, "Reset to defaults");
        }
        if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            g_bsel = i;
            g_wait_release = true;
            if (i < n) {
                g_capture = i;
            } else {
                reset();
                app::Save();
            }
        }
    }
    const char* note = g_capture >= 0 ? "Press the key or mouse button for this control. Delete leaves it unbound."
                       : g_bsel == kReset ? "Every control back to its default key."
                       : g_bsel == kBack  ? "Back to the settings. Every key is saved as it is chosen."
                                          : "Enter or a click, then press the key or mouse button for this control.";
    DrawDumpStrip(dl, x0, x1, strip_y, fs, scale);
    DrawNoteBox(dl, ImVec2(x0, note_y), ImVec2(x1, note_y + note_h),
                g_bsel < n ? acts[g_bsel].label : g_bsel == kReset ? "Reset to defaults" : "Back", note, fs, scale);
    bool hovered = false, clicked = false;
    DrawBigButton(dl, x1, foot_y, foot_h, "BACK", g_bsel == kBack, true, idle, fs, scale, &hovered, &clicked);
    if (hovered && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) g_bsel = kBack;
    DrawHints(dl, x0, foot_y, foot_h, "Arrows select   -   Enter/A or click, then press the key",
              "Delete unbinds while choosing   -   Esc/B back");
    if (clicked) {
        g_bindings = false;
        g_wait_release = true;
    }
}

// one frame of the panel; returns the player's choice once made. A title, a row of section tabs, the section's
// rows, the selected row's description, and a START GAME button that is always there. Up/Down pick a row (up from
// the first reaches the button), Left/Right change it, Tab or the shoulder buttons change section, Enter / A acts,
// F5 or the controller's Start starts the game from anywhere
Result Draw(int& sel, float scale) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    DrawBackdrop(dl, io.DisplaySize);
    MenuFade fade;
    if (g_bindings) {
        DrawBindings(scale);
        return Result::Pending;
    }
    if (g_page != Page::None) {
        DrawTabbedPage(scale);
        return Result::Pending;
    }
    if (g_wait_release && !AnyKeyDown()) g_wait_release = false;
    const auto& tabs = Tabs();
    const int ntabs = int(tabs.size());
    if (int t = TabOf(sel); t >= 0) g_tab = t;  // a row chosen from elsewhere (the update popup) shows its tab
    // input: keyboard and the controller's d-pad / sticks through ImGui's navigation keys; none for a few frames
    // after the file dialog
    bool input = !g_wait_release && motion.closing < 0 && g_input_cooldown == 0;
    if (g_input_cooldown > 0) g_input_cooldown--;
    auto pressed = [input](ImGuiKey a, ImGuiKey b, ImGuiKey c) {
        return input && (ImGui::IsKeyPressed(a, true) || ImGui::IsKeyPressed(b, true) || ImGui::IsKeyPressed(c, true));
    };
    auto pressed_once = [input](ImGuiKey a, ImGuiKey b, ImGuiKey c) {
        return input && (ImGui::IsKeyPressed(a, false) || ImGui::IsKeyPressed(b, false) || ImGui::IsKeyPressed(c, false));
    };
    auto go_tab = [&](int t) {
        g_tab = (t + ntabs) % ntabs;
        sel = Tabs()[size_t(g_tab)].rows[0];
        g_scroll = 0;
    };
    bool back_tab = pressed_once(ImGuiKey_GamepadL1, ImGuiKey_PageUp, ImGuiKey_PageUp) ||
                    (input && ImGui::IsKeyPressed(ImGuiKey_Tab, false) && io.KeyShift);
    bool next_tab = pressed_once(ImGuiKey_GamepadR1, ImGuiKey_PageDown, ImGuiKey_PageDown) ||
                    (input && ImGui::IsKeyPressed(ImGuiKey_Tab, false) && !io.KeyShift);
    if (back_tab || next_tab) go_tab(g_tab + (back_tab ? -1 : 1));
    const std::vector<int>& rows = tabs[size_t(g_tab)].rows;
    const int n = int(rows.size());
    int idx = -1;  // sel's place in the tab, -1 on the button
    for (int i = 0; i < n; i++)
        if (rows[size_t(i)] == sel) idx = i;
    if (idx < 0) sel = kStart;

    if (pressed(ImGuiKey_UpArrow, ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadLStickUp))
        sel = idx < 0 ? rows[size_t(n - 1)] : idx == 0 ? int(kStart) : rows[size_t(idx - 1)];
    else if (pressed(ImGuiKey_DownArrow, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadLStickDown))
        sel = idx < 0 ? rows[0] : idx == n - 1 ? int(kStart) : rows[size_t(idx + 1)];
    if (HasOption(sel) && pressed(ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft)) Change(sel, -1);
    if (HasOption(sel) && pressed(ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight)) Change(sel, 1);
    bool accept = pressed_once(ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_GamepadFaceDown) ||
                  (input && ImGui::IsKeyPressed(ImGuiKey_Space, false));
    bool start_key = pressed_once(ImGuiKey_F5, ImGuiKey_GamepadStart, ImGuiKey_F5);
    if (input && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        return Result::Quit;

    // ---- layout: the panel fills the window
    const float fs = ImGui::GetFontSize(), t1 = std::max(1.0f, scale);
    const float margin = fs * 1.0f, pad = fs * 1.6f;
    ImVec2 p0(margin, margin), p1(io.DisplaySize.x - margin, io.DisplaySize.y - margin);
    motion.Layout(0, g_tab, p0, p1);
    DrawPanel(dl, p0, p1, fs, scale);
    DrawTitle(dl, p0, p1, fs, scale, "RED SKIES", "CRIMSON SKIES  -  HIGH ROAD TO REVENGE");
    const float x0 = p0.x + pad, x1 = p1.x - pad;

    // ---- tabs
    int clickedTab = -1;
    const float tab_y = p0.y + fs * 4.6f, tab_h = fs * 1.8f;
    {
        static const auto names = [] {
            std::vector<std::string> labels;
            for (const auto& t : Tabs()) labels.emplace_back(t.name);
            return labels;
        }();
        clickedTab = DrawTabStrip(dl, x0, x1, tab_y, tab_h, names, g_tab, input, fs, scale);
    }

    // ---- footer: the hints and the version at the left, START GAME at the right
    const float foot_h = fs * 3.0f, foot_y = p1.y - pad * 0.6f - foot_h;
    UpdateDumpStrip();
    const float strip_h = DumpStripHeight(fs);
    const float note_h = fs * 4.2f;
    const float note_y = foot_y - fs * 0.6f - note_h;
    const float strip_y = note_y - strip_h;
    const float list_y0 = tab_y + tab_h + fs * 0.6f, list_y1 = strip_y - fs * 0.4f;

    // ---- the tab's rows, scrolled when they do not fit
    const float row_h = fs * 1.75f;
    const int fit = std::max(1, int((list_y1 - list_y0) / row_h));
    const float wheel = input && ImGui::IsMouseHoveringRect({x0, list_y0}, {x1, list_y1}, false) ? io.MouseWheel : 0;
    auto focus = std::find(rows.begin(), rows.end(), sel);
    int active = focus == rows.end() ? -1 : int(focus - rows.begin());
    active = ScrollRows(g_scroll, active, n, fit, wheel);
    if (active >= 0) sel = rows[size_t(active)];
    const int last = std::min(n, g_scroll + fit);

    Result result = Result::Pending;
    for (int i = g_scroll; i < last; i++) {
        const int r = rows[size_t(i)];
        ImVec2 a(x0 - pad * 0.4f, list_y0 + (i - g_scroll) * row_h), b(x1 - fs * 0.6f, a.y + row_h);
        bool hover = input && ImGui::IsMouseHoveringRect(a, b, false);
        if (hover && (wheel || io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) sel = r;
        bool on = r == sel;
        DrawRowBack(dl, a, b, on, hover, i, fs, scale);
        const float cy = (a.y + b.y) / 2;
        ImU32 col = on ? kWhite : kGrey;
        dl->AddText(ImVec2(x0, cy - fs / 2), col, Label(r));
        Kind kind = KindOf(r);
        std::string v = kind == Kind::Open ? std::string() : Value(r);
        ImU32 vc = r == kGame && g_game.probe != app::GameProbe::Match ? kAccent
                   : r == kReset && g_reset_armed ? kAccent
                   : kind == Kind::Text && r != kGame && r != kQuit && !v.empty() ? kGold
                   : col;
        if (r == kGame) v += "   (change...)";
        FitValue(v, Label(r), x1-x0, fs, hover, false);
        float back_x = -FLT_MAX;
        if (!(kind == Kind::Text && v.empty())) DrawValue(dl, b.x - fs * 0.6f, cy, v, kind, on, vc, fs, scale, i, &back_x);
        if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            sel = r;
            if (kind == Kind::Choice) Change(r, io.MousePos.x < back_x ? -1 : 1);
            else if (kind == Kind::Toggle && HasOption(r))
                Change(r, 1);
            else accept = true;
        }
        if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && HasOption(r)) Change(r, -1);
    }
    DrawScrollBar(dl, x1 + pad * 0.4f, list_y0, list_y0 + fit * row_h, g_scroll, last, n, fs);

    // ---- the dump's progress, then the selected row's description
    DrawDumpStrip(dl, x0, x1, strip_y, fs, scale);
    DrawNoteBox(dl, ImVec2(x0, note_y), ImVec2(x1, note_y + note_h), sel == kStart ? "Start game" : Label(sel), Note(sel),
                fs, scale);

    // ---- START GAME, and the hints at the left
    {
        const char* label = !GameReady() ? "CHOOSE THE GAME..." : "START GAME";
        bool hovered = false, clicked = false;
        DrawBigButton(dl, x1, foot_y, foot_h, label, sel == kStart, GameReady(), input, fs, scale, &hovered, &clicked);
        if (hovered && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) sel = kStart;
        if (clicked) {
            sel = kStart;
            accept = true;
        }
        std::string line2 = "Tab or LB/RB section   -   F5/Start play   -   Esc/B quit   -   v";
        line2 += download::Version();
        DrawHints(dl, x0, foot_y, foot_h, "Up/Down select   -   Left/Right or click change   -   Enter/A choose",
                  line2.c_str());
    }

    if (clickedTab >= 0) { g_reset_armed = false; go_tab(clickedTab); return Result::Pending; }
    if (start_key) {
        sel = kStart;
        accept = true;
    }
    if (sel != kReset) g_reset_armed = false;  // moving away cancels the reset
    if (accept) {
        if (sel == kStart && !GameReady()) {
            if (BrowseGame() && GameReady()) sel = kStart;
        } else if (sel == kStart) result = Result::Start;
        else if (sel == kGame && BrowseGame() && GameReady()) sel = kStart;  // next Enter starts the game
        else if (sel == kQuit) result = Result::Quit;
        else if (sel == kBindings) OpenBindings();
        else if (sel == kFreeCamPage) OpenPage(Page::FreeCam);
        else if (sel == kModernPage) OpenPage(Page::Modern);
        else if (sel == kPacingPage) OpenPage(Page::Pacing);
        else if (sel == kPacksPage) OpenPage(Page::Packs);
        else if (sel == kSubsPage) OpenPage(Page::Subs);
        else if (sel == kDumpGame) DumpAction();
        else if (sel == kAddToSteam) SteamAction();
        else if (sel == kReset && !g_reset_armed) g_reset_armed = true;
        else if (sel == kReset) ResetSettings();
        else Change(sel, 1);
    }
    // starting the game or leaving stops the dump (what is written stays; the next run carries on)
    if (result != Result::Pending && game_dump::Running()) game_dump::Stop();
    return result;
}

}  // namespace

bool Wanted() {
    const wchar_t* cmd = GetCommandLineW();
    if (std::wcsstr(cmd, L"--relaunched") || std::wcsstr(cmd, L"--no-launcher")) return false;
    if (std::wcsstr(cmd, L"--launcher")) return true;
    return g_show;
}

namespace {

bool g_closed = false;

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui_ImplWin32_WndProcHandler(h, msg, wp, lp)) return 1;
    if (msg == WM_CLOSE) {
        g_closed = true;
        return 0;
    }
    if (msg == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_KEYMENU) return 0;  // Alt alone does not open the window menu
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

bool Run() {
    ImGui_ImplWin32_EnableDpiAwareness();
    float scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
    if (scale <= 0) scale = 1;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"RedSkiesLauncher";
    RegisterClassExW(&wc);
    int w = int(1240 * scale), h = int(880 * scale);
    RECT rc{0, 0, w, h};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);
    int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Red Skies", style,
                                (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, (GetSystemMetrics(SM_CYSCREEN) - wh) / 2, ww, wh,
                                nullptr, nullptr, inst, nullptr);

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    IDXGISwapChain* sc = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    D3D_FEATURE_LEVEL fl;
    if (!hwnd || FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                      D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &dc))) {
        if (hwnd) DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, inst);
        return true;  // no launcher: start the game as before
    }
    ID3D11Texture2D* bb = nullptr;
    sc->GetBuffer(0, IID_PPV_ARGS(&bb));
    dev->CreateRenderTargetView(bb, nullptr, &rtv);
    bb->Release();
    g_hwnd = hwnd;
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);

    ImGuiContext* prev = ImGui::GetCurrentContext();
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImFontConfig fc;
    fc.SizePixels = kMenuFontSize * scale;
    // Match the game overlay and generated HUD lettering.
    wchar_t windir[MAX_PATH] = L"C:\\Windows";
    GetWindowsDirectoryW(windir, MAX_PATH);
    std::filesystem::path fonts = std::filesystem::path(windir) / "Fonts";
    auto load = [&](const char* name, float px) -> ImFont* {
        std::filesystem::path f = fonts / name;
        std::error_code ec;
        if (!std::filesystem::exists(f, ec)) return nullptr;
        return io.Fonts->AddFontFromFileTTF(Utf8(f).c_str(), px);
    };
    if (!load("seguisb.ttf", kMenuFontSize * scale)) io.Fonts->AddFontDefault(&fc);
    g_title_font = load("segoeuib.ttf", kMenuFontSize * scale * 2.0f);
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(dev, dc);

    ProbeGame();
    int sel = GameReady() ? kStart : kGame;
    Result result = Result::Pending;
    g_closed = false;
    bool asked = false;  // no game chosen: a box asks for it once, after the first frame shows the launcher
    for (int frames = 0; result == Result::Pending; frames++) {
        if (!asked && frames == 2 && !GameReady()) {
            asked = true;
            if (MessageBoxW(hwnd,
                            L"No game chosen yet.\n\nChoose your Crimson Skies: High Road to Revenge disc image (.iso), "
                            L"or default.xbe in the folder you extracted the game to (your assets folder).",
                            L"Red Skies - choose your game", MB_OKCANCEL | MB_ICONINFORMATION) == IDOK &&
                BrowseGame() && GameReady())
                sel = kStart;
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_closed) result = Result::Quit;
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        if (!frames) motion.Open();
        if (result == Result::Pending) {
            Result next = Draw(sel, scale);
            if (next == Result::Start && Animated()) {
                if (motion.closing < 0) motion.closing = ImGui::GetTime();
            } else result = next;
            if (motion.closing >= 0 && motion.Finished()) result = Result::Start;
        }
        ImGui::Render();
        const float clear[4] = {8 / 255.0f, 5 / 255.0f, 5 / 255.0f, 1};
        dc->OMSetRenderTargets(1, &rtv, nullptr);
        dc->ClearRenderTargetView(rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        sc->Present(1, 0);
    }

    asset_packs::Stop();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev);
    g_title_font = nullptr;  // the launcher's context, gone
    rtv->Release();
    sc->Release();
    dc->Release();
    dev->Release();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, inst);
    app::Save();
    return result == Result::Start;
}

// The in-game settings (Insert): the launcher's pages drawn over the game with the game's own ImGui, on the render
// thread inside GameInfo::ui. Each change is saved and the renderer reads its settings every frame, so most apply at
// once; the few read only at startup are marked "next start". While it is up the game gets no input (the pads are
// let go, the cursor is shown and free); after it closes, the key or button that closed it must be let go first.
namespace {
std::atomic<bool> g_overlay{false};         // up
std::atomic<bool> g_overlay_toggle{false};  // Insert pressed: open, restore or close on the next frame
std::atomic<bool> g_overlay_hold{false};    // closed, the closing key or button still down
ImFont* g_game_font = nullptr;
ImFont* g_game_title = nullptr;
float g_game_scale = 1;
}  // namespace

void OverlayFonts(void* hwnd) {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(hwnd), MONITOR_DEFAULTTOPRIMARY);
    float dpi = ImGui_ImplWin32_GetDpiScaleForMonitor(mon);
    MONITORINFO mi{sizeof(mi)};
    float tall = GetMonitorInfoW(mon, &mi) ? float(mi.rcMonitor.bottom - mi.rcMonitor.top) / 1080.0f : 1.0f;
    // readable from the sofa: the Windows scale, or the screen's height over 1080, whichever is larger
    g_game_scale = std::clamp(std::max(dpi > 0 ? dpi : 1.0f, tall), 1.0f, 3.0f);
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->AddFontDefault();  // the first font stays ImGui's default
    wchar_t windir[MAX_PATH] = L"C:\\Windows";
    GetWindowsDirectoryW(windir, MAX_PATH);
    std::filesystem::path fonts = std::filesystem::path(windir) / "Fonts";
    auto load = [&](const char* name, float px) -> ImFont* {
        std::filesystem::path f = fonts / name;
        std::error_code ec;
        if (!std::filesystem::exists(f, ec)) return nullptr;
        return io.Fonts->AddFontFromFileTTF(Utf8(f).c_str(), px);
    };
    g_game_font = load("seguisb.ttf", kMenuFontSize * g_game_scale);
    g_game_title = load("segoeuib.ttf", kMenuFontSize * g_game_scale * 2.0f);
    if (!g_game_font) {
        ImFontConfig fc;
        fc.SizePixels = kMenuFontSize * g_game_scale;
        g_game_font = io.Fonts->AddFontDefault(&fc);
    }
}

void* OverlayFont() { return g_game_font; }
void* OverlayTitleFont() { return g_game_title; }
float OverlayScale() { return g_game_scale; }

bool OverlayMessage(uint32_t msg, uintptr_t wp, intptr_t lp) {
    if (msg == WM_KEYDOWN && wp == VK_INSERT && !(lp & (1 << 30))) {  // first press, not the auto-repeat
        g_overlay_toggle = true;
        return true;
    }
    return false;
}

bool OverlayOpen() { return g_overlay; }

void OverlayPad(input::Pad& p) {
    if (g_overlay) {
        bool connected = p.connected;
        p = {};
        p.connected = connected;  // still plugged in: the game does not ask to reconnect it
        return;
    }
    if (!g_overlay_hold) return;
    bool held = p.buttons != 0 || AnyKeyDown();
    for (uint8_t a : p.analog) held = held || a > 30;
    if (!held) {
        g_overlay_hold = false;
        return;
    }
    bool connected = p.connected;
    p = {};
    p.connected = connected;
}

// a button in a top corner of the menu panel, on every page and tab: true when clicked. icon 0 a bar (the panel
// folding down), 1 two arrows (one look and the other)
bool DrawCornerButton(float scale, const char* label, bool left, int icon) {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float fs = ImGui::GetFontSize(), t = std::max(1.0f, scale);
    ImVec2 ts = ImGui::CalcTextSize(label);
    const float h = fs * 1.9f, w = ts.x + fs * 2.8f, m = fs * 0.9f;
    ImVec2 a, b;
    if (left) a = ImVec2(g_panel0.x + m, g_panel0.y + m), b = ImVec2(a.x + w, a.y + h);
    else b = ImVec2(g_panel1.x - m, g_panel0.y + m + h), a = ImVec2(b.x - w, b.y - h);
    bool hover = motion.closing < 0 && !g_wait_release && !free_cam::LookHeld() && ImGui::IsMouseHoveringRect(a, b, false);
    ImU32 top = hover ? IM_COL32(170, 40, 28, 245) : IM_COL32(110, 24, 18, 230);
    ImU32 bot = hover ? IM_COL32(96, 18, 12, 245) : IM_COL32(50, 12, 8, 230);
    dl->AddRectFilled(ImVec2(a.x + fs * 0.12f, a.y + fs * 0.15f), ImVec2(b.x + fs * 0.12f, b.y + fs * 0.15f), kShadow, fs * 0.2f);
    dl->AddRectFilledMultiColor(a, b, top, top, bot, bot);
    dl->AddRect(a, b, hover ? kGold : kGoldDim, 0, 0, t * 1.5f);
    const ImU32 ic = hover ? kWhite : kGold;
    float bx = a.x + fs * 0.95f, my = (a.y + b.y) / 2;
    if (icon == 0) {
        float by = my + fs * 0.25f;
        dl->AddLine(ImVec2(bx - fs * 0.4f, by), ImVec2(bx + fs * 0.4f, by), ic, t * 2.5f);
    } else {
        const float r = fs * 0.4f, dy = fs * 0.22f, hd = fs * 0.18f;
        dl->AddLine(ImVec2(bx - r, my - dy), ImVec2(bx + r, my - dy), ic, t * 1.8f);
        dl->AddLine(ImVec2(bx + r, my - dy), ImVec2(bx + r - hd, my - dy - hd), ic, t * 1.8f);
        dl->AddLine(ImVec2(bx - r, my + dy), ImVec2(bx + r, my + dy), ic, t * 1.8f);
        dl->AddLine(ImVec2(bx - r, my + dy), ImVec2(bx - r + hd, my + dy + hd), ic, t * 1.8f);
    }
    ImVec2 tp(a.x + fs * 1.8f, (a.y + b.y - ts.y) / 2);
    dl->AddText(ImVec2(tp.x + 1, tp.y + 1), kShadow, label);
    dl->AddText(tp, hover ? kWhite : kGold, label);
    if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

bool DrawMinimizeButton(float scale) { return DrawCornerButton(scale, "MINIMIZE", false, 0); }

// the vanilla visuals switch, in the panel's top left corner opposite Minimize; its label says what a click gives
void DrawVanillaButton(float scale) {
    if (DrawCornerButton(scale, app::VanillaVisuals() ? "RED SKIES VISUALS" : "VANILLA VISUALS", true, 1))
        app::RequestVanillaToggle();
}

bool DrawMinimized(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    // An enamel badge with stepped wings. The whole silhouette restores the current page.
    const char* label = "RED SKIES";
    ImFont* font = g_title_font ? g_title_font : ImGui::GetFont();
    float unit = std::min({scale, io.DisplaySize.x / 560.f, io.DisplaySize.y / 360.f});
    float size = 21 * unit;
    ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, label);
    float half = ts.x / 2 + 14 * unit;
    ImVec2 center(half + 54 * unit, io.DisplaySize.y - 36 * unit);
    auto at = [&](float x, float y) { return ImVec2(center.x + x, center.y + y * unit); };
    float edge = half + 36 * unit;
    bool hover = !free_cam::LookHeld() && ImGui::IsMouseHoveringRect(at(-edge, -19), at(edge, 19), false);
    ImU32 brass = hover ? kWhite : kGold;
    for (int side : {-1, 1}) {
        for (int row = 0; row < 3; ++row) {
            float y = -12.f + row * 8, inner = side * (half - 6 * unit);
            float tip = side * (edge - row * 9 * unit);
            dl->AddQuadFilled(at(inner, y), at(tip, y - 3), at(tip - side * 6 * unit, y + 3),
                              at(inner, y + 6), row ? kGoldDim : brass);
        }
    }
    ImVec2 badge[] = {at(-half, 0), at(-half + 8 * unit, -16), at(0, -19), at(half - 8 * unit, -16),
                      at(half, 0), at(half - 8 * unit, 16), at(0, 19), at(-half + 8 * unit, 16)};
    dl->AddConvexPolyFilled(badge, 8, IM_COL32(110, 15, 16, 242));
    dl->AddPolyline(badge, 8, kShadow, ImDrawFlags_Closed, 4 * unit);
    dl->AddPolyline(badge, 8, brass, ImDrawFlags_Closed, 2 * unit);
    ImVec2 pos(center.x - ts.x / 2, center.y - ts.y / 2);
    dl->AddText(font, size, ImVec2(pos.x + unit, pos.y + unit), kShadow, label);
    dl->AddText(font, size, pos, brass, label);
    Glint(dl, at(-half+8*unit, -15), at(half-8*unit, 15), float(std::fmod(ImGui::GetTime(),8.)/1.2),size,48);
    if (g_wait_release) {
        if (!AnyKeyDown()) g_wait_release = false;
        return false;
    }
    return (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) || ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
           ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false);
}

// the particle viewer's screen (gpu/fx_viewer.h): its settings and readout in a panel at the bottom left, the effects'
// list at the right, the hints along the bottom, over the renderer's own black screen where the effect plays alone,
// seen by an orbiting camera (right stick, LT RT; arrows, PageUp PageDown; a mouse drag and the wheel)
// the device the viewers were last used with: only its hints are shown (a controller's, or the keyboard and mouse's)
bool g_viewer_pad = false;
void ViewerDevice() {
    ImGuiIO& io = ImGui::GetIO();
    for (int k = ImGuiKey_GamepadStart; k <= ImGuiKey_GamepadRStickDown; k++)
        if (io.KeysData[k - ImGuiKey_KeysData_OFFSET].AnalogValue > 0.35f || ImGui::IsKeyDown(ImGuiKey(k))) {
            g_viewer_pad = true;
            return;
        }
    if (io.MouseDelta.x != 0 || io.MouseDelta.y != 0 || io.MouseWheel != 0) {
        g_viewer_pad = false;
        return;
    }
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_GamepadStart; k++)
        if (ImGui::IsKeyDown(ImGuiKey(k))) {
            g_viewer_pad = false;
            return;
        }
}

// a viewer's one line of hints along the bottom, small
void ViewerHints(ImDrawList* dl, float fs, const char* pad, const char* keys) {
    ImGuiIO& io = ImGui::GetIO();
    const char* h = g_viewer_pad ? pad : keys;
    const float sz = fs * 0.8f;
    // (centred under the panel)
    const float hw = ImGui::GetFont()->CalcTextSizeA(sz, FLT_MAX, 0, h).x;
    const ImVec2 at(std::max(fs * 1.0f, (io.DisplaySize.x - hw) * 0.5f), io.DisplaySize.y - fs * 1.5f);
    dl->AddText(ImGui::GetFont(), sz, ImVec2(at.x + 1, at.y + 1), kShadow, h);
    dl->AddText(ImGui::GetFont(), sz, at, kGoldDim, h);
}

void DrawViewer(float scale) {
    namespace fv = gpu::fx_viewer;
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float fs = ImGui::GetFontSize();
    bool input = !g_wait_release;
    if (g_wait_release && !AnyKeyDown()) g_wait_release = false;
    auto once = [&](std::initializer_list<ImGuiKey> keys) {
        if (!input) return false;
        for (ImGuiKey k : keys)
            if (ImGui::IsKeyPressed(k, false)) return true;
        return false;
    };
    auto rep = [&](std::initializer_list<ImGuiKey> keys) {
        if (!input) return false;
        for (ImGuiKey k : keys)
            if (ImGui::IsKeyPressed(k, true)) return true;
        return false;
    };
    // the settings: each row's value and a step either way
    auto step_effect = [](int dir) { fv::g_effect = (fv::g_effect.load() + dir + fv::Total()) % fv::Total(); };
    // an entry's group and name: the modern composites, then the game's textures by family
    auto entry_group = [](int i) -> std::string {
        if (const gpu::particles::ParticleKind* k = fv::KindAt(i))
            return std::string("Game: ") + gpu::particles::FamilyName(k->family);
        return fv::kEffects[i].group;
    };
    auto entry_name = [](int i) -> const char* {
        if (const gpu::particles::ParticleKind* k = fv::KindAt(i)) return k->name;
        return fv::kEffects[i].name;
    };
    struct Row {
        const char* label;
        std::string value;
        void (*change)(int);
    };
    char buf[96];
    std::vector<Row> rows;
    const int cur_entry = std::clamp(fv::g_effect.load(), 0, fv::Total() - 1);
    const gpu::particles::ParticleKind* cur_kind = fv::KindAt(cur_entry);
    const fv::Effect& fx = fv::kEffects[cur_kind ? 0 : cur_entry];
    std::snprintf(buf, sizeof buf, "%d / %d  %s", cur_entry + 1, fv::Total(), entry_name(cur_entry));
    rows.push_back({"Effect", buf, [](int dir) { fv::g_effect = (fv::g_effect.load() + dir + fv::Total()) % fv::Total(); }});
    if (fv::g_has_custom.load()) {
        static const char* const kCompare[3] = {"Vanilla | Red Skies", "Red Skies only", "Vanilla only"};
        rows.push_back({"Compare", kCompare[std::clamp(fv::g_compare.load(), 0, 2)],
                        [](int dir) { fv::g_compare = (fv::g_compare.load() + dir + 3) % 3; }});
    }
    std::snprintf(buf, sizeof buf, "%.0f%%", fv::g_scale.load() * 100.0f);
    rows.push_back({"Size", buf, [](int dir) {
        int i = 0;
        for (int k = 1; k < int(std::size(fv::kScales)); k++)
            if (std::fabs(fv::kScales[k] - fv::g_scale.load()) < std::fabs(fv::kScales[i] - fv::g_scale.load())) i = k;
        fv::g_scale = fv::kScales[std::clamp(i + dir, 0, int(std::size(fv::kScales)) - 1)];
        fv::g_replay++;
    }});
    std::snprintf(buf, sizeof buf, fv::g_speed.load() >= 1.0f ? "Real time" : "%.2gx (slow motion)", fv::g_speed.load());
    rows.push_back({"Speed", buf, [](int dir) {
        int i = 0;
        for (int k = 1; k < int(std::size(fv::kSpeeds)); k++)
            if (std::fabs(fv::kSpeeds[k] - fv::g_speed.load()) < std::fabs(fv::kSpeeds[i] - fv::g_speed.load())) i = k;
        fv::g_speed = fv::kSpeeds[std::clamp(i - dir, 0, int(std::size(fv::kSpeeds)) - 1)];  // right: faster
    }});
    std::snprintf(buf, sizeof buf, !cur_kind && fx.kind != fv::Kind::Burst ? "every %.0f s (bursts only)" : "every %.0f s",
                  fv::g_loop.load());
    rows.push_back({"Replay", buf, [](int dir) {
        static const float v[] = {2, 3, 4, 6, 8, 12, 20};
        int i = 0;
        for (int k = 1; k < 7; k++)
            if (std::fabs(v[k] - fv::g_loop.load()) < std::fabs(v[i] - fv::g_loop.load())) i = k;
        fv::g_loop = v[std::clamp(i + dir, 0, 6)];
    }});
    std::snprintf(buf, sizeof buf, "%.0f%%", 100.0f / std::max(fv::g_zoom.load(), 0.01f));
    rows.push_back({"Zoom", buf, [](int dir) {
        fv::g_zoom = std::clamp(fv::g_zoom.load() * (dir > 0 ? 1.0f / 1.25f : 1.25f), 0.15f, 6.0f);  // right: closer
    }});
    {
        static const char* const kSystems[2] = {"Red Skies", "Enhanced"};
        const int sv = std::clamp(app::g_particles_view.load(), 1, 2);
        rows.push_back({"Red Skies system", kSystems[sv - 1], [](int) {
            app::g_particles_view = std::clamp(app::g_particles_view.load(), 1, 2) == 1 ? 2 : 1;
            fv::g_replay++;
        }});
    }
    {
        // the wind: the level's, or one set here to see how it carries the particles (fx_viewer::g_wind_*)
        const fv::Stats ws = fv::ReadStats();
        // (and what the Red Skies particles feel of it: 1.5 times it aloft, 0.6 of that at the ground; gpu_particles.h
        // WindAt, measured up from the viewer's stage)
        std::snprintf(buf, sizeof buf, "%s, %.1f m/s now (particles %.1f low, %.1f aloft)",
                      fv::g_wind_custom.load() ? "Custom" : "Level's", double(ws.wind_speed), double(ws.wind_speed * 0.9f),
                      double(ws.wind_speed * 1.5f));
        rows.push_back({"Wind", buf, [](int) {
            fv::g_wind_custom = !fv::g_wind_custom.load();
            fv::g_replay++;
        }});
        if (fv::g_wind_custom.load()) {
            // which way it blows as the camera looks now: right or left, away or toward
            const float rgt = ws.wind_right, away = ws.wind_away;
            const float ang = std::atan2(rgt, away) * 57.29578f;  // 0 away, 90 right
            static const char* const kWay[8] = {"away", "away, right", "right", "toward you, right",
                                                "toward you", "toward you, left", "left", "away, left"};
            const int oct = int(std::floor((ang < 0 ? ang + 360.0f : ang) / 45.0f + 0.5f)) % 8;
            std::snprintf(buf, sizeof buf, "%d\xC2\xB0 (%s)", fv::g_wind_dir.load(), kWay[oct]);
            rows.push_back({"Wind direction", buf, [](int dir) {
                fv::g_wind_dir = ((fv::g_wind_dir.load() + (dir < 0 ? -15 : 15)) % 360 + 360) % 360;
            }});
            std::snprintf(buf, sizeof buf, "%.0f m/s", double(fv::g_wind_speed.load()));
            rows.push_back({"Wind speed", buf, [](int dir) {
                fv::g_wind_speed = std::clamp(fv::g_wind_speed.load() + (dir < 0 ? -1.0f : 1.0f), 0.0f, 35.0f);
            }});
            std::snprintf(buf, sizeof buf, "%d%%", fv::g_wind_gusts.load());
            rows.push_back({"Gusts", buf, [](int dir) {
                fv::g_wind_gusts = std::clamp(fv::g_wind_gusts.load() + (dir < 0 ? -25 : 25), 0, 200);
            }});
            std::snprintf(buf, sizeof buf, "%d%%", fv::g_wind_variation.load());
            rows.push_back({"Wind variation", buf, [](int dir) {
                fv::g_wind_variation = std::clamp(fv::g_wind_variation.load() + (dir < 0 ? -25 : 25), 0, 200);
            }});
        }
    }
    rows.push_back({"Turntable", fv::g_turntable.load() ? "On" : "Off", [](int) { fv::g_turntable = !fv::g_turntable.load(); }});
    rows.push_back({"Time", fv::g_paused.load() ? "Paused" : "Running", [](int) { fv::g_paused = !fv::g_paused.load(); }});
    const int nrows = int(rows.size());
    g_viewer_row = std::clamp(g_viewer_row, 0, nrows - 1);

    // ---- input: the controller, the keyboard
    if (once({ImGuiKey_GamepadFaceRight, ImGuiKey_Escape, ImGuiKey_Backspace})) {
        CloseViewer();
        return;
    }
    if (once({ImGuiKey_GamepadFaceUp, ImGuiKey_H})) g_viewer_hidden = !g_viewer_hidden;
    if (rep({ImGuiKey_GamepadDpadUp, ImGuiKey_I})) g_viewer_row = (g_viewer_row + nrows - 1) % nrows;
    if (rep({ImGuiKey_GamepadDpadDown, ImGuiKey_K})) g_viewer_row = (g_viewer_row + 1) % nrows;
    if (rep({ImGuiKey_GamepadDpadLeft, ImGuiKey_J})) rows[size_t(g_viewer_row)].change(-1);
    if (rep({ImGuiKey_GamepadDpadRight, ImGuiKey_L})) rows[size_t(g_viewer_row)].change(1);
    if (rep({ImGuiKey_LeftBracket})) step_effect(-1);
    if (rep({ImGuiKey_RightBracket})) step_effect(1);
    if (once({ImGuiKey_GamepadStart, ImGuiKey_Enter, ImGuiKey_KeypadEnter})) fv::g_replay++;
    if (once({ImGuiKey_GamepadL3, ImGuiKey_P})) fv::g_paused = !fv::g_paused.load();
    if (once({ImGuiKey_GamepadR3, ImGuiKey_F})) fv::ResetView();
    if (once({ImGuiKey_T})) fv::g_turntable = !fv::g_turntable.load();
    // the camera: the right stick or the arrow keys orbit, a drag of the mouse (away from the panels) too; the
    // triggers, the wheel or PageUp PageDown zoom
    if (input) {
        auto analog = [&](ImGuiKey k) { return io.KeysData[k - ImGuiKey_KeysData_OFFSET].AnalogValue; };
        const float dt = std::min(io.DeltaTime, 0.1f);
        float turn = analog(ImGuiKey_GamepadRStickRight) - analog(ImGuiKey_GamepadRStickLeft);
        float tilt = analog(ImGuiKey_GamepadRStickUp) - analog(ImGuiKey_GamepadRStickDown);
        float zoom = analog(ImGuiKey_GamepadR2) - analog(ImGuiKey_GamepadL2);
        if (ImGui::IsKeyDown(ImGuiKey_RightArrow)) turn += 1;
        if (ImGui::IsKeyDown(ImGuiKey_LeftArrow)) turn -= 1;
        if (ImGui::IsKeyDown(ImGuiKey_UpArrow)) tilt += 1;
        if (ImGui::IsKeyDown(ImGuiKey_DownArrow)) tilt -= 1;
        if (ImGui::IsKeyDown(ImGuiKey_PageUp)) zoom += 1;
        if (ImGui::IsKeyDown(ImGuiKey_PageDown)) zoom -= 1;
        float yaw = fv::g_yaw.load() - turn * 2.0f * dt, pitch = fv::g_pitch.load() + tilt * 1.5f * dt;
        float z = fv::g_zoom.load() * std::exp(-zoom * 1.5f * dt);
        if (!ImGui::IsAnyItemHovered() && !g_viewer_over_panel) {
            if (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f) || ImGui::IsMouseDragging(ImGuiMouseButton_Right, 2.0f)) {
                yaw -= io.MouseDelta.x * 0.008f;
                pitch += io.MouseDelta.y * 0.006f;
            }
            if (io.MouseWheel != 0) z *= std::pow(0.85f, io.MouseWheel);
        }
        fv::g_yaw = std::remainder(yaw, 6.2831853f);
        fv::g_pitch = std::clamp(pitch, -1.4f, 1.4f);
        fv::g_zoom = std::clamp(z, 0.15f, 6.0f);
    }
    g_viewer_over_panel = false;
    if (once({ImGuiKey_GamepadBack})) gpu::g_screenshot = true;  // (F12 and Print Screen: the window's own)
    if (g_viewer_hidden) {
        // a small reminder that the panel is only hidden
        const char* note = "PARTICLE VIEWER  -  Y / H: show the panel";
        ImVec2 ts = ImGui::CalcTextSize(note);
        ImVec2 at((io.DisplaySize.x - ts.x) * 0.5f, io.DisplaySize.y - ts.y - fs * 1.0f);
        dl->AddText(ImVec2(at.x + 1, at.y + 1), kShadow, note);
        dl->AddText(at, kGoldDim, note);
        return;
    }

    ViewerDevice();
    const double now = ImGui::GetTime();
    const float tsz = fs * 0.85f;  // the panels' text
    ImFont* font = ImGui::GetFont();
    const fv::Stats st = fv::ReadStats();
    auto jump_group = [&](int dir) {
        std::string g = entry_group(cur_entry);
        int i = cur_entry;
        do i = (i + dir + fv::Total()) % fv::Total();
        while (entry_group(i) == g && i != cur_entry);
        if (dir < 0) {  // to the first of that group
            std::string h = entry_group(i);
            while (i > 0 && entry_group(i - 1) == h) i--;
        }
        fv::g_effect = i;
    };
    if (once({ImGuiKey_GamepadL1})) jump_group(-1);
    if (once({ImGuiKey_GamepadR1})) jump_group(1);
    const bool look = ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f) && !g_viewer_over_panel;
    float y = 0;
    // the split screen's two sides named at the top, and a line between them
    if (fv::g_split.load()) {
        const float mx = io.DisplaySize.x * 0.5f;
        dl->AddLine(ImVec2(mx, 0), ImVec2(mx, io.DisplaySize.y), kGoldDim, std::max(1.0f, scale));
        const char* lv = "Vanilla";
        const char* lo = "Red Skies";
        dl->AddText(ImVec2(mx * 0.5f - ImGui::CalcTextSize(lv).x * 0.5f, fs * 0.8f), kGold, lv);
        dl->AddText(ImVec2(mx * 1.5f - ImGui::CalcTextSize(lo).x * 0.5f, fs * 0.8f), kGold, lo);
        if (!fv::g_tex_found.load()) {
            const int disc = fv::g_disc.load();
            const char* miss = disc == 1 ? "reading the game's textures..."
                             : disc == 3 ? "the game's files could not be read"
                                         : "not in the game's files";
            const ImVec2 ms = font->CalcTextSizeA(tsz, FLT_MAX, 0, miss);
            dl->AddText(font, tsz, ImVec2(mx * 0.5f - ms.x * 0.5f, fs * 2.0f), kGrey, miss);
        }
    }

    // ---- the panel at the bottom left, small: the effect, its settings, one line of what the renderer measured
    char about[256];
    if (cur_kind)
        std::snprintf(about, sizeof about, "The game's own %s texture, played as sprites.%s",
                      gpu::particles::FamilyName(cur_kind->family),
                      fv::g_has_custom.load() ? "" : " No Red Skies version.");
    else
        std::snprintf(about, sizeof about, "%s", fx.about);
    const bool gpu_sys = app::ParticlesModern();
    char readout[192];
    if (!gpu_sys)
        std::snprintf(readout, sizeof readout, "Particle system is not Red Skies (Graphics > Advanced graphics).");
    else {
        const bool over = st.budget_ms > 0 && st.gpu_ms > st.budget_ms;
        std::snprintf(readout, sizeof readout, "%s %u, %.1f s  \xC2\xB7  %u particles  \xC2\xB7  GPU %.2f ms%s",
                      cur_kind || fx.kind == fv::Kind::Burst ? "Play" : "Playing", st.plays, double(st.clock), st.alive,
                      double(st.gpu_ms), over ? " (over budget)" : "");
    }
    const float pw = std::min(io.DisplaySize.x * 0.3f, fs * 21.0f);
    const float rh = fs * 1.1f;
    const float about_h = font->CalcTextSizeA(tsz * 0.95f, FLT_MAX, pw - fs * 1.6f, about).y;
    const float ph = fs * 0.6f + fs * 1.2f + about_h + fs * 0.45f + nrows * rh + fs * 0.4f + fs * 1.0f + fs * 0.5f;
    // (centred at the bottom, the hints under it)
    ImVec2 p0((io.DisplaySize.x - pw) * 0.5f, io.DisplaySize.y - ph - fs * 2.0f), p1(p0.x + pw, p0.y + ph);
    DrawPanel(dl, p0, p1, fs * 0.8f, scale);
    if (ImGui::IsMouseHoveringRect(p0, p1, false)) g_viewer_over_panel = true;
    const float x = p0.x + fs * 0.8f;
    y = p0.y + fs * 0.6f;
    ImFont* title = g_title_font ? g_title_font : font;
    dl->AddText(title, fs * 0.95f, ImVec2(x, y), kGold, "PARTICLES");
    const float tw = title->CalcTextSizeA(fs * 0.95f, FLT_MAX, 0, "PARTICLES").x;
    std::snprintf(buf, sizeof buf, "%s / %s", entry_group(cur_entry).c_str(), entry_name(cur_entry));
    dl->PushClipRect(p0, p1, true);
    dl->AddText(font, tsz, ImVec2(x + tw + fs * 0.7f, y + fs * 0.08f), kWhite, buf);
    dl->PopClipRect();
    y += fs * 1.2f;
    dl->AddText(font, tsz * 0.95f, ImVec2(x, y), kHint, about, nullptr, pw - fs * 1.6f);
    y += about_h + fs * 0.45f;
    for (int i = 0; i < nrows; i++) {
        ImVec2 a(p0.x + fs * 0.4f, y), b(p1.x - fs * 0.4f, y + rh);
        const bool sel = i == g_viewer_row;
        const bool hover = !look && ImGui::IsMouseHoveringRect(a, b, false);
        DrawRowBack(dl, a, b, sel, hover, i, fs * 0.8f, scale);
        const float cy = y + (rh - tsz) * 0.5f;
        dl->AddText(font, tsz, ImVec2(x, cy), sel ? kWhite : kGrey, rows[size_t(i)].label);
        const std::string& v = rows[size_t(i)].value;
        const float vw = font->CalcTextSizeA(tsz, FLT_MAX, 0, v.c_str()).x;
        const float right = b.x - fs * 1.1f;
        dl->AddText(font, tsz, ImVec2(right - vw, cy), sel ? kWhite : kGrey, v.c_str());
        // the arrows either side of the value: a click steps it
        ImVec2 la(right - vw - fs * 0.7f, y + rh * 0.5f), ra(right + fs * 0.5f, y + rh * 0.5f);
        DrawArrow(dl, la, fs * 0.25f, -1, sel ? kGold : kGoldDim);
        DrawArrow(dl, ra, fs * 0.25f, 1, sel ? kGold : kGoldDim);
        if (hover) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                g_viewer_row = i;
                rows[size_t(i)].change(io.MousePos.x < (a.x + b.x) * 0.5f + pw * 0.15f ? -1 : 1);
            }
        }
        y += rh;
    }
    y += fs * 0.4f;
    dl->PushClipRect(p0, p1, true);
    dl->AddText(font, tsz * 0.95f, ImVec2(x, y), !gpu_sys ? kAccent : kGrey, readout);
    dl->PopClipRect();

    ViewerHints(dl, fs,
                "D-pad: choose  \xC2\xB7  LB RB: group  \xC2\xB7  R stick: orbit  \xC2\xB7  LT RT: zoom  \xC2\xB7  Start: replay  "
                "\xC2\xB7  L3: pause  \xC2\xB7  R3: reset  \xC2\xB7  View: screenshot  \xC2\xB7  Y: hide  \xC2\xB7  B: back",
                "I K J L: choose  \xC2\xB7  [ ]: effect  \xC2\xB7  Drag, arrows: orbit  \xC2\xB7  Wheel: zoom  \xC2\xB7  Enter: replay  "
                "\xC2\xB7  P: pause  \xC2\xB7  F: reset  \xC2\xB7  T: turntable  \xC2\xB7  F12: screenshot  \xC2\xB7  H: hide  \xC2\xB7  Esc: back");
}


// the model viewer's screen: the meshes' list at the right (filtered), its settings and readout at the bottom left,
// Vanilla and Red Skies named over the split; the controller (D-pad, LB RB, right stick, LT RT, R3, View, Y, B), the
// keyboard (I K J L, [ ], arrows, PageUp PageDown, F, T, H, Esc) and the mouse (drag, wheel, its rows and list)
void DrawModels(float scale) {
    namespace mv = gpu::model_viewer;
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float fs = ImGui::GetFontSize();
    bool input = !g_wait_release;
    if (g_wait_release && !AnyKeyDown()) g_wait_release = false;
    auto once = [&](std::initializer_list<ImGuiKey> keys) {
        if (!input) return false;
        for (ImGuiKey k : keys)
            if (ImGui::IsKeyPressed(k, false)) return true;
        return false;
    };
    auto rep = [&](std::initializer_list<ImGuiKey> keys) {
        if (!input) return false;
        for (ImGuiKey k : keys)
            if (ImGui::IsKeyPressed(k, true)) return true;
        return false;
    };
    static std::vector<mv::Item> items;
    static uint32_t seen_version = ~0u;
    if (mv::g_version.load() != seen_version) seen_version = mv::g_version.load(), items = mv::Items();
    // the list as filtered: every mesh, those with a Red Skies version, those drawn this session
    std::vector<int> shown;
    const int filter = mv::g_filter.load();
    for (int i = 0; i < int(items.size()); i++)
        if (filter == 0 || (filter == 1 && items[size_t(i)].custom) || (filter == 2 && items[size_t(i)].seen)) shown.push_back(i);
    int pos = 0;
    for (int k = 0; k < int(shown.size()); k++)
        if (shown[size_t(k)] == mv::g_entry.load()) pos = k;
    auto go = [&](int to) {
        if (shown.empty()) return;
        pos = std::clamp(to, 0, int(shown.size()) - 1);
        mv::g_entry = shown[size_t(pos)];
    };
    if (!shown.empty() && std::find(shown.begin(), shown.end(), mv::g_entry.load()) == shown.end()) go(0);
    char buf[160];
    struct Row {
        const char* label;
        std::string value;
        std::function<void(int)> change;
    };
    std::vector<Row> rows;
    std::snprintf(buf, sizeof buf, "%d / %d  %s", shown.empty() ? 0 : pos + 1, int(shown.size()),
                  shown.empty() ? "none yet" : items[size_t(shown[size_t(pos)])].name.c_str());
    rows.push_back({"Mesh", buf, [&](int dir) { go(pos + dir); }});
    static const char* const kFilters[3] = {"Every mesh", "With a Red Skies version", "Drawn this session"};
    rows.push_back({"Show", kFilters[std::clamp(filter, 0, 2)], [](int dir) { mv::g_filter = (mv::g_filter.load() + dir + 3) % 3; }});
    const bool custom = !shown.empty() && items[size_t(shown[size_t(pos)])].custom;
    if (custom) {
        static const char* const kCompare[3] = {"Vanilla | Red Skies", "Red Skies only", "Vanilla only"};
        rows.push_back({"Compare", kCompare[std::clamp(mv::g_compare.load(), 0, 2)],
                        [](int dir) { mv::g_compare = (mv::g_compare.load() + dir + 3) % 3; }});
    }
    rows.push_back({"Texture", mv::g_textured.load() ? "On" : "Off (shape only)", [](int) { mv::g_textured = !mv::g_textured.load(); }});
    rows.push_back({"Material (PBR)",
                    !mv::g_pbr.load() ? "Off"
                    : mv::g_pbr_kind.load() == 1 ? "On (material map)"
                    : mv::g_pbr_kind.load() == 2 ? "On (automatic, from the texture)"
                                                 : "On (none: local materials off)",
                    [](int) { mv::g_pbr = !mv::g_pbr.load(); }});
    static const char* const kWire[3] = {"Off", "Over the shaded mesh", "Wire only"};
    rows.push_back({"Wireframe", kWire[std::clamp(mv::g_wire.load(), 0, 2)],
                    [](int dir) { mv::g_wire = (mv::g_wire.load() + dir + 3) % 3; }});
    std::snprintf(buf, sizeof buf, "%.0f%%", 100.0f / std::max(mv::g_zoom.load(), 0.01f));
    rows.push_back({"Zoom", buf, [](int dir) { mv::g_zoom = std::clamp(mv::g_zoom.load() * (dir > 0 ? 0.8f : 1.25f), 0.05f, 10.0f); }});
    rows.push_back({"Turntable", mv::g_turntable.load() ? "On" : "Off", [](int) { mv::g_turntable = !mv::g_turntable.load(); }});
    const int nrows = int(rows.size());
    g_models_row = std::clamp(g_models_row, 0, nrows - 1);
    // ---- input
    if (once({ImGuiKey_GamepadFaceRight, ImGuiKey_Escape, ImGuiKey_Backspace})) {
        CloseModels();
        return;
    }
    if (once({ImGuiKey_GamepadFaceUp, ImGuiKey_H})) g_models_hidden = !g_models_hidden;
    if (rep({ImGuiKey_GamepadDpadUp, ImGuiKey_I})) g_models_row = (g_models_row + nrows - 1) % nrows;
    if (rep({ImGuiKey_GamepadDpadDown, ImGuiKey_K})) g_models_row = (g_models_row + 1) % nrows;
    if (rep({ImGuiKey_GamepadDpadLeft, ImGuiKey_J})) rows[size_t(g_models_row)].change(-1);
    if (rep({ImGuiKey_GamepadDpadRight, ImGuiKey_L})) rows[size_t(g_models_row)].change(1);
    if (rep({ImGuiKey_LeftBracket})) go(pos - 1);
    if (rep({ImGuiKey_RightBracket})) go(pos + 1);
    if (rep({ImGuiKey_GamepadL1})) go(pos - 20);
    if (rep({ImGuiKey_GamepadR1})) go(pos + 20);
    if (once({ImGuiKey_GamepadR3, ImGuiKey_F})) mv::ResetView();
    if (once({ImGuiKey_T})) mv::g_turntable = !mv::g_turntable.load();
    if (once({ImGuiKey_W, ImGuiKey_GamepadFaceLeft})) mv::g_wire = (mv::g_wire.load() + 1) % 3;
    if (once({ImGuiKey_GamepadBack})) gpu::g_screenshot = true;
    static bool over_panel = false;
    if (input) {
        auto analog = [&](ImGuiKey k) { return io.KeysData[k - ImGuiKey_KeysData_OFFSET].AnalogValue; };
        const float dt = std::min(io.DeltaTime, 0.1f);
        float turn = analog(ImGuiKey_GamepadRStickRight) - analog(ImGuiKey_GamepadRStickLeft);
        float tilt = analog(ImGuiKey_GamepadRStickUp) - analog(ImGuiKey_GamepadRStickDown);
        float zoom = analog(ImGuiKey_GamepadR2) - analog(ImGuiKey_GamepadL2);
        if (ImGui::IsKeyDown(ImGuiKey_RightArrow)) turn += 1;
        if (ImGui::IsKeyDown(ImGuiKey_LeftArrow)) turn -= 1;
        if (ImGui::IsKeyDown(ImGuiKey_UpArrow)) tilt += 1;
        if (ImGui::IsKeyDown(ImGuiKey_DownArrow)) tilt -= 1;
        if (ImGui::IsKeyDown(ImGuiKey_PageUp)) zoom += 1;
        if (ImGui::IsKeyDown(ImGuiKey_PageDown)) zoom -= 1;
        float yaw = mv::g_yaw.load() - turn * 2.0f * dt, pitch = mv::g_pitch.load() + tilt * 1.5f * dt;
        float z = mv::g_zoom.load() * std::exp(-zoom * 1.5f * dt);
        if (!over_panel) {
            if (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f) || ImGui::IsMouseDragging(ImGuiMouseButton_Right, 2.0f)) {
                yaw -= io.MouseDelta.x * 0.008f;
                pitch += io.MouseDelta.y * 0.006f;
            }
            if (io.MouseWheel != 0) z *= std::pow(0.85f, io.MouseWheel);
        }
        mv::g_yaw = std::remainder(yaw, 6.2831853f);
        mv::g_pitch = std::clamp(pitch, -1.5f, 1.5f);
        mv::g_zoom = std::clamp(z, 0.05f, 10.0f);
    }
    over_panel = false;
    ViewerDevice();
    const double now = ImGui::GetTime();
    const float tsz = fs * 0.85f;
    ImFont* font = ImGui::GetFont();
    const mv::Item* cur_item = shown.empty() ? nullptr : &items[size_t(shown[size_t(pos)])];
    // the split's sides named at the top
    if (mv::g_split.load()) {
        const float mx = io.DisplaySize.x * 0.5f;
        dl->AddLine(ImVec2(mx, 0), ImVec2(mx, io.DisplaySize.y), kGoldDim, std::max(1.0f, scale));
        const char* lv = "Vanilla";
        const char* lo = "Red Skies";
        dl->AddText(ImVec2(mx * 0.5f - ImGui::CalcTextSize(lv).x * 0.5f, fs * 0.8f), kGold, lv);
        dl->AddText(ImVec2(mx * 1.5f - ImGui::CalcTextSize(lo).x * 0.5f, fs * 0.8f), kGold, lo);
    }
    if (cur_item && !cur_item->seen && !cur_item->vanilla) {
        // (a generated replacement in the pack's bundle: its shape read from disk; its UVs come with the live draw)
        const char* note = "Not in the game's files: Red Skies shape only (untextured) until the game draws it";
        const ImVec2 ns = font->CalcTextSizeA(tsz, FLT_MAX, 0, note);
        dl->AddText(font, tsz, ImVec2(io.DisplaySize.x * 0.5f - ns.x * 0.5f, fs * 2.0f), kGrey, note);
    }
    if (g_models_hidden) {
        const char* note = "MODEL VIEWER  -  Y / H: show the panel";
        const float nw = font->CalcTextSizeA(tsz, FLT_MAX, 0, note).x;
        dl->AddText(font, tsz, ImVec2((io.DisplaySize.x - nw) * 0.5f, io.DisplaySize.y - fs * 1.5f), kGoldDim, note);
        return;
    }
    // ---- the list, at the top right, always shown
    const float lh = fs * 1.05f, lw = fs * 14.0f;
    const int nvis = std::max(6, int((io.DisplaySize.y * 0.55f - fs * 1.2f) / lh));
    const float list_h = float(std::max(1, std::min(int(shown.size()), nvis))) * lh + fs * 1.2f;
    ImVec2 l0(io.DisplaySize.x - lw - fs * 0.8f, fs * 2.6f), l1(l0.x + lw, l0.y + list_h);
    static int last = -1;
    static double list_until = 0;
    if (pos != last) {
        if (last >= 0) list_until = now + 2.5;
        last = pos;
        if (pos < g_models_scroll) g_models_scroll = pos;
        if (pos >= g_models_scroll + nvis) g_models_scroll = pos - nvis + 1;
    }
    const bool near_list = !g_viewer_pad && io.MousePos.x >= l0.x - fs * 1.5f && io.MousePos.y >= 0 &&
                           io.MousePos.y <= l1.y + fs;
    float y = 0;
    (void)near_list;
    {  // always there
        const bool on_list = ImGui::IsMouseHoveringRect(l0, l1, false);
        if (input && on_list && io.MouseWheel != 0) g_models_scroll -= int(io.MouseWheel * 3);
        g_models_scroll = std::clamp(g_models_scroll, 0, std::max(0, int(shown.size()) - nvis));
        DrawPanel(dl, l0, l1, fs * 0.8f, scale);
        if (on_list) over_panel = true;
        y = l0.y + fs * 0.6f;
        if (shown.empty())
            dl->AddText(font, tsz, ImVec2(l0.x + fs * 0.8f, y), kGrey,
                        "Reading every model from the game's files...",
                        nullptr, lw - fs * 1.6f);
        for (int k = g_models_scroll; k < std::min(int(shown.size()), g_models_scroll + nvis); k++) {
            const mv::Item& it = items[size_t(shown[size_t(k)])];
            ImVec2 a(l0.x + fs * 0.35f, y - fs * 0.08f), b(l1.x - fs * 0.35f, y + lh - fs * 0.1f);
            const bool cur = k == pos, hover = ImGui::IsMouseHoveringRect(a, b, false);
            if (cur || hover) DrawHighlight(dl, a, b, fs * 0.8f, scale, cur ? 1.0f : 0.5f);
            dl->AddText(font, tsz, ImVec2(l0.x + fs * 0.8f, y), it.custom ? kGold : (cur ? kWhite : kGrey), it.name.c_str());
            if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) go(k);
            y += lh;
        }
    }
    // ---- the panel at the bottom left, small
    char info[160] = "";
    if (cur_item)
        std::snprintf(info, sizeof info, "%s%s%s  \xC2\xB7  shown: Vanilla %u, Red Skies %u triangles",
                      cur_item->seen ? "Drawn this session" : "From the game's files", cur_item->vanilla ? "" : ", no vanilla mesh",
                      cur_item->custom ? ", Red Skies version" : "", mv::g_shown_tris[0].load(), mv::g_shown_tris[1].load());
    const float pw = std::min(io.DisplaySize.x * 0.3f, fs * 21.0f);
    const float rh = fs * 1.1f;
    const float info_h = font->CalcTextSizeA(tsz * 0.95f, FLT_MAX, pw - fs * 1.6f, info).y;
    const float ph = fs * 0.6f + fs * 1.2f + info_h + fs * 0.45f + nrows * rh + fs * 0.5f;
    // (centred at the bottom, the hints under it)
    ImVec2 p0((io.DisplaySize.x - pw) * 0.5f, io.DisplaySize.y - ph - fs * 2.0f), p1(p0.x + pw, p0.y + ph);
    DrawPanel(dl, p0, p1, fs * 0.8f, scale);
    if (ImGui::IsMouseHoveringRect(p0, p1, false)) over_panel = true;
    const float x = p0.x + fs * 0.8f;
    y = p0.y + fs * 0.6f;
    ImFont* title = g_title_font ? g_title_font : font;
    dl->AddText(title, fs * 0.95f, ImVec2(x, y), kGold, "MODELS");
    y += fs * 1.2f;
    dl->AddText(font, tsz * 0.95f, ImVec2(x, y), kHint, info, nullptr, pw - fs * 1.6f);
    y += info_h + fs * 0.45f;
    for (int i = 0; i < nrows; i++) {
        ImVec2 a(p0.x + fs * 0.4f, y), b(p1.x - fs * 0.4f, y + rh);
        const bool sel = i == g_models_row, hover = ImGui::IsMouseHoveringRect(a, b, false);
        DrawRowBack(dl, a, b, sel, hover, i, fs * 0.8f, scale);
        const float cy = y + (rh - tsz) * 0.5f;
        dl->AddText(font, tsz, ImVec2(x, cy), sel ? kWhite : kGrey, rows[size_t(i)].label);
        const std::string& v = rows[size_t(i)].value;
        const float vw = font->CalcTextSizeA(tsz, FLT_MAX, 0, v.c_str()).x;
        const float right = b.x - fs * 1.1f;
        dl->PushClipRect(ImVec2(x + fs * 4.5f, a.y), b, true);
        dl->AddText(font, tsz, ImVec2(right - vw, cy), sel ? kWhite : kGrey, v.c_str());
        dl->PopClipRect();
        DrawArrow(dl, ImVec2(std::max(right - vw, x + fs * 4.5f) - fs * 0.7f, y + rh * 0.5f), fs * 0.25f, -1, sel ? kGold : kGoldDim);
        DrawArrow(dl, ImVec2(right + fs * 0.5f, y + rh * 0.5f), fs * 0.25f, 1, sel ? kGold : kGoldDim);
        if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            g_models_row = i;
            rows[size_t(i)].change(io.MousePos.x < (a.x + b.x) * 0.5f + pw * 0.15f ? -1 : 1);
        }
        y += rh;
    }
    ViewerHints(dl, fs,
                "D-pad: choose  \xC2\xB7  LB RB: 20 back, on  \xC2\xB7  R stick: orbit  \xC2\xB7  LT RT: zoom  \xC2\xB7  R3: reset  "
                "\xC2\xB7  X: wireframe  \xC2\xB7  View: screenshot  \xC2\xB7  Y: hide  \xC2\xB7  B: back",
                "I K J L: choose  \xC2\xB7  [ ]: mesh  \xC2\xB7  Drag, arrows: orbit  \xC2\xB7  Wheel: zoom  \xC2\xB7  F: reset  "
                "\xC2\xB7  T: turntable  \xC2\xB7  W: wireframe  \xC2\xB7  F12: screenshot  \xC2\xB7  H: hide  \xC2\xB7  Esc: back");
}

void DrawOverlay() {
    if (g_overlay_toggle.exchange(false)) {
        if (g_overlay && g_minimized) {
            g_minimized = false;
            g_wait_release = true;
            motion.Open();
        } else if (g_overlay) {
            if (Animated() && !g_bindings && g_page != Page::None && motion.closing < 0)
                motion.closing = ImGui::GetTime();
            else g_page = Page::None;
            g_bindings = false;
            g_minimized = false;
            if (g_viewer) CloseViewer();
            if (g_models) CloseModels();
        } else {
            motion.Open();
            g_in_game = true;
            g_page = Page::Game;
            g_parent = Page::None;
            g_ptab = g_game_tab, g_psel = g_game_sel, g_pscroll = g_game_scroll;
            g_page_dirty = true;
            g_wait_release = true;
            g_minimized = false;
            g_overlay = true;
            kbm::g_menu = true;
        }
    }
    if (!g_overlay) {
        free_cam::SetMenu(free_cam::Menu::Closed);
        return;
    }
    if (motion.closing >= 0 && motion.Finished()) g_page = Page::None;
    if (g_page == Page::None) {  // closed: Insert, Esc / B, or Resume game; its place is kept for the next time
        if (g_parent == Page::None) g_game_tab = g_ptab, g_game_sel = g_psel, g_game_scroll = g_pscroll;
        asset_packs::Stop();
        g_overlay = false;
        g_overlay_hold = true;
        if (g_destination) {
            campaign::pending.store(g_destination);
            g_destination = nullptr;
        }
        g_minimized = false;
        if (g_viewer) CloseViewer();
        if (g_models) CloseModels();
        kbm::g_menu = false;
        free_cam::SetMenu(free_cam::Menu::Closed);
        app::Save();
        return;
    }
    ImGuiIO& io = ImGui::GetIO();
    ImFont* launcher_title = g_title_font;
    g_title_font = g_game_title;
    if (g_game_font) ImGui::PushFont(g_game_font);
    if (g_viewer) {
        // its own screen and camera (the renderer's): the game held as under the menu, the free camera still
        free_cam::SetMenu(free_cam::Menu::Open);
        DrawViewer(g_game_scale);
    } else if (g_models) {
        free_cam::SetMenu(free_cam::Menu::Open);
        DrawModels(g_game_scale);
    } else if (g_minimized) {
        free_cam::SetMenu(free_cam::Menu::Minimized);
        if (DrawMinimized(g_game_scale)) {
            motion.Open();
            g_minimized = false;
            g_wait_release = true;
        }
    } else {
        MenuFade fade;
        free_cam::SetMenu(free_cam::Menu::Open);
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, free_cam::Flying() ? 40 : 110));
        if (g_bindings) {
            DrawBindings(g_game_scale);
        } else {
            DrawTabbedPage(g_game_scale);
            if (!g_minimized) DrawVanillaButton(g_game_scale);
            if (!g_minimized && DrawMinimizeButton(g_game_scale)) g_minimized = true, g_wait_release = true;
        }
    }
    if (free_cam::LookHeld()) ImGui::SetMouseCursor(ImGuiMouseCursor_None);  // the mouse turns the camera
    if (g_game_font) ImGui::PopFont();
    g_title_font = launcher_title;
}

}  // namespace launcher
