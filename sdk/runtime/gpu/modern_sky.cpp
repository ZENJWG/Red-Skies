#include "gpu/effects_budget.h"
#include "gpu/modern_sky.h"
#include "gpu/pso_cache.h"
#include "gpu/sky_lighting.h"

#include <wincodec.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <cstring>
#include <cstdlib>
#include <string>

#include "app/app.h"
#include "core/log.h"
#include "gpu/raster/embedded.h"
#include "gpu/raster/sky_noise.inc"
#include "gpu/raster/sky_draw.inc"
#include "gpu/ext.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace gpu {

namespace {

// tiling noise for the clouds: docs/NUBIS_CLOUDS.md, section 1
const char* kNoiseHlsl = R"(
RWTexture3D<unorm float4> outp : register(u0);
cbuffer G : register(b0) { uint size; uint kind; };

uint Hash(uint3 p) {
    uint h = p.x * 73856093u ^ p.y * 19349663u ^ p.z * 83492791u;
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    return h;
}
float3 Hash3(uint3 p) {
    uint h = Hash(p);
    return float3(h & 1023u, (h >> 10) & 1023u, (h >> 20) & 1023u) / 1023.0;
}
// 1 at the feature points, falling to 0 a cell away; period cells across the volume
float Worley(float3 uvw, uint period) {
    float3 p = uvw * period;
    int3 c = int3(floor(p));
    float3 f = p - c;
    float d = 1e9;
    [unroll] for (int z = -1; z <= 1; z++)
    [unroll] for (int y = -1; y <= 1; y++)
    [unroll] for (int x = -1; x <= 1; x++) {
        int3 o = int3(x, y, z);
        uint3 cell = uint3((c + o + int(period)) % int(period));
        float3 v = o + Hash3(cell) - f;
        d = min(d, dot(v, v));
    }
    return 1.0 - saturate(sqrt(d));
}
float WorleyFbm(float3 uvw, uint period) {
    return Worley(uvw, period) * 0.625 + Worley(uvw, period * 2) * 0.25 + Worley(uvw, period * 4) * 0.125;
}
float3 Grad(uint3 cell) { return normalize(Hash3(cell) * 2 - 1 + 1e-4); }
float Perlin(float3 uvw, uint period) {
    float3 p = uvw * period;
    int3 c = int3(floor(p));
    float3 f = p - c;
    float3 u = f * f * f * (f * (f * 6 - 15) + 10);
    float r[8];
    [unroll] for (int k = 0; k < 8; k++) {
        int3 o = int3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
        uint3 cell = uint3((c + o) % int(period));
        r[k] = dot(Grad(cell), f - o);
    }
    float x0 = lerp(lerp(r[0], r[1], u.x), lerp(r[2], r[3], u.x), u.y);
    float x1 = lerp(lerp(r[4], r[5], u.x), lerp(r[6], r[7], u.x), u.y);
    return lerp(x0, x1, u.z);
}
float PerlinFbm(float3 uvw, uint period) {
    float s = 0, a = 1, n = 0;
    [unroll] for (int o = 0; o < 4; o++) {
        s += Perlin(uvw, period << o) * a;
        n += a;
        a *= 0.5;
    }
    return saturate(s / n * 1.4 + 0.5);
}
float Remap(float v, float lo, float hi, float nlo, float nhi) { return nlo + (v - lo) / (hi - lo) * (nhi - nlo); }

[numthreads(4, 4, 4)]
void main(uint3 id : SV_DispatchThreadID) {
    if (any(id >= size)) return;
    float3 uvw = (id + 0.5) / size;
    float4 o;
    if (kind == 0) {
        // base shape, 128^3: R Perlin-Worley, G B A Worley fBm at rising frequencies
        float w = WorleyFbm(uvw, 4);
        float perlin = PerlinFbm(uvw, 4);
        o.r = saturate(Remap(perlin, 1.0 - w, 1.0, 0.0, 1.0));
        o.g = w;
        o.b = WorleyFbm(uvw, 8);
        o.a = WorleyFbm(uvw, 16);
    } else {
        // detail, 32^3: R G B Worley fBm at rising frequencies
        o = float4(WorleyFbm(uvw, 2), WorleyFbm(uvw, 4), WorleyFbm(uvw, 8), 1);
    }
    outp[id] = o;
}
)";

const char* kCloudHlsl = R"(
Texture3D<float4> base_noise : register(t2);
Texture3D<float4> detail_noise : register(t3);
SamplerState wrap : register(s0);
cbuffer Cloud : register(b1) {
    float4 cloud0;  // bottom, top, coverage, extinction a unit
    float4 cloud1;  // wind offset x z, 1 / weather tile, 1 / detail tile
    float4 cloud2;  // planet radius, 1 / base tile, shadows on, clouds on
    float4 cloud3;  // wind direction x z, cirrus coverage, cirrus altitude
#ifdef CLOUD_LEVEL
    float4 cloud4;  // the level's sky overhead (display rgb), how much of the sky's colour is the level's
    float4 cloud5;  // the level's sky at the horizon (display rgb), how dark the level's sky is
    float4 cloud6;  // the sky dome: its strength, 0, 1 with a texture; the stars' brightness
    float4 cloud7;  // the terrain mist: its field's corner x z, 1 / its span, the mist on high ground
    float4 cloud8;  // the highest ground, the mist's thickness above the ground, 0, the mist lying in valleys
    float4 cloud9;  // the level's painted clouds: display RGB and palette validity
    // the frame's light, the same for every pixel, worked out once on the CPU (ModernSky::SkyLight): the sky's
    // ambient (SkyAmbient) at the cloud layer's middle, the cirrus, the altocumulus and the ground, and the sunlight
    // through the air (SunTransmittance) at the layer's base and top, the cirrus, the altocumulus, the ground, the eye
    float4 amb_mid, amb_cirrus, amb_alto, amb_low;
    float4 str_bot, str_top, str_cirrus, str_alto, str_low, str_eye;
    float4 air_lo, air_hi;
    float4 air_rows[36];
    // the shared air (air_field.h): its grid's near corner (w a cell's size, 0 none), far corner
    float4 air_flo, air_fhi;
#endif
};
float Remap(float v, float lo, float hi, float nlo, float nhi) { return nlo + (v - lo) / (hi - lo) * (nhi - nlo); }
float3 PlanetCentre() { return float3(0, -cloud2.x, 0); }
float Altitude(float3 p) { return length(p - PlanetCentre()) - cloud2.x; }
// where a ray meets a sphere of radius r about the planet's centre: near, far; far < near when it misses.
// c as (L - r)(L + r) keeps float precision at a planet's size
float2 RaySphere(float3 ro, float3 rd, float r) {
    float3 oc = ro - PlanetCentre();
    float L = length(oc);
    float b = dot(oc, rd);
    float c = (L - r) * (L + r);
    float h = b * b - c;
    if (h < 0) return float2(1, -1);
    h = sqrt(h);
    return float2(-b - h, -b + h);
}
// the part of a ray inside the cloud layer, at most tmax long; y <= x when none
float2 CloudSegment(float3 ro, float3 rd, float tmax) {
    float R = cloud2.x;
    float alt = Altitude(ro);
    float2 sb = RaySphere(ro, rd, R + cloud0.x), st = RaySphere(ro, rd, R + cloud0.y);
    float t0, t1;
    if (alt < cloud0.x) {
        float2 g = RaySphere(ro, rd, R);
        if (g.x > 0 && g.y > g.x) return float2(1, -1);  // the ground (sea level) first
        t0 = sb.y;
        t1 = st.y;
    } else if (alt < cloud0.y) {
        t0 = 0;
        t1 = sb.x > 0 && sb.y > sb.x ? sb.x : st.y;
    } else {
        if (st.y < st.x || st.x < 0) return float2(1, -1);
        t0 = st.x;
        t1 = sb.x > 0 && sb.y > sb.x ? sb.x : st.y;
    }
    return float2(t0, min(t1, t0 + tmax));
}
// the weather at xz (Nubis 2017 weather map, made procedurally): x low cloud coverage, y cloud type (0 stratus,
// 0.5 stratocumulus, 1 cumulus). A second, much larger field gathers the clouds into clusters with open sky
// between them, and the towering cumulus grow inside the clusters, as in Horizon's skies
float2 CloudWeather(float2 xz) {
    float2 wuv = (xz + cloud1.xy) * cloud1.z;
    float4 w = base_noise.SampleLevel(wrap, float3(wuv.x, 0.37, wuv.y), 0);
    float4 big = base_noise.SampleLevel(wrap, float3(wuv.x * 0.29 + 0.53, 0.81, wuv.y * 0.29 + 0.17), 0);
    float cluster = smoothstep(0.3, 0.8, big.r * 0.7 + big.g * 0.3);
    float field = w.r * 0.6 + w.g * 0.4;
    float cov = smoothstep(0, 1, saturate(field * 1.3 - 0.75 + cloud0.z * 1.25 + (cluster - 0.5) * 0.4));
    float type = saturate((w.b * 1.6 - 0.25) * 0.65 + cluster * 0.55 * saturate(cloud0.z * 2.0));
    return float2(cov, type);
}
// the vertical profile of a cloud (Nubis Evolved's dimensional profile): a flat, crisp base, the top rising with the
// cloud type and with its coverage, so dense cumulus tower over thin stratocumulus, rounded off at the top
float VerticalProfile(float h, float type, float cov) {
    float top = lerp(0.35, 1.0, type) * lerp(0.7, 1.0, cov);
    float t = saturate(h / max(top, 0.05));
    // Broader, softly rounded bases prevent the dense layer from reading as a flat ceiling.
    float bottom = smoothstep(0.0, lerp(0.28, 0.16, type), t);
    float dome = 1.0 - smoothstep(0.48, 1.0, t);
    return bottom * dome;
}
// how much of a finer detail octave the next full sample takes: the march sets it from the distance, 1 close to the
// camera, so a cloud flown past or through keeps sharp edges (the 800 unit detail alone is soft at that range)
static float g_near_detail = 0;
// density 0 to 1 at p; full adds the detail erosion
float CloudDensity(float3 p, bool full) {
    float h = (Altitude(p) - cloud0.x) / (cloud0.y - cloud0.x);
    if (h <= 0.0 || h >= 1.0) return 0;
    float2 wt = CloudWeather(p.xz);
    float cov = wt.x, type = wt.y;
    if (cov <= 0.01) return 0;
    // shape: Perlin-Worley eroded by the Worley octaves, by the vertical profile, then by coverage. Tops are pushed
    // ahead of the bases along the wind (shear)
    float3 q = p + float3(cloud1.x, 0, cloud1.y) + h * 700.0 * float3(cloud3.x, 0, cloud3.y);
    float4 n = base_noise.SampleLevel(wrap, q * cloud2.y, 0);
    float fbm = n.g * 0.625 + n.b * 0.25 + n.a * 0.125;
    float profile = VerticalProfile(h, type, cov);
    if (profile <= 0) return 0;
    float base = saturate(Remap(n.r, fbm - 1.0, 1.0, 0.0, 1.0)) * profile;
    float c = saturate(Remap(base, 1.0 - cov, 1.0, 0.0, 1.0)) * cov;
    // thinner at the base, so the undersides are soft and the bodies dense
    c *= saturate(Remap(h, 0.0, 0.2, 0.6, 1.0));
    if (!full || c <= 0) return c;
    // detail, its lookup swirled by a slower sample of the same noise (Nubis' curl distortion), most at the base
    // where the air is turbulent
    float3 dq = q * cloud1.w;
    float3 swirl = detail_noise.SampleLevel(wrap, dq * 0.21 + 0.37, 0).rgb * 2.0 - 1.0;
    dq += swirl * lerp(0.45, 0.12, h);
    float3 d = detail_noise.SampleLevel(wrap, dq, 0).rgb;
    float dfbm = d.r * 0.625 + d.g * 0.25 + d.b * 0.125;
    // Nubis Evolved: billows below a height set by the cloud type, wisps above it. The height starts well up even for
    // the flattest type, so every cloud keeps a billowed body (wispy all through reads as smoke beside the cumulus)
    float wisp_h = lerp(0.45, 1.05, type);
    float billowy = saturate(Remap(h, wisp_h + 0.12, wisp_h - 0.12, 0.0, 1.0));
    if (g_near_detail > 0) {
        float3 d2 = detail_noise.SampleLevel(wrap, dq * 4.3 + 0.19, 0).rgb;
        float f2 = d2.r * 0.625 + d2.g * 0.25 + d2.b * 0.125;
        dfbm = lerp(dfbm, dfbm * 0.7 + f2 * 0.3, g_near_detail);
    }
    float dmod = lerp(dfbm, 1.0 - dfbm, billowy);
    float amount = lerp(0.36, 0.3, type);  // stratus a little frayed, cumulus firm
    return saturate(Remap(c, dmod * amount, 1.0, 0.0, 1.0));
}
)";

const char* kAirSkyHlsl = R"(
// the shared air round the camera (air_field.h): the propellers' wash and the blasts' air as the wind carries them
// (the wind itself apart: the clouds drift with it already); faded over the grid's last two cells so no edge shows
Texture3D<float4> air_field : register(t10);
float4 FieldAir(float3 p) {
    if (air_flo.w <= 0 || any(p < air_flo.xyz) || any(p > air_fhi.xyz)) return 0;
    float3 span = air_fhi.xyz-air_flo.xyz;
    float3 n = span/air_flo.w;
    float3 u = (p-air_flo.xyz)/span;
    float3 e = min(u,1-u)*n;
    float fade = saturate(min(e.x,min(e.y,e.z))*.5);
    float4 s = air_field.SampleLevel(wrap,clamp(u,.5/n,1-.5/n),0);
    return float4(s.xyz*fade,saturate(s.w)*fade);
}
// Reject nearly all distant samples before the capsule loop. No wake can alter the
// painted sky, atmospheric horizon, or create density where there is no moisture.
float4 SkyAir(float3 p) {
    bool caps = air_lo.w > 0 && all(p >= air_lo.xyz) && all(p <= air_hi.xyz);
    float4 f = FieldAir(p);
    if (!caps && f.w <= 0 && !any(f.xyz)) return 0;
    float4 result = 0;
    if (caps) {
        [loop] for (uint k=0; k<min((uint)air_lo.w,12u); ++k)
            result += AirCapsule(p,air_rows[3*k],air_rows[3*k+1],air_rows[3*k+2]);
        // a plane's passing shows plainly in the cloud and mist: pushed half as far again
        result.xyz *= 1.4;
    }
    // the field's air: a gentler push, and a little thinning where it is stirred
    result.xyz += f.xyz*.8;
    result.w += f.w*.35;
    float len = length(result.xyz);
    result.xyz *= min(1.0,55.0/max(len,.001));
    result.w = min(result.w,.85);
    return result;
}
float CloudDensityWake(float3 p, bool full) {
    // The common case retains the original single density lookup. Only a
    // point actually inside a moving wake needs the extra layer guard.
    float4 a = SkyAir(p);
    if (a.w<=0 && !any(a.xyz)) return CloudDensity(p,full);
    float h = (Altitude(p)-cloud0.x)/max(cloud0.y-cloud0.x,1.0);
    if (h<=0 || h>=1) return 0;
    return CloudDensity(p-a.xyz,full)*(1-a.w);
}
float2 AirRange(float3 ro,float3 rd) {
    if (air_lo.w <= 0) return float2(1,0);
    float3 safe = float3(rd.x>=0 ? max(rd.x,1e-6) : min(rd.x,-1e-6),
                         rd.y>=0 ? max(rd.y,1e-6) : min(rd.y,-1e-6),
                         rd.z>=0 ? max(rd.z,1e-6) : min(rd.z,-1e-6));
    float3 a=(air_lo.xyz-ro)/safe,b=(air_hi.xyz-ro)/safe;
    float3 mn=min(a,b),mx=max(a,b);
    return float2(max(0,max(mn.x,max(mn.y,mn.z))),min(mx.x,min(mx.y,mx.z)));
}
bool AirRay(float3 ro,float3 rd) {
    // Only refresh sky history if a wake can actually touch the cloud layer.
    // A plane near sea level must not disable checkerboard sky rendering.
    if (air_lo.w<=0 || air_hi.y<cloud0.x-10 || air_lo.y>cloud0.y+10) return false;
    float2 span=AirRange(ro,rd);
    return span.y>span.x;
}
)";

