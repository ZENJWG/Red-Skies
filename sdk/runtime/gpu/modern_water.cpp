#include "gpu/modern_water.h"
#include "gpu/pso_cache.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/dxc.h"
#include "gpu/ext.h"
#include "gpu/modern_sky.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

// the ocean simulation: docs/SEA_OF_THIEVES_WATER.md, section 2
const char* kSimHlsl = R"(
Texture2DArray<float4> src0 : register(t0);
Texture2DArray<float4> src1 : register(t1);
RWTexture2DArray<float4> dst0 : register(u0);
RWTexture2DArray<float4> dst1 : register(u1);
cbuffer C : register(b0) {
    float time, gravity, chop, foam_decay;
    float wind_x, wind_z, wind_speed, amp;
    float patch0, patch1, patch2, dt;
    float foam_bias, foam_gain, damp, pad;
};
static const uint N = 256;
static const float PI = 3.14159265;
float Patch(uint c) { return c == 0 ? patch0 : c == 1 ? patch1 : patch2; }
// texel i's wave vector: frequencies 0 to N/2 - 1, then the negative ones
float2 WaveK(uint2 i, uint c) {
    int2 n = int2(i) - int2(i >= N / 2) * int(N);
    return 2.0 * PI * float2(n) / Patch(c);
}
uint Hash(uint3 p) {
    uint h = p.x * 1597334677u ^ p.y * 3812015801u ^ p.z * 2798796415u;
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    return h;
}
// two independent normal random numbers (Box-Muller)
float2 Gauss(uint2 i, uint c) {
    uint h1 = Hash(uint3(i, c * 2 + 1)), h2 = Hash(uint3(i.yx, c * 2 + 7));
    float u1 = max(float(h1 & 0xFFFFFF) / 16777216.0, 1e-7), u2 = float(h2 & 0xFFFFFF) / 16777216.0;
    float r = sqrt(-2.0 * log(u1));
    return r * float2(cos(2.0 * PI * u2), sin(2.0 * PI * u2));
}
// h0(k): Phillips spectrum, the cascade's own band of wavelengths (shorter ones are the next cascade's)
float2 H0(uint2 i, uint c) {
    float2 k = WaveK(i, c);
    float kl = length(k);
    float lo = c > 0 ? 2.0 * PI / Patch(c) * 6.0 : 0.0;
    float hi = c < 2 ? 2.0 * PI / Patch(c + 1) * 6.0 : 1e9;
    if (kl < 1e-6 || kl < lo || kl >= hi) return 0;
    float L = wind_speed * wind_speed / gravity;
    float cw = dot(k / kl, float2(wind_x, wind_z));
    float dir = cw * cw * (cw < 0 ? 0.25 : 1.0);  // waves against the wind, weaker
    float k2 = kl * kl;
    float P = amp * exp(-1.0 / (k2 * L * L)) / (k2 * k2) * dir * exp(-k2 * damp * damp);
    float dk = 2.0 * PI / Patch(c);
    return Gauss(i, c) * sqrt(P * 0.5) * dk;
}
[numthreads(8, 8, 1)]
void csinit(uint3 id : SV_DispatchThreadID) {
    uint2 mi = (N - id.xy) % N;
    float2 a = H0(id.xy, id.z), b = H0(mi, id.z);
    dst0[id] = float4(a, b.x, -b.y);
}
float2 CMul(float2 a, float2 b) { return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
float2 IMul(float2 a) { return float2(-a.y, a.x); }
// the spectra at time t, two real fields a + i b per transform:
// layer 2c: (height + i Dx, Dz + i dDx/dz); layer 2c+1: (dh/dx + i dh/dz, dDx/dx + i dDz/dz)
[numthreads(8, 8, 1)]
void cstime(uint3 id : SV_DispatchThreadID) {
    uint c = id.z;
    float4 h0 = src0[id];
    float2 k = WaveK(id.xy, c);
    float kl = max(length(k), 1e-6);
    float w = sqrt(gravity * kl);
    float2 e = float2(cos(w * time), sin(w * time));
    float2 h = CMul(h0.xy, e) + CMul(h0.zw, float2(e.x, -e.y));
    float2 ih = IMul(h);
    float2 dx = -ih * (k.x / kl), dz = -ih * (k.y / kl);  // -i k/|k| h
    float2 dhdx = ih * k.x, dhdz = ih * k.y;              // i k h
    float2 dxdx = h * (k.x * k.x / kl), dzdz = h * (k.y * k.y / kl), dxdz = h * (k.x * k.y / kl);
    dst0[uint3(id.xy, c * 2)] = float4(h + IMul(dx), dz + IMul(dxdz));
    dst0[uint3(id.xy, c * 2 + 1)] = float4(dhdx + IMul(dhdz), dxdx + IMul(dzdz));
}

// inverse FFT of one line of N, two complex values a texel: Stockham radix 2 in group shared memory
groupshared float4 fftbuf[2][N];
float4 CMul2(float4 a, float2 w) { return float4(CMul(a.xy, w), CMul(a.zw, w)); }
uint Fft(uint t) {
    uint from = 0;
    [unroll] for (uint p = 1; p < N; p <<= 1) {
        uint k = t & (p - 1);
        float4 u0 = fftbuf[from][t], u1 = fftbuf[from][t + N / 2];
        float a = PI * float(k) / float(p);  // e^(+i pi k / p): the inverse transform
        u1 = CMul2(u1, float2(cos(a), sin(a)));
        uint j = (t << 1) - k;
        fftbuf[1 - from][j] = u0 + u1;
        fftbuf[1 - from][j + p] = u0 - u1;
        GroupMemoryBarrierWithGroupSync();
        from = 1 - from;
    }
    return from;
}
[numthreads(128, 1, 1)]
void csffth(uint3 g : SV_GroupID, uint t : SV_GroupIndex) {
    fftbuf[0][t] = src0[uint3(t, g.x, g.z)];
    fftbuf[0][t + 128] = src0[uint3(t + 128, g.x, g.z)];
    GroupMemoryBarrierWithGroupSync();
    uint f = Fft(t);
    dst0[uint3(t, g.x, g.z)] = fftbuf[f][t];
    dst0[uint3(t + 128, g.x, g.z)] = fftbuf[f][t + 128];
}
[numthreads(128, 1, 1)]
void csfftv(uint3 g : SV_GroupID, uint t : SV_GroupIndex) {
    fftbuf[0][t] = src0[uint3(g.x, t, g.z)];
    fftbuf[0][t + 128] = src0[uint3(g.x, t + 128, g.z)];
    GroupMemoryBarrierWithGroupSync();
    uint f = Fft(t);
    dst0[uint3(g.x, t, g.z)] = fftbuf[f][t];
    dst0[uint3(g.x, t + 128, g.z)] = fftbuf[f][t + 128];
}

// each cascade's displacement (choppy x z, height) and foam, then its slopes and Jacobian.
// Foam: last frame's, blurred and faded (Rare's feedback blur), and new foam where the surface folds (J small)
[numthreads(8, 8, 1)]
void csassemble(uint3 id : SV_DispatchThreadID) {
    uint c = id.z;
    uint2 p = id.xy;
    float4 a = src0[uint3(p, c * 2)], b = src0[uint3(p, c * 2 + 1)];
    float jxx = 1.0 + chop * b.z, jzz = 1.0 + chop * b.w, jxz = chop * a.w;
    float J = jxx * jzz - jxz * jxz;
    float f = src1[uint3(p, c)].w * 0.4;
    f += (src1[uint3((p + uint2(1, 0)) % N, c)].w + src1[uint3((p + uint2(N - 1, 0)) % N, c)].w +
          src1[uint3((p + uint2(0, 1)) % N, c)].w + src1[uint3((p + uint2(0, N - 1)) % N, c)].w) * 0.15;
    f *= exp(-foam_decay * dt);
    f = max(f, saturate((foam_bias - J) * foam_gain));
    dst0[uint3(p, c)] = float4(chop * a.y, a.x, chop * a.z, f);
    dst1[uint3(p, c)] = float4(b.x, b.y, J, 0);
}
)";

