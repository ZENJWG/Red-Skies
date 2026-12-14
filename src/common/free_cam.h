#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "kbm.h"

namespace input {
struct Pad;
}

// The in-game menu's view of the game: the game paused while the menu is up, its HUD shown or hidden, and a free
// camera (noclip) that flies away from the plane while the game is paused (src/common/free_cam.cpp)
namespace free_cam {

// settings.toml
extern bool g_show_hud;        // show_hud: the game's HUD while a mission is played
extern bool g_pause_menu;      // pause_in_menu: the game paused while the in-game menu is up (open or minimized)
extern uint32_t g_speed;       // free_cam_speed: metres per second
extern uint32_t g_look;        // free_cam_look: look sensitivity, percent
extern bool g_invert;          // free_cam_invert: up and down looks the other way
extern uint32_t g_pad_layout;  // free_cam_pad: 0 the left stick moves and the right looks, 1 the other way round
extern bool g_mouse_always;    // free_cam_mouse_always: with the menu minimized the mouse looks without a key held

// the in-game menu's state, set by the menu each frame (render thread)
enum class Menu { Closed, Open, Minimized };
void SetMenu(Menu m);
// the menu open, the cursor off its panel: the look key may turn the camera with the mouse
void SetMouseOffPanel(bool off);

// the free camera: wanted while the menu is minimized, flies once the game is paused for it
bool Wanted();
bool Paused();  // the game is paused by the menu
bool Flying();  // the camera is the free camera's
bool LookHeld();  // the mouse is turning the camera: the menu hides the cursor
const char* Status();  // for the menu: why the free camera isn't flying, or null
std::string Diagnostic();  // what the free camera sees of the game (pause, views, keys), for the menu while it is on

// the free camera's keys and mouse buttons, on its bindings page; [free_camera] in settings.toml
std::vector<kbm::Action>& Actions();
void ResetBindings();
void Load(const void* table);
void Save(void* table);

// each polled controller, before anything is added or taken away (the game's thread)
void Pad(int port, const input::Pad& pad);
// raw mouse motion (the window's thread)
void MouseMotion(int dx, int dy);
// the mouse wheel, in WHEEL_DELTA steps (120 a notch; the window's thread): the flying camera's speed up or down
void MouseWheel(int delta);

}  // namespace free_cam