const char* kSkyHlsl = R"(
cbuffer P : register(b0) {
    row_major float4x4 inv_vp;
    float4 prev_x, prev_y, prev_w;  // rows 0, 1 and 3 of last frame's View x Projection
    float4 eye;      // xyz, w exposure
    float4 sun;      // toward the sun, w its intensity
    float4 sun_col;  // linear, w the sun disk's size (cos of its angular radius)
    float4 amb;      // linear ambient, w night classification
    float4 fog;      // linear fog colour, w how far up the horizon it reaches
    float4 size;     // this pass's target: w, h, 1 / w, 1 / h
    float4 misc;     // frame number, last frame's result usable (1 or 0), how much of this frame it takes, horizon haze
};
// march: last frame's half resolution sky; composite and overlay: this frame's
Texture2D<float4> half_sky : register(t4);
Texture2D<float> scene_depth : register(t5);  // overlay: the world's depth, reversed (0 far)
Texture2D<float4> dome_tex : register(t6);   // the sky dome's clouds: fisheye, overhead in the middle, rim the horizon
Texture2D<float4> star_tex : register(t7);   // the sky dome's stars, the same projection
Texture2D<float2> mist_tex : register(t8);   // the terrain mist's field: the ground's height, how much it stands out
Texture2D<float4> fog_tex : register(t9);    // overlay: the fog's light from the march (MO.fog_light), half size
SamplerState clamp_linear : register(s1);
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
static const float PI = 3.14159265;
static const float3 kRayleigh = float3(5.802e-6, 13.558e-6, 33.1e-6);
static const float kMie = 3.996e-6, kMieExt = 4.44e-6;
// ozone: absorbs only, in a layer around 25 km; what turns a low sun's sky deep blue overhead and violet at dusk
static const float3 kOzone = float3(0.650e-6, 1.881e-6, 0.085e-6);
float OzoneDensity(float h) { return max(0.0, 1.0 - abs(h - 25000.0) / 15000.0); }
float HG(float c, float g) {
    float g2 = g * g;
    float d = 1.0 + g2 - 2.0 * g * c;
    return (1.0 - g2) * rsqrt(d * d * d) / (4.0 * PI);
}
// single scattering through the atmosphere (100 km thick) from altitude alt along rd; tr the view's transmittance
float3 Atmosphere(float alt, float3 rd, float3 sd, out float3 tr) {
    float R = cloud2.x, top = R + 100000.0;
    float3 o = float3(0, R + max(alt, 1.0), 0);
    float b = dot(o, rd);
    float L = length(o);
    float h = b * b - (L - top) * (L + top);
    float tend = -b + sqrt(max(h, 0));
    float hg = b * b - (L - R) * (L + R);
    if (hg > 0 && -b - sqrt(hg) > 0) tend = -b - sqrt(hg);  // the ground
    const int N = 16, M = 6;
    float dt = tend / N;
    float3 sumR = 0, sumM = 0;
    float odR = 0, odM = 0, odO = 0;
    for (int i = 0; i < N; i++) {
        float3 p = o + rd * (i + 0.5) * dt;
        float hh = length(p) - R;
        float dR = exp(-hh / 8000.0) * dt, dM = exp(-hh / 1200.0) * dt;
        odR += dR;
        odM += dM;
        odO += OzoneDensity(hh) * dt;
        float bl = dot(p, sd), Ll = length(p);
        float blocked = bl * bl - (Ll - R) * (Ll + R);
        if (blocked > 0 && -bl - sqrt(blocked) > 0) continue;  // planet blocks the sun
        float hl = bl * bl - (Ll - top) * (Ll + top);
        float tl = -bl + sqrt(max(hl, 0));
        float lR = 0, lM = 0, lO = 0, ds = tl / M;
        for (int j = 0; j < M; j++) {
            float hj = length(p + sd * (j + 0.5) * ds) - R;
            lR += exp(-hj / 8000.0) * ds;
            lM += exp(-hj / 1200.0) * ds;
            lO += OzoneDensity(hj) * ds;
        }
        float3 att = exp(-(kRayleigh * (odR + lR) + kMieExt * (odM + lM) + kOzone * (odO + lO)));
        sumR += dR * att;
        sumM += dM * att;
    }
    tr = exp(-(kRayleigh * odR + kMieExt * odM + kOzone * odO));
    float mu = dot(rd, sd);
    return sumR * kRayleigh * (3.0 / (16.0 * PI)) * (1 + mu * mu) + sumM * kMie * HG(mu, 0.76);
}
// light reaching a point in the cloud from the sun: 6 cone samples up to a layer's thickness, then one far one
float LightDepth(float3 p, float3 sd, bool cheap) {
    static const float3 kCone[6] = {
        float3(0.38, 0.92, 0.12), float3(-0.71, 0.13, 0.69), float3(0.26, -0.83, 0.49),
        float3(-0.11, 0.42, -0.90), float3(0.82, -0.31, -0.48), float3(-0.55, -0.66, 0.51)};
    float step = (cloud0.y - cloud0.x) / 12.0;
    float sum = 0;
    [unroll] for (int i = 0; i < 6; i++) {
        float3 q = p + sd * step * (i + 0.5) + kCone[i] * step * 0.5 * i;
        sum += CloudDensity(q, !cheap && i < 2) * step;
    }
    sum += CloudDensity(p + sd * step * 18.0, false) * step * 3.0;
    return sum * cloud0.w;
}
// sunlight left after the air between altitude alt and the sun: reddens it as the sun gets low
float3 SunTransmittance(float alt) {
    float R = cloud2.x, top = R + 100000.0;
    float3 o = float3(0, R + max(alt, 1.0), 0);
    float b = dot(o, sun.xyz), L = length(o);
    float hg = b * b - (L - R) * (L + R);
    if (hg > 0 && -b - sqrt(hg) > 0) return 0;  // the planet in the way
    float t = -b + sqrt(max(b * b - (L - top) * (L + top), 0));
    const int N = 12;
    float dt = t / N, odR = 0, odM = 0, odO = 0;
    for (int i = 0; i < N; i++) {
        float h = length(o + sun.xyz * (i + 0.5) * dt) - R;
        odR += exp(-h / 8000.0) * dt;
        odM += exp(-h / 1200.0) * dt;
        odO += OzoneDensity(h) * dt;
    }
    return exp(-(kRayleigh * odR + kMieExt * odM + kOzone * odO));
}
// the sky's own light on the clouds: the zenith's colour from above, a darker bounce from the sea below
float3 SkyAmbient(float alt) {
    float3 tr;
    return Atmosphere(alt, float3(0, 1, 0), sun.xyz, tr) * sun_col.rgb * sun.w;
}
// how much of the game's fog colour the horizon takes (the modern fog matches it)
// the level's own sky (gpu/weather.h): the colours its panorama has at this height, as radiance the composite's
// exposure shows as them, taking cloud4.w of the sky
float3 LevelSky(float3 sky, float y) {
    // Even without a valid original panorama, keep a deeper blue-violet night sky.
    sky += cloud5.w * float3(0.0030, 0.0037, 0.0082);
    if (cloud4.w <= 0) return sky;
    float3 g = lerp(cloud5.rgb, cloud4.rgb, smoothstep(0.0, 0.45, y));
    float3 lin = pow(saturate(g), 2.2);
    float3 level = -log(1.0 - min(lin, 0.97)) / eye.w;
    float lum = dot(level, float3(0.2126, 0.7152, 0.0722));
    level *= lerp(1.0, min(1.0, 0.075 / max(lum, 0.001)), cloud5.w);
    // Preserve the level's palette. Night lighting is controlled separately from artwork visibility.
    return lerp(sky, level, saturate(cloud4.w));
}
float HorizonFog(float y) {
    float top = fog.w + (0.08 + 0.10 * misc.w) * lerp(0.55, 1.0, cloud5.w);
    float density = 0.40 + 0.18 * misc.w + 0.17 * cloud5.w;
    return saturate(density * (1.0 - smoothstep(-0.05, top, y)));
}
// The guest fog register may contain a bright daytime/default colour even in a night mission.
// Work in display space to match the original palette, then invert the sky's display transform.
float3 DisplayRadiance(float3 L) {
    return pow(saturate(1.0 - exp(-max(L, 0.0) * eye.w)), 1.0 / 2.2);
}
float3 NightFogRadiance() {
    float3 authored = lerp(float3(0.105, 0.110, 0.155), saturate(cloud5.rgb), saturate(cloud4.w));
    float authoredPeak = max(authored.r, max(authored.g, authored.b));
    // Allow very dark levels to remain dark. A fallback only applies without a usable palette.
    float peakLimit = min(0.20, authoredPeak + 0.015);
    float3 colour = lerp(authored, DisplayRadiance(fog.rgb), 0.15);
    float peak = max(colour.r, max(colour.g, colour.b));
    colour *= min(1.0, peakLimit / max(peak, 0.0001));
    return -log(1.0 - min(pow(saturate(colour), 2.2), 0.97)) / max(eye.w, 0.001);
}
float3 FogColour() { return lerp(fog.rgb, NightFogRadiance(), saturate(cloud5.w)); }
float3 SharedFogLight(float3 sky, float y) {
    if (cloud6.y < 0) return fog.rgb;
    return lerp(lerp(sky, fog.rgb, HorizonFog(y)), NightFogRadiance(), saturate(cloud5.w));
}
float3 SoftClipRadiance(float3 L, float shoulder) {
    shoulder = max(shoulder, 0.001);
    return L / (1.0 + L / shoulder);
}
float IGN(float2 px) { return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715)))); }

float3 RayDir(float2 px) {
    float2 ndc = float2(px.x * size.z * 2 - 1, 1 - px.y * size.w * 2);
    float4 h = mul(inv_vp, float4(ndc, 0.5, 1));
    return normalize(h.xyz / h.w - eye.xyz);
}

// the clouds along rd over seg (distances), Nubis 2015 / 2017: cheap steps until a hit, then full ones, back to cheap
// after 8 empty samples. Returns in-scattered light and transmittance; first: the first cloud hit, -1 none.
float4 MarchClouds(float3 ro, float3 rd, float2 seg, float jitter, out float first) {
    float3 sd = sun.xyz;
    float mid = 0.5 * (cloud0.x + cloud0.y);
    // the sun through the air at the layer's base and its top: at dusk the tops catch warm light the bases have lost
    float3 sunI0 = sun_col.rgb * sun.w * str_bot.rgb * 1.6;  // GradeClouds colours them after
    float3 sunI1 = sun_col.rgb * sun.w * str_top.rgb * 1.6;
    float3 sky_up = amb_mid.rgb;
    float3 game_amb = amb.rgb * sun.w * 0.25;
    // light bounced up from the sea and the land under the clouds
    float3 bounce = FogColour() * 0.12 + sunI0 * max(sd.y, 0.0) * 0.02;
    float3 L = 0;
    float T = 1;
    first = -1;
    int steps = int(lerp(64.0, 128.0, 1.0 - abs(rd.y)));
    float seg_step = max((seg.y - seg.x) / steps, 20.0);
    // steps grow with distance (Nubis Evolved: 3 m + 60 m per 16 km): fine near the camera, so a plane flying
    // through a cloud sees it sharp, coarse far away; never coarser than the layer's own split
    float step = min(seg_step, 8.0 + 0.02 * seg.x);
    float t = seg.x + step * jitter;
    float cosang = dot(rd, sd);
    float phase = min(max(HG(cosang, 0.6), 0.6 * HG(cosang, 0.99 - 0.25)) * 4.0 * PI, 6.0);
    bool full = false;
    int zero = 0;
    for (int k = 0; k < 256 && t < seg.y && T > 0.01; k++) {
        float3 p = ro + rd * t;
        // Reserve enough distance per remaining iteration to finish long horizon rays.
        step = max(min(seg_step, 8.0 + 0.02 * t), (seg.y - t) / max(256 - k, 1));
        step = min(step, seg.y - t);
        if (!full) {
            if (CloudDensityWake(p, false) > 0) {
                full = true;
                t = max(t - step, seg.x);
                continue;
            }
            t += step * 2;
            continue;
        }
        g_near_detail = saturate(1.5 - t / 2500.0);
        float c = CloudDensityWake(p, true);
        g_near_detail = 0;
        if (c > 0) {
            zero = 0;
            if (first < 0) first = t;
            float hf = saturate((Altitude(p) - cloud0.x) / (cloud0.y - cloud0.x));
            float od = sun.w > 0.001 ? LightDepth(p, sd, T < 0.7) : 0.0;
            // multiple scattering as octaves (Wrenninge 2013; Hillaire 2016): each one weaker, reaching deeper, less
            // forward, which lights the cores and keeps the silver lining at the edges
            float ms = 0, oa = 1, ob = 1, oc = 1;
            [unroll] for (int o = 0; o < 3; o++) {
                // forward lobe, silver lining, and a weak back lobe that keeps the side facing the sun bright
                float ph = min(max(HG(cosang, 0.6 * oc), 0.6 * HG(cosang, 0.74 * oc)) * 4.0 * PI, 6.0) +
                           0.25 * HG(cosang, -0.3) * 4.0 * PI;
                ms += oa * exp(-od * ob) * ph;
                oa *= 0.5;
                ob *= 0.35;
                oc *= 0.5;
            }
            // in-scatter probability (2017) from the coarse density, as Nubis' lodded density: how deep inside a big
            // cloud the point is. Thin cloud keeps a good share of the sun, so a thin patch is lit like its neighbours
            // instead of showing only the ambient
            float coarse = CloudDensity(p, false);
            float depth_p = 0.3 + 0.7 * pow(saturate(coarse * 1.5), Remap(hf, 0.3, 0.85, 0.5, 2.0));
            float vert_p = pow(saturate(Remap(hf, 0.07, 0.14, 0.1, 1.0)), 0.8);
            // Beer-Powder (Nubis 2015): the edges facing the sun darken where light has not yet scattered in, which
            // draws the crevices between billows
            float powder = lerp(1.0, saturate(1.0 - exp(-od * 2.0)) * 2.0, 0.5 * saturate(1.0 - cosang));
            float3 sunI = lerp(sunI0, sunI1, hf);
            float3 direct = sunI * ms * depth_p * vert_p * powder * 0.3;
            // ambient (Nubis Evolved): open sky from above, dimmed by the cloud over this point, so the outsides and
            // tops glow with the sky's colour and the cores and undersides go deep; the ground's bounce from below
            float above = CloudDensity(p + float3(0, (cloud0.y - cloud0.x) * 0.12, 0), false);
            float open = pow(saturate(1.0 - above * 1.6), 0.5);
            // the level's ambient only tints a little: as the main term it turned thin cloud lavender
            float3 ambient = sky_up * lerp(0.3, 1.15, hf) * open * 0.65 + bounce * (1.0 - hf) + game_amb * 0.15;
            // Retain cool diffuse light on thin billows and deepen the dense underside.
            float shelter = saturate(above * 1.55 + c * 0.55);
            float3 stormLight = sky_up * lerp(1.55, 0.22, shelter) * (0.75 + hf);
            ambient = lerp(ambient, stormLight, amb_mid.w);
            if (amb_low.w > 0) {
                // Scatter from just inside the cloud base, integrated with density and transmittance below.
                float3 delta = p - float3(amb_cirrus.w, cloud0.x + 85, amb_alto.w);
                float r2 = dot(delta, delta);
                ambient += float3(0.56,0.72,1.0) * (amb_low.w * 5.0 / (1 + r2/55000) * exp(-r2/2200000));
            }
            float a = 1.0 - exp(-c * cloud0.w * step);
            L += T * (direct + ambient) * a;
            T *= 1.0 - a;
        } else if (++zero > 8) {
            full = false;
            zero = 0;
        }
        t += step;
    }
    // far clouds sink into the haze: aerial perspective
    if (first > 0) {
        // Fade premultiplied radiance AND opacity by the same visibility.
        // Adding the background here and again at composite overbrightened distant clouds.
        float visibility = exp(-first / lerp(48000.0, 28000.0, cloud5.w));
        float horizon = 1.0 - smoothstep(0.008, 0.22, abs(rd.y));
        float distant = smoothstep(7000.0, 28000.0, first);
        visibility *= 1.0 - lerp(0.72, 0.86, cloud5.w) * horizon * distant;
        L *= visibility;
        T = 1.0 - (1.0 - T) * visibility;
    }
    return float4(L, T);
}

