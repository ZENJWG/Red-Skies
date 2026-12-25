#include "gpu/effects_budget.h"
#include "gpu/modern_water.h"
#include "gpu/raster/embedded.h"
#include "gpu/raster/ocean_sim.inc"
#include "gpu/raster/ocean_draw.inc"
#include "gpu/raster/water.inc"
#include "gpu/pso_cache.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/dxc.h"
#include "gpu/ext.h"
#include "gpu/modern_sky.h"
#include "gpu/water_lighting.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

// Gasgiant-style spectral cascades and local shallow water. See docs/OCEAN.md.
const char* kSimHlsl = R"(
Texture2DArray<float4> src0 : register(t0);
Texture2DArray<float4> src1 : register(t1);
RWTexture2DArray<float4> dst0 : register(u0);
RWTexture2DArray<float4> dst1 : register(u1);
cbuffer C : register(b0) {
    float time, gravity, chop, foam_decay;
    float wind_x, wind_z, wind_speed, amp;
    float patch0, patch1, patch2, dt;
    float foam_bias, foam_gain, damp, history;
    float2 origin; float cell, sea;
    float2 shift; float first, unused;
};
cbuffer Interaction : register(b1) {
    float4 tracks : packoffset(c20);
    float4 segments[48] : packoffset(c21);
};
Texture2DArray<float4> waves : register(t2);
SamplerState linearWrap : register(s0);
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

