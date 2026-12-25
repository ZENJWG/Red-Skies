#include "gpu/spray.h"

#include <algorithm>
#include <cmath>

namespace gpu {

namespace {

constexpr float kMaxObject = 90.0f;   // larger: a level piece, not a plane or a boat
constexpr float kMinObject = 1.5f;    // smaller: a bullet, a rocket
constexpr float kMergeGap = 10.0f;    // boxes this close are one object
constexpr float kNearSea = 18.0f;     // what is higher than this above the sea is no concern of the spray
constexpr uint32_t kTrailPoints = 48;

float Len2(float x, float z) { return std::sqrt(x * x + z * z); }

}  // namespace

void Spray::AddDraw(const float lo[3], const float hi[3]) {
    float size = std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]});
    if (!(size >= kMinObject * 0.25f && size <= kMaxObject)) return;
    if (lo[1] - sea_ > kNearSea || hi[1] < sea_ - 1.0f) return;
    if (boxes_.size() >= 512) return; // bound the quadratic clustering workload
    Box b;
    for (int i = 0; i < 3; i++) b.lo[i] = lo[i], b.hi[i] = hi[i];
    boxes_.push_back(b);
}

void Spray::EndFrame(double seconds, float dt, float sea_level, float strength) {
    if (seconds < now_ || seconds - now_ > 1.0) {
        objects_.clear();
        orphans_.clear();
    }
    now_ = seconds;
    sea_ = sea_level;
    if (!(strength > 0.0f)) { boxes_.clear(); objects_.clear(); orphans_.clear(); strongest_ = 0; return; }
    // this frame's boxes as objects: near boxes (parts of one plane) together
    struct Cluster {
        float lo[3], hi[3];
    };
    std::vector<Cluster> found;
    for (const Box& b : boxes_) {
        bool merged = false;
        for (Cluster& c : found) {
            bool near = true;
            for (int i = 0; i < 3 && near; i++)
                near = b.lo[i] <= c.hi[i] + kMergeGap * 0.3f && b.hi[i] >= c.lo[i] - kMergeGap * 0.3f;
            if (!near) continue;
            float lo[3], hi[3];
            for (int i = 0; i < 3; i++) lo[i] = std::min(c.lo[i], b.lo[i]), hi[i] = std::max(c.hi[i], b.hi[i]);
            if (std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]}) > kMaxObject) continue;
            std::copy(lo, lo + 3, c.lo);
            std::copy(hi, hi + 3, c.hi);
            merged = true;
            break;
        }
        if (!merged) {
            Cluster c;
            std::copy(b.lo, b.lo + 3, c.lo);
            std::copy(b.hi, b.hi + 3, c.hi);
            found.push_back(c);
        }
    }
    boxes_.clear();
    std::vector<Cluster> objs;
    for (const Cluster& c : found) {
        float size = std::max({c.hi[0] - c.lo[0], c.hi[1] - c.lo[1], c.hi[2] - c.lo[2]});
        if (size >= kMinObject && size <= kMaxObject) objs.push_back(c);
    }

    // matched to last frame's by where they would be now
    for (Object& o : objects_) o.seen = false;
    std::vector<bool> used(objs.size(), false);
    struct Pair {
        float d;
        size_t o, c;
    };
    std::vector<Pair> pairs;
    for (size_t i = 0; i < objects_.size(); i++) {
        const Object& o = objects_[i];
        float pred[3];
        for (int k = 0; k < 3; k++) pred[k] = o.pos[k] + o.vel[k] * dt * float(1 + o.missing);
        float gate = 6.0f + 0.3f * o.size + Len2(o.vel[0], o.vel[2]) * dt * 0.75f * float(1 + o.missing);
        for (size_t j = 0; j < objs.size(); j++) {
            float c[3];
            for (int k = 0; k < 3; k++) c[k] = 0.5f * (objs[j].lo[k] + objs[j].hi[k]);
            float dx = c[0] - pred[0], dy = c[1] - pred[1], dz = c[2] - pred[2];
            float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < gate) pairs.push_back({d, i, j});
        }
    }
    std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.d < b.d; });
    for (const Pair& p : pairs) {
        Object& o = objects_[p.o];
        if (o.seen || used[p.c]) continue;
        const Cluster& c = objs[p.c];
        float pos[3];
        for (int k = 0; k < 3; k++) pos[k] = 0.5f * (c.lo[k] + c.hi[k]);
        float step = dt * float(1 + o.missing);
        for (int k = 0; k < 3; k++) {
            float v = (pos[k] - o.pos[k]) / std::max(step, 1e-3f);
            o.vel[k] += (v - o.vel[k]) * 0.5f;
            o.pos[k] = pos[k];
            o.lo[k] = c.lo[k];
            o.hi[k] = c.hi[k];
        }
        o.size = std::max(c.hi[0] - c.lo[0], c.hi[2] - c.lo[2]);
        o.missing = 0;
        o.seen = true;
        used[p.c] = true;
    }
    // the unseen a few frames more (a frame the game skips a draw), then their trails fade on their own
    for (size_t i = 0; i < objects_.size();) {
        Object& o = objects_[i];
        if (!o.seen && ++o.missing > 3) {
            if (!o.trail.empty()) orphans_.push_back(std::move(o.trail));
            objects_.erase(objects_.begin() + long(i));
            continue;
        }
        i++;
    }
    for (size_t j = 0; j < objs.size(); j++) {
        if (used[j] || objects_.size() >= 64) continue;
        Object o;
        for (int k = 0; k < 3; k++) {
            o.pos[k] = 0.5f * (objs[j].lo[k] + objs[j].hi[k]);
            o.vel[k] = 0;
            o.lo[k] = objs[j].lo[k];
            o.hi[k] = objs[j].hi[k];
        }
        o.size = std::max(objs[j].hi[0] - objs[j].lo[0], objs[j].hi[2] - objs[j].lo[2]);
        o.seen = true;
        o.id = next_id_++;
        objects_.push_back(std::move(o));
    }

    // trails: a point on the water under each object fast and close enough to the sea
    strongest_ = 0;
    for (Object& o : objects_) {
        if (!o.seen) continue;
        float speed = Len2(o.vel[0], o.vel[2]);
        float clearance = std::max(o.lo[1] - sea_, 0.0f);
        // Near-surface spray only. Large airborne objects must not gain an excessive reach from their size.
        float reach = std::clamp(0.6f * o.size + 3.0f, 4.0f, 16.0f);
        float close = std::clamp(1.0f - clearance / reach, 0.0f, 1.0f);
        // Airborne spray requires aircraft-like speed; slow boats need water contact.
        float fast = std::clamp((speed - 25.0f) / 35.0f, 0.0f, 1.0f);
        if (speed > 400.0f) fast = 0.0f; // draw/LOD identity jump, not movement
        // Boats can displace substantial water at speeds much lower than aircraft.
        float surface = std::clamp(1.0f - clearance / 1.5f, 0.0f, 1.0f);
        if (speed <= 400.0f) fast = std::max(fast, surface * std::clamp((speed - 1.5f) / 14.0f, 0.0f, 0.65f));
        float s = std::pow(close, 1.25f) * fast * strength;
        if (o.lo[1] < sea_ - 0.5f * (o.hi[1] - o.lo[1])) s = 0;  // under the sea: the camera's ghost, a reflection
        strongest_ = std::max(strongest_, s);
        if (s < 0.02f && (o.trail.empty() || now_ - o.trail.back().t > 0.3)) continue;
        bool due = o.trail.empty() || now_ - o.trail.back().t > 0.07 ||
                   Len2(o.pos[0] - o.trail.back().x, o.pos[2] - o.trail.back().z) > 6.0f;
        if (!due) continue;
        Point p{};
        p.x = o.pos[0];
        p.z = o.pos[2];
        p.t = now_;
        p.strength = s;
        p.size = o.size;
        p.clearance = clearance;
        p.speed = speed;
        p.dx = speed > 0.1f ? o.vel[0] / speed : 0;
        p.dz = speed > 0.1f ? o.vel[2] / speed : 0;
        o.trail.push_back(p);
        if (o.trail.size() > kTrailPoints) o.trail.erase(o.trail.begin());
    }
    // points past their life go
    auto age_out = [&](std::vector<Point>& t) {
        size_t n = 0;
        while (n < t.size() && now_ - t[n].t > kLife) n++;
        if (n) t.erase(t.begin(), t.begin() + long(n));
    };
    for (Object& o : objects_) age_out(o.trail);
    for (auto& t : orphans_) age_out(t);
    orphans_.erase(std::remove_if(orphans_.begin(), orphans_.end(), [](const auto& t) { return t.size() < 2; }),
                   orphans_.end());
}