// where rd looks on a fisheye dome texture: the angle from overhead out to the rim at the horizon. Fixed to the
// world, as the game's own sky is (it does not turn)
float2 DomeUV(float3 rd) {
    float l = length(rd.xz);
    float2 d = l > 1e-5 ? rd.xz / l : float2(1, 0);
    return 0.5 + d * (acos(saturate(rd.y)) / (PI * 0.5)) * 0.49;
}

// Invert SkyDisplay once. Compressing each channel again here shifts the
// painting toward grey and loses the relative brightness of its highlights.
float3 PaintedRadiance(float3 rgb) {
    return -log(max(1.0 - pow(saturate(rgb), 2.2), 0.0001)) / max(eye.w, 0.001);
}

// Evaluate the light source once per direction. Sampling across the halo
// imprinted cloud silhouettes on it when the painted sunset was elsewhere.
float4 PaintedSun() {
    float4 patch = dome_tex.SampleLevel(clamp_linear, DomeUV(sun.xyz), 2.0);
    float visible = smoothstep(0.48, 0.9, dot(patch.rgb, float3(0.2126, 0.7152, 0.0722)));
    return float4(patch.rgb, visible * patch.a);
}

float3 CloudColour(float3 light, float3 rd, float shoulder) {
    float3 fallback = SoftClipRadiance(light, shoulder);
    // A uniform night panorama would flatten the volume's self-shadowing.
    float strength = saturate(cloud6.x) * (1.0 - 0.90 * amb_mid.w);
    if (cloud6.z <= 0 || strength <= 0) return fallback;

    // Sample a neighbourhood in the viewing direction. A clear patch still
    // needs some of the mission's actual cloud colour to separate it from the sky.
    float4 art = dome_tex.SampleLevel(clamp_linear, DomeUV(rd), 3.0);
    float3 base = lerp(art.rgb, cloud9.rgb, cloud9.w * (0.12 + 0.32 * art.a));
    // Retain the march's self-shadowing as a scalar, without adding another sun tint.
    float energy = max(0.0, dot(light, float3(0.2126, 0.7152, 0.0722)));
    float shade = 0.72 + 0.40 * energy / (energy + 0.55);
    float peak = max(base.r, max(base.g, base.b));
    float3 matched = base * min(shade, 0.99 / max(peak, 0.001));
    return lerp(fallback, PaintedRadiance(matched), strength);
}

float3 GradeClouds(float3 L, float T, float3 rd) {
    float opacity = saturate(1.0 - T);
    if (opacity <= 0) return 0;
    return opacity * CloudColour(L / opacity, rd, lerp(0.70, 0.075, saturate(cloud5.w)));
}

static float3 g_fog_light = 0;
// the sky along rd: atmosphere, horizon fog and clouds, linear; alpha the clouds' transmittance
float4 SkyAndClouds(float3 rd, float jitter, out float first) {
    // the dome's place, with its screen gradients taken here where every pixel runs
    float2 duv = DomeUV(rd);
    float2 dgx = ddx(duv), dgy = ddy(duv);
    float alt = Altitude(eye.xyz);
    float3 sunI = sun_col.rgb * sun.w;

    // the atmosphere and the fog the game's horizon fades to
    float3 tr;
    float3 rdu = normalize(float3(rd.x, max(rd.y, 0.0001), rd.z));  // below the horizon: the sky at the horizon
    float3 sky = LevelSky(Atmosphere(alt, rdu, sun.xyz, tr) * sunI, rdu.y);
    // the fog's light this way (the overlay's FogLight), kept for psmarch's second target
    g_fog_light = SharedFogLight(sky, rdu.y);
    // the sky dome: the level's own painted sky, in its own colours (display values taken back to the radiance the
    // composite's exposure shows as them); below the horizon its bottom row
    if (cloud6.x > 0 && cloud6.z > 0) {
        float4 t = dome_tex.SampleGrad(clamp_linear, duv, dgx, dgy);
        float3 painted = PaintedRadiance(t.rgb);
        sky = lerp(sky, painted, saturate(cloud6.x));
    }
    first = -1;
    if (cloud6.y == 2.0 && cloud6.z > 0) return float4(sky, 1.0);
    // At night, apply the optional haze once, after all cloud/artwork layers.
    // With haze off retain the ordinary base horizon colour blend.
    float baseHaze = HorizonFog(rd.y) * (1.0 - saturate(cloud5.w) * step(0.0001, misc.w));
    sky = lerp(sky, FogColour(), baseHaze * (1.0 - saturate(cloud6.x)));

    float3 background = sky;
    float3 L = 0;
    float T = 1;
    float upperT = 1;
    // the high layers, 2.5D (Nubis Evolved): cirrus far up, streaked along the wind into fibres, and below it a sheet
    // of altocumulus, rows of small rounded puffs. Both thin out toward the horizon and take the sunset's colour
    float mu = dot(rd, sun.xyz);
    float2 wd = normalize(cloud3.xy + 1e-5);
    float2 wp = float2(-wd.y, wd.x);
    if (cloud2.w > 0 && cloud3.z > 0 && rd.y > 0.06 && alt < cloud3.w) {
        float2 cs = RaySphere(eye.xyz, rd, cloud2.x + cloud3.w);
        float3 p = eye.xyz + rd * cs.y;
        float2 xz = p.xz + cloud1.xy * 1.5;
        float along = dot(xz, wd), across = dot(xz, wp);
        float4 n = base_noise.SampleLevel(wrap, float3(along / 90000.0, 0.71, across * 3.5 / 90000.0), 0);
        // the fibres: fine across the wind, long along it, bent by the large shape
        float bend = (n.g - 0.5) * 9000.0;
        float3 f = detail_noise.SampleLevel(wrap, float3(along / 26000.0, 0.55, (across + bend) / 1700.0), 0).rgb;
        float strand = f.r * 0.6 + f.g * 0.4;
        float d = detail_noise.SampleLevel(wrap, float3(xz.x, 0.3 * cloud3.w, xz.y) / 6000.0, 0).r;
        float shape = n.r * 0.55 + n.g * 0.3 + n.b * 0.15 - d * 0.2;
        float dens = saturate(Remap(shape, 1.0 - cloud3.z * 0.8, 1.0, 0.0, 1.0));
        dens = pow(dens, 1.0 - Remap(cloud3.z, 0.0, 1.0, -0.6, 0.6)) * lerp(0.25, 1.2, strand * strand);
        dens = saturate(dens) * smoothstep(0.06, 0.30, rd.y) * exp(-cs.y / 55000.0);
        if (dens > 0) {
            float3 lit = (sun_col.rgb * sun.w * str_cirrus.rgb * (HG(mu, 0.75) * 4.0 * PI * 0.12 + 0.12) +
                          amb_cirrus.rgb * 0.5);
            sky = lerp(sky, CloudColour(lit, rd, lerp(0.80, 0.085, saturate(cloud5.w))), dens * 0.65);
            upperT *= 1.0 - dens * 0.65;
        }
    }
    float alto_alt = 0.5 * (cloud0.y + cloud3.w);
    if (cloud2.w > 0 && cloud3.z > 0 && rd.y > 0.08 && alt < alto_alt) {
        float2 as = RaySphere(eye.xyz, rd, cloud2.x + alto_alt);
        float3 p = eye.xyz + rd * as.y;
        float2 xz = p.xz + cloud1.xy * 1.25;
        // where the sheet is: its own slow field, rarer than the cirrus
        float4 fld = base_noise.SampleLevel(wrap, float3(xz.x / 70000.0 + 0.3, 0.23, xz.y / 70000.0 + 0.6), 0);
        float cov = saturate(Remap(fld.r * 0.7 + fld.g * 0.3, 1.0 - cloud3.z * 0.7, 1.0, 0.0, 1.0));
        if (cov > 0) {
            // rows of puffs: Worley cells squashed across the wind, the rows rippled
            float along = dot(xz, wd), across = dot(xz, wp);
            float ripple = fld.b;  // irregular field instead of periodic bands
            float3 cell = detail_noise.SampleLevel(wrap, float3(along / 5200.0 + fld.g * 0.8, 0.13, across / 4600.0 + fld.b * 0.8), 0).rgb;
            float puff = cell.r * 0.7 + cell.g * 0.3;
            float dens = saturate(Remap(puff * lerp(0.75, 1.0, ripple), 1.0 - cov * 0.75, 1.0, 0.0, 1.0));
            dens = smoothstep(0.0, 0.6, dens) * smoothstep(0.08, 0.35, rd.y) * exp(-as.y / 45000.0);
            if (dens > 0) {
                // a little thicker than cirrus: the cores self-shadow, the rims catch the light
                float3 sunA = sun_col.rgb * sun.w * str_alto.rgb;
                float3 lit = (sunA * (HG(mu, 0.65) * 4.0 * PI * 0.16 + 0.2) * lerp(1.0, 0.55, dens) +
                              amb_alto.rgb * 0.55);
                sky = lerp(sky, CloudColour(lit, rd, lerp(0.80, 0.085, saturate(cloud5.w))), dens * 0.65);
                upperT *= 1.0 - dens * 0.65;
            }
        }
    }
    if (cloud2.w > 0) {
        float2 seg = CloudSegment(eye.xyz, rd, 60000.0);
        if (seg.y > seg.x) {
            float4 r = MarchClouds(eye.xyz, rd, seg, jitter, first);
            L = GradeClouds(r.rgb, r.a, rd);
            T = r.a;
            // Preserve a share of the painted cloud formations behind distant volume.
            // Fade both premultiplied radiance and opacity consistently; never thin nearby clouds.
            if (first > 0 && cloud6.z > 0 && cloud6.x > 0) {
                float paintedCover = 1.0 - dome_tex.SampleLevel(clamp_linear, duv, 2.0).a;
                float distant = smoothstep(1000.0, 12000.0, first);
                float keep = 1.0 - 0.38 * (1.0 - amb_mid.w) * saturate(cloud6.x) * saturate(paintedCover * 1.5) * distant;
                L *= keep;
                T = 1.0 - (1.0 - T) * keep;
            }
        }
    }
    float3 col = sky * T + L;
    T *= upperT;
    if (cloud6.y < 0) {
        // The panorama already contains the distant cloud deck. Leave nearby
        // volumes and storm clouds intact, including their transmission.
        float distant = first < 0 ? 1.0 : smoothstep(1000.0, 6000.0, first);
        float preserve = distant * (1.0 - amb_mid.w);
        col = lerp(col, background, preserve);
        T = lerp(T, 1.0, preserve);
    }
    // the horizon haze (the modern fog's): at the horizon the fog's own light, which the far sea and land fade to,
    // thinning out higher up, over the clouds and the painted sky too, so they and the fogged world meet with no line;
    // what shows of the sun and stars behind it (the alpha) thins with it
    if (cloud6.y < 0) {
        // Even with extra haze disabled the painted rim meets the guest fog.
        float clear = smoothstep(0.0, 0.022 + 0.06 * misc.w, rd.y);
        col = lerp(fog.rgb, col, clear);
        T *= clear;
    } else if (misc.w > 0) {
        float spread = 0.012 + 0.2 * misc.w;
        // Keep the horizon join, but do not wipe out the restored artwork higher up.
        float art = cloud6.z > 0 ? saturate(cloud6.x) : 0.0;
        spread *= lerp(1.0, 0.55, art);
        float y = max(rd.y, 0.0);
        float h = exp(-y / spread);
        h = h * h * (3.0 - 2.0 * h);  // eased: a soft band rather than a sharp glow at the line
        // At night the painted rim's compressed horizontal cloud stripes should fade into
        // dark air, not a luminous layer. Keep the art and its original slider above the band.
        float nightHaze = 1.0 - smoothstep(0.0, 0.10 + 0.24 * saturate(misc.w), y);
        h = lerp(h, nightHaze, saturate(cloud5.w));
        col = lerp(col, g_fog_light, h);
        T *= 1.0 - h;
    }
    return float4(col, T);
}

// the environment, for the water's reflections: the sky around the camera, longitude across, 0 (up) to pi down
float4 psenv(O i) : SV_Target {
    float2 uv = i.p.xy * size.zw;
    float phi = (uv.x - 0.5) * 2.0 * PI, th = uv.y * PI;
    float3 rd = float3(sin(th) * cos(phi), cos(th), sin(th) * sin(phi));
    float first;
    return SkyAndClouds(rd, 0.5, first);
}

