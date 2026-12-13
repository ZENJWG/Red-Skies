// The mission's units for the contrails (gpu/post_fx.h), read as speakers.cpp reads them: the world's object list
// ([[0x3219C8]+0x104]+0x8D8: the count at +0x8004, the pointers from +4), the units by their vtable's +0x7C (0x953E0),
// each unit's model at +0x118 and the model's node at [model+0x3C], whose +0x68 holds the unit's place. The model's
// box (+0x60, min and max) gives its size.
//
// The plane's turn (its axes) is found, not assumed: the node's rows at +0x38 never followed the flight. Each unit's
// flight direction (from its place, frame to frame) is checked against every 3 x 3 block of floats in the unit, its
// model and its node that is a rotation (rows or columns, 12 or 16 bytes apart); the block whose one axis keeps along
// the flight (over 90% of 300 checks or more, while the plane turns) is the plane's turn, that axis its forward, and of
// the other two the one level in level flight its wings. Until then axes_ok is false and the contrails take the wings
// from the flight. The log says what was found ("aircraft: ...").
#include "aircraft.h"

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "gpu/post_fx.h"
#include "kernel/memory.h"

namespace aircraft {
namespace {

constexpr uint32_t kGame = 0x3219C8;
constexpr uint32_t kUnitBox = 0x953E0;
constexpr uint32_t kRdata = 0x28E480, kRdataEnd = 0x2E3770;

bool Readable(uint32_t va, uint32_t n) { return va >= 0x10000 && mem::IsCommitted(va) && mem::IsCommitted(va + n - 1); }
bool Read32(uint32_t va, uint32_t& out) {
    if (!Readable(va, 4)) return false;
    std::memcpy(&out, mem::Base() + va, 4);
    return true;
}
bool Finite(const float* v, int n, float lim) {
    for (int i = 0; i < n; i++)
        if (!(v[i] > -lim && v[i] < lim)) return false;
    return true;
}
float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// where a unit's turn may be: a base (0 the unit, 1 its model, 2 its node), an offset, rows 12 or 16 bytes apart,
// the block as rows or as columns
constexpr uint32_t kBaseSpan[3] = {0x400, 0x100, 0x100};
constexpr int kOffsets = 0x400 / 4;
constexpr int kCandidates = 3 * kOffsets * 2 * 2;
int CandIndex(int base, uint32_t off, int stride16, int cols) { return ((base * kOffsets + int(off / 4)) * 2 + stride16) * 2 + cols; }

struct Score {
    uint32_t checks = 0, hits[3] = {};
};
std::vector<Score> g_scores(kCandidates);
struct Last {
    float pos[3] = {}, checked[3] = {};  // its place at its last flight sample; the direction last checked
};
std::unordered_map<uint32_t, Last> g_last;
int g_found = -1, g_fwd = -1, g_wing = -1;
uint32_t g_wing_votes[3] = {};
uint32_t g_samples = 0, g_frames = 0;

// the block's three axes, unit length, if it is a rotation (scale allowed, the same on each axis)
bool Axes(const uint8_t* p, int stride16, int cols, float out[3][3]) {
    float m[3][3];
    int stride = stride16 ? 4 : 3;
    float raw[12];
    std::memcpy(raw, p, (stride16 ? 12 : 9) * 4);
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 3; k++) m[r][k] = cols ? raw[k * stride + r] : raw[r * stride + k];
    if (!Finite(&m[0][0], 9, 1e3f)) return false;
    float l0 = std::sqrt(Dot(m[0], m[0]));
    if (l0 < 1e-3f) return false;
    for (int r = 0; r < 3; r++) {
        float l = std::sqrt(Dot(m[r], m[r]));
        if (std::fabs(l - l0) > l0 * 0.03f) return false;
        for (int k = 0; k < 3; k++) out[r][k] = m[r][k] / l;
    }
    for (int a = 0; a < 3; a++)
        for (int b = a + 1; b < 3; b++)
            if (std::fabs(Dot(out[a], out[b])) > 0.03f) return false;
    // the same as the identity's axes is no turn (or not one seen yet): skipped, a constant block cannot follow
    return !(std::fabs(out[0][0]) > 0.9999f && std::fabs(out[1][1]) > 0.9999f);
}

const uint8_t* BasePtr(int base, uint32_t obj, uint32_t model, uint32_t node) {
    uint32_t va = base == 0 ? obj : base == 1 ? model : node;
    return Readable(va, kBaseSpan[base] + 64) ? mem::Base() + va : nullptr;
}

// one flight direction of one unit, checked against every block
void Check(uint32_t obj, uint32_t model, uint32_t node, const float dir[3]) {
    for (int base = 0; base < 3; base++) {
        const uint8_t* b = BasePtr(base, obj, model, node);
        if (!b) continue;
        for (uint32_t off = 0; off < kBaseSpan[base]; off += 4)
            for (int s16 = 0; s16 < 2; s16++)
                for (int cols = 0; cols < 2; cols++) {
                    float ax[3][3];
                    if (!Axes(b + off, s16, cols, ax)) continue;
                    Score& sc = g_scores[size_t(CandIndex(base, off, s16, cols))];
                    sc.checks++;
                    for (int a = 0; a < 3; a++)
                        if (std::fabs(Dot(ax[a], dir)) > 0.94f) sc.hits[a]++;
                }
    }
    g_samples++;
}

void Decide() {
    int best = -1, best_axis = 0;
    float best_share = 0;
    for (int i = 0; i < kCandidates; i++) {
        const Score& sc = g_scores[size_t(i)];
        if (sc.checks < 300) continue;
        for (int a = 0; a < 3; a++) {
            float share = float(sc.hits[a]) / float(sc.checks);
            if (share > best_share) best_share = share, best = i, best_axis = a;
        }
    }
    static const char* kBase[3] = {"unit", "model", "node"};
    auto describe = [&](int i, char* buf, size_t n) {
        int cols = i & 1, s16 = (i >> 1) & 1, rest = i >> 2;
        int base = rest / kOffsets;
        uint32_t off = uint32_t(rest % kOffsets) * 4;
        std::snprintf(buf, n, "%s+0x%X (%s, %d bytes apart)", kBase[base], off, cols ? "columns" : "rows", s16 ? 16 : 12);
    };
    char where[96] = "none";
    if (best >= 0) describe(best, where, sizeof(where));
    if (best >= 0 && best_share >= 0.9f) {
        g_found = best;
        g_fwd = best_axis;
        LOGR("aircraft: the planes' turn found at %s, axis %d forward (along the flight %.0f%% of %u checks)", where,
             best_axis, best_share * 100, g_scores[size_t(best)].checks);
        g_scores.clear();
        g_scores.shrink_to_fit();
    } else if (g_frames % 2400 == 0) {
        LOGR("aircraft: looking for the planes' turn, %u checks; best so far %s axis %d, along the flight %.0f%%",
             g_samples, where, best_axis, best_share * 100);
    }
}

size_t Crafts(gpu::Craft* out, size_t max) {
    uint32_t game, world, list, count;
    if (!Read32(kGame, game) || !Read32(game + 0x104, world) || !Read32(world + 0x8D8, list) ||
        !Read32(list + 0x8004, count) || count > 0x1FFF || !Readable(list + 4, count * 4))
        return 0;
    g_frames++;
    int checks_left = 4;  // the search's cost: a few units a frame
    size_t n = 0;
    for (uint32_t i = 0; i < count && n < max; i++) {
        uint32_t obj, vt, slot, model, node;
        std::memcpy(&obj, mem::Base() + list + 4 + i * 4, 4);
        if (!Read32(obj, vt) || vt < kRdata || vt >= kRdataEnd || !Read32(vt + 0x7C, slot) || slot != kUnitBox) continue;
        if (!Read32(obj + 0x118, model) || !Read32(model + 0x3C, node) || !Readable(node + 0x38, 0x3C)) continue;
        gpu::Craft& c = out[n];
        c = {};
        c.id = obj;
        std::memcpy(c.pos, mem::Base() + node + 0x68, 12);
        if (!Finite(c.pos, 3, 1e6f)) continue;
        if (Readable(model + 0x60, 24)) {
            float box[6];
            std::memcpy(box, mem::Base() + model + 0x60, sizeof(box));
            if (Finite(box, 6, 1e6f)) c.size = std::fmax(box[3] - box[0], box[5] - box[2]);
        }
        // the flight direction since the last check, once it has moved a little
        float dir[3] = {};
        bool have_dir = false;
        auto it = g_last.find(obj);
        if (it == g_last.end()) {
            std::memcpy(g_last[obj].pos, c.pos, 12);
        } else {
            float* lp = it->second.pos;
            float d[3] = {c.pos[0] - lp[0], c.pos[1] - lp[1], c.pos[2] - lp[2]};
            float l = std::sqrt(Dot(d, d));
            if (l > 50.0f) {
                std::memcpy(lp, c.pos, 12);  // moved, not flown
            } else if (l > 0.4f) {
                for (int k = 0; k < 3; k++) dir[k] = d[k] / l;
                have_dir = true;
                std::memcpy(lp, c.pos, 12);
            }
        }
        // the search counts only a direction that has turned since the unit's last check: straight flight would
        // let a block that merely points the same way pass
        bool turned = false;
        if (have_dir && g_found < 0) {
            float* cd = g_last[obj].checked;
            if (Dot(cd, dir) < 0.996f) {
                std::memcpy(cd, dir, 12);
                turned = true;
            }
        }
        if (g_found < 0) {
            if (turned && checks_left > 0) {
                checks_left--;
                Check(obj, model, node, dir);
            }
        } else {
            int cols = g_found & 1, s16 = (g_found >> 1) & 1, rest = g_found >> 2;
            int base = rest / kOffsets;
            uint32_t off = uint32_t(rest % kOffsets) * 4;
            const uint8_t* b = BasePtr(base, obj, model, node);
            float ax[3][3];
            if (b && Axes(b + off, s16, cols, ax)) {
                // the wings: of the two others, the one level while the plane flies level along its forward axis
                int o1 = (g_fwd + 1) % 3, o2 = (g_fwd + 2) % 3;
                if (g_wing < 0 && have_dir && std::fabs(dir[1]) < 0.15f && std::fabs(Dot(ax[g_fwd], dir)) > 0.97f) {
                    int w = std::fabs(ax[o1][1]) < std::fabs(ax[o2][1]) ? o1 : o2;
                    if (++g_wing_votes[w] >= 200) {
                        g_wing = w;
                        LOGR("aircraft: axis %d along the wings", w);
                    }
                }
                if (g_wing >= 0) {
                    std::memcpy(c.axes[0], ax[g_fwd], 12);
                    std::memcpy(c.axes[1], ax[g_wing], 12);
                    std::memcpy(c.axes[2], ax[3 - g_fwd - g_wing], 12);
                    c.axes_ok = true;
                }
            }
        }
        n++;
    }
    if (g_found < 0 && g_samples) Decide();
    if (g_last.size() > 4096) g_last.clear();
    return n;
}

}  // namespace

void Init() { gpu::g_craft_source = Crafts; }

}  // namespace aircraft
