#pragma once
// Subtitles and closed captions placed where the sound comes from.
//
// The lines are the subtitle pipeline's (tools: whisper-20250625\crimsonskies, cs_export.py): subtitles\
// subtitles_<lang>.txt beside the exe, one cue a line, "key  start_ms  end_ms  speaker  text". Which sound plays and
// how far into it comes from DirectSound (audio/voices.h), which knows each voice's game sound from the archive
// reads that filled its memory (audio/sound_names.h).
//
// A line from a 3D voice is drawn at its source: under the plane that says it, the speaker's name over the text. A
// source off screen puts the line on the screen's edge toward it (left, right, top or bottom) with an arrow. Voices
// with no position (the radio) are drawn under their speaker when the game can say where that is
// (g_speaker_locator), else as classic subtitles at the bottom.
//
// The text is drawn in the game's own fonts, decoded from its fonts.zip (the .bmf bitmap fonts): Gill Sans for
// the lines, Impact for the speakers' names, scaled from the console's 480 lines.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct ImDrawList;

namespace gpu {

// where in the world the speaker of a sound is, for a line whose voice has no 3D position (the radio): the sound's
// key (its file name, lower case, no language suffix: sh_sc1_race_006_eddie) to the world position of the unit
// that says it. Set by the game; empty, or false for a key, leaves the line at the bottom
using SpeakerLocator = std::function<bool(const std::string& key, float pos[3])>;
extern SpeakerLocator g_speaker_locator;

class Subtitles {
public:
    Subtitles();
    ~Subtitles();

    // decodes the game's fonts into one atlas (RGBA8, white with coverage in alpha); false without them
    bool LoadFonts();
    const std::vector<uint8_t>& AtlasPixels() const;
    uint32_t AtlasWidth() const;
    uint32_t AtlasHeight() const;
    uint32_t AtlasVersion() const;  // goes up each time the atlas is drawn again

    struct View {
        void* texture = nullptr;  // the atlas, as ImGui takes it
        float frame[4] = {};      // the game's picture on screen: x, y, width, height in pixels
        bool camera = false;      // vp and eye are this frame's world camera
        float vp[16] = {};        // View x Projection, row major, acting on column vectors
        float eye[3] = {};
        double now = 0;           // seconds, steady
        float dpi = 96;           // the window's monitor's dots per inch (the process is per monitor DPI aware)
    };
    // draws the atlas again at the scale the view shows the text at; true when it did (upload it before Draw)
    bool Rescale(const View& view);
    void Draw(ImDrawList* dl, const View& view);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace gpu