// pass 1, half resolution: atmosphere and clouds, linear, alpha the clouds' transmittance; blended with last frame's
// result where the same direction (or cloud) was on screen, so the march's jitter averages out over frames
struct MO {
    float4 sky : SV_Target0;
    float4 fog_light : SV_Target1;  // the fog's light this way, as displayed: the overlay reads it (fog_tex)
};
MO psmarch(O i) {
    float3 rd = RayDir(i.p.xy);
    // faster clouds (misc.z negative): half the pixels, a checkerboard that swaps each frame, march; the others take
    // last frame's sky where it was on screen (from far away: the clouds' parallax over one frame is small), so the
    // march costs half. The fog's light is worked out for every pixel (cheap beside the clouds)
    bool airRay = AirRay(eye.xyz, rd);
    if (misc.z < 0 && misc.y > 0 && ((uint(i.p.x) + uint(i.p.y) + uint(misc.x)) & 1u)) {
        float4 q = float4(eye.xyz + rd * 200000.0, 1);
        float w = dot(prev_w, q);
        float2 uv = w > 0 ? float2(dot(prev_x, q), dot(prev_y, q)) / w * float2(0.5, -0.5) + 0.5 : float2(-1, -1);
        if (all(uv > 0) && all(uv < 1)) {
            float3 tr;
            float3 rdu = normalize(float3(rd.x, max(rd.y, 0.0001), rd.z));
            float3 sky = LevelSky(Atmosphere(Altitude(eye.xyz), rdu, sun.xyz, tr) * sun_col.rgb * sun.w, rdu.y);
            float3 fl = SharedFogLight(sky, rdu.y);
            MO c;
            c.sky = half_sky.SampleLevel(clamp_linear, uv, 0);
            c.fog_light = float4(pow(1.0 - exp(-fl * eye.w), 1.0 / 2.2), 1);
            return c;
        }
    }
    float first;
    float4 now = SkyAndClouds(rd, frac(IGN(i.p.xy) + misc.x * 0.618034), first);
    if (misc.y > 0) {
        // where this pixel's cloud (or, without one, a far point) was on screen last frame
        float3 at = eye.xyz + rd * (first > 0 ? first : 200000.0);
        float4 q = float4(at, 1);
        float w = dot(prev_w, q);
        if (w > 0) {
            float2 uv = float2(dot(prev_x, q), dot(prev_y, q)) / w * float2(0.5, -0.5) + 0.5;
            if (all(uv > 0) && all(uv < 1)) now = lerp(half_sky.SampleLevel(clamp_linear, uv, 0), now, airRay ? 0.85 : abs(misc.z));
        }
    }
    MO o;
    o.sky = now;
    o.fog_light = float4(pow(1.0 - exp(-g_fog_light * eye.w), 1.0 / 2.2), 1);
    return o;
}

// pass 2, full resolution: the half resolution sky upsampled, the sun disk behind its clouds, exposure and gamma
// stars: fixed directions, one candidate per cell of a cube mapped grid, about a pixel across; radiance, so a lit
// sky hides them by itself
float Hash3(float3 p) {
    p = frac(p * 0.3183099 + 0.1);
    p *= 17.0;
    return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
}
float3 Stars(float3 rd, float px) {
    float3 a = abs(rd);
    float face = a.x > a.y && a.x > a.z ? (rd.x > 0 ? 0 : 1) : a.y > a.z ? (rd.y > 0 ? 2 : 3) : (rd.z > 0 ? 4 : 5);
    float2 uv = a.x > a.y && a.x > a.z ? rd.yz / a.x : a.y > a.z ? rd.xz / a.y : rd.xy / a.z;
    float3 L = 0;
    [unroll] for (int layer = 0; layer < 2; layer++) {
        float n = layer ? 60.0 : 220.0;
        float2 cell = floor((uv * 0.5 + 0.5) * n);
        float3 id = float3(cell, face * 7.0 + layer * 53.0);
        float h = Hash3(id);
        if (h > (layer ? 0.35 : 0.22)) continue;
        float2 j = 0.25 + 0.5 * float2(Hash3(id + 11.3), Hash3(id + 27.1));
        float2 suv = (cell + j) / n * 2.0 - 1.0;
        float3 sd = face < 2 ? float3(face == 0 ? 1 : -1, suv.x, suv.y)
                  : face < 4 ? float3(suv.x, face == 2 ? 1 : -1, suv.y)
                             : float3(suv.x, suv.y, face == 4 ? 1 : -1);
        sd = normalize(sd);
        float d = length(rd - sd) / px;
        float b = Hash3(id + 41.7);
        float mag = layer ? 0.15 + 1.2 * pow(b, 3.0) : 0.03 + 0.25 * pow(b, 4.0);
        float tw = 0.8 + 0.2 * sin(misc.x * 0.07 + b * 300.0);
        float3 tint = lerp(float3(1.0, 0.82, 0.62), float3(0.72, 0.82, 1.0), Hash3(id + 63.9));
        L += tint * mag * tw * exp(-d * d * 1.6);
    }
    return L;
}
// Shared final display transform: the far fog must match the same sky the player sees.
float4 SkyDisplay(float4 c, float3 rd, float2 px) {
    float3 col = c.rgb;
    // The directional light can be high above a painted sunrise.
    if (cloud6.y < 0) return float4(DisplayRadiance(col), 1);
    if (cloud6.y == 2.0 && cloud6.z > 0)
        return float4(pow(saturate(1.0 - exp(-max(col, 0.0) * eye.w)), 1.0 / 2.2), 1);
    float mu = dot(rd, sun.xyz);
    // the sun: a disk with a soft, antialiased edge and darkened limb, inside a glow (the aureole the air's haze and
    // the eye scatter around it) that fades into the sky: a bare hard disk read as a white ball pasted on the sky
    float ang = length(rd - sun.xyz);       // the angle from the sun's centre (the chord: equal this close)
    float rs = sqrt(2.0 * (1.0 - sun_col.w));  // the disk's radius, the same way
    float paintedThrough = 1.0;
    if (cloud6.x > 0 && cloud6.z > 0 && rd.y > 0)
        paintedThrough = lerp(1.0, saturate(dome_tex.SampleLevel(clamp_linear, DomeUV(rd), 1.0).a), saturate(cloud6.x));
    if (ang < 0.9 && rd.y > 0 && sun.w > 0.001) {
        float3 tr = str_eye.rgb;  // the air between the eye and the sun: the same over the disk and its glow
        float pixelAngle = length(RayDir(px + float2(1, 0)) - rd);
        float edge = 1.0 - smoothstep(rs - pixelAngle, rs + pixelAngle * 1.5, ang);
        float r = saturate(ang / rs);
        float limb = 1.0 - 0.55 * (1.0 - sqrt(1.0 - r * r));
        float out_of = max(ang - rs, 0.0);
        float glow = 1.2 * exp(-out_of / (rs * 0.5)) + 0.05 * exp(-ang / 0.04) + 0.008 * exp(-ang / 0.2);
        // The painted sunset may be far from the game's directional light.
        // Keep the procedural disc out of dark patches of the original sky.
        float3 direct = sun_col.rgb * sun.w * tr * (10.0 * limb * edge + glow * (1.0 - edge));
        if (cloud6.z > 0 && cloud6.x > 0) {
            float4 source = PaintedSun();
            float3 painted = PaintedRadiance(source.rgb) * source.a * (limb * edge + glow * 0.15);
            direct = lerp(direct, painted, saturate(cloud6.x));
        }
        col += direct * c.a * saturate(rd.y * 60.0);
    }
    // the stars, from about 8 degrees of sun down to dark, behind the clouds and through the air
    float night = max(smoothstep(0.14, -0.1, sun.y), cloud5.w);  // a low sun, or a level painted dark
    // Haze fades distant opacity for perspective, but must not reveal stars through the deck.
    night *= 1.0 - amb_mid.w * (1.0 - smoothstep(cloud0.x, cloud0.y, Altitude(eye.xyz)));
    if (night > 0 && rd.y > 0) {
        float3 tr;
        Atmosphere(Altitude(eye.xyz), rd, sun.xyz, tr);
        float pixelAngle = length(RayDir(px + float2(1, 0)) - rd);
        col += Stars(rd, pixelAngle) * night * tr * c.a * paintedThrough * paintedThrough / eye.w;
        // the sky dome's stars (fixed: the sky does not turn with the wind)
        if (cloud6.w > 0) col += star_tex.SampleLevel(clamp_linear, DomeUV(rd), 0).rgb * cloud6.w * night * tr * c.a / eye.w;
    }
    // exposure, then display gamma: the game's targets hold display values
    col = 1.0 - exp(-col * eye.w);
    return float4(pow(col, 1.0 / 2.2), 1);
}

float4 pscomposite(O i) : SV_Target {
    float4 c = half_sky.SampleLevel(clamp_linear, i.p.xy * size.zw, 0);
    return SkyDisplay(c, RayDir(i.p.xy), i.p.xy);
}

// pass 3, after the world, full resolution, blended as target * alpha + colour: the clouds between the camera and
// each surface (a mountain inside a cloud, the sea under the clouds when flying above them), then god rays: the sky
// near the sun, where neither the world nor a cloud hides it, smeared toward the sun on screen.
// prev_x here: the sun on screen (uv), its visibility, the rays' strength
// the modern fog: height fog lit as the sky is, so the far world fades into the sky behind it. prev_y here: density
// at sea level, height scale, a floor of density everywhere
float3 FogLight(float3 rd) {
    float3 tr;
    float3 rdu = normalize(float3(rd.x, max(rd.y, 0.0001), rd.z));
    float3 sky = LevelSky(Atmosphere(Altitude(eye.xyz), rdu, sun.xyz, tr) * sun_col.rgb * sun.w, rdu.y);
    return SharedFogLight(sky, rdu.y);  // same palette as sky march and checkerboard
}
float FogDepth(float3 v, float dist) {
    float H = prev_y.y;
    float y0 = max(eye.y, 0.0), y1 = max(eye.y + v.y, 0.0);  // below the sea: as at sea level
    float e0 = exp(-y0 / H), e1 = exp(-y1 / H);
    // the mean of exp(-y / H) along the ray
    float mean = abs(y1 - y0) > 1e-2 * H ? (e0 - e1) * H / (y1 - y0) : 0.5 * (e0 + e1);
    // light near, heavy far: the height fog thinned to a third, so what is close stays clear, and a part that grows
    // as the cube of the distance over the fog's end, so the far land is wholly in the fog at any height and its
    // edge against the sky never shows (high up the height fog alone left a fifth of the far land showing)
    float near_fog = dist * (prev_y.x * saturate(mean) + prev_y.z) * 0.3;
    // Clear only the short section of local height haze actually intersecting
    // the wake, never the cubic distance fog that hides the horizon/sea edge.
    float3 rd=v/max(dist,.001);
    float2 ar=AirRange(eye.xyz,rd);
    ar.y=min(ar.y,min(dist,1500.0));
    if (ar.y>ar.x) {
        float clearDepth=0;
        [loop] for(uint k=0;k<min((uint)air_lo.w,12u);++k) {
            float4 a=air_rows[k*3],b=air_rows[k*3+1],e=air_rows[k*3+2];
            float3 r=a.xyz-eye.xyz;
            float B=dot(b.xyz,rd), C=dot(b.xyz,b.xyz);
            float along=saturate((dot(r,rd)*B-dot(r,b.xyz))/max(C-B*B,.001));
            float3 center=a.xyz+b.xyz*along;
            float t=clamp(dot(center-eye.xyz,rd),ar.x,ar.y);
            float3 p=eye.xyz+rd*t;
            float strength=AirCapsule(p,a,b,e).w;
            if(strength<=0) continue;
            // A bounded effective chord; overlapping wakes cannot erase all fog.
            float chord=min(2*a.w,ar.y-ar.x);
            clearDepth+=strength*chord*(prev_y.x*exp(-max(p.y,0.0)/H)+prev_y.z)*.3;
        }
        near_fog-=min(clearDepth,near_fog*.65);
    }
    float x = dist * prev_y.w;
    return near_fog + 4.0 * x * x * x;
}
// ---- the terrain mist (gpu/terrain_mist.h): banks of mist on the slopes and around the tops of the high ground, and
// at night and in grey weather a low fog lying in the valleys, shaped by the clouds' noise drifting on the wind
float MistDensity(float3 p) {
    float2 uv = (p.xz - cloud7.xy) * cloud7.z;
    if (any(uv < 0.01) || any(uv > 0.99)) return 0;
    float2 f = mist_tex.SampleLevel(clamp_linear, uv, 0);
    float above = p.y - f.x;
    if (above < -4.0) return 0;  // inside the ground
    // the field's edge fades out, so its square never shows
    float2 e = min(uv, 1 - uv);
    float edge = saturate(min(e.x, e.y) * 12.0);
    float thick = cloud8.y * (0.6 + 0.8 * f.y);
    float hug = exp(-max(above, 0.0) / thick);
    // the high ground's mist, and the valleys' fog: low over low ground
    // only over land: the open sea keeps the game's own haze (f.x is 0 there, nothing stands out)
    float land = saturate(f.x / 6.0);
    float night_boost = lerp(1.0, 1.8, cloud5.w);
    float high = cloud7.w * smoothstep(0.05, 0.6, f.y) * hug * lerp(1.0, 1.25, cloud5.w);
    float valley = cloud8.w * land * (1.0 - f.y) * exp(-max(p.y, 0.0) / (cloud8.y * 0.85)) *
                   saturate(above / 6.0 + 1.0) * night_boost;
    float amount = saturate(high + valley);
    if (amount <= 0.002) return 0;
    // drifting: the wind's offset, slowed, and a slow churn upward along the slopes
    float4 air = SkyAir(p);
    float3 q = (p - air.xyz + float3(cloud1.x * 0.35, -cloud1.x * 0.02, cloud1.y * 0.35)) / 380.0;
    float4 n = base_noise.SampleLevel(wrap, q, 0);
    float4 n2 = base_noise.SampleLevel(wrap, q * 3.1 + 0.37, 0);
    float fbm = n.r * 0.5 + n.g * 0.3 + n2.g * 0.2;
    // a soft ramp: the banks thin out at their edges rather than end in a hard outline
    float shape = saturate((fbm - (1.0 - amount)) * 1.6 + amount * 0.1);
    return shape * edge * (1-air.w);
}
// the mist along rd from ro over [0, tmax]: in-scattered light (radiance) in rgb, transmittance in a
float4 MarchMist(float3 ro, float3 rd, float tmax, float jitter) {
    if (cloud7.w + cloud8.w <= 0.001 || cloud7.z <= 0) return float4(0, 0, 0, 1);
    // only the slab the mist can be in: from just under the sea to over the highest ground
    float ylo = -4.0, yhi = cloud8.x + cloud8.y * 4.0;
    // near and middle distance only: farther, the banks stood against the sky as hard cut-out shapes (one 250 unit
    // step hid the view, so each bank ended at a step); the level's fog covers what is far
    float t0 = 0, t1 = min(tmax, 3500.0);
    if (abs(rd.y) > 1e-4) {
        float a = (ylo - ro.y) / rd.y, b = (yhi - ro.y) / rd.y;
        t0 = max(t0, min(a, b));
        t1 = min(t1, max(a, b));
    } else if (ro.y < ylo || ro.y > yhi) {
        return float4(0, 0, 0, 1);
    }
    if (t1 <= t0) return float4(0, 0, 0, 1);
    // steps no farther apart than 32 over the whole 3500 units: a short stretch of mist (the ground near, a ray
    // leaving the slab soon) takes as few as 4, where every pixel took 32
    int budget = clamp(int(prev_w.z), 8, 32);
    int N = clamp(int(ceil((t1 - t0) / 110.0)), 4, budget);
    float dt = (t1 - t0) / N;
    float2 airSpan=AirRange(ro,rd);
    airSpan=float2(max(t0,airSpan.x),min(t1,airSpan.y));
    float cosang = dot(rd, sun.xyz);
    float3 sunI = sun_col.rgb * sun.w * str_low.rgb * 1.6 * max(sun.y + 0.1, 0.0);
    // a gentle forward glow: toward the sun the mist brightens, not blows out to white (it read as a bright hole
    // cut in the sky), and away from it the sky's light all round keeps it pale mist rather than grey smoke
    float phase = min(HG(cosang, 0.3) * 4.0 * PI, 2.0) * 0.4 + 0.4;
    float3 ambient = amb_low.rgb + amb.rgb * sun.w * 0.25;
    float3 night_tint = lerp(float3(1.0, 1.0, 1.0), float3(0.80, 0.88, 1.08), cloud5.w);
    float3 light = (sunI * phase * 0.22 + ambient * lerp(1.15, 1.30, cloud5.w)) * night_tint;
    // Mist cannot introduce a bright halo into a dark level. Limit its source radiance
    // to the same night palette; preserve the existing daylight lighting.
    float3 mistLimit = NightFogRadiance();
    float lum = dot(light, float3(0.2126, 0.7152, 0.0722));
    float limit = dot(mistLimit, float3(0.2126, 0.7152, 0.0722));
    light *= lerp(1.0, min(1.0, limit / max(lum, 0.000001)), saturate(cloud5.w));
    const float ext = lerp(0.010, 0.014, cloud5.w);  // denser, darker banks at night
    float3 L = 0;
    float T = 1;
    [loop] for (int k = 0; k < N; k++) {
        float3 p = ro + rd * (t0 + (k + jitter) * dt);
        float d = MistDensity(p);
        float a=max(t0+k*dt,airSpan.x),b=min(t0+(k+1)*dt,airSpan.y);
        if (b>a && (t0+(k+jitter)*dt<a || t0+(k+jitter)*dt>b)) {
            // Resolve narrow wakes that would otherwise fall between coarse mist samples.
            d=lerp(d,MistDensity(ro+rd*((a+b)*.5)),saturate((b-a)/dt));
        }
        d *= (1.0 - smoothstep(1500.0, 3500.0, t0 + (k + jitter) * dt));
        if (d <= 0) continue;
        float tr = exp(-d * ext * dt);
        L += T * (1 - tr) * light;
        T *= tr;
        if (T < 0.02) break;
    }
    return float4(L, T);
}

