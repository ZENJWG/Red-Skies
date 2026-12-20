// RecompLauncher's achievements (docs: github.com/elripalda/RecompAchievements, docs/adding-it.md and docs/SPEC.md).
//
// Red Skies uses an events list: the list lives on RecompLauncher's side (the developer hub, Achievements), each
// achievement naming an event, and the game fires the names with rl_ach_event. The events come from the game's
// variable manager: every variable write goes through setVar (0x43890, hooked for the cheats in cheats.cpp), and the
// story's progress, the planes found (g_PF_*), the money (g_Player0Score) and the upgrade tokens are variables.
//
// Finding which variables mark what: logs\game_vars.log gets every change of a variable's value, with the time, the
// caller and "load" for the variable manager's own writes (the profile's and the records' loaders, defaults and
// carry-over copies, 0x43000-0x45000), which are what a loaded save already had rather than something just done.
//
// Cheats make every later unlock Casual (rl_ach_casual): the launcher keeps them but never Ranks them.
//
// The popup is the game's own, in the in-game menu's look (launcher.cpp: crimson panel, brass borders, Georgia): the
// library reports events without a callback, so the game knows the achievement from kList. It shows once per PC
// (achievements.txt beside the exe lists the ones shown), only when RecompLauncher started the game (or Test Mode,
// RL_ACH_TEST), since otherwise nothing records the unlock. --achievement-test shows three sample popups.
#include "achievements.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <imgui.h>

#include "app/app.h"
#include "cheats.h"
#include "campaign.h"
#include "core/log.h"
#include "launcher.h"
#include "rl_achievements.h"

