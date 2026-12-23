// Sparks, embers and smoke of the game's explosions and fires (debris.h)
#include "debris.h"
#include "gpu/debris_world.h"
#include "app/app.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gpu {

float Debris::Rand() {
    rng_ ^= rng_ << 13;
    rng_ ^= rng_ >> 17;
    rng_ ^= rng_ << 5;
    return float(rng_ & 0xFFFFFF) / float(0x1000000);
}

// a new particle; when full, it takes the place of the one nearest its end
void Debris::Add(const Part& source) {
    Part p = source;
    const float scale = p.kind==kDrop ? 1.f : float(app::Get().debris_lifetime);
    p.life *= scale;
    // A longer fade should not turn smoke into a screen-sized billboard.
    if (p.kind == kSmoke) p.grow /= scale;
    if (parts_.size() < kMax) {
        parts_.push_back(p);
        return;
    }
    size_t worst = 0;
    float most = -1;
    for (size_t i = 0; i < parts_.size(); i++) {
        float f = parts_[i].age / parts_[i].life;
        if (f > most) most = f, worst = i;
    }
    parts_[worst] = p;
}

namespace {
// a random direction, raised toward up by lift
void Direction(float (&d)[3], float a, float b, float lift) {
    float z = a * 2 - 1, t = b * 6.2831853f, r = std::sqrt(std::max(0.0f, 1 - z * z));
    d[0] = r * std::cos(t);
    d[2] = r * std::sin(t);
    d[1] = z + lift;
    float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    for (float& v : d) v /= std::max(l, 1e-4f);
}
}  // namespace

void Debris::Burst(const float pos[3], float size, const float col[3], uint32_t id, float strength, bool smoke) {
    if (strength <= 0) return;
    const float S = std::clamp(size, 20.0f, 260.0f);
    bursts_++;
    // the flash's own colour, a little, in the sparks
    float cm = std::max({col[0], col[1], col[2], 1e-4f});
    float tint[3] = {col[0] / cm, col[1] / cm, col[2] / cm};
    auto count = [&](float n) { return int(std::round(n * strength)); };

    for (int i = 0, n = count(36); i < n; i++) {
        Part p{};
        float d[3];
        Direction(d, Rand(), Rand(), 0.35f);
        float v = S * (1.0f + 2.2f * Rand() * Rand());
        for (int k = 0; k < 3; k++) {
            p.pos[k] = pos[k] + d[k] * S * 0.06f;
            p.vel[k] = d[k] * v;
            p.col[k] = 0.75f + 0.25f * tint[k];
        }
        p.kind = kSpark;
        p.life = 0.45f + 0.9f * Rand();
        p.size = S * (0.006f + 0.006f * Rand());
        p.drag = 1.6f + Rand();
        p.rise = -S * 0.8f;
        p.seed = Rand();
        p.heat = 1;
        p.src = id;
        Add(p);
    }
    for (int i = 0, n = count(20); i < n; i++) {
        Part p{};
        float d[3];
        Direction(d, Rand(), Rand(), 0.8f);
        float v = S * (0.25f + 0.6f * Rand());
        for (int k = 0; k < 3; k++) {
            p.pos[k] = pos[k] + d[k] * S * 0.12f * Rand();
            p.vel[k] = d[k] * v;
            p.col[k] = 1;
        }
        p.kind = kEmber;
        p.life = 2.0f + 2.8f * Rand();
        p.size = S * (0.006f + 0.006f * Rand());
        p.drag = 0.9f + 0.5f * Rand();
        p.rise = S * 0.03f;
        p.seed = Rand();
        p.heat = 1;
        p.src = id;
        Add(p);
    }
    for (int i = 0, n = smoke ? count(10) : 0; i < n; i++) {
        Part p{};
        float d[3];
        Direction(d, Rand(), Rand(), 0.25f);
        float r = S * 0.22f * std::sqrt(Rand());
        float v = S * (0.15f + 0.4f * Rand());
        float grey = 0.10f + 0.14f * Rand();  // explosion smoke: sooty, near black at its heart
        for (int k = 0; k < 3; k++) {
            p.pos[k] = pos[k] + d[k] * r;
            p.vel[k] = d[k] * v;
            p.col[k] = grey;
        }
        p.col[0] *= 1.06f;  // a touch warm (burnt)
        p.kind = kSmoke;
        p.life = 7.0f + 6.0f * Rand();
        p.size = S * (0.14f + 0.08f * Rand());
        p.grow = S * (0.05f + 0.05f * Rand());
        p.drag = 1.1f + 0.4f * Rand();
        p.rise = S * (0.025f + 0.03f * Rand());
        p.rot = Rand() * 6.2831853f;
        p.spin = (Rand() - 0.5f) * 0.5f;
        p.seed = Rand();
        p.heat = 0.8f + 0.2f * Rand();
        p.src = id;
        Add(p);
    }
}