float4 psoverlay(O i) : SV_Target {
    float d = scene_depth.Load(int3(int2(i.p.xy), 0));
    float3 L = 0;       // clouds and god rays, radiance
    float T = 1;        // their transmittance
    float3 fogd = 0;    // the fog, as displayed
    float tf = 1;       // what of the world shows through it
    float horizonJoin = 0; // far surfaces converge to the same composited sky, not a second fog colour
    float4 mist = float4(0, 0, 0, 1);  // the terrain mist in front of it all: radiance, transmittance
    if (cloud7.w + cloud8.w > 0.001) {
        float2 ndc = float2(i.p.x * size.z * 2 - 1, 1 - i.p.y * size.w * 2);
        bool world = d > 0 && d < 1;
        float4 h = mul(inv_vp, float4(ndc, world ? d : 0.5, 1));
        float3 v = h.xyz / h.w - eye.xyz;
        float dist = world ? length(v) : 6000.0;
        mist = MarchMist(eye.xyz, v / max(length(v), 1e-3), dist, IGN(i.p.xy + 17.0));
    }
    if (d > 0 && d < 1) {
        float2 ndc = float2(i.p.x * size.z * 2 - 1, 1 - i.p.y * size.w * 2);
        float4 h = mul(inv_vp, float4(ndc, d, 1));
        float3 v = h.xyz / h.w - eye.xyz;
        float dist = length(v);
        float3 rd = v / max(dist, 1e-3);
        if (prev_y.x > 0) {
            // Mission vertex programs already supplied the fog factor. Only
            // close the far edge here, without applying height fog twice.
            tf = cloud6.y < 0 ? 1.0 : exp(-FogDepth(v, dist));
            // Beer-Lambert never reaches zero by itself. Close the last part of the fog range
            // smoothly so the finite sea mesh / far plane cannot leave an exposed edge.
            tf *= 1.0 - smoothstep(0.72, 0.98, dist * prev_w.y);
            float4 farH = mul(inv_vp, float4(ndc, 0.0, 1.0)); // reversed far plane
            if (abs(farH.w) > 1e-7) {
                float3 farV = farH.xyz / farH.w - eye.xyz;
                float farDist = length(farV);
                // Ignore infinite/invalid or inconsistent projections.
                if (farDist > 1.0 && dot(farV, rd) > 0.99 * farDist && farDist >= dist * 0.999)
                    tf *= 1.0 - smoothstep(0.78, 0.99, dist / farDist);
            }
            // Below the horizon, including when viewed from high altitude, use the visible
            // sky as the far boundary. Above it, preserve the artwork and volumetric sky.
            horizonJoin = (1.0 - smoothstep(0.02, 0.14, rd.y)) *
                          smoothstep(0.55, 0.98, 1.0 - tf);
            // the fog's light this way from the half resolution march (it is smooth across the screen); worked
            // out here per pixel it took a 96 step atmosphere for every pixel of the world
            fogd = fog_tex.SampleLevel(clamp_linear, i.p.xy * size.zw, 0).rgb * (1.0 - tf);
            // light shafts (prev_w.x, the overlay's): the haze lit only where the sun reaches it through the clouds.
            // Six points along the view ray, each looking up the sun's way to the middle of the cloud layer: the haze
            // in a cloud's shadow dims and the sunlit haze between brightens, so the sun falls in shafts where the
            // clouds open
            if (prev_w.x > 0 && cloud2.w > 0 && sun.y > 0.05 && sun.w > 0.001 && tf < 0.97) {
                float mid = 0.5 * (cloud0.x + cloud0.y);
                float L = min(dist, 6000.0);
                float jit = IGN(i.p.xy + 31.0);
                float lit = 0;
                [unroll] for (int s = 0; s < 6; s++) {
                    float3 q = eye.xyz + rd * (L * (s + jit) / 6.0);
                    if (q.y >= mid) {
                        lit += 1.0;
                        continue;
                    }
                    lit += 1.0 - saturate(CloudDensity(q + sun.xyz * ((mid - q.y) / sun.y), false) * 2.5);
                }
                lit /= 6.0;
                fogd *= max(lerp(1.0, 0.4 + 0.8 * lit, min(prev_w.x, 1.5) * (1.0 - saturate(cloud5.w))), 0.0);
            }
            if (horizonJoin > 0.001) {
                float4 skySample = half_sky.SampleLevel(clamp_linear, i.p.xy * size.zw, 0);
                float3 skyDisplay = SkyDisplay(skySample, RayDir(i.p.xy), i.p.xy).rgb;
                // Both terms are in display space, as required by this render target's blend.
                fogd = lerp(fogd, skyDisplay * (1.0 - tf), horizonJoin);
            }
        }
        float2 seg = cloud2.w > 0 ? CloudSegment(eye.xyz, rd, 60000.0) : float2(0, 0);
        seg.y = min(seg.y, dist);
        // The sky already contains clouds when the far boundary is fully fogged.
        if (seg.y > seg.x && horizonJoin < 0.999) {
            float first;
            float4 r = MarchClouds(eye.xyz, rd, seg, IGN(i.p.xy), first);
            float fade = horizonJoin;
            if (cloud6.y < 0 && first > 0)
                fade = max(fade, smoothstep(1000.0, 6000.0, first) * (1.0 - amb_mid.w));
            L = GradeClouds(r.rgb, r.a, rd) * (1.0 - fade);
            T = lerp(r.a, 1.0, fade);
        }
    }
    float3 shaftLight = 0;
    float3 sourceLight = sun_col.rgb;
    if (prev_x.z > 0 && cloud6.z > 0 && cloud6.x > 0) {
        float4 source = PaintedSun();
        sourceLight = lerp(sourceLight, source.rgb * source.a, saturate(cloud6.x));
    }
    if (cloud6.y >= 0 && prev_x.z > 0 && any(sourceLight > 0)) {
        float2 uv = i.p.xy * size.zw;
        float2 to_sun = prev_x.xy - uv;
        const int N = 16;  // was 32: the same span and fade with half the depth reads
        float2 du = to_sun / N;
        float j = IGN(i.p.xy);
        float rays = 0, decay = 1;
        [loop] for (int k = 0; k < N; k++) {
            float2 s = uv + du * (k + j);
            if (any(s < 0) || any(s > 1)) break;
            float sd = scene_depth.Load(int3(int2(s * size.xy), 0));
            if (sd <= 0) {
                float3 dir = RayDir(s * size.xy);
                float near_sun = pow(saturate(dot(dir, sun.xyz)), 400.0);
                rays += near_sun * half_sky.SampleLevel(clamp_linear, s, 0).a * decay;
            }
            decay *= 0.8836;  // 0.94 squared: each tap stands for two of the old ones
        }
        shaftLight = sourceLight * sun.w * 0.05 * rays / N * prev_x.z * prev_x.w;  // a glow, well under the sun disk
    }
    // the mist is nearest: what is behind it seen through it

    float mistOpacity = saturate(1.0 - mist.a);
    float cloudOpacity = saturate(1.0 - T);
    // Display-space target with ONE / SRC_ALPHA blending: gamma/exposure must be
    // applied to straight colour BEFORE premultiplication. Otherwise a nearly
    // transparent bank produces an overbright veil.
    float3 mistDisplay = DisplayRadiance(mist.rgb / max(mistOpacity, 1e-6)) * mistOpacity;
    float3 cloudDisplay = DisplayRadiance(L / max(cloudOpacity, 1e-6)) * cloudOpacity;
    // ONE / SRC_ALPHA: reserve room for scattering by reducing transmission
    // through the same air. An additive gamma-encoded term clipped the UNORM target.
    float3 scatter = 1.0 - exp(-max(shaftLight, 0.0) * eye.w);
    float opacity = max(scatter.r, max(scatter.g, scatter.b));
    cloudDisplay += T * scatter;
    T *= 1.0 - opacity;
    float3 disp = mistDisplay + mist.a * cloudDisplay;
    T *= mist.a;
    return float4(disp + T * fogd, T * tf);
}
)";

D3D12_RESOURCE_DESC Volume(uint32_t size) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    d.Width = d.Height = size;
    d.DepthOrArraySize = uint16_t(size);
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return d;
}

float Linear(float c) { return std::pow(std::clamp(c, 0.0f, 1.0f), 2.2f); }

// the shaders' Atmosphere (straight up) and SunTransmittance, the same steps in the same precision: their values are
// the same for every pixel of a frame, and each pixel worked them out again, up to 96 steps each, several times
const float kRayleigh[3] = {5.802e-6f, 13.558e-6f, 33.1e-6f}, kMie = 3.996e-6f, kMieExt = 4.44e-6f;
const float kOzone[3] = {0.650e-6f, 1.881e-6f, 0.085e-6f};
const float kPi = 3.14159265f;
float OzoneDensity(float h) { return std::max(0.0f, 1.0f - std::fabs(h - 25000.0f) / 15000.0f); }
float Len(const float v[3]) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
// sunlight left after the air between altitude alt and the sun
void SunTransmittanceCpu(float R, float alt, const float sd[3], float out[3]) {
    float top = R + 100000.0f;
    float o[3] = {0, R + std::max(alt, 1.0f), 0};
    float b = o[1] * sd[1], L = Len(o);
    float hg = b * b - (L - R) * (L + R);
    if (hg > 0 && -b - std::sqrt(hg) > 0) {
        out[0] = out[1] = out[2] = 0;  // the planet in the way
        return;
    }
    float t = -b + std::sqrt(std::max(b * b - (L - top) * (L + top), 0.0f));
    const int N = 12;
    float dt = t / N, odR = 0, odM = 0, odO = 0;
    for (int i = 0; i < N; i++) {
        float p[3] = {o[0] + sd[0] * (i + 0.5f) * dt, o[1] + sd[1] * (i + 0.5f) * dt, o[2] + sd[2] * (i + 0.5f) * dt};
        float h = Len(p) - R;
        odR += std::exp(-h / 8000.0f) * dt;
        odM += std::exp(-h / 1200.0f) * dt;
        odO += OzoneDensity(h) * dt;
    }
    for (int k = 0; k < 3; k++) out[k] = std::exp(-(kRayleigh[k] * odR + kMieExt * odM + kOzone[k] * odO));
}
// the sky's light from straight up at altitude alt (the shaders' SkyAmbient before the sun's colour)
void SkyUpCpu(float R, float alt, const float sd[3], float out[3]) {
    float top = R + 100000.0f;
    float o[3] = {0, R + std::max(alt, 1.0f), 0};
    float b = o[1], L = Len(o);
    float tend = -b + std::sqrt(std::max(b * b - (L - top) * (L + top), 0.0f));
    const int N = 16, M = 6;
    float dt = tend / N;
    float sumR[3] = {}, sumM[3] = {};
    float odR = 0, odM = 0, odO = 0;
    for (int i = 0; i < N; i++) {
        float p[3] = {o[0], o[1] + (i + 0.5f) * dt, o[2]};
        float hh = Len(p) - R;
        float dR = std::exp(-hh / 8000.0f) * dt, dM = std::exp(-hh / 1200.0f) * dt;
        odR += dR;
        odM += dM;
        odO += OzoneDensity(hh) * dt;
        float bl = p[0] * sd[0] + p[1] * sd[1] + p[2] * sd[2], Ll = Len(p);
        float blocked = bl * bl - (Ll - R) * (Ll + R);
        if (blocked > 0 && -bl - std::sqrt(blocked) > 0) continue;
        float hl = bl * bl - (Ll - top) * (Ll + top);
        float tl = -bl + std::sqrt(std::max(hl, 0.0f));
        float lR = 0, lM = 0, lO = 0, ds = tl / M;
        for (int j = 0; j < M; j++) {
            float q[3] = {p[0] + sd[0] * (j + 0.5f) * ds, p[1] + sd[1] * (j + 0.5f) * ds, p[2] + sd[2] * (j + 0.5f) * ds};
            float hj = Len(q) - R;
            lR += std::exp(-hj / 8000.0f) * ds;
            lM += std::exp(-hj / 1200.0f) * ds;
            lO += OzoneDensity(hj) * ds;
        }
        for (int k = 0; k < 3; k++) {
            float att = std::exp(-(kRayleigh[k] * (odR + lR) + kMieExt * (odM + lM) + kOzone[k] * (odO + lO)));
            sumR[k] += dR * att;
            sumM[k] += dM * att;
        }
    }
    float mu = sd[1];
    float g = 0.76f, g2 = g * g, d = 1.0f + g2 - 2.0f * g * mu;
    float hgp = (1.0f - g2) / std::sqrt(d * d * d) / (4.0f * kPi);
    for (int k = 0; k < 3; k++)
        out[k] = sumR[k] * kRayleigh[k] * (3.0f / (16.0f * kPi)) * (1 + mu * mu) + sumM[k] * kMie * hgp;
}

}  // namespace

