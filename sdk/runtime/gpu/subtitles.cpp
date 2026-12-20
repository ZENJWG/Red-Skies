#include "gpu/subtitles.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include <imgui.h>

#include "app/app.h"
#include "audio/sound_names.h"
#include "gpu/movies.h"
#include "audio/voices.h"
#include "core/log.h"
#include "kernel/kernel.h"

namespace gpu {

SpeakerLocator g_speaker_locator;

namespace {

// ---------------------------------------------------------------- the game's fonts (.bmf)
//
// "TN", u16 version (2), u16 glyph count, u16 range count, u16 first code, u8 line height, 4 bytes, u8 ascent;
// a u32 offset per glyph; ranges of 16-code blocks (u16 first block, u16 blocks, u16 first entry), then an entry per
// block (u16 first glyph, u16 mask of the codes present, bit 0 first), codes in Unicode. A glyph: u8 height, width,
// advance, x offset, s8 top above the baseline, then its coverage row by row as 4-bit tokens, low nibble first:
// 0 v (v not 0) one pixel of coverage v; 0 0 the run colour flips; n a run of n pixels in the run colour (clear
// first, then solid, flipping after each run), 15 adds the next token to the run.

struct Glyph {
    int w = 0, h = 0, xo = 0, yo = 0, adv = 0;
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    float qx = 0, qy = 0, qw = 0, qh = 0;  // its quad in the font's pixels, from its top left (the atlas' margin)
    std::vector<uint8_t> alpha;  // w x h, 0 to 255
};

struct Font {
    std::unordered_map<uint32_t, Glyph> glyphs;
    int line = 20, ascent = 16;
    bool ok = false;
};

uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24); }

bool DecodeBmf(const std::vector<uint8_t>& b, Font& font) {
    if (b.size() < 16 || b[0] != 'T' || b[1] != 'N') return false;
    uint32_t count = U16(&b[4]), ranges = U16(&b[6]);
    font.line = b[10];
    font.ascent = b[15];
    size_t table = 16, cmap = table + size_t(count) * 4, entries = cmap + size_t(ranges) * 6;
    if (entries > b.size()) return false;
    std::vector<uint32_t> code(count, 0);
    std::vector<bool> mapped(count, false);
    for (uint32_t r = 0; r < ranges; r++) {
        const uint8_t* p = &b[cmap + r * 6];
        uint32_t block = U16(p), blocks = U16(p + 2), entry = U16(p + 4);
        for (uint32_t k = 0; k < blocks; k++) {
            size_t at = entries + size_t(entry + k) * 4;
            if (at + 4 > b.size()) return false;
            uint32_t g = U16(&b[at]), mask = U16(&b[at + 2]);
            for (uint32_t bit = 0; bit < 16; bit++) {
                if (!(mask >> bit & 1)) continue;
                if (g < count) {
                    code[g] = (block + k) * 16 + bit;
                    mapped[g] = true;
                }
                g++;
            }
        }
    }
    int bad = 0;
    for (uint32_t gi = 0; gi < count; gi++) {
        if (!mapped[gi]) continue;
        uint32_t from = U32(&b[table + gi * 4]);
        uint32_t to = gi + 1 < count ? U32(&b[table + (gi + 1) * 4]) : uint32_t(b.size());
        if (from > b.size() || to > b.size() || to < from) continue;
        Glyph g;
        if (to - from >= 5) {
            const uint8_t* d = &b[from];
            g.h = d[0];
            g.w = d[1];
            g.adv = d[2];
            g.xo = d[3];
            g.yo = int8_t(d[4]);
            size_t need = size_t(g.w) * g.h;
            g.alpha.reserve(need);
            std::vector<uint8_t> nib;
            for (uint32_t i = from + 5; i < to; i++) {
                nib.push_back(b[i] & 15);
                nib.push_back(b[i] >> 4);
            }
            uint8_t colour = 0;
            for (size_t i = 0; i < nib.size() && g.alpha.size() < need;) {
                uint32_t t = nib[i++];
                if (t == 0) {
                    if (i >= nib.size()) break;
                    uint8_t v = nib[i++];
                    if (v == 0) colour = colour ? 0 : 255;
                    else g.alpha.push_back(uint8_t(v * 17));
                } else {
                    uint32_t run = t;
                    while (t == 15 && i < nib.size()) {
                        t = nib[i++];
                        run += t;
                    }
                    for (uint32_t k = 0; k < run && g.alpha.size() < need; k++) g.alpha.push_back(colour);
                    colour = colour ? 0 : 255;
                }
            }
            if (g.alpha.size() != need) bad++;
            g.alpha.resize(need, 0);
        }
        font.glyphs[code[gi]] = std::move(g);
    }
    font.ok = !font.glyphs.empty();
    if (bad) LOGW("subtitles: %d glyphs did not decode cleanly", bad);
    return font.ok;
}

