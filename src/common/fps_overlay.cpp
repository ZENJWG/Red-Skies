// On-screen performance panel: F2 steps through full, compact and off for this session; show_fps = true in
// settings.toml (the menu's FPS counter) starts each level with it full. Also the short notes the runtime posts (app::PostNote): a screenshot saved with F12, a restart instead of a
// demo program.
//
// The full panel: the frame rate (the renderer's count of presented frames) and the frame time; the last second's
// average, its worst frame (the longest gap between two frames, a hitch the average hides) and the 1% low (the frame
// rate of the slowest 1% of the last 4 seconds' frames); a graph of the last frames' times against 60 and 30 fps;
// the fps cap, VSync and HDR; the output, the world's resolution and the upscaler; frame generation; the game's draws
// per frame; the GPU, its memory in use against what Windows allows the game, the process's memory and CPU use; and
// the game paused by the menu or flown by the free camera. Compact: the frame rate, frame time and the worst frame.
//
// Drawn in the in-game menu's style: its font (Georgia) and colours, sized by its scale (the Windows scale or the
// screen's height over 1080), so it reads the same on a 4K screen as on 1080p.
#include "fps_overlay.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <imgui.h>
#include <mutex>
#include <string>

#include "app/app.h"
#include "free_cam.h"
#include "gpu/backend.h"
#include "launcher.h"

namespace fps_overlay {

bool g_show = false;

namespace {
bool g_compact = false;  // F2's second press: the short panel
// What is on screen this session. F2 changes only this: g_show (show_fps) is the saved choice, and any save (the
// menu closing, a texture build starting) wrote F2's state into it, so the panel came back by itself on the next
// level or start. A change to g_show from the menu still takes effect at once.
bool g_visible = false, g_seen = false, g_last_saved = false;
void Follow() {
    if (!g_seen || g_show != g_last_saved) g_visible = g_show, g_compact = false;
    g_seen = true;
    g_last_saved = g_show;
}

float g_worst_ms = 0, g_worst_shown = 0, g_sum_ms = 0, g_avg_shown = 0, g_window_s = 0;
int g_window_n = 0;
std::string g_note;
float g_note_s = 0;  // seconds the runtime's note (app::PostNote) stays up

// the last frames' times, oldest first from g_head
constexpr int kHistory = 480;
float g_hist[kHistory] = {};
int g_head = 0, g_count = 0;
float g_low1_fps = 0;  // the 1% low, worked out twice a second

// the process: CPU use over the last half second, memory
float g_cpu_pct = 0;
uint64_t g_ram = 0;
ULONGLONG g_cpu_last = 0, g_wall_last = 0;
float g_proc_s = 0;

// the menu's colours (launcher.cpp)
const ImVec4 kPanel(0.08f, 0.035f, 0.025f, 0.74f);  // near black, a little red
const ImVec4 kBrass(222 / 255.0f, 178 / 255.0f, 96 / 255.0f, 0.9f);
const ImVec4 kCream(246 / 255.0f, 234 / 255.0f, 206 / 255.0f, 1.0f);
const ImVec4 kTan(184 / 255.0f, 162 / 255.0f, 128 / 255.0f, 1.0f);
const ImVec4 kRed(0.86f, 0.33f, 0.24f, 1.0f);
const ImVec4 kGreen(0.55f, 0.78f, 0.42f, 1.0f);

ImU32 U32(ImVec4 c, float a = -1) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, a < 0 ? c.w : a)); }

// the player's size for the panel (overlay_scale), on top of the screen's scale
float UserScale() { return std::clamp(float(app::Get().overlay_scale) / 100.0f, 0.5f, 3.0f); }

// a small panel in the menu's style around what Begin..End draws: returns the scale (call FitFont after Begin)
float PushStyle() {
    float s = launcher::OverlayScale();
    if (s <= 0) s = 1;
    s *= UserScale();
    if (auto* f = static_cast<ImFont*>(launcher::OverlayFont())) ImGui::PushFont(f);
    else ImGui::PushFont(ImGui::GetFont());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10 * s, 6 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, std::max(1.0f, s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 3 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6 * s, 2 * s));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, kPanel);
    ImGui::PushStyleColor(ImGuiCol_Border, kBrass);
    ImGui::PushStyleColor(ImGuiCol_Text, kCream);
    return s;
}
void PopStyle() {
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(4);
    ImGui::PopFont();
}

// the frame rate's colour: green at the cap (or 60 uncapped), tan near it, red well under
ImVec4 RateColour(double fps, double target) {
    if (fps >= target * 0.95) return kGreen;
    if (fps >= target * 0.75) return kBrass;
    return kRed;
}