const char* ModernSky::CloudHlsl() { return kCloudHlsl; }

CloudConstants ModernSky::Constants(double seconds, const Weather& w) {
    const app::Settings& s = app::Get();
    CloudConstants c{};
    c.bottom = float(s.cloud_bottom);
    c.top = float(s.cloud_top);
    c.coverage = w.coverage;
    if (w.have) {
        for (int k = 0; k < 3; k++) {
            c.level_zenith[k] = w.zenith[k];
            c.level_horizon[k] = w.horizon[k];
        }
        c.level_zenith[3] = w.match;
        c.level_horizon[3] = w.night;
    }
    const float storm = w.night * w.overcast;
    c.bottom += storm * (std::min(c.bottom, 760.0f) - c.bottom);
    c.density = 0.03f + storm * 0.008f;
    // wind 12 units a second, toward +x +z; wrapped well inside float precision (the noise tiles at 40000)
    const float wx = 0.8f, wz = 0.6f;
    double off = std::fmod(seconds * 12.0, 40000.0 * 50.0);
    c.wind_x = float(std::fmod(off * wx, 40000.0));
    c.wind_z = float(std::fmod(off * wz, 40000.0));
    c.weather_scale = 1.0f / 40000.0f;
    c.detail_scale = 1.0f / 800.0f;
    c.planet_radius = 6360000.0f;
    c.base_scale = 1.0f / 8000.0f;
    c.shadows = s.cloud_shadows ? 1.0f : 0.0f;
    c.on = 1;
    c.shear_x = wx;
    c.shear_z = wz;
    c.cirrus = std::max(float(s.cirrus_coverage) / 100.0f, 0.85f * storm);
    c.cirrus_alt = std::max(9000.0f, c.top + 3000.0f);
    return c;
}

bool ModernSky::Init(ID3D12Device* dev, ID3D12CommandQueue* queue, const DeviceCaps& caps, ReleaseFn release) {
    (void)caps;
    dev_ = dev;
    release_ = std::move(release);
    std::string err;
    ComPtr<ID3DBlob> cs;
    cs.Attach(RasterBlob(sky_noise_main));
    if (cs) vs_.Attach(RasterBlob(sky_draw_vs));
    if (vs_) ps_march_.Attach(RasterBlob(sky_draw_psmarch));
    if (ps_march_) ps_.Attach(RasterBlob(sky_draw_pscomposite));
    if (ps_) ps_overlay_.Attach(RasterBlob(sky_draw_psoverlay));
    if (ps_overlay_) ps_env_.Attach(RasterBlob(sky_draw_psenv));
    if (!cs || !vs_ || !ps_march_ || !ps_ || !ps_overlay_ || !ps_env_) {
        LOGE("modern sky: shader compile failed: %s", err.c_str());
        return false;
    }
    auto serialize = [&](const D3D12_ROOT_SIGNATURE_DESC& d, ComPtr<ID3D12RootSignature>& out) {
        ComPtr<ID3DBlob> rs, rerr;
        return SUCCEEDED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rerr)) &&
               SUCCEEDED(dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(),
                                                  IID_PPV_ARGS(&out)));
    };
    // noise: u0, b0 (size, kind)
    {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1, &range};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = {0, 0, 2};
        D3D12_ROOT_SIGNATURE_DESC d{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (!serialize(d, noise_root_)) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = noise_root_.Get();
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        if (FAILED(CreateComputeCached(dev_.Get(), pd, &noise_pso_))) return false;
    }
    // sky: b0 56 constants, b1 the clouds (a root CBV: the constants would pass 64 DWORDs), t2-t5, s0 wrap, s1 clamp
    {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 2, 0, 0};
        // t6 t7: the sky dome, t8 the mist, t9 the march's fog light (the overlay's)
        D3D12_DESCRIPTOR_RANGE dome_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 6, 0, 0};
        // t10: the shared air (air_field.h)
        D3D12_DESCRIPTOR_RANGE air_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 10, 0, 0};
        D3D12_ROOT_PARAMETER params[5] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, kSkyConstants};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[1].Descriptor = {1, 0};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {1, &range};
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable = {1, &dome_range};
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[4].DescriptorTable = {1, &air_range};
        params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC ss[2] = {};
        for (int k = 0; k < 2; k++) {
            ss[k].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            auto mode = k ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            ss[k].AddressU = ss[k].AddressV = ss[k].AddressW = mode;
            ss[k].MaxLOD = D3D12_FLOAT32_MAX;
            ss[k].ShaderRegister = UINT(k);
            ss[k].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        D3D12_ROOT_SIGNATURE_DESC d{5, params, 2, ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (!serialize(d, root_)) return false;
    }
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)))) return false;
        rtv_inc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kCbSlots * kCbSlotSize;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                 nullptr, IID_PPV_ARGS(&cb_))) ||
            FAILED(cb_->Map(0, nullptr, reinterpret_cast<void**>(&cb_map_))))
            return false;
    }
    timer_.Init(dev_.Get(), queue);
    // the environment for the water: kEnvW x kEnvH, longitude by latitude, RTV 2
    {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = kEnvW;
        d.Height = kEnvH;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = kHalfFormat;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{kHalfFormat, {0, 0, 0, 1}};
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv, IID_PPV_ARGS(&env_))))
            return false;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + 2 * SIZE_T(rtv_inc_)};
        dev_->CreateRenderTargetView(env_.Get(), nullptr, rtv);
    }
    timer_overlay_.Init(dev_.Get(), queue);
    if (!MakeVolume(128, base_) || !MakeVolume(32, detail_)) return false;
    LOGR("modern sky: ready (atmosphere, volumetric clouds)");
    return true;
}

bool ModernSky::MakeVolume(uint32_t size, ComPtr<ID3D12Resource>& r) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = Volume(size);
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&r)));
}

void ModernSky::MakeNoise(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE uav_cpu,
                          D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu, uint32_t inc) {
    if (made_) return;
    ID3D12Resource* vols[2] = {base_.Get(), detail_.Get()};
    const uint32_t sizes[2] = {128, 32};
    cl->SetComputeRootSignature(noise_root_.Get());
    cl->SetPipelineState(noise_pso_.Get());
    for (uint32_t k = 0; k < 2; k++) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        u.Texture3D.WSize = sizes[k];
        D3D12_CPU_DESCRIPTOR_HANDLE c{uav_cpu.ptr + SIZE_T(k) * inc};
        D3D12_GPU_DESCRIPTOR_HANDLE g{uav_gpu.ptr + UINT64(k) * inc};
        dev_->CreateUnorderedAccessView(vols[k], nullptr, &u, c);
        cl->SetComputeRootDescriptorTable(0, g);
        uint32_t consts[2] = {sizes[k], k};
        cl->SetComputeRoot32BitConstants(1, 2, consts, 0);
        uint32_t groups = (sizes[k] + 3) / 4;
        cl->Dispatch(groups, groups, groups);
    }
    D3D12_RESOURCE_BARRIER b[2] = {};
    for (int k = 0; k < 2; k++) {
        b[k].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[k].Transition.pResource = vols[k];
        b[k].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[k].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b[k].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }
    cl->ResourceBarrier(2, b);
    made_ = true;
    LOGR("modern sky: cloud noise made (128^3 and 32^3)");
}

void ModernSky::WriteNoiseViews(D3D12_CPU_DESCRIPTOR_HANDLE first, uint32_t inc) const {
    ID3D12Resource* vols[2] = {made_ ? base_.Get() : nullptr, made_ ? detail_.Get() : nullptr};
    for (uint32_t k = 0; k < 2; k++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture3D.MipLevels = 1;
        dev_->CreateShaderResourceView(vols[k], &v, D3D12_CPU_DESCRIPTOR_HANDLE{first.ptr + SIZE_T(k) * inc});
    }
}

void ModernSky::ReadNoise(ID3D12GraphicsCommandList* cl, uint32_t frame) {
    if (!noise_cpu_.empty() || noise_rb_failed_) return;
    constexpr uint32_t n = 128;
    if (!noise_rb_) {
        D3D12_RESOURCE_DESC vd = base_->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
        dev_->GetCopyableFootprints(&vd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&noise_rb_)))) {
            noise_rb_failed_ = true;
            LOGW("modern sky: the cloud noise's copy for the contrails could not be made");
            return;
        }
        noise_rb_pitch_ = fp.Footprint.RowPitch;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = base_.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{noise_rb_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{base_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        src.SubresourceIndex = 0;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cl->ResourceBarrier(1, &b);
        noise_rb_frame_ = frame;
        return;
    }
    if (frame - noise_rb_frame_ < 8) return;  // well past the frames in flight
    void* m = nullptr;
    D3D12_RANGE r{0, SIZE_T(noise_rb_pitch_) * n * n};
    if (FAILED(noise_rb_->Map(0, &r, &m)) || !m) {
        noise_rb_failed_ = true;
        return;
    }
    noise_cpu_.resize(size_t(n) * n * n * 4);
    for (uint32_t z = 0; z < n; z++)
        for (uint32_t y = 0; y < n; y++)
            std::memcpy(&noise_cpu_[(size_t(z) * n + y) * n * 4],
                        static_cast<const uint8_t*>(m) + (size_t(z) * n + y) * noise_rb_pitch_, n * 4);
    D3D12_RANGE none{0, 0};
    noise_rb_->Unmap(0, &none);
    if (release_) release_(std::move(noise_rb_));
    noise_rb_.Reset();
    LOGR("modern sky: cloud noise copied for the contrails (clouds at the planes)");
}

// SampleLevel with the wrap sampler (linear) on the base noise: texel centres at (i + 0.5) / 128
void ModernSky::NoiseAt(float u, float v, float w, float out[4]) const {
    constexpr int n = 128;
    float c[3] = {u * n - 0.5f, v * n - 0.5f, w * n - 0.5f};
    int i0[3];
    float f[3];
    for (int k = 0; k < 3; k++) {
        float fl = std::floor(c[k]);
        f[k] = c[k] - fl;
        i0[k] = int(fl);
    }
    for (int ch = 0; ch < 4; ch++) out[ch] = 0;
    for (int corner = 0; corner < 8; corner++) {
        int x = (i0[0] + (corner & 1)) & (n - 1), y = (i0[1] + ((corner >> 1) & 1)) & (n - 1),
            z = (i0[2] + ((corner >> 2) & 1)) & (n - 1);
        float wgt = ((corner & 1) ? f[0] : 1 - f[0]) * ((corner & 2) ? f[1] : 1 - f[1]) * ((corner & 4) ? f[2] : 1 - f[2]);
        const uint8_t* t = &noise_cpu_[((size_t(z) * n + y) * n + x) * 4];
        for (int ch = 0; ch < 4; ch++) out[ch] += wgt * t[ch] * (1.0f / 255.0f);
    }
}

// CloudWeather and CloudDensity(p, false) of kCloudHlsl, on the CPU: keep the two the same
float ModernSky::DensityAt(const float p[3], const CloudConstants& c) const {
    if (noise_cpu_.empty() || !c.on || c.top <= c.bottom) return -1.0f;
    auto sat = [](float x) { return std::clamp(x, 0.0f, 1.0f); };
    auto smooth = [&](float e0, float e1, float x) {
        float t = sat((x - e0) / (e1 - e0));
        return t * t * (3 - 2 * t);
    };
    auto remap = [](float v, float lo, float hi, float nlo, float nhi) { return nlo + (v - lo) / (hi - lo) * (nhi - nlo); };
    double R = c.planet_radius, dy = double(p[1]) + R;
    float alt = float(std::sqrt(double(p[0]) * p[0] + dy * dy + double(p[2]) * p[2]) - R);
    if (alt <= c.bottom || alt >= c.top) return 0.0f;
    float h = (alt - c.bottom) / (c.top - c.bottom);
    // the weather
    float wu = (p[0] + c.wind_x) * c.weather_scale, wv = (p[2] + c.wind_z) * c.weather_scale;
    float w[4], big[4];
    NoiseAt(wu, 0.37f, wv, w);
    NoiseAt(wu * 0.29f + 0.53f, 0.81f, wv * 0.29f + 0.17f, big);
    float cluster = smooth(0.3f, 0.8f, big[0] * 0.7f + big[1] * 0.3f);
    float field = w[0] * 0.6f + w[1] * 0.4f;
    float cov = smooth(0, 1, sat(field * 1.3f - 0.75f + c.coverage * 1.25f + (cluster - 0.5f) * 0.4f));
    float type = sat((w[2] * 1.6f - 0.25f) * 0.65f + cluster * 0.55f * sat(c.coverage * 2.0f));
    if (cov <= 0.01f) return 0.0f;
    // the shape
    float q[3] = {p[0] + c.wind_x + h * 700.0f * c.shear_x, p[1], p[2] + c.wind_z + h * 700.0f * c.shear_z};
    float nz[4];
    NoiseAt(q[0] * c.base_scale, q[1] * c.base_scale, q[2] * c.base_scale, nz);
    float fbm = nz[1] * 0.625f + nz[2] * 0.25f + nz[3] * 0.125f;
    float top = (0.35f + 0.65f * type) * (0.7f + 0.3f * cov);
    float t = sat(h / std::max(top, 0.05f));
    float bottom = smooth(0.0f, 0.28f - 0.12f * type, t);
    float profile = bottom * (1.0f - smooth(0.48f, 1.0f, t));
    if (profile <= 0) return 0.0f;
    float base = sat(remap(nz[0], fbm - 1.0f, 1.0f, 0.0f, 1.0f)) * profile;
    float d = sat(remap(base, 1.0f - cov, 1.0f, 0.0f, 1.0f)) * cov;
    return d * sat(remap(h, 0.0f, 0.2f, 0.6f, 1.0f));
}

// CPU mirror of MistDensity in the sky overlay, including the drifting noise and land mask.
float ModernSky::MistDensityAt(const float p[3], const CloudConstants& c, float ground, float stand, float edge) const {
    if (noise_cpu_.empty() || !c.on || p[1]-ground < -4.0f) return 0.0f;
    auto sat=[](float x){return std::clamp(x,0.0f,1.0f);};
    const float above=p[1]-ground, night=sat(c.level_horizon[3]);
    stand=sat(stand);
    const float t=sat((stand-0.05f)/0.55f);
    const float thick=std::max(c.mist[5]*(0.6f+0.8f*stand),1.0f);
    const float high=c.mist[3]*t*t*(3-2*t)*std::exp(-std::max(above,0.0f)/thick)*(1+0.25f*night);
    const float valley=c.mist[7]*sat(ground/6.0f)*(1-stand)*std::exp(-std::max(p[1],0.0f)/std::max(c.mist[5]*0.85f,1.0f))*
                       sat(above/6.0f+1)*(1+0.8f*night);
    const float amount=sat(high+valley);
    if (amount<=0.002f) return 0;
    const float q[3]={(p[0]+c.wind_x*0.35f)/380.0f,(p[1]-c.wind_x*0.02f)/380.0f,(p[2]+c.wind_z*0.35f)/380.0f};
    float n[4], n2[4];
    NoiseAt(q[0],q[1],q[2],n);
    NoiseAt(q[0]*3.1f+0.37f,q[1]*3.1f+0.37f,q[2]*3.1f+0.37f,n2);
    const float fbm=n[0]*0.5f+n[1]*0.3f+n2[1]*0.2f;
    return sat((fbm-(1-amount))*1.6f+amount*0.1f)*sat(edge);
}