// Finite depth directional JONSWAP energy converted from frequency to the Cartesian FFT grid.
// The wind sea and a longer, oblique swell share the same band limits across all cascades.
float Omega(float k) { return sqrt(gravity * k * tanh(k * 80.0)); }
float SeaEnergy(float omega, float peak, float along, float gamma) {
    float sigma = omega < peak ? 0.07 : 0.09;
    float q = (omega / peak - 1.0) / sigma;
    float enhancement = pow(gamma, exp(-0.5 * q * q));
    float spread = lerp(3.0, 14.0, exp(-abs(omega / peak - 1.0) * 2.0));
    float direction = sqrt(spread / (4.0 * PI)) * pow(saturate(0.5 + 0.5 * along), spread);
    return direction * enhancement * exp(-1.25 * pow(peak / omega, 4.0)) / pow(omega, 5.0);
}
float2 H0(uint2 i, uint c) {
    float2 k = WaveK(i, c);
    float kl = length(k);
    float lo = c > 0 ? 2.0 * PI / Patch(c) * 6.0 : 0.0;
    float hi = c < 2 ? 2.0 * PI / Patch(c + 1) * 6.0 : 1e9;
    if (kl < 1e-6 || kl < lo || kl >= hi || any(i == N / 2)) return 0;
    float omega = Omega(kl);
    float th = tanh(kl * 80.0);
    float dw = 0.5 * gravity * (th + kl * 80.0 * (1.0 - th * th)) / omega;
    float peak = 0.88 * gravity / max(wind_speed, 1.0);
    float2 wind = float2(wind_x, wind_z);
    float2 swell = float2(0.6 * wind.x + 0.8 * wind.y, 0.6 * wind.y - 0.8 * wind.x);
    float power = SeaEnergy(omega, peak, dot(k / kl, wind), 3.3)
                + 0.12 * SeaEnergy(omega, peak * 0.70, dot(k / kl, swell), 1.8);
    float x = min(2.0, omega * sqrt(80.0 / gravity));
    float tma = x < 1 ? 0.5 * x * x : 1 - 0.5 * (2 - x) * (2 - x);
    float dk = 2.0 * PI / Patch(c);
    float variance = amp * gravity * gravity * power * tma * dw / kl * exp(-kl * kl * damp * damp);
    return Gauss(i, c) * sqrt(0.25 * variance) * dk;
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
    float w = -Omega(kl);
    float2 e = float2(cos(w * time), sin(w * time));
    float2 h = CMul(h0.xy, e) + CMul(h0.zw, float2(e.x, -e.y));
    float2 ih = IMul(h);
    float2 dx = ih * (k.x / kl), dz = ih * (k.y / kl);  // +i k/|k| h: positive chop converges at crests
    float2 dhdx = ih * k.x, dhdz = ih * k.y;              // i k h
    float2 dxdx = -h * (k.x * k.x / kl), dzdz = -h * (k.y * k.y / kl), dxdz = -h * (k.x * k.y / kl);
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
// Backtrace the foam through horizontal displacement and wind drift. Seed it where the surface folds.
[numthreads(8, 8, 1)]
void csassemble(uint3 id : SV_DispatchThreadID) {
    uint c = id.z;
    uint2 p = id.xy;
    float4 a = src0[uint3(p, c * 2)], b = src0[uint3(p, c * 2 + 1)];
    float jxx = 1.0 + chop * b.z, jzz = 1.0 + chop * b.w, jxz = chop * a.w;
    float J = jxx * jzz - jxz * jxz;
    float2 drift = float2(wind_x, wind_z) * (0.045 * wind_speed * dt);
    float2 shiftWave = chop * a.yz - src1[id].xz;
    float2 uv = (p + 0.5) / float(N) - (drift + shiftWave * 0.5) / Patch(c);
    float f = first ? 0 : src1.SampleLevel(linearWrap, float3(uv,c), 0).w;
    f *= exp(-foam_decay * dt);
    float seed = saturate((foam_bias - J) * foam_gain) * smoothstep(-0.15, 0.22, a.x);
    f = saturate(f + (1.0 - f) * seed * (1.0 - exp(-dt * 5.0)));
    dst0[uint3(p, c)] = float4(chop * a.y, a.x, chop * a.z, f);
    // Transform height slopes from the undisplaced FFT coordinates to world coordinates.
    // Clamp near folds to keep specular highlights bounded.
    float2 slope = float2(jzz * b.x - jxz * b.y, jxx * b.y - jxz * b.x) / max(J, 0.35);
    dst1[uint3(p, c)] = float4(clamp(slope, -3.0, 3.0), J, 0);
}
// Staggered shallow water. RGBA = surface elevation, east/north face velocity, foam.
// src0 is the terrain atlas, src1 the prior field. The intermediate pass keeps the old
// surface, so both cells sharing a face use exactly the same signed water flux.
// Visual surf uses substantial coastline, not individual rocks, and does not invent solver depth.
// A gently sloping visual shelf is a bounded fallback for old levels with abrupt seabed meshes.
float SurfZone(float4 ground, float seaLevel) {
    float d = ground.z;
    float bedDepth = max(seaLevel-ground.x,0.0);
    float virtualDepth = 0.25+0.065*d;
    float dep = min(bedDepth,virtualDepth);
    return smoothstep(2.0,9.0,d)*(1-smoothstep(95.0,165.0,d))
         * smoothstep(0.015,0.5,dep)*(1-smoothstep(7.0,16.0,dep))
         * (1-smoothstep(15.0,55.0,bedDepth));
}
float SurfPhase(float2 xz,float d,float t) {
    return d*0.205 + t*1.12 + 0.85*sin(dot(xz,float2(0.043,0.031)))
         + 0.52*sin(dot(xz,float2(-0.083,0.057)));
}
float SurfGroup(float2 xz,float t) {
    return 0.52+0.48*smoothstep(-0.8,0.8,sin(dot(xz,float2(0.027,-0.023))+t*0.16));
}
float2 SurfBands(float phase) {
    float age = frac(phase/6.283185307+0.065);
    float front = smoothstep(0.005,0.065,age)*(1-smoothstep(0.13,0.25,age));
    float tail = smoothstep(0.11,0.23,age)*(1-smoothstep(0.32,0.60,age));
    return float2(front,tail);
}

static const int S = 1024;
int2 Bound(int2 p) { return clamp(p, 0, S - 1); }
float Bed(int2 p) { return clamp(src0[int3(Bound(p), 0)].x - sea, -15.0, 3.0); }
float2 World(int2 p) { return origin + (float2(p) + 0.5) * cell; }
float OpenHeight(int2 p) {
    float2 xz = World(p);
    return waves.SampleLevel(linearWrap, float3(xz / patch0, 0), 0).y
         + waves.SampleLevel(linearWrap, float3(xz / patch1, 1), 0).y * 0.65;
}
bool Active(int2 p) {
    if (any(p < 0) || any(p >= S)) return false;
    float2 g = src0[int3(p,0)].xy;
    return g.x - sea < 2.5 && g.y < 330.0;
}
float4 History(int2 p) {
    int2 q = p + int2(shift);
    if (!history || any(q < 0) || any(q >= S)) return float4(max(0.0, Bed(p)), 0, 0, 0);
    return src1[int3(q, 0)];
}
float Height(int2 p) { return max(History(p).x, Bed(p)); }
float BlendOcean(float distance, float depth) {
    return max(smoothstep(125.0, 300.0, distance), smoothstep(8.0, 15.0, depth));
}
[numthreads(8,8,1)]
void csflow(uint3 id : SV_DispatchThreadID) {
    int2 p = int2(id.xy);
    float bed = Bed(p), range = src0[id].y;
    if (!Active(p)) { dst0[id] = float4(max(0.0, bed), 0, 0, 0); return; }
    float4 old = History(p);
    float eta = max(old.x, bed);
    float obstacle = 1-smoothstep(3.0,18.0,range);
    float open = BlendOcean(range, -bed) * (1-0.40*obstacle);
    // Relax at the offshore boundary, not at the beach; propagate the wave inland.
    float incoming = OpenHeight(p);
    eta = max(bed, lerp(eta, incoming, history ? 1.0 - exp(-dt * 3.0 * open) : open));
    int2 px = p + int2(1,0), pz = p + int2(0,1);
    float2 next = float2(Height(px), Height(pz));
    float2 sill = max(bed, float2(Bed(px), Bed(pz)));
    float2 head = max(eta, next) - sill;
    float2 vel = old.yz + (gravity * dt / cell) * (eta - next);
    float dep = max(0.0, eta - bed);
    vel *= exp(-dt * (0.10 + 0.22 / (dep + 0.35)));
    float2 orbital = incoming * sqrt(gravity / max(dep, 1.0)) * float2(wind_x, wind_z);
    vel = lerp(vel, orbital, saturate(dt * 1.8 * open));
    float foam = old.w;
    float2 xz = World(p);
    [loop] for (uint i = 0; i < min((uint)tracks.x, 24u); ++i) {
        float4 a = segments[2*i], b = segments[2*i + 1];
        float2 ab = a.zw - a.xy;
        float u = saturate(dot(xz - a.xy, ab) / max(dot(ab,ab), 0.001));
        float2 off = xz - (a.xy + u * ab);
        float r = length(off);
        float intensity = b.z * saturate(1 - lerp(b.x, b.y, u) / 3.0) * saturate(1 - r / max(b.w, cell));
        vel += dt * 14 * intensity * off / max(r, 0.5);
        foam += dt * 3 * intensity;
    }
    // Faces are shared by the two cells. Do not transport water into a solid or beyond the grid.
    vel *= smoothstep(0.0, 0.12, head);
    if (!Active(px)) vel.x = 0;
    if (!Active(pz)) vel.y = 0;
    dst0[id] = float4(eta, clamp(vel, -5.0, 5.0), saturate(foam));
}
float4 Flow(int2 p) { return src1[int3(Bound(p),0)]; }
float Flux(float speed, float a, float b, float sill) {
    return speed * max(0.0, (speed > 0 ? a : b) - sill);
}
float WetFace(int2 a, int2 b, float speed) {
    // csflow already zeroes all closed faces, including inactive neighbours.
    if (speed == 0.0 || any(a < 0) || any(b >= S)) return 0;
    return Flux(speed, Flow(a).x, Flow(b).x, max(Bed(a), Bed(b)));
}
float FoamAt(int2 p) {
    if (!Active(p)) return 0;
    float4 a = Flow(p);
    return a.w * smoothstep(0.005, 0.08, a.x - Bed(p));
}
float AdvectFoam(float2 p) {
    int2 a = int2(floor(p));
    float2 f = frac(p);
    return lerp(lerp(FoamAt(a), FoamAt(a+int2(1,0)), f.x),
                lerp(FoamAt(a+int2(0,1)), FoamAt(a+1), f.x), f.y);
}
[numthreads(8,8,1)]
void cscoast(uint3 id : SV_DispatchThreadID) {
    int2 p = int2(id.xy), x = int2(1,0), z = int2(0,1);
    float bed = Bed(p), range = src0[id].y;
    if (!Active(p)) { dst0[id] = float4(max(0.0, bed), 0, 0, 0); return; }
    float4 a = Flow(p), w = Flow(p-x), s = Flow(p-z);
    float outflow = WetFace(p,p+x,a.y) + WetFace(p,p+z,a.z)
                  - WetFace(p-x,p,w.y) - WetFace(p-z,p,s.z);
    float eta = clamp(a.x - outflow * dt / cell, max(bed, -2.5), 2.5);
    float depth = eta - bed;
    float2 v = 0.5 * (a.yz + float2(w.y,s.z));
    float compression = max(0.0, w.y + s.z - a.y - a.z) / cell;
    float curl = abs(Flow(p+x).z - w.z - Flow(p+z).y + s.y) / (2.0 * cell);
    float froude = length(v) / sqrt(gravity * max(depth, 0.06));
    float wet = smoothstep(0.025, 0.20, depth);
    float crest = smoothstep(0.28, 0.85, max(eta,0.0) / max(depth, 0.12));
    float breaking = crest * smoothstep(0.04, 0.35, compression + 0.22 * froude);
    float impact = smoothstep(0.07, 0.8, compression + 0.55 * curl) * smoothstep(0.1, 0.7, length(v));
    float shallow = 1 - smoothstep(4.0, 14.0, depth);
    float obstacle = 1-smoothstep(3.0,18.0,range);
    // Broad surf zone: even moderately spilling crests can entrain foam.
    float spilling = smoothstep(0.12,0.45,max(eta,0.0)/max(depth,0.25))
                   * smoothstep(0.12,0.7,froude+2.0*compression);
    float source = wet * (shallow*(1.7*breaking+0.65*spilling) + max(shallow,0.65*obstacle)*1.15*impact);
    // Keep residual foam weaker than the active crest so multiple fronts remain visible.
    float4 ground = src0[id];
    float zone = SurfZone(ground,sea);
    if (zone > 0.001) {
        float2 xz = World(p);
        float2 bands = SurfBands(SurfPhase(xz,ground.z,time));
        source += wet*zone*SurfGroup(xz,time)*bands.x*0.25;
    }
    source *= lerp(0.28,0.85,smoothstep(2.0,16.0,range));
    float2 back = clamp(float2(p) - v * dt / cell, 0.0, float(S-1));
    float f = AdvectFoam(back);
    // Keep an attenuated residual in newly dry cells, but never seed them simply because they are on land.
    f = max(f, a.w * (1-wet) * exp(-dt * 1.5));
    f *= exp(-dt * lerp(1.7, 0.24, wet));
    f += (1-f) * (1-exp(-dt * source * 3.0));
    dst0[id] = float4(eta, a.yz, saturate(f));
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
    float4 amb;      // independently scaled ambient radiance, exposure
    float4 fogc;     // fog radiance, start
    float4 fogp;     // end, environment there (1), seconds, shore width
    float4 deep;     // deep colour, foam amount
    float4 sss;      // subsurface colour, 1 / the peak mask's height
    float4 size;     // w h 1/w 1/h
    float4 shore;    // the shore map: corner x z, 1 / its width, 1 when there is one
    float4 wakec;    // count, caustics/glitter, coastal cell size, coastal spray strength
    float4 wake[48]; // per wake: x0 z0 x1 z1, age0 age1 strength signed width (negative = flyby)
    float4 lighting;
    float4 fly_bounds, boat_bounds; // conservative XZ bounds for wake shader rejection
    float4 plants;   // algae afloat (1)
};
Texture2DArray<float4> disp : register(t0);
Texture2DArray<float4> deriv : register(t1);
Texture2D<float> scene_depth : register(t2);
Texture2D<float4> env : register(t3);
Texture2D<float4> shore_map : register(t4);  // bed, obstacle distance, substantial coast distance, authored flag
Texture2D<float4> coast : register(t5);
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
// World-space bathymetry and the local solver use the same atlas coordinates.
float4 ShoreData(float2 xz, out float valid) {
    float2 uv = (xz - shore.xy) * shore.z;
    valid = 0;
    if (shore.w <= 0 || any(uv <= 0) || any(uv >= 1)) return float4(eye.w - 60.0, 1e5, 1e5, 0);
    float2 edge = min(uv, 1 - uv);
    valid = smoothstep(0.0, 0.055, min(edge.x, edge.y));
    return shore_map.SampleLevel(clamp_linear, uv, 0);
}
float4 Coastal(float2 xz, out float weight) {
    float valid;
    float4 terrain = ShoreData(xz, valid);
    weight = 0;
    if (wakec.z <= 0 || valid <= 0) return 0;
    float h = terrain.x - eye.w;
    float depthWeight = 1 - smoothstep(8, 15, -h);
    float obstacleWeight = 0.45*(1-smoothstep(3.0,18.0,terrain.y));
    weight = valid * (1 - smoothstep(125, 300, terrain.y))
             * max(depthWeight,obstacleWeight) * (1 - smoothstep(2.0, 2.5, h));
    if (weight <= 0) return 0;
    float4 state = coast.SampleLevel(clamp_linear, (xz - shore.xy) * shore.z, 0);
    // A dry cell stores its bed elevation; it is not a water surface.
    state.x = lerp(min(state.x,0.0),state.x,smoothstep(0.015,0.16,state.x-h));
    return state;
}
float2 CoastSlope(float2 xz) {
    float2 uv = (xz - shore.xy) * shore.z;
    float2 d = float2(shore.z * wakec.z, 0);
    float2 grad = float2(coast.SampleLevel(clamp_linear, uv + d.xy, 0).x - coast.SampleLevel(clamp_linear, uv - d.xy, 0).x,
                         coast.SampleLevel(clamp_linear, uv + d.yx, 0).x - coast.SampleLevel(clamp_linear, uv - d.yx, 0).x)
                  / max(2.0 * wakec.z, 0.01);
    return clamp(grad, -0.9, 0.9);
}
// Approximate Voronoi cell walls: two nearest feature distances. Domain warp and two
// scales yield open bubble webs instead of the old smooth white noise blobs.
float CellWalls(float2 q, float width) {
    float2 base = floor(q), f = frac(q);
    float a = 1e4, b = 1e4;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            float2 o = float2(x,y), k = base + o;
            float2 jitter = 0.15 + 0.7 * float2(ShoreHash(k), ShoreHash(k + 19.17));
            float2 r = o + jitter - f;
            float d = dot(r,r);
            b = min(b, max(a,d)); a = min(a,d);
        }
    }
    return 1-smoothstep(width, width+0.10, sqrt(b)-sqrt(a));
}
float FoamLace(float2 pos, float2 vel, float t, float footprint, float density) {
    float2 q = pos - vel * (0.8+0.2*sin(t*0.5));
    float coverage = saturate(density);
    float2 warp = float2(ShoreNoise(q*0.12),ShoreNoise(q*0.12+13.7))-0.5;
    q += warp*5.0;
    float macro = ShoreNoise(q*0.21+4.0);
    float meso = ShoreNoise(q*0.77+23.0);
    float patchNoise = macro*0.58+meso*0.42;
    float threshold = lerp(0.83,0.29,coverage);
    float filled = smoothstep(threshold-0.09,threshold+0.09,patchNoise);
    float body = filled*smoothstep(0.02,0.64,coverage);
    float edge = smoothstep(threshold-0.23,threshold-0.07,patchNoise)*(1-filled);
    float fine = 0.35;
    [branch] if (footprint < 0.75 && coverage > 0.035) {
        float wall = CellWalls(q*2.3,0.022+0.025*coverage);
        fine = lerp(wall*smoothstep(0.27,0.7,ShoreNoise(q*4.1+7.7)),0.35,smoothstep(0.13,0.75,footprint));
    }
    float result = saturate(body + edge*fine*coverage*0.48 + coverage*0.045);
    return lerp(result,coverage*0.64,smoothstep(1.5,7.0,footprint));
}
// Visual surf uses substantial coastline, not individual rocks, and does not invent solver depth.
// A gently sloping visual shelf is a bounded fallback for old levels with abrupt seabed meshes.
float SurfZone(float4 ground, float seaLevel) {
    float d = ground.z;
    float bedDepth = max(seaLevel-ground.x,0.0);
    float virtualDepth = 0.25+0.065*d;
    float dep = min(bedDepth,virtualDepth);
    return smoothstep(2.0,9.0,d)*(1-smoothstep(95.0,165.0,d))
         * smoothstep(0.015,0.5,dep)*(1-smoothstep(7.0,16.0,dep))
         * (1-smoothstep(15.0,55.0,bedDepth));
}
float SurfPhase(float2 xz,float d,float t) {
    return d*0.205 + t*1.12 + 0.85*sin(dot(xz,float2(0.043,0.031)))
         + 0.52*sin(dot(xz,float2(-0.083,0.057)));
}
float SurfGroup(float2 xz,float t) {
    return 0.52+0.48*smoothstep(-0.8,0.8,sin(dot(xz,float2(0.027,-0.023))+t*0.16));
}
float2 SurfBands(float phase) {
    float age = frac(phase/6.283185307+0.065);
    float front = smoothstep(0.005,0.065,age)*(1-smoothstep(0.13,0.25,age));
    float tail = smoothstep(0.11,0.23,age)*(1-smoothstep(0.32,0.60,age));
    return float2(front,tail);
}
// x = height, y = slope along the shore normal, z = active whitewater coverage.
float3 SurfProfile(float2 xz, float4 terrain, float t, float footprint) {
    float d = terrain.z;
    // Incoming crests continue onto the wet beach, then lose energy inland.
    float run = smoothstep(-12.0,-1.5,d)*(1-smoothstep(6.0,32.0,d))
              * (1-smoothstep(0.85,1.45,terrain.x-eye.w))
              * (1-smoothstep(6.0,18.0,eye.w-terrain.x));
    float zone = max(run,SurfZone(terrain,eye.w));
    if (zone <= 0.001) return 0;
    float phase = SurfPhase(xz,d,t);
    float group = SurfGroup(xz,t);
    float offshore = clamp(0.23*(0.25+0.065*d),0.0,1.1);
    float a = lerp(offshore,0.66+0.20*smoothstep(0.0,10.0,d),run)*zone*group;
    float height = a*(cos(phase)+0.30*cos(2.0*phase));
    float slope = -a*0.205*(sin(phase)+0.60*sin(2.0*phase));
    float2 bands = SurfBands(phase);
    float broken = 0.32+0.68*smoothstep(0.22,0.76,ShoreNoise(xz*0.12+float2(t*0.025,-t*0.016)));
    float white = zone*broken*group*saturate(bands.x*1.1+bands.y*0.38)*(0.35+0.65*smoothstep(-5.0,6.0,d));
    white = lerp(white,zone*group*0.24,smoothstep(3.0,13.0,footprint));
    return float3(height,slope,white);
}
// Local wake profile evaluated in world space. The wide, spreading wave packet
// displaces the ocean mesh; small ripples and aerated streaks are shaded per pixel.
// Aircraft segments are packed first, with negative width. No extra textures or passes.
float4 Flyby(float2 xz, bool surfaceDetail) {
    float height = 0, foam = 0, weights = 0;
    float2 slope = 0;
    uint count = min((uint)lighting.y,24u);
    if (!count || any(xz<fly_bounds.xy) || any(xz>fly_bounds.zw)) return 0;
    [loop] for (uint wi=0; wi<count; ++wi) {
        float4 a=wake[wi*2], b=wake[wi*2+1];
        float width=-b.w;
        float reach=width*1.85+6.0;
        if (any(xz < min(a.xy,a.zw)-reach) || any(xz > max(a.xy,a.zw)+reach)) continue;
        float2 ab=a.zw-a.xy;
        float u=saturate(dot(xz-a.xy,ab)/max(dot(ab,ab),1e-4));
        float2 off=xz-a.xy-ab*u;
        float r=length(off);
        float age=max(0.0,lerp(b.x,b.y,u));
        float fade=1-smoothstep(0.12,3.0,age);
        float spread=width*(0.65+0.18*age)+1.2*age;
        float radius=spread*1.55;
        if (r>=radius || fade<=0) continue;
        float q=r/max(radius,0.1);
        float envelope=(1-q*q); envelope*=envelope;
        float phase=(r-age*2.8)*0.72;
        float amp=0.38*b.z*fade;
        float wave=cos(phase)-0.30;
        height+=amp*envelope*wave;
        weights+=envelope;
        if (surfaceDetail) {
            float2 radial=off/max(r,0.10);
            float derivative=-4*q*(1-q*q)/max(radius,0.1);
            slope+=radial*amp*(derivative*wave-0.72*envelope*sin(phase));
            float ripple=sin((r-age*3.4)*2.1)*0.14*b.z*fade*envelope;
            slope+=radial*ripple;
            // Twin turbulent streaks and softer aeration in their centre.
            float belt=1-smoothstep(spread*0.13,spread*0.50,abs(r-spread*0.38));
            float core=(1-smoothstep(0.0,spread*0.6,r))*0.40;
            float streak=0.70+0.30*sin(dot(xz,float2(0.41,0.63))+age*2.0);
            foam=max(foam,b.z*fade*fade*max(core,belt)*streak);
        }
    }
    return float4(clamp(height/max(1.0,weights),-0.65,0.65),
                  clamp(slope/max(1.0,weights),-0.8,0.8),saturate(foam));
}
VO vs(uint id : SV_VertexID) {
    uint gx = id % (G + 1), gz = id / (G + 1);
    float2 a = float2(gx, gz) / G * 2.0 - 1.0;
    float2 xz = grid.xy + float2(Grow(a.x), Grow(a.y));
    float d = length(xz - eye.xz);
    float3 o = 0;
    [unroll] for (uint c = 0; c < 3; c++) o += disp.SampleLevel(wrap, float3(xz * patch[c], c), 0).xyz * Fade(c, d);
    float weight;
    float4 local = Coastal(xz, weight);
    float lift = local.x * weight;
    o.y = lerp(o.y, local.x, weight);
    float atlasValid;
    float4 terrain = ShoreData(xz,atlasValid);
    float3 surfWave = SurfProfile(xz,terrain,fogp.z,0);
    o.y += atlasValid*surfWave.x*(0.88-0.13*weight);
    // The radial grid becomes coarse far from the camera; fade displacement there.
    if (lighting.y > 0 && d < 600.0) {
        float meshFade=1-smoothstep(180.0,600.0,d);
        float wet=1-atlasValid*smoothstep(eye.w-0.15,eye.w+0.3,terrain.x);
        o.y += Flyby(xz,false).x*meshFade*wet;
    }
    // Velocity is not displacement. Retain a little fine wave detail but no artificial sideways mesh shift.
    o.xz *= 1.0 - 0.88 * weight;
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
// The same advancing waterline controls the water mesh and the film over beach pixels.
float3 Swash(float2 xz, float t) {
    float weight;
    float4 local = Coastal(xz, weight);
    float tide = disp.SampleLevel(wrap, float3(xz * patch.x, 0), 0).y
               + disp.SampleLevel(wrap, float3(xz * patch.y, 1), 0).y;
    float valid;
    float4 terrain = ShoreData(xz,valid);
    float3 wave = valid*SurfProfile(xz,terrain,t,0);
    float waterline = lerp(tide, local.x, weight) + wave.x*(0.88-0.13*weight);
    return float3(waterline, max(0.12, abs(waterline) + 0.28 * local.w), saturate(local.w*weight + wave.z));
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
    uint wn = min((uint)wakec.x,24u);
    if (all(i.flat>=boat_bounds.xy) && all(i.flat<=boat_bounds.zw))
    for (uint wi = min((uint)lighting.y,wn); wi < wn; wi++) {
        float4 wa = wake[wi * 2], wb = wake[wi * 2 + 1];
        float reach = wb.w * 2.5 * (0.6 + 0.9 * max(wb.x,wb.y));
        if (any(i.flat < min(wa.xy,wa.zw)-reach) || any(i.flat > max(wa.xy,wa.zw)+reach)) continue;
        float2 ab = wa.zw - wa.xy;
        float u = saturate(dot(i.flat - wa.xy, ab) / max(dot(ab, ab), 1e-4));
        float2 off = i.flat - wa.xy - ab * u;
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
    float coastWeight;
    float4 flow = Coastal(i.flat, coastWeight);
    if (coastWeight > 0) slope = slope * (1 - 0.65 * coastWeight) + CoastSlope(i.flat) * coastWeight;
    float atlasValid;
    float4 terrain = ShoreData(i.flat,atlasValid);
    float footprint = max(length(ddx(p.xz)), length(ddy(p.xz)));
    if (lighting.y > 0) {
        float4 fly = Flyby(i.flat,true);
        float wet = 1-atlasValid*smoothstep(eye.w-0.15,eye.w+0.3,terrain.x);
        slope += fly.yz*wet*(1-smoothstep(1.0,5.0,footprint));
        wake_foam = max(wake_foam,fly.w*2.1*wet);
    }
    float3 surfWave = 0;
    [branch] if (atlasValid > 0 && terrain.z < 165.0) {
        surfWave = SurfProfile(i.flat,terrain,fogp.z,footprint)*atlasValid;
        float2 uv = (i.flat-shore.xy)*shore.z;
        float2 stepUV = float2(shore.z*max(wakec.z,3.0),0);
        float2 grad = float2(shore_map.SampleLevel(clamp_linear,uv+stepUV.xy,0).z-shore_map.SampleLevel(clamp_linear,uv-stepUV.xy,0).z,
                             shore_map.SampleLevel(clamp_linear,uv+stepUV.yx,0).z-shore_map.SampleLevel(clamp_linear,uv-stepUV.yx,0).z);
        slope += clamp(grad/max(2.0*max(wakec.z,3.0),0.01),-1.5,1.5)*surfWave.y*(0.88-0.13*coastWeight);
    }
    float3 N = normalize(float3(-slope.x, 1.0, -slope.y));
    float lip_glow = coastWeight * flow.w * saturate(flow.x);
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
        refl = lerp(fogc.rgb, amb.rgb * 0.6, saturate(R.y * 3.0));
    }

    // The sky environment contains HDR cloud radiance and can retain a bright legacy light at night.
    // Limit only its night contribution, preserving hue, reflected cloud detail and the daytime sky.
    float reflPeak = max(refl.r,max(refl.g,refl.b));
    float3 nightRefl = refl * min(1.0,0.16/max(reflPeak,1e-5));
    refl = lerp(refl,nightRefl,lighting.x);

    // the sun as a sphere light: the point on it nearest the reflected ray, energy renormalised (Karis 2013)
    float3 Ls = sun.xyz;
    float3 to_ray = dot(Ls, R) * R - Ls;
    float3 l = normalize(Ls + to_ray * saturate(sun_col.w / max(length(to_ray), 1e-5)));
    // Specular anti-aliasing: broaden the lobe when normal detail is sub-pixel.
    float normalVariance = dot(ddx(N),ddx(N)) + dot(ddy(N),ddy(N));
    float rough = sqrt(0.10*0.10 + min(0.12, normalVariance*0.35));
    float wide = saturate(rough + sun_col.w / 3.0);
    float sphere_norm = (rough / wide) * (rough / wide);
    float3 H = normalize(V + l);
    float Fs = 0.02 + 0.98 * pow(1.0 - saturate(dot(V, H)), 5.0);
    float spec = min(2.5, GGX(saturate(dot(N, H)), rough) * sphere_norm * Fs / (4.0 * max(nv, 0.15))) * step(0.0, dot(N, l));

    // the water itself (Rare): deep and subsurface colours, blended by view angle, sun direction and wave peaks
    float peak = saturate(i.peak * sss.w + lip_glow);
    float back = pow(saturate(dot(sun.xyz, -V)), 4.0) * pow(saturate(0.5 - 0.5 * dot(sun.xyz, N)), 3.0);
    float k1 = 3.0 * peak * back;           // light through the back of a wave
    float k2 = 0.4 * pow(nv, 2.0);          // looking down into the water
    float s = saturate(k1 + k2 + 0.35 * peak);
    float3 light = sunI * (0.3 + 0.7 * saturate(sun.y)) + amb.rgb * 0.5;
    float3 body = lerp(deep.rgb, sss.rgb, s) * light;
    float3 col = body * (1.0 - F) + refl * F + spec * sunI;
    // glitter: the sun caught by the small facets of the waves, sharp points of light within the broad highlight
    if (wakec.y > 0) {
        float g = pow(saturate(dot(R, sun.xyz)), 2500.0) * 30.0 * Fs * saturate(sun.y * 5.0);
        col += sunI * min(g,0.035) * (1.0 - saturate(dist / 6000.0)) * (1-smoothstep(0.01,0.12,normalVariance));
    }

    // foam: where the waves fold, and along the shore by the depth of the water over what is under it
    float shore_t = 1e9, depth = 1e9, ground_y = -1e9;
    float2 ground_xz = p.xz;
    float d = scene_depth.Load(int3(int2(i.p.xy), 0));
    if (d > 0 && d < 1) {
        float2 ndc = float2(i.p.x * size.z * 2.0 - 1.0, 1.0 - i.p.y * size.w * 2.0);
        float4 h = mul(inv_vp, float4(ndc, 1.0 - d, 1.0));
        float3 g = h.xyz / (abs(h.w) > 1e-7 ? h.w : 1e-7);
        shore_t = length(g - eye.xyz) - dist;
        depth = max(p.y - g.y, 0.0);  // straight down, so it does not change with the view's angle
        ground_y = g.y;
        ground_xz = g.xz;
        if (shore_t < -0.1 || ground_y > eye.w + 1.4) {
            shore_t = depth = 1e9;
            ground_y = -1e9;
            ground_xz = p.xz;
        }
    }
    float t = fogp.z;
    float sw = fogp.w;
    float atlasDepth = max(p.y-terrain.x, 0.0);
    // Ray intersection can be far behind the water pixel; don't let it suppress coastal surf.
    // Optical depth blends toward the world atlas when the ray hits a distant surface.
    float screenConfidence = (depth < 1e8) ? 1-smoothstep(6.0,35.0,max(shore_t,0.0)) : 0;
    float opticalDepth = lerp(lerp(60.0,atlasDepth,atlasValid),depth < 1e8 ? depth : 60.0,screenConfidence);
    if (atlasValid <= 0 && depth < 1e8) opticalDepth = depth;
    float shallow = 1-smoothstep(0.05, sw, opticalDepth);
    float3 sw3 = float3(p.y-eye.w,0,flow.w);
    if (depth < 6.0 && shore_t < 18.0) sw3 = Swash(ground_xz,t);
    float de = depth < 1e8 ? eye.w - ground_y + sw3.x : 1e9;
    if (depth < 1e8 && de <= -0.08 && shore_t < 1.0) discard;
    float surf = 0;
    float density = flow.w * coastWeight * lerp(0.16,0.54,smoothstep(2.0,20.0,terrain.y));
    // Coverage union retains both the advected solver foam and a coherent sub-grid breaker trail.
    density = 1-(1-saturate(density))*(1-saturate(surfWave.z*1.25));
    // When the static triangle cache has not supplied an atlas, visible shallow seabed
    // can still give a weak, camera-dependent fallback. It is not a collision simulation.
    if (atlasValid < 0.5 && screenConfidence > 0.4 && depth > 0.10 && depth < 5.5) {
        float4 proxyTerrain = float4(eye.w-depth,depth*10.0,depth*10.0,0);
        float fallback = SurfProfile(ground_xz,proxyTerrain,t,footprint).z;
        density = max(density,fallback*0.45*screenConfidence*(1-atlasValid));
    }
    // Only a narrow, broken, moving contact accent. It must not become a white outline.
    if (shallow > 0 && depth < 1e8) {
        float noise = ShoreNoise(p.xz*0.32 + float2(t*0.09,-t*0.05));
        float contact = (1-smoothstep(0.06,0.42,max(de,0.0))) * (1-smoothstep(0.05,1.15,shore_t));
        float active = smoothstep(0.38,0.75,noise + 0.16*sw3.z);
        density = max(density, contact * active * shallow * (0.08+0.52*sw3.z));
    }
    foam *= (1 - 0.82 * coastWeight) * lerp(0.18,1.0,smoothstep(2.0,18.0,terrain.y));
    float amount = max(0.0,deep.w);
    float combined = 1-exp(-(foam*0.64 + density*1.8 + wake_foam*0.75)*amount);
    if (combined > 0.008) surf = FoamLace(i.flat, flow.yz, t, footprint, combined);
    float fm = patch.w >= 4.5 ? 0 : saturate(surf);
    // Foam scatters diffusely and is rougher than clear water, with no clipped pure-white outline.
    float3 foam_col = float3(0.82,0.88,0.87) * (sunI * (0.018+0.025*saturate(dot(N,sun.xyz))) + amb.rgb * 0.07);
    // Beer-Lambert transmission in game units: shallow water keeps the underlying terrain visible.
    float3 trans = exp(-float3(0.34,0.16,0.095)*opticalDepth / max(nv,0.34));
    float3 shallowBody = sss.rgb * light * float3(0.83,0.87,0.86);
    col = lerp(col, shallowBody*(1-F)+refl*F+spec*sunI, shallow*0.40);
    // algae and weed afloat in the calm of the shallows, in torn mats that ride the current; the surf breaks them up
    if (plants.x > 0 && opticalDepth > 0.35 && opticalDepth < 5.5) {
        float2 q = p.xz + flow.yz*0.6 + float2(sin(t*0.05),cos(t*0.043))*1.6;
        float mats = ShoreNoise(q*0.045)*0.62 + ShoreNoise(q*0.21+17)*0.38;
        float torn = ShoreNoise(q*1.3+5) * (1-smoothstep(0.15,0.8,footprint)) + 0.5*smoothstep(0.15,0.8,footprint);
        float mat = smoothstep(0.60,0.74,mats + (torn-0.5)*0.22);
        mat *= smoothstep(0.35,1.0,opticalDepth) * (1-smoothstep(3.0,5.5,opticalDepth)) * (1-saturate(density*4)) * plants.x;
        float3 weed = lerp(float3(0.13,0.19,0.05),float3(0.24,0.27,0.09),torn) * (sunI*(0.018+0.025*saturate(dot(N,sun.xyz)))+amb.rgb*0.07);
        col = lerp(col, weed, mat*0.60);
    }
    col = lerp(col, foam_col, fm);

    // Debug only: set to 1 for atlas coverage/distance/depth, 2 for foam sources.
    int WATER_DEBUG_VIEW = (int)patch.w;
    if (WATER_DEBUG_VIEW > 0 && WATER_DEBUG_VIEW < 5) {
        PO debugOut;
        float3 rgb = WATER_DEBUG_VIEW == 1
            ? lerp(float3(0.75,0.0,0.75),float3(1-saturate(terrain.z/165.0),saturate(atlasDepth/30.0),coastWeight),atlasValid)
            : WATER_DEBUG_VIEW == 2 ? float3(surfWave.z,saturate(flow.w*coastWeight),fm)
            : WATER_DEBUG_VIEW == 3 ? lerp(float3(0.75,0,0.75),float3(1-saturate(terrain.y/165.0),1-saturate(terrain.z/165.0),terrain.w),atlasValid)
            : lerp(float3(0.75,0,0.75),float3(SurfZone(terrain,eye.w),surfWave.z,saturate(atlasDepth/55.0)),atlasValid);
        debugOut.c = float4(rgb,1);
        debugOut.info = float4(N.x,N.z,0,i.p.z);
        return debugOut;
    }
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
    float opacity = saturate(1.0-dot(trans,float3(0.25,0.5,0.25)));
    float alpha = depth < 1e8 ? lerp(saturate(F + opacity*(1-F)),1.0,fm) : 1.0;
    if (depth < 1e8) alpha *= lerp(smoothstep(0.0,0.32,shore_t),smoothstep(0.0,0.08,shore_t),fm);
    // the caustics on the sand under the see-through shallows: light added to the water's colour so that, blended at
    // its alpha, it shows on the seabed behind it; strongest a little under the surface, none where foam covers it
    if (wakec.y > 0 && depth < 1e8) {
        float cw = shallow * smoothstep(0.25, 1.4, depth) * (1.0 - fm) * saturate(sun.y * 4.0);
        if (cw > 0.001) {
            float c = CausticNet(ground_xz, t) * cw;
            col += sunI * c * 0.018 * min((1.0 - alpha) / max(alpha, 0.1), 4.0);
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
    if (patch.w > 0.5) discard;
    float d = scene_depth.Load(int3(int2(sp.xy), 0));
    if (!(d > 0 && d < 1)) discard;
    float2 ndc = float2(sp.x * size.z * 2.0 - 1.0, 1.0 - sp.y * size.w * 2.0);
    float4 hh = mul(inv_vp, float4(ndc, 1.0 - d, 1.0));
    float3 g = hh.xyz / hh.w;
    float h = g.y - eye.w;
    float t = fogp.z;
    float valid;
    float4 terrain = ShoreData(g.xz,valid);
    float3 n = cross(ddy(g),ddx(g));
    float flatness = abs(n.y)/max(length(n),1e-6);
    float footprint = max(length(ddx(g.xz)),length(ddy(g.xz)));
    if (valid <= 0 || terrain.y > 28 || abs(terrain.x-g.y)>max(0.7,0.55/max(shore.z*1024.0,1e-6))
        || h < -0.8 || h > 1.4 || flatness < 0.72) discard;
    float weight;
    float4 local = Coastal(g.xz,weight);
    float3 sw3 = Swash(g.xz,t);
    float dist = length(g-eye.xyz);
    float3 sunI = sun_col.rgb*sun.w;
    float3 light = sunI*(0.3+0.7*saturate(sun.y))+amb.rgb*0.5;
    float reach = sw3.x;
    float under = reach-h;
    float beach = smoothstep(-12.0,-2.0,terrain.z);
    float wet = beach*(1-smoothstep(0.03,0.58,h-reach))*smoothstep(-0.8,-0.05,h)*0.26;
    wet = max(wet, local.w*weight*0.20*(1-smoothstep(0.0,0.6,h-reach)));
    float4 o = 0;
    o = Over(o,0,saturate(wet));
    // The beach film is limited to genuinely inundated cells, not all low land.
    if (under > 0.015 && h < 1.2) {
        float thick = smoothstep(0.015,0.40,under);
        o = Over(o,sss.rgb*light*0.65,0.06+0.19*thick);
        float front = (1-smoothstep(0.035,0.20,under))*smoothstep(0.015,0.05,under);
        float density = saturate((local.w*weight*0.24 + front*(0.24+0.64*sw3.z))*deep.w);
        float fm = FoamLace(g.xz,local.yz,t,footprint,density)*0.65;
        float3 foam_col = float3(0.82,0.88,0.87)*(sunI*0.04+amb.rgb*0.07);
        o = Over(o,foam_col,fm);
    }
    float keep = valid*beach*(1-smoothstep(2000.0,4500.0,dist));
    if (fogp.x > fogc.w) keep *= saturate((fogp.x-dist)/(fogp.x-fogc.w));
    // Keep premultiplied RGB and alpha consistent while fading the overlay.
    o *= keep;
    if (o.a < 1e-3) discard;
    float3 c = o.rgb / o.a;
    c = 1.0 - exp(-c * amb.w);
    SO so;
    so.c = float4(pow(c, 1.0 / 2.2), o.a);
    so.z = d;
    return so;
}
// Bounded, procedural ballistic coastal spray. Emit candidates from a world-aligned
// grid near the camera; the current solver foam and sub-grid breakers gate emission.
// No UAV, particle allocation or readback. A cosmetic pass, not a 3D fluid solver.
struct SprayVO {
    float4 p : SV_Position;
    float2 uv : TEXCOORD0;
    float opacity : TEXCOORD1;
    float seed : TEXCOORD2;
};
SprayVO vsspray(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    SprayVO o;
    o.p = float4(2,2,0,1); o.uv = 0; o.opacity = 0; o.seed = 0;
    float2 tile = floor(eye.xz/5.0) + float2(iid%64,iid/64) - 32.0;
    float seed = ShoreHash(tile+31.3);
    float2 source = (tile + float2(ShoreHash(tile+5.1),ShoreHash(tile+9.7)))*5.0;
    float valid;
    float4 ground = ShoreData(source,valid);
    if (valid <= 0 || ground.y > 120.0 || ground.x > eye.w+0.12 || wakec.w <= 0) return o;
    float weight;
    float4 flow = Coastal(source,weight);
    float depth = max(eye.w+flow.x-ground.x,0.0);
    if (depth < 0.04 || depth > 15.0) return o;
    float3 breaker = SurfProfile(source,ground,fogp.z,0)*valid;
    float strength = saturate((flow.w*weight + breaker.z*0.55)*deep.w);
    if (strength < 0.20 || seed > strength*0.85) return o;
    float age = frac(fogp.z*(0.8+0.4*seed)+ShoreHash(tile+77.0));
    float upspeed = 2.0+2.4*strength;
    float height = max(0.0,upspeed*age-4.9*age*age);
    if (height <= 0.025) return o;
    float2 wind = float2(0.8,0.6);
    float2 drift = (flow.yz*0.45 + wind*(0.4+seed))*age;
    float3 center = float3(source.x+drift.x, eye.w+flow.x+breaker.x*(0.88-0.13*weight)+height, source.y+drift.y);
    float3 view = eye.xyz-center;
    float dist = length(view);
    view /= max(dist,0.01);
    float3 right = cross(float3(0,1,0),view);
    right = dot(right,right)>1e-5 ? normalize(right) : float3(1,0,0);
    float3 up = normalize(cross(view,right));
    float2 corner = float2((vid&1)?1.0:-1.0,(vid&2)?1.0:-1.0);
    float radius = (0.16+0.44*age)*(0.7+strength);
    float3 pos = center + right*corner.x*radius + up*corner.y*radius*0.85;
    float4 clip = mul(vp,float4(pos,1));
    clip.z = clip.w-clip.z;
    o.p = clip; o.uv = corner; o.seed = seed;
    o.opacity = saturate(strength*wakec.w*0.28) * smoothstep(0.0,0.10,age)
              * (1-smoothstep(0.48,1.0,age)) * (1-smoothstep(100.0,280.0,dist));
    if (fogp.x > fogc.w) o.opacity *= saturate((fogp.x-dist)/(fogp.x-fogc.w));
    return o;
}
float4 psspray(SprayVO i) : SV_Target0 {
    float r = dot(i.uv,i.uv);
    float a = exp(-3.4*r)*(1-smoothstep(0.5,1.0,r))*i.opacity;
    a *= 0.5+0.5*ShoreNoise(i.uv*9.0+i.seed*27.0);
    if (a < 0.004) discard;
    float3 lit = float3(0.82,0.88,0.90)*(sun_col.rgb*sun.w*0.085 + amb.rgb*0.22);
    return float4(pow(saturate(1-exp(-lit*amb.w)),1.0/2.2),a);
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
#ifndef RASTER
RaytracingAccelerationStructure scene : register(t0);
#endif
Texture2D<float4> colour : register(t1);
Texture2D<float> depth : register(t2);
Texture2D<float4> info : register(t3);
ByteAddressBuffer positions : register(t4);
ByteAddressBuffer indices : register(t5);
cbuffer W : register(b0) {
    row_major float4x4 vp;
    row_major float4x4 inv_vp;
    float4 eye, grid, patch, sun, sun_col, amb, fogc, fogp, deep, sss, size;
    float4 shore, wakec, wake[48], lighting;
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
#ifdef RASTER
Texture2D<float4> history : register(t6);
Texture2D<float4> mirror : register(t7);
struct MirrorVertex {
    float4 pos : SV_Position;
    float3 world : TEXCOORD0;
    float clipHeight : SV_ClipDistance0;
};
MirrorVertex mirrorVS(uint id:SV_VertexID) {
    MirrorVertex o;
    o.world=Vertex(id);
    o.clipHeight=o.world.y-eye.w-0.03;
    float3 image=o.world;
    image.y=2*eye.w-image.y;
    o.pos=mul(vp,float4(image,1));
    return o;
}
float4 mirrorPS(MirrorVertex i) : SV_Target {
    float4 c=mul(vp,float4(i.world,1));
    float2 st=c.xy/c.w*float2(0.5,-0.5)+0.5;
    float dist=length(i.world-eye.xyz);
    float fade=1-smoothstep(1200,5000,dist);
    if(c.w>0 && all(st>0) && all(st<1)) {
        int2 q=int2(st*size.xy);
        float z=depth.Load(int3(q,0));
        if(z>0 && length(WorldAt(q+0.5,z)-i.world)<0.8+0.008*dist)
            return float4(colour.Load(int3(q,0)).rgb,fade);
    }
    // For occluded geometry use the cached radiance at the actual
    // world-space hit. No valid sample leaves the sky visible.
    int3 cell=int3(round(i.world/24))-int3(floor(eye.xyz/24))+int3(16,8,16);
    if(all(cell>=0) && all(cell<int3(32,16,32))) {
        float4 cached=history.Load(int3(cell.x+cell.y*32,cell.z,0));
        return float4(pow(max(cached.rgb,0),1/2.2),0.55*cached.a*fade);
    }
    return 0;
}
cbuffer H : register(b1) {
    row_major float4x4 lastVP;
    float4 lastEye; // w is negative after a cut or a resize
};
#define FFX_SSSR_INVERTED_DEPTH_RANGE 1
float FFX_SSSR_LoadDepth(int2 q,int mip) {
    uint w,h,levels;
    depth.GetDimensions(0,w,h,levels);
    if(mip>=levels) { q<<=(mip-int(levels)+1); mip=int(levels)-1; }
    return depth.Load(int3(clamp(q,0,max(int2(1,1),int2(w,h)>>mip)-1),mip));
}
float3 FFX_SSSR_ScreenSpaceToViewSpace(float3 p) {
    return WorldAt(p.xy*size.xy,p.z)-eye.xyz;
}
float3 WorldSample(int2 q) {
    return WorldAt(q+0.5,FFX_SSSR_LoadDepth(q,0));
}
float3 FFX_SSSR_LoadWorldSpaceNormal(int2 q) {
    float3 p=WorldSample(q);
    float3 l=p-WorldSample(q-int2(1,0)),r=WorldSample(q+int2(1,0))-p;
    float3 u=p-WorldSample(q-int2(0,1)),d=WorldSample(q+int2(0,1))-p;
    float3 n=cross(dot(l,l)<dot(r,r)?l:r,dot(u,u)<dot(d,d)?u:d);
    return dot(n,eye.xyz-p)<0 ? -n : n;
}
#include "ffx_sssr.h"
// Water already contains the dynamic sky. Filter only the signed change
// from replacing that radiance with a validated screen hit.
float4 ps(O i) : SV_Target {
    int2 px=min(int2(i.p.xy)*2,int2(size.xy)-1);
    float4 w=info.Load(int3(px,0));
    float z=depth.Load(int3(px,0));
    if(w.z<=0.002 || abs(z-w.w)>1e-7 || z<=0) return 0;
    float3 p=WorldAt(px+0.5,z);
    float dist=length(eye.xyz-p);
    if(!(dist>0 && dist<30000)) return 0;
    float3 V=(eye.xyz-p)/dist;
    float3 N=float3(w.x,sqrt(saturate(1-dot(w.xy,w.xy))),w.y);
    float2 uv=(px+0.5)*size.zw;
    float phase=max(lastEye.w,0);
    float2 xi=frac(float2(dot(px,float2(0.75487766,0.56984029)),dot(px,float2(0.367879,0.618034)))+phase*float2(0.618034,0.414214));
    float rough=lerp(0.055,0.125,saturate(length(w.xy)*2));
    float phi=6.2831853*xi.x;
    float slope=rough*rough*sqrt(xi.y/max(0.04,1-xi.y));
    float3 T=normalize(cross(N,abs(N.z)<0.95?float3(0,0,1):float3(1,0,0)));
    float3 H=normalize(N+slope*(cos(phi)*T+sin(phi)*cross(N,T)));
    float3 R=reflect(-V,H);
    R.y=abs(R.y);
    float4 C=mul(vp,float4(p,1)), D=mul(vp,float4(R,0));
    float3 ray=float3((D.xy-C.xy/C.w*D.w)*float2(0.5,-0.5),D.w-D.z-z*D.w);
    float2 mirrorUv=uv+float2(w.x,-w.y)*0.045;
    float4 fallback=mirror.Load(int3(int2(saturate(mirrorUv)*float2(767,431)),0));
    float3 delta=fallback.a*(fallback.rgb-colour.Load(int3(px,0)).rgb);
    if(lighting.w>0 && dot(ray.xy,ray.xy)>1e-10) {
        bool valid=false;
        uint budget=lighting.z>=1.5?72:lighting.z>=0.5?48:28;
        float3 hit=FFX_SSSR_HierarchicalRaymarch(float3(uv,z),normalize(ray),false,size.xy,0,0,budget,valid);
        if(valid && all(hit.xy>0) && all(hit.xy<1) && hit.z>0 && hit.z<1) {
            int2 q=int2(hit.xy*size.xy);
            float4 other=info.Load(int3(q,0));
            float hd=depth.Load(int3(q,0));
            if(hd>0 && !(other.z>0 && abs(other.w-hd)<1e-7)) {
                float confidence=FFX_SSSR_ValidateHit(hit,uv,R,size.xy,0.75+dist*0.008);
                if(confidence>0) delta=lerp(delta,colour.Load(int3(q,0)).rgb-colour.Load(int3(px,0)).rgb,confidence);
            }
        }
    }
    float4 h=mul(lastVP,float4(p,1));
    if(lastEye.w>=0 && h.w>0) {
        float2 old=h.xy/h.w*float2(0.5,-0.5)+0.5;
        if(all(old>0) && all(old<1)) {
            float4 prev=history.Load(int3(int2(old*size.xy*0.5),0));
            float expected=length(p-lastEye.xyz);
            if(prev.a>0 && abs(prev.a-expected)<0.2+0.012*expected) {
                float stability=1-saturate(length(uv-old)*12);
                delta=lerp(delta,clamp(prev.rgb,delta-0.24,delta+0.24),0.78*stability);
            }
        }
    }
    return float4(delta,dist);
}
float4 resolveWater(O i) : SV_Target {
    int2 px=int2(i.p.xy);
    float4 w=info.Load(int3(px,0));
    float z=depth.Load(int3(px,0));
    if(z<=0 || w.z<=0.002 || abs(w.w-z)>1e-7) discard;
    float dist=length(WorldAt(i.p.xy,z)-eye.xyz);
    float3 sum=0;
    float weights=0;
    int2 base=px/2;
    [unroll] for(int k=0;k<4;k++) {
        int2 off=int2(k&1,k>>1);
        int2 q=min(base+off,int2(size.xy-1)/2);
        float4 sampleValue=history.Load(int3(q,0));
        float2 b=1-abs(float2(off)-0.5*(px&1));
        float wt=b.x*b.y*saturate(1-abs(sampleValue.a-dist)/(0.35+0.025*dist));
        if(sampleValue.a>0) { sum+=wt*sampleValue.rgb; weights+=wt; }
    }
    if(weights<0.01) discard;
    return float4(saturate(colour.Load(int3(px,0)).rgb+saturate(w.z)*sum/weights),1);
}
#else
float4 ps(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    float4 w = info.Load(int3(px, 0));
    if (w.z <= 0.002) discard;
    float d = depth.Load(int3(px, 0));
    if (abs(d - w.w) > 1e-7) discard;  // drawn over since
    float3 p = WorldAt(i.p.xy, d);
    float viewDist=length(eye.xyz-p);
    float range=lighting.z>=1.5?30000.0:lighting.z>=0.5?10000.0:4000.0;
    float weight=lighting.z>=1.5?1.0:1-smoothstep(range*0.5,range,viewDist);
    if(weight<=0) discard;
    float3 V = normalize(eye.xyz - p);
    float3 N = float3(w.x, sqrt(saturate(1.0 - w.x * w.x - w.y * w.y)), w.y);
    float3 R = reflect(-V, N);
    R.y = abs(R.y);
    RayDesc r;
    r.Origin = p + float3(0, 0.2, 0);
    r.Direction = R;
    r.TMin = 0.1;
    r.TMax = range;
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
        uint3 ix = indices.Load3((q.CommittedPrimitiveIndex() + q.CommittedInstanceID()) * 12);
        float3 a = Vertex(ix.x), b = Vertex(ix.y), e = Vertex(ix.z);
        float3 n = cross(b - a, e - a);
        n = dot(n, n) > 0 ? normalize(n) : float3(0, 1, 0);
        if (dot(n, R) > 0) n = -n;
        float ndl = saturate(dot(n, sun.xyz));
        if (ndl > 0 && sun.w > 0.001 && lighting.z >= 0.5) {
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
        // The fallback hit must obey the same light budget as the water surface.
        // Divide by the original 22 calibration to preserve daytime fallback brightness.
        float3 lin = albedo * (sun_col.rgb * (sun.w/22.0) * ndl + amb.rgb * (0.7/22.0)) * 2.5;
        col = pow(1.0 - exp(-lin * amb.w), 1.0 / 2.2);
    }
    float3 base = colour.Load(int3(px, 0)).rgb;
    return float4(lerp(base, col, saturate(w.z)*weight), 1);
}
#endif
)";

struct SimConstants {
    float time, gravity, chop, foam_decay;
    float wind_x, wind_z, wind_speed, amp;
    float patch0, patch1, patch2, dt;
    float foam_bias, foam_gain, damp, history;
    float origin[2], cell, sea;
    float shift[2], first, unused;
};
static_assert(sizeof(SimConstants) == 24 * sizeof(float));

}  // namespace

bool ModernWater::Init(ID3D12Device* dev, ID3D12CommandQueue* queue, const DeviceCaps& caps, ReleaseFn release) {
    (void)caps;
    dev_ = dev;
    release_ = std::move(release);
    std::string err;
    ComPtr<ID3DBlob> init, time, ffth, fftv, assemble, flow, coast;
    init.Attach(RasterBlob(ocean_sim_csinit));
    if (init) time.Attach(RasterBlob(ocean_sim_cstime));
    if (time) ffth.Attach(RasterBlob(ocean_sim_csffth));
    if (ffth) fftv.Attach(RasterBlob(ocean_sim_csfftv));
    if (fftv) assemble.Attach(RasterBlob(ocean_sim_csassemble));
    if (assemble) flow.Attach(RasterBlob(ocean_sim_csflow));
    if (flow) coast.Attach(RasterBlob(ocean_sim_cscoast));
    if (coast) vs_.Attach(RasterBlob(ocean_draw_vs));
    if (vs_) ps_.Attach(RasterBlob(ocean_draw_ps));
    if (ps_) swash_vs_.Attach(RasterBlob(ocean_draw_vsswash));
    if (swash_vs_) swash_ps_.Attach(RasterBlob(ocean_draw_psswash));
    if (ps_ && !swash_ps_) {
        LOGE("modern water: swash shader compile failed: %s", err.c_str());
        swash_vs_.Reset();
    }
    if (!ps_) {
        LOGE("modern water: shader compile failed: %s", err.c_str());
        return false;
    }
    spray_vs_.Attach(RasterBlob(ocean_draw_vsspray));
    if (spray_vs_) spray_ps_.Attach(RasterBlob(ocean_draw_psspray));
    if (!spray_ps_) {
        LOGE("modern water: optional coastal spray shader unavailable: %s", err.c_str());
        spray_vs_.Reset();
    }
    auto serialize = [&](const D3D12_ROOT_SIGNATURE_DESC& d, ComPtr<ID3D12RootSignature>& out) {
        ComPtr<ID3DBlob> rs, rerr;
        return SUCCEEDED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rerr)) &&
               SUCCEEDED(dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(),
                                                  IID_PPV_ARGS(&out)));
    };
    // Two input fields, two outputs, FFT displacement, simulation constants and the draw wake buffer.
    {
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE wave{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 0};
        D3D12_ROOT_PARAMETER params[5] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1, &srv};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &uav};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants = {0, 0, 24};
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable = {1, &wave};
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[4].Descriptor = {1, 0};
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC d{5, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (!serialize(d, cs_root_)) return false;
        auto make = [&](ID3DBlob* b, ComPtr<ID3D12PipelineState>& out) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = cs_root_.Get();
            pd.CS = {b->GetBufferPointer(), b->GetBufferSize()};
            return SUCCEEDED(CreateComputeCached(dev_.Get(), pd, &out));
        };
        if (!make(init.Get(), cs_init_) || !make(time.Get(), cs_time_) || !make(ffth.Get(), cs_fft_h_) ||
            !make(fftv.Get(), cs_fft_v_) || !make(assemble.Get(), cs_assemble_) ||
            !make(flow.Get(), cs_flow_) || !make(coast.Get(), cs_coast_))
            return false;
    }
    // drawing: b0 (a root CBV), t0-t5, s0 linear wrap, s1 linear clamp
    {
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 0};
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
    coast_ready_ = MakeArray(coast_[0], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, kShoreN) &&
                   MakeArray(coast_[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, kShoreN);
    if (!coast_ready_) LOGR("modern water: coastal buffers unavailable, using open water and depth foam");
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
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)))) return false;
    }
    // the reflections: t0 the scene, t4 t5 its positions and indices (root views), b0, t1-t3 a table
    const bool raster = app::Get().raster_lighting;
    if (raster || caps.RayQuery()) {
        if (raster) {
            refl_vs_.Attach(RasterBlob(water_vs));
            refl_ps_.Attach(RasterBlob(water_ps));
            resolve_water_.Attach(RasterBlob(water_resolveWater));
            if (!resolve_water_ || !refl_vs_) refl_ps_.Reset();
        } else {
            refl_vs_.Attach(dxc::Compile(kReflectHlsl,"vs","vs_6_5",err));
            if (refl_vs_) refl_ps_.Attach(dxc::Compile(kReflectHlsl,"ps","ps_6_5",err));
        }
        if (!refl_ps_) LOGE("modern water: reflection shader failed: %s",err.c_str());
        D3D12_DESCRIPTOR_RANGE ranges[]={{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,1,0,0},
                                         {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,6,0,3}};
        D3D12_ROOT_PARAMETER params[6] = {};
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
        if (raster) params[1].ShaderVisibility=params[2].ShaderVisibility=params[3].ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
        params[4].DescriptorTable = {raster?2u:1u,ranges};
        params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[5].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[5].Constants={1,0,20};
        params[5].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC d{raster?6u:5u,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (refl_ps_ && !serialize(d, refl_root_)) refl_root_.Reset();
        refl_timer_.Init(dev_.Get(), queue);
    }
    LOGR("modern water: ready (JONSWAP FFT, %u cascades of %u^2), %s reflections %s", kCascades, kN, raster ? "screen-space" : "ray traced",
         refl_root_ ? "available" : "unavailable");
    return true;
}

