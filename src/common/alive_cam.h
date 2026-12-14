#pragma once
// The alive camera: the flight's camera answers what the plane does and what happens to it (src/common/alive_cam.cpp)
#include <cstdint>

namespace input {
struct Pad;
}

namespace alive_cam {

extern bool g_on;          // alive_camera: on or off
extern uint32_t g_motion;  // alive_camera_motion: turns, pitch, speed and drift, percent (0 to 200)
extern uint32_t g_shake;   // alive_camera_shake: guns, hits, boost and crashes, percent (0 to 200)

bool Enabled();
// each game frame, before its views are drawn: flight = a mission is flown, nothing has paused it, no free camera
void Frame(uint8_t* base, bool flight);
// each camera's view as the game set it (eye, target and up at vp+4, +0x10, +0x1C), before its look-at is built;
// area = its viewport's size in pixels of the 640x480 screen
void View(uint8_t* base, uint32_t cam, uint32_t vp, int64_t area);
void Pad(int port, const input::Pad& pad);              // each polled pad, as the game gets it
void Rumble(int port, uint16_t left, uint16_t right);  // each rumble the game sets, before anything changes it

}  // namespace alive_cam