size_t Spray::Trails() const {
    size_t n = orphans_.size();
    for (const Object& o : objects_) n += o.trail.size() >= 2;
    return n;
}

void Spray::Pieces(std::vector<Piece>& out, double now) const {
    auto add = [&](const std::vector<Point>& t) {
        for (size_t i = 1; i < t.size(); i++) {
            const Point& a = t[i - 1];
            const Point& b = t[i];
            if (a.strength < 0.01f && b.strength < 0.01f) continue;
            if (Len2(b.x - a.x, b.z - a.z) > 60.0f) continue;  // a jump (respawn, camera cut): no plume across it
            float age = std::max(0.0f, float(now - b.t));
            float w = 0.5f * (a.strength + b.strength) * (1.0f - age / kLife);
            if (w > 0) out.push_back({&a, &b, w});
        }
    };
    for (const Object& o : objects_) add(o.trail);
    for (const auto& t : orphans_) add(t);
    std::sort(out.begin(), out.end(), [](const Piece& x, const Piece& y) { return x.weight > y.weight; });
}

uint32_t Spray::Segments(float* out) const {
    std::vector<Piece> pieces;
    Pieces(pieces, now_);
    uint32_t n = 0;
    for (const Piece& p : pieces) {
        if (n >= kSegments) break;
        float* f = out + n * 12;
        f[0] = p.a->x, f[1] = p.a->z, f[2] = p.b->x, f[3] = p.b->z;
        f[4] = float(now_ - p.a->t), f[5] = float(now_ - p.b->t);
        f[6] = 0.5f * (p.a->strength + p.b->strength);
        f[7] = 0.5f * (p.a->size + p.b->size);
        f[8] = p.b->dx, f[9] = p.b->dz, f[10] = 0.5f * (p.a->speed + p.b->speed);
        f[11] = std::min(p.a->clearance, p.b->clearance);
        n++;
    }
    return n;
}