void Debris::Fire(const float pos[3], float size, const float col[3], float dt, float strength) {
    (void)col;
    if (strength <= 0 || dt <= 0) return;
    const float S = std::clamp(size, 4.0f, 60.0f);
    // a puff of smoke about every 0.8 s, an ember about every 0.8 s; at most kMaxFireSmoke such puffs at once (a level
    // full of burning wrecks had filled the screen with hundreds of overlapping puffs: the frame rate fell)
    uint32_t fire_smoke = 0;
    for (const Part& q : parts_) fire_smoke += q.kind == kSmoke && q.src == 0;
    if (fire_smoke < kMaxFireSmoke && Rand() < dt * 1.25f * strength) {
        Part p{};
        for (int k = 0; k < 3; k++) p.pos[k] = pos[k] + (Rand() - 0.5f) * S * 0.5f;
        p.pos[1] += S * 0.3f;
        p.vel[0] = (Rand() - 0.5f) * S * 0.2f;
        p.vel[1] = S * (0.5f + 0.5f * Rand());
        p.vel[2] = (Rand() - 0.5f) * S * 0.2f;
        float grey = 0.12f + 0.12f * Rand();
        for (float& c : p.col) c = grey;
        p.kind = kSmoke;
        p.life = 4.0f + 3.0f * Rand();
        p.size = S * (0.4f + 0.15f * Rand());
        p.grow = S * (0.16f + 0.1f * Rand());
        p.drag = 0.6f;
        p.rise = S * 0.25f;
        p.rot = Rand() * 6.2831853f;
        p.spin = (Rand() - 0.5f) * 0.6f;
        p.seed = Rand();
        p.heat = 0.45f;
        Add(p);
    }
    if (Rand() < dt * 1.3f * strength) {
        Part p{};
        for (int k = 0; k < 3; k++) p.pos[k] = pos[k] + (Rand() - 0.5f) * S * 0.4f;
        p.vel[0] = (Rand() - 0.5f) * S * 0.6f;
        p.vel[1] = S * (0.8f + 1.2f * Rand());
        p.vel[2] = (Rand() - 0.5f) * S * 0.6f;
        for (float& c : p.col) c = 1;
        p.kind = kEmber;
        p.life = 1.5f + 2.0f * Rand();
        p.size = S * (0.035f + 0.03f * Rand());
        p.drag = 1.0f;
        p.rise = S * 0.1f;
        p.seed = Rand();
        p.heat = 1;
        Add(p);
    }
}

void Debris::ClearFire() {
    std::erase_if(parts_,[](const Part& p){return p.kind!=kDrop;});
}

void Debris::Splash(float x,float z,float strength) {
    const int count=4+int(9*strength);
    for (int i=0;i<count && parts_.size()<kMax;++i) {
        Part p{};
        p.kind=kDrop;
        float a=Rand()*6.2831853f,speed=(.6f+strength*3)*(.45f+Rand());
        p.pos[0]=x; p.pos[1]=.055f; p.pos[2]=z;
        p.vel[0]=speed*std::cos(a); p.vel[2]=speed*std::sin(a);
        p.vel[1]=(1.4f+strength*4)*(.6f+.7f*Rand());
        p.size=(.024f+.085f*strength)*(.7f+Rand());
        p.life=p.vel[1]*.20f;
        p.rise=-9.81f;
        p.seed=Rand();
        Add(p);
    }
}

void Debris::Linger(uint32_t id) {
    if (!id) return;
    std::erase_if(parts_, [id](const Part& p) { return p.src == id; });
}