// the sea's surface: docs/SEA_OF_THIEVES_WATER.md, sections 1, 3, 4 and 6
const char* kDrawHlsl = R"(
cbuffer W : register(b0) {
    row_major float4x4 vp;
    row_major float4x4 inv_vp;
    float4 eye;      // xyz, sea level
    float4 grid;     // centre x z, radius, growth
    float4 patch;    // 1 / patch size per cascade
    float4 sun;      // toward the sun, intensity
    float4 sun_col;  // linear, tan of the sun's angular radius
    float4 amb;      // linear ambient, exposure
    float4 fogc;     // fog radiance, start
    float4 fogp;     // end, environment there (1), seconds, shore width
    float4 deep;     // deep colour, foam amount
    float4 sss;      // subsurface colour, 1 / the peak mask's height
    float4 size;     // w h 1/w 1/h
    float4 shore;    // the shore map: corner x z, 1 / its width, 1 when there is one
    float4 wakec;    // count, caustics and glitter (1) or not (0)
    float4 wake[48]; // per wake: x0 z0 x1 z1, age0 age1 strength width
};
Texture2DArray<float4> disp : register(t0);
Texture2DArray<float4> deriv : register(t1);
Texture2D<float> scene_depth : register(t2);
Texture2D<float4> env : register(t3);
Texture2D<float2> shore_map : register(t4);  // ground height, distance to land
SamplerState wrap : register(s0);
SamplerState clamp_linear : register(s1);
static const float PI = 3.14159265;
static const uint G = )" "384" R"(;
struct VO {
    float4 p : SV_Position;
    float3 w : TEXCOORD0;
    float2 flat : TEXCOORD1;
    float peak : TEXCOORD2;
};
// grid coordinate -1 to 1 to distance: fine cells near the camera, growing geometrically outward
float Grow(float a) { return sign(a) * grid.z * (exp(grid.w * abs(a)) - 1.0) / (exp(grid.w) - 1.0); }
// the cascades fade with distance: without mips the small ones would only flicker there
float Fade(uint c, float d) {
    return c == 0 ? 1.0 - smoothstep(15000.0, 30000.0, d)
         : c == 1 ? 1.0 - smoothstep(3000.0, 7000.0, d)
                  : 1.0 - smoothstep(600.0, 1800.0, d);
}
// value noise for the surf, 0 to 1
float ShoreHash(float2 p) { p = frac(p * float2(0.1031, 0.1030)); p += dot(p, p.yx + 33.33); return frac((p.x + p.y) * p.x); }
float ShoreNoise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float n = lerp(lerp(ShoreHash(i), ShoreHash(i + float2(1, 0)), f.x), lerp(ShoreHash(i + float2(0, 1)), ShoreHash(i + float2(1, 1)), f.x), f.y);
    float2 j = floor(p * 2.07 + 5.3), g = frac(p * 2.07 + 5.3);
    g = g * g * (3.0 - 2.0 * g);
    float m = lerp(lerp(ShoreHash(j), ShoreHash(j + float2(1, 0)), g.x), lerp(ShoreHash(j + float2(0, 1)), ShoreHash(j + float2(1, 1)), g.x), g.y);
    return n * 0.65 + m * 0.35;
}
// Breaking waves, after Guerrilla's (Hugh Malan, "Rendering Water in Horizon Forbidden West", SIGGRAPH 2022): an
// animated cross-section of a breaking wave moved along its wavefronts and laid over the ocean as a displacement. Their
// wavefronts come from artists' curves; here they are the shore map's lines of equal distance to land, so the waves
// bend round islands and fan out in bays, coming in toward the nearest land. Their final profile was hand made and
// went back to flat; so is this one, as a function rather than a texture: the swell builds over the shallows, its
// front steepens, the lip is thrown forward and curls over (the surface folds, as theirs did), falls, and the wave
// goes on as a low bore of foam up to the swash. Along a wave: sets of higher and lower waves, stretches that only
// spill (their gaps in breaking), and the break peeling along it as the depth varies
float Sq(float x) { return x * x; }
// the grid's cell size around xz (the slope of Grow there)
float CellAt(float2 xz) {
    float2 r = abs(xz - grid.xy);
    return grid.w * (max(r.x, r.y) + grid.z / (exp(grid.w) - 1.0)) * 2.0 / float(G);
}
static const float kWaveLen = 75.0, kWavePeriod = 8.0;  // 8 s divides the clock's hour: the wrap keeps the phase
// when a stretch of coast's waves arrive: slow along the shore, so the wavefronts come in at only a small angle
float WaveOff(float2 xz) { return ShoreNoise(xz * 0.004 + 41.0); }
struct Breaker {
    float u;     // from the crest, seaward positive
    float a;     // how far into breaking: 0 swell, 0.3-0.7 the curl, 1 a spent bore
    float H;     // its height
    float br;    // 1 plunging, 0 only spilling
    float on;    // how much: none in deep water or on the sand
    float v;     // this wave's own strength along its length: its foam thick or thin, long or short
    float2 dir;  // toward land
};
bool BreakerAt(float2 xz, float t, out Breaker b) {
    b = (Breaker)0;
    if (shore.w <= 0) return false;
    float2 su = (xz - shore.xy) * shore.z;
    if (any(su < 0.004) || any(su > 0.996)) return false;
    float2 m = shore_map.SampleLevel(clamp_linear, su, 0);
    float depth = eye.w - m.x;
    if (depth <= 0.0 || m.y > 1200.0) return false;
    uint tw, th;
    shore_map.GetDimensions(tw, th);
    float du = 2.0 / float(tw);
    float2 g = float2(shore_map.SampleLevel(clamp_linear, su + float2(du, 0), 0).y -
                          shore_map.SampleLevel(clamp_linear, su - float2(du, 0), 0).y,
                      shore_map.SampleLevel(clamp_linear, su + float2(0, du), 0).y -
                          shore_map.SampleLevel(clamp_linear, su - float2(0, du), 0).y);
    if (dot(g, g) < 1e-6) return false;
    b.dir = -normalize(g);
    float phi = t / kWavePeriod + WaveOff(xz) + m.y / kWaveLen;
    float k = floor(phi + 0.5);  // this wave's number, the same all the way in
    b.u = (phi - k) * kWaveLen;
    b.H = 5.0 * (0.55 + 0.9 * ShoreNoise(xz * 0.012 + float2(k * 1.37, 0)));
    b.br = smoothstep(0.2, 0.45, ShoreNoise(xz * 0.02 + float2(k * 2.1, 5.0)));
    // where it breaks: by the distance from the shore, not the depth (this game's seabed drops off steeply, and by
    // depth the waves only broke at the sand's edge), 140 to 220 units out, peeling along the wave as that varies.
    // The curl is quick, over the first 40 units; the broken wave then rolls in as a bore of foam the rest of the way
    float start = 140.0 + 80.0 * ShoreNoise(xz * 0.004 + float2(3.0, k * 0.7));
    float x = start - m.y;
    b.a = x < 40.0 ? max(x, 0.0) / 40.0 * 0.7 : 0.7 + 0.3 * saturate((x - 40.0) / max(start - 46.0, 1.0));
    // the swell from 120 units further out, gone in the last of the shallows (the swash takes over)
    b.on = (1.0 - smoothstep(start + 50.0, start + 120.0, m.y)) * smoothstep(0.0, 0.6, depth);
    // each wave its own: some heavy with foam, some thin and see-through, changing along the wave too
    b.v = saturate(ShoreNoise(xz * 0.006 + float2(k * 0.83, 17.0)) * 0.7 + ShoreNoise(xz * 0.03 + float2(k * 1.9, 4.0)) * 0.45 - 0.1);
    return b.on > 0;
}
// the cross-section: (forward toward land, up) of the surface point u from the crest
float2 Profile(float u, float a, float H, float br) {
    float A = H * (0.35 + 0.65 * smoothstep(0.0, 0.45, a)) * (1.0 - 0.8 * smoothstep(0.55, 1.0, a));
    float wf = H * lerp(1.8, 0.55, smoothstep(0.0, 0.5, a));  // the front steepens as it shoals
    float y = A * exp(-Sq(u / (u < 0 ? wf : H * 2.6)));
    float c = br * smoothstep(0.3, 0.55, a) * (1.0 - smoothstep(0.7, 0.95, a));  // the curl
    float q = exp(-Sq((u - 0.25 * H) / (0.55 * H))) * Sq(saturate(y / max(A, 1e-3)));  // the lip, at the top
    float fwd = c * 1.6 * H * q;
    float drop = c * smoothstep(0.5, 0.8, a) * 0.8 * A * q;
    float bore = smoothstep(0.65, 0.9, a) * H * 0.25 * (u < 0 ? exp(-Sq(u / (0.4 * H))) : exp(-u / (6.0 * H))) *
                 (1.0 - smoothstep(0.3, 0.5, u / kWaveLen));
    return float2(fwd, y - drop + bore);
}
// how much of the curl and of the swell the grid can draw here: a fold finer than its cells would only tear it
float CurlLod(float2 xz, float H) { return saturate(2.0 - CellAt(xz) / (0.45 * H)); }
float SwellLod(float2 xz, float H) { return saturate(2.0 - CellAt(xz) / H); }
VO vs(uint id : SV_VertexID) {
    uint gx = id % (G + 1), gz = id / (G + 1);
    float2 a = float2(gx, gz) / G * 2.0 - 1.0;
    float2 xz = grid.xy + float2(Grow(a.x), Grow(a.y));
    float d = length(xz - eye.xz);
    float3 o = 0;
    [unroll] for (uint c = 0; c < 3; c++) o += disp.SampleLevel(wrap, float3(xz * patch[c], c), 0).xyz * Fade(c, d);
    // the breaking waves over it, as far as the grid can draw them
    Breaker b;
    float lift = 0;
    if (BreakerAt(xz, fogp.z, b)) {
        float2 pr = Profile(b.u, b.a, b.H, b.br * CurlLod(xz, b.H)) * b.on;
        pr.y *= SwellLod(xz, b.H);
        o += float3(b.dir.x * pr.x, pr.y, b.dir.y * pr.x);
        lift = pr.y;
    }
    VO v;
    v.w = float3(xz.x + o.x, eye.w + o.y, xz.y + o.z);
    v.flat = xz;
    v.peak = max(o.y, 0.0) + 0.5 * length(o.xz) + max(lift, 0.0);  // Rare: the wave peak mask from the choppiness offsets
    float4 clip = mul(vp, float4(v.w, 1));
    clip.z = clip.w - clip.z;  // the game's depth is reversed
    v.p = clip;
    return v;
}
// caustics: the waves' surface focusing sunlight into a moving net of bright lines on the seabed. Two layers of
// warped ridges (where sin x + sin y crosses 0), drifting apart; 0 to about 2
float CausticNet(float2 x, float t) {
    float c = 0;
    float2 p = x * 0.45;
    [unroll] for (int k = 0; k < 2; k++) {
        float2 q = p * (k ? 1.7 : 1.0) + t * (k ? float2(-0.31, 0.23) : float2(0.27, 0.19));
        q += 0.6 * sin(q.yx * 1.3 + t * 0.8);
        float r = abs(sin(q.x) + sin(q.y));
        c += pow(saturate(1.0 - r * 0.6), 8.0);
    }
    return c;
}
float GGX(float nh, float a) {
    float a2 = a * a;
    float d = nh * nh * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d);
}
// the swash: the waterline moving up and down the beach, each wave's sheet of water running up past the sea's level and
// sliding back below it, baring wet sand. Along the shore the waves arrive at different times and run up different
// heights. x: the waterline now, a height over the sea level (below it: negative), y: the highest reach of this wave,
// z: 1 while running up, falling to 0 as it slides back
float3 Swash(float2 xz, float t) {
    float2 q = xz * 0.045;
    // one wave every 8 seconds everywhere, each stretch of beach offset from the next: a period of its own per place
    // would drift its neighbours further apart every second, into a mess of waves out of step. 8 divides the clock's
    // hour (3600 s), so the hourly wrap keeps the phase. The wave's number comes from the same count as its phase, so
    // its height is chosen as it starts, not partway up the beach
    float cyc = t / kWavePeriod + WaveOff(xz) + (ShoreNoise(q) - 0.5) * 0.12;  // as the breaking waves arrive
    float ph = frac(cyc);
    float top = fogp.w * (0.3 + 0.25 * ShoreNoise(q * 1.3 + float2(floor(cyc) * 3.1, 7.0)));
    float up = 0.3;                                     // a quick run up, a slower slide back
    float u = ph < up ? sin(ph / up * 1.5708) : 1.0 - smoothstep(up, 0.95, ph);
    // the front scalloped, not one line along the whole beach
    float scallop = (ShoreNoise(xz * 0.6 + t * 0.03) - 0.5) * 0.35 + (ShoreNoise(xz * 2.3) - 0.5) * 0.12;
    float low = fogp.w * (0.1 + 0.08 * ShoreNoise(q * 0.9 + 3.0));  // how far below the sea's level it draws back
    float line_ = -low + (top + low) * u + scallop * (top + low) * 0.5;
    return float3(line_, top, ph < up ? 1.0 : 1.0 - smoothstep(up, 0.7, ph));
}
// Surf breaks where the seabed runs up to a shore, not over a sandbar or reef in open water: land (ground over the
// sea's level, as the game's depth before the sea shows it) looked for around the water at p, out to as far as a beach
// rising from this depth would be (12.5 units out for each unit deep, at least 25). 1 with land close by, less further
// off, 0 with none seen; points off the screen tell nothing
float LandNear(float3 p, float depth) {
    float reach = max(25.0, depth * 12.5);
    float best = 0;
    [unroll] for (uint r = 1; r <= 3; r++) {
        float radius = reach * float(r) / 3.0;
        [unroll] for (uint k = 0; k < 8; k++) {
            float a = (float(k) + 0.5 * float(r & 1)) * 0.785398;
            float3 at = float3(p.x + cos(a) * radius, eye.w, p.z + sin(a) * radius);
            float4 c = mul(vp, float4(at, 1.0));
            if (c.w <= 0) continue;
            float2 ndc = c.xy / c.w;
            if (any(abs(ndc) >= 1.0)) continue;
            int2 px = int2((ndc.x * 0.5 + 0.5) * size.x, (0.5 - ndc.y * 0.5) * size.y);
            float d = scene_depth.Load(int3(px, 0));
            if (!(d > 0 && d < 1)) continue;
            float4 h = mul(inv_vp, float4(ndc, 1.0 - d, 1.0));
            float3 g = h.xyz / h.w;
            // above the sea, and there (not a hill far behind it on the same line of sight)
            if (g.y > eye.w + 0.3 && length(g.xz - at.xz) < radius)
                best = max(best, 1.0 - 0.6 * float(r - 1) / 2.0);
        }
        if (best > 0) break;
    }
    return best;
}
struct PO {
    float4 c : SV_Target0;
    float4 info : SV_Target1;  // for the ray traced reflections: normal x z, reflection weight, this depth
};
PO ps(VO i) {
    float3 p = i.w;
    float3 to_eye = eye.xyz - p;
    float dist = length(to_eye);
    float3 V = to_eye / max(dist, 1e-3);
    float2 slope = 0;
    float foam = 0;
    [unroll] for (uint c = 0; c < 3; c++) {
        float f = Fade(c, dist);
        float3 uvw = float3(i.flat * patch[c], c);
        slope += deriv.Sample(wrap, uvw).xy * f;
        foam += disp.Sample(wrap, uvw).w * f;
    }
    // wakes: foam along the track of what skimmed the sea, spreading as it ages, and ripples running out from it
    float wake_foam = 0;
    uint wn = uint(wakec.x);
    for (uint wi = 0; wi < wn; wi++) {
        float4 wa = wake[wi * 2], wb = wake[wi * 2 + 1];
        float2 ab = wa.zw - wa.xy;
        float u = saturate(dot(p.xz - wa.xy, ab) / max(dot(ab, ab), 1e-4));
        float2 off = p.xz - wa.xy - ab * u;
        float r = length(off);
        float age = lerp(wb.x, wb.y, u);
        float width = wb.w * (0.6 + 0.9 * age);
        if (r > width * 2.5) continue;
        float fade = saturate(1.0 - age / 3.0);
        float streak = 0.6 + 0.4 * sin(r * 2.3 - age * 3.0 + p.x * 0.37 + p.z * 0.29);
        wake_foam += wb.z * fade * fade * smoothstep(width, width * 0.25, r) * streak;
        // rings moving outward: their slope, across the track
        float ring = sin(r * 1.6 - age * 9.0) * exp(-r / max(width, 0.1)) * wb.z * fade * 0.35;
        slope += (r > 1e-3 ? off / r : 0) * ring;
    }
    float3 N = normalize(float3(-slope.x, 1.0, -slope.y));
    // a breaking wave: its surface's normal from the cross-section, per pixel (beyond what the grid draws, the
    // shading still shows it), the ocean's detail over it
    Breaker brk;
    bool have_brk = BreakerAt(i.flat, fogp.z, brk);
    float lip_glow = 0;
    if (have_brk) {
        float e = 0.05 * brk.H, cl = CurlLod(i.flat, brk.H);
        float2 p0 = Profile(brk.u - e, brk.a, brk.H, brk.br * cl) * brk.on;
        float2 p1 = Profile(brk.u + e, brk.a, brk.H, brk.br * cl) * brk.on;
        float2 T = float2(-2.0 * e + (p1.x - p0.x), p1.y - p0.y);  // along dir and up, as u grows
        float2 n2 = normalize(float2(T.y, -T.x));
        // gone where a pixel is wider than the wave's shape, or it would only sparkle
        float foot = length(fwidth(i.flat));
        n2 = normalize(lerp(float2(0, 1), n2, saturate(2.0 - foot / (0.3 * brk.H))));
        float3 Nb = float3(brk.dir.x * n2.x, n2.y, brk.dir.y * n2.x);
        N = normalize(Nb + (N - float3(0, 1, 0)) * max(n2.y, 0.3));
        // the thin lip lets the light through
        float curl = brk.br * smoothstep(0.3, 0.55, brk.a) * (1.0 - smoothstep(0.75, 0.95, brk.a));
        lip_glow = curl * brk.on * exp(-Sq((brk.u - 0.2 * brk.H) / (0.6 * brk.H)));
    }
    N = normalize(lerp(N, float3(0, 1, 0), saturate(dist / 40000.0)));
    float nv = saturate(dot(N, V));
    float F = 0.02 + 0.98 * pow(1.0 - nv, 5.0);
    float3 sunI = sun_col.rgb * sun.w;

    // the sky in the reflection
    float3 R = reflect(-V, N);
    R.y = abs(R.y);
    float3 refl;
    if (fogp.y > 0) {
        float2 uv = float2(atan2(R.z, R.x) / (2.0 * PI) + 0.5, acos(clamp(R.y, -1.0, 1.0)) / PI);
        refl = env.SampleLevel(clamp_linear, uv, 0).rgb;
    } else {
        refl = lerp(fogc.rgb, amb.rgb * sun.w * 0.6, saturate(R.y * 3.0));
    }

    // the sun as a sphere light: the point on it nearest the reflected ray, energy renormalised (Karis 2013)
    float3 Ls = sun.xyz;
    float3 to_ray = dot(Ls, R) * R - Ls;
    float3 l = normalize(Ls + to_ray * saturate(sun_col.w / max(length(to_ray), 1e-5)));
    const float rough = 0.07;
    float wide = saturate(rough + sun_col.w / 3.0);
    float sphere_norm = (rough / wide) * (rough / wide);
    float3 H = normalize(V + l);
    float Fs = 0.02 + 0.98 * pow(1.0 - saturate(dot(V, H)), 5.0);
    float spec = GGX(saturate(dot(N, H)), rough) * sphere_norm * Fs / (4.0 * max(nv, 0.15)) * step(0.0, dot(N, l));

    // the water itself (Rare): deep and subsurface colours, blended by view angle, sun direction and wave peaks
    float peak = saturate(i.peak * sss.w + lip_glow);
    float back = pow(saturate(dot(sun.xyz, -V)), 4.0) * pow(saturate(0.5 - 0.5 * dot(sun.xyz, N)), 3.0);
    float k1 = 3.0 * peak * back;           // light through the back of a wave
    float k2 = 0.4 * pow(nv, 2.0);          // looking down into the water
    float s = saturate(k1 + k2 + 0.35 * peak);
    float3 light = sunI * (0.3 + 0.7 * saturate(sun.y)) + amb.rgb * sun.w * 0.5;
    float3 body = lerp(deep.rgb, sss.rgb, s) * light;
    float3 col = body * (1.0 - F) + refl * F + spec * sunI;
    // glitter: the sun caught by the small facets of the waves, sharp points of light within the broad highlight
    if (wakec.y > 0) {
        float g = pow(saturate(dot(R, sun.xyz)), 2500.0) * 30.0 * Fs * saturate(sun.y * 5.0);
        col += sunI * g * (1.0 - saturate(dist / 6000.0));
    }

    // foam: where the waves fold, and along the shore by the depth of the water over what is under it
    float shore_t = 1e9, depth = 1e9, ground_y = -1e9;
    float2 ground_xz = p.xz;
    float d = scene_depth.Load(int3(int2(i.p.xy), 0));
    if (d > 0 && d < 1) {
        float2 ndc = float2(i.p.x * size.z * 2.0 - 1.0, 1.0 - i.p.y * size.w * 2.0);
        float4 h = mul(inv_vp, float4(ndc, 1.0 - d, 1.0));
        float3 g = h.xyz / h.w;
        shore_t = length(g - eye.xyz) - dist;
        depth = max(p.y - g.y, 0.0);  // straight down, so it does not change with the view's angle
        ground_y = g.y;
        ground_xz = g.xz;
    }
    float t = fogp.z;
    // the surf, as the shore's own: lines of breaking waves rolling in over the shallows parallel to the beach (the
    // depth's contours), each torn into patches, fading as they run up; a bright swash line where the water ends,
    // washing up and back; a lace of old foam between
    float sw = fogp.w;  // how deep the surf reaches
    float shallow = 1.0 - smoothstep(0.0, sw, depth);
    float surf = 0;
    // the waterline as the swash has it now: de, the water's depth over the ground counting that, at or under 0 the
    // water has drawn back off this sand
    // at the sand this pixel shows, as the swash pass has it, so the sea's edge and the sheet on the sand meet
    float3 sw3 = Swash(ground_xz, t);
    // from the sea's level, not the wave over it: the waves would cut the sand along their own jagged lines
    float de = depth < 1e8 ? eye.w - ground_y + sw3.x : 1e9;
    // drawn back, or a crest over the sand above the waterline: no water here, and no depth written, so the swash
    // pass draws the wet sand
    if (de <= 0) discard;
    // the surf zone, where the waves break into foam on their way in: out to 9 times the shallows' depth (at 4.5 they
    // only began breaking right at the beach), the lines forming faint far out and growing as they come in
    // the depth there and the land near it from the shore map, straight down and fixed to the world: read from the
    // screen, the surf came and went as the camera turned (land off the screen was not seen, and the depth was read
    // along the view, not down)
    float zone_depth = depth, land = -1;
    if (shore.w > 0) {
        float2 su = (p.xz - shore.xy) * shore.z;
        if (all(su > 0.002) && all(su < 0.998)) {
            float2 m = shore_map.SampleLevel(clamp_linear, su, 0);
            zone_depth = max(eye.w - m.x, 0.0);
            float reach = max(25.0, zone_depth * 12.5);
            land = 1.0 - smoothstep(reach * 0.4, reach, m.y);
        }
    }
    float zone = 1.0 - smoothstep(sw * 0.5, sw * 6.0, zone_depth);
    // no shore near: no surf (a sandbar or reef out in the open sea)
    if (zone > 0) zone *= land >= 0 ? land : LandNear(p, depth);
    // the breakers' own foam wherever they are, however deep the water under them
    if (have_brk) zone = max(zone, brk.on);
    // the finest foam (holes about a unit across) only where a pixel is small enough to show it: seen from the air it
    // had become white speckle over the whole shallows, a cartoon's foam rather than the sea's (outside the branch:
    // derivatives)
    float fine = 1.0 - smoothstep(0.12, 0.5, length(fwidth(p.xz)));
    if (zone > 0) {
        float2 q = p.xz * 0.35;
        float lace = lerp(0.5, ShoreNoise(q * 3.1 + float2(0, t * 0.08)), fine);
        // breaking waves: long foam lines along the depth's contours, torn only here and there, each a bright crest
        // with a broad wash of foam behind it, rolling in to the beach
        float tear = saturate(ShoreNoise(p.xz * 0.048 + float2(t * 0.02, 0)) * 1.8 - 0.3);
        tear *= 0.6 + 0.4 * ShoreNoise(p.xz * 0.16 - float2(0, t * 0.03));
        // twelve lines across the zone, as far apart as before
        float roll = frac(zone_depth / (sw * 9.0) * 12.0 + t * 0.12 + ShoreNoise(p.xz * 0.024) * 0.8);  // runs toward the beach
        // foam as foam: see-through, full of holes at two scales, a thin denser crest and a thinning wash behind
        float mid = ShoreNoise(q * 0.8 + float2(t * 0.05, -t * 0.03));
        float holes = smoothstep(0.3, 0.75, lace * 0.55 + mid * 0.45);
        float crest = 0.6 * smoothstep(0.0, 0.03, roll) * (1.0 - smoothstep(0.03, 0.2, roll)) * (0.45 + 0.55 * holes) +
                      0.35 * smoothstep(0.03, 0.12, roll) * (1.0 - smoothstep(0.12, 0.65, roll)) * holes;
        // the moving front: broken foam riding the waterline, bright as a wave comes in, thin as it slides back
        float fw = 0.3 + 0.5 * sw3.z;
        float big = ShoreNoise(q * 0.9 + float2(0, t * 0.06));  // foam in patches a few units across
        float edge = smoothstep(0.0, 0.04, de) * (1.0 - smoothstep(fw * 0.35, fw, de)) * (0.45 + 0.55 * sw3.z);
        edge *= smoothstep(0.2, 0.55, big + 0.25 * lace) * (0.4 + 0.35 * holes);
        // the lace a wave leaves behind it, carried with the swash
        float2 qs = q * 1.1 + float2(0, t * 0.08) + float2(sw3.x * 0.8, 0);
        float trail = smoothstep(0.5, 0.8, ShoreNoise(qs)) * (1.0 - smoothstep(0.0, 2.0, de)) * 0.55;
        float lines = crest * tear * smoothstep(0.0, 0.5, zone);
        if (have_brk) {
            // the breakers' whitewater: at the lip as it plunges or spills, then the broken wave's bore, thinning
            // behind it, carried in with the wave
            float broken = smoothstep(0.45, 0.65, brk.a);
            // this wave's own foam: a weak wave's thinner, more holed and shorter, a strong one's dense and long
            float v = brk.v;
            holes = smoothstep(lerp(0.5, 0.2, v), lerp(0.85, 0.6, v), lace * 0.55 + mid * 0.45);
            // faded out before the next wave's half (where u wraps), not cut off there
            float behind = smoothstep(-0.6 * brk.H, 0.0, brk.u) * exp(-max(brk.u, 0.0) / (kWaveLen * lerp(0.12, 0.35, v))) *
                           (1.0 - smoothstep(0.25, 0.48, brk.u / kWaveLen));
            // and the foam the broken waves leave between them, thinning toward the shore as it is spent
            float left = broken * (0.25 - 0.15 * smoothstep(0.7, 1.0, brk.a)) * smoothstep(0.35, 0.75, lace);
            float top = smoothstep(0.35, 0.6, brk.a) * exp(-Sq((brk.u + 0.2 * brk.H) / (0.5 * brk.H)));
            float spill = (1.0 - brk.br) * smoothstep(0.3, 0.6, brk.a) * exp(-Sq(brk.u / (0.9 * brk.H)));
            lines = saturate(broken * behind * (0.45 + 0.55 * holes) + 0.7 * top * (0.5 + 0.5 * holes) +
                             0.6 * spill * holes + left) * brk.on * lerp(0.3, 1.0, v);
        } else if (land >= 0) {
            lines = 0;  // the shore map's breakers are the only waves: none further out than they start
        }
        // foam in streaks and patches with water showing between, not a solid band
        surf = saturate(lines * 0.7 + (edge * 0.8 + trail * 0.45) * step(0.001, shallow));
    }
    float fm = saturate(smoothstep(0.25, 0.9, foam * deep.w) + saturate(wake_foam) * 0.85 + surf * saturate(deep.w));
    float3 foam_col = 0.95 * (sunI * saturate(dot(N, sun.xyz) * 0.6 + 0.4) * 0.15 + amb.rgb * sun.w * 0.7);
    // the shallows: brighter, greener water over the sand
    // (a hint of it: stronger, the whole coast glowed a flat, poster-like cyan)
    col = lerp(col, col * 0.75 + sss.rgb * light * 1.2, shallow * 0.4);
    col = lerp(col, foam_col, fm);

    // the game's fog, as its terrain gets it
    // far out, into the sky's own colour just over the horizon this way, not the flat fog colour: that left a hard
    // line where the fogged sea met the sky
    if (fogp.x > fogc.w) {
        float far = saturate((dist - fogc.w) / (fogp.x - fogc.w));
        float3 haze = fogc.rgb;
        if (fogp.y > 0) {
            float3 h = normalize(float3(-V.x, 0.0, -V.z));
            float2 uv = float2(atan2(h.z, h.x) / (2.0 * PI) + 0.5, acos(0.02) / PI);
            haze = lerp(fogc.rgb, env.SampleLevel(clamp_linear, uv, 0).rgb, smoothstep(0.3, 1.0, far));
        }
        col = lerp(col, haze, far);
    }
    // see-through over the shallows, the sand showing through, clear at the water's very edge
    float alpha = depth < 1e8 ? saturate(smoothstep(0.0, 0.3, de) * (0.4 + 0.6 * smoothstep(0.3, sw * 0.8, de)) + fm)
                              : 1.0;
    // soft where the water meets the sand along the view, not a hard cut
    if (depth < 1e8) alpha *= smoothstep(0.0, 0.6, shore_t);
    // the caustics on the sand under the see-through shallows: light added to the water's colour so that, blended at
    // its alpha, it shows on the seabed behind it; strongest a little under the surface, none where foam covers it
    if (wakec.y > 0 && depth < 1e8) {
        float cw = shallow * smoothstep(0.05, 0.5, depth) * (1.0 - fm) * saturate(sun.y * 4.0);
        if (cw > 0.001) {
            float c = CausticNet(ground_xz, t) * cw;
            col += sunI * c * 0.05 * min((1.0 - alpha) / max(alpha, 0.1), 4.0);
        }
    }
    col = 1.0 - exp(-col * amb.w);
    PO o;
    o.c = float4(pow(col, 1.0 / 2.2), alpha);
    o.info = float4(N.x, N.z, F * (1.0 - fm) * alpha, i.p.z);
    return o;
}
// the swash pass: over the beach above the sea, a full screen triangle
float4 vsswash(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 Over(float4 under, float3 c, float a) { return float4(c * a + under.rgb * (1.0 - a), a + under.a * (1.0 - a)); }
struct SO {
    float4 c : SV_Target0;
    float z : SV_Depth;  // the ground's own: tested against what the sea drew, so the sheet is not drawn over it
};
SO psswash(float4 sp : SV_Position) {
    float d = scene_depth.Load(int3(int2(sp.xy), 0));
    if (!(d > 0 && d < 1)) discard;
    float2 ndc = float2(sp.x * size.z * 2.0 - 1.0, 1.0 - sp.y * size.w * 2.0);
    float4 hh = mul(inv_vp, float4(ndc, 1.0 - d, 1.0));
    float3 g = hh.xyz / hh.w;
    float h = g.y - eye.w;            // over the sea
    float t = fogp.z;
    float3 sw3 = Swash(g.xz, t);
    float top = fogp.w * 0.6;
    // only the ground near the sea, lying flat enough to be a beach (not a hull, a post, a trunk)
    float3 n = cross(ddy(g), ddx(g));
    float flat_ = abs(n.y) / max(length(n), 1e-6);
    // below the sea's level too: sand a wave's trough bares in front of the water gets the sheet
    if (h < -top || h > top * 1.15 || flat_ < 0.55) discard;
    float dist = length(g - eye.xyz);
    float3 sunI = sun_col.rgb * sun.w;
    float3 light = sunI * (0.3 + 0.7 * saturate(sun.y)) + amb.rgb * sun.w * 0.5;
    float2 q = g.xz * 0.35;
    float lace = ShoreNoise(q * 1.1 + float2(0, t * 0.08));
    float tear = ShoreNoise(q * 0.9 - float2(t * 0.04, 0));
    float reach = sw3.x;
    float4 o = 0;
    // wet sand: darker where this wave has been, drying toward its highest reach
    float wet = (1.0 - smoothstep(sw3.y * 0.5, sw3.y * 1.1, h)) * 0.2;
    o = Over(o, 0, saturate(wet));
    // the thin sheet itself, clear with a little of the shallows' colour, thinnest at its front
    float under = reach - h;
    if (under > 0) {
        float thick = saturate(under / max(sw3.y * 0.5, 1e-3));
        o = Over(o, sss.rgb * light * 1.4, 0.18 + 0.27 * thick + 0.35 * smoothstep(0.0, 1.0, -h));
        // its foam: a bright front while running up, lace behind it that thins as it slides back
        float fw = max(sw3.y * 0.3, 0.05);
        float front = smoothstep(0.0, fw * 0.3, under) * (1.0 - smoothstep(fw * 0.3, fw, under));
        front *= 0.55 + 0.45 * sw3.z;
        front *= smoothstep(0.2, 0.55, tear + 0.3);
        float foamy = smoothstep(0.5, 0.8, lace) * (0.35 + 0.5 * sw3.z) * (1.0 - thick * 0.5);
        float3 foam_col = 0.95 * (sunI * 0.15 + amb.rgb * sun.w * 0.7);
        o = Over(o, foam_col, saturate(front * (0.35 + 0.35 * lace) + foamy * 0.4));
    }
    // the game's fog, and gone far off where it would only shimmer
    float keep = 1.0 - smoothstep(2500.0, 5000.0, dist);
    if (fogp.x > fogc.w) keep *= saturate((fogp.x - dist) / (fogp.x - fogc.w));
    o.a *= keep;
    if (o.a < 1e-3) discard;
    float3 c = o.rgb / o.a;
    c = 1.0 - exp(-c * amb.w);
    SO so;
    so.c = float4(pow(c, 1.0 / 2.2), o.a);
    so.z = d;
    return so;
}
)";