uint32_t Spray::Wakes(float* out) const {
    std::vector<Piece> pieces;
    Pieces(pieces, now_);
    uint32_t n = 0;
    for (const Piece& p : pieces) {
        if (n >= kWakes) break;
        // the water is stirred where the object was near it: foam fades with height faster than the spray does
        float clear = std::max(p.a->clearance, p.b->clearance);
        float size = 0.5f * (p.a->size + p.b->size);
        float touch = std::clamp(1.0f - clear / std::clamp(0.2f * size + 1.0f, 1.5f, 5.0f), 0.0f, 1.0f);
        float s = 0.5f * (p.a->strength + p.b->strength) * touch * touch;
        if (s < 0.02f) continue;
        float* f = out + n * 8;
        f[0] = p.a->x, f[1] = p.a->z, f[2] = p.b->x, f[3] = p.b->z;
        f[4] = float(now_ - p.a->t), f[5] = float(now_ - p.b->t);
        f[6] = s;
        f[7] = 0.5f * size + 3.0f;
        n++;
    }
    return n;
}

float Spray::AtEye(const float eye[3]) const {
    float wet = 0;
    auto test = [&](const std::vector<Point>& t) {
        for (const Point& p : t) {
            float age = float(now_ - p.t);
            if (age > 2.0f || p.strength < 0.05f) continue;
            // the plume's reach at that age, as the shader shapes it
            // the sheets' and the rooster tail's reach at that age, as the shader shapes them
            float low = std::clamp(1.0f - p.clearance / (0.6f * p.size + 4.0f), 0.0f, 1.0f);
            float sheets = std::min(p.strength * (1.2f + 0.06f * p.speed) * (1.0f + 0.03f * p.size), 22.0f);
            float tail = std::min(p.strength * low * (2.0f + 0.1f * p.speed) * (1.0f + 0.04f * p.size), 30.0f);
            float height = std::max(sheets, tail) + 2.0f;
            float W = (1.6f + 0.3f * p.size) * (0.6f + 0.4f * std::min(p.strength, 1.0f));
            float radius = W * (0.25f + 1.7f * std::sqrt(age / kLife)) + W * 0.6f + 2.0f;
            float h = eye[1] - sea_;
            if (h > height) continue;
            float d = Len2(eye[0] - p.x, eye[2] - p.z);
            if (d > radius) continue;
            wet = std::max(wet, p.strength * (1.0f - d / radius) * (1.0f - h / height) * (1.0f - age / 2.0f));
        }
    };
    for (const Object& o : objects_) test(o.trail);
    for (const auto& t : orphans_) test(t);
    return std::clamp(wet, 0.0f, 1.0f);
}