void Debris::Update(float dt, const float wind[3], const airflow::Volume* air, const std::vector<Blast>* blasts) {
    if (dt <= 0) return;
    for (Part& p : parts_) {
        p.age += dt;
        float keep = std::exp(-p.drag * dt);
        if (p.kind == kSpark || p.kind == kDrop) {
            p.vel[1] += p.rise * dt;
            for (float& v : p.vel) v *= keep;
            p.heat = std::max(0.0f, 1.0f - p.age / p.life);
        } else {
            // carried by the wind, and the planes' wakes through it; embers flutter, smoke rises and slows
            float w[3] = {wind[0], wind[1], wind[2]};
            if (air && air->Count()) {
                const shards::Vec f = shards::AirFlow(*air, shards::Read(wind), shards::Read(p.pos));
                w[0] = f.x, w[1] = f.y, w[2] = f.z;
            }
            for (int k = 0; k < 3; k++) p.vel[k] = w[k] + (p.vel[k] - w[k]) * keep;
            // a blast's ring of air, running out at 75 units a second, shoves what it passes away from it
            if (blasts)
                for (const Blast& b : *blasts) {
                    if (b.age > 2.0f) continue;
                    float d[3] = {p.pos[0] - b.pos[0], p.pos[1] - b.pos[1], p.pos[2] - b.pos[2]};
                    const float r = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                    const float width = std::max(2.5f, b.size * 0.8f);
                    if (r < width || r > (5.0f + b.size * 3.5f) * 1.6f) continue;
                    const float x = (r - b.age * 75.0f) / width;
                    const float push = 90.0f * std::exp(-x * x) * std::exp(-b.age * 1.2f) * std::min(1.0f, b.size / 3.0f + 0.3f) * dt / r;
                    for (int k = 0; k < 3; k++) p.vel[k] += d[k] * push;
                }
            p.vel[1] += p.rise * dt * (p.kind == kSmoke ? std::max(0.0f, 1.0f - p.age / (p.life * 0.6f)) : 1.0f);
            if (p.kind == kEmber) {
                float f = p.size * 60.0f * dt;
                p.vel[0] += std::sin(p.age * 5.0f + p.seed * 31.0f) * f;
                p.vel[2] += std::cos(p.age * 4.3f + p.seed * 17.0f) * f;
                p.heat = std::max(0.0f, 1.0f - p.age / p.life);
            } else {
                p.size += p.grow * dt * std::max(0.25f, 1.0f - p.age / p.life);
                p.rot += p.spin * dt;
                p.heat = std::max(0.0f, p.heat - dt * 0.9f);
            }
        }
        auto from=shards::Read(p.pos), v=shards::Read(p.vel), to=from+v*dt;
        if (p.kind==kSpark && app::Get().debris_physics) {
            shards::Step(from,to,v,dt,shards::Kind::Spark);
            std::memcpy(p.vel,&v,12);
            // A hot spark is put out by the sea: its splash is queued, its glow ends.
            if (to.y<0 && shards::Sea()) p.age=p.life;
        } else if ((p.kind==kEmber || p.kind==kDrop) && app::Get().debris_physics) {
            // embers and drops hit the ground, rocks, buildings and planes and bounce or slide off them
            shards::Vec sv=v;
            if (shards::Step(from,to,sv,dt,shards::Kind::Spark)) std::memcpy(p.vel,&sv,12);
            if (p.kind==kEmber && to.y<0 && shards::Sea()) p.age=p.life;
        } else if (p.kind==kSmoke && app::Get().debris_physics) {
            // a puff's underside rolls along what it meets instead of passing through it
            const shards::Vec low{0,p.size*0.45f,0};
            shards::Vec f=from-low, t2=to-low, sv=v;
            if (shards::Step(f,t2,sv,dt,shards::Kind::Fragment)) {
                to=t2+low;
                // the wind keeps carrying it; only the push into the surface is taken away
                p.vel[1]=std::max(p.vel[1],sv.y);
            }
        }
        std::memcpy(p.pos,&to,12);
    }
    std::erase_if(parts_, [](const Part& p) { return p.age >= p.life || !std::isfinite(p.pos[0]); });
}