D3D12_RESOURCE_DESC Array(DXGI_FORMAT fmt, uint32_t n, uint32_t layers) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = d.Height = n;
    d.DepthOrArraySize = uint16_t(layers);
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return d;
}

float Linear(float c) { return std::pow(std::clamp(c, 0.0f, 1.0f), 2.2f); }

constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;  // the renderer's depth targets
constexpr DXGI_FORMAT kInfoFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;      // the water's info for its reflections

// ray traced reflections on the water, after the world: each water pixel whose info is still on top casts its
// reflected ray into the ray traced scene. A hit that is on screen and not hidden takes the frame's colour there;
// one that is not is shaded plainly (a grey albedo, the sun with a shadow ray, the ambient). A miss keeps the sky
// the water already reflects
const char* kReflectHlsl = R"(
RaytracingAccelerationStructure scene : register(t0);
Texture2D<float4> colour : register(t1);
Texture2D<float> depth : register(t2);
Texture2D<float4> info : register(t3);
ByteAddressBuffer positions : register(t4);
ByteAddressBuffer indices : register(t5);
cbuffer W : register(b0) {
    row_major float4x4 vp;
    row_major float4x4 inv_vp;
    float4 eye, grid, patch, sun, sun_col, amb, fogc, fogp, deep, sss, size;
};
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 WorldAt(float2 px, float d) {
    float2 ndc = float2(px.x * size.z * 2 - 1, 1 - px.y * size.w * 2);
    float4 h = mul(inv_vp, float4(ndc, 1 - d, 1));
    return h.xyz / h.w;
}
float3 Vertex(uint i) { return asfloat(positions.Load3(i * 12)); }
float4 ps(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    float4 w = info.Load(int3(px, 0));
    if (w.z <= 0.002) discard;
    float d = depth.Load(int3(px, 0));
    if (abs(d - w.w) > 1e-7) discard;  // drawn over since
    float3 p = WorldAt(i.p.xy, d);
    float3 V = normalize(eye.xyz - p);
    float3 N = float3(w.x, sqrt(saturate(1.0 - w.x * w.x - w.y * w.y)), w.y);
    float3 R = reflect(-V, N);
    R.y = abs(R.y);
    RayDesc r;
    r.Origin = p + float3(0, 0.2, 0);
    r.Direction = R;
    r.TMin = 0.1;
    r.TMax = 30000.0;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(scene, 0, 0x01, r);
    q.Proceed();
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) discard;
    float t = q.CommittedRayT();
    float3 h = r.Origin + R * t;
    float3 col = 0;
    bool found = false;
    float4 c = mul(vp, float4(h, 1));
    if (c.w > 0) {
        float2 uv = float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);
        if (all(uv > 0) && all(uv < 1)) {
            int2 hp = int2(uv * size.xy);
            float hd = depth.Load(int3(hp, 0));
            if (hd > 0 && length(WorldAt(hp + 0.5, hd) - h) < 1.5 + 0.01 * t) {
                col = colour.Load(int3(hp, 0)).rgb;
                found = true;
            }
        }
    }
    if (!found) {
        uint3 ix = indices.Load3(q.CommittedPrimitiveIndex() * 12);
        float3 a = Vertex(ix.x), b = Vertex(ix.y), e = Vertex(ix.z);
        float3 n = cross(b - a, e - a);
        n = dot(n, n) > 0 ? normalize(n) : float3(0, 1, 0);
        if (dot(n, R) > 0) n = -n;
        float ndl = saturate(dot(n, sun.xyz));
        if (ndl > 0) {
            RayDesc sr;
            sr.Origin = h + n * 0.3;
            sr.Direction = sun.xyz;
            sr.TMin = 0;
            sr.TMax = 1e5;
            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES |
                     RAY_FLAG_FORCE_OPAQUE> sq;
            sq.TraceRayInline(scene, 0, 0x01, sr);
            sq.Proceed();
            if (sq.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ndl = 0;
        }
        const float3 albedo = float3(0.2, 0.19, 0.15);
        float3 lin = albedo * (sun_col.rgb * ndl + amb.rgb * 0.7) * 2.5;
        col = pow(1.0 - exp(-lin * amb.w), 1.0 / 2.2);
    }
    float3 base = colour.Load(int3(px, 0)).rgb;
    return float4(lerp(base, col, saturate(w.z)), 1);
}
)";

