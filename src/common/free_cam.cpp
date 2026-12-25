// The in-game menu (Insert) and the game behind it: the game paused while the menu is up, its HUD on or off, and a
// free camera that flies away from the plane, Descent style (six degrees of freedom), while the menu is minimized
// (and so the game paused); restoring or closing the menu puts the camera back on the plane.
//
// Pausing is the game's own. The game object ([0x3219C8], esi in its frame at 0x468A8) keeps a pause count at
// +0x1DC: 0x3E0F0 (thiscall) raises it and pauses the game's sounds (0x191CE0 on [game+0x110]) when it becomes 1,
// 0x3E090 lowers it and resumes them at 0. While it is above 0 the frame (0x3CFC0) moves the world by no time (the
// frame time 0x3219BC is 0, the game time 0x3219C0 stands), and the game's own pause menu is drawn over a still world
// the same way. Both only act while a mission is played: [game+0x104] is the world and passes [[world]+4](class), the
// class at [0x2E54CC]. The menu's pause is taken once, given back once.
//
// The HUD: with show_hud off, the renderer leaves out every screen space draw (gpu::g_hide_hud) while a mission is
// played and nothing else has paused the game (so the game's pause menu, mission screens before and after, and the
// front end are drawn as ever). Messages, the radar and the markers go with it.
//
// The free camera: each camera builds its view (0x2D410) with a look-at (0x30D20, D3DX style: right = up x forward)
// from its viewport's eye (+0x04), target (+0x10) and up (+0x1C), [camera+0xE3C], read at 0x2D579 after the projection.
// While the free camera flies, the hook writes them for the main camera (the first whose viewport covers most of the
// 640x480 screen); the viewport's eye is the camera position the rest of the game reads too (detail objects, effects,
// sounds), so the world around the free camera is the one drawn. When it stops, the plane's view is put back.
#include "free_cam.h"
#include "alive_cam.h"
#include "campaign.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <toml++/toml.hpp>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#include "cpu/x86_context.h"
#include "gpu/backend.h"
#include "gpu/fx_viewer.h"
#include "kernel/kernel.h"

