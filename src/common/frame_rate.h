#pragma once
#include <cstdint>

namespace frame_rate {
extern uint32_t g_fps;  // the game's own rate, 30 (original) to 240 or 0 unlimited: the fps_cap's, taken at boot
inline constexpr uint32_t kUnlimitedGate = 1000;  // unlimited: the game's own gate lets a frame through each 1 ms
bool Unlimited();       // game_fps 0: the renderer's fps_cap alone sets the frame rate
uint32_t Fps();         // g_fps clamped to that range; kUnlimitedGate when unlimited
extern uint32_t g_sway; // the settings file's camera_sway: the camera's turbulence sway in percent, 0 to 100
void Init();            // GameInfo::init
}  // namespace frame_rate