void Sample(float dt_ms) {
    g_hist[(g_head + g_count) % kHistory] = dt_ms;
    if (g_count < kHistory) g_count++;
    else g_head = (g_head + 1) % kHistory;
    g_worst_ms = std::max(g_worst_ms, dt_ms);
    g_sum_ms += dt_ms;
    g_window_n++;
    g_window_s += dt_ms / 1000.0f;
    if (g_window_s >= 0.5f) {  // twice a second: the shown numbers
        g_worst_shown = g_worst_ms;
        g_avg_shown = g_window_n ? g_sum_ms / float(g_window_n) : 0;
        g_worst_ms = g_sum_ms = g_window_s = 0;
        g_window_n = 0;
        // the 1% low: the frame time the slowest 1% of the last frames reach
        float sorted[kHistory];
        for (int i = 0; i < g_count; i++) sorted[i] = g_hist[(g_head + i) % kHistory];
        int k = std::max(0, g_count - 1 - g_count / 100);
        std::nth_element(sorted, sorted + k, sorted + g_count);
        g_low1_fps = sorted[k] > 0 ? 1000.0f / sorted[k] : 0;
    }
    g_proc_s += dt_ms / 1000.0f;
    if (g_proc_s >= 0.5f || g_wall_last == 0) {  // the process's CPU and memory
        g_proc_s = 0;
        FILETIME c, e, k, u;
        if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
            ULONGLONG cpu = (ULONGLONG(k.dwHighDateTime) << 32 | k.dwLowDateTime) +
                            (ULONGLONG(u.dwHighDateTime) << 32 | u.dwLowDateTime);
            FILETIME now;
            GetSystemTimeAsFileTime(&now);
            ULONGLONG wall = ULONGLONG(now.dwHighDateTime) << 32 | now.dwLowDateTime;
            if (g_wall_last && wall > g_wall_last) {
                SYSTEM_INFO si;
                GetSystemInfo(&si);
                g_cpu_pct = float(double(cpu - g_cpu_last) / double(wall - g_wall_last) /
                                  std::max<DWORD>(1, si.dwNumberOfProcessors) * 100.0);
            }
            g_cpu_last = cpu;
            g_wall_last = wall;
        }
        PROCESS_MEMORY_COUNTERS_EX pm{};
        pm.cb = sizeof pm;
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm))
            g_ram = pm.PrivateUsage;
    }
}

// the frame times as a graph, with lines at 60 fps (16.7 ms) and 30 fps (33.3 ms)
void Graph(float s, double target) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float w = 260 * s, h = 46 * s;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, h));
    float top_ms = 50.0f;
    for (int i = 0; i < g_count; i++) top_ms = std::max(top_ms, std::min(g_hist[(g_head + i) % kHistory] * 1.1f, 200.0f));
    auto y_of = [&](float ms) { return p.y + h - std::min(ms / top_ms, 1.0f) * h; };
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), U32(ImVec4(0, 0, 0, 0.35f)));
    auto guide = [&](float ms, const char* label) {
        float y = y_of(ms);
        dl->AddLine(ImVec2(p.x, y), ImVec2(p.x + w, y), U32(kTan, 0.35f), std::max(1.0f, s * 0.75f));
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 0.62f, ImVec2(p.x + w - 40 * s, y - 11 * s),
                    U32(kTan, 0.7f), label);
    };
    guide(1000.0f / 60.0f, "60 fps");
    guide(1000.0f / 30.0f, "30 fps");
    const float budget = target > 0 ? float(1000.0 / target) : 1000.0f / 60.0f;
    const float step = w / float(kHistory / 2);  // the last 240 frames across the graph
    const int shown = std::min(g_count, kHistory / 2);
    for (int i = 0; i < shown; i++) {
        float ms = g_hist[(g_head + g_count - shown + i) % kHistory];
        float x = p.x + i * step;
        ImVec4 c = ms <= budget * 1.05f ? kGreen : ms <= budget * 1.5f ? kBrass : kRed;
        dl->AddRectFilled(ImVec2(x, y_of(ms)), ImVec2(x + std::max(1.0f, step - 0.5f * s), p.y + h), U32(c, 0.8f));
    }
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), U32(kBrass, 0.5f), 0, 0, std::max(1.0f, s * 0.75f));
}

std::string Mb(uint64_t bytes) {
    char b[32];
    if (bytes >= (1ull << 30)) std::snprintf(b, sizeof b, "%.2f GB", double(bytes) / (1024.0 * 1024.0 * 1024.0));
    else std::snprintf(b, sizeof b, "%.0f MB", double(bytes) / (1024.0 * 1024.0));
    return b;
}

std::string Gb(uint64_t bytes) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f GB", double(bytes) / (1024.0 * 1024.0 * 1024.0));
    return b;
}

}  // namespace