namespace free_cam {

bool g_show_hud = true;
bool g_pause_menu = true;
uint32_t g_speed = 2;
uint32_t g_look = 100;
bool g_invert = false;
uint32_t g_pad_layout = 0;
bool g_mouse_always = true;

namespace {

enum : int {
    kForward, kBackward, kLeft, kRight, kUp, kDown, kRollLeft, kRollRight, kLookUp, kLookDown, kLookLeft, kLookRight,
    kFast, kSlow, kMouseLook, kReset, kActionCount
};

std::vector<kbm::Action> Defaults() {
    return {
        {"forward", "Forward", {'W'}},
        {"backward", "Backward", {'S'}},
        {"left", "Slide left", {'A'}},
        {"right", "Slide right", {'D'}},
        {"up", "Slide up", {VK_SPACE}},
        {"down", "Slide down", {VK_CONTROL}},
        {"roll_left", "Roll left", {'Q'}},
        {"roll_right", "Roll right", {'E'}},
        {"look_up", "Look up", {VK_UP}},
        {"look_down", "Look down", {VK_DOWN}},
        {"look_left", "Look left", {VK_LEFT}},
        {"look_right", "Look right", {VK_RIGHT}},
        {"fast", "Faster (hold)", {VK_SHIFT}},
        {"slow", "Slower (hold)", {'Z'}},
        {"mouse_look", "Mouse look (hold)", {VK_RBUTTON}},
        {"reset", "Back to the plane", {'R'}},
    };
}
std::vector<kbm::Action> g_actions = Defaults();

std::atomic<Menu> g_menu{Menu::Closed};
std::atomic<bool> g_paused{false};   // the menu's pause taken
std::atomic<bool> g_flying{false};
std::atomic<bool> g_look_held{false};
std::atomic<bool> g_in_mission{false};
std::atomic<int> g_mdx{0}, g_mdy{0};  // raw mouse motion since the camera last took it

// the last state of each controller, as polled
input::Pad g_pads[4];
int64_t g_pad_ms[4] = {};

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool Front() {
    HWND w = static_cast<HWND>(app::Window());
    return w && GetForegroundWindow() == w;
}

bool Down(int a) {
    for (int vk : g_actions[size_t(a)].keys) {
        if (GetAsyncKeyState(vk) & 0x8000) return true;
    }
    return false;
}

uint32_t R32(uint8_t* base, uint32_t a) {
    uint32_t v;
    std::memcpy(&v, base + a, 4);
    return v;
}

// a thiscall into the game from a hook: every register as it was afterwards
uint32_t CallThis(X86Context& ctx, uint32_t fn, uint32_t self, std::initializer_list<uint32_t> args) {
    X86Context saved = ctx;
    ctx.ecx = self;
    uint32_t r = kernel::CallGuest(ctx, fn, args);
    ctx = saved;
    return r;
}

constexpr uint32_t kGamePauseCount = 0x1DC, kGameWorld = 0x104;
constexpr uint32_t kPause = 0x3E0F0, kResume = 0x3E090;
constexpr uint32_t kMissionClass = 0x2E54CC;

// a mission is played: the world is there and of the mission's class (the test 0x3E0F0 makes)
bool InMission(X86Context& ctx, uint8_t* base, uint32_t game) {
    uint32_t world = R32(base, game + kGameWorld);
    if (!world) return false;
    uint32_t vtable = R32(base, world);
    if (!vtable) return false;
    return (CallThis(ctx, R32(base, vtable + 4), world, {R32(base, kMissionClass)}) & 0xFF) != 0;
}

uint32_t g_game = 0;  // the game object the pause was taken on

// ------------------------------------------------------------------------------------------- the free camera
struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Norm(V3 a) {
    float l = std::sqrt(Dot(a, a));
    return l > 1e-6f ? a * (1.0f / l) : a;
}
V3 Read(uint8_t* base, uint32_t a) {
    V3 v;
    std::memcpy(&v, base + a, 12);
    return v;
}
void Write(uint8_t* base, uint32_t a, V3 v) { std::memcpy(base + a, &v, 12); }

// the cameras flown: the main view and any other pass drawn from the same place (the sky, say); a reflection is
// drawn from elsewhere and is left alone. Each one's own view is put back when the flight ends
struct Flown {
    uint32_t cam = 0, vp = 0;
    V3 eye, at, up;
};
constexpr int kMaxFlown = 8;
Flown g_flown[kMaxFlown];
int g_nflown = 0;
int g_idle_frames = 0;  // frames since the flight ended with a camera not drawn yet to be put back

// the views drawn in the last frame, to choose the main one from
struct Seen {
    uint32_t cam, vp;
    int64_t area;
    V3 eye, at, up;
};
constexpr int kMaxSeen = 16;
Seen g_seen[kMaxSeen], g_seen_last[kMaxSeen];
int g_nseen = 0, g_nseen_last = 0;

V3 g_saved_eye, g_saved_at, g_saved_up;  // the main view when the flight began
V3 g_pos, g_fwd, g_up, g_vel;
LARGE_INTEGER g_last{};
bool g_moved_this_frame = false;
uint64_t g_cam_calls = 0, g_fly_calls = 0, g_writes = 0;  // for the log

// what the free camera sees of the game, for the menu (the game's thread writes, the menu's reads)
std::mutex g_diag_mutex;
std::string g_diag;

void Orthonormal() {
    g_fwd = Norm(g_fwd);
    V3 right = Norm(Cross(g_up, g_fwd));
    g_up = Cross(g_fwd, right);
}

void Begin(V3 eye, V3 at, V3 up) {
    g_pos = eye;
    g_fwd = at - eye;
    g_up = Dot(up, up) > 1e-6f ? up : V3{0, 1, 0};
    if (Dot(g_fwd, g_fwd) < 1e-8f) g_fwd = {0, 0, 1};
    Orthonormal();
    g_vel = {};
}

float Stick(int16_t v) {
    float f = std::clamp(float(v) / 32767.0f, -1.0f, 1.0f);
    constexpr float kDead = 0.15f;
    float a = std::fabs(f);
    if (a < kDead) return 0;
    return std::copysign((a - kDead) / (1 - kDead), f);
}

// one frame of flight: dt seconds
void Fly(float dt) {
    // Keep writing the same pose behind the menu. Discard glide and mouse
    // motion so minimizing again resumes exactly where the camera stopped.
    if (g_menu.load() != Menu::Minimized) {
        g_vel = {};
        g_mdx = g_mdy = 0;
        g_look_held = false;
        return;
    }
    bool front = Front();
    auto down = [&](int a) { return front && Down(a); };
    bool look = front && (down(kMouseLook) || g_mouse_always);
    g_look_held = look;
    int mdx = g_mdx.exchange(0), mdy = g_mdy.exchange(0);
    if (!look) mdx = mdy = 0;

    // the controller, minimized only (the open menu reads it)
    input::Pad pad{};
    if (front) {
        int64_t now = NowMs();
        for (int i = 0; i < 4; i++)
            if (g_pads[i].connected && now - g_pad_ms[i] < 250) {
                pad = g_pads[i];
                break;
            }
    }
    float mx = Stick(pad.lx), my = Stick(pad.ly), lx = Stick(pad.rx), ly = Stick(pad.ry);
    if (g_pad_layout == 1) std::swap(mx, lx), std::swap(my, ly);
    auto pressed = [&](int i) { return pad.analog[i] > 0x40; };
    float lt = pad.analog[6] / 255.0f, rt = pad.analog[7] / 255.0f;

    // (Y is the particle viewer's while it is on: its playback speed)
    if (down(kReset) || (pressed(3) && !gpu::fx_viewer::g_on.load())) {  // Y
        Begin(g_saved_eye, g_saved_at, g_saved_up);
        return;
    }

    const float sens = float(std::clamp(g_look, 10u, 500u)) / 100.0f;
    const float inv = g_invert ? -1.0f : 1.0f;
    constexpr float kTurn = 1.6f;    // radians a second, keys and sticks at 100%
    constexpr float kMouse = 0.0022f;  // radians a mouse count at 100%
    float yaw = (float(down(kLookRight)) - float(down(kLookLeft)) + lx) * kTurn * sens * dt + mdx * kMouse * sens;
    float pitch = ((float(down(kLookUp)) - float(down(kLookDown)) + ly) * kTurn * sens * dt - mdy * kMouse * sens) * inv;
    float roll = (float(down(kRollRight)) - float(down(kRollLeft)) + (pressed(4) ? 1.0f : 0.0f) -
                  (pressed(5) ? 1.0f : 0.0f)) * kTurn * dt;

    V3 right = Norm(Cross(g_up, g_fwd));
    if (yaw != 0) {
        float c = std::cos(yaw), s = std::sin(yaw);
        g_fwd = g_fwd * c + right * s;
    }
    if (pitch != 0) {
        float c = std::cos(pitch), s = std::sin(pitch);
        V3 f = g_fwd;
        g_fwd = f * c + g_up * s;
        g_up = g_up * c - f * s;
    }
    Orthonormal();
    if (roll != 0) {
        right = Norm(Cross(g_up, g_fwd));
        float c = std::cos(roll), s = std::sin(roll);
        g_up = g_up * c + right * s;
        Orthonormal();
    }
    right = Norm(Cross(g_up, g_fwd));

    float speed = float(std::clamp(g_speed, 1u, 2000u));
    if (down(kFast) || pressed(0)) speed *= 4;   // A
    if (down(kSlow) || pressed(2)) speed *= 0.2f;  // X
    float fwd = float(down(kForward)) - float(down(kBackward)) + my;
    float side = float(down(kRight)) - float(down(kLeft)) + mx;
    float vert = float(down(kUp)) - float(down(kDown)) + rt - lt;
    V3 want = (g_fwd * std::clamp(fwd, -1.0f, 1.0f) + right * std::clamp(side, -1.0f, 1.0f) +
               g_up * std::clamp(vert, -1.0f, 1.0f)) * speed;
    g_vel = g_vel + (want - g_vel) * (1.0f - std::exp(-8.0f * dt));  // a little glide, as in Descent
    g_pos = g_pos + g_vel * dt;
}

}  // namespace

void SetMenu(Menu m) {
    // The launcher sends Open every frame, including after a restore.
    if (m == Menu::Open && Wanted()) m = Menu::Held;
    g_menu = m;
    if (m != Menu::Minimized) g_look_held = false;
}
bool Wanted() {
    const Menu m = g_menu.load();
    return m == Menu::Minimized || m == Menu::Held;
}
bool Paused() { return g_paused; }
bool Flying() { return g_flying; }
bool LookHeld() { return g_look_held; }

const char* Status() {
    if (!Wanted()) return nullptr;
    if (!g_paused) return "Only in a mission";
    if (!g_flying) return "Starting...";
    return nullptr;
}

std::string Diagnostic() {
    std::lock_guard<std::mutex> lock(g_diag_mutex);
    return g_diag;
}

std::vector<kbm::Action>& Actions() { return g_actions; }
void ResetBindings() { g_actions = Defaults(); }

void Load(const void* table) {
    const auto& t = *static_cast<const toml::table*>(table);
    const toml::table* c = t["free_camera"].as_table();
    if (!c) return;
    for (kbm::Action& a : g_actions) {
        const toml::array* arr = (*c)[a.key].as_array();
        if (!arr) continue;
        a.keys.clear();
        for (const auto& v : *arr)
            if (auto s = v.value<std::string>())
                if (int vk = kbm::KeyOfName(*s)) a.keys.push_back(vk);
    }
}

void Save(void* table) {
    auto& t = *static_cast<toml::table*>(table);
    toml::table c;
    for (const kbm::Action& a : g_actions) {
        toml::array arr;
        for (int vk : a.keys) arr.push_back(kbm::NameOfKey(vk));
        c.insert_or_assign(a.key, std::move(arr));
    }
    t.insert_or_assign("free_camera", std::move(c));
}

void Pad(int port, const input::Pad& pad) {
    if (port < 0 || port > 3) return;
    g_pads[port] = pad;
    g_pad_ms[port] = NowMs();
}

void MouseWheel(int delta) {
    if (!g_flying.load() || g_menu.load() != Menu::Minimized || !Front() || delta == 0) return;
    // a quarter faster or slower a notch, at least 1 m/s a step so the slowest speeds still move
    static int rest = 0;
    rest += delta;
    int notches = rest / WHEEL_DELTA;
    rest -= notches * WHEEL_DELTA;
    if (!notches) return;
    uint32_t old = std::clamp(g_speed, 1u, 2000u);
    double v = double(old) * std::pow(1.25, notches);
    uint32_t now = uint32_t(std::clamp(std::lround(v), 1l, 2000l));
    if (now == old) now = std::clamp(notches > 0 ? old + 1 : old - 1, 1u, 2000u);
    g_speed = now;
    app::PostNote("Free camera speed: " + std::to_string(now) + " m/s");
}

void MouseMotion(int dx, int dy) {
    if (g_menu.load(std::memory_order_relaxed) != Menu::Minimized) return;
    g_mdx += dx;
    g_mdy += dy;
}

}  // namespace free_cam