namespace {
constexpr const char* kGameId = "red-skies";  // recomplauncher.com/game/red-skies
constexpr int kMaxLines = 100000;             // the variable log stops there (a run of hours)

// the list, as on RecompLauncher (docs/achievements.json is the same list in its format, for the List Builder): the
// event the game fires and what the popup shows. What each one reads is in Check below
struct Def {
    const char* event;
    const char* title;
    const char* description;
    int points;
};
constexpr Def kList[] = {
    // the story: each chapter's last mission sets its variable to 2 (0 locked, 1 open, 2 done); the final mission
    // sets g_unlockdifficulty to 1 (the hardest difficulty) and then clears the campaign for another run
    {"sea_haven_done", "Hangover Cured", "Finish the Sea Haven chapter.", 10},
    {"arixo_done", "Desert Justice", "Finish the Arixo chapter.", 10},
    {"chicago_done", "The Windy City Holds", "Finish the Chicago chapter.", 25},
    {"lost_city_done", "Out of the Lost City", "Finish the Lost City chapter.", 25},
    {"campaign_done", "High Road to Revenge", "Finish the campaign.", 50},
    {"campaign_hard", "No Easy Way Out", "Finish the campaign on Hard or harder.", 50},
    {"campaign_hardest", "Ace of the Skies", "Finish the campaign on the hardest difficulty.", 50},
    // the hidden upgrades of each free-flight area (g_<area>_UPGRADE1-10, Lost City 1-8)
    {"sea_haven_secrets", "Sea Haven Scavenger", "Find all 10 hidden upgrades in Sea Haven.", 10},
    {"arixo_secrets", "Desert Prospector", "Find all 10 hidden upgrades in Arixo.", 10},
    {"chicago_secrets", "Back-Alley Treasures", "Find all 10 hidden upgrades in Chicago.", 10},
    {"lost_city_secrets", "Lost Relics", "Find all 8 hidden upgrades in the Lost City.", 10},
    {"all_secrets", "Nothing Left Behind", "Find all 38 hidden upgrades.", 50},
    // the planes: g_PF_<plane> 1 found, 2 upgraded
    {"all_planes", "Full Hangar", "Get all 10 planes.", 25},
    {"planes_upgraded_5", "Grease Monkey", "Upgrade 5 planes.", 25},
    {"all_planes_upgraded", "Master Mechanic", "Upgrade all 10 planes.", 50},
    // the side jobs (each sets its own flag)
    {"jobs_5", "Odd Jobs", "Finish 5 different side jobs.", 10},
    {"jobs_15", "Soldier of Fortune", "Finish 15 different side jobs.", 25},
    {"jobs_all", "Freelancer", "Finish all 19 side jobs.", 50},
    // the aces the mission summary counts (g_TotalAces, of 200)
    {"aces_25", "Ace Pilot", "Earn 25 aces.", 10},
    {"aces_100", "Flying Ace", "Earn 100 aces.", 25},
    {"aces_200", "Ace of Aces", "Earn all 200 aces.", 50},
    // the rest
    {"race_records", "Record Breaker", "Beat the standing times in both Sea Haven races.", 25},
    {"money_25k", "Fortune Hunter", "Have 25,000 at once.", 25},
    {"completionist", "Completionist", "Earn every other Red Skies achievement.", 50},
};

const Def* Find(const char* event) {
    for (const Def& d : kList)
        if (std::strcmp(d.event, event) == 0) return &d;
    return nullptr;
}

std::mutex g_lock;
FILE* g_vars = nullptr;
bool g_vars_failed = false;
int g_lines = 0;
std::unordered_map<std::string, std::string> g_values;  // each variable's last value, by its lower-case name
std::chrono::steady_clock::time_point g_start = std::chrono::steady_clock::now();
bool g_casual = false;
bool g_popups = false;   // RecompLauncher started the game, or Test Mode: unlocks are recorded, so they pop up
bool g_test = false;     // --achievement-test: sample popups
std::set<std::string> g_shown;  // achievements.txt: the events this PC has unlocked (each pops up once)
std::set<std::string> g_fired;  // the events sent to RecompLauncher this run

struct Toast {
    std::string title, description;
    int points;
    double start = -1;  // ImGui time it first showed (-1 waiting)
};
std::deque<Toast> g_toasts;

std::filesystem::path ShownFile() { return app::ExeDir() / "achievements.txt"; }

// a guest string as printable text, at most n characters
std::string Text(const uint8_t* s, size_t n) {
    std::string out;
    if (!s) return out;
    for (size_t i = 0; i < n && s[i]; i++) out += (s[i] >= 32 && s[i] < 127) ? char(s[i]) : '?';
    return out;
}

// the variable manager's own writes (the profile's loader, defaults, carry-over) and the records' loader (0x7A1C0):
// what a save already had, not something just done
bool Loader(uint32_t caller) {
    return (caller >= 0x43000 && caller < 0x45000) || (caller >= 0x7A000 && caller < 0x7A400);
}

void OpenVars() {
    if (g_vars || g_vars_failed || !logx::Enabled()) return;  // Diagnostics and logs off: no game_vars.log
    std::error_code ec;
    std::filesystem::path dir = app::ExeDir() / "logs";
    std::filesystem::create_directories(dir, ec);
    g_vars = _wfopen((dir / "game_vars.log").c_str(), L"w");
    if (!g_vars) {
        g_vars_failed = true;
        LOGR("Achievements: couldn't write logs\\game_vars.log");
        return;
    }
    std::fprintf(g_vars, "# Red Skies %s: game variable changes (seconds, set or load, caller, name = old -> new)\n",
                 app::kGame.version ? app::kGame.version : "");
}

bool Flag(const wchar_t* flag) { return std::wcsstr(GetCommandLineW(), flag) != nullptr; }

// ---- the popup, in the in-game menu's look (launcher.cpp's colours) ----
const ImU32 kWhite = IM_COL32(246, 234, 206, 255);
const ImU32 kGrey = IM_COL32(184, 162, 128, 255);
const ImU32 kGold = IM_COL32(222, 178, 96, 255);
const ImU32 kGoldDim = IM_COL32(150, 112, 58, 255);
const ImU32 kShadow = IM_COL32(0, 0, 0, 170);

ImU32 Fade(ImU32 c, float a) {
    uint32_t alpha = (c >> IM_COL32_A_SHIFT) & 0xFF;
    return (c & ~IM_COL32_A_MASK) | (uint32_t(alpha * std::clamp(a, 0.0f, 1.0f)) << IM_COL32_A_SHIFT);
}

// letter-spaced capitals from x
float Spaced(ImDrawList* dl, ImFont* f, float size, float x, float y, ImU32 col, const char* text, float gap) {
    for (const char* c = text; *c; c++) {
        dl->AddText(f, size, ImVec2(x, y), col, c, c + 1);
        x += f->CalcTextSizeA(size, FLT_MAX, 0, c, c + 1).x + gap;
    }
    return x;
}
float SpacedWidth(ImFont* f, float size, const char* text, float gap) {
    float w = 0;
    for (const char* c = text; *c; c++) w += f->CalcTextSizeA(size, FLT_MAX, 0, c, c + 1).x + gap;
    return w - gap;
}

constexpr double kIn = 0.35, kHold = 6.0, kOut = 0.6;

void DrawToast(Toast& t) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = static_cast<ImFont*>(launcher::OverlayFont());
    ImFont* title = static_cast<ImFont*>(launcher::OverlayTitleFont());
    if (!font) font = ImGui::GetFont();
    if (!title) title = font;
    float s = std::max(1.0f, launcher::OverlayScale()), fs = 19.0f * s, th = std::max(1.0f, s);
    double now = ImGui::GetTime();
    if (t.start < 0) t.start = now;
    double age = now - t.start;
    float in = float(std::clamp(age / kIn, 0.0, 1.0)), out = float(std::clamp((age - kIn - kHold) / kOut, 0.0, 1.0));
    float ease = 1 - (1 - in) * (1 - in) * (1 - in);  // ease out
    float a = 1 - out;

