#pragma once
#include <cstdint>

namespace input {
struct Pad;
}

namespace launcher {

extern bool g_show;  // the settings file's launcher: show it at startup

bool Wanted();  // g_show, or --launcher / --no-launcher; never on the game's own relaunch
bool Run();     // the launcher window until the player starts (true) or quits (false); settings saved on each change

// the same settings in game, Insert opens and closes them; changes apply at once where the game allows
void OverlayFonts(void* hwnd);                                // GameInfo::window: its fonts in the game's ImGui
bool OverlayMessage(uint32_t msg, uintptr_t wp, intptr_t lp);  // window thread: true takes the message (Insert)
bool OverlayOpen();
void OverlayPad(input::Pad& p);  // each polled pad: let go while the settings are up
void DrawOverlay();              // GameInfo::ui, render thread
// the in-game menu's font (Georgia, sized for the screen) and its scale (the Windows scale or the screen's height
// over 1080, the larger): the FPS counter and the notes are drawn with them. Null before OverlayFonts
void* OverlayFont();
void* OverlayTitleFont();  // its bold title font (Georgia bold, twice the size)
float OverlayScale();

}  // namespace launcher