ID3D12PipelineState* ModernSky::Pipeline(DXGI_FORMAT fmt, Pass pass) {
    auto& pso = psos_[uint32_t(fmt) | uint32_t(pass) << 16];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs_->GetBufferPointer(), vs_->GetBufferSize()};
    ID3DBlob* ps = pass == Pass::March       ? ps_march_.Get()
                   : pass == Pass::Composite ? ps_.Get()
                   : pass == Pass::Env       ? ps_env_.Get()
                                             : ps_overlay_.Get();
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    auto& b = d.BlendState.RenderTarget[0];
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (pass == Pass::Overlay) {
        // target * alpha (the clouds' transmittance) + colour, the target's alpha kept
        b.BlendEnable = TRUE;
        b.SrcBlend = D3D12_BLEND_ONE;
        b.DestBlend = D3D12_BLEND_SRC_ALPHA;
        b.BlendOp = D3D12_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D12_BLEND_ZERO;
        b.DestBlendAlpha = D3D12_BLEND_ONE;
        b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                                  D3D12_COLOR_WRITE_ENABLE_BLUE;
    }
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = fmt;
    if (pass == Pass::March) {
        d.NumRenderTargets = 2;  // and the fog's light
        d.RTVFormats[1] = kHalfFormat;
        d.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    d.SampleDesc.Count = 1;
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) {
        LOGE("modern sky: pipeline for format %u failed", uint32_t(fmt));
        return nullptr;
    }
    return pso.Get();
}

bool ModernSky::EnsureHalf(uint32_t w, uint32_t h) {
    if (half_w_ == w && half_h_ == h) return true;
    // Keep the other cloud resolution when crossing the layer. Rebind the
    // CPU descriptors and invalidate history before sampling at a new size.
    if (half_w_ && half_h_) {
        std::swap(half_, spare_half_);
        std::swap(fog_, spare_fog_);
        std::swap(half_w_, spare_w_);
        std::swap(half_h_, spare_h_);
        have_prev_ = false;
        if (half_w_ == w && half_h_ == h) {
            const auto base = rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr;
            for (uint32_t k = 0; k < 2; ++k)
                dev_->CreateRenderTargetView(half_[k].res.Get(), nullptr, {base + SIZE_T(k) * rtv_inc_});
            dev_->CreateRenderTargetView(fog_.res.Get(), nullptr, {base + 3 * SIZE_T(rtv_inc_)});
            return true;
        }
    }
    half_w_ = half_h_ = 0;
    for (auto& t : half_) {
        if (t.res && release_) release_(std::move(t.res));
        t.res.Reset();
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = kHalfFormat;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (uint32_t k = 0; k < 2; k++) {
        D3D12_CLEAR_VALUE cv{kHalfFormat, {0, 0, 0, 1}};
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv,
                                                 IID_PPV_ARGS(&half_[k].res))))
            return false;
        half_[k].state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(k) * rtv_inc_};
        dev_->CreateRenderTargetView(half_[k].res.Get(), nullptr, rtv);
    }
    if (fog_.res && release_) release_(std::move(fog_.res));
    fog_.res.Reset();
    D3D12_CLEAR_VALUE fcv{kHalfFormat, {0, 0, 0, 1}};
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                             &fcv, IID_PPV_ARGS(&fog_.res))))
        return false;
    fog_.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    dev_->CreateRenderTargetView(fog_.res.Get(), nullptr,
                                 {rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + 3 * SIZE_T(rtv_inc_)});
    half_w_ = w;
    half_h_ = h;
    have_prev_ = false;
    return true;
}

void ModernSky::Draw(ID3D12GraphicsCommandList* cl, uint32_t frame, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt,
                     const Views& views, uint32_t w, uint32_t h, const Params& p, const CloudConstants& cloud) {
    mission_dome_ = false;
    if (!made_ || !w || !h) return;
    ReadNoise(cl, frame);
    // Hysteresis keeps the history targets stable while skimming a cloud edge.
    const double dy = double(p.eye[1]) + cloud.planet_radius;
    const float altitude = float(std::sqrt(double(p.eye[0]) * p.eye[0] + dy * dy + double(p.eye[2]) * p.eye[2])
                                 - cloud.planet_radius);
    const float gap = std::max(cloud.bottom - altitude, altitude - cloud.top);
    near_clouds_ = cloud.on > 0 && cloud.coverage > 0 && gap < (near_clouds_ ? 450.f : 200.f);
    uint32_t divisor = effects_budget::Divisor(app::Get().cloud_divisor);
    if (near_clouds_) divisor = std::max(divisor, 3u);
    uint32_t hw = (w + divisor - 1) / divisor, hh = (h + divisor - 1) / divisor;
    if (!EnsureHalf(hw, hh)) return;
    ID3D12PipelineState* march = Pipeline(kHalfFormat, Pass::March);
    ID3D12PipelineState* comp = Pipeline(fmt, Pass::Composite);
    if (!march || !comp) return;
    Consts& c = c_;
    c = {};
    std::memcpy(c.inv_vp, p.inv_vp, sizeof(c.inv_vp));
    float len = std::sqrt(p.sun[0] * p.sun[0] + p.sun[1] * p.sun[1] + p.sun[2] * p.sun[2]);
    if (!std::isfinite(len) || len <= 0) return;
    // the sun's colour keeps a share of the game's tint: all of it turns Rayleigh's blue to olive
    float lin[3], top = 1e-3f, guestSun = 0, guestAmbient = 0;
    for (int k = 0; k < 3; k++) {
        const float sc = std::isfinite(p.sun_col[k]) ? std::clamp(p.sun_col[k], 0.0f, 1.0f) : 0.0f;
        const float ac = std::isfinite(p.ambient[k]) ? std::clamp(p.ambient[k], 0.0f, 1.0f) : 0.0f;
        top = std::max(top, lin[k] = Linear(sc));
        guestSun = std::max(guestSun, sc);
        guestAmbient = std::max(guestAmbient, ac);
    }
    for (int k = 0; k < 3; k++) {
        c.eye[k] = p.eye[k];
        c.sun[k] = p.sun[k] / len;
        c.sun_col[k] = 0.65f + 0.35f * lin[k] / top;
        c.amb[k] = Linear(std::isfinite(p.ambient[k]) ? p.ambient[k] : 0.0f);
        c.fog[k] = Linear(p.fog[k]);
    }
    c.eye[3] = 1.1f;                          // exposure
    const SkyLightingPolicy light = EvaluateSkyLighting(c.sun[1], guestSun, guestAmbient, cloud.level_horizon[3]);
    c.sun[3] = light.direct;
    c.amb[3] = light.night;
    static float lastNight = -2.0f, lastDirect = -2.0f;
    if (std::abs(lastNight - light.night) > 0.08f || std::abs(lastDirect - light.direct) > 2.0f) {
        LOGR("modern sky lighting: night %.2f, direct %.2f, ambient %.4f, sunY %.2f", light.night, light.direct, light.ambientFloor, c.sun[1]);
        lastNight = light.night; lastDirect = light.direct;
    }
    c.sun_col[3] = std::cos(0.0093f * 1.25f);  // the sun disk, a little larger than the real one
    c.fog[3] = 0.08f + 0.10f * light.night;    // how far above the horizon the fog colour reaches
    // last frame's View x Projection, when last frame drew the sky at this size
    // Never carry a lit cloud into a dark frame or checkerboard a new strike.
    bool prev_ok = have_prev_ && frame == last_frame_ + 1 && !had_lightning_ && p.strikePower == 0;
    had_lightning_ = p.strikePower > 0;
    std::memcpy(c.prev_x, prev_vp_, 16);
    std::memcpy(c.prev_y, prev_vp_ + 4, 16);
    std::memcpy(c.prev_w, prev_vp_ + 12, 16);
    c.misc[0] = float(frame % 1024);
    c.misc[1] = prev_ok ? 1.0f : 0.0f;
    c.misc[2] = 0.3f;  // this frame's share: less ghosting on clouds passing close by
    // faster clouds: half the pixels marched each frame (psmarch), told by the share's sign; each marched pixel then
    // takes more of this frame, as it is marched every other frame
    if (app::Get().fast_clouds) c.misc[2] = -0.45f;
    c.misc[3] = app::Get().modern_fog ? float(app::Get().horizon_haze) / 100.0f : 0.0f;
    std::memcpy(prev_vp_, p.vp, sizeof(prev_vp_));
    have_prev_ = true;
    last_frame_ = frame;

    uint32_t cur = frame & 1, prev = cur ^ 1;
    // the sky dome: a texture loaded since the last frame is uploaded now
    CloudConstants cc = cloud;
    // a new dome texture once the old one has faded out (at once when there is none)
    if (dome_job_.valid() && dome_job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready &&
        (dome_fade_ <= 0 || !dome_tex_)) {
        Picture pic = dome_job_.get();
        if (dome_tex_ && release_) release_(std::move(dome_tex_));
        dome_tex_.Reset();
        if (!pic.mips.empty()) dome_tex_.Attach(Upload(cl, pic));
        dome_name_ = pic.name;  // also when it failed: not tried again every frame
        dome_loading_.clear();
        dome_fade_ = 0;
    }
    if (dome_want_.empty() && dome_fade_ <= 0 && dome_tex_) {
        if (release_) release_(std::move(dome_tex_));
        dome_tex_.Reset();
        dome_name_.clear();
    }
    cc.dome[0] = dome_tex_ ? dome_strength_ * dome_fade_ : 0.0f;
    // Runtime diagnostics, set before launch. No new constants or descriptors.
    static const int sky_debug = [] {
        const char* v = std::getenv("XBE_SKY_DEBUG");
        return v ? std::clamp(std::atoi(v), 0, 7) : 0;
    }();
    // Negative selects the mission palette. Positive values are diagnostic views.
    mission_dome_ = !sky_debug && app::Get().weather == "auto" && dome_tex_ &&
                    dome_name_ == dome_want_ && dome_strength_ >= 1.0f;
    cc.dome[1] = mission_dome_ ? -1.0f : float(sky_debug);
    if (mission_dome_) {
        cc.dome[0] = 1.0f;
        // Invert the display curve so vertex fog and horizon have identical RGB.
        for (int k = 0; k < 3; ++k)
            c.fog[k] = -std::log(std::max(1.0f - c.fog[k], 0.0001f)) / c.eye[3];
    }
    cc.level_horizon[3] = light.night;
    if (sky_debug == 1 || sky_debug == 3) { cc.dome[0] = 0; cc.paint[3] = 0; }
    if (sky_debug == 2 || sky_debug == 3) cc.on = 0;
    if (sky_debug == 2 && dome_tex_) cc.dome[0] = dome_fade_;
    if (sky_debug == 4) cc.cirrus = 0;
    if (sky_debug == 6 || sky_debug == 7) c.misc[3] = 0; // no extra sky haze; world fog unchanged
    if (sky_debug != 0) { c.misc[1] = 0; c.misc[2] = 1; }
    cc.dome[2] = dome_tex_ ? 1.0f : 0.0f;
    cc.dome[3] = 0.0f;  // no star texture: the procedural stars
    if (mist_new_) UploadMist(cl);
    if (mist_tex_) {
        cc.mist[0] = mist_place_[0], cc.mist[1] = mist_place_[1], cc.mist[2] = mist_place_[2];
    } else {
        cc.mist[3] = cc.mist[7] = 0;  // no field yet: no mist
    }
    if (sky_debug == 5 || sky_debug == 7) cc.mist[3] = cc.mist[7] = 0;
    // the frame's light, once here instead of in every pixel
    static_assert(sizeof(CloudConstants) == 160, "SkyLight follows cloud9 in the shaders' cbuffer");
    static_assert(sizeof(SkyLight) == 160);
    static_assert(sizeof(CloudConstants) + sizeof(SkyLight) + sizeof(airflow::Volume) == 928);
    static_assert(sizeof(CloudConstants) + sizeof(SkyLight) + sizeof(airflow::Volume) + sizeof(Params::air_field_rows) <= kCbSlotSize);
    SkyLight sl{};
    {
        const float R = cc.planet_radius, mid = 0.5f * (cc.bottom + cc.top), alto = 0.5f * (cc.top + cc.cirrus_alt);
        const float eye_rel[3] = {c.eye[0], c.eye[1] + R, c.eye[2]};
        const float eye_alt = Len(eye_rel) - R;
        auto ambient = [&](float alt, float out[4]) {
            if (c.sun[3] > 0.001f) SkyUpCpu(R, alt, c.sun, out);
            for (int k = 0; k < 3; k++) {
                out[k] *= c.sun_col[k] * c.sun[3];
                // Low, cool ambient independent of direct solar illumination.
                const float tint = k == 0 ? 0.68f : k == 1 ? 0.82f : 1.0f;
                out[k] += light.ambientFloor * tint;
            }
        };
        ambient(mid, sl.amb_mid);
        sl.amb_mid[3] = cc.on > 0 ? p.storm : 0.0f;
        ambient(cc.cirrus_alt, sl.amb_cirrus);
        ambient(alto, sl.amb_alto);
        ambient(60.0f, sl.amb_low);
        // Pack the emitter into unused ambient alpha channels.
        sl.amb_cirrus[3] = p.strikeX;
        sl.amb_alto[3] = p.strikeZ;
        sl.amb_low[3] = p.strikePower;
        SunTransmittanceCpu(R, cc.bottom, c.sun, sl.str_bot);
        SunTransmittanceCpu(R, cc.top, c.sun, sl.str_top);
        SunTransmittanceCpu(R, cc.cirrus_alt, c.sun, sl.str_cirrus);
        SunTransmittanceCpu(R, alto, c.sun, sl.str_alto);
        SunTransmittanceCpu(R, 60.0f, c.sun, sl.str_low);
        SunTransmittanceCpu(R, eye_alt, c.sun, sl.str_eye);
    }
    std::memcpy(cb_map_ + (frame % kCbSlots) * kCbSlotSize, &cc, sizeof(cc));
    std::memcpy(cb_map_ + (frame % kCbSlots) * kCbSlotSize + sizeof(cc), &sl, sizeof(sl));
    std::memcpy(cb_map_ + (frame % kCbSlots) * kCbSlotSize + sizeof(cc) + sizeof(sl), &p.air, sizeof(p.air));
    // air_flo, air_fhi: the shared air, none without its texture (the overlay reads the same)
    float field_rows[8] = {};
    if (p.air_field) std::memcpy(field_rows, p.air_field_rows, sizeof(field_rows));
    air_field_ = p.air_field;
    std::memcpy(cb_map_ + (frame % kCbSlots) * kCbSlotSize + sizeof(cc) + sizeof(sl) + sizeof(p.air), field_rows,
                sizeof(field_rows));
    D3D12_GPU_VIRTUAL_ADDRESS cb = cb_->GetGPUVirtualAddress() + (frame % kCbSlots) * kCbSlotSize;
    auto view = [&](D3D12_CPU_DESCRIPTOR_HANDLE at, ID3D12Resource* r) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = kHalfFormat;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(r, &v, at);
    };
    // views: noise, noise, last frame's half sky, no depth | noise, noise, this frame's, no depth
    auto at = [&](uint32_t k) { return D3D12_CPU_DESCRIPTOR_HANDLE{views.cpu.ptr + k * SIZE_T(views.inc)}; };
    WriteNoiseViews(at(0), views.inc);
    view(at(2), half_[prev].res.Get());
    NullDepthView(at(3));
    WriteNoiseViews(at(4), views.inc);
    view(at(6), half_[cur].res.Get());
    NullDepthView(at(7));
    DomeViews(at(8), views.inc);
    MistView(at(10));
    NullDepthView(at(11));  // t9: only the overlay reads the fog light; here it is the march's target
    AirFieldView(at(12));
    auto barrier = [&](Half& t, D3D12_RESOURCE_STATES to) {
        if (t.state == to) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t.res.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = t.state;
        b.Transition.StateAfter = to;
        cl->ResourceBarrier(1, &b);
        t.state = to;
    };
    auto pass = [&](ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE target, uint32_t tw, uint32_t th,
                    D3D12_GPU_DESCRIPTOR_HANDLE table) {
        c.size[0] = float(tw);
        c.size[1] = float(th);
        c.size[2] = 1.0f / float(tw);
        c.size[3] = 1.0f / float(th);
        cl->SetPipelineState(pso);
        cl->SetGraphicsRoot32BitConstants(0, kSkyConstants, &c, 0);
        cl->SetGraphicsRootConstantBufferView(1, cb);
        cl->SetGraphicsRootDescriptorTable(2, table);
        cl->SetGraphicsRootDescriptorTable(3, {views.gpu.ptr + 8 * UINT64(views.inc)});
        cl->SetGraphicsRootDescriptorTable(4, {views.gpu.ptr + 12 * UINT64(views.inc)});
        D3D12_CPU_DESCRIPTOR_HANDLE targets[2] = {
            target, {rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + 3 * SIZE_T(rtv_inc_)}};
        cl->OMSetRenderTargets(march_fog_ ? 2 : 1, targets, FALSE, nullptr);
        D3D12_VIEWPORT vp{0, 0, float(tw), float(th), 0, 1};
        D3D12_RECT sc{0, 0, LONG(tw), LONG(th)};
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->DrawInstanced(3, 1, 0, 0);
    };
    timer_.Begin(cl, frame);
    cl->SetGraphicsRootSignature(root_.Get());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // the environment the water reflects
    if (ID3D12PipelineState* env = Pipeline(kHalfFormat, Pass::Env)) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = env_.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cl->ResourceBarrier(1, &b);
        D3D12_CPU_DESCRIPTOR_HANDLE env_rtv{rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + 2 * SIZE_T(rtv_inc_)};
        pass(env, env_rtv, kEnvW, kEnvH, views.gpu);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cl->ResourceBarrier(1, &b);
        env_frame_ = frame;
    }
    barrier(half_[cur], D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE half_rtv{rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(cur) * rtv_inc_};
    barrier(fog_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    march_fog_ = true;
    pass(march, half_rtv, hw, hh, views.gpu);
    march_fog_ = false;
    barrier(half_[cur], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(fog_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    pass(comp, rtv, w, h, {views.gpu.ptr + 4 * UINT64(views.inc)});
    timer_.End(cl);
    cb_now_ = cb;
    cur_ = cur;
    drawn_frame_ = frame;
    drawn_w_ = w;
    drawn_h_ = h;
}

// ---- the sky dome

ModernSky::Picture ModernSky::MakePicture(const std::string& name, const DomeMaker& make) {
    Picture p;
    p.name = name;
    std::vector<uint8_t> px;
    uint32_t w = 0, h = 0;
    if (!make || !make(px, w, h) || w < 4 || h < 4 || px.size() != size_t(w) * h * 4) {
        LOGW("sky dome: %s could not be made", name.c_str());
        return p;
    }
    p.w = w;
    p.h = h;
    p.mips.push_back(std::move(px));
    // the mips, 2 x 2 box filtered
    for (uint32_t w = p.w, h = p.h; w > 1 || h > 1;) {
        uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
        const std::vector<uint8_t>& a = p.mips.back();
        std::vector<uint8_t> b(size_t(nw) * nh * 4);
        for (uint32_t y = 0; y < nh; y++)
            for (uint32_t x = 0; x < nw; x++)
                for (int k = 0; k < 4; k++) {
                    uint32_t x0 = std::min(x * 2, w - 1), x1 = std::min(x * 2 + 1, w - 1);
                    uint32_t y0 = std::min(y * 2, h - 1), y1 = std::min(y * 2 + 1, h - 1);
                    uint32_t s = a[(size_t(y0) * w + x0) * 4 + k] + a[(size_t(y0) * w + x1) * 4 + k] +
                                 a[(size_t(y1) * w + x0) * 4 + k] + a[(size_t(y1) * w + x1) * 4 + k];
                    b[(size_t(y) * nw + x) * 4 + k] = uint8_t((s + 2) / 4);
                }
        p.mips.push_back(std::move(b));
        w = nw;
        h = nh;
    }
    LOGR("sky dome: %s made, %ux%u, %zu mips", name.c_str(), p.w, p.h, p.mips.size());
    return p;
}

ID3D12Resource* ModernSky::Upload(ID3D12GraphicsCommandList* cl, const Picture& p) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = p.w;
    d.Height = p.h;
    d.DepthOrArraySize = 1;
    d.MipLevels = UINT16(p.mips.size());
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> tex, buf;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&tex))))
        return nullptr;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(p.mips.size());
    std::vector<UINT> rows(p.mips.size());
    std::vector<UINT64> row_bytes(p.mips.size());
    UINT64 total = 0;
    dev_->GetCopyableFootprints(&d, 0, UINT(p.mips.size()), 0, fp.data(), rows.data(), row_bytes.data(), &total);
    D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    uint8_t* map = nullptr;
    if (FAILED(dev_->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&buf))) ||
        FAILED(buf->Map(0, nullptr, reinterpret_cast<void**>(&map))))
        return nullptr;
    for (size_t m = 0; m < p.mips.size(); m++) {
        uint32_t mw = std::max(1u, p.w >> m);
        for (UINT r = 0; r < rows[m]; r++)
            std::memcpy(map + fp[m].Offset + size_t(r) * fp[m].Footprint.RowPitch, p.mips[m].data() + size_t(r) * mw * 4,
                        size_t(mw) * 4);
        D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.SubresourceIndex = UINT(m);
        D3D12_TEXTURE_COPY_LOCATION src{buf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        src.PlacedFootprint = fp[m];
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    buf->Unmap(0, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = tex.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    cl->ResourceBarrier(1, &b);
    if (release_) release_(std::move(buf));  // kept until the copy has run
    ID3D12Resource* r = tex.Get();
    tex->AddRef();
    return r;
}

void ModernSky::MistView(D3D12_CPU_DESCRIPTOR_HANDLE at) const {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R32G32_FLOAT;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(mist_tex_.Get(), &v, at);
}

// the pending field into a new texture (the old one released once the GPU is past it)
void ModernSky::UploadMist(ID3D12GraphicsCommandList* cl) {
    mist_new_ = false;
    const MistField& f = mist_pending_;
    constexpr uint32_t N = MistField::kN, pitch = N * 8;  // 2048 bytes a row: a multiple of 256
    if (f.rg.size() != size_t(N) * N * 2) return;
    D3D12_HEAP_PROPERTIES dp{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = N;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32G32_FLOAT;
    td.SampleDesc.Count = 1;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = uint64_t(pitch) * N;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Microsoft::WRL::ComPtr<ID3D12Resource> tex, buf;
    if (FAILED(dev_->CreateCommittedResource(&dp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&tex))) ||
        FAILED(dev_->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&buf))))
        return;
    void* p = nullptr;
    if (FAILED(buf->Map(0, nullptr, &p))) return;
    std::memcpy(p, f.rg.data(), f.rg.size() * sizeof(float));
    buf->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src{buf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32_FLOAT, N, N, 1, pitch};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = tex.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    cl->ResourceBarrier(1, &b);
    if (release_) {
        release_(std::move(buf));
        if (mist_tex_) release_(std::move(mist_tex_));
    }
    mist_tex_ = tex;
    mist_place_[0] = f.x0;
    mist_place_[1] = f.z0;
    mist_place_[2] = 1.0f / (f.cell * float(N));
    mist_pending_ = {};
}