uint32_t Debris::Pack(float* out, const float eye[3]) const {
    struct Item {
        float d;
        const Part* p;
    };
    Item items[kMax];
    uint32_t n = 0;
    for (const Part& p : parts_) {
        if (n >= kMax) break;
        float dx = p.pos[0] - eye[0], dy = p.pos[1] - eye[1], dz = p.pos[2] - eye[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        // the camera in or right by a puff: it would cover the whole screen (the shader fades it out there anyway)
        if (p.kind == kSmoke && d2 < p.size * p.size * 2.25f) continue;
        items[n++] = {d2, &p};
    }
    std::sort(items, items + n, [](const Item& a, const Item& b) { return a.d > b.d; });  // far first
    for (uint32_t i = 0; i < n; i++) {
        const Part& p = *items[i].p;
        float* o = out + i * 16;
        float t = p.age / p.life;
        o[0] = p.pos[0], o[1] = p.pos[1], o[2] = p.pos[2], o[3] = p.size;
        // sparks: a streak along their motion, the trail behind them
        float st = p.kind == kSpark ? 0.045f : p.kind == kEmber || p.kind == kDrop ? 0.02f : 0.0f;
        o[4] = p.vel[0] * st, o[5] = p.vel[1] * st, o[6] = p.vel[2] * st;
        o[7] = float(p.kind) + std::min(p.seed, 0.999f);
        float a;
        if (p.kind == kSmoke) {
            // in fast, out slowly over the last half of its life
            a = std::min(p.age / 0.25f, 1.0f) * std::pow(std::max(0.0f, 1.0f - std::max(0.0f, t - 0.35f) / 0.65f), 1.5f) *
                0.75f;
        } else {
            a = std::pow(1.0f - t, 0.6f);
        }
        o[8] = p.col[0], o[9] = p.col[1], o[10] = p.col[2], o[11] = a;
        o[12] = p.heat, o[13] = t, o[14] = p.rot, o[15] = 0;
    }
    return n;
}

const char* kDebrisHlsl = R"(
#define MAXP 320  // Debris::kMax
cbuffer D : register(b0) {
    float4 vp[4];    // world to clip, rows
    float4 inv[4];   // clip (depth not reversed) to world, rows
    float4 eye;      // xyz the camera, w the count
    float4 sund;     // the sun's direction, w the time
    float4 sunc;     // its colour (linear), w the strength
    float4 amb;      // the sky's light (linear), w the fog distance
    float4 scr;      // 1/width, 1/height, the depth's size over the target's
    float4 cright;   // the camera's right
    float4 cup;      // the camera's up
    float4 misc;
    float4 P[MAXP * 4];
};
Texture2D<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
struct V {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    float3 wpos : TEXCOORD1;
    nointerpolation uint id : TEXCOORD2;
};
V vs(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    static const float2 C[6] = {float2(-1, -1), float2(1, -1), float2(1, 1), float2(-1, -1), float2(1, 1), float2(-1, 1)};
    float2 c = C[vid];
    float4 A = P[iid * 4], B = P[iid * 4 + 1], D = P[iid * 4 + 3];
    float r = A.w;
    // a smoke puff is a volume round its centre: the quad covers its outline as seen from the camera
    if (uint(B.w) == 2) {
        float dc = max(length(A.xyz - eye.xyz), r * 1.05);
        r *= 1.04 / sqrt(saturate(1.0 - (r / dc) * (r / dc)) + 0.05);
    }
    float3 w;
    float sl = length(B.xyz);
    if (sl > r * 0.5) {
        // a streak: from the particle back along its motion
        float3 dir = B.xyz / sl;
        float3 view = normalize(A.xyz - eye.xyz);
        float3 side = cross(dir, view);
        side = length(side) > 1e-4 ? normalize(side) : cright.xyz;
        float3 mid = A.xyz - B.xyz * 0.5;
        w = mid + dir * c.y * (sl * 0.5 + r) + side * c.x * r;
    } else {
        float s = sin(D.z), co = cos(D.z);
        float2 q = float2(c.x * co - c.y * s, c.x * s + c.y * co);
        w = A.xyz + (cright.xyz * q.x + cup.xyz * q.y) * r;
    }
    V o;
    o.pos = float4(dot(vp[0], float4(w, 1)), dot(vp[1], float4(w, 1)), dot(vp[2], float4(w, 1)), dot(vp[3], float4(w, 1)));
    o.uv = c;
    o.wpos = w;
    o.id = iid;
    if (A.w <= 0) o.pos = float4(0, 0, -1, 1);
    return o;
}
float hash13(float3 p) { p = frac(p * 0.1031); p += dot(p, p.zyx + 31.32); return frac((p.x + p.y) * p.z); }
float vnoise(float3 p) {
    float3 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = lerp(lerp(hash13(i), hash13(i + float3(1, 0, 0)), f.x), lerp(hash13(i + float3(0, 1, 0)), hash13(i + float3(1, 1, 0)), f.x), f.y);
    float b = lerp(lerp(hash13(i + float3(0, 0, 1)), hash13(i + float3(1, 0, 1)), f.x), lerp(hash13(i + float3(0, 1, 1)), hash13(i + float3(1, 1, 1)), f.x), f.y);
    return lerp(a, b, f.z);
}
float hash12(float2 p) { float3 q = frac(float3(p.xyx) * 0.1031); q += dot(q, q.yzx + 33.33); return frac((q.x + q.y) * q.z); }
float vnoise2(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(hash12(i), hash12(i + float2(1, 0)), f.x), lerp(hash12(i + float2(0, 1)), hash12(i + float2(1, 1)), f.x), f.y);
}
// two octaves of 2D noise, the second drifting: 8 hashes a pixel where the 3D fbm took 24
float fbm2(float2 p, float t) { return 0.62 * vnoise2(p + t) + 0.38 * vnoise2(p * 2.13 - t * 1.7 + 5.3); }
float4 psmain(V i) : SV_Target {
    float4 A = P[i.id * 4], B = P[i.id * 4 + 1], C = P[i.id * 4 + 2], D = P[i.id * 4 + 3];
    uint kind = uint(B.w);
    float seed = frac(B.w);
    float r = A.w;
    // what is in front: soft into it, and away from the camera's near plane
    float d = depth.Load(int3(i.pos.xy * scr.zw, 0));
    float dist = length(i.wpos - eye.xyz);
    float sceneDist = 1e9;
    if (d > 0) {
        float2 ndc = float2(i.pos.x * scr.x * 2 - 1, 1 - i.pos.y * scr.y * 2);
        float4 hf = float4(ndc, 1 - d, 1);
        float4 q = float4(dot(inv[0], hf), dot(inv[1], hf), dot(inv[2], hf), dot(inv[3], hf));
        sceneDist = length(q.xyz / q.w - eye.xyz);
    }
    float soft = kind == 2 ? 1.0 : saturate((sceneDist - dist) / max(r * 0.5, 0.5));
    soft *= saturate((dist - 1.0) / max(r * 2.0, 2.0));
    float far = amb.w > 0 ? saturate(1.3 - dist / amb.w) : 1.0;
    if (soft * far <= 0.001) discard;
    float2 uv = i.uv;
    float t = sund.w;
    if (kind == 3) {
        // a water drop: a small lit sphere, the sky in its rim and the sun's glint on it
        float rr = dot(uv, uv);
        if (rr >= 1.0) discard;
        float3 view = normalize(i.wpos - eye.xyz);
        float3 N = normalize(cright.xyz * uv.x + cup.xyz * uv.y - view * sqrt(1.0 - rr));
        float3 L = normalize(sund.xyz);
        float fres = 0.04 + 0.96 * pow(1.0 - saturate(dot(N, -view)), 5.0);
        float spec = pow(saturate(dot(reflect(view, N), L)), 80.0) * 6.0;
        float3 water = amb.rgb * float3(0.55, 0.7, 0.8) * (0.5 + 0.5 * saturate(dot(N, L))) + sunc.rgb * sunc.w * spec;
        water += amb.rgb * fres * 1.2;
        float alpha = (0.35 + 0.65 * fres) * soft * far * C.w;
        return float4(pow(saturate(water), 1.0 / 2.2) * alpha, alpha);
    }
    if (kind == 0) {
        // a spark: a hot thin line, white at its head, its tail cooler
        float across = exp(-uv.x * uv.x * 3.0);
        float along = saturate(1.0 - abs(uv.y)) ;
        float head = saturate(uv.y * 0.5 + 0.5);
        float heat = D.x;
        float3 hot = lerp(float3(1.0, 0.32, 0.06), float3(1.0, 0.92, 0.7), saturate(heat * 1.3 * (0.5 + 0.5 * head)));
        float g = across * sqrt(along) * (0.4 + 0.6 * head) * C.w * (1.2 + 1.8 * heat);
        return float4(hot * C.rgb * g * soft * far, 0);
    }
    if (kind == 1) {
        // an ember: a glowing speck that flickers as it cools
        float rr = dot(uv, uv);
        float g = exp(-rr * 6.0) * 0.8 + exp(-rr * 30.0);
        float flick = 0.7 + 0.3 * sin(t * (14.0 + 9.0 * seed) + seed * 60.0);
        float heat = D.x;
        float3 col = lerp(float3(0.55, 0.06, 0.01), float3(1.0, 0.5, 0.12), heat);
        return float4(col * g * flick * C.w * (0.8 + 1.4 * heat) * soft * far, 0);
    }
    // smoke: a volume of its own, the ray through a torn, turning sphere of smoke marched to whatever stands behind
    // it (a wall, the ground, a plane cuts it where it meets them), lit by the sun through itself and the sky
    float3 rd = normalize(i.wpos - eye.xyz);
    float3 oc = eye.xyz - A.xyz;
    float pb = dot(oc, rd);
    float ph = pb * pb - (dot(oc, oc) - r * r);
    if (ph <= 0.0) discard;
    ph = sqrt(ph);
    float t0 = max(-pb - ph, 0.0), t1 = min(-pb + ph, sceneDist);
    if (t1 <= t0) discard;
    float near = saturate((t0 - 1.0) / max(r * 2.0, 2.0)) * 0.7 + 0.3 * saturate((dist - 1.0) / max(r * 2.0, 2.0));
    float3 L = normalize(sund.xyz);
    float sr = sin(D.z), cr = cos(D.z);
    float3 drift = float3(seed * 17.0, seed * 5.0 - t * 0.12 - D.y * 1.5, seed * 11.0);
    const int kSteps = 10;
    float dtm = (t1 - t0) / kSteps;
    float jit = hash13(float3(i.pos.xy, frac(t) * 61.0));
    float T = 1.0;
    float3 acc = 0;
    float fwd = pow(saturate(dot(rd, L)), 6.0);
    [loop] for (int k = 0; k < kSteps; k++) {
        float3 p = eye.xyz + rd * (t0 + (k + jit) * dtm);
        float3 q = (p - A.xyz) / r;
        float rr = length(q);
        float3 qr = float3(q.x * cr - q.z * sr, q.y, q.x * sr + q.z * cr);
        float n = 0.65 * vnoise(qr * 2.1 + drift) + 0.35 * vnoise(qr * 4.3 - drift * 1.3);
        float dens = saturate((1.0 - rr) * 1.9 - 0.32 + (n - 0.5) * 1.3);
        if (dens <= 0.0) continue;
        float3 qs = q + L * 0.45;
        float3 qsr = float3(qs.x * cr - qs.z * sr, qs.y, qs.x * sr + qs.z * cr);
        float ds = saturate((1.0 - length(qs)) * 1.9 - 0.32 + (vnoise(qsr * 2.1 + drift) - 0.5) * 1.3);
        float shade = exp(-ds * C.w * 2.2);
        float3 lit = amb.rgb * (0.75 + 0.25 * saturate(q.y + 0.5)) + sunc.rgb * sunc.w * shade * (0.8 + fwd * 1.6);
        float3 col = C.rgb * lit;
        // lit from within while the fire is in it
        float heat = D.x * saturate(1.0 - rr * 1.2) * (0.6 + 0.4 * n);
        col += float3(1.0, 0.42, 0.1) * heat * heat * 1.6;
        float a = 1.0 - exp(-dens * C.w * 3.2 * dtm / r);
        acc += T * a * col;
        T *= 1.0 - a;
        if (T < 0.02) break;
    }
    float alpha = (1.0 - T);
    // a puff filling much of the screen: thinner, so a close one is a veil and not a wall (and less to blend)
    float screen = r / max(dist, 1.0);
    alpha *= far * near * saturate(1.6 - screen * 2.0);
    if (alpha <= 0.002) discard;
    float3 colr = pow(saturate(acc / max(1.0 - T, 1e-4)), 1.0 / 2.2);
    return float4(colr * alpha, alpha);
}
)";

}  // namespace gpu