bool Message(void*, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    if (msg == WM_KEYDOWN && wp == VK_F2 && !(lp & (1 << 30))) {  // first press, not the key's auto-repeat
        Follow();
        if (!g_visible) g_visible = true, g_compact = false;  // off, full, compact, off
        else if (!g_compact) g_compact = true;
        else g_visible = false;
        *result = 0;
        return true;
    }
    return false;
}

void Draw(double fps) {
    float dt_ms = ImGui::GetIO().DeltaTime * 1000.0f;
    if (dt_ms > 0) Sample(dt_ms);
    // the runtime's notes: a screenshot saved (F12), a restart in place of a program the port doesn't include
    if (std::string note = app::TakeNote(); !note.empty()) {
        g_note = std::move(note);
        g_note_s = g_note.size() > 60 ? 6.0f : 2.0f;
    }
    if (g_note_s > 0) {
        g_note_s -= dt_ms / 1000.0f;
        ImVec2 size = ImGui::GetIO().DisplaySize;
        float s = PushStyle();
        ImGui::SetNextWindowPos(ImVec2(size.x * 0.5f, size.y - 24 * s), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
        ImGuiWindowFlags note = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings;
        if (ImGui::Begin("##note", nullptr, note)) {
            ImGui::SetWindowFontScale(UserScale());
            ImGui::TextUnformatted(g_note.c_str());
        }
        ImGui::End();
        PopStyle();
    }
    Follow();
    if (!g_visible) return;

    const app::Settings& st = app::Get();
    gpu::FrameStats gs;
    {
        std::lock_guard lock(gpu::g_stats_mutex);
        gs = gpu::g_stats;
    }
    // what the rendered frame rate is held to: the cap, or with frame generation the display's refresh shared out;
    // uncapped, the display's refresh (else 60)
    const uint32_t refresh = app::DisplayRefresh(), paced = app::PacedFps();
    double target = paced ? double(paced) : refresh ? double(refresh) : 60.0;

    float s = PushStyle();
    ImGui::SetNextWindowPos(ImVec2(10 * s, 10 * s));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                             ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
                             ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##fps", nullptr, flags)) {
        ImGui::SetWindowFontScale(UserScale());
        // the frame rate, large, in the menu's title font
        ImFont* title = static_cast<ImFont*>(launcher::OverlayTitleFont());
        if (title) ImGui::PushFont(title), ImGui::SetWindowFontScale(0.62f * UserScale());
        ImGui::TextColored(RateColour(fps, target), "%.0f", fps);
        if (title) ImGui::SetWindowFontScale(UserScale()), ImGui::PopFont();
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::TextColored(kBrass, "fps");
        ImGui::Text("%.1f ms", fps > 0 ? 1000.0 / fps : 0.0);
        ImGui::EndGroup();
        if (gs.generated) {
            ImGui::SameLine(0, 14 * s);
            ImGui::BeginGroup();
            ImGui::TextColored(kTan, "shown");
            ImGui::Text("%.0f fps", fps * (gs.generated + 1));
            ImGui::EndGroup();
        }
        if (g_compact) {
            ImGui::TextColored(kTan, "worst %.1f ms  \xC2\xB7  1%% low %.0f fps", g_worst_shown, g_low1_fps);
        } else {
            ImGui::TextColored(kTan, "avg %.1f ms  \xC2\xB7  worst %.1f ms  \xC2\xB7  1%% low %.0f fps", g_avg_shown,
                               g_worst_shown, g_low1_fps);
            ImGui::Dummy(ImVec2(0, 2 * s));
            Graph(s, target);
            ImGui::Dummy(ImVec2(0, 2 * s));

            // the frame's pacing and output
            std::string cap = st.fps_cap == 0 ? "uncapped"
                              : st.fps_cap == app::kFpsCapRefresh ? "cap: display"
                                                                  : "cap " + std::to_string(st.fps_cap);
            ImGui::TextColored(kBrass, "Pacing");
            ImGui::SameLine();
            ImGui::Text("%s  \xC2\xB7  %u Hz  \xC2\xB7  VSync %s%s", cap.c_str(), refresh, gs.vsync ? "on" : "off",
                        gs.hdr ? "  \xC2\xB7  HDR" : "");
            if (gs.generated) {
                ImGui::Text("      %s %ux: %u made per rendered frame", gs.framegen[0] ? gs.framegen : "frame generation",
                            gs.generated + 1, gs.generated);
                ImGui::Text("      rendered held to %u fps, %u shown (95%% of %u Hz)", paced, paced * (gs.generated + 1),
                            refresh);
            }

            ImGui::TextColored(kBrass, "Output");
            ImGui::SameLine();
            ImGui::Text("%ux%u", gs.out_w, gs.out_h);
            if (gs.upscaler[0]) {
                ImGui::Text("      world %ux%u, %s to %ux%u (%s%s)", gs.world_w, gs.world_h, gs.upscaler, gs.up_w, gs.up_h,
                            st.upscaler_quality.c_str(), gs.up_sdk_size ? ", SDK sizing" : "");
                if (gs.up_w && gs.up_h)
                    ImGui::Text("      %.1f%% of output pixels; upscale stage %.2f ms",
                                100.0 * double(gs.world_w) * gs.world_h / (double(gs.up_w) * gs.up_h), gs.up_gpu_ms);
            } else if (gs.up_failed && st.upscaler != "off")
                ImGui::Text("      upscaler unavailable; render scale fallback");
            else if (st.render_percent != 100)
                ImGui::Text("      world at %u%% of the output", st.render_percent);
            ImGui::Text("      GPU mesh cache: %u hits / %u misses, %s reserved", gs.mesh_gpu_hits, gs.mesh_gpu_misses, Mb(gs.mesh_gpu_bytes).c_str());
            ImGui::Text("      GPU ms: RT %.2f, AO/GI %.2f, sky %.2f", gs.rt_gpu_ms, gs.gi_gpu_ms, gs.sky_gpu_ms);
            ImGui::Text("      GPU ms: water %.2f, sky overlay %.2f, lights %.2f, water RT %.2f", gs.water_gpu_ms, gs.fog_gpu_ms, gs.light_gpu_ms, gs.water_reflect_gpu_ms);
            ImGui::Text("      CPU ms: meshes %.2f, RT gather %.2f, camera FX %.2f", gs.mesh_cpu_ms, gs.rt_collect_cpu_ms, gs.post_cpu_ms);
            ImGui::Text("      GPU ms: env RT %.2f, camera FX %.2f",gs.env_gpu_ms,gs.post_gpu_ms);
            ImGui::Text("      RT builds/reuses: %llu/%llu",(unsigned long long)gs.rt_scene_builds,(unsigned long long)gs.rt_scene_reuses);
            ImGui::Text("      Effects tier: %u (0 manual, 2 reduced)",gs.effects_tier);
            ImGui::Text("      foliage sway: %u animated draws", gs.foliage_draws);
            ImGui::TextColored(kBrass, "Draws");
            ImGui::SameLine();
            ImGui::Text("%u a frame", gs.draws);

            // texture memory: the pack's images on the GPU, and the game's own drawn as they are
            ImGui::TextColored(kBrass, "Textures");
            ImGui::SameLine();
            ImGui::Text("%s  \xC2\xB7  pack %s, game %s", Mb(gs.pack_bytes + gs.game_bytes).c_str(),
                        Mb(gs.pack_bytes).c_str(), Mb(gs.game_bytes).c_str());
            if (gs.pack_files) {
                if (gs.pack_decoding)
                    ImGui::Text("      pack: %u of %u images up, %u decoding", gs.pack_count, gs.pack_files,
                                gs.pack_decoding);
                else
                    ImGui::Text("      pack: %u of %u images up  \xC2\xB7  game: %u not replaced", gs.pack_count,
                                gs.pack_files, gs.game_count);
            } else {
                ImGui::Text("      no texture pack  \xC2\xB7  game: %u textures", gs.game_count);
            }

            // the machine
            if (gs.gpu[0]) {
                ImGui::TextColored(kBrass, "GPU");
                ImGui::SameLine();
                ImGui::TextUnformatted(gs.gpu);
            }
            if (gs.vram_budget) {
                ImGui::TextColored(kBrass, "VRAM");
                ImGui::SameLine();
                float use = float(double(gs.vram_used) / double(gs.vram_budget));
                ImGui::TextColored(use > 0.9f ? kRed : kCream, "%s of %s", Gb(gs.vram_used).c_str(),
                                   Gb(gs.vram_budget).c_str());
            }
            ImGui::TextColored(kBrass, "Process");
            ImGui::SameLine();
            ImGui::Text("CPU %.0f%%  \xC2\xB7  RAM %s", g_cpu_pct, Gb(g_ram).c_str());

            // the game's state
            std::string state;
            if (free_cam::Flying()) state = "Free camera (game paused)";
            else if (free_cam::Paused()) state = "Paused by the menu";
            if (gpu::g_hide_hud.load(std::memory_order_relaxed)) state += state.empty() ? "HUD hidden" : "  \xC2\xB7  HUD hidden";
            if (!state.empty()) ImGui::TextColored(kTan, "%s", state.c_str());
            ImGui::TextColored(ImVec4(kTan.x, kTan.y, kTan.z, 0.6f), "F2: compact, then off");
        }
    }
    ImGui::End();
    PopStyle();
}

}  // namespace fps_overlay