void ModernSky::DomeViews(D3D12_CPU_DESCRIPTOR_HANDLE at, uint32_t inc) const {
    ID3D12Resource* r[2] = {dome_tex_.Get(), star_tex_.Get()};
    for (int k = 0; k < 2; k++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = UINT(-1);
        dev_->CreateShaderResourceView(r[k], &v, D3D12_CPU_DESCRIPTOR_HANDLE{at.ptr + SIZE_T(k) * inc});
    }
}

void ModernSky::Dome(const std::string& name, DomeMaker make, float strength, float dt) {
    dome_strength_ = std::clamp(strength, 0.0f, 1.0f);
    dome_want_ = dome_strength_ > 0 ? name : std::string();
    const float step = std::clamp(dt, 0.0f, 0.25f) / 1.5f;  // a change fades over 1.5 s each way
    if (dome_want_ == dome_name_) {
        dome_fade_ = std::min(1.0f, dome_fade_ + step);
        return;
    }
    // another picture: make it, fade the old one out, then swap
    if (!dome_want_.empty() && dome_loading_ != dome_want_ && !dome_job_.valid()) {
        dome_loading_ = dome_want_;
        std::string n = dome_want_;
        dome_job_ = std::async(std::launch::async, [n, make = std::move(make)] { return MakePicture(n, make); });
    }
    dome_fade_ = std::max(0.0f, dome_fade_ - step);
}

void ModernSky::NullDepthView(D3D12_CPU_DESCRIPTOR_HANDLE at) const {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R32_FLOAT;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(nullptr, &v, at);
}

// t10: the shared air Draw was given (air_field_), a null 3D view without it
void ModernSky::AirFieldView(D3D12_CPU_DESCRIPTOR_HANDLE at) const {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture3D.MipLevels = 1;
    dev_->CreateShaderResourceView(air_field_, &v, at);
}

void ModernSky::Overlay(ID3D12GraphicsCommandList* cl, uint32_t frame, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                        DXGI_FORMAT fmt, const Views& views, uint32_t w, uint32_t h, const float vp[16],
                        const float inv_depth_vp[16], float fog_distance) {
    if (!made_ || drawn_frame_ != frame || w != drawn_w_ || h != drawn_h_) return;
    ID3D12PipelineState* pso = Pipeline(fmt, Pass::Overlay);
    if (!pso) return;
    Consts c = c_;
    // Fog and mist sample the jittered reversed depth target. RayDir uses
    // mid-depth (0.5) which is unchanged by reversing the clip range.
    std::memcpy(c.inv_vp, inv_depth_vp, sizeof(c.inv_vp));
    c.size[0] = float(w);
    c.size[1] = float(h);
    c.size[2] = 1.0f / float(w);
    c.size[3] = 1.0f / float(h);
    // the sun on screen, for the god rays: fading out as it leaves the screen or goes behind the camera
    float sp[3] = {c.eye[0] + c.sun[0] * 1e5f, c.eye[1] + c.sun[1] * 1e5f, c.eye[2] + c.sun[2] * 1e5f};
    float clip[4];
    for (int r = 0; r < 4; r++) clip[r] = vp[r * 4] * sp[0] + vp[r * 4 + 1] * sp[1] + vp[r * 4 + 2] * sp[2] + vp[r * 4 + 3];
    float vis = 0, u = 0.5f, v = 0.5f;
    if (clip[3] > 0) {
        u = clip[0] / clip[3] * 0.5f + 0.5f;
        v = -clip[1] / clip[3] * 0.5f + 0.5f;
        float off = std::max({0.0f, -u, u - 1.0f, -v, v - 1.0f});
        vis = std::clamp(1.0f - off * 2.0f, 0.0f, 1.0f) * std::clamp(c.sun[1] * 8.0f, 0.0f, 1.0f);
    }
    c.prev_x[0] = u;
    c.prev_x[1] = v;
    c.prev_x[2] = vis;
    float night = std::clamp(c.amb[3], 0.0f, 1.0f);
    c.prev_x[3] = 0.35f * (1.0f - 0.45f * night);  // god ray strength
    // the fog: density at sea level so that a level ray over fog_distance keeps 4% (ln 25 = 3.2); its height scale; a
    // thin floor of it everywhere, so that the far land fades even high up
    c.prev_y[0] = fog_distance > 0 ? (3.2f / fog_distance) * (1.0f + 0.45f * night) : 0.0f;
    c.prev_y[1] = 1500.0f - 550.0f * night;
    c.prev_y[2] = fog_distance > 0 ? (0.5f / fog_distance) * (1.0f + 0.55f * night) : 0.0f;
    c.prev_y[3] = fog_distance > 0 ? (1.0f / fog_distance) * (1.0f + 1.15f * night) : 0.0f;  // over the fog's end: its far part
    // prev_w here: the light shafts' strength (the march's reprojection row is not read by this pass)
    c.prev_w[0] = float(app::Get().light_shafts) / 100.0f;
    c.prev_w[1] = fog_distance > 0 ? 1.0f / fog_distance : 0.0f; // far fog closure
    c.prev_w[2] = float(effects_budget::Mist(app::Get().mist_samples));
    c.prev_w[3] = 0.0f;
    auto at = [&](uint32_t k) { return D3D12_CPU_DESCRIPTOR_HANDLE{views.cpu.ptr + k * SIZE_T(views.inc)}; };
    WriteNoiseViews(at(0), views.inc);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = kHalfFormat;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(half_[cur_].res.Get(), &sv, at(2));
    // at(3): the caller's depth view; at(4) to at(6) the sky dome's and the terrain mist's field, at(7)
    // the march's fog light
    DomeViews(at(4), views.inc);
    MistView(at(6));
    dev_->CreateShaderResourceView(fog_.res.Get(), &sv, at(7));
    AirFieldView(at(8));  // the field Draw's constants describe
    timer_overlay_.Begin(cl, frame);
    cl->SetGraphicsRootSignature(root_.Get());
    cl->SetPipelineState(pso);
    cl->SetGraphicsRoot32BitConstants(0, kSkyConstants, &c, 0);
    cl->SetGraphicsRootConstantBufferView(1, cb_now_);
    cl->SetGraphicsRootDescriptorTable(2, views.gpu);
    cl->SetGraphicsRootDescriptorTable(3, {views.gpu.ptr + 4 * UINT64(views.inc)});
    cl->SetGraphicsRootDescriptorTable(4, {views.gpu.ptr + 8 * UINT64(views.inc)});
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vpt{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    cl->RSSetViewports(1, &vpt);
    cl->RSSetScissorRects(1, &sc);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);
    timer_overlay_.End(cl);
}

}  // namespace gpu
