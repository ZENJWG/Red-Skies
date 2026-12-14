#pragma once
// Adds Red Skies to Steam as a non-Steam game: an entry in each Steam account's userdata\<id>\config\shortcuts.vdf
// (Steam's binary key-value format), naming this RedSkies.exe, its folder and its icon. Steam reads the file when it
// starts and writes it back while it runs, so the entry is only added while Steam is closed.
#include <string>

namespace steam_shortcut {

enum class State {
    Unknown,       // not looked at yet
    NoSteam,       // Steam is not installed (no SteamPath in the registry), or it has no account yet
    Missing,       // Steam is there and closed; this exe is not in it
    Present,       // this exe is already a non-Steam game in Steam
    SteamRunning,  // Steam is open: close it first
    Failed,        // a shortcuts.vdf could not be read or written (its name in Detail())
};

// looks again (cheap: the registry and the shortcuts files); the launcher calls it when its row is shown
State Check();
// adds this exe to every Steam account on the PC that lacks it; returns the state after
State Add();
// a line for the launcher: what happened or what to do
const std::string& Detail();

}  // namespace steam_shortcut