// ---------------------------------------------------------------------------------------------------------------------
const char* kSprayHlsl = R"(
cbuffer S : register(b1) { float4 m0; float4 m1; float4 m2; float4 m3; float4 e; float4 sund; float4 sunc; float4 amb; float4 z; };
Texture2D<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> seg : register(t2);
static const float PI = 3.14159265;
static const float LIFE = 3.0;
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float hash13(float3 p) { p = frac(p * 0.1031); p += dot(p, p.zyx + 31.32); return frac((p.x + p.y) * p.z); }
float vnoise(float3 p) {
    float3 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = lerp(lerp(hash13(i), hash13(i + float3(1, 0, 0)), f.x), lerp(hash13(i + float3(0, 1, 0)), hash13(i + float3(1, 1, 0)), f.x), f.y);
    float b = lerp(lerp(hash13(i + float3(0, 0, 1)), hash13(i + float3(1, 0, 1)), f.x), lerp(hash13(i + float3(0, 1, 1)), hash13(i + float3(1, 1, 1)), f.x), f.y);
    return lerp(a, b, f.z);
}
float fbm(float3 p) { return 0.55 * vnoise(p) + 0.3 * vnoise(p * 2.03 + 7.1) + 0.15 * vnoise(p * 4.1 + 3.7); }
float hg(float c, float g) { float g2 = g * g; return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * g * c, 1e-3), 1.5)); }
// The spray a plane throws up skimming the sea, as it looks from a chase camera: the downwash and the propwash blow
// two sheets of water out to the sides, a curtain each, rising, arcing over and falling back as they spread; a
// rooster tail of thrown water climbs behind the plane on its track when it is very low; and what is left hangs as a
// low mist that drifts and thins. Each made of droplets: streaked by their fall, torn into wisps as they age.
// The sheets' radius out from the track, their thickness, the sheets' and the tail's heights, overall density
struct Plume { float ring, thick, hs, ht, dens, outer; };
Plume Shape(float age, float s, float size, float speed, float clear) {
    Plume o;
    float t = saturate(age / LIFE);
    float W = (1.6 + 0.3 * size) * (0.6 + 0.4 * saturate(s));
    o.ring = W * (0.25 + 1.7 * sqrt(t)) * (1.0 + 0.004 * speed);  // spreading out
    o.thick = W * (0.22 + 0.45 * t);
    float up = sin(PI * saturate(age / 1.5));                       // thrown up, highest at 0.75 s, falling back
    o.hs = max(min(s * (1.2 + 0.06 * speed) * (1.0 + 0.03 * size), 22.0) * up, 0.4 + 0.6 * s);
    float low = saturate(1.0 - clear / (0.6 * size + 4.0));         // the tail only from a skim
    o.ht = min(s * low * (2.0 + 0.1 * speed) * (1.0 + 0.04 * size), 30.0) * sin(PI * saturate(age / 2.0));
    o.dens = s * pow(1.0 - t, 1.3) * 1.5;
    o.outer = o.ring + 2.5 * o.thick + 0.6 * W * t;
    return o;
}
float4 psmain(float4 pos : SV_Position) : SV_Target {
    float4 c = scene.Load(int3(pos.xy, 0));
    float d = depth.Load(int3(pos.xy * z.zw, 0));  // upscaled: the depth at the render size (z.zw: its size over ours)
    float2 ndc = float2(pos.x * z.x * 2 - 1, 1 - pos.y * z.y * 2);
    float4 hf = float4(ndc, d > 0 ? 1 - d : 0.999999, 1);
    float4 q = float4(dot(m0, hf), dot(m1, hf), dot(m2, hf), dot(m3, hf));
    float3 p = q.xyz / q.w;
    float3 dir = p - e.xyz;
    float tmax = length(dir);
    dir /= max(tmax, 1e-3);
    if (d <= 0) tmax = 6000.0;
    float sea = amb.w;
    float T = 1.0;
    float3 L = 0;
    float jit = hash13(float3(pos.xy, sund.w * 60.0));
    uint count = uint(e.w);
    for (uint i = 0; i < count && T > 0.02; i++) {
        float4 A = seg.Load(int3(3 * i, 0, 0));
        float4 B = seg.Load(int3(3 * i + 1, 0, 0));
        float4 C = seg.Load(int3(3 * i + 2, 0, 0));
        float s = B.z, size = B.w, speed = C.z;
        Plume big = Shape(max(B.x, B.y), s, size, speed, C.w);
        Plume tall = Shape(min(min(B.x, B.y), 0.9), s, size, speed, C.w);
        float reach = max(big.outer, tall.outer);
        float top = max(max(max(big.hs, tall.hs), max(big.ht, tall.ht)), 1.0 + 2.0 * max(B.x, B.y)) * 1.15 + 1.0;
        float3 lo = float3(min(A.x, A.z) - reach, sea - 0.5, min(A.y, A.w) - reach);
        float3 hi = float3(max(A.x, A.z) + reach, sea + top, max(A.y, A.w) + reach);
        // the ray through the plume's box
        float3 inv = 1.0 / (abs(dir) > 1e-5 ? dir : 1e-5);
        float3 t0 = (lo - e.xyz) * inv, t1 = (hi - e.xyz) * inv;
        float3 tn = min(t0, t1), tf = max(t0, t1);
        float a0 = max(max(max(tn.x, tn.y), tn.z), 0.0);
        float a1 = min(min(min(tf.x, tf.y), tf.z), tmax);
        if (a1 <= a0) continue;
        const int N = 12;
        float dt = (a1 - a0) / N;
        float2 ab = A.zw - A.xy;
        float abl = max(dot(ab, ab), 1e-4);
        float2 fwd = normalize(abs(C.x) + abs(C.y) > 1e-3 ? C.xy : float2(0, 1));
        float2 side = float2(-fwd.y, fwd.x);
        for (int k = 0; k < N; k++) {
            float3 w = e.xyz + dir * (a0 + (k + jit) * dt);
            float u = saturate(dot(w.xz - A.xy, ab) / abl);
            float2 off = w.xz - A.xy - ab * u;
            float r = length(off);
            float age = lerp(B.x, B.y, u);
            float tt = saturate(age / LIFE);
            Plume sh = Shape(age, s, size, speed, C.w);
            float y = w.y - sea;
            if (y < -0.3) continue;
            // the sheets: a wall at the ring's radius, leaning outward as it rises and curling over at its top
            float lean = y * (0.35 + 0.5 * tt);
            float ringd = (r - sh.ring - lean) / sh.thick;
            float wall = exp(-ringd * ringd);
            float hfall = y / max(sh.hs, 0.1);
            float sheet = wall * saturate(1.0 - hfall) * saturate(1.0 - hfall) * (0.6 + 0.4 * saturate(1.0 - hfall * 3.0));
            // the inside of the ring: water churned flat, a little spray low over it
            sheet += 0.25 * saturate(1.0 - r / sh.ring) * saturate(1.0 - y / (0.4 + 0.5 * sh.hs));
            // the rooster tail: narrow on the track, tall, its top torn back
            float tw = (0.5 + 0.12 * size) * (0.6 + 1.2 * tt);
            float tail = 0;
            if (sh.ht > 0.2) {
                float rt = r / (tw * (1.0 + 0.6 * saturate(y / sh.ht)));  // wider as it rises
                tail = exp(-rt * rt) * saturate(1.0 - y / sh.ht) * pow(saturate(y / max(sh.ht * 0.08, 0.05)), 0.3);
            }
            // the mist left behind: low, wide, drifting and thinning
            float mh = 0.8 + 3.0 * tt;
            float mist = saturate(1.0 - y / mh) * saturate(1.0 - r / sh.outer) * 0.35 * smoothstep(0.1, 0.6, tt);
            // droplets: streaked down by their fall (stretched in height), thrown outward (stretched across the track)
            // and torn into wisps as they age; each its own drift
            float lat = dot(off, side), along = dot(w.xz, fwd);
            float3 np = float3(lat * 0.55, (y + sund.w * 2.5 * (0.3 + tt)) * 0.18, along * 0.4 + age * 0.6);
            float n = fbm(np) * 0.7 + 0.3 * vnoise(float3(lat * 2.1, y * 0.5 + sund.w * 4.0, along * 1.7));
            float tear = 0.38 + 0.25 * tt;                    // older: thinner, broken into wisps
            float body = saturate((n - tear) * 3.0);
            float misty = saturate(fbm(w * 0.18 + float3(0, sund.w * 0.3, 0) - float3(C.x, 0, C.y) * age * 1.5) * 2.0 - 0.5);
            float dens = sh.dens * ((sheet + tail * 1.4) * body + mist * misty) * 1.6;
            if (dens <= 1e-4) continue;
            float Tr = exp(-dens * dt);
            // water droplets: mostly forward scattering, a little glint in the fine spray
            float cs = dot(dir, sund.xyz);
            float glint = pow(saturate(vnoise(w * 3.1 + sund.w * 4.0)), 12.0) * 6.0 * saturate(cs * 0.5 + 0.5);
            float3 scat = sunc.rgb * (0.5 + 2.0 * hg(cs, 0.6) + glint) * (0.35 + 0.65 * saturate(sund.y * 2.0)) +
                          amb.rgb * 1.3;
            L += T * (1.0 - Tr) * scat;
            T *= Tr;
        }
    }
    float3 lin = pow(saturate(c.rgb), 2.2);
    float3 o = lin * T + L * sunc.w;
    o = lerp(lin, o, saturate(sunc.w));  // strength 0: untouched
    return float4(pow(saturate(o), 1.0 / 2.2), c.a);
}
)";