    // size: the medallion, then the text column, the description wrapped to at most the column
    float med = fs * 2.0f;  // its radius
    float col = fs * 20.0f, pad = fs * 0.9f;
    float title_size = fs * 1.2f;
    ImVec2 ds = font->CalcTextSizeA(fs * 0.9f, FLT_MAX, col, t.description.c_str());
    float h = std::max(med * 2 + pad * 1.2f, pad + fs * 0.75f + fs * 0.5f + title_size * 1.15f + ds.y + pad);
    float w = pad + med * 2 + pad + col + pad;
    float m = fs * 1.4f;  // the margin from the screen's edges
    float x0 = std::floor(io.DisplaySize.x - m - w + (1 - ease) * (w + m + fs));
    float y0 = std::floor(io.DisplaySize.y - m - h);
    ImVec2 p0(x0, y0), p1(x0 + w, y0 + h);

    // the panel: drop shadow, crimson gradient, brass border and an inner line that glows, as the menu's buttons
    float glow = 0.5f + 0.5f * std::sin(float(age) * 3.0f);
    dl->AddRectFilled(ImVec2(p0.x + fs * 0.2f, p0.y + fs * 0.25f), ImVec2(p1.x + fs * 0.2f, p1.y + fs * 0.25f),
                      Fade(kShadow, a), fs * 0.2f);
    ImU32 top = Fade(IM_COL32(120, 26, 18, 240), a), bot = Fade(IM_COL32(40, 10, 7, 240), a);
    dl->AddRectFilledMultiColor(p0, p1, top, top, bot, bot);
    dl->AddRectFilled(p0, ImVec2(p0.x + std::max(2.0f, fs * 0.18f), p1.y), Fade(kGold, a));  // the brass edge
    dl->AddRect(p0, p1, Fade(kGold, a), 0, 0, th * 2);
    dl->AddRect(ImVec2(p0.x + fs * 0.22f, p0.y + fs * 0.22f), ImVec2(p1.x - fs * 0.22f, p1.y - fs * 0.22f),
                Fade(IM_COL32(222, 178, 96, int(60 + 70 * glow)), a), 0, 0, th);
    // a flash across it as it lands
    if (age < kIn + 0.5) {
        float f = float((age - kIn * 0.5) / 0.6);
        if (f > 0 && f < 1) {
            float fx = p0.x + (w + fs * 6) * f - fs * 3;
            ImU32 c0 = IM_COL32(255, 220, 160, 0), c1 = IM_COL32(255, 220, 160, 60);
            dl->PushClipRect(p0, p1, true);
            dl->AddRectFilledMultiColor(ImVec2(fx - fs * 3, p0.y), ImVec2(fx, p1.y), c0, c1, c1, c0);
            dl->AddRectFilledMultiColor(ImVec2(fx, p0.y), ImVec2(fx + fs * 3, p1.y), c1, c0, c0, c1);
            dl->PopClipRect();
        }
    }