using namespace free_cam;

namespace {

float Dist(V3 a, V3 b) { return std::sqrt(Dot(a - b, a - b)); }

// Several full-size passes can share the world eye. A final overlay can also
// cover the whole screen and its identity view can have small offsets.
void StartFlight() {
    auto placed = [](const Seen& s) {
        return Dist(s.eye, {}) > 0.25f || Dist(s.at, {0,0,1}) > 0.25f;
    };
    int best = -1, most = 0;
    for (int i = 0; i < g_nseen_last; ++i) {
        const Seen& candidate = g_seen_last[i];
        if (!placed(candidate)) continue;
        int matches = 0;
        for (int j = 0; j < g_nseen_last; ++j) {
            const Seen& other = g_seen_last[j];
            if (other.area == candidate.area && placed(other) && Dist(other.eye, candidate.eye) < 3.0f)
                ++matches;
        }
        if (best < 0 || candidate.area > g_seen_last[best].area ||
            (candidate.area == g_seen_last[best].area && matches >= most)) {
            best = i;
            most = matches;
        }
    }
    if (best < 0 || g_seen_last[best].area < 20000) {
        static int64_t logged = -2;
        int64_t why = best < 0 ? -1 : g_seen_last[best].area;
        if (why != logged) {
            logged = why;
            LOGR("free camera: no view to fly yet (%d drawn last frame, the largest %lld pixels)", g_nseen_last,
                 static_cast<long long>(why));
        }
        return;
    }
    for (int i = 0; i < g_nseen_last; i++)
        LOGR("free camera: view %d of %d: camera %08X, %lld pixels, eye %.1f %.1f %.1f%s", i + 1, g_nseen_last,
             g_seen_last[i].cam, static_cast<long long>(g_seen_last[i].area), g_seen_last[i].eye.x,
             g_seen_last[i].eye.y, g_seen_last[i].eye.z, i == best ? " (flown)" : "");
    const Seen& m = g_seen_last[best];
    g_nflown = 0;
    g_flown[g_nflown++] = {m.cam, m.vp, m.eye, m.at, m.up};
    for (int i = 0; i < g_nseen_last && g_nflown < kMaxFlown; i++) {
        const Seen& s = g_seen_last[i];
        bool known = false;
        for (int j = 0; j < g_nflown; j++) known |= g_flown[j].cam == s.cam && g_flown[j].vp == s.vp;
        if (!known && placed(s) && Dist(s.eye, m.eye) < 3.0f) g_flown[g_nflown++] = {s.cam, s.vp, s.eye, s.at, s.up};
    }
    g_saved_eye = m.eye;
    g_saved_at = m.at;
    g_saved_up = m.up;
    LOGR("free camera: flying camera %08X (viewport %08X, %lld pixels) and %d more of %d views; eye %.1f %.1f %.1f, "
         "looking at %.1f %.1f %.1f", m.cam, m.vp, static_cast<long long>(m.area), g_nflown - 1, g_nseen_last, m.eye.x,
         m.eye.y, m.eye.z, m.at.x, m.at.y, m.at.z);
    Begin(m.eye, m.at, m.up);
    QueryPerformanceCounter(&g_last);
    g_mdx = 0;
    g_mdy = 0;
    g_idle_frames = 0;
}

const char* HeldAction() {
    if (g_menu.load() != Menu::Minimized) return "none";
    for (int a = 0; a < kActionCount; a++)
        if (Down(a)) return g_actions[size_t(a)].label;
    return "none";
}

void UpdateDiagnostic(uint8_t* base, uint32_t game, bool mission) {
    char buf[512];
    int n = std::snprintf(buf, sizeof buf, "pause %u (menu's %s)  mission %s  window %s  key %s  |  views %d:",
                          R32(base, game + kGamePauseCount), g_paused.load() ? "yes" : "no", mission ? "yes" : "no",
                          Front() ? "front" : "behind", HeldAction(), g_nseen_last);
    for (int i = 0; i < g_nseen_last && i < 6 && n > 0 && n < int(sizeof buf) - 40; i++) {
        bool flown = false;
        for (int j = 0; j < g_nflown; j++) flown |= g_flown[j].cam == g_seen_last[i].cam;
        n += std::snprintf(buf + n, sizeof buf - size_t(n), " %lld%s", static_cast<long long>(g_seen_last[i].area),
                           flown ? "*" : "");
    }
    if (n > 0 && n < int(sizeof buf) - 40)
        std::snprintf(buf + n, sizeof buf - size_t(n), "  |  flying %d", g_nflown);
    std::lock_guard<std::mutex> lock(g_diag_mutex);
    g_diag = buf;
}

}  // namespace

