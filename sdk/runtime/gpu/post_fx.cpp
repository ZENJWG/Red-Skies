#include "gpu/post_fx.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace gpu {

CraftSource g_craft_source;
GameClock g_game_clock;

std::atomic<uint32_t> g_glow_seen[2];
void NoteGlowSeen(int kind) { g_glow_seen[kind & 1]++; }
void TakeGlowSeen(uint32_t out[2]) {
    out[0] = g_glow_seen[0].exchange(0);
    out[1] = g_glow_seen[1].exchange(0);
}

namespace {

float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
float Len(const float* a) { return std::sqrt(Dot(a, a)); }
float Smooth(float e0, float e1, float x) {
    float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

}  // namespace

// how hot the air is at p, 0 to 1: a fire's or an explosion's
float Contrails::HeatAt(const float p[3]) const {
    float heat = 0;
    for (size_t i = 0; i + 4 < hot_.size(); i += 5) {
        const float* h = hot_.data() + i;
        const float o[3] = {h[0] - p[0], h[1] - p[1], h[2] - p[2]};
        if (h[3] > 0) heat = std::max(heat, h[4] * (1 - Smooth(0.4f, 1.0f, Len(o) / h[3])));
    }
    return heat;
}

void Contrails::Update(const Craft* c, size_t n, double now, float dt, const float* cloud, const float* damp,
                       const float* smoke, size_t smokes) {
    if (now < now_ || now - now_ > 0.5) { tracks_.clear(); orphans_.clear(); }
    now_ = now;
    dt = std::clamp(dt, 1e-3f, 0.1f);
    fastest_ = 0;
    highest_g_ = 0;
    emitting_ = 0;
    with_axes_ = false;
    in_cloud_ = 0;
    in_damp_ = 0;
    over_sea_ = 0;
    game_trails_ = 0;
    std::erase_if(game_tips_, [&](const auto& kv) { return now - std::max(kv.second.side[0].at, kv.second.side[1].at) > 1.0; });
    for (size_t i = 0; i < n; i++) {
        const Craft& cr = c[i];
        Track& tr = tracks_[cr.id];
        tr.seen = now;
        if (!tr.have_pos) {
            std::memcpy(tr.pos, cr.pos, sizeof(tr.pos));
            tr.have_pos = true;
            continue;
        }
        // the game moves its units on its own frames: a frame that did not move this one says nothing of its speed,
        // and counting it as a stop and a jump made the turns' g and the bank shake. The time is kept until it moves
        tr.wait += dt;
        bool moved = cr.pos[0] != tr.pos[0] || cr.pos[1] != tr.pos[1] || cr.pos[2] != tr.pos[2];
        if (moved && tr.wait > 0.25f) {  // a long pause (a menu, a load): start again from here
            std::memcpy(tr.pos, cr.pos, sizeof(tr.pos));
            tr.wait = 0;
            tr.have_vel = false;
            tr.intensity = tr.wet = 0;
            tr.head_on[0] = tr.head_on[1] = false;
            for (auto& t : tr.tips) t.clear();
            continue;
        }
        if (moved) {
            float step = std::max(tr.wait, 1e-3f);
            tr.wait = 0;
            float v[3];
            for (int k = 0; k < 3; k++) v[k] = (cr.pos[k] - tr.pos[k]) / step;
            std::memcpy(tr.pos, cr.pos, sizeof(tr.pos));
            if (Len(v) > 600.0f) {  // moved, not flown: a respawn, a cut
                tr.have_vel = false;
                tr.intensity = 0;
                tr.head_on[0] = tr.head_on[1] = false;
                for (auto& t : tr.tips)
                    if (!t.empty()) orphans_.push_back(std::move(t)), t.clear();
                continue;
            }
            if (!tr.have_vel) {
                std::memcpy(tr.vel, v, sizeof(v));
                std::fill(tr.acc, tr.acc + 3, 0.0f);
                tr.have_vel = true;
                continue;
            }
            float kv = 1 - std::exp(-step * 20.0f), ka = 1 - std::exp(-step * 10.0f);
            float old[3];
            std::memcpy(old, tr.vel, sizeof(old));
            for (int k = 0; k < 3; k++) {
                tr.vel[k] += (v[k] - tr.vel[k]) * kv;
                tr.acc[k] += ((tr.vel[k] - old[k]) / step - tr.acc[k]) * ka;
            }
        }
        if (!tr.have_vel) continue;
        tr.speed = Len(tr.vel);
        if (tr.speed < 1e-3f || tr.wait > 0.15f) { tr.intensity = tr.wet = 0; tr.head_on[0] = tr.head_on[1] = false; continue; }
        float dir[3] = {tr.vel[0] / tr.speed, tr.vel[1] / tr.speed, tr.vel[2] / tr.speed};
        // the turn's pull: the acceleration across the flight path, in g (the game's units are about metres)
        float along = Dot(tr.acc, dir);
        float side[3] = {tr.acc[0] - dir[0] * along, tr.acc[1] - dir[1] * along, tr.acc[2] - dir[2] * along};
        float g = Len(side) / 9.81f;
        tr.g += (g - tr.g) * (1 - std::exp(-dt * 10.0f));
        fastest_ = std::max(fastest_, tr.speed);
        if (tr.speed > 25.0f) highest_g_ = std::max(highest_g_, tr.g);
        // Condensation is local, not a global humidity or altitude effect. Unknown density is dry.
        const float cloud_density = cloud ? cloud[i] : 0.0f;
        const float cloud_in = Smooth(0.12f, 0.40f, cloud_density);
        float mist_in = 0, smoke_in = 0;
        {
            mist_in = Smooth(0.20f, 0.65f, damp ? damp[i * 2] : 0.0f);
            for (size_t s = 0; s < smokes && smoke; ++s) {
                const float* sp = smoke + s * 4;
                const float o[3] = {sp[0]-cr.pos[0], sp[1]-cr.pos[1], sp[2]-cr.pos[2]};
                const float r = sp[3];
                if (!(r > 0) || Dot(o,dir) < -0.15f*r) continue; // not the aircraft's own trailing smoke
                const float dist2 = Dot(o,o);
                if (dist2 >= r*r) continue; // require actual overlap, not a padded sphere around the puff
                smoke_in = std::max(smoke_in, 1-Smooth(0.25f,0.85f,std::sqrt(dist2)/r));
            }
        }
        if (cloud_in > 0.05f) ++in_cloud_;
        if (turn_vapour_ >= 0 && std::max(mist_in,smoke_in) > 0.05f) ++in_damp_;
        const float heat = tune_.dynamic ? HeatAt(cr.pos) : 0.0f;
        const float dry = 1 - 0.85f * heat;
        const float in_cloud = tune_.contrails ? cloud_in * tune_.density : 0.0f;
        const float in_damp = turn_vapour_ >= 0 ? std::max(mist_in, 0.7f * smoke_in) * tune_.vapour_density : 0.0f;
        const float in = std::max(in_cloud, in_damp);
        const float speed = Smooth(40.0f, 95.0f, tr.speed);
        const float load = 0.24f + 0.76f*Smooth(1.3f, 5.5f, tr.g);
        const float want = in > 0.015f && (cr.size <= 0 || cr.size <= 45.0f) ? 0.65f*in*speed*load*dry : 0.0f;
        tr.wet = in;
        tr.water = 0;
        // Stop depositing instantly on exit. Already deposited points dissipate independently.
        tr.intensity = want > 0 ? tr.intensity + (want-tr.intensity)*(1-std::exp(-dt*16.0f)) : 0.0f;

        // the wings: the plane's own axes when the game's turn of it was found (src/common/aircraft.cpp), else from
        // the flight: a plane turns by banking its lift into the turn, so the wings lie across the lift, the pull
        // across the path plus what holds it up against gravity
        float wing[3] = {-dir[2], 0, dir[0]};  // nothing known yet: level wings across the flight path
        float wl = Len(wing);
        if (cr.axes_ok) {
            std::memcpy(wing, cr.axes[1], sizeof(wing));
            std::memcpy(tr.bank_wing, wing, sizeof(wing));
            wl = 1;
            with_axes_ = true;
        } else {
            float up = 9.81f - dir[1] * 9.81f * dir[1];  // gravity's share across the path, upward
            float lift[3] = {side[0] - dir[0] * dir[1] * 9.81f, side[1] + up, side[2] - dir[2] * dir[1] * 9.81f};
            float w[3] = {dir[1] * lift[2] - dir[2] * lift[1], dir[2] * lift[0] - dir[0] * lift[2],
                          dir[0] * lift[1] - dir[1] * lift[0]};
            float l = Len(w);
            if (l > 1e-3f) {
                for (float& x : w) x /= l;
                if (Dot(w, tr.bank_wing) < 0) for (float& x : w) x = -x;  // the same tip stays the same side
                float kb = Len(tr.bank_wing) < 0.5f ? 1.0f : 1 - std::exp(-dt * 16.0f);
                for (int k = 0; k < 3; k++) tr.bank_wing[k] += (w[k] - tr.bank_wing[k]) * kb;
                float bl = Len(tr.bank_wing);
                if (bl > 1e-4f) for (float& x : tr.bank_wing) x /= bl;
            }
            if (Len(tr.bank_wing) > 0.5f) {
                std::memcpy(wing, tr.bank_wing, sizeof(wing));
                wl = 1;
            }
        }
        if (wl < 1e-4f) continue;
        for (float& x : wing) x /= wl;
        float half = cr.size > 2.0f && cr.size < 60.0f ? std::clamp(cr.size * 0.45f, 3.0f, 9.0f) : 5.5f;
        // the game's own wing trails: how strong each tip's is in this air
        const GameTips* gt = nullptr;
        if (auto it = game_tips_.find(cr.id); it != game_tips_.end()) gt = &it->second;
        float own[2] = {};
        for (int s = 0; s < 2; s++)
            if (gt && tune_.contrails && now - gt->side[s].at < 0.15 && now >= gt->side[s].at)
                own[s] = 0.75f * tune_.density * (0.55f + 0.45f * speed) *
                         (tune_.dynamic ? (1 + 1.4f * cloud_in + 0.8f * mist_in + 0.5f * smoke_in) * dry : 1.0f);
        if (own[0] > 0 || own[1] > 0) game_trails_++;
        for (int s = 0; s < 2; s++) tr.tip[s] += (own[s] - tr.tip[s]) * (1 - std::exp(-dt * 12.0f));
        const bool any = tr.intensity > 0.02f || tr.tip[0] > 0.02f || tr.tip[1] > 0.02f;
        if (any) emitting_++;
        // each tip as it is now, and a point left of it every so often while it trails (a long lived trail's farther
        // apart, 1/20 to 1/9 s) or the last one did
        float apart = 0.05f;
        for (int s = 0; s < 2; s++) {
            const float sign = s ? 1.0f : -1.0f;
            Point& p = tr.head[s];
            const bool known = gt && now - gt->side[s].at < 0.15;
            for (int k = 0; k < 3; k++)
                p.p[k] = known ? gt->side[s].end[k]
                               : cr.pos[k] + wing[k] * (tr.out[s] > 0 ? tr.out[s] : half) * sign -
                                     dir[k] * (tr.out[s] > 0 ? tr.back[s] : 1.5f + tr.speed * 0.02f);
            if (known && gt->side[s].at == now) {
                const float d[3] = {p.p[0] - cr.pos[0], p.p[1] - cr.pos[1], p.p[2] - cr.pos[2]};
                tr.back[s] = -Dot(d, dir);
                tr.out[s] = std::sqrt(std::max(Dot(d, d) - tr.back[s] * tr.back[s], 0.01f));
            }
            const float sum = tr.intensity + tr.tip[s];
            // whose it is: the vapour's share of it (the rest the contrail's)
            const float cond = in_cloud + in_damp > 1e-4f ? in_damp / (in_cloud + in_damp) : 0.0f;
            const float share = sum > 1e-4f ? tr.intensity * cond / sum : 0.0f;
            const float trail = sum > 1e-4f ? tr.tip[s] / sum : 0.0f;
            const float widen = tune_.dynamic ? 1 + 0.6f * std::max(cloud_in, mist_in) + 0.3f * smoke_in - 0.4f * heat : 1.0f;
            const float last = tune_.dynamic ? (1 + 0.4f * cloud_in + 0.2f * mist_in) * (1 - 0.5f * heat) : 1.0f;
            p.wide = (tune_.width + (tune_.vapour_width - tune_.width) * share) * widen;
            p.life = std::clamp((kLife + (kTrailLife - kLife) * trail) *
                                (tune_.length + (tune_.vapour_length - tune_.length) * share) * last, 0.1f, 6.0f);
            p.t = now;
            p.a = sum > 0.02f ? std::min(sum, 3.0f) : 0.0f;
            p.water = tr.water;
            tr.head_on[s] = p.a > 0;
            apart = std::max(apart, std::clamp(p.life / 14.0f, 0.05f, 0.11f));
        }
        const bool last_on = (!tr.tips[0].empty() && tr.tips[0].back().a > 0.02f) ||
                             (!tr.tips[1].empty() && tr.tips[1].back().a > 0.02f);
        if ((any && now - tr.last_emit >= apart) || (!any && last_on)) {
            tr.last_emit = now;
            for (int s = 0; s < 2; s++) tr.tips[s].push_back(tr.head[s]);
        }
    }
    // what hot air passes over what was left before
    if (tune_.dynamic && !hot_.empty()) {
        const float keep = std::exp(-dt * 7.0f);
        auto dry_out = [&](std::vector<Point>& pts) {
            for (Point& p : pts)
                if (p.a > 0)
                    if (const float h = HeatAt(p.p); h > 0.01f) p.a *= 1 + (keep - 1) * h;
        };
        for (auto& [id, tr] : tracks_)
            for (auto& t : tr.tips) dry_out(t);
        for (auto& t : orphans_) dry_out(t);
    }
    // units gone: their trails fade on their own
    for (auto it = tracks_.begin(); it != tracks_.end();) {
        if (now - it->second.seen > 0.5) {
            for (auto& t : it->second.tips)
                if (!t.empty()) orphans_.push_back(std::move(t));
            it = tracks_.erase(it);
        } else {
            ++it;
        }
    }
    auto prune = [&](std::vector<Point>& pts) {
        size_t k = 0;
        while (k < pts.size() && now - pts[k].t > pts[k].life) k++;
        if (k) pts.erase(pts.begin(), pts.begin() + long(k));
    };
    for (auto& [id, tr] : tracks_)
        for (auto& t : tr.tips) prune(t);
    for (auto& t : orphans_) prune(t);
    orphans_.erase(std::remove_if(orphans_.begin(), orphans_.end(), [](const std::vector<Point>& t) { return t.size() < 2; }),
                   orphans_.end());
}

size_t Contrails::Flyers(Flyer* out, size_t max) const {
    size_t n = 0;
    for (const auto& [id, tr] : tracks_) {
        if (n >= max) break;
        if (!tr.have_vel || tr.speed < 20.0f || now_ - tr.seen > 0.05) continue;
        Flyer& f = out[n++];
        std::memcpy(f.pos, tr.pos, sizeof(f.pos));
        for (int k = 0; k < 3; k++) f.dir[k] = tr.vel[k] / tr.speed;
        f.speed = tr.speed;
    }
    return n;
}

uint32_t Contrails::Segments(float* out, const float eye[3]) const {
    struct Seg {
        const Point* a;
        const Point* b;
        float score;
    };
    std::vector<Seg> segs;
    auto add = [&](const std::vector<Point>& pts, const Point* head = nullptr) {
        for (size_t i = 1; i < pts.size(); i++) {
            const Point& a = pts[i - 1];
            const Point& b = pts[i];
            if (a.a < 0.01f && b.a < 0.01f) continue;
            if (b.t-a.t > 0.2 || b.t < a.t) continue; // never connect separate encounters
            float age = std::min(float(now_ - a.t) / a.life, 1.0f);
            float d[3] = {a.p[0] - eye[0], a.p[1] - eye[1], a.p[2] - eye[2]};
            segs.push_back({&a, &b, std::max(a.a, b.a) * (1 - age) / (1 + Len(d) / 150.0f)});
        }
        // from the last point to the wing
        if (head && !pts.empty() && pts.back().t < head->t && head->t - pts.back().t < 0.2 && head->t == now_) {
            float d[3] = {head->p[0] - eye[0], head->p[1] - eye[1], head->p[2] - eye[2]};
            segs.push_back({&pts.back(), head, std::max(pts.back().a, head->a) / (1 + Len(d) / 150.0f)});
        }
    };
    for (const auto& [id, tr] : tracks_)
        for (int s = 0; s < 2; s++) add(tr.tips[s], tr.head_on[s] ? &tr.head[s] : nullptr);
    for (const auto& t : orphans_) add(t);
    std::sort(segs.begin(), segs.end(), [](const Seg& x, const Seg& y) { return x.score > y.score; });
    uint32_t n = uint32_t(std::min<size_t>(segs.size(), kSegments));
    for (uint32_t i = 0; i < n; i++) {
        const Seg& s = segs[i];
        float age0 = float(now_ - s.a->t), age1 = float(now_ - s.b->t);
        // Narrow, short-lived condensation tubes; water share is reserved (always zero).
        float wv = 0.5f * (s.a->water + s.b->water);
        auto radius = [&](const Point& p, float age) {
            return p.wide * (0.13f + 0.55f * std::sqrt(std::clamp(age / p.life, 0.0f, 1.0f)));
        };
        auto fade = [&](const Point& p, float age) {
            float life = p.life * (1 - 0.4f * wv);
            return 0.42f * p.a * std::pow(std::max(1 - age / life, 0.0f), 1.8f);
        };
        float* o = out + i * 12;
        o[0] = s.a->p[0], o[1] = s.a->p[1], o[2] = s.a->p[2], o[3] = radius(*s.a, age0);
        o[4] = s.b->p[0], o[5] = s.b->p[1], o[6] = s.b->p[2], o[7] = radius(*s.b, age1);
        // Keep existing tube layout; water share is now zero.
        o[8] = fade(*s.a, age0), o[9] = fade(*s.b, age1);
        o[10] = age0, o[11] = age1 + 4.0f * std::round(std::clamp(wv, 0.0f, 1.0f) * 15.0f);
    }
    return n;
}

// k[16] of constants a pass; t0 to t2 its sources; s0 linear, s1 point (the blit samplers). The world's colour is
// display referred (sRGB): the passes work in linear light (^2.2) and go back
const char* kPostHlsl = R"(
cbuffer P : register(b1) { float4 k[16]; };
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);
Texture2D<float4> t3 : register(t3);  // the depth, for the composite's shockwaves (else null)
SamplerState ls : register(s0);
SamplerState ps : register(s1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float3 lin(float3 c) { return pow(max(c, 0), 2.2); }
float3 srgb(float3 c) { return pow(max(c, 0), 1.0 / 2.2); }
float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float hash13(float3 p) { p = frac(p * 0.1031); p += dot(p, p.zyx + 31.32); return frac((p.x + p.y) * p.z); }
float vnoise(float3 p) {
    float3 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = lerp(lerp(hash13(i), hash13(i + float3(1, 0, 0)), f.x), lerp(hash13(i + float3(0, 1, 0)), hash13(i + float3(1, 1, 0)), f.x), f.y);
    float b = lerp(lerp(hash13(i + float3(0, 0, 1)), hash13(i + float3(1, 0, 1)), f.x), lerp(hash13(i + float3(0, 1, 1)), hash13(i + float3(1, 1, 1)), f.x), f.y);
    return lerp(a, b, f.z);
}
// a world place from a pixel's ndc and stored depth (reversed: the console's z / w is 1 - d; 0 the far sky);
// m: inverse(View x Projection) in k[i] to k[i + 3]
float3 world(int i, float2 ndc, float d) {
    float4 c = float4(ndc, d > 0 ? 1 - d : 0.999999, 1);
    float4 q = float4(dot(k[i], c), dot(k[i + 1], c), dot(k[i + 2], c), dot(k[i + 3], c));
    return q.xyz / q.w;
}

// ---- contrails: k0-3 inverse(View x Projection), k4 eye + count, k5 sun dir + time, k6 sun colour, k7 ambient,
// k8 1 / size, depth size over the target's; t0 scene, t1 depth, t2 the tubes (3 texels each)
float4 pscontrail(float4 pos : SV_Position) : SV_Target {
    float4 c = t0.Load(int3(pos.xy, 0));
    float d = t1.Load(int3(pos.xy * k[8].zw, 0)).r;
    float2 ndc = float2(pos.x * k[8].x * 2 - 1, 1 - pos.y * k[8].y * 2);
    float3 e = k[4].xyz;
    float3 p = world(0, ndc, d);
    float3 dir = p - e;
    float tmax = length(dir);
    dir /= max(tmax, 1e-3);
    if (d <= 0) tmax = 1e7;
    float3 col = lin(c.rgb);
    float3 sun = normalize(k[5].xyz + 1e-6);
    float fwd = pow(saturate(dot(dir, sun)), 6.0);
    float3 vap = k[7].rgb * 0.95 + k[6].rgb * (0.7 + 0.8 * fwd);
    uint count = uint(k[4].w);
    for (uint i = 0; i < count; i++) {
        float4 A = t2.Load(int3(3 * i, 0, 0));
        float4 B = t2.Load(int3(3 * i + 1, 0, 0));
        float4 C = t2.Load(int3(3 * i + 2, 0, 0));
        float3 u = B.xyz - A.xyz;
        float3 w0 = e - A.xyz;
        float b = dot(dir, u), cc = max(dot(u, u), 1e-6), dd = dot(dir, w0), ee = dot(u, w0);
        float den = cc - b * b;
        float s = den > 1e-6 ? saturate((ee - b * dd) / den) : 0;
        float t = clamp(s * b - dd, 0, tmax);
        s = saturate(dot(e + dir * t - A.xyz, u) / cc);
        float3 q = A.xyz + u * s;
        float dist = length(e + dir * t - q);
        float r = lerp(A.w, B.w, s);
        if (dist > r * 2.5 || t <= 0) continue;
        float a = lerp(C.x, C.y, s);
        float wv = floor(C.w * 0.25) / 15.0;  // water vapour (low over the sea): finer, whiter, cooler
        float n = vnoise(q * lerp(0.22, 0.55, wv) + float3(0, k[5].w * 0.6, 0)) * 0.7 + vnoise(q * lerp(0.7, 1.9, wv)) * 0.3;
        float dens = a * exp(-dist * dist / (r * r) * 2.0) * (lerp(0.45, 0.3, wv) + lerp(1.1, 1.4, wv) * n);
        dens *= saturate((tmax - t) / max(r, 0.5));  // soft where it meets a surface
        float op = 1 - exp(-dens * 0.9);
        float3 spray = (k[7].rgb * 1.1 + k[6].rgb * (0.8 + 1.0 * fwd)) * float3(0.93, 0.97, 1.0);
        col = lerp(col, lerp(vap, spray, wv), saturate(op));
    }
    return float4(srgb(col), c.a);
}

)" R"(
// ---- exhaust haze: k0-3 inverse(View x Projection), k4 eye + count, k5 1 / size, depth scale, k6 time, strength;
// t0 scene, t1 depth, t2 the tubes (2 texels each: start + radius, end + strength)
float4 pshaze(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * k[5].xy;
    float d = t1.Load(int3(pos.xy * k[5].zw, 0)).r;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float3 e = k[4].xyz;
    float3 p = world(0, ndc, d);
    float3 dir = p - e;
    float tmax = d > 0 ? length(dir) : 1e7;
    dir = normalize(dir);
    float2 off = 0;
    uint count = uint(k[4].w);
    for (uint i = 0; i < count; i++) {
        float4 A = t2.Load(int3(2 * i, 0, 0));
        float4 B = t2.Load(int3(2 * i + 1, 0, 0));
        float3 u = B.xyz - A.xyz;
        float3 w0 = e - A.xyz;
        float b = dot(dir, u), cc = max(dot(u, u), 1e-6), dd = dot(dir, w0), ee = dot(u, w0);
        float den = cc - b * b;
        float s = den > 1e-6 ? saturate((ee - b * dd) / den) : 0;
        float t = max(s * b - dd, 0);
        if (t >= tmax - 0.5) continue;  // the tube is behind what this pixel shows
        s = saturate(dot(e + dir * t - A.xyz, u) / cc);
        float3 q = A.xyz + u * s;
        float r = A.w * (0.6 + 0.8 * s);
        float dist = length(e + dir * t - q);
        if (dist > r) continue;
        float f = (1 - dist / r) * (1 - dist / r) * (1 - s) * B.w / max(t, 1.0);
        float3 nq = q * 1.7 - float3(0, k[6].x * 6.0, 0) + u * (k[6].x * -1.5);
        off += (float2(vnoise(nq), vnoise(nq + 19.1)) - 0.5) * f;
    }
    if (all(off == 0)) return t0.Load(int3(pos.xy, 0));
    return t0.SampleLevel(ls, uv + off * k[6].y, 0);
}

// Rain: k6 projected lateral velocity, forward velocity and aspect.
// k8..13 are pairs of overlapping inverse flow maps at three depths.
float streaks(float2 q, float2 flow, float scale, float4 field, float seed) {
    float2 p = (q*field.z + field.xy)*scale;
    float h = hash13(float3(floor(p),seed));
    float2 center = 0.31 + 0.38*frac(h*float2(13.7,29.3));
    float2 delta = frac(p)-center;
    float speed = length(flow);
    float2 axis = speed>1e-5 ? flow/speed : float2(0,1);
    float along = dot(delta,axis);
    float across = abs(dot(delta,float2(-axis.y,axis.x)));
    float size = scale*field.z;
    float width = max(k[5].y*0.8,0.00085)*size;
    float halfLen = min(0.26, max(width*1.5, speed*size*0.014));
    float alpha = (1-smoothstep(0,width,across))*(1-smoothstep(0.15*halfLen,halfLen,abs(along)));
    return alpha * step(0.48,h) * field.w;
}
)" R"(
// Lightning in a fixed vertical plane through the world strike. All strokes
// share a seed so the channel stays put through the secondary pulse.
float arcNoise(float h, float seed) {
    float cell = floor(h);
    return lerp(hash13(float3(cell,seed,1)), hash13(float3(cell+1,seed,1)), frac(h)) - 0.5;
}
float channelX(float h, float seed) {
    return (arcNoise(h*6,seed)*0.15 + arcNoise(h*23,seed+1)*0.054 +
            arcNoise(h*89,seed+2)*0.018 + arcNoise(h*201,seed+3)*0.006) * saturate(h*9);
}
float4 pslightning(float4 pos : SV_Position) : SV_Target {
    float4 src = t0.Load(int3(pos.xy,0));
    float2 ndc = pos.xy*k[5].xy*float2(2,-2)+float2(-1,1);
    float depth = t1.Load(int3(int2(pos.xy*k[5].zw),0)).r;
    float3 eye = k[4].xyz, top = k[6].xyz;
    float3 p = world(0,ndc,depth);
    float3 ray = normalize(world(0,ndc,0.5)-eye);
    float3 c = lin(src.rgb);
    float3 tint = float3(0.59,0.76,1);
    float power = k[4].w, age = k[6].w, seed = k[7].z;
    float3 normal = cross(ddx(p),ddy(p));
    if (depth > 0) {
        float3 n = normal * rsqrt(max(dot(normal,normal),1e-20));
        if (dot(n,ray)>0) n = -n;
        // A broad source in the clouds plus the closest portion of the channel.
        float3 sky = top-p;
        float3 bolt = sky;
        bolt.y = clamp(p.y+65,0,top.y)-p.y;
        float r2 = dot(bolt,bolt);
        float3 l = bolt * rsqrt(max(1,r2));
        float3 upLight = sky * rsqrt(max(1,dot(sky,sky)));
        float diffuse = (0.12+0.88*saturate(dot(n,upLight)))/(1+dot(sky,sky)/1700000);
        float direct = saturate(dot(n,l))/(1+r2/240000);
        float spec = pow(saturate(dot(reflect(ray,n),l)),28)*direct;
        float3 light = (0.035+sqrt(c))*(diffuse*0.78+direct*1.8)+spec*0.65;
        c += (1-saturate(c))*(1-exp(-light*tint*power));
    }
    float2 facing = k[7].xy;
    float denom = dot(ray.xz,facing);
    float dist = dot(top.xz-eye.xz,facing)/max(denom,0.001);
    float2 local = float2(dot(eye.xz+ray.xz*dist-top.xz,float2(facing.y,-facing.x)),eye.y+ray.y*dist)/top.y;
    float aa = clamp(dist*k[5].y/top.y,0.0005,0.009);
    [branch] if (denom > 0.01 && dist > 0 && (depth <= 0 || length(p-eye) > dist) &&
                 abs(local.x)<0.45 && local.y>=0 && local.y<1.08) {
        float h = local.y;
        float dx = abs(local.x-channelX(h,seed));
        float core = exp(-dx/(0.0012+aa)) * 4.5;
        float halo = 0.64*exp(-dx*83)+0.08*exp(-dx*14);
        float sparks = 0;
        [loop] for (uint i=0; i<6; ++i) {
            float s = seed+i*11;
            float start = 0.23+i*0.135+0.08*hash13(float3(s,2,3));
            float t = (start-h)/(0.10+0.22*hash13(float3(s,3,4)));
            if (t>=0 && t<1) {
                float f = channelX(start,seed)+((i&1u)==0 ? -1 : 1)*t*0.16;
                f += (arcNoise(t*10,s)+0.27*arcNoise(t*34,s))*0.042*saturate(t*8);
                float d = abs(local.x-f);
                core += exp(-d/(0.00055+aa))*(1-t)*1.15;
                halo += exp(-d*110)*(1-t)*0.10;
            }
            // Ionized flecks leave the channel, then fall and fade.
            [unroll] for (int j=0; j<3; ++j) {
                float y = start-0.09*j;
                if (abs(h-y)>0.27*age+0.04) continue;
                float2 v = float2(hash13(float3(s,j,5))-0.5,hash13(float3(s,j,6))-0.34)*0.45;
                float2 delta = local-float2(channelX(y,seed),y)-v*age+float2(0,age*age*0.42);
                delta -= v*clamp(dot(delta,v)/max(dot(v,v),0.0001),-0.012,0.0);
                sparks += exp(-length(delta)/(aa+0.0009));
            }
        }
        float veil = (1-smoothstep(0.88,1.08,h))*exp(-dist*0.00032);
        c += veil*((power*(core+halo)+sparks*age*exp(-age*12)*22)*tint + 0.28*core*power);
    }
    return float4(srgb(c),src.a);
}
float4 psrain(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * k[5].xy;
    float4 c0 = t0.Load(int3(pos.xy, 0));
    float3 c = lin(c0.rgb);
    float amount = k[4].w;
    int2 dp = int2(pos.xy * k[5].zw);
    float d = t1.Load(int3(dp, 0)).r;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float3 e = k[4].xyz;
    float dist = 1e6;
    if (d > 0) {
        float3 p = world(0, ndc, d);
        float2 px = k[5].xy * 2;
        float3 px1 = world(0, ndc + float2(px.x, 0), t1.Load(int3(dp + int2(2, 0), 0)).r);
        float3 py1 = world(0, ndc - float2(0, px.y), t1.Load(int3(dp + int2(0, 2), 0)).r);
        float3 n = normalize(cross(px1 - p, py1 - p) + 1e-6);
        float3 v = normalize(e - p);
        if (dot(n, v) < 0) n = -n;
        dist = length(p - e);
        float wet = amount * smoothstep(0.45, 0.85, n.y) * (1 - smoothstep(800, 2500, dist));
        float fres = pow(1 - saturate(dot(n, v)), 4);
        c = c * lerp(1, 0.72, wet) + k[7].rgb * (0.08 + 0.6 * fres) * wet;
    }
    // falling rain: three layers, each hidden behind what is nearer than it
    const float depthL[3] = {6, 18, 45};
    const float scaleL[3] = {15, 30, 56};
    float2 q = (uv-0.5)*float2(k[6].w,1);
    float2 projected = k[6].xy + q*k[6].z;
    float r = 0;
    [unroll] for (int i = 0; i < 3; i++) {
        if (dist < depthL[i]) continue;
        float2 flow = projected/depthL[i];
        float drops = streaks(q, flow, scaleL[i], k[8+2*i], i*17.0)
                    + streaks(q, flow, scaleL[i], k[9+2*i], i*17.0+8.0);
        r += drops*(0.55-0.13*i);
    }
    c = lerp(c, k[7].rgb * 1.2 + 0.15, saturate(r * amount * 0.35));
    return float4(srgb(c), c0.a);
}

// ---- depth of field. psfocus (1 x 1): t1 depth, t2 last focus; k0-3 inverse(View x Projection), k4 eye, easing,
// k5 depth size. The nearest of 25 taps in the middle of the screen
float4 psfocus(float4 pos : SV_Position) : SV_Target {
    float f = 1e6;
    [unroll] for (int y = -2; y <= 2; y++)
        [unroll] for (int x = -2; x <= 2; x++) {
            float2 uv = 0.5 + float2(x, y) * 0.02;
            float d = t1.Load(int3(uv * k[5].xy, 0)).r;
            if (d > 0) f = min(f, length(world(0, float2(uv.x * 2 - 1, 1 - uv.y * 2), d) - k[4].xyz));
        }
    float last = t2.Load(int3(0, 0, 0)).r;
    return last > 0 ? lerp(last, f, k[4].w) : f;
}
// psdof: t0 scene, t1 depth, t2 focus; k0-3 inverse(View x Projection), k4 eye, k5 1 / size, depth scale,
// k6 close-up from, fully at, widest blur (uv), aspect
float coc(float2 uv, float focus, float amount) {
    float d = t1.Load(int3(uv / k[5].xy * k[5].zw, 0)).r;
    float dist = d > 0 ? length(world(0, float2(uv.x * 2 - 1, 1 - uv.y * 2), d) - k[4].xyz) : 1e6;
    return amount * saturate((dist - focus * 1.5) / (focus * 3.0));
}
float4 psdof(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * k[5].xy;
    float4 c0 = t0.Load(int3(pos.xy, 0));
    float focus = t2.Load(int3(0, 0, 0)).r;
    float amount = smoothstep(k[6].x, k[6].y, focus);
    if (amount <= 0.001) return c0;
    float me = coc(uv, focus, amount);
    if (me <= 0.01) return c0;
    float3 sum = lin(c0.rgb);
    float wsum = 1;
    const float GA = 2.39996323;
    for (int i = 0; i < 16; i++) {
        float r = sqrt((i + 0.5) / 16);
        float a = i * GA;
        float2 o = float2(cos(a), sin(a)) * r * me * k[6].z * float2(1 / k[6].w, 1);
        float w = coc(uv + o, focus, amount);  // a sharp foreground tap does not bleed into the blur
        sum += lin(t0.SampleLevel(ls, uv + o, 0).rgb) * w;
        wsum += w;
    }
    return float4(srgb(sum / wsum), c0.a);
}

// ---- motion blur: k0-3 last frame's clip from this frame's, k4-7 inverse(View x Projection), k8 eye, k9 1 / size,
// depth size over the target's, k10 scale (shutter), longest (uv), sharp near, blurred from; t0 scene, t1 depth
float nearness(float2 uv, float2 px_to_depth) {
    float d = t1.Load(int3(uv / k[9].xy * px_to_depth, 0)).r;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float dist = d > 0 ? length(world(4, ndc, d) - k[8].xyz) : 1e6;
    return smoothstep(k[10].z, k[10].w, dist);
}
float4 psblur(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * k[9].xy;
    float4 c0 = t0.Load(int3(pos.xy, 0));
    float d = t1.Load(int3(pos.xy * k[9].zw, 0)).r;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float4 cc = float4(ndc, d > 0 ? 1 - d : 0.999999, 1);
    float4 pq = float4(dot(k[0], cc), dot(k[1], cc), dot(k[2], cc), dot(k[3], cc));
    if (pq.w <= 1e-6) return c0;
    float2 prev = pq.xy / pq.w;
    float2 mv = (ndc - prev) * float2(0.5, -0.5);  // in uv: from where it was to where it is
    float keep = nearness(uv, k[9].zw);
    mv *= k[10].x * keep;
    float l = length(mv);
    if (l > k[10].y) mv *= k[10].y / l;
    if (length(mv / k[9].xy) < 0.75) return c0;
    const int N = 12;
    float3 sum = lin(c0.rgb);
    float wsum = 1;
    float jit = hash13(float3(pos.xy, k[11].x)) - 0.5;
    for (int i = 0; i < N; i++) {
        float f = (i + 0.5 + jit) / N - 0.5;
        float2 u2 = uv + mv * f;
        // what is near (the followed plane) does not smear over the background
        float w = nearness(u2, k[9].zw);
        sum += lin(t0.SampleLevel(ls, u2, 0).rgb) * w;
        wsum += w;
    }
    return float4(srgb(sum / wsum), c0.a);
}

// ---- bloom: the frame to half size in linear light; alpha: the bright sky around the sun, the god rays' source.
// k0 1 / this size, depth size; k1 sun uv, on screen, aspect; k2-5 inverse(View x Projection); k6 eye, sky distance
float4 psbright(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * k[0].xy;
    float2 h = k[0].xy * 0.25;
    float3 c = lin(t0.SampleLevel(ls, uv + float2(-h.x, -h.y), 0).rgb) + lin(t0.SampleLevel(ls, uv + float2(h.x, -h.y), 0).rgb) +
               lin(t0.SampleLevel(ls, uv + float2(-h.x, h.y), 0).rgb) + lin(t0.SampleLevel(ls, uv + float2(h.x, h.y), 0).rgb);
    c *= 0.25;
    float d = t1.Load(int3(uv * k[0].zw, 0)).r;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float sky = d <= 0 ? 1 : smoothstep(k[6].w * 0.6, k[6].w, length(world(2, ndc, d) - k[6].xyz));
    float2 o = (uv - k[1].xy) * float2(k[1].w, 1);
    float near_sun = exp(-dot(o, o) * 6.0) * k[1].z;
    float src = sky * smoothstep(0.35, 0.85, luma(c)) * near_sun;
    return float4(c, src);
}
)" R"(
// k0 1 / the source's size, threshold (0: none), knee
float4 psdown(float4 pos : SV_Position) : SV_Target {
    // the target is half the source: this pixel's centre in the source's uv
    float2 tx = k[0].xy;
    float2 uv = pos.xy * 2 * tx;
    float3 c = t0.SampleLevel(ls, uv, 0).rgb * 0.5;
    c += t0.SampleLevel(ls, uv + float2(-tx.x, -tx.y), 0).rgb * 0.125;
    c += t0.SampleLevel(ls, uv + float2(tx.x, -tx.y), 0).rgb * 0.125;
    c += t0.SampleLevel(ls, uv + float2(-tx.x, tx.y), 0).rgb * 0.125;
    c += t0.SampleLevel(ls, uv + float2(tx.x, tx.y), 0).rgb * 0.125;
    if (k[0].z > 0) {  // the first step keeps what is bright, with a soft knee
        float l = luma(c);
        float knee = k[0].w;
        float soft = clamp(l - k[0].z + knee, 0, 2 * knee);
        soft = soft * soft / (4 * knee + 1e-5);
        c *= max(soft, l - k[0].z) / max(l, 1e-4);
    }
    return float4(c, 1);
}
// t0 the smaller level, t1 this level's own down step, t2 the exposure (1 x 1): k0 1 / the smaller level's size,
// spread; k1.x 1: the last step, alpha the exposure
float4 psup(float4 pos : SV_Position) : SV_Target {
    float2 tx = k[0].xy * k[0].z;
    float2 uv = pos.xy * k[0].xy * 0.5;
    float3 c = t0.SampleLevel(ls, uv, 0).rgb * 4;
    c += (t0.SampleLevel(ls, uv + float2(-tx.x, 0), 0).rgb + t0.SampleLevel(ls, uv + float2(tx.x, 0), 0).rgb +
          t0.SampleLevel(ls, uv + float2(0, -tx.y), 0).rgb + t0.SampleLevel(ls, uv + float2(0, tx.y), 0).rgb) * 2;
    c += t0.SampleLevel(ls, uv + float2(-tx.x, -tx.y), 0).rgb + t0.SampleLevel(ls, uv + float2(tx.x, -tx.y), 0).rgb +
         t0.SampleLevel(ls, uv + float2(-tx.x, tx.y), 0).rgb + t0.SampleLevel(ls, uv + float2(tx.x, tx.y), 0).rgb;
    c /= 16;
    c += t1.Load(int3(pos.xy, 0)).rgb;
    float a = k[1].x > 0 ? t2.Load(int3(0, 0, 0)).r : 1;
    return float4(c, a);
}
// god rays: t0 the half size frame (alpha the source). k0 sun uv, on screen, length; k1 decay, 1 / this size.
// Alpha: how much of the sun is in view, for the flare
float4 psrays(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * k[1].yz;
    float2 sun = k[0].xy;
    const int N = 48;
    float2 step = (sun - uv) * k[0].w / N;
    float jit = hash13(float3(pos.xy, 7.0));
    float2 p = uv + step * jit;
    float decay = 1, sum = 0;
    for (int i = 0; i < N; i++) {
        sum += t0.SampleLevel(ls, p, 0).a * decay;
        decay *= k[1].x;
        p += step;
    }
    float3 rays = sum / N * float3(1, 1, 1) * k[0].z;
    // the sun's own disc and a little around it
    float vis = 0;
    [unroll] for (int y = -2; y <= 2; y++)
        [unroll] for (int x = -2; x <= 2; x++)
            vis += t0.SampleLevel(ls, sun + float2(x, y) * 0.004, 0).a;
    vis = saturate(vis / 25 * 1.6) * k[0].z;
    return float4(rays, vis);
}
// auto exposure: t0 the half size frame, t1 last frame's exposure (1 x 1); k0 easing (0 to 1), key, lowest, highest.
// Half way to the key (the square root): a frame as bright as the game usually is stays as it is
float4 psexpose(float4 pos : SV_Position) : SV_Target {
    float sum = 0, wsum = 0;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
            float2 uv = (float2(x, y) + 0.5) / 16;
            float w = 1.5 - length(uv - 0.5);  // the middle counts more
            sum += log(max(luma(t0.SampleLevel(ls, uv, 0).rgb), 1e-3)) * w;
            wsum += w;
        }
    float avg = exp(sum / wsum);
    float want = clamp(sqrt(k[0].y / max(avg, 1e-3)), k[0].z, k[0].w);
    float last = t1.Load(int3(0, 0, 0)).r;
    return last > 0 ? lerp(last, want, k[0].x) : want;
}
// everything onto the frame: t0 the frame, t1 the bloom (alpha the exposure), t2 the god rays (alpha the sun's
// visibility). k0 1 / size, bloom strength, rays strength; k1 sun uv, on screen, aspect; k2 sun colour, flare on;
// k3 exposure on, flare strength; k4 film look, grain, vignette, time; k5 to k8 explosions' shockwaves (centre uv,
// radius, strength; k12 their shells' fronts, k13 their middles, as stored depths); k9 the region grade's shadow tint and strength, k10 its highlight tint and saturation, k11 lens
// softness, the grade's contrast and lift
float3 shoulder(float3 x) {
    float s = 0.8;
    return x <= s ? x : s + (1 - s) * (1 - exp(-(x - s) / (1 - s)));
}
float ring(float r, float at, float w) { return exp(-pow((r - at) / w, 2)); }
float4 pscomposite(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * k[0].xy;
    float2 asp1 = float2(k[1].w, 1);
    // shockwaves: a thin ring of bent air running out from each explosion, the frame behind it pushed outward. A
    // shell in the world: what lies in front of it (an aircraft between the camera and the blast) is not bent
    float2 duv = 0;
    uint dw = 0, dh = 0;
    t3.GetDimensions(dw, dh);
    float dscene = dw > 0 ? t3.Load(int3(min(uint2(uv * float2(dw, dh)), uint2(dw, dh) - 1), 0)).r : 0;
    [unroll] for (int s = 0; s < 4; s++) {
        float4 sw = k[5 + s];
        if (sw.w <= 0 || sw.z <= 0) continue;
        float front = k[12][s], mid = k[13][s];
        float behind = front > mid + 1e-7 ? saturate((front - dscene) / (front - mid)) : 1;
        if (dw > 0 && behind <= 0) continue;
        sw.w *= dw > 0 ? behind : 1;
        float2 d = (uv - sw.xy) * asp1;
        float r = length(d);
        float x = (r - sw.z) / max(sw.z * 0.16, 1e-4);
        float band = exp(-x * x) * x;  // pushed out just behind the front, pulled in just before it
        duv += (r > 1e-5 ? d / r : 0) * band * sw.w * 0.01 / asp1;
    }
    // lens softness: the edges a little soft, as an old lens; the middle untouched
    float2 cv = (uv - 0.5) * asp1;
    float soft = k[11].x * saturate(dot(cv, cv) * 2.2 - 0.08);
    float4 c0 = t0.Load(int3(pos.xy, 0));
    if (any(duv != 0) || soft > 0.002) {
        float2 u2 = clamp(uv - duv, k[0].xy * 0.5, 1 - k[0].xy * 0.5);
        c0 = t0.SampleLevel(ls, u2, 0);
        if (soft > 0.002) {
            float2 o = k[0].xy * (1.0 + 3.0 * soft);
            float3 b = t0.SampleLevel(ls, u2 + o, 0).rgb + t0.SampleLevel(ls, u2 - o, 0).rgb +
                       t0.SampleLevel(ls, u2 + float2(o.x, -o.y), 0).rgb + t0.SampleLevel(ls, u2 + float2(-o.x, o.y), 0).rgb;
            c0.rgb = lerp(c0.rgb, b * 0.25, saturate(soft) * 0.85);
        }
    }
    float3 c = lin(c0.rgb);
    float4 bl = t1.SampleLevel(ls, uv, 0);
    float4 gr = t2.SampleLevel(ls, uv, 0);
    float vis = t2.SampleLevel(ls, float2(0.5, 0.5), 0).a;
    float expo = k[3].x > 0 ? bl.a : 1;
    c *= expo;
    if (expo > 1.0001) c = shoulder(c);
    float3 add = bl.rgb * k[0].z + gr.rgb * k[2].rgb * k[0].w * 0.6;
    // lens flare: ghosts on the line from the sun through the middle, a halo and a glare on the sun
    if (k[2].w > 0 && k[1].z > 0 && vis > 0.01) {
        float2 asp = float2(k[1].w, 1);
        float2 sun = k[1].xy;
        float2 axis = float2(0.5, 0.5) - sun;
        float3 fl = 0;
        const float at[6] = {0.35, 0.65, 1.15, 1.45, 1.75, 2.1};
        const float sz[6] = {0.035, 0.06, 0.025, 0.09, 0.045, 0.12};
        const float3 tint[6] = {float3(1.0, 0.75, 0.45), float3(0.5, 0.8, 1.0), float3(1.0, 0.55, 0.35),
                                float3(0.45, 1.0, 0.6), float3(0.85, 0.55, 1.0), float3(0.6, 0.75, 1.0)};
        [unroll] for (int i = 0; i < 6; i++) {
            float2 g = sun + axis * at[i];
            float r = length((uv - g) * asp);
            float disc = smoothstep(sz[i], sz[i] * 0.6, r) * (0.6 + 0.4 * smoothstep(sz[i] * 0.2, sz[i], r));
            fl += disc * tint[i] * 0.09;
        }
        float rs = length((uv - sun) * asp);
        float2 mirror = 0.5 + (0.5 - sun) * 0.6;
        float rh = length((uv - mirror) * asp);
        fl += ring(rh, 0.38, 0.025) * float3(0.55, 0.7, 1.0) * 0.06;  // the halo
        fl += exp(-rs * 9.0) * 0.35 * float3(1.0, 0.9, 0.75);       // the glare
        float2 d = (uv - sun) * asp;
        fl += exp(-abs(d.y) * 160.0) * exp(-abs(d.x) * 3.0) * 0.18 * float3(0.75, 0.85, 1.0);  // a streak
        add += fl * vis * k[2].rgb * k[3].y;
    }
    c = 1 - (1 - saturate(c)) * (1 - saturate(add));  // screen: what is added never clips hard
    // film looks (k4.x): 1 Technicolor, 2 sepia newsreel, 3 black and white, 4 vivid; grain k4.y, vignette k4.z
    float look = k[4].x;
    float l = luma(c);
    if (look == 1) {
        c = lerp(l, c, 1.25) * float3(1.06, 1.0, 0.9);
        c = c * c * (3 - 2 * c) * 0.35 + c * 0.65;
    } else if (look == 2) {
        float g = l * l * (3 - 2 * l) * 0.6 + l * 0.4;
        c = g * float3(1.08, 0.94, 0.74) * (0.97 + 0.03 * sin(k[4].w * 41.0));
    } else if (look == 3) {
        float g = saturate((l - 0.5) * 1.25 + 0.5);
        c = g * g * (3 - 2 * g) * 0.5 + g * 0.5;
    } else if (look == 4) {
        c = lerp(l, c, 1.35);
        c = saturate((c - 0.5) * 1.08 + 0.5);
    }
    c = saturate(c);
    // the region's grade, after the film look: shadows and highlights tinted apart, saturation, contrast about the
    // middle grey and a lift of the darks, by its strength (k9.w)
    if (k[9].w > 0) {
        float lg = luma(c);
        float3 g = c * lerp(k[9].rgb, k[10].rgb, smoothstep(0.05, 0.75, lg));
        g = max(lerp(luma(g), g, k[10].w), 0);
        float3 pg = pow(g, 1.0 / 2.2);
        pg = (pg - 0.45) * k[11].y + 0.45;
        pg = pg + k[11].z * (1 - pg);
        g = pow(saturate(pg), 2.2);
        c = lerp(c, saturate(g), k[9].w);
    }
    if (k[4].z > 0) {
        float2 v = (uv - 0.5) * float2(k[1].w, 1);
        c *= 1 - k[4].z * 0.55 * pow(saturate(length(v) / 0.95), 2.2);
    }
    float3 o = srgb(c);
    if (k[4].y > 0) o += (hash13(float3(pos.xy, frac(k[4].w * 7.13) * 977.0)) - 0.5) * k[4].y * 0.09;
    return float4(saturate(o), c0.a);
}
)";

}  // namespace gpu