    // the medallion: brass rings round a dark crimson disc, the points in it, a wing of three lines either side
    ImVec2 c(p0.x + pad + med, (p0.y + p1.y) / 2);
    dl->AddCircleFilled(ImVec2(c.x + fs * 0.1f, c.y + fs * 0.12f), med, Fade(kShadow, a), 40);
    dl->AddCircleFilled(c, med, Fade(IM_COL32(70, 14, 10, 255), a), 40);
    dl->AddCircle(c, med, Fade(kGold, a), 40, th * 2.5f);
    dl->AddCircle(c, med * 0.82f, Fade(kGoldDim, a), 40, th);
    for (int k = 0; k < 8; k++) {  // studs round the ring
        float ang = k * 3.14159265f / 4 + 3.14159265f / 8;
        dl->AddCircleFilled(ImVec2(c.x + std::cos(ang) * med * 0.91f, c.y + std::sin(ang) * med * 0.91f),
                            std::max(1.5f, fs * 0.09f), Fade(kGold, a));
    }
    std::string pts = std::to_string(t.points);
    float ps = fs * (t.points >= 100 ? 1.25f : 1.55f);
    ImVec2 pz = title->CalcTextSizeA(ps, FLT_MAX, 0, pts.c_str());
    ImVec2 pp(c.x - pz.x / 2, c.y - pz.y / 2 - fs * 0.25f);
    dl->AddText(title, ps, ImVec2(pp.x + fs * 0.06f, pp.y + fs * 0.08f), Fade(kShadow, a), pts.c_str());
    dl->AddText(title, ps, pp, Fade(kGold, a), pts.c_str());
    float lw = SpacedWidth(font, fs * 0.62f, "PTS", fs * 0.12f);
    Spaced(dl, font, fs * 0.62f, c.x - lw / 2, pp.y + pz.y - fs * 0.1f, Fade(kGrey, a), "PTS", fs * 0.12f);

    // the text: ACHIEVEMENT UNLOCKED spaced in brass with a diamond, the title in Georgia bold, the description
    float tx = c.x + med + pad, ty = p0.y + pad * 0.85f;
    float d = fs * 0.26f;
    ImVec2 dc(tx + d, ty + fs * 0.38f);
    dl->AddQuadFilled(ImVec2(dc.x, dc.y - d), ImVec2(dc.x + d, dc.y), ImVec2(dc.x, dc.y + d), ImVec2(dc.x - d, dc.y),
                      Fade(kGold, a));
    float hx = Spaced(dl, font, fs * 0.75f, tx + d * 2 + fs * 0.45f, ty, Fade(kGold, a), "ACHIEVEMENT UNLOCKED", fs * 0.16f);
    dl->AddLine(ImVec2(hx + fs * 0.4f, dc.y), ImVec2(p1.x - pad, dc.y), Fade(kGoldDim, a), th);
    ty += fs * 0.75f + fs * 0.5f;
    dl->AddText(title, title_size, ImVec2(tx + fs * 0.06f, ty + fs * 0.07f), Fade(kShadow, a), t.title.c_str());
    dl->AddText(title, title_size, ImVec2(tx, ty), Fade(kWhite, a), t.title.c_str());
    ty += title_size * 1.15f;
    dl->AddText(font, fs * 0.9f, ImVec2(tx, ty), Fade(kGrey, a), t.description.c_str(), nullptr, col);
}

void Queue(const std::string& title, const std::string& description, int points) {
    g_toasts.push_back(Toast{title, description, points});
}

// ---- what unlocks what, from the game's variables (g_values: lower-case names, as the save and the scripts set them) ----
struct Hit {
    const char* event;
    bool live;  // just done (false: a loaded save already had it)
};

double Real(const std::string& key) {
    auto it = g_values.find(key);
    return it == g_values.end() ? 0 : std::atof(it->second.c_str());
}
int Num(const std::string& key) { return int(Real(key)); }
int CountAtLeast(std::initializer_list<const char*> keys, int least) {
    int n = 0;
    for (const char* k : keys) n += Num(k) >= least;
    return n;
}
int Upgrades(const char* area, int count) {  // g_<area>_upgrade1..count picked up
    int n = 0;
    for (int i = 1; i <= count; i++) n += Num(std::string("g_") + area + "_upgrade" + std::to_string(i)) >= 1;
    return n;
}