// at 0x468A8 in the game's frame, before it advances its clock (0x3CFC0): esi = the game. The menu's pause taken or
// given back, the free camera started, and whether the HUD is drawn
void FreeCam_Frame(X86Context& ctx, uint8_t* base) {
    const uint32_t game = ctx.esi;
    if (!game) {  // no game object: no mission either (no sun shadows, a flash no explosion)
        gpu::g_flight.store(false, std::memory_order_relaxed);
        gpu::g_mission.store(false, std::memory_order_relaxed);
        return;
    }
    const bool want = g_menu.load() != Menu::Closed && (g_pause_menu || Wanted());
    if (want && !g_paused) {
        uint32_t before = R32(base, game + kGamePauseCount);
        CallThis(ctx, kPause, game, {});
        if (R32(base, game + kGamePauseCount) == before + 1) {
            g_paused = true;
            g_game = game;
        }
    } else if (!want && g_paused) {
        if (game == g_game && R32(base, game + kGamePauseCount) > 0) CallThis(ctx, kResume, game, {});
        g_paused = false;
        g_game = 0;
    }

    // Run mission travel on the game thread after releasing the overlay's pause.
    if (g_menu.load() == Menu::Closed && !g_paused && campaign::pending.load())
        campaign::Frame(ctx, base, game);

    // the views drawn since the last frame
    std::memcpy(g_seen_last, g_seen, sizeof g_seen);
    g_nseen_last = g_nseen;
    g_nseen = 0;
    g_moved_this_frame = false;

    const bool fly = Wanted() && g_paused.load();
    if (fly && g_nflown == 0) StartFlight();
    if (!fly && g_nflown > 0 && ++g_idle_frames > 30) {  // a camera not drawn again (the mission ended): let it go
        g_nflown = 0;
        g_flying = false;
        g_look_held = false;
    }

    // the HUD size (hud_scale) is for the flight's HUD only: the menus (the game's own over a mission too, and the
    // front end over its 3D backdrop) keep their size, since their pieces were sized apart (Register Pilot's cursor
    // left its keys: the keyboard, one wide picture, grew about the middle and the cursor about its own centre)
    // always asked: the explosions' effects (debris, shockwaves, a flash's light) are shown in flight only
    const bool mission = InMission(ctx, base, game);
    const uint32_t others = R32(base, game + kGamePauseCount) - (g_paused ? 1u : 0u);
    const bool flight = mission && others == 0;
    alive_cam::Frame(base, flight && !Wanted() && g_nflown == 0);
    gpu::g_hide_hud.store((!g_show_hud || Wanted()) && flight, std::memory_order_relaxed);
    gpu::g_hud_scaling.store(flight, std::memory_order_relaxed);
    gpu::g_flight.store(flight, std::memory_order_relaxed);
    gpu::g_mission.store(mission, std::memory_order_relaxed);
    if (Wanted()) UpdateDiagnostic(base, game, mission);

    // the log: each change of the menu, and once a second while the camera is wanted
    static Menu last_menu = Menu::Closed;
    static bool last_paused = false;
    Menu menu = g_menu.load();
    if (menu != last_menu || g_paused.load() != last_paused) {
        static const char* kNames[] = {"closed", "open", "minimized", "open (camera held)"};
        LOGR("free camera: menu %s, game pause count %u (the menu's pause %s), mission %s", kNames[int(menu)],
             R32(base, game + kGamePauseCount), g_paused.load() ? "taken" : "not taken", mission ? "yes" : "no/unchecked");
        last_menu = menu;
        last_paused = g_paused.load();
    }
    static auto next_log = std::chrono::steady_clock::now();
    if (Wanted() && std::chrono::steady_clock::now() >= next_log) {
        next_log = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        LOGR("free camera: %s | camera hook calls %llu, moves %llu, view writes %llu, position %.1f %.1f %.1f",
             Diagnostic().c_str(), static_cast<unsigned long long>(g_cam_calls),
             static_cast<unsigned long long>(g_fly_calls), static_cast<unsigned long long>(g_writes), g_pos.x, g_pos.y,
             g_pos.z);
    }
}