struct SimConstants {
    float time, gravity, chop, foam_decay;
    float wind_x, wind_z, wind_speed, amp;
    float patch0, patch1, patch2, dt;
    float foam_bias, foam_gain, damp, pad;
};

}  // namespace

bool ModernWater::Init(ID3D12Device* dev, ID3D12CommandQueue* queue, const DeviceCaps& caps, ReleaseFn release) {
    (void)caps;
    dev_ = dev;
    release_ = std::move(release);
    std::string err;
    ComPtr<ID3DBlob> init, time, ffth, fftv, assemble;
    init.Attach(dxc::Compile(kSimHlsl, "csinit", "cs_6_0", err));
    if (init) time.Attach(dxc::Compile(kSimHlsl, "cstime", "cs_6_0", err));
    if (time) ffth.Attach(dxc::Compile(kSimHlsl, "csffth", "cs_6_0", err));
    if (ffth) fftv.Attach(dxc::Compile(kSimHlsl, "csfftv", "cs_6_0", err));
    if (fftv) assemble.Attach(dxc::Compile(kSimHlsl, "csassemble", "cs_6_0", err));
    if (assemble) vs_.Attach(dxc::Compile(kDrawHlsl, "vs", "vs_6_0", err));
    if (vs_) ps_.Attach(dxc::Compile(kDrawHlsl, "ps", "ps_6_0", err));
    if (ps_) swash_vs_.Attach(dxc::Compile(kDrawHlsl, "vsswash", "vs_6_0", err));
    if (swash_vs_) swash_ps_.Attach(dxc::Compile(kDrawHlsl, "psswash", "ps_6_0", err));
    if (ps_ && !swash_ps_) {
        LOGE("modern water: swash shader compile failed: %s", err.c_str());
        swash_vs_.Reset();
    }
    if (!ps_) {
        LOGE("modern water: shader compile failed: %s", err.c_str());
        return false;
    }
    auto serialize = [&](const D3D12_ROOT_SIGNATURE_DESC& d, ComPtr<ID3D12RootSignature>& out) {
        ComPtr<ID3DBlob> rs, rerr;
        return SUCCEEDED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rerr)) &&
               SUCCEEDED(dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(),
                                                  IID_PPV_ARGS(&out)));
    };
    // simulation: t0 t1, u0 u1, b0 16 constants
    {
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[3] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1, &srv};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &uav};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants = {0, 0, 16};
        D3D12_ROOT_SIGNATURE_DESC d{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (!serialize(d, cs_root_)) return false;
        auto make = [&](ID3DBlob* b, ComPtr<ID3D12PipelineState>& out) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = cs_root_.Get();
            pd.CS = {b->GetBufferPointer(), b->GetBufferSize()};
            return SUCCEEDED(CreateComputeCached(dev_.Get(), pd, &out));
        };
        if (!make(init.Get(), cs_init_) || !make(time.Get(), cs_time_) || !make(ffth.Get(), cs_fft_h_) ||
            !make(fftv.Get(), cs_fft_v_) || !make(assemble.Get(), cs_assemble_))
            return false;
    }
    // drawing: b0 (a root CBV), t0-t4, s0 linear wrap, s1 linear clamp
    {
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor = {0, 0};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &srv};
        D3D12_STATIC_SAMPLER_DESC ss[2] = {};
        for (int k = 0; k < 2; k++) {
            ss[k].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            auto mode = k ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            ss[k].AddressU = ss[k].AddressV = ss[k].AddressW = mode;
            ss[k].MaxLOD = D3D12_FLOAT32_MAX;
            ss[k].ShaderRegister = UINT(k);
        }
        D3D12_ROOT_SIGNATURE_DESC d{2, params, 2, ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (!serialize(d, root_)) return false;
    }
    if (!MakeArray(h0_, DXGI_FORMAT_R32G32B32A32_FLOAT, kCascades) ||
        !MakeArray(spec_[0], DXGI_FORMAT_R32G32B32A32_FLOAT, kCascades * 2) ||
        !MakeArray(spec_[1], DXGI_FORMAT_R32G32B32A32_FLOAT, kCascades * 2) ||
        !MakeArray(disp_[0], DXGI_FORMAT_R16G16B16A16_FLOAT, kCascades) ||
        !MakeArray(disp_[1], DXGI_FORMAT_R16G16B16A16_FLOAT, kCascades) ||
        !MakeArray(deriv_, DXGI_FORMAT_R16G16B16A16_FLOAT, kCascades))
        return false;
    // the grid's indices, two triangles a quad
    {
        std::vector<uint32_t> idx;
        idx.reserve(size_t(kGrid) * kGrid * 6);
        for (uint32_t z = 0; z < kGrid; z++)
            for (uint32_t x = 0; x < kGrid; x++) {
                uint32_t a = z * (kGrid + 1) + x, b = a + 1, c = a + kGrid + 1, d = c + 1;
                uint32_t q[6] = {a, c, b, b, c, d};
                idx.insert(idx.end(), q, q + 6);
            }
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Width = idx.size() * 4;
        void* p = nullptr;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                 nullptr, IID_PPV_ARGS(&ib_))) ||
            FAILED(ib_->Map(0, nullptr, &p)))
            return false;
        std::memcpy(p, idx.data(), idx.size() * 4);
        ib_->Unmap(0, nullptr);
        bd.Width = kCbSlots * kCbSize;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                 nullptr, IID_PPV_ARGS(&cb_))) ||
            FAILED(cb_->Map(0, nullptr, reinterpret_cast<void**>(&cb_map_))))
            return false;
    }
    timer_.Init(dev_.Get(), queue);
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)))) return false;
    }
    // the reflections: t0 the scene, t4 t5 its positions and indices (root views), b0, t1-t3 a table
    if (caps.RayQuery()) {
        refl_vs_.Attach(dxc::Compile(kReflectHlsl, "vs", "vs_6_5", err));
        if (refl_vs_) refl_ps_.Attach(dxc::Compile(kReflectHlsl, "ps", "ps_6_5", err));
        if (!refl_ps_) LOGE("modern water: reflection shader compile failed: %s", err.c_str());
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 1, 0, 0};
        D3D12_ROOT_PARAMETER params[5] = {};
        const UINT regs[3] = {0, 4, 5};
        for (int k = 0; k < 3; k++) {
            params[k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[k].Descriptor = {regs[k], 0};
            params[k].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[3].Descriptor = {0, 0};
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[4].DescriptorTable = {1, &srv};
        params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC d{5, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (refl_ps_ && !serialize(d, refl_root_)) refl_root_.Reset();
        refl_timer_.Init(dev_.Get(), queue);
    }
    LOGR("modern water: ready (FFT ocean, %u cascades of %u^2), ray traced reflections %s", kCascades, kN,
         refl_root_ ? "available" : "unavailable");
    return true;
}

bool ModernWater::MakeArray(Tex& t, DXGI_FORMAT fmt, uint32_t layers) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = Array(fmt, kN, layers);
    t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t.state, nullptr,
                                                   IID_PPV_ARGS(&t.res)));
}