// ---------------------------------------------------------------------------------------------------------------------
const char* kBoostHlsl = R"(
cbuffer B : register(b1) { float4 a; float4 rect; float4 c; float4 inv[4]; float4 eye; };
// a: 1/w 1/h seconds aspect; rect: the quad's x0 y0 x1 y1 (uv); c: haze strength, speed blur, blur centre uv;
// inv: inverse(View x Projection); eye: the camera, and how far the player's plane reaches from it (0: not known)
Texture2D<float4> scene : register(t0);
Texture2D<float4> zbuf : register(t1);
// whether the plane (or anything as near) shows at uv
bool Plane(float2 uv) {
    if (eye.w <= 0) return false;
    uint w, h;
    zbuf.GetDimensions(w, h);
    float d = zbuf.Load(int3(clamp(int2(uv * float2(w, h)), int2(0, 0), int2(w, h) - 1), 0)).r;
    if (d <= 0) return false;
    float4 q = float4(uv.x * 2 - 1, 1 - uv.y * 2, 1 - d, 1);
    float4 r = float4(dot(inv[0], q), dot(inv[1], q), dot(inv[2], q), dot(inv[3], q));
    return length(r.xyz / r.w - eye.xyz) < eye.w;
}
SamplerState ls : register(s0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float hash12(float2 p) { float3 q = frac(float3(p.xyx) * 0.1031); q += dot(q, q.yzx + 33.33); return frac((q.x + q.y) * q.z); }
float vnoise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(hash12(i), hash12(i + float2(1, 0)), f.x), lerp(hash12(i + float2(0, 1)), hash12(i + float2(1, 1)), f.x), f.y);
}
float fbm(float2 p) { return vnoise(p) * 0.6 + vnoise(p * 2.13 + 7.1) * 0.3 + vnoise(p * 4.37 + 3.7) * 0.1; }
float4 psmain(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * a.xy;
    float t = a.z;
    // heat haze: the hot air over the quad's area shimmers, rising and streaming back, strongest in its middle
    float2 mid = (rect.xy + rect.zw) * 0.5, half_size = max((rect.zw - rect.xy) * 0.5, 1e-4);
    float2 q = (uv - mid) / half_size;
    float m = saturate(1.0 - dot(q, q));
    m = m * m * c.x;
    float2 off = 0;
    if (m > 0.001) {
        float2 p = uv * float2(a.w, 1) * 55.0;
        float2 n = float2(fbm(p + float2(0, t * 5.0)), fbm(p * 1.1 + float2(t * 3.0, 13.0))) - 0.5;
        off = n * 0.018 * m;
        // (not the plane, nor a piece of it pulled out over what is behind)
        if (Plane(uv) || Plane(uv + off)) off = 0;
    }
    float3 col = scene.SampleLevel(ls, uv + off, 0).rgb;
    // speed: the frame streaks outward from the centre, more toward the edges; the middle stays sharp
    if (c.y > 0.001) {
        float2 d = uv - c.zw;
        float r = length(d * float2(a.w, 1));
        float w = smoothstep(0.18, 0.85, r) * c.y;
        if (w > 0.001) {
            float3 sum = col;
            float jitter = hash12(pos.xy + frac(t) * 61.0);
            [unroll] for (int k = 1; k <= 10; k++) {
                float s = (k + jitter) / 10.0;
                sum += scene.SampleLevel(ls, uv - d * s * 0.09 * w + off, 0).rgb;
            }
            col = sum / 11.0;
        }
    }
    return float4(col, 1);
}
)";