// at 0x2D579 in a camera's drawing (0x2D410: its view, then the world), after its projection: ebp = the camera
void FreeCam_Camera(X86Context& ctx, uint8_t* base) {
    const uint32_t cam = ctx.ebp;
    const uint32_t vp = R32(base, cam + 0xE3C);
    g_cam_calls++;
    if (!vp) return;
    int32_t r[4];
    std::memcpy(r, base + vp + 0x34, 16);  // left, top, right, bottom
    const int64_t area = int64_t(r[2] - r[0]) * int64_t(r[3] - r[1]);
    if (g_nflown == 0) alive_cam::View(base, cam, vp, area);  // the alive camera's move, when not flying free
    if (g_nseen < kMaxSeen) {
        Seen& s = g_seen[g_nseen++];
        s.cam = cam;
        s.vp = vp;
        s.area = area;
        s.eye = Read(base, vp + 0x04);
        s.at = Read(base, vp + 0x10);
        s.up = Read(base, vp + 0x1C);
    }
    int i = 0;
    while (i < g_nflown && !(g_flown[i].cam == cam && g_flown[i].vp == vp)) i++;
    if (i == g_nflown) return;

    const bool fly = Wanted() && g_paused.load();
    if (!fly) {  // this view back where the game had it
        Write(base, vp + 0x04, g_flown[i].eye);
        Write(base, vp + 0x10, g_flown[i].at);
        Write(base, vp + 0x1C, g_flown[i].up);
        g_flown[i] = g_flown[--g_nflown];
        if (g_nflown == 0) {
            g_flying = false;
            g_look_held = false;
        }
        return;
    }
    if (!g_moved_this_frame) {
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        float dt = float(double(now.QuadPart - g_last.QuadPart) / double(freq.QuadPart));
        g_last = now;
        Fly(std::clamp(dt, 0.0f, 0.1f));
        g_moved_this_frame = true;
        g_fly_calls++;
    }
    g_flying = true;
    g_writes++;
    Write(base, vp + 0x04, g_pos);
    Write(base, vp + 0x10, g_pos + g_fwd);
    Write(base, vp + 0x1C, g_up);
}