void ModernWater::To(ID3D12GraphicsCommandList* cl, Tex& t, D3D12_RESOURCE_STATES s) {
    if (t.state == s) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = t.res.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = t.state;
    b.Transition.StateAfter = s;
    cl->ResourceBarrier(1, &b);
    t.state = s;
}

void ModernWater::Simulate(ID3D12GraphicsCommandList* cl, const Views& views, uint32_t& slot, double seconds) {
    const app::Settings& set = app::Get();
    SimConstants c{};
    float dt = last_seconds_ < 0 ? 0.0f : float(std::clamp(seconds - last_seconds_, 0.0, 0.1));
    last_seconds_ = seconds;
    c.time = float(std::fmod(seconds, 3600.0));
    c.gravity = 9.81f;
    c.chop = float(set.water_choppiness) / 100.0f;
    c.foam_decay = 0.6f;
    c.wind_x = 0.8f;
    c.wind_z = 0.6f;
    c.wind_speed = wind_ > 0 ? wind_ : float(set.water_wind);
    c.amp = 0.0017f;  // Phillips A: significant wave height about 0.2 V^2 / g (docs/SEA_OF_THIEVES_WATER.md)
    c.patch0 = kPatch[0];
    c.patch1 = kPatch[1];
    c.patch2 = kPatch[2];
    c.dt = dt;
    c.foam_bias = 0.35f + 0.5f * float(set.water_foam) / 100.0f;
    c.foam_gain = 4.0f;
    c.damp = 0.05f;

    auto cpu = [&](uint32_t k) { return D3D12_CPU_DESCRIPTOR_HANDLE{views.cpu.ptr + SIZE_T(k) * views.inc}; };
    auto gpu = [&](uint32_t k) { return D3D12_GPU_DESCRIPTOR_HANDLE{views.gpu.ptr + UINT64(k) * views.inc}; };
    auto srv = [&](uint32_t k, Tex* t, uint32_t layers, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = fmt;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2DArray.MipLevels = 1;
        v.Texture2DArray.ArraySize = layers;
        dev_->CreateShaderResourceView(t ? t->res.Get() : nullptr, &v, cpu(k));
    };
    auto uav = [&](uint32_t k, Tex* t, uint32_t layers, DXGI_FORMAT fmt) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = fmt;
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray.ArraySize = layers;
        dev_->CreateUnorderedAccessView(t ? t->res.Get() : nullptr, nullptr, &v, cpu(k));
    };
    const auto f32 = DXGI_FORMAT_R32G32B32A32_FLOAT, f16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
    const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // one dispatch: 4 descriptors (2 SRVs, 2 UAVs)
    auto dispatch = [&](ID3D12PipelineState* pso, Tex* s0, uint32_t s0l, DXGI_FORMAT s0f, Tex* s1, uint32_t s1l,
                        DXGI_FORMAT s1f, Tex* u0, uint32_t u0l, DXGI_FORMAT u0f, Tex* u1, uint32_t u1l,
                        DXGI_FORMAT u1f, uint32_t gx, uint32_t gy, uint32_t gz) {
        if (s0) To(cl, *s0, read);
        if (s1) To(cl, *s1, read);
        if (u0) To(cl, *u0, write);
        if (u1) To(cl, *u1, write);
        srv(slot, s0, s0l, s0f);
        srv(slot + 1, s1, s1l, s1f);
        uav(slot + 2, u0, u0l, u0f);
        uav(slot + 3, u1, u1l, u1f);
        cl->SetPipelineState(pso);
        cl->SetComputeRootDescriptorTable(0, gpu(slot));
        cl->SetComputeRootDescriptorTable(1, gpu(slot + 2));
        cl->Dispatch(gx, gy, gz);
        slot += 4;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        cl->ResourceBarrier(1, &b);
    };
    cl->SetComputeRootSignature(cs_root_.Get());
    cl->SetComputeRoot32BitConstants(2, 16, &c, 0);
    const uint32_t g8 = kN / 8;
    if (!made_spectrum_ || spectrum_wind_ != c.wind_speed) {
        dispatch(cs_init_.Get(), nullptr, 1, f32, nullptr, 1, f32, &h0_, kCascades, f32, nullptr, 1, f32, g8, g8,
                 kCascades);
        made_spectrum_ = true;
        spectrum_wind_ = c.wind_speed;
    } else {
        slot += 4;
    }
    dispatch(cs_time_.Get(), &h0_, kCascades, f32, nullptr, 1, f32, &spec_[0], kCascades * 2, f32, nullptr, 1, f32,
             g8, g8, kCascades);
    dispatch(cs_fft_h_.Get(), &spec_[0], kCascades * 2, f32, nullptr, 1, f32, &spec_[1], kCascades * 2, f32, nullptr,
             1, f32, kN, 1, kCascades * 2);
    dispatch(cs_fft_v_.Get(), &spec_[1], kCascades * 2, f32, nullptr, 1, f32, &spec_[0], kCascades * 2, f32, nullptr,
             1, f32, kN, 1, kCascades * 2);
    uint32_t cur = sim_frame_ & 1, prev = cur ^ 1;
    dispatch(cs_assemble_.Get(), &spec_[0], kCascades * 2, f32, &disp_[prev], kCascades, f16, &disp_[cur], kCascades,
             f16, &deriv_, kCascades, f16, g8, g8, kCascades);
    To(cl, disp_[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    To(cl, deriv_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

bool ModernWater::EnsureCopy(Tex& t, ID3D12Resource* of) {
    D3D12_RESOURCE_DESC d = of->GetDesc();
    if (t.res) {
        D3D12_RESOURCE_DESC have = t.res->GetDesc();
        if (have.Width == d.Width && have.Height == d.Height && have.Format == d.Format) return true;
        if (release_) release_(std::move(t.res));
        t.res.Reset();
    }
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    t.state = D3D12_RESOURCE_STATE_COPY_DEST;
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t.state, nullptr,
                                                   IID_PPV_ARGS(&t.res)));
}

bool ModernWater::EnsureInfo(uint32_t w, uint32_t h) {
    if (info_.res) {
        D3D12_RESOURCE_DESC have = info_.res->GetDesc();
        if (have.Width == w && have.Height == h) return true;
        if (release_) release_(std::move(info_.res));
        info_.res.Reset();
    }
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = kInfoFormat;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_CLEAR_VALUE cv{kInfoFormat, {0, 0, 0, 0}};
    info_.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, info_.state, &cv,
                                             IID_PPV_ARGS(&info_.res))))
        return false;
    dev_->CreateRenderTargetView(info_.res.Get(), nullptr, rtv_heap_->GetCPUDescriptorHandleForHeapStart());
    return true;
}