// a member of a stored zip
bool ZipMember(const std::vector<uint8_t>& z, const std::string& leaf_lower, std::vector<uint8_t>& out) {
    if (z.size() < 22) return false;
    size_t end = std::string::npos;
    for (size_t i = z.size() - 22 + 1; i-- > 0 && z.size() - i < 65558;) {
        if (U32(&z[i]) == 0x06054B50) {
            end = i;
            break;
        }
    }
    if (end == std::string::npos) return false;
    uint32_t count = U16(&z[end + 10]), at = U32(&z[end + 16]);
    for (uint32_t i = 0; i < count && at + 46 <= z.size(); i++) {
        const uint8_t* c = &z[at];
        if (U32(c) != 0x02014B50) return false;
        uint16_t method = U16(c + 10), nlen = U16(c + 28), extra = U16(c + 30), comment = U16(c + 32);
        uint32_t size = U32(c + 20), local = U32(c + 42);
        if (at + 46 + nlen > z.size()) return false;
        std::string name(reinterpret_cast<const char*>(c + 46), nlen);
        at += 46 + uint32_t(nlen) + extra + comment;
        std::string leaf = name.substr(name.find_last_of('/') + 1);
        for (char& ch : leaf) ch = char(std::tolower(uint8_t(ch)));
        if (leaf != leaf_lower || method != 0 || local + 30 > z.size()) continue;
        size_t data = size_t(local) + 30 + U16(&z[local + 26]) + U16(&z[local + 28]);
        if (data + size > z.size()) return false;
        out.assign(z.begin() + data, z.begin() + data + size);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- the lines

struct Cue {
    uint32_t start_ms = 0, end_ms = 0;
    std::string speaker, text;  // text: UTF-8, lines split by '\n'
    bool caption = false;
    bool music = false;    // a caption for the score: shown as a track starts, not again while it loops
    bool ambience = false; // a caption for a sound that goes on (wind, a storm): shown as it starts, like music
    bool ui = false;       // a caption for the interface's own sounds (a menu's selection)
};

std::vector<uint32_t> Utf8(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        uint8_t c = uint8_t(s[i]);
        uint32_t cp = c;
        int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (extra) cp = c & (0x3F >> extra);
        i++;
        for (int k = 0; k < extra && i < s.size(); k++, i++) cp = cp << 6 | (uint8_t(s[i]) & 0x3F);
        out.push_back(cp);
    }
    return out;
}

// speakers keep a colour; the main cast their own
// the plate behind a line, in the in-game menu's style (1930s air-race posters): a deep crimson fading to near black,
// clipped corners, a brass rule along the top and the bottom (a heavy line and a fine one inside it) that runs out past
// the sides into wings ending in diamonds, and a diamond at the middle of the top rule. fill is the subtitle_background
// setting (0 to 1), alpha the line's fade; the wings stay inside left..right (the frame)
void DecoPlate(ImDrawList* dl, float x, float y, float w, float h, float s, float fill, float alpha, float left,
               float right) {
    auto col = [&](int r, int g, int b, float a) { return IM_COL32(r, g, b, uint32_t(std::clamp(a, 0.0f, 1.0f) * 255)); };
    const float fa = fill * alpha;                          // the plate
    const float ra = std::min(1.0f, 0.35f + fill) * alpha;  // the brass: still there with a faint plate
    const float c = 5 * s;                                  // the corners clipped
    // the body: the crimson at the top fading down, the corners cut
    ImVec2 poly[8] = {{x + c, y}, {x + w - c, y}, {x + w, y + c}, {x + w, y + h - c},
                      {x + w - c, y + h}, {x + c, y + h}, {x, y + h - c}, {x, y + c}};
    dl->AddConvexPolyFilled(poly, 8, col(16, 6, 5, fa));
    dl->AddRectFilledMultiColor(ImVec2(x + c * 0.3f, y + 1), ImVec2(x + w - c * 0.3f, y + h * 0.55f),
                                col(92, 20, 14, fa * 0.85f), col(92, 20, 14, fa * 0.85f), col(16, 6, 5, 0),
                                col(16, 6, 5, 0));
    // a faint glow under the bottom rule
    dl->AddRectFilledMultiColor(ImVec2(x + c, y + h - 6 * s), ImVec2(x + w - c, y + h), col(60, 14, 10, 0),
                                col(60, 14, 10, 0), col(60, 14, 10, fa * 0.6f), col(60, 14, 10, fa * 0.6f));
    // the brass rules, top and bottom, with wings and diamonds
    const ImU32 brass = col(222, 178, 96, ra), brass_dim = col(222, 178, 96, ra * 0.55f), shadow = col(0, 0, 0, ra * 0.6f);
    const float thick = std::max(1.0f, 1.7f * s), thin = std::max(1.0f, 0.7f * s), d = 3.2f * s;
    const float wing = std::max(0.0f, std::min({14 * s, x - left - 2.5f * d, right - (x + w) - 2.5f * d}));
    auto diamond = [&](ImVec2 m, float r, ImU32 fillc) {
        dl->AddQuadFilled(ImVec2(m.x, m.y - r - s * 0.6f), ImVec2(m.x + r + s * 0.6f, m.y), ImVec2(m.x, m.y + r + s * 0.6f),
                          ImVec2(m.x - r - s * 0.6f, m.y), shadow);
        dl->AddQuadFilled(ImVec2(m.x, m.y - r), ImVec2(m.x + r, m.y), ImVec2(m.x, m.y + r), ImVec2(m.x - r, m.y), fillc);
    };
    auto rule = [&](float ry, float inward) {
        dl->AddLine(ImVec2(x - wing, ry + s * 0.8f), ImVec2(x + w + wing, ry + s * 0.8f), shadow, thick);
        dl->AddLine(ImVec2(x - wing, ry), ImVec2(x + w + wing, ry), brass, thick);
        dl->AddLine(ImVec2(x + c, ry + inward * 3.2f * s), ImVec2(x + w - c, ry + inward * 3.2f * s), brass_dim, thin);
        diamond(ImVec2(x - wing - d, ry), d, brass);
        diamond(ImVec2(x + w + wing + d, ry), d, brass);
    };
    rule(y, 1);
    rule(y + h, -1);
    // the top's centre piece: a larger diamond, crimson in brass
    ImVec2 m(x + w * 0.5f, y);
    diamond(m, 4.6f * s, brass);
    dl->AddQuadFilled(ImVec2(m.x, m.y - 2.4f * s), ImVec2(m.x + 2.4f * s, m.y), ImVec2(m.x, m.y + 2.4f * s),
                      ImVec2(m.x - 2.4f * s, m.y), col(150, 30, 20, ra));
}

uint32_t SpeakerColour(const std::string& name) {
    static const std::unordered_map<std::string, uint32_t> kCast = {
        {"Nathan", IM_COL32(255, 206, 92, 255)},  {"Betty", IM_COL32(140, 210, 255, 255)},
        {"Big John", IM_COL32(255, 150, 90, 255)}, {"Doc", IM_COL32(170, 230, 150, 255)},
        {"Maria", IM_COL32(255, 140, 190, 255)},   {"Dr. Hancock", IM_COL32(230, 110, 110, 255)},
        {"Kahn", IM_COL32(220, 120, 255, 255)},    {"Announcer", IM_COL32(230, 230, 230, 255)},
    };
    auto it = kCast.find(name);
    if (it != kCast.end()) return it->second;
    uint32_t h = 2166136261u;
    for (char c : name) h = (h ^ uint8_t(c)) * 16777619u;
    static const uint32_t kPalette[] = {IM_COL32(255, 220, 140, 255), IM_COL32(160, 200, 255, 255),
                                        IM_COL32(200, 255, 170, 255), IM_COL32(255, 175, 150, 255),
                                        IM_COL32(220, 190, 255, 255), IM_COL32(150, 240, 230, 255)};
    return kPalette[h % (sizeof(kPalette) / sizeof(kPalette[0]))];
}

float Dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

}  // namespace