bool ModernWater::MakeArray(Tex& t, DXGI_FORMAT fmt, uint32_t layers, uint32_t n) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = Array(fmt, n, layers);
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

void ModernWater::Simulate(ID3D12GraphicsCommandList* cl, const Views& views, uint32_t& slot, double seconds, float level) {
    const app::Settings& set = app::Get();
    SimConstants c{};
    const bool reset = last_seconds_ < 0 || seconds < last_seconds_ || seconds - last_seconds_ > 1.0;
    float dt = reset ? 0.0f : float(std::clamp(seconds - last_seconds_, 0.0, 0.1));
    if (reset) { coast_valid_ = false; last_coast_seconds_ = -1; }
    const float wanted_wind = wind_ > 0 ? wind_ : float(set.water_wind);
    const uint32_t ocean_hz=effects_budget::Rate(set.ocean_hz,false), coast_hz=effects_budget::Rate(set.coast_hz,true);
    const bool fft_due = reset || !sim_frame_ || !ocean_hz ||
        seconds - last_seconds_ + 1e-6 >= 1.0 / ocean_hz || spectrum_wind_ != wanted_wind || spectrum_dir_ != spectrum_dir_want_ ||
        sim_chop_ != set.water_choppiness || sim_foam_ != set.water_foam;
    const bool coast_due = !coast_valid_ || !coast_hz || last_coast_seconds_ < 0 ||
        seconds - last_coast_seconds_ + 1e-6 >= 1.0 / coast_hz ||
        shore_x0_ != coast_x_ || shore_z0_ != coast_z_ || shore_cell_ != coast_cell_ || std::abs(level-coast_level_) >= 0.05f;
    c.time = float(std::fmod(seconds, 3600.0));
    c.gravity = 9.81f;
    c.chop = float(set.water_choppiness) / 100.0f;
    c.foam_decay = 0.34f;
    c.wind_speed = wind_ > 0 ? wind_ : float(set.water_wind);
    // the waves made along the level's wind; the foam carried by the moment's
    const bool respectrum = !made_spectrum_ || spectrum_wind_ != c.wind_speed || spectrum_dir_ != spectrum_dir_want_;
    c.wind_x = respectrum ? std::cos(spectrum_dir_want_) : wind_dir_[0];
    c.wind_z = respectrum ? std::sin(spectrum_dir_want_) : wind_dir_[1];
    c.amp = 0.0076f;  // dimensionless JONSWAP energy scale
    c.patch0 = kPatch[0];
    c.patch1 = kPatch[1];
    c.patch2 = kPatch[2];
    c.dt = dt;
    c.foam_bias = 0.35f + 0.5f * float(set.water_foam) / 100.0f;
    c.foam_gain = 4.0f;
    c.damp = 0.05f;
    c.first = sim_frame_ == 0 || reset ? 1.0f : 0.0f;
    c.origin[0] = shore_x0_;
    c.origin[1] = shore_z0_;
    c.cell = shore_cell_;
    c.sea = level;
    c.history = coast_valid_ && coast_cell_ == shore_cell_ && std::abs(level-coast_level_) < 0.05f ? 1.0f : 0.0f;
    c.shift[0] = std::round((shore_x0_ - coast_x_) / shore_cell_);
    c.shift[1] = std::round((shore_z0_ - coast_z_) / shore_cell_);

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
    cl->SetComputeRoot32BitConstants(2, 24, &c, 0);
    cl->SetComputeRootConstantBufferView(4, cb_drawn_);
    const uint32_t g8 = kN / 8;
    uint32_t cur = sim_frame_ ? (sim_frame_ - 1) & 1 : 0;
    if (fft_due) {
    if (respectrum) {
        dispatch(cs_init_.Get(), nullptr, 1, f32, nullptr, 1, f32, &h0_, kCascades, f32, nullptr, 1, f32, g8, g8,
                 kCascades);
        made_spectrum_ = true;
        spectrum_wind_ = c.wind_speed;
        spectrum_dir_ = spectrum_dir_want_;
    } else {
        slot += 4;
    }
    dispatch(cs_time_.Get(), &h0_, kCascades, f32, nullptr, 1, f32, &spec_[0], kCascades * 2, f32, nullptr, 1, f32,
             g8, g8, kCascades);
    dispatch(cs_fft_h_.Get(), &spec_[0], kCascades * 2, f32, nullptr, 1, f32, &spec_[1], kCascades * 2, f32, nullptr,
             1, f32, kN, 1, kCascades * 2);
    dispatch(cs_fft_v_.Get(), &spec_[1], kCascades * 2, f32, nullptr, 1, f32, &spec_[0], kCascades * 2, f32, nullptr,
             1, f32, kN, 1, kCascades * 2);
    cur = sim_frame_ & 1;
    uint32_t prev = cur ^ 1;
    dispatch(cs_assemble_.Get(), &spec_[0], kCascades * 2, f32, sim_frame_ ? &disp_[prev] : nullptr, kCascades, f16, &disp_[cur], kCascades,
             f16, &deriv_, kCascades, f16, g8, g8, kCascades);
    ++sim_frame_;
    last_seconds_ = seconds;
    sim_chop_ = set.water_choppiness;
    sim_foam_ = set.water_foam;
    }
    if (!set.coastal_simulation) { coast_valid_ = false; last_coast_seconds_ = -1; }
    if (set.coastal_simulation && shore_have_ && coast_ready_ && coast_due) {
        dt = last_coast_seconds_ < 0 ? 0.0f : float(std::clamp(seconds - last_coast_seconds_, 0.0, 0.1));
        last_coast_seconds_ = seconds;
        To(cl, disp_[cur], read);
        srv(slot, &disp_[cur], kCascades, f16);
        cl->SetComputeRootDescriptorTable(3, gpu(slot));
        ++slot;
        // At 3 m per cell, h <= 15 m and |u| <= 5 m/s, a 50 ms step keeps the
        // two-dimensional Courant number below one. Limit catch-up after a hitch.
        const unsigned steps = dt > 0.05f ? 2 : 1;
        c.dt = dt / float(steps);
        for (unsigned i = 0; i < steps; ++i) {
            cl->SetComputeRoot32BitConstants(2, 24, &c, 0);
            dispatch(cs_flow_.Get(), &shore_, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, c.history ? &coast_[0] : nullptr, 1,
                     f16, &coast_[1], 1, f16, nullptr, 1, f16, kShoreN / 8, kShoreN / 8, 1);
            dispatch(cs_coast_.Get(), &shore_, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, &coast_[1], 1, f16, &coast_[0], 1,
                     f16, nullptr, 1, f16, kShoreN / 8, kShoreN / 8, 1);
            c.shift[0] = c.shift[1] = 0;
            c.history = 1;
        }
        if (!coast_valid_) LOGR("modern water: GPU shallow water and foam advection active, %ux%u", kShoreN, kShoreN);
        coast_valid_ = true;
        coast_x_ = shore_x0_;
        coast_z_ = shore_z0_;
        coast_cell_ = shore_cell_;
        coast_level_ = level;
        const auto both = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        To(cl, coast_[0], both);
        To(cl, shore_, both);
    }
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

ID3D12PipelineState* ModernWater::ReflectPipeline(DXGI_FORMAT fmt, bool resolve) {
    auto& pso = refl_psos_[uint32_t(fmt) | (resolve ? 65536u : 0u)];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = refl_root_.Get();
    d.VS = {refl_vs_->GetBufferPointer(), refl_vs_->GetBufferSize()};
    auto* ps=resolve?resolve_water_.Get():refl_ps_.Get();
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED |
                                                         D3D12_COLOR_WRITE_ENABLE_GREEN |
                                                         D3D12_COLOR_WRITE_ENABLE_BLUE;
    if (resolve_water_ && !resolve) d.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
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

bool ModernWater::InitMirror() {
    if (mirror_pipeline_) return true;
    mirror_.res.Reset();
    mirror_heap_.Reset();
    mirror_depth_.Reset();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width=768; d.Height=432; d.DepthOrArraySize=d.MipLevels=d.SampleDesc.Count=1;
    d.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    d.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    mirror_.state=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (FAILED(dev_->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,mirror_.state,nullptr,IID_PPV_ARGS(&mirror_.res)))) return false;
    auto handle=rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr+=SIZE_T(3)*dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    dev_->CreateRenderTargetView(mirror_.res.Get(),nullptr,handle);
    d.Format=DXGI_FORMAT_D32_FLOAT;
    d.Flags=D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clear{};
    clear.Format=d.Format;
    clear.DepthStencil.Depth=1;
    if (FAILED(dev_->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_DEPTH_WRITE,&clear,IID_PPV_ARGS(&mirror_depth_)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_DSV,1};
    if (FAILED(dev_->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&mirror_heap_)))) return false;
    dev_->CreateDepthStencilView(mirror_depth_.Get(),nullptr,mirror_heap_->GetCPUDescriptorHandleForHeapStart());
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature=refl_root_.Get();
    p.VS={water_mirrorVS,sizeof(water_mirrorVS)};
    p.PS={water_mirrorPS,sizeof(water_mirrorPS)};
    p.SampleMask=UINT_MAX;
    p.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    p.RasterizerState.DepthClipEnable=TRUE;
    p.DepthStencilState.DepthEnable=TRUE;
    p.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;
    p.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_LESS_EQUAL;
    p.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    p.NumRenderTargets=1;
    p.RTVFormats[0]=DXGI_FORMAT_R8G8B8A8_UNORM;
    p.DSVFormat=DXGI_FORMAT_D32_FLOAT;
    p.SampleDesc.Count=1;
    return SUCCEEDED(CreatePipelineCached(dev_.Get(),p,&mirror_pipeline_));
}

