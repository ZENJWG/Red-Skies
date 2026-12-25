#pragma once
// Smoke trails as ribbons of volume (docs/GUIDE.md, Particles): the smoke of a damaged aircraft, a rocket's or a burning
// fragment's trail. Each is a line of points left in the air by its source. A point starts with part of the source's own
// motion, is braked by the air, carried by the wind and lifted by its heat, and widens as the air mixes in; between two
// points a length of smoke (volume_fx.h, a VK_CAPSULE blob) whose noise is kept with the smoke it was born in, so the
// trail is one body, however fast its source flies, and not a string of puffs.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <vector>

#include "volume_fx.h"

namespace gpu {

class FxRibbons {
public:
    static constexpr size_t kMaxTrails = 64, kMaxPoints = 128, kMaxBlobs = 1500;
    struct Look {
        float radius = 1;       // at birth
        float grow = 3;         // its radius at its end over that
        float life = 4;         // seconds
        float dense = 1;        // optical depth across it at birth
        float col[3] = {.1f, .1f, .1f};
        float lift = 1;         // the speed its heat lifts it at first, units a second
        float churn = 1;        // how unsteady the air it is left in is (a propeller's wash)
    };
    // the source at pos now. A trail is known by its key (never 0); one not fed for a while is let go, and the same key
    // then starts another
    void Feed(uint64_t key, const float pos[3], const float vel[3], const Look& k, double now) {
        Trail* t = nullptr;
        for (Trail& x : trails_)
            if (x.key == key && now - x.fed < kGap) t = &x;
        if (!t) {
            if (trails_.size() >= kMaxTrails) return;
            trails_.push_back({});
            t = &trails_.back();
            t->key = key;
            Begin(*t, k);
        }
        Add(*t, pos, vel, k, now);
    }
    // the same for a source without a name: the trail whose newest point is nearest within reach goes on to pos
    void FeedNear(const float pos[3], float reach, const Look& k, double now) {
        Trail* best = nullptr;
        float d = reach * reach;
        for (Trail& x : trails_) {
            if (x.key || now - x.fed > kGap || x.pts.empty()) continue;
            const float e = Dist2(x.pts.back().p, pos);
            if (e < d) d = e, best = &x;
        }
        if (!best) {
            if (trails_.size() >= kMaxTrails) return;
            trails_.push_back({});
            best = &trails_.back();
            Begin(*best, k);
        }
        const float still[3] = {};
        Add(*best, pos, still, k, now);
    }
    // how far pos is from the nearest unnamed trail's newest point
    float Off(const float pos[3]) const {
        float d = 1e12f;
        for (const Trail& x : trails_)
            if (!x.key && !x.pts.empty()) d = std::min(d, Dist2(x.pts.back().p, pos));
        return d;
    }
    void Clear() { trails_.clear(); }
    void Step(float dt, const float wind[3]) {
        for (Trail& t : trails_) {
            for (Point& p : t.pts) {
                p.age += dt;
                const float hold = 1.0f - std::exp(-2.6f * dt);
                const float rise = p.k.lift * std::exp(-p.age * 0.45f);
                // (the air it was left in turning: no two points of it alike, neighbours nearly)
                const float s = t.seed + p.s * 0.045f, a = p.age * 0.5f;
                const float stir = p.k.churn * 1.3f * std::exp(-p.age * 0.35f);
                const float want[3] = {wind[0] + stir * std::sin(s * 2.1f + a), wind[1] + rise + stir * 0.6f * std::sin(s * 2.9f + 1.7f - a),
                                       wind[2] + stir * std::cos(s * 1.7f + a * 1.3f)};
                for (int c = 0; c < 3; c++) p.v[c] += (want[c] - p.v[c]) * hold, p.p[c] += p.v[c] * dt;
            }
            while (!t.pts.empty() && t.pts.front().age >= t.pts.front().k.life) t.pts.pop_front();
        }
        std::erase_if(trails_, [](const Trail& t) { return t.pts.empty(); });
    }
    // the lengths of them all: farther off, longer ones
    void Blobs(const float eye[3], std::vector<VolumeFx::Blob>& out) const {
        size_t total = 0;
        for (const Trail& t : trails_) total += t.pts.size();
        const float over = std::max(1.0f, float(total) / float(kMaxBlobs));
        for (const Trail& t : trails_) {
            const size_t n = t.pts.size();
            for (size_t i = 0; i + 1 < n;) {
                const Point& a = t.pts[i];
                const float d = std::sqrt(Dist2(a.p, eye));
                // (the head, fresh from its source, never thinned out: the points are let go from the tail, and which
                // ones are kept goes by their own numbers, so the trail does not shimmer as it moves)
                // (and none much shorter than it is wide: crooked, their joints cut each other)
                const float apart = std::max((t.pts[i + 1].s - a.s), 0.1f), wide = Radius(a) * 1.3f;
                uint32_t every = 1;
                while (every < 16 && apart * float(every) < wide) every *= 2;
                while (every < 16 && (d > 250.0f * float(every) || over > float(every))) every *= 2;
                size_t j = i + 1;
                while (j + 1 < n && (t.pts[j].n % every) != 0) j++;
                Length(t, a, t.pts[j], out);
                i = j;
                if (out.size() >= kMaxBlobs) return;
            }
        }
    }
    size_t Trails() const { return trails_.size(); }

private:
    static constexpr double kGap = 0.35;  // not fed for this long: ended
    struct Point {
        float p[3], v[3], born[3];
        float age = 0, s = 0;  // how far along the trail
        uint32_t n = 0;
        Look k;
    };
    struct Trail {
        uint64_t key = 0;
        std::deque<Point> pts;
        double fed = 0;
        float seed = 0;
        float grain = 1;  // the size of its smoke's lumps when new: one for all of it, so that they run on along it
        uint32_t next = 0;
    };
    static float Dist2(const float a[3], const float b[3]) {
        float d = 0;
        for (int c = 0; c < 3; c++) d += (a[c] - b[c]) * (a[c] - b[c]);
        return d;
    }
    void Begin(Trail& t, const Look& k) {
        t.seed = float(std::fmod(double(count_++) * 0.61803399, 1.0)) * 50.0f;
        t.grain = std::max(k.radius, 0.2f);
    }
    static float Radius(const Point& p) {
        const float u = std::clamp(p.age / std::max(p.k.life, 0.05f), 0.0f, 1.0f);
        return p.k.radius * (1.0f + (p.k.grow - 1.0f) * std::pow(u, 0.6f));
    }
    static float Dense(const Point& p) {  // extinction at its middle: the same smoke in a wider and wider body, then gone
        const float u = std::clamp(p.age / std::max(p.k.life, 0.05f), 0.0f, 1.0f), r = Radius(p);
        const float in = std::clamp(p.age / 0.06f, 0.0f, 1.0f), out = 1.0f - std::clamp((u - 0.35f) / 0.65f, 0.0f, 1.0f);
        return p.k.dense * in * out * out * (3 - 2 * out) * std::sqrt(p.k.radius / r) / r;
    }
    void Add(Trail& t, const float pos[3], const float vel[3], const Look& k, double now) {
        t.fed = now;
        float s = 0;
        if (!t.pts.empty()) {
            const float d = std::sqrt(Dist2(t.pts.back().p, pos));
            if (d < std::max(k.radius * 0.9f, 0.8f)) return;
            if (d > 90.0f) t.pts.clear();  // (a source put somewhere else)
            else s = t.pts.back().s + d;
        }
        if (t.pts.size() >= kMaxPoints) t.pts.pop_front();
        Point p{};
        for (int c = 0; c < 3; c++) p.p[c] = p.born[c] = pos[c], p.v[c] = vel[c];
        p.s = s, p.n = t.next++, p.k = k;
        t.pts.push_back(p);
    }
    static void Length(const Trail& t, const Point& a, const Point& b, std::vector<VolumeFx::Blob>& out) {
        VolumeFx::Blob o{};
        const float ra = Radius(a), rb = Radius(b), da = Dense(a), db = Dense(b);
        if (std::max(da, db) < 1e-4f) return;
        float len2 = 0;
        for (int c = 0; c < 3; c++) {
            o.pos[c] = (a.p[c] + b.p[c]) * 0.5f;
            o.alb[c] = (a.k.col[c] + b.k.col[c]) * 0.5f;
            const float h = (b.p[c] - a.p[c]) * 0.5f;
            (c == 0 ? o.cool : c == 1 ? o.bias : o.pad[0]) = h;
            len2 += h * h;
            o.c0[c] = a.born[c], o.c1[c] = b.born[c];
        }
        if (len2 < 1e-4f) return;
        o.r = std::max(ra, rb);
        o.ext = std::max(da, db);
        o.life = da, o.seed = db;
        o.c0[3] = ra, o.c1[3] = rb;
        o.pad[1] = t.grain;
        o.kind = 3;  // VK_CAPSULE
        // (its smoke reaches 1.35 radii from its line, half a radius past each end, where it joins the next)
        o.reach = std::sqrt(len2) + o.r * 1.45f;
        out.push_back(o);
    }
    std::vector<Trail> trails_;
    uint32_t count_ = 1;
};

}  // namespace gpu