const char* kLensHlsl = R"(
cbuffer L : register(b1) { float4 a; float4 b; float4 sunp; float4 sunc; };
// a: 1/w 1/h aspect seconds; b: wet, fresh, speed, 0; sunp: sun on screen (uv), visible; sunc: linear sun colour
Texture2D<float4> scene : register(t0);
SamplerState ls : register(s0);
static const float PI = 3.14159265;
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float hash12(float2 p) { float3 q = frac(float3(p.xyx) * 0.1031); q += dot(q, q.yzx + 33.33); return frac((q.x + q.y) * q.z); }
float3 hash32(float2 p) { float3 q = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973)); q += dot(q, q.yxz + 33.33); return frac((q.xxy + q.yzz) * q.zyx); }
float vnoise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(hash12(i), hash12(i + float2(1, 0)), f.x), lerp(hash12(i + float2(0, 1)), hash12(i + float2(1, 1)), f.x), f.y);
}
// one layer of beads sitting on the lens: xy the view's offset through it (a bead flips and shrinks what is behind
// it), z its cover, w its height (1 at its middle). No two alike: each has its own turn, stretch, wobbling outline
// (three harmonics of random size and phase), sag, lens strength and slow slide down the glass; density is how many
// of the cells hold one at full wetness
float4 Beads(float2 p, float scale, float wet, float density, float t, float seed) {
    float2 qv = p * scale + seed * 17.0;
    float2 cell = floor(qv);
    float2 f = frac(qv) - 0.5;
    float3 h = hash32(cell + seed);
    // as the lens dries, a bead whose turn it was to go shrinks away, it does not blink out
    float keep = smoothstep(0.0, 0.08, wet * density - h.z);
    if (keep <= 0) return 0;
    float3 g = hash32(cell + seed + 31.7);  // a second set of dice: the shape
    float3 k = hash32(cell * 1.37 + seed + 77.1);
    float period = 5.0 + 7.0 * h.x;  // each bead comes and dries away at its own pace
    float ph = frac(t / period + h.y);
    float alive = smoothstep(0.0, 0.04, ph) * (1.0 - smoothstep(0.3 + 0.4 * wet, 0.995, ph));  // a long, even shrink
    // mostly fine mist, now and then a big one; shrinking evenly into nothing as it dries
    float r0 = 0.07 + 0.36 * g.x * g.x * g.x;
    float r = r0 * alive * keep;
    if (r < 0.002) return 0;
    float tiny = smoothstep(0.002, 0.03, r);  // the last speck fades as it goes
    float2 c = (h.xy - 0.5) * (0.9 - 2.0 * r);
    c.y += ph * (0.25 - r) * k.z * k.z;  // the heavier ones creep down while they last
    float2 dv = f - c;
    // turned and stretched
    float ang = g.y * 6.2831853, ca = cos(ang), sa = sin(ang);
    float2 rv = float2(ca * dv.x + sa * dv.y, -sa * dv.x + ca * dv.y);
    rv.x *= 1.0 + 0.45 * g.z;
    // sagging at the bottom, and a wobbling outline
    rv.y *= 1.0 + 0.35 * k.x * step(0.0, dv.y);
    float th = atan2(rv.y, rv.x);
    float edge = 1.0 + (0.10 * k.x) * sin(2.0 * th + 6.2831853 * k.y) + (0.08 * k.y) * sin(3.0 * th + 6.2831853 * g.x) +
                 (0.05 * k.z) * sin(5.0 * th + 6.2831853 * h.x);
    float rr = r * edge;
    float dd = length(rv);
    if (dd >= rr) return 0;
    float2 n = dv / rr;
    float power = 0.55 + 0.45 * k.y;  // flatter or rounder: a small bead bends the view a little, not a fisheye
    float soft = 0.76 + 0.14 * g.z;
    return float4(-n * (r / scale) * power, smoothstep(rr, rr * soft, dd) * (0.8 + 0.2 * k.x) * tiny,
                  sqrt(saturate(1.0 - dot(n, n))));
}
// Drops that run over the lens, each on its own: columns along the flow (q.y grows with it), each column a stack of
// cells, each cell maybe holding a drop. Each drop has its own size (small ones common, big ones rare), its own
// lifetime and start, and moves stick-slip like real water on glass: it clings, lurches on, slows, wanders a little
// sideways, stretched along its motion while it moves, leaving a broken trail of tiny beads that dries from its far
// end. Nothing moves in step with anything else. cw: the column's width, ch: a cell's height (q's units)
float4 Runners(float2 q, float cw, float ch, float t, float wet, float density, float pace, float seed) {
    float col = floor(q.x / cw);
    float3 hc = hash32(float2(col, seed));
    float y = q.y / ch + hc.y * 7.0;  // the columns' cells do not line up
    float cell = floor(y);
    float2 f = float2(frac(q.x / cw), frac(y));
    float3 h = hash32(float2(col * 1.71, cell) + seed * 3.1);
    float keep = smoothstep(0.0, 0.08, wet * density - h.z);  // shrinks away as the lens dries
    if (keep <= 0) return 0;
    float3 g = hash32(float2(col, cell * 1.37) + seed + 11.0);
    // its life: a few seconds to a dozen, starting whenever
    float period = 3.0 + 9.0 * g.x;
    float tau = frac(t * (0.6 + 0.8 * hc.x) / period + h.x * 3.7);
    float born = smoothstep(0.0, 0.05, tau), gone = 1.0 - smoothstep(0.7, 0.995, tau);
    // stick-slip: a drop rests, then runs in lurches; the bigger ones go further and faster (pace: the airflow)
    float size = g.y * g.y * g.y;                          // mostly small
    float go = smoothstep(0.15 + 0.35 * h.y, 0.95, tau);  // when it lets go: each its own moment
    float jerk = go + 0.06 * sin(go * 6.2831853 * (2.0 + 2.0 * g.z) + h.y * 6.0) * go * (1.0 - go);
    float run = saturate((0.25 + 0.75 * size) * (0.6 + 0.4 * pace));
    float yd = 0.12 + 0.76 * run * saturate(jerk);
    float vel = (0.76 * run) * (smoothstep(0.15 + 0.35 * h.y, 0.95, tau + 0.02) - go) / 0.02;  // how fast now
    // a meandering path
    float xd = 0.5 + (h.y - 0.5) * 0.4 + 0.12 * sin(yd * 9.0 + g.z * 6.2831853) * (0.3 + 0.7 * g.x);
    float r = (0.10 + 0.32 * size) * born * gone * keep;
    if (r < 0.002) return 0;
    float tiny = smoothstep(0.002, 0.03, r);  // the last speck fades as it goes
    float aspect = ch / cw;  // a cell's height in column widths
    float2 d = float2(f.x - xd, (f.y - yd) * aspect);
    // stretched along the motion and flattened at the front, a little lopsided
    float stretch = 1.0 + 1.4 * saturate(vel * 0.6);
    float2 dv = float2(d.x * (1.0 + 0.25 * (g.z - 0.5)), d.y / stretch);
    if (dv.y > 0) dv.y *= 1.3;  // the leading edge (down the flow) rounder and fuller
    float dd = length(dv);
    float4 o = 0;
    if (dd < r) {
        float2 n = dv / r;
        float power = 0.5 + 0.45 * g.z;
        o = float4(-n * (r * cw) * power, smoothstep(r, r * 0.8, dd) * tiny, sqrt(saturate(1.0 - dot(n, n))));
    }
    // the trail: behind the drop (up the flow), from where it set off, thin, broken into beads, drying from its end
    float behind = (yd - f.y) * aspect;
    float start = 0.12 * aspect;
    if (o.z <= 0 && go > 0.01 && behind > r * 0.6 && f.y > 0.12 && size > 0.15) {
        float w = r * (0.18 + 0.12 * g.x);
        float along = saturate(behind / max((yd - 0.12) * aspect, 1e-3));  // 0 at the drop, 1 where it began
        float dry = 1.0 - smoothstep(0.25, 1.0, along + (1.0 - gone) + tau * 0.3);
        float tx = abs(d.x + 0.12 * (sin(f.y * 9.0 + g.z * 6.2831853) - sin(yd * 9.0 + g.z * 6.2831853)) * (0.3 + 0.7 * g.x));
        float bead = step(0.45, frac(f.y * (14.0 + 10.0 * h.x) + g.x * 5.0));
        float cover = smoothstep(w, w * 0.4, tx) * bead * dry;
        if (cover > 0) o = float4(-float2(tx > 0 ? 1 : -1, 0) * w * cw * 0.5, cover * 0.7 * tiny, 0.35);
    }
    return o;
}
float3 Blurred(float2 uv, float rad) {
    float3 s = scene.SampleLevel(ls, uv, 0).rgb * 0.36;
    s += scene.SampleLevel(ls, uv + float2(rad, rad * 0.4), 0).rgb * 0.16;
    s += scene.SampleLevel(ls, uv - float2(rad, rad * 0.4), 0).rgb * 0.16;
    s += scene.SampleLevel(ls, uv + float2(-rad * 0.4, rad), 0).rgb * 0.16;
    s += scene.SampleLevel(ls, uv - float2(-rad * 0.4, rad), 0).rgb * 0.16;
    return s;
}
float4 psmain(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * a.xy;
    float2 p = (uv - 0.5) * float2(a.z, 1.0);
    float t = a.w, wet = b.x, fresh = b.y, speed = b.z, dm = b.w;  // dm: the density setting, 1 = 100%
    float3 bg = scene.SampleLevel(ls, uv, 0).rgb;
    // the sheet of water right after a splash, running outward and breaking up as it thins
    float fn = vnoise(p * 3.0 - normalize(p + 1e-4) * t * (0.3 + 1.5 * speed)) * 0.65 + vnoise(p * 9.0 + t * 0.7) * 0.35;
    // patches of it, never the whole screen: a real splash leaves runs of water, the view between them clear
    float film = fresh * 0.7 * smoothstep(0.62 - fresh * 0.2, 0.7 - fresh * 0.15, fn);
    float2 grad = float2(vnoise(p * 3.0 + float2(0.05, 0)) - vnoise(p * 3.0 - float2(0.05, 0)),
                         vnoise(p * 3.0 + float2(0, 0.05)) - vnoise(p * 3.0 - float2(0, 0.05)));
    // beads in three sizes, the nearest in front; then the streaks
    // (far fewer than one a cell: about 260 places at 16:9, half of them holding a bead at a time, not thousands)
    // beads resting on the glass in three sizes, each layer's grid turned and shifted its own way so they never
    // line up; a soaked lens holds a few dozen, not a screen full
    float2x2 r1 = float2x2(0.8660, -0.5, 0.5, 0.8660), r2 = float2x2(0.9397, 0.3420, -0.3420, 0.9397);
    float4 drop = Beads(p, 7.0, wet, 0.22 * dm, t, 1.0);
    if (drop.z <= 0) drop = Beads(mul(r1, p) + 0.31, 13.0, wet, 0.12 * dm, t * 1.3, 7.0);
    if (drop.z <= 0) drop = Beads(mul(r2, p) + 0.67, 23.0, wet, 0.07 * dm, t * 1.7, 13.0);
    // running drops: down the glass under gravity when slow, dragged outward by the airflow when fast. Each its own
    float4 run = 0;
    if (speed < 0.9) {
        float4 gdr = Runners(p + float2(3.0, 0.0), 0.055, 0.16, t, wet, 0.5 * dm * (1.0 - speed), 0.3, 21.0);
        if (gdr.z > run.z) run = gdr;
        float4 gdr2 = Runners(p + float2(7.13, 0.41), 0.09, 0.27, t * 0.8, wet, 0.25 * dm * (1.0 - speed), 0.3, 37.0);
        if (gdr2.z > run.z) run = gdr2;
    }
    if (speed > 0.1) {
        float rr = length(p);
        if (rr > 0.05) {
            // polar: across the angle, out along log(radius); the flow outward
            float2 pq = float2(atan2(p.y, p.x) / (2.0 * PI) * 3.0 + 1.0, log(rr) * 0.9);
            float4 air = Runners(pq, 0.012, 0.09, t * (0.8 + 1.5 * speed), wet, 0.45 * dm * speed, speed, 53.0);
            air.xy *= rr * 2.0;  // back to the screen's scale
            if (air.z > run.z) run = air;
        }
    }
    if (run.z > drop.z) drop = run;
    float3 col = bg;
    float3 sunL = sunc.rgb * sunp.z;
    if (drop.z > 0) {
        float2 off = drop.xy / float2(a.z, 1.0);
        float3 refr = Blurred(saturate(uv + off), 0.0015 + 0.0015 * fresh) * 0.96;
        float rim = pow(1.0 - drop.w, 3.0);
        refr *= 1.0 - 0.3 * rim;  // dark at the bead's edge, where it bends the view the most
        // the sun, or the sky's light from above, as a highlight on the bead's near side
        float2 ld = sunp.z > 0 ? normalize((sunp.xy - uv) * float2(a.z, 1.0) + 1e-4) : float2(0, -1);
        float2 nd = -normalize(drop.xy + 1e-6);
        float hl = pow(saturate(dot(nd, ld)), 8.0) * smoothstep(0.15, 0.6, 1.0 - drop.w) * drop.z;
        col = lerp(bg, refr, drop.z) + hl * (sunp.z > 0 ? sunL * 1.2 : 0.25);
    }
    if (film > 0) {
        float3 fc = Blurred(saturate(uv + grad * 0.04), 0.0025) * 0.97 + 0.02;
        col = lerp(col, fc, saturate(film));
    }
    return float4(saturate(col), 1.0);
}
)";

}  // namespace gpu