void ModernWater::Reflect(ID3D12GraphicsCommandList* cl, uint32_t frame, const Views& views,
                          D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt, ID3D12Resource* depth, uint32_t w,
                          uint32_t h, D3D12_GPU_VIRTUAL_ADDRESS tlas, D3D12_GPU_VIRTUAL_ADDRESS positions,
                          D3D12_GPU_VIRTUAL_ADDRESS indices, UINT mirrorCount, ID3D12Resource* probes) {
    if (!Reflects() || drawn_frame_ != frame || !have_colour_copy_ || !info_.res || !depth) return;
    D3D12_RESOURCE_DESC id = info_.res->GetDesc();
    if (id.Width != w || id.Height != h) return;
    constexpr auto historyFmt=DXGI_FORMAT_R16G16B16A16_FLOAT;
    const bool raster=resolve_water_!=nullptr;
    auto* pso=ReflectPipeline(raster?historyFmt:fmt);
    auto* finalPass=raster?ReflectPipeline(fmt,true):nullptr;
    if (!pso || (raster && !finalPass)) return;
    const UINT hw=(w+1)/2,hh=(h+1)/2;
    const UINT next=reflection_index_^1;
    auto historyRtv=[&](UINT k) {
        auto handle=rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr+=SIZE_T(1+k)*dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return handle;
    };
    if (raster) for (UINT k=0;k<2;k++) {
        auto& t=reflection_history_[k];
        if (t.res && t.res->GetDesc().Width==hw && t.res->GetDesc().Height==hh) continue;
        reflection_frame_=~0u;
        if (t.res && release_) release_(std::move(t.res));
        t.res.Reset();
        D3D12_RESOURCE_DESC d{};
        d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width=hw; d.Height=hh; d.Format=historyFmt;
        d.DepthOrArraySize=d.MipLevels=d.SampleDesc.Count=1;
        d.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        t.state=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (FAILED(dev_->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,t.state,nullptr,IID_PPV_ARGS(&t.res)))) return;
        dev_->CreateRenderTargetView(t.res.Get(),nullptr,historyRtv(k));
    }
    To(cl, info_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    auto cpu = [&](uint32_t k) { return D3D12_CPU_DESCRIPTOR_HANDLE{views.cpu.ptr + SIZE_T(k) * views.inc}; };
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    const bool planar=raster && mirrorCount && positions && indices && InitMirror();
    for (UINT k=0;k<(raster?15u:3u);k+=5) {
        v.Texture2D.MipLevels=1;
        v.Format=colour_copy_.res->GetDesc().Format;
        dev_->CreateShaderResourceView(colour_copy_.res.Get(),&v,cpu(k));
        v.Format=depth->GetDesc().Format==DXGI_FORMAT_R32_FLOAT?DXGI_FORMAT_R32_FLOAT:DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        v.Texture2D.MipLevels=depth->GetDesc().MipLevels;
        dev_->CreateShaderResourceView(depth,&v,cpu(k+1));
        v.Texture2D.MipLevels=1;
        v.Format=kInfoFormat;
        dev_->CreateShaderResourceView(info_.res.Get(),&v,cpu(k+2));
        if (!raster) break;
        v.Format=historyFmt;
        dev_->CreateShaderResourceView(k==10 ? probes : reflection_history_[k==0?reflection_index_:next].res.Get(),&v,cpu(k+3));
        v.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        dev_->CreateShaderResourceView(planar && k==0 ? mirror_.res.Get() : nullptr,&v,cpu(k+4));
    }
    refl_timer_.Begin(cl, frame);
    cl->SetGraphicsRootSignature(refl_root_.Get());
    if (planar) {
        To(cl,mirror_,D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto target=historyRtv(2);
        auto dsv=mirror_heap_->GetCPUDescriptorHandleForHeapStart();
        const float clear[4]={};
        cl->ClearRenderTargetView(target,clear,0,nullptr);
        cl->ClearDepthStencilView(dsv,D3D12_CLEAR_FLAG_DEPTH,1,0,0,nullptr);
        cl->OMSetRenderTargets(1,&target,FALSE,&dsv);
        D3D12_VIEWPORT viewport{0,0,768,432,0,1};
        D3D12_RECT rect{0,0,768,432};
        cl->RSSetViewports(1,&viewport);
        cl->RSSetScissorRects(1,&rect);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->SetPipelineState(mirror_pipeline_.Get());
        cl->SetGraphicsRootShaderResourceView(1,positions);
        cl->SetGraphicsRootShaderResourceView(2,indices);
        cl->SetGraphicsRootConstantBufferView(3,cb_drawn_);
        cl->SetGraphicsRootDescriptorTable(4,{views.gpu.ptr+UINT64(10)*views.inc});
        const D3D12_INDEX_BUFFER_VIEW ib{indices, mirrorCount * 4u, DXGI_FORMAT_R32_UINT};
        cl->IASetIndexBuffer(&ib);
        cl->DrawIndexedInstanced(mirrorCount,1,0,0,0);
        To(cl,mirror_,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    cl->SetPipelineState(pso);
    if (tlas) {
        cl->SetGraphicsRootShaderResourceView(0, tlas);
    cl->SetGraphicsRootShaderResourceView(1, positions);
    cl->SetGraphicsRootShaderResourceView(2, indices);
    }
    cl->SetGraphicsRootConstantBufferView(3, cb_drawn_);
    cl->SetGraphicsRootDescriptorTable(4, views.gpu);
    if (raster) {
        auto& t=reflection_history_[next];
        To(cl,t,D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto dst=historyRtv(next);
        cl->OMSetRenderTargets(1,&dst,FALSE,nullptr);
        D3D12_VIEWPORT viewport{0,0,float(hw),float(hh),0,1};
        D3D12_RECT rect{0,0,LONG(hw),LONG(hh)};
        cl->RSSetViewports(1,&viewport);
        cl->RSSetScissorRects(1,&rect);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const auto& cfg=app::Get();
        const UINT options=cfg.raster_sssr | (planar<<1) | (cfg.raster_hiz<<2) | (cfg.raster_temporal<<3);
        const bool changed=options!=reflection_options_;
        if (changed) reflection_frame_=~0u;
        reflection_options_=options;
        previous_water_.eye[3]=cfg.raster_temporal && reflection_frame_!=~0u && reflection_frame_+1==frame ? float(frame%256) : -1.0f;
        cl->SetGraphicsRoot32BitConstants(5,20,&previous_water_,0);
        cl->DrawInstanced(3,1,0,0);
        To(cl,t,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (changed || frame%600==0)
            LOGR("raster reflections submitted: %ux%u, depth levels %u, FidelityFX SSSR %d, planar triangles %u, temporal history %d",
                 hw,hh,unsigned(depth->GetDesc().MipLevels),cfg.raster_sssr,planar ? mirrorCount/3 : 0,previous_water_.eye[3]>=0);
        reflection_frame_=frame;
        reflection_index_=next;
        std::memcpy(previous_water_.vp,water_vp_,sizeof(water_vp_));
        std::memcpy(previous_water_.eye,water_eye_,sizeof(water_eye_));
        cl->SetPipelineState(finalPass);
        cl->SetGraphicsRootDescriptorTable(4,{views.gpu.ptr+UINT64(5)*views.inc});
    }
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

ID3D12PipelineState* ModernWater::Pipeline(DXGI_FORMAT fmt, bool swash, bool spray) {
    if ((swash && !swash_ps_) || (spray && !spray_ps_)) return nullptr;
    auto& pso = (spray ? spray_psos_ : swash ? swash_psos_ : psos_)[uint32_t(fmt)];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    ID3DBlob* vertex = spray ? spray_vs_.Get() : swash ? swash_vs_.Get() : vs_.Get();
    ID3DBlob* pixel = spray ? spray_ps_.Get() : swash ? swash_ps_.Get() : ps_.Get();
    d.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
    d.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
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
    if (swash || spray) {  // overlay effects must not write depth
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    }
    d.DSVFormat = kDepthFormat;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.BlendState.IndependentBlendEnable = TRUE;
    auto& aux = d.BlendState.RenderTarget[1];
    aux.SrcBlend = aux.SrcBlendAlpha = D3D12_BLEND_ONE;
    aux.DestBlend = aux.DestBlendAlpha = D3D12_BLEND_ZERO;
    aux.BlendOp = aux.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    aux.LogicOp = D3D12_LOGIC_OP_NOOP;
    d.BlendState.RenderTarget[1].RenderTargetWriteMask = (swash || spray) ? 0 : D3D12_COLOR_WRITE_ENABLE_ALL;  // the info, unblended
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
    if (rg.size() != size_t(kShoreN) * kShoreN * 4) return;
    shore_new_ = std::move(rg);
    shore_next_[0] = x0;
    shore_next_[1] = z0;
    shore_next_[2] = cell;
    shore_dirty_ = true;
}

void ModernWater::UploadShore(ID3D12GraphicsCommandList* cl, uint32_t frame) {
    if (!shore_dirty_) return;
    if (!shore_.res) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = d.Height = kShoreN;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1;
        shore_.state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, shore_.state, nullptr,
                                                 IID_PPV_ARGS(&shore_.res)))) {
            shore_.res.Reset();
            return;
        }
    }
    const UINT pitch = kShoreN * 16;  // a multiple of 256, as a copy's rows must be
    D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = UINT64(pitch) * kShoreN;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    // a buffer no frame in flight still reads (3 in flight; rebuilds come seconds apart, so one is nearly always free)
    ShoreUpload* u = nullptr;
    for (auto& c : shore_up_)
        if (!c.used || uint32_t(frame - c.frame) > 4) { u = &c; break; }
    if (!u) return;  // both busy: upload on a later frame
    if (!u->buf) {
        u->map = nullptr;
        if (FAILED(dev_->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                 nullptr, IID_PPV_ARGS(&u->buf))))
            return;
        D3D12_RANGE none{0, 0};
        if (FAILED(u->buf->Map(0, &none, &u->map))) {
            u->buf.Reset();
            u->map = nullptr;
            return;
        }
    }
    ID3D12Resource* buf = u->buf.Get();
    std::memcpy(u->map, shore_new_.data(), size_t(pitch) * kShoreN);
    u->frame = frame;
    u->used = true;
    To(cl, shore_, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{shore_.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src{buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, kShoreN, kShoreN, 1, pitch};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    To(cl, shore_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    shore_x0_ = shore_next_[0];
    shore_z0_ = shore_next_[1];
    shore_cell_ = shore_next_[2];
    shore_have_ = true;
    shore_dirty_ = false;
    std::vector<float>().swap(shore_new_);
}

bool ModernWater::Draw(ID3D12GraphicsCommandList* cl, uint32_t frame, const Views& views,
                       D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dsv, uint32_t w,
                       uint32_t h, ID3D12Resource* env, const Params& p) {
    if (!w || !h) return false;
    ID3D12PipelineState* pso = Pipeline(fmt);
    if (!pso) return false;
    if (!EnsureInfo(w, h)) {
        LOGE("modern water: reflection info target allocation failed");
        return false;
    }
    timer_.Begin(cl, frame);
    UploadShore(cl, frame);
    uint32_t slot = 0;

    // constants
    struct {
        float vp[16], inv_vp[16], eye[4], grid[4], patch[4], sun[4], sun_col[4], amb[4], fogc[4], fogp[4], deep[4],
            sss[4], size[4], shore[4], wakec[4], wake[kWakes * 8], lighting[4], fly_bounds[4], boat_bounds[4], plants[4];
    } c{};
    static_assert(sizeof(c) <= kCbSize);
    static_assert(offsetof(decltype(c), wakec) == 20 * 16);
    static_assert(offsetof(decltype(c), wake) == 21 * 16);
    static_assert(offsetof(decltype(c), lighting) == 69 * 16);
    std::memcpy(water_vp_,p.vp,sizeof(water_vp_));
    std::memcpy(water_eye_,p.eye,sizeof(water_eye_));
    std::memcpy(c.vp, p.vp, sizeof(c.vp));
    std::memcpy(c.inv_vp, p.inv_vp, sizeof(c.inv_vp));
    for (int k = 0; k < 3; k++) c.eye[k] = p.eye[k];
    c.eye[3] = p.sea_level;
    // the grid follows the camera, out to past the fog
    // Keep the legacy path unchanged. With modern fog, the overlay owns the distance
    // attenuation, but the sea mesh must extend beyond its fully fogged region.
    float extent = p.fog_end > p.fog_start ? p.fog_end * 1.3f : 30000.0f;
    if (p.horizon_fog_distance > 0) extent = std::max(30000.0f, p.horizon_fog_distance * 1.3f);
    float radius = std::clamp(extent, 8000.0f, 120000.0f);
    // centred on the camera without steps: a step would move the far, coarse vertices across the waves at once, which
    // shows as the sea jumping a dozen times a second at flying speed
    c.grid[0] = p.eye[0];
    c.grid[1] = p.eye[2];
    c.grid[2] = radius;
    c.grid[3] = 7.4f;  // growth: cells about 0.7 units across at the centre for 30000
    for (int k = 0; k < 3; k++) c.patch[k] = 1.0f / kPatch[k];
    static const int debug_view = [] { const char* v = std::getenv("XBE_WATER_DEBUG");
        return v ? std::clamp(std::atoi(v),0,5) : 0; }();
    c.patch[3] = float(debug_view);
    const float len = std::sqrt(p.sun[0] * p.sun[0] + p.sun[1] * p.sun[1] + p.sun[2] * p.sun[2]);
    const bool validSun = std::isfinite(len) && len > 1e-6f;
    float lin[3], top = 1e-3f, guestSun = 0, guestAmbient = 0;
    for (int k = 0; k < 3; k++) {
        const float sc = std::isfinite(p.sun_col[k]) ? std::clamp(p.sun_col[k],0.0f,1.0f) : 0.0f;
        const float ac = std::isfinite(p.ambient[k]) ? std::clamp(p.ambient[k],0.0f,1.0f) : 0.0f;
        top = std::max(top, lin[k] = Linear(sc));
        guestSun = std::max(guestSun, sc);
        guestAmbient = std::max(guestAmbient, ac);
        c.sun[k] = validSun ? p.sun[k] / len : (k == 1 ? 1.0f : 0.0f);
    }
    static const float forceNight = [] {
        const char* v = std::getenv("XBE_WATER_NIGHT");
        if (!v || !*v) return -1.0f;
        char* end = nullptr;
        float x = std::strtof(v, &end);
        return end != v && *end == '\0' && std::isfinite(x) && x >= 0 && x <= 1 ? x : -1.0f;
    }();
    const WaterLighting light = EvaluateWaterLighting(c.sun[1], validSun ? guestSun : 0.0f, guestAmbient,
                                                        p.sky_night, p.overcast, p.cloud_coverage, forceNight);
    const float exposure = ModernSky::kExposure;
    for (int k = 0; k < 3; k++) {
        c.sun_col[k] = 0.65f + 0.35f * lin[k] / top;
        const float ac = std::isfinite(p.ambient[k]) ? p.ambient[k] : 0.0f;
        c.amb[k] = Linear(ac) * light.ambientScale;
        // Fog is the game's own color; don't arbitrarily darken the horizon relative to the sky.
        c.fogc[k] = -std::log(1.0f - std::min(Linear(p.fog[k]), 0.995f)) / exposure;
    }
    c.sun[3] = light.direct;
    c.lighting[0] = light.night;
    c.lighting[3] = app::Get().raster_sssr ? 1.0f : 0.0f;
    c.lighting[2] = float(effects_budget::Reflections(app::Get().reflection_quality));
    // Log changes, not every draw. Useful if a painted night map is misclassified by weather auto.
    static float loggedNight = -2.0f, loggedDirect = -2.0f;
    if (std::abs(light.night-loggedNight) > 0.08f || std::abs(light.direct-loggedDirect) > 2.0f) {
        LOGR("modern water lighting: night %.2f (sky %.2f, override %.2f), sunY %.2f, guest sun %.2f, guest ambient %.2f, direct %.2f, ambient scale %.2f, overcast %.2f",
             light.night,p.sky_night,forceNight,c.sun[1],guestSun,guestAmbient,light.direct,light.ambientScale,p.overcast);
        loggedNight = light.night; loggedDirect = light.direct;
    }
    c.sun_col[3] = 0.035f;  // a large sun for a broad, low highlight (Rare: "a large low sun reflection")
    c.amb[3] = exposure;
    c.fogc[3] = p.fog_start;
    c.fogp[0] = p.fog_end;
    c.fogp[1] = env ? 1.0f : 0.0f;
    c.fogp[2] = float(std::fmod(p.seconds, 3600.0));
    c.fogp[3] = 5.0f;  // how deep the surf and the shallows reach (units of water over the ground)
    // the scattering a little less green and bright: the sea had looked painted turquoise
    const float deep[3] = {0.0020f, 0.0068f, 0.0125f}, sss[3] = {0.010f, 0.034f, 0.039f};
    for (int k = 0; k < 3; k++) {
        c.deep[k] = deep[k];
        c.sss[k] = sss[k];
    }
    c.deep[3] = float(app::Get().water_foam) / 70.0f;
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
    c.wakec[2] = shore_have_ && coast_ready_ && app::Get().coastal_simulation ? shore_cell_ : 0;
    c.wakec[0] = float(wn);
    c.wakec[1] = app::Get().water_caustics ? 1.0f : 0.0f;
    c.plants[0] = app::Get().ground_cover && app::Get().vegetation_flowers != "off" ? 1.0f : 0.0f;  // algae afloat
    c.wakec[3] = app::Get().water_spray ? std::min(2.0f, float(app::Get().spray_strength) / 125.0f) : 0.0f;
    if (wn) std::memcpy(c.wake, p.wakes, wn * 8 * sizeof(float));
    for (uint32_t j=0; j<wn && c.wake[j*8+7]<0; ++j) c.lighting[1] += 1.0f;
    for (float* bounds : {c.fly_bounds,c.boat_bounds}) {
        bounds[0]=bounds[1]=1e30f; bounds[2]=bounds[3]=-1e30f;
    }
    for(uint32_t j=0;j<wn;++j) {
        const float* f=c.wake+j*8;
        const bool fly=j<uint32_t(c.lighting[1]);
        float* b=fly?c.fly_bounds:c.boat_bounds;
        const float reach=fly?-f[7]*1.85f+6.0f:f[7]*2.5f*(0.6f+0.9f*std::max(f[4],f[5]));
        for(int k=0;k<2;++k) {
            b[k]=std::min(b[k],std::min(f[k],f[k+2])-reach);
            b[k+2]=std::max(b[k+2],std::max(f[k],f[k+2])+reach);
        }
    }
    uint32_t cs = frame % kCbSlots;
    std::memcpy(cb_map_ + cs * kCbSize, &c, sizeof(c));
    cb_drawn_ = cb_->GetGPUVirtualAddress() + cs * kCbSize;
    drawn_frame_ = frame;
    Simulate(cl, views, slot, p.seconds, p.sea_level);
    uint32_t cur = (sim_frame_ - 1) & 1;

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
    sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(shore_have_ ? shore_.res.Get() : nullptr, &sv, cpu(slot + 4));
    sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    dev_->CreateShaderResourceView(coast_valid_ ? coast_[0].res.Get() : nullptr, &sv, cpu(slot + 5));

    cl->SetGraphicsRootSignature(root_.Get());
    cl->SetPipelineState(pso);
    cl->SetGraphicsRootConstantBufferView(0, cb_->GetGPUVirtualAddress() + cs * kCbSize);
    cl->SetGraphicsRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{views.gpu.ptr + UINT64(slot) * views.inc});
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {rtv, {}};
    To(cl, info_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    rtvs[1] = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    const float zero[4] = {};
    cl->ClearRenderTargetView(rtvs[1], zero, 0, nullptr);
    cl->OMSetRenderTargets(2, rtvs, FALSE, &dsv);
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
    // Optional bounded spray: 4096 candidates, 4 vertices each, only low over the coast.
    if (app::Get().coastal_spray && c.patch[3] == 0 && coast_valid_ && c.wakec[3] > 0 && p.eye[1]-p.sea_level < 220.0f) {
        if (ID3D12PipelineState* sp = Pipeline(fmt, false, true)) {
            cl->SetPipelineState(sp);
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            cl->DrawInstanced(4, 64*64, 0, 0);
        }
    }
    timer_.End(cl);
    return true;
}

}  // namespace gpu
