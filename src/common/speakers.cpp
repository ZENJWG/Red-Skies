// Where the speaker of a dialogue line is, so its subtitle floats under the plane that says it.
//
// The game plays its dialogue as plain 2D sound (the radio): the scripts' "Play dialogue <wav> with subtitle <text>"
// becomes the console command "dlg <wav> <subtitle>" (0x67AC0) and names no unit. So the speaker comes from the
// sound's name, whose last word is who says it (sh_sc1_race_006_eddie: eddie), and is looked up among the mission's
// units by name, as the console's "repair <unit>" does (0x21670):
//
// - The world is [[0x3219C8]+0x104]. Its objects, sorted by name, are a list at [world+0x8D8]: the count at
//   +0x8004 and the object pointers from +4 (the lookup at 0x823C0 binary searches them, then compares each name,
//   a char array at object+0x6C).
// - A unit's bounding box comes from its vtable's +0x7C, the box UnitEntersRegion tests (0x6EDD0 with 0xA9170:
//   min xyz, max xyz). For the units (that slot is 0x953E0) it is the unit's model at +0x118 (0x712A0): its box
//   at model+0x60, refreshed when asked, else the model's node's position at [model+0x3C]+0x68. The node's
//   position is what is used here: always current, and the place the box grows around.
//
// The player is "player0" (Nathan Zachary). The mission scripts name others by their characters (Betty, Maria);
// a speaker with no unit (Eddie's race calls, the militia) keeps the line at the bottom.
#include "speakers.h"

#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

#include "core/log.h"
#include "gpu/subtitles.h"
#include "kernel/memory.h"

namespace speakers {
namespace {

constexpr uint32_t kGame = 0x3219C8;          // the game object
constexpr uint32_t kUnitBox = 0x953E0;        // vtable +0x7C of the units: the model's box
constexpr uint32_t kRdata = 0x28E480, kRdataEnd = 0x2E3770;

bool Readable(uint32_t va, uint32_t n) { return va >= 0x10000 && mem::IsCommitted(va) && mem::IsCommitted(va + n - 1); }
bool Read32(uint32_t va, uint32_t& out) {
    if (!Readable(va, 4)) return false;
    std::memcpy(&out, mem::Base() + va, 4);
    return true;
}

// the object's name equals the text, ignoring case
bool NameIs(uint32_t obj, const std::string& want) {
    if (!Readable(obj + 0x6C, uint32_t(want.size()) + 1)) return false;
    const uint8_t* s = mem::Base() + obj + 0x6C;
    for (size_t i = 0; i < want.size(); i++)
        if (std::tolower(s[i]) != uint8_t(want[i])) return false;
    return s[want.size()] == 0;
}

// the world position of a unit object; false for an object that is not a unit
bool UnitPosition(uint32_t obj, float pos[3]) {
    uint32_t vt, slot, model, node;
    if (!Read32(obj, vt) || vt < kRdata || vt >= kRdataEnd || !Read32(vt + 0x7C, slot) || slot != kUnitBox)
        return false;
    if (!Read32(obj + 0x118, model) || !Read32(model + 0x3C, node) || !Readable(node + 0x68, 12)) return false;
    std::memcpy(pos, mem::Base() + node + 0x68, 12);
    for (int i = 0; i < 3; i++)
        if (!(pos[i] > -1e6f && pos[i] < 1e6f)) return false;
    return true;
}

// the unit named so, 0 when none
uint32_t FindUnit(const std::string& name) {
    uint32_t game, world, list, count;
    if (!Read32(kGame, game) || !Read32(game + 0x104, world) || !Read32(world + 0x8D8, list) ||
        !Read32(list + 0x8004, count) || count > 0x1FFF || !Readable(list + 4, count * 4))
        return 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t obj;
        std::memcpy(&obj, mem::Base() + list + 4 + i * 4, 4);
        if (NameIs(obj, name)) return obj;
    }
    return 0;
}

// the unit who says a sound: the key's last word, the player for Nathan
std::string SpeakerUnit(const std::string& key) {
    size_t us = key.find_last_of('_');
    std::string who = us == std::string::npos ? key : key.substr(us + 1);
    if (who.empty() || std::isdigit(uint8_t(who[0]))) return {};
    if (who == "nathan" || who == "zachary") return "player0";
    return who;
}

struct Found {
    uint32_t obj = 0;
    double next_search = 0;  // a speaker with no unit is looked for again from then
};
std::unordered_map<std::string, Found> g_found;
uint64_t g_calls = 0;

bool Locate(const std::string& key, float pos[3]) {
    std::string unit = SpeakerUnit(key);
    if (unit.empty()) return false;
    g_calls++;
    Found& f = g_found[unit];
    if (f.obj && NameIs(f.obj, unit) && UnitPosition(f.obj, pos)) return true;
    if (f.obj) f.obj = 0;  // gone: a new mission, or destroyed
    // look again at most every 60 calls (about a second of a line on screen)
    if (g_calls < f.next_search) return false;
    f.next_search = double(g_calls + 60);
    uint32_t obj = FindUnit(unit);
    if (!obj || !UnitPosition(obj, pos)) {
        LOGR("subtitles: no unit %s for %s", unit.c_str(), key.c_str());
        return false;
    }
    f.obj = obj;
    LOGR("subtitles: %s says %s, unit %08X at %.0f %.0f %.0f", unit.c_str(), key.c_str(), obj, pos[0], pos[1], pos[2]);
    return true;
}

}  // namespace

void Init() { gpu::g_speaker_locator = Locate; }

}  // namespace speakers