struct Subtitles::Impl {
    Font text, names;
    std::vector<uint8_t> atlas;
    uint32_t aw = 0, ah = 0;
    bool fonts = false;

    std::string lang_loaded;
    std::unordered_map<std::string, std::vector<Cue>> cues;  // by key
    double next_check = 0;

    // what is on screen: one entry per sound key
    struct Shown {
        int key = -1;
        const Cue* cue = nullptr;
        double expire = 0, born = 0;
        double heard = 0;     // when its voice last played
        audio::VoiceView voice;
        bool voiced = false;  // its voice played this frame
        bool once = false;    // a sound that goes on: up its few seconds even after its voice stops
        float x = 0, y = 0;   // smoothed anchor
        bool placed = false;
        int mode = -1;        // 0 bottom, 1 at the source, 2 on an edge; -1 not placed yet
        bool located = false; // its speaker's place, from the game (a voice with no position)
        float at[3] = {};
    };
    std::vector<Shown> shown;
    double last = 0;
    uint64_t frames = 0, unknown_logged = 0;
    // the report every 30 s while sounds play: what the voices were and why a line was or was not shown
    double report_at = 0;
    std::set<int> rep_voices, rep_no_lines, rep_shown;
    std::map<int, double> rep_off_time;  // a sound with lines but none at the time it played, and that time
    void Report(double now) {
        if (report_at == 0) report_at = now + 10;  // the first soon: a short session still says something
        if (now < report_at) return;
        report_at = now + 10;
        audio::names::Stats st = audio::names::TakeStats();
        if (rep_voices.empty() && !st.lookups && !st.reads) return;
        auto names = [](const auto& set) {
            std::string s;
            int n = 0;
            for (int k : set) {
                if (n++ == 4) return s + ", ...";
                s += (s.empty() ? "" : ", ") + audio::names::KeyName(k);
            }
            return s;
        };
        std::string off;
        int n = 0;
        for (auto& [k, t] : rep_off_time) {
            if (n++ == 4) {
                off += ", ...";
                break;
            }
            char b[160];
            std::snprintf(b, sizeof b, "%s%s at %.1f s", off.empty() ? "" : ", ", audio::names::KeyName(k).c_str(), t);
            off += b;
        }
        LOGR("subtitles: last 10 s: %d sound archives (%d unreadable), %llu reads of sounds, %zu sounds indexed, %llu "
             "sounds played of which %llu named by address and %llu by content; %zu named voices, %zu shown, %zu "
             "without lines [%s], %zu off their lines [%s]; unnamed voices: %s",
             st.archives, st.unreadable, (unsigned long long)st.reads, st.indexed, (unsigned long long)st.lookups,
             (unsigned long long)st.hits, (unsigned long long)st.content_hits, rep_voices.size(), rep_shown.size(), rep_no_lines.size(),
             names(rep_no_lines).c_str(), rep_off_time.size(), off.c_str(),
             st.unnamed.empty() ? "none" : st.unnamed.c_str());
        rep_voices.clear();
        rep_no_lines.clear();
        rep_shown.clear();
        rep_off_time.clear();
    }
    std::unordered_map<int, double> music_seen;  // a track's key -> when its caption was last up

    // The fonts are small bitmaps (Gill Sans 19, Impact 24) drawn two to six times larger: magnified by the GPU's
    // bilinear filter their edges came out as blurred stairs, and shrunk without mipmaps they shimmered. So the atlas
    // is drawn at the size the text is shown at: each glyph's coverage resampled (Catmull-Rom) to the scale, then its
    // edge sharpened to a ramp one screen pixel wide around a little under half coverage. The outlines come out smooth
    // and antialiased at any size; the atlas is drawn again when the size changes (window, Size setting, DPI).
    float atlas_scale = 0;
    uint32_t atlas_version = 0;

    static float Coverage(const Glyph& g, float sx, float sy) {
        auto at = [&](int x, int y) -> float {
            if (x < 0 || y < 0 || x >= g.w || y >= g.h) return 0.0f;
            return g.alpha[size_t(y) * g.w + x] / 255.0f;
        };
        auto cr = [](float t, float w[4]) {  // Catmull-Rom weights
            float t2 = t * t, t3 = t2 * t;
            w[0] = 0.5f * (-t3 + 2 * t2 - t);
            w[1] = 0.5f * (3 * t3 - 5 * t2 + 2);
            w[2] = 0.5f * (-3 * t3 + 4 * t2 + t);
            w[3] = 0.5f * (t3 - t2);
        };
        int x0 = int(std::floor(sx)), y0 = int(std::floor(sy));
        float wx[4], wy[4];
        cr(sx - x0, wx);
        cr(sy - y0, wy);
        float v = 0;
        for (int j = 0; j < 4; j++)
            for (int i = 0; i < 4; i++) v += wx[i] * wy[j] * at(x0 - 1 + i, y0 - 1 + j);
        return v;
    }