constexpr std::initializer_list<const char*> kPlanes = {
    "g_pf_bandito", "g_pf_biplane", "g_pf_brigand", "g_pf_desertfox", "g_pf_devastator",
    "g_pf_doppleganger", "g_pf_gangster", "g_pf_minigyro", "g_pf_piranha", "g_pf_seaplane"};
// each side job's own flag (spellings as the scripts write them): Sea Haven's, Arixo's races, Chicago's, the Lost City's
constexpr std::initializer_list<const char*> kJobs = {
    "g_aagun01_done", "g_aagun02complete", "g_boat_done", "g_fueltanks_compleate", "g_race01compleate",
    "g_rescue01compleate", "g_sh_race_win", "g_ax_v_race_count", "g_ch_aaguncomplete", "g_ch_destroycomplete",
    "g_ch_deliverycomplete", "g_ch_huntcomplete", "g_ch_racescomplete", "g_lc1_depotdone", "g_lc1_dsdone",
    "g_lc1_stratdone", "g_lc2_huntdone", "g_lc2_racedone", "g_lc2_shootdone"};

// a variable changed (caller holds g_lock): every achievement it may complete
void Check(const std::string& key, const std::string& v, bool live, std::vector<Hit>& out) {
    auto hit = [&](const char* e, bool ok) {
        if (ok) out.push_back({e, live});
    };
    if (key == "g_unlockdifficulty" && Num(key) >= 1) {  // the final mission, or a save that had it
        hit("campaign_done", true);
        int difficulty = Num("g_difficultylevel");  // 0 easy, 1 average, 2 hard, 3 the hardest (unlocked by this)
        hit("campaign_hard", live && difficulty >= 2);
        hit("campaign_hardest", live && difficulty >= 3);
    }
    if (key.rfind("g_", 0) != 0) return;
    hit("sea_haven_done", Num("g_sh_boss") >= 2);
    hit("arixo_done", Num("g_ax_boss") >= 2);
    hit("chicago_done", Num("g_ch_boss") >= 2);
    hit("lost_city_done", Num("g_lc_gauntlet2") >= 2);
    int sh = Upgrades("sh", 10), ax = Upgrades("ax", 10), ch = Upgrades("ch", 10), lc = Upgrades("lc", 8);
    hit("sea_haven_secrets", sh == 10);
    hit("arixo_secrets", ax == 10);
    hit("chicago_secrets", ch == 10);
    hit("lost_city_secrets", lc == 8);
    hit("all_secrets", sh + ax + ch + lc == 38);
    hit("all_planes", CountAtLeast(kPlanes, 1) == int(kPlanes.size()));
    int upgraded = CountAtLeast(kPlanes, 2);
    hit("planes_upgraded_5", upgraded >= 5);
    hit("all_planes_upgraded", upgraded == int(kPlanes.size()));
    int jobs = CountAtLeast(kJobs, 1);
    hit("jobs_5", jobs >= 5);
    hit("jobs_15", jobs >= 15);
    hit("jobs_all", jobs == int(kJobs.size()));
    int aces = Num("g_totalaces");
    hit("aces_25", aces >= 25);
    hit("aces_100", aces >= 100);
    hit("aces_200", aces >= 200);
    double r1 = Real("g_shactrace01besttime"), r2 = Real("g_shactrace02besttime");  // the times to beat: 120, 90
    hit("race_records", r1 > 0 && r1 < 120 && r2 > 0 && r2 < 90);
    hit("money_25k", Num("g_player0score") >= 25000);
}

