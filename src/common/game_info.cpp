#include "app/app.h"
#include "achievements.h"
#include "alive_cam.h"
#include "gpu/backend.h"
#include "game_dump.h"
#include "cheats.h"
#include "feedback.h"
#include "fps_overlay.h"
#include "frame_rate.h"
#include "free_cam.h"
#include "kbm.h"
#include "launcher.h"
#include "speakers.h"
#include "aircraft.h"
#include "level_wind.h"
#include "widescreen.h"

#include <cstdlib>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")

namespace {
// --game <path> or --game=<path>: the game for this run (a disc image, or the folder with default.xbe), for
// launchers and shortcuts. It takes game_path's place; without it nothing changes.
void GameArgument() {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return;
    std::wstring path;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--game" && i + 1 < argc) path = argv[++i];
        else if (a.rfind(L"--game=", 0) == 0) path = a.substr(7);
    }
    LocalFree(argv);
    if (path.empty()) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), int(path.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, path.c_str(), int(path.size()), utf8.data(), n, nullptr, nullptr);
    app::Get().game_path = utf8;
}

// the launcher first, which may change any setting; then what depends on the settings
void Startup() {
    GameArgument();
    if (game_dump::Wanted()) std::exit(game_dump::Run());  // the dump step (or RecompLauncher's setup) alone, no game
    if (launcher::Wanted() && !launcher::Run()) std::exit(0);
    achievements::Init();  // RecompLauncher's achievements, when it started the game
    game_dump::InstallTextureReader();
    frame_rate::Init();
    speakers::Init();  // radio lines' subtitles under the unit that says them
    aircraft::Init();  // the planes for the contrails
    level_wind::Init();  // the level's Weather entity for the grass' wind
    // the plane shadow drawn into the 256x256 shadow map (docs/MODERN_RENDERER.md): ray traced shadows replace it
    gpu::g_rt_replaced_programs = {0x13B2B39CA78BD041ull};
    // the sky dome and its second part, the first two draws of a frame (docs/MODERN_RENDERER.md, Phase 4)
    gpu::g_sky_programs = {0x162F75947F17F05Full};
    // the sea: the far sea plane and the near water's detail layer (docs/MODERN_RENDERER.md, Phase 3c)
    gpu::g_water_programs = {0x0CF9C60C8E58BBF7ull, 0x92E7D8E443E0C1E7ull};
}

// window messages: the FPS overlay's key and the cheat keys first, then the mouse
bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    if (launcher::OverlayMessage(msg, wp, lp)) {
        *result = 0;
        return true;
    }
    return fps_overlay::Message(hwnd, msg, wp, lp, result) || cheats::Message(hwnd, msg, wp, lp, result) ||
           kbm::Message(hwnd, msg, wp, lp, result);
}

// each polled pad: keyboard and mouse added to their player, then the trigger rumble reads what is held
void Pad(int port, input::Pad& pad) {
    free_cam::Pad(port, pad);  // the controller as it is, for the free camera
    kbm::Pad(port, pad);
    launcher::OverlayPad(pad);  // nothing reaches the game while the in-game settings are up
    feedback::Pad(port, pad);
    alive_cam::Pad(port, pad);  // the buttons held, to tell guns, secondary and boost from hits in the rumble
}

// each frame's ImGui: the cursor rule, then the FPS overlay
void Ui(double fps) {
    achievements::Frame();
    kbm::Ui();
    launcher::DrawOverlay();
    gpu::g_clean_view = free_cam::Wanted();
    if (gpu::g_clean_view) return;
    fps_overlay::Draw(fps);
    achievements::Draw();     // the achievement popup, over everything
}

// the key bindings: the plane's, then the free camera's
void LoadMore(const void* table) {
    kbm::Load(table);
    free_cam::Load(table);
}
void SaveMore(void* table) {
    kbm::Save(table);
    free_cam::Save(table);
}

// each rumble the game sets: none while the keyboard and mouse are in use, else the stronger crashes and triggers
void Rumble(int port, uint16_t& left, uint16_t& right) {
    alive_cam::Rumble(port, left, right);  // the alive camera feels it even with the keyboard and mouse
    if (kbm::MuteRumble(port)) {
        left = right = 0;
        return;
    }
    feedback::Rumble(port, left, right);
}
}  // namespace