    void Pack(float scale) {
        atlas_scale = scale;
        atlas_version++;
        const int margin = 2;  // screen pixels around each glyph for its ramp, and between glyphs
        std::vector<Glyph*> all;
        for (Font* f : {&text, &names})
            for (auto& [cp, g] : f->glyphs)
                if (g.w && g.h) all.push_back(&g);
        std::sort(all.begin(), all.end(), [](const Glyph* a, const Glyph* b) { return a->h > b->h; });
        auto cells = [&](const Glyph* g, uint32_t& w, uint32_t& h) {
            w = uint32_t(std::ceil(g->w * scale)) + 2 * margin;
            h = uint32_t(std::ceil(g->h * scale)) + 2 * margin;
        };
        struct Spot {
            Glyph* g;
            uint32_t x, y, w, h;
        };
        std::vector<Spot> spots;
        aw = 512;
        while (aw < 4096 && aw < uint32_t(512 * scale)) aw *= 2;
        uint32_t x = 0, y = 0, row = 0;
        for (Glyph* g : all) {
            uint32_t w, h;
            cells(g, w, h);
            if (x + w > aw) {
                x = 0;
                y += row;
                row = 0;
            }
            spots.push_back({g, x, y, w, h});
            x += w;
            row = std::max(row, h);
        }
        ah = 64;
        while (ah < y + row) ah *= 2;
        atlas.assign(size_t(aw) * ah * 4, 0);
        for (size_t i = 0; i < size_t(aw) * ah; i++) atlas[i * 4] = atlas[i * 4 + 1] = atlas[i * 4 + 2] = 255;
        // the ramp: coverage around the edge level, one screen pixel per 1 / scale of the font's coverage
        const float edge = 0.42f, gain = std::max(scale, 1.0f);
        for (const Spot& sp : spots) {
            Glyph& g = *sp.g;
            for (uint32_t yy = 0; yy < sp.h; yy++)
                for (uint32_t xx = 0; xx < sp.w; xx++) {
                    float sx = (float(xx) - margin + 0.5f) / scale - 0.5f;
                    float sy = (float(yy) - margin + 0.5f) / scale - 0.5f;
                    float c;
                    if (scale >= 1.0f) {
                        c = std::clamp((Coverage(g, sx, sy) - edge) * gain + 0.5f, 0.0f, 1.0f);
                    } else {  // smaller than the font: the average of the font's pixels under the screen's
                        c = 0;
                        int n = 0;
                        for (float oy = -0.375f; oy < 0.5f; oy += 0.25f)
                            for (float ox = -0.375f; ox < 0.5f; ox += 0.25f, n++)
                                c += std::clamp(Coverage(g, sx + ox / scale, sy + oy / scale), 0.0f, 1.0f);
                        c /= float(n);
                    }
                    atlas[(size_t(sp.y + yy) * aw + sp.x + xx) * 4 + 3] = uint8_t(std::lround(c * 255.0f));
                }
            g.u0 = float(sp.x) / aw;
            g.v0 = float(sp.y) / ah;
            g.u1 = float(sp.x + sp.w) / aw;
            g.v1 = float(sp.y + sp.h) / ah;
            g.qx = g.qy = -margin / scale;
            g.qw = sp.w / scale;
            g.qh = sp.h / scale;
        }
    }

    // the text's size: at 100% a line of the text is 2.6% of the picture's height (28 pixels at 1080 lines, 56 at
    // 2160), the same share at any resolution; never under 15 pixels at 96 DPI scaled by the monitor's DPI, so it
    // stays readable in a small window on a dense screen. The Size setting scales both. In screen pixels per font pixel
    float Scale(const View& view) const {
        const float size = float(app::Get().subtitle_size) / 100.0f;
        const float line_px = std::max(view.frame[3] * 0.026f, 15.0f * std::max(view.dpi, 96.0f) / 96.0f) * size;
        return line_px / float(std::max(text.line, 1));
    }

    std::string WantLanguage() const {
        std::string l = app::Get().subtitles_language;
        if (l.empty() || l == "auto") l = audio::names::VoiceLanguage();
        return l.empty() ? "en" : l;
    }

    void LoadLines(const std::string& lang) {
        lang_loaded = lang;
        shown.clear();  // they point into the old lines
        cues.clear();
        std::filesystem::path path = app::ExeDir() / "subtitles" / ("subtitles_" + lang + ".txt");
        std::ifstream in(path, std::ios::binary);
        if (!in && lang != "en") {
            path = app::ExeDir() / "subtitles" / "subtitles_en.txt";
            in.open(path, std::ios::binary);
        }
        if (!in) {
            LOGR("subtitles: no %s (make it with the subtitle pipeline, cs_export.py)", path.string().c_str());
            return;
        }
        std::string line;
        size_t n = 0;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> f;
            size_t at = 0;
            for (int k = 0; k < 4; k++) {
                size_t tab = line.find('\t', at);
                if (tab == std::string::npos) break;
                f.push_back(line.substr(at, tab - at));
                at = tab + 1;
            }
            if (f.size() != 4) continue;
            Cue c;
            c.start_ms = uint32_t(std::strtoul(f[1].c_str(), nullptr, 10));
            c.end_ms = uint32_t(std::strtoul(f[2].c_str(), nullptr, 10));
            // speaker "*" is a caption, "*music" the score's, "*ambience" a sound that goes on, "*ui" the interface's
            c.music = f[3] == "*music";
            c.ambience = f[3] == "*ambience";
            c.ui = f[3] == "*ui";
            c.caption = !f[3].empty() && f[3][0] == '*';
            c.speaker = c.caption ? std::string() : f[3];
            std::string t = line.substr(at);
            for (size_t p; (p = t.find("\\n")) != std::string::npos;) t.replace(p, 2, "\n");
            c.text = t;
            std::string key = f[0];
            for (char& ch : key) ch = char(std::tolower(uint8_t(ch)));
            cues[key].push_back(std::move(c));
            n++;
        }
        for (auto& [k, v] : cues)
            std::sort(v.begin(), v.end(), [](const Cue& a, const Cue& b) { return a.start_ms < b.start_ms; });
        LOGR("subtitles: %zu cues for %zu sounds from %s", n, cues.size(), path.string().c_str());
    }

    const Cue* CueAt(const std::string& key, double seconds, bool captions, bool music, bool ui) const {
        auto it = cues.find(key);
        if (it == cues.end()) return nullptr;
        uint32_t ms = uint32_t(std::max(0.0, seconds) * 1000.0);
        const Cue* best = nullptr;
        for (const Cue& c : it->second) {
            if (c.music ? !music : c.ui ? !(captions && ui) : (c.caption && !captions)) continue;
            if (c.start_ms <= ms && ms < c.end_ms) best = &c;
        }
        return best;
    }

    // ------------------------------------------------------------ text

    float Width(const Font& f, const std::vector<uint32_t>& cps, float s) const {
        float w = 0;
        for (uint32_t cp : cps) {
            auto it = f.glyphs.find(cp);
            if (it == f.glyphs.end()) it = f.glyphs.find('?');
            if (it != f.glyphs.end()) w += it->second.adv * s;
        }
        return w;
    }

    void Text(ImDrawList* dl, void* tex, const Font& f, const std::vector<uint32_t>& cps, float x, float y, float s,
              uint32_t colour, float alpha) const {
        // y: the line's top. A dark rim first, then the text, on whole pixels
        const float base = std::round(y + f.ascent * s);
        uint32_t a = uint32_t(std::clamp(alpha, 0.0f, 1.0f) * float(colour >> IM_COL32_A_SHIFT & 0xFF));
        uint32_t col = (colour & ~IM_COL32_A_MASK) | a << IM_COL32_A_SHIFT;
        uint32_t rim = IM_COL32(0, 0, 0, uint32_t(a * 0.85f));
        float r = std::max(1.0f, std::round(s * 0.6f));
        for (int pass = 0; pass < 2; pass++) {
            float pen = std::round(x);
            for (uint32_t cp : cps) {
                auto it = f.glyphs.find(cp);
                if (it == f.glyphs.end()) it = f.glyphs.find('?');
                if (it == f.glyphs.end()) continue;
                const Glyph& g = it->second;
                if (g.w && g.h) {
                    // the atlas is drawn at about this scale: a glyph on whole pixels keeps its edges crisp
                    float gx = std::round(pen + g.xo * s + g.qx * s), gy = std::round(base - g.yo * s + g.qy * s);
                    const float qw = g.qw * s, qh = g.qh * s;
                    ImVec2 uv0(g.u0, g.v0), uv1(g.u1, g.v1);
                    if (pass == 0) {
                        static const float kRim[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1},
                                                         {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
                        for (auto& o : kRim)
                            dl->AddImage(tex, ImVec2(gx + o[0] * r, gy + o[1] * r),
                                         ImVec2(gx + o[0] * r + qw, gy + o[1] * r + qh), uv0, uv1, rim);
                    } else {
                        dl->AddImage(tex, ImVec2(gx, gy), ImVec2(gx + qw, gy + qh), uv0, uv1, col);
                    }
                }
                pen += g.adv * s;
            }
        }
    }
};

