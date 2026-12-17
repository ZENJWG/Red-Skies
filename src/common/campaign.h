#pragma once

#include <atomic>
#include <cstdint>

struct X86Context;

namespace campaign {
struct Mission {
    const char* region;
    const char* title;
    const char* scene;
};

// US retail campaign order, including the separate tutorial and free-flight scenes.
// Titles follow the mission scripts, since several Pandora screens reuse earlier titles.
inline constexpr Mission missions[] = {
    {"Sea Haven", "The Morning After (Tutorial)", "SH_Tutorial.scn"},
    {"Sea Haven", "A Ship Without a Captain", "SH_Scouting.scn"},
    {"Sea Haven", "Man Overboard", "SH_Seaplane.scn"},
    {"Sea Haven", "Send 'Em Packing", "SH_Seacave.scn"},
    {"Sea Haven", "A Dark Night", "SH_Boss.scn"},
    {"Arixo", "A Mine in the Desert", "AX_Scouting.scn"},
    {"Arixo", "A Desert Mirage", "AX_Maria.scn"},
    {"Arixo", "A Gift for the Navajo", "AX_Scouting2.scn"},
    {"Arixo", "Soloho and the Three Trials", "AX_Navajo.scn"},
    {"Arixo", "The Mystery of the Mine", "AX_Boss.scn"},
    {"Chicago", "A Spider to the Fly", "CH_Escape.scn"},
    {"Chicago", "Finding Brooklyn in Chicago", "CH_Scouting02.scn"},
    {"Chicago", "Jail Break", "CH_Rescue_Betty.scn"},
    {"Chicago", "Payback", "CH_Warehouse.scn"},
    {"Chicago", "The Spider Menace", "CH_Boss.scn"},
    {"Lost City", "The Lost City", "LC_Scouting.scn"},
    {"Lost City", "The Puzzle of the Sun Circle", "LC_Scouting2.scn"},
    {"Lost City", "Darkness Within", "LC_Gauntlet.scn"},
    {"Lost City", "Escape!", "LC_Gauntlet2.scn"},
    {"Finale", "The Windy City", "Final_Boss.scn"},
};

// The UI owns its selection. Only Start / Resume hands it to the game thread.
inline std::atomic<const Mission*> pending{nullptr};
bool Used();
void Frame(X86Context& ctx, uint8_t* base, uint32_t game);
}  // namespace campaign