// what the runtime asks of the game; strings must be set, hooks may stay null
const app::GameInfo app::kGame = {
    .title = L"Red Skies",                // window and splash
    .short_title = L"Red Skies",          // message boxes
    .name = L"RedSkies",              // window classes, crash dumps, handover event
    .log = "crimsonskies",                // log file prefix
    .settings = "settings.toml",          // settings file beside the exe
    .splash = L"splash",                  // optional splash.png or splash.bmp beside the exe
    .missing = L"Put the game in the assets folder: its disc image (.iso), or default.xbe with its folders beside it.",
    .images = {{"default.xbe", "RedSkies"}},  // each recompiled xbe and its exe, for title launches
    .options = {{"show_fps", &fps_overlay::g_show, nullptr},  // F2 toggles it in game
                {"camera_sway", nullptr, &frame_rate::g_sway},  // turbulence sway of the camera, percent
                {"alive_camera", &alive_cam::g_on, nullptr},             // the camera answers turns, guns, hits, boost
                {"alive_camera_motion", nullptr, &alive_cam::g_motion},  // its turns, speed and drift, percent
                {"alive_camera_shake", nullptr, &alive_cam::g_shake},    // its guns, hits and crashes, percent
                {"launcher", &launcher::g_show, nullptr},     // the pre-game launcher
                {"impulse_triggers", &feedback::g_triggers, nullptr},  // trigger motors follow the game's rumble
                {"crash_rumble", &feedback::g_crash, nullptr},         // collisions held and faded
                {"fov", nullptr, &widescreen::g_fov},
                {"input_device", nullptr, &kbm::g_device},        // 0 auto, 1 controller, 2 keyboard and mouse
                {"mouse_mode", nullptr, &kbm::g_mouse_mode},      // 0 off, 1 left stick, 2 right stick
                {"mouse_sensitivity", nullptr, &kbm::g_mouse},    // percent
                {"mouse_pitch", &kbm::g_mouse_pitch, nullptr},    // the mouse pitches as well as turns
                {"keyboard_player", nullptr, &kbm::g_player},     // 1-4: the player the keyboard and mouse fly as, 2-4 for local multiplayer
                {"cheat_health", &cheats::g_health, nullptr},     // the game's god cheat at every spawn
                {"cheat_ammo", &cheats::g_ammo, nullptr},         // secondary weapons stay full
                {"cheat_boost", &cheats::g_boost, nullptr},       // boost never runs out
                {"cheat_planes", &cheats::g_planes, nullptr},     // every plane unlocked (not saved)
                {"cheat_money", &cheats::g_money, nullptr},       // 999,999 money, spending costs nothing (not saved)
                {"cheat_tokens", &cheats::g_tokens, nullptr},     // 999 upgrade tokens, upgrades cost none (not saved)
                {"cheat_keys", &cheats::g_keys, nullptr},         // F5-F10 toggle the cheats in game
                {"show_hud", &free_cam::g_show_hud, nullptr},     // the game's HUD in missions
                {"pause_in_menu", &free_cam::g_pause_menu, nullptr},  // the game paused while the in-game menu is up
                {"free_cam_speed", nullptr, &free_cam::g_speed},  // the free camera's speed, metres a second
                {"free_cam_look", nullptr, &free_cam::g_look},    // its look sensitivity, percent
                {"free_cam_invert", &free_cam::g_invert, nullptr},  // up and down looks the other way
                {"free_cam_pad", nullptr, &free_cam::g_pad_layout},  // 0 left stick moves, 1 left stick looks
                {"free_cam_mouse_always", &free_cam::g_mouse_always, nullptr}},  // minimized: the mouse always looks
    .load = LoadMore,                     // reads more from the settings file's toml::table
    .save = SaveMore,                     // writes more into it
    .init = Startup,                      // after the settings load, before the window and boot
    .loaded = nullptr,                    // image in memory, before its entry point runs
    .window = launcher::OverlayFonts,     // the game window is up: the in-game settings' fonts
    .message = Message,      // window messages first; true takes one
    .ui = Ui,              // ImGui drawing each frame
    .pad = Pad,                 // changes a polled pad
    .rumble = Rumble,           // changes a rumble before it is set
    // the untouched USA retail xbe (Microsoft's section digests intact). The port was recompiled from a copy that
    // extract-xiso's default media patch had changed (one jge made a jmp in the disc check, file offset 0x1B86CF,
    // sha1 bc4a99ad...); the code is otherwise the same, at the same addresses, so the same config runs both
    .releases = {{"default.xbe", "65f5d29d6ea165fdee110790040a569ca2aa6a5f"}},
    .version = CS_VERSION,  // the log's first line
    // boot: the Microsoft Game Studios and FASA logos, then the attract movie before the start menu
    .intro_movies = {"ms_game_studios", "fasalogo", "attractmode"},
};