Subtitles::Subtitles() : impl_(std::make_unique<Impl>()) {}
Subtitles::~Subtitles() = default;

const std::vector<uint8_t>& Subtitles::AtlasPixels() const { return impl_->atlas; }
uint32_t Subtitles::AtlasWidth() const { return impl_->aw; }
uint32_t Subtitles::AtlasHeight() const { return impl_->ah; }
uint32_t Subtitles::AtlasVersion() const { return impl_->atlas_version; }

bool Subtitles::Rescale(const View& view) {
    Impl& m = *impl_;
    if (!m.fonts || view.frame[3] < 64) return false;
    float want = std::clamp(std::round(m.Scale(view) * 8.0f) / 8.0f, 0.5f, 8.0f);
    if (std::fabs(want - m.atlas_scale) < 0.01f) return false;
    m.Pack(want);
    LOGR("subtitles: the glyphs drawn at %.3gx the font's size, atlas %ux%u", want, m.aw, m.ah);
    return true;
}

bool Subtitles::LoadFonts() {
    Impl& m = *impl_;
    std::vector<uint8_t> zip, file;
    if (!kernel::ReadGameFile("D:\\fonts.zip", zip)) {
        LOGW("subtitles: the game's fonts.zip was not found");
        return false;
    }
    if (ZipMember(zip, "gillsans19normal.bmf", file)) DecodeBmf(file, m.text);
    if (ZipMember(zip, "impact24normal.bmf", file)) DecodeBmf(file, m.names);
    if (!m.text.ok) {
        LOGW("subtitles: the game's Gill Sans font did not load");
        return false;
    }
    if (!m.names.ok) m.names = m.text;
    m.Pack(2.0f);
    m.fonts = true;
    LOGR("subtitles: the game's fonts, Gill Sans %zu glyphs, Impact %zu glyphs, atlas %ux%u", m.text.glyphs.size(),
         m.names.glyphs.size(), m.aw, m.ah);
    return true;
}

