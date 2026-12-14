#pragma once

#include <cstdint>

// RecompLauncher's achievements through the Recomp Achievements library (vendor/rl_achievements): an events list,
// fired from the game's own variables (its story flags, money, planes). Started without RecompLauncher every call
// does nothing. Also writes logs\game_vars.log: every change of a game variable, to find the ones achievements use.
namespace achievements {
// from Startup, after the settings load: connects to RecompLauncher when it started the game
void Init();
// each frame: the launcher's messages, and casual mode once a cheat is on
void Frame();
// each frame inside the ImGui frame, after the menu: the unlock popup, in the menu's look
void Draw();
// setVar (0x43890) is called: name and value are the guest's strings (null-terminated), caller its return address
void GameVar(const uint8_t* name, const uint8_t* value, uint32_t caller);
// an achievement's event happened: tells RecompLauncher, and the first time on this PC shows the popup
void Unlock(const char* event);
}  // namespace achievements