// an achievement is earned: to RecompLauncher (as just done, or as one a save already had), recorded on this PC,
// and the first time here, when just done, the popup
void Fire(const char* event, bool live) {
    const Def* d = Find(event);
    bool popup = false;
    {
        std::lock_guard<std::mutex> hold(g_lock);
        if (!g_fired.insert(event).second) return;  // once a run
        if (!g_popups) {  // nothing records it: only the log says
            LOGR("Achievements: would unlock %s (%s%s), but RecompLauncher didn't start the game", d ? d->title : event,
                 event, live ? "" : ", from the save");
            return;
        }
        bool added = g_shown.insert(event).second;
        popup = live && added;
        if (added) {
            if (FILE* f = _wfopen(ShownFile().c_str(), L"a")) {
                std::fprintf(f, "%s\n", event);
                std::fclose(f);
            }
        }
        if (popup) Queue(d ? d->title : event, d ? d->description : "", d ? d->points : 0);
    }
    if (live) rl_ach_event(event);
    else rl_ach_event_earlier(event);
    LOGR("Achievements: %s (%s)%s", d ? d->title : event, event, live ? "" : ", from the save");
    bool all = true;
    {
        std::lock_guard<std::mutex> hold(g_lock);
        for (const Def& x : kList)
            if (std::strcmp(x.event, "completionist") != 0 && !g_shown.count(x.event)) all = false;
    }
    if (all) Fire("completionist", live);
}
}  // namespace

namespace achievements {
void Init() {
    rl_ach_set_info(kGameId, app::kGame.version ? app::kGame.version : "");
    int connected = rl_ach_init("", nullptr, nullptr);  // events only: no memory rules
    const char* session = std::getenv("RL_SESSION");
    const char* test = std::getenv("RL_ACH_TEST");
    g_popups = (session && *session) || (test && *test && std::strcmp(test, "0") != 0);
    g_test = Flag(L"--achievement-test");
    std::ifstream in(ShownFile());
    for (std::string line; std::getline(in, line);)
        if (!line.empty() && line[0] != '#') g_shown.insert(line);
    LOGR("Achievements: %s%s", connected ? "connected to RecompLauncher" : g_popups ? "Test Mode or waiting for RecompLauncher" : "not started by RecompLauncher (off)",
         g_test ? ", sample popups (--achievement-test)" : "");
}

void Frame() {
    if (!g_casual && (cheats::g_health || cheats::g_ammo || cheats::g_boost || cheats::g_planes || cheats::g_money ||
                      cheats::g_tokens || campaign::Used())) {
        g_casual = true;
        rl_ach_casual("cheats");
        LOGR("Achievements: a cheat is on, so unlocks from now on are Casual");
    }
    rl_ach_frame();
}

void Draw() {
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_test) {  // three samples a few seconds in, one after another
        static double at = -1;
        if (at < 0) at = ImGui::GetTime() + 3;
        if (ImGui::GetTime() >= at) {
            g_test = false;
            for (const char* e : {"chicago_done", "all_planes", "campaign_done"})
                if (const Def* d = Find(e)) Queue(d->title, d->description, d->points);
        }
    }
    if (g_toasts.empty()) return;
    Toast& t = g_toasts.front();
    DrawToast(t);
    if (ImGui::GetTime() - t.start > kIn + kHold + kOut) g_toasts.pop_front();
}

void Unlock(const char* event) { Fire(event, true); }

void GameVar(const uint8_t* name, const uint8_t* value, uint32_t caller) {
    if (!name) return;
    std::string n = Text(name, 96), v = Text(value, 96);
    std::string key = n;
    for (char& c : key)
        if (c >= 'A' && c <= 'Z') c += 32;  // the game's variables ignore case
    bool live = !Loader(caller);
    std::vector<Hit> hits;
    {
        std::lock_guard<std::mutex> hold(g_lock);
        auto it = g_values.find(key);
        bool changed = it == g_values.end() || it->second != v;
        std::string old = it != g_values.end() ? it->second : "(none)";
        g_values[key] = v;
        // the final mission writes g_unlockdifficulty 1 again on every finish, so that one counts unchanged too
        if (changed || key == "g_unlockdifficulty") Check(key, v, live, hits);
        if (changed && g_lines < kMaxLines) {
            OpenVars();
            if (g_vars && logx::Enabled()) {
                double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
                std::fprintf(g_vars, "%9.2f %s %08X %s = %s -> %s\n", t, live ? "set " : "load", caller, n.c_str(),
                             old.c_str(), v.c_str());
                if (++g_lines == kMaxLines) std::fprintf(g_vars, "# stopped after %d lines\n", kMaxLines);
                std::fflush(g_vars);
            }
        }
    }
    for (const Hit& h : hits) Fire(h.event, h.live);
}
}  // namespace achievements