void Subtitles::Draw(ImDrawList* dl, const View& view) {
    Impl& m = *impl_;
    const app::Settings& st = app::Get();
    if (!m.fonts || !st.subtitles || !view.texture || view.frame[2] < 64 || view.frame[3] < 64) return;
    if (view.now >= m.next_check) {
        m.next_check = view.now + 1.0;
        std::string want = m.WantLanguage();
        if (want != m.lang_loaded) m.LoadLines(want);
    }
    m.Report(view.now);
    if (m.cues.empty()) return;
    double dt = m.last > 0 ? std::clamp(view.now - m.last, 0.0, 0.25) : 0.0;
    m.last = view.now;
    m.frames++;

    // ---- the voices playing now
    std::vector<audio::VoiceView> voices;
    audio::ListenerView listener;
    audio::PlayingVoices(voices, listener);
    // a movie's dialogue: its voice track is part of the Bink file, so it is timed by the frame shown
    {
        std::string movie;
        double at = 0;
        if (movies::Now(movie, at)) {
            audio::VoiceView v;
            v.key = audio::names::KeyOf("movie_" + movie);
            v.seconds = at;
            // the same dialogue as a sound of its own (sh_opening): once, from the movie
            voices.erase(std::remove_if(voices.begin(), voices.end(),
                                        [&](const audio::VoiceView& o) { return audio::names::KeyName(o.key) == movie; }),
                         voices.end());
            voices.push_back(v);
        }
    }
    for (auto& s : m.shown) s.voiced = false;
    for (const audio::VoiceView& v : voices) {
        std::string key = audio::names::KeyName(v.key);
        const Cue* cue = m.CueAt(key, v.seconds, st.closed_captions, st.music_captions, st.ui_captions);
        m.rep_voices.insert(v.key);
        if (!cue) {
            if (m.cues.count(key)) m.rep_off_time[v.key] = v.seconds;
            else m.rep_no_lines.insert(v.key);
            continue;
        }
        m.rep_shown.insert(v.key);
        auto it = std::find_if(m.shown.begin(), m.shown.end(), [&](const Impl::Shown& s) { return s.key == v.key; });
        // a sound that goes on (the score, ambience, an engine or any looping voice): its caption as it starts, held a
        // few seconds, then not again until it has been quiet a while. Every voice of the sound (each plane's
        // engine) counts as one
        const bool once = cue->music || cue->ambience || (cue->caption && v.looping);
        if (once) {
            auto seen = m.music_seen.find(v.key);
            bool fresh = seen == m.music_seen.end() || view.now - seen->second > 90.0;
            if (it == m.shown.end() && !fresh) {
                seen->second = view.now;
                continue;
            }
            m.music_seen[v.key] = view.now;
        }
        if (it == m.shown.end()) {
            m.shown.push_back({});
            it = m.shown.end() - 1;
            it->key = v.key;
            it->born = view.now;
        }
        if (it->cue != cue) it->born = view.now;
        it->cue = cue;
        it->voice = v;
        it->voiced = true;
        it->heard = view.now;
        it->expire = view.now + std::max(0.0, cue->end_ms / 1000.0 - v.seconds);
        // a caption ([explosion], a menu click, a track's music) is up long enough to read, however short its
        // sound: 3 s, longer for more words, at most 6 s
        if (cue->caption || cue->music)
            it->expire = std::max(it->expire, it->born + std::clamp(1.5 + double(cue->text.size()) / 15.0, 3.0, 6.0));
        it->once = once;
    }
    // a line whose voice has stopped (cut off, or shorter than the line's timing) goes with it, after a moment's
    // grace for a voice missing from one frame's list: it doesn't hang on over the next line
    constexpr double kGrace = 0.3;
    for (auto& s : m.shown)
        if (!s.voiced && !(s.cue && (s.cue->music || s.cue->caption)) && !s.once) s.expire = std::min(s.expire, s.heard + kGrace);
    // the same words from two voices at once (a line played on the radio and in the world): shown once, the newer
    // copy dropped
    for (size_t i = 0; i < m.shown.size(); i++)
        for (size_t j = i + 1; j < m.shown.size(); j++)
            if (m.shown[i].cue && m.shown[j].cue && m.shown[i].cue->text == m.shown[j].cue->text &&
                m.shown[i].cue->speaker == m.shown[j].cue->speaker) {
                Impl::Shown& older = m.shown[i].born <= m.shown[j].born ? m.shown[i] : m.shown[j];
                Impl::Shown& newer = &older == &m.shown[i] ? m.shown[j] : m.shown[i];
                older.expire = std::max(older.expire, newer.expire);
                older.heard = std::max(older.heard, newer.heard);
                newer.expire = 0;
            }
    m.shown.erase(std::remove_if(m.shown.begin(), m.shown.end(), [&](const Impl::Shown& s) { return view.now > s.expire; }),
                  m.shown.end());
    if (m.shown.empty()) return;

    // ---- layout
    const float fx = view.frame[0], fy = view.frame[1], fw = view.frame[2], fh = view.frame[3];
    const float s = m.Scale(view);
    const float margin = 14 * s;
    const float pad = 5 * s;
    const bool positional = st.subtitles_positional && view.camera;
    // the sound's space is the world's when the listener is near the camera (DirectSound's listener at the eye)
    float lx = listener.position[0] - view.eye[0], ly = listener.position[1] - view.eye[1],
          lz = listener.position[2] - view.eye[2];
    const bool world_space = positional && std::sqrt(lx * lx + ly * ly + lz * lz) < 150.0f;
    // the camera's axes from View x Projection
    float right[3], up[3], fwd[3];
    {
        const float* r0 = view.vp;
        const float* r1 = view.vp + 4;
        const float* r3 = view.vp + 12;
        float l0 = std::sqrt(Dot3(r0, r0)), l1 = std::sqrt(Dot3(r1, r1)), l3 = std::sqrt(Dot3(r3, r3));
        for (int i = 0; i < 3; i++) {
            right[i] = l0 > 0 ? r0[i] / l0 : float(i == 0);
            up[i] = l1 > 0 ? r1[i] / l1 : float(i == 1);
            fwd[i] = l3 > 0 ? r3[i] / l3 : float(i == 2);
        }
    }
    auto project = [&](const float p[3], float& sx, float& sy, float& w) {
        const float* v = view.vp;
        float cx = v[0] * p[0] + v[1] * p[1] + v[2] * p[2] + v[3];
        float cy = v[4] * p[0] + v[5] * p[1] + v[6] * p[2] + v[7];
        w = v[12] * p[0] + v[13] * p[1] + v[14] * p[2] + v[15];
        float iw = std::abs(w) > 1e-6f ? 1.0f / w : 0.0f;
        sx = fx + (cx * iw * 0.5f + 0.5f) * fw;
        sy = fy + (0.5f - cy * iw * 0.5f) * fh;
    };

    struct Box {
        Impl::Shown* e;
        std::vector<std::vector<uint32_t>> lines;
        std::vector<uint32_t> name;
        float w, h, x, y;      // the box
        float ax, ay;          // the source on screen (or on the edge)
        int mode;              // 0 bottom, 1 at the source, 2 on an edge
        float alpha;
    };
    std::vector<Box> boxes;
    const float text_line = m.text.line * s, name_line = m.names.line * s;
    for (auto& e : m.shown) {
        Box b{};
        b.e = &e;
        std::string t = e.cue->text;
        size_t at = 0;
        for (;;) {
            size_t nl = t.find('\n', at);
            b.lines.push_back(Utf8(t.substr(at, nl == std::string::npos ? std::string::npos : nl - at)));
            if (nl == std::string::npos) break;
            at = nl + 1;
        }
        if (st.subtitle_speaker_names && !e.cue->speaker.empty()) b.name = Utf8(e.cue->speaker);
        float w = b.name.empty() ? 0 : m.Width(m.names, b.name, s);
        for (auto& l : b.lines) w = std::max(w, m.Width(m.text, l, s));
        if (e.cue->music) w += 2 * 14 * s;  // a note either side
        b.w = w + pad * 2;
        b.h = float(b.lines.size()) * text_line + (b.name.empty() ? 0 : name_line) + pad * 2;
        // fade in and out
        double age = view.now - e.born, left = e.expire - view.now;
        b.alpha = float(std::clamp(std::min(age, left) / 0.18, 0.0, 1.0));

        // where the sound is
        b.mode = 0;
        const audio::VoiceView& v = e.voice;
        // a voice with no position (the radio): where the game says its speaker is
        e.located = false;
        if (positional && !v.positional && !e.cue->music && g_speaker_locator) {
            float at[3];
            if (g_speaker_locator(audio::names::KeyName(e.key), at) && std::isfinite(at[0]) && std::isfinite(at[1]) &&
                std::isfinite(at[2])) {
                std::copy(at, at + 3, e.at);
                e.located = true;
            }
        }
        if (positional && (v.positional || e.located) && !e.cue->music) {
            float sx = 0, sy = 0, w4 = 0;
            float dir[3];  // toward the source, in the world
            bool have = false;
            if (v.has_position && !v.relative && world_space) {
                project(v.position, sx, sy, w4);
                for (int i = 0; i < 3; i++) dir[i] = v.position[i] - view.eye[i];
                have = true;
            } else if (e.located) {
                project(e.at, sx, sy, w4);
                for (int i = 0; i < 3; i++) dir[i] = e.at[i] - view.eye[i];
                have = true;
            } else {
                // its direction from the listener, taken as the camera's
                float az = v.azimuth * 0.0174533f, el = v.elevation * 0.0174533f;
                float x = std::sin(az) * std::cos(el), y = std::sin(el), z = std::cos(az) * std::cos(el);
                float p[3];
                for (int i = 0; i < 3; i++) {
                    dir[i] = right[i] * x + up[i] * y + fwd[i] * z;
                    p[i] = view.eye[i] + dir[i] * 100.0f;
                }
                project(p, sx, sy, w4);
                have = true;
            }
            if (have) {
                bool inside = w4 > 0 && sx >= fx + margin && sx <= fx + fw - margin && sy >= fy + margin &&
                              sy <= fy + fh - margin;
                if (inside) {
                    b.mode = 1;
                    b.ax = sx;
                    b.ay = sy;
                } else {
                    // on the edge toward it: on screen direction, or the camera space one behind
                    float dx, dy;
                    if (w4 > 0) {
                        dx = sx - (fx + fw * 0.5f);
                        dy = sy - (fy + fh * 0.5f);
                    } else {
                        // behind the camera: its side or height in camera space picks the edge (left, right,
                        // top); one more behind than beside or above it goes to the bottom, as on a radar
                        dx = Dot3(dir, right);
                        dy = -Dot3(dir, up);
                        float back = -Dot3(dir, fwd);
                        if (std::sqrt(dx * dx + dy * dy) < back * 0.5f) dy = std::abs(dy) + back;
                    }
                    float hw = fw * 0.5f - margin, hh = fh * 0.5f - margin;
                    float t = std::min(std::abs(dx) > 1e-6f ? hw / std::abs(dx) : 1e9f,
                                       std::abs(dy) > 1e-6f ? hh / std::abs(dy) : 1e9f);
                    b.mode = 2;
                    b.ax = fx + fw * 0.5f + dx * t;
                    b.ay = fy + fh * 0.5f + dy * t;
                }
            }
        }
        // smooth the anchor so a bobbing plane does not shake its line
        if (b.mode != 0) {
            if (!e.placed || e.mode != b.mode) {
                e.x = b.ax;
                e.y = b.ay;
            } else {
                float k = float(1.0 - std::exp(-dt * 14.0));
                e.x += (b.ax - e.x) * k;
                e.y += (b.ay - e.y) * k;
            }
            e.placed = true;
            b.ax = e.x;
            b.ay = e.y;
        } else {
            e.placed = false;
        }
        if (e.mode != b.mode && m.unknown_logged < 60) {
            m.unknown_logged++;
            LOGR("subtitles: %s %s (%s; camera %s, eye %.0f %.0f %.0f; listener %.0f from the camera at %.0f %.0f %.0f; "
                 "source %.0f %.0f %.0f, azimuth %.0f, elevation %.0f, level %.2f)",
                 audio::names::KeyName(e.key).c_str(), b.mode == 1 ? "at its source" : b.mode == 2 ? "on the edge" : "at the bottom",
                 v.positional ? (v.has_position ? (v.relative ? "3D, head relative" : "3D") : "3D, direction only")
                              : e.located ? "not 3D, speaker found" : "not 3D",
                 view.camera ? "found" : "not found", view.eye[0], view.eye[1], view.eye[2],
                 std::sqrt(lx * lx + ly * ly + lz * lz), listener.position[0], listener.position[1], listener.position[2],
                 e.located ? e.at[0] : v.position[0], e.located ? e.at[1] : v.position[1],
                 e.located ? e.at[2] : v.position[2], v.azimuth, v.elevation, v.level);
        }
        e.mode = b.mode;
        boxes.push_back(std::move(b));
    }

    // boxes: at the source, under it; on an edge, inside the screen next to its arrow; the rest stacked at the bottom
    const float gap = 12 * s;    // between boxes, above and below: the plates' rules and diamonds
    const float side = 26 * s;   // beside: the rules' wings
    float bottom = fy + fh - fh * 0.07f;
    for (auto it = boxes.rbegin(); it != boxes.rend(); ++it) {
        Box& b = *it;
        if (b.mode == 0) {
            b.x = fx + (fw - b.w) * 0.5f;
            b.y = bottom - b.h;
            bottom = b.y - gap;
        } else if (b.mode == 1) {
            b.x = b.ax - b.w * 0.5f;
            b.y = b.ay + 26 * s;
        } else {
            float arrow = 12 * s;
            float cx = fx + fw * 0.5f, cy = fy + fh * 0.5f;
            float dx = b.ax - cx, dy = b.ay - cy;
            // pushed in from the edge it sits on
            if (std::abs(dx) / (fw * 0.5f) > std::abs(dy) / (fh * 0.5f)) {
                b.x = dx > 0 ? b.ax - arrow - b.w : b.ax + arrow;
                b.y = b.ay - b.h * 0.5f;
            } else {
                b.x = b.ax - b.w * 0.5f;
                b.y = dy > 0 ? b.ay - arrow - b.h : b.ay + arrow;
            }
        }
        b.x = std::clamp(b.x, fx + margin * 0.5f, std::max(fx + margin * 0.5f, fx + fw - margin * 0.5f - b.w));
        b.y = std::clamp(b.y, fy + margin * 0.5f, std::max(fy + margin * 0.5f, fy + fh - margin * 0.5f - b.h));
    }
    // keep them apart
    for (int pass = 0; pass < 16; pass++) {
        bool moved = false;
        for (size_t i = 0; i < boxes.size(); i++) {
            for (size_t j = i + 1; j < boxes.size(); j++) {
                Box& a = boxes[i];
                Box& c = boxes[j];
                if (a.x >= c.x + c.w + side || c.x >= a.x + a.w + side || a.y >= c.y + c.h + gap ||
                    c.y >= a.y + a.h + gap)
                    continue;
                Box& mover = c.mode == 0 ? a : c;  // the bottom stack stays
                const Box& other = &mover == &a ? c : a;
                float down = other.y + other.h + gap - mover.y, upm = mover.y + mover.h + gap - other.y;
                mover.y += down < upm ? down : -upm;
                mover.y = std::clamp(mover.y, fy + margin * 0.5f,
                                     std::max(fy + margin * 0.5f, fy + fh - margin * 0.5f - mover.h));
                moved = true;
            }
        }
        if (!moved) break;
    }

    // ---- draw
    const float bg = float(std::min(st.subtitle_background, 100u)) / 100.0f;
    for (const Box& b : boxes) {
        if (b.alpha <= 0.01f) continue;
        uint32_t line_col = IM_COL32(222, 178, 96, uint32_t(220 * b.alpha));  // brass, as the plate's rules
        if (bg > 0) DecoPlate(dl, b.x, b.y, b.w, b.h, s, bg, b.alpha, fx, fx + fw);
        if (b.mode == 1) {
            // a short tick from the source down to the line
            dl->AddLine(ImVec2(b.ax, b.ay + 8 * s), ImVec2(b.ax, b.y), IM_COL32(255, 255, 255, uint32_t(90 * b.alpha)),
                        std::max(1.0f, s * 0.6f));
            dl->AddCircle(ImVec2(b.ax, b.ay), 6 * s, line_col, 16, std::max(1.0f, s * 0.6f));
        } else if (b.mode == 2) {
            // an arrow on the edge, pointing at the source
            float cx = fx + fw * 0.5f, cy = fy + fh * 0.5f;
            float dx = b.ax - cx, dy = b.ay - cy, len = std::sqrt(dx * dx + dy * dy);
            if (len > 1e-3f) {
                dx /= len;
                dy /= len;
                float a = 11 * s, wv = 7 * s;
                ImVec2 tip(b.ax + dx * a * 0.4f, b.ay + dy * a * 0.4f);
                ImVec2 l(b.ax - dx * a * 0.6f - dy * wv, b.ay - dy * a * 0.6f + dx * wv);
                ImVec2 r(b.ax - dx * a * 0.6f + dy * wv, b.ay - dy * a * 0.6f - dx * wv);
                dl->AddTriangleFilled(tip, l, r, IM_COL32(0, 0, 0, uint32_t(160 * b.alpha)));
                dl->AddTriangle(tip, l, r, line_col, std::max(1.0f, s * 0.5f));
            }
        }
        float y = b.y + pad;
        if (!b.name.empty()) {
            float nw = m.Width(m.names, b.name, s);
            m.Text(dl, view.texture, m.names, b.name, b.x + (b.w - nw) * 0.5f, y, s, SpeakerColour(b.e->cue->speaker),
                   b.alpha);
            y += name_line;
        }
        uint32_t text_col = b.e->cue->music     ? IM_COL32(200, 225, 255, 255)
                            : b.e->cue->caption ? IM_COL32(255, 236, 170, 255)
                                                : IM_COL32(255, 255, 255, 255);
        if (b.e->cue->music) {
            // a quaver either side of the text, drawn (the game's fonts have no music sign)
            auto note = [&](float x, float y0) {
                uint32_t c = (text_col & ~IM_COL32_A_MASK) | uint32_t(255 * b.alpha) << IM_COL32_A_SHIFT;
                uint32_t rim = IM_COL32(0, 0, 0, uint32_t(200 * b.alpha));
                float hx = x + 4 * s, hy = y0 + text_line * 0.72f, r = 2.6f * s;
                float top = y0 + text_line * 0.18f;
                for (int pass = 0; pass < 2; pass++) {
                    float g = pass ? 0 : std::max(1.0f, s * 0.6f);
                    uint32_t col = pass ? c : rim;
                    dl->AddCircleFilled(ImVec2(hx, hy), r + g, col, 12);
                    dl->AddLine(ImVec2(hx + r - 0.5f, hy), ImVec2(hx + r - 0.5f, top), col, std::max(1.0f, 1.2f * s) + 2 * g);
                    dl->AddLine(ImVec2(hx + r - 0.5f, top), ImVec2(hx + r + 4.5f * s, top + 4 * s), col,
                                std::max(1.0f, 1.2f * s) + 2 * g);
                }
            };
            note(b.x + pad, y);
            note(b.x + b.w - pad - 14 * s, y);
        }
        for (const auto& l : b.lines) {
            float lw = m.Width(m.text, l, s);
            m.Text(dl, view.texture, m.text, l, b.x + (b.w - lw) * 0.5f, y, s, text_col, b.alpha);
            y += text_line;
        }
    }
}

}  // namespace gpu