void ModernWater::CopyColor(ID3D12GraphicsCommandList* cl, ID3D12Resource* colour) {
    have_colour_copy_ = false;
    if (!colour || !EnsureCopy(colour_copy_, colour)) return;
    To(cl, colour_copy_, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(colour_copy_.res.Get(), colour);
    To(cl, colour_copy_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    have_colour_copy_ = true;
}

ID3D12PipelineState* ModernWater::ReflectPipeline(DXGI_FORMAT fmt) {
    auto& pso = refl_psos_[uint32_t(fmt)];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = refl_root_.Get();
    d.VS = {refl_vs_->GetBufferPointer(), refl_vs_->GetBufferSize()};
    d.PS = {refl_ps_->GetBufferPointer(), refl_ps_->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED |
                                                         D3D12_COLOR_WRITE_ENABLE_GREEN |
                                                         D3D12_COLOR_WRITE_ENABLE_BLUE;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = fmt;
    d.SampleDesc.Count = 1;
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) {
        LOGE("modern water: reflection pipeline for format %u failed", uint32_t(fmt));
        return nullptr;
    }
    return pso.Get();
}

void ModernWater::Reflect(ID3D12GraphicsCommandList* cl, uint32_t frame, const Views& views,
                          D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt, ID3D12Resource* depth, uint32_t w,
                          uint32_t h, D3D12_GPU_VIRTUAL_ADDRESS tlas, D3D12_GPU_VIRTUAL_ADDRESS positions,
                          D3D12_GPU_VIRTUAL_ADDRESS indices) {
    if (!Reflects() || drawn_frame_ != frame || !have_colour_copy_ || !info_.res || !depth) return;
    D3D12_RESOURCE_DESC id = info_.res->GetDesc();
    if (id.Width != w || id.Height != h) return;
    ID3D12PipelineState* pso = ReflectPipeline(fmt);
    if (!pso) return;
    To(cl, info_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    auto cpu = [&](uint32_t k) { return D3D12_CPU_DESCRIPTOR_HANDLE{views.cpu.ptr + SIZE_T(k) * views.inc}; };
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    v.Format = colour_copy_.res->GetDesc().Format;
    dev_->CreateShaderResourceView(colour_copy_.res.Get(), &v, cpu(0));
    v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dev_->CreateShaderResourceView(depth, &v, cpu(1));
    v.Format = kInfoFormat;
    dev_->CreateShaderResourceView(info_.res.Get(), &v, cpu(2));
    refl_timer_.Begin(cl, frame);
    cl->SetGraphicsRootSignature(refl_root_.Get());
    cl->SetPipelineState(pso);
    cl->SetGraphicsRootShaderResourceView(0, tlas);
    cl->SetGraphicsRootShaderResourceView(1, positions);
    cl->SetGraphicsRootShaderResourceView(2, indices);
    cl->SetGraphicsRootConstantBufferView(3, cb_drawn_);
    cl->SetGraphicsRootDescriptorTable(4, views.gpu);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vpt{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    cl->RSSetViewports(1, &vpt);
    cl->RSSetScissorRects(1, &sc);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);
    refl_timer_.End(cl);
}

bool ModernWater::EnsureDepthCopy(ID3D12Resource* depth) {
    D3D12_RESOURCE_DESC d = depth->GetDesc();
    if (depth_copy_.res) {
        D3D12_RESOURCE_DESC have = depth_copy_.res->GetDesc();
        if (have.Width == d.Width && have.Height == d.Height && have.Format == d.Format) return true;
        if (release_) release_(std::move(depth_copy_.res));
        depth_copy_.res.Reset();
    }
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    depth_copy_.state = D3D12_RESOURCE_STATE_COPY_DEST;
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, depth_copy_.state, nullptr,
                                                   IID_PPV_ARGS(&depth_copy_.res)));
}

void ModernWater::CopyDepth(ID3D12GraphicsCommandList* cl, ID3D12Resource* depth) {
    have_depth_copy_ = false;
    if (!depth || !EnsureDepthCopy(depth)) return;
    To(cl, depth_copy_, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(depth_copy_.res.Get(), depth);
    To(cl, depth_copy_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    have_depth_copy_ = true;
}

ID3D12PipelineState* ModernWater::Pipeline(DXGI_FORMAT fmt, bool swash) {
    if (swash && !swash_ps_) return nullptr;
    auto& pso = (swash ? swash_psos_ : psos_)[uint32_t(fmt)];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = swash ? D3D12_SHADER_BYTECODE{swash_vs_->GetBufferPointer(), swash_vs_->GetBufferSize()}
                 : D3D12_SHADER_BYTECODE{vs_->GetBufferPointer(), vs_->GetBufferSize()};
    d.PS = swash ? D3D12_SHADER_BYTECODE{swash_ps_->GetBufferPointer(), swash_ps_->GetBufferSize()}
                 : D3D12_SHADER_BYTECODE{ps_->GetBufferPointer(), ps_->GetBufferSize()};
    auto& b = d.BlendState.RenderTarget[0];
    b.BlendEnable = TRUE;  // see-through only at the shore's edge
    b.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    b.BlendOp = D3D12_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D12_BLEND_ZERO;
    b.DestBlendAlpha = D3D12_BLEND_ONE;
    b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                              D3D12_COLOR_WRITE_ENABLE_BLUE;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = TRUE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;  // reversed depth: nearer is greater
    if (swash) {  // at the ground's depth as the game had it before the sea: where the sea drew nearer, not drawn
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    }
    d.DSVFormat = kDepthFormat;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.BlendState.IndependentBlendEnable = TRUE;
    d.BlendState.RenderTarget[1].RenderTargetWriteMask = swash ? 0 : D3D12_COLOR_WRITE_ENABLE_ALL;  // the info, unblended
    d.NumRenderTargets = 2;
    d.RTVFormats[0] = fmt;
    d.RTVFormats[1] = kInfoFormat;
    d.SampleDesc.Count = 1;
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) {
        LOGE("modern water: pipeline for format %u failed", uint32_t(fmt));
        return nullptr;
    }
    return pso.Get();
}

void ModernWater::SetShore(std::vector<float> rg, float x0, float z0, float cell) {
    if (rg.size() != size_t(kShoreN) * kShoreN * 2) return;
    shore_new_ = std::move(rg);
    shore_next_[0] = x0;
    shore_next_[1] = z0;
    shore_next_[2] = cell;
    shore_dirty_ = true;
}

void ModernWater::UploadShore(ID3D12GraphicsCommandList* cl) {
    if (!shore_dirty_) return;
    shore_dirty_ = false;
    if (!shore_.res) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = d.Height = kShoreN;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32G32_FLOAT;
        d.SampleDesc.Count = 1;
        shore_.state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, shore_.state, nullptr,
                                                 IID_PPV_ARGS(&shore_.res)))) {
            shore_.res.Reset();
            return;
        }
    }
    const UINT pitch = kShoreN * 8;  // a multiple of 256, as a copy's rows must be
    D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = UINT64(pitch) * kShoreN;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buf;
    if (FAILED(dev_->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&buf))))
        return;
    void* m = nullptr;
    if (FAILED(buf->Map(0, nullptr, &m))) return;
    std::memcpy(m, shore_new_.data(), size_t(pitch) * kShoreN);
    buf->Unmap(0, nullptr);
    To(cl, shore_, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{shore_.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src{buf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32_FLOAT, kShoreN, kShoreN, 1, pitch};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    To(cl, shore_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    // the last upload's buffer may still be read by a frame in flight
    if (shore_up_ && release_) release_(std::move(shore_up_));
    shore_up_ = std::move(buf);
    shore_x0_ = shore_next_[0];
    shore_z0_ = shore_next_[1];
    shore_cell_ = shore_next_[2];
    shore_have_ = true;
    std::vector<float>().swap(shore_new_);
}

void ModernWater::Draw(ID3D12GraphicsCommandList* cl, uint32_t frame, const Views& views,
                       D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dsv, uint32_t w,
                       uint32_t h, ID3D12Resource* env, const Params& p) {
    if (!w || !h) return;
    ID3D12PipelineState* pso = Pipeline(fmt);
    if (!pso) return;
    timer_.Begin(cl, frame);
    UploadShore(cl);
    uint32_t slot = 0;
    Simulate(cl, views, slot, p.seconds);
    uint32_t cur = sim_frame_ & 1;
    sim_frame_++;

    // constants
    struct {
        float vp[16], inv_vp[16], eye[4], grid[4], patch[4], sun[4], sun_col[4], amb[4], fogc[4], fogp[4], deep[4],
            sss[4], size[4], shore[4], wakec[4], wake[kWakes * 8];
    } c{};
    static_assert(sizeof(c) <= kCbSize);
    std::memcpy(c.vp, p.vp, sizeof(c.vp));
    std::memcpy(c.inv_vp, p.inv_vp, sizeof(c.inv_vp));
    for (int k = 0; k < 3; k++) c.eye[k] = p.eye[k];
    c.eye[3] = p.sea_level;
    // the grid follows the camera, out to past the fog
    float radius = std::clamp(p.fog_end > p.fog_start ? p.fog_end * 1.3f : 30000.0f, 8000.0f, 120000.0f);
    // centred on the camera without steps: a step would move the far, coarse vertices across the waves at once, which
    // shows as the sea jumping a dozen times a second at flying speed
    c.grid[0] = p.eye[0];
    c.grid[1] = p.eye[2];
    c.grid[2] = radius;
    c.grid[3] = 7.4f;  // growth: cells about 0.7 units across at the centre for 30000
    for (int k = 0; k < 3; k++) c.patch[k] = 1.0f / kPatch[k];
    float len = std::sqrt(p.sun[0] * p.sun[0] + p.sun[1] * p.sun[1] + p.sun[2] * p.sun[2]);
    if (len <= 0) len = 1;
    float lin[3], top = 1e-3f;
    for (int k = 0; k < 3; k++) top = std::max(top, lin[k] = Linear(p.sun_col[k]));
    const float exposure = ModernSky::kExposure;
    for (int k = 0; k < 3; k++) {
        c.sun[k] = p.sun[k] / len;
        c.sun_col[k] = 0.65f + 0.35f * lin[k] / top;  // as the modern sky tints its sun
        c.amb[k] = Linear(p.ambient[k]);
        // the fog colour as radiance, so that after exposure it is the game's colour again
        c.fogc[k] = -std::log(1.0f - std::min(Linear(p.fog[k]), 0.995f)) / exposure;
    }
    c.sun[3] = 22.0f;
    c.sun_col[3] = 0.035f;  // a large sun for a broad, low highlight (Rare: "a large low sun reflection")
    c.amb[3] = exposure;
    c.fogc[3] = p.fog_start;
    c.fogp[0] = p.fog_end;
    c.fogp[1] = env ? 1.0f : 0.0f;
    c.fogp[2] = float(std::fmod(p.seconds, 3600.0));
    c.fogp[3] = 3.5f;  // how deep the surf and the shallows reach (units of water over the ground)
    // the scattering a little less green and bright: the sea had looked painted turquoise
    const float deep[3] = {0.0015f, 0.0075f, 0.014f}, sss[3] = {0.013f, 0.058f, 0.058f};
    for (int k = 0; k < 3; k++) {
        c.deep[k] = deep[k];
        c.sss[k] = sss[k];
    }
    c.deep[3] = float(app::Get().water_foam) / 50.0f;
    c.sss[3] = 0.35f;
    c.size[0] = float(w);
    c.size[1] = float(h);
    c.size[2] = 1.0f / float(w);
    c.size[3] = 1.0f / float(h);
    if (shore_have_) {
        c.shore[0] = shore_x0_;
        c.shore[1] = shore_z0_;
        c.shore[2] = 1.0f / (shore_cell_ * float(kShoreN));
        c.shore[3] = 1.0f;
    }
    uint32_t wn = p.wakes ? std::min(p.wake_count, kWakes) : 0;
    c.wakec[0] = float(wn);
    c.wakec[1] = app::Get().water_caustics ? 1.0f : 0.0f;
    if (wn) std::memcpy(c.wake, p.wakes, wn * 8 * sizeof(float));
    uint32_t cs = frame % kCbSlots;
    std::memcpy(cb_map_ + cs * kCbSize, &c, sizeof(c));
    cb_drawn_ = cb_->GetGPUVirtualAddress() + cs * kCbSize;
    drawn_frame_ = frame;

    // views: displacement, slopes, the depth copy, the environment
    auto cpu = [&](uint32_t k) { return D3D12_CPU_DESCRIPTOR_HANDLE{views.cpu.ptr + SIZE_T(k) * views.inc}; };
    D3D12_SHADER_RESOURCE_VIEW_DESC a{};
    a.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    a.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    a.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    a.Texture2DArray.MipLevels = 1;
    a.Texture2DArray.ArraySize = kCascades;
    dev_->CreateShaderResourceView(disp_[cur].res.Get(), &a, cpu(slot));
    dev_->CreateShaderResourceView(deriv_.res.Get(), &a, cpu(slot + 1));
    D3D12_SHADER_RESOURCE_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    dv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    dv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(have_depth_copy_ ? depth_copy_.res.Get() : nullptr, &dv, cpu(slot + 2));
    D3D12_SHADER_RESOURCE_VIEW_DESC ev{};
    ev.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ev.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    ev.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    ev.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(env, &ev, cpu(slot + 3));
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32G32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(shore_have_ ? shore_.res.Get() : nullptr, &sv, cpu(slot + 4));

    cl->SetGraphicsRootSignature(root_.Get());
    cl->SetPipelineState(pso);
    cl->SetGraphicsRootConstantBufferView(0, cb_->GetGPUVirtualAddress() + cs * kCbSize);
    cl->SetGraphicsRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{views.gpu.ptr + UINT64(slot) * views.inc});
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {rtv, {}};
    bool info = EnsureInfo(w, h);
    if (info) {
        To(cl, info_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtvs[1] = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        const float zero[4] = {};
        cl->ClearRenderTargetView(rtvs[1], zero, 0, nullptr);
    }
    cl->OMSetRenderTargets(info ? 2 : 1, rtvs, FALSE, &dsv);
    D3D12_VIEWPORT vpt{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    cl->RSSetViewports(1, &vpt);
    cl->RSSetScissorRects(1, &sc);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_INDEX_BUFFER_VIEW ibv{ib_->GetGPUVirtualAddress(), UINT(kGrid * kGrid * 6 * 4), DXGI_FORMAT_R32_UINT};
    cl->IASetIndexBuffer(&ibv);
    cl->DrawIndexedInstanced(kGrid * kGrid * 6, 1, 0, 0, 0);
    // the swash over the beach, where the game's depth had ground
    if (have_depth_copy_) {
        if (ID3D12PipelineState* sp = Pipeline(fmt, true)) {
            cl->SetPipelineState(sp);
            cl->DrawInstanced(3, 1, 0, 0);
        }
    }
    timer_.End(cl);
}

}  // namespace gpu
