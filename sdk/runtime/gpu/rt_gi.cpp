#include "gpu/effects_budget.h"
#include "gpu/rt_gi.h"
#include "gpu/raster/embedded.h"
#include "gpu/raster/ambient.inc"
#include "gpu/pso_cache.h"

#include <cmath>
#include <cstring>
#include <string>

#include "core/log.h"
#include "app/app.h"
#include <algorithm>
#include "gpu/dxc.h"
#include "gpu/ext.h"

namespace gpu {

using Microsoft::WRL::ComPtr;

namespace {

constexpr DXGI_FORMAT kRawFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;   // bounce rgb, ambient occlusion
constexpr DXGI_FORMAT kMetaFormat = DXGI_FORMAT_R32G32_FLOAT;        // distance from the eye, samples accumulated

// t0 the scene, t1 t2 its positions and indices (root views), b0, t3-t7 a table (each pass its own five; t7 the
// blades' flag)
const char* kGiHlsl = R"(
#ifndef RASTER
RaytracingAccelerationStructure scene : register(t0);
#endif
ByteAddressBuffer positions : register(t1);
ByteAddressBuffer indices : register(t2);
Texture2D<float4> ta : register(t3);
Texture2D<float> tdepth : register(t4);
Texture2D<float4> tb : register(t5);
Texture2D<float4> tc : register(t6);
Texture2D<float4> tgrass : register(t7);
cbuffer G : register(b0) {
    row_major float4x4 inv_vp;
    row_major float4x4 vp;
    row_major float4x4 prev_vp;
    float4 sun;       // xyz toward the sun, w the colour factor in RT shadow (1: none)
    float4 sun_col;   // rgb, w gi range
    float4 amb;       // rgb, w ao radius
    float4 eye;       // xyz, w frame
    float4 prev_eye;  // xyz, w 1 when the history is valid
    float4 size;      // half w h, full w h
    float4 misc;      // ao strength, gi strength, samples kept, divisor
    float4 options; // bent normals, SSILVB, probe lighting, reserved
};
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 WorldAt(float2 px, float d) {
    float2 ndc = float2(px.x / size.z * 2 - 1, 1 - px.y / size.w * 2);
    float4 h = mul(inv_vp, float4(ndc, d, 1));
    return h.xyz / h.w;
}
int2 FullMax() { return int2(size.zw) - 1; }
int2 HalfMax() { return int2(size.xy) - 1; }
float DepthAt(int2 p) { return tdepth.Load(int3(clamp(p, 0, FullMax()), 0)); }
float3 PosAt(int2 p) {
    float d = DepthAt(p);
    return d > 0 ? WorldAt(float2(p) + 0.5, d) : eye.xyz + 1e7;
}
// the normal from the nearer of each pair of neighbours (no smearing across edges), facing the eye
float3 NormalAt(int2 p, float3 c) {
    float3 l = PosAt(p + int2(-1, 0)), r = PosAt(p + int2(1, 0));
    float3 u = PosAt(p + int2(0, -1)), dn = PosAt(p + int2(0, 1));
    float3 dx = length(r - c) < length(c - l) ? r - c : c - l;
    float3 dy = length(dn - c) < length(c - u) ? dn - c : c - u;
    float3 n = cross(dy, dx);
    n = dot(n, n) > 1e-14 ? normalize(n) : float3(0, 1, 0);
    return dot(n, eye.xyz - c) < 0 ? -n : n;
}
// the tall grass and moss (the blades' flag: rgb the ground's normal at the clump, a coverage). A blade, and the
// ground between blades, faces the way the ground does: the normal the depth gives among blades a pixel or two wide
// turns with the view, tilts the ground between them (its rays into the terrain: dark occlusion, spread onto the
// blades by the upsample, darker the farther as the grass thickens on screen) and the blades brightened and dimmed
// as the camera moved. w how much (0: not grass). A pixel next to a blade takes that blade's ground when it lies
// near it in depth (not a wall or a plane behind the grass)
float4 GroundNormal(int2 p, float3 c) {
    float4 g = tgrass.Load(int3(clamp(p, 0, FullMax()), 0));
    if (g.a > 0.5) return float4(normalize(g.rgb * 2 - 1), 1);
    float best = g.a;
    float3 n = g.rgb;
    int2 at = p;
    static const int2 kAround[12] = {int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),int2(2,0),int2(-2,0),int2(0,2),
                                     int2(0,-2),int2(2,2),int2(-2,2),int2(2,-2),int2(-2,-2)};
    [unroll] for (int k = 0; k < 12; k++) {
        int2 q = clamp(p + kAround[k], 0, FullMax());
        float4 h = tgrass.Load(int3(q, 0));
        if (h.a > best) { best = h.a; n = h.rgb; at = q; }
    }
    if (best < 0.02) return 0;
    if (any(at != p)) {
        float3 b = PosAt(at);
        float dc = length(c - eye.xyz), db = length(b - eye.xyz);
        if (!(abs(dc - db) < max(1.5, 0.04 * dc))) return 0;
    }
    return float4(normalize(n * 2 - 1), saturate(best * 2));
}
// the ground beside a blade takes the clump's normal only where it roughly agrees with its own: the clump's is a
// smoother one (from metres around at a distance), and given to a rock's facet it aimed the occlusion's rays into
// the rock (dark patches wherever the moss grew)
float3 SurfaceNormal(int2 p, float3 c) {
    float4 g = GroundNormal(p, c);
    if (g.w >= 1 && tgrass.Load(int3(clamp(p, 0, FullMax()), 0)).a > 0.5) return g.xyz;
    float3 n = NormalAt(p, c);
    float agree = saturate((dot(n, g.xyz) - 0.5) / 0.3);
    return g.w > 0 && agree > 0 ? normalize(lerp(n, g.xyz, g.w * agree)) : n;
}
// a blade stands a little into its ground (the root's sink, the glue's error at a distance): its rays start above
// it, or they began inside the rock and read it as wholly occluded
float BladeLift(int2 p, float3 c) {
    float a = tgrass.Load(int3(clamp(p, 0, FullMax()), 0)).a;
    if (a <= 0.5) return 0;
    float pixel = length(WorldAt(float2(p) + float2(1.5, 0.5), tdepth.Load(int3(p, 0))) - c);
    return max(0.1, pixel * 2.0);
}
// Match the sun-shadow pass's world-coordinate precision offset; the AO
// minimum stays slightly larger for reconstructed depth normals.
float ReceiverBias(float3 world) {
    float magnitude = max(max(abs(world.x), abs(world.y)), abs(world.z));
    return max(0.05, magnitude * (8.0 * 1.192092896e-7));
}
float3 Lin(float3 c) { return pow(max(c, 0), 2.2); }
uint Hash(uint x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
// interleaved gradient noise stepped each frame, and a hashed second dimension
float2 Noise(uint2 p, uint f) {
    float ign = frac(52.9829189 * frac(dot(float2(p) + float(f % 64u) * 5.588238, float2(0.06711056, 0.00583715))));
    float h = float(Hash(p.x * 1973u + p.y * 9277u + f * 26699u) & 0xFFFFu) / 65536.0;
    return float2(ign, frac(h + float(f) * 0.7548776662));
}
float3 CosDir(float3 n, float2 u) {
    float r = sqrt(u.x), phi = 6.2831853 * u.y;
    float3 t = abs(n.y) < 0.999 ? normalize(cross(float3(0, 1, 0), n)) : float3(1, 0, 0);
    float3 b = cross(n, t);
    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(saturate(1 - u.x)));
}
float3 Vertex(uint i) { return asfloat(positions.Load3(i * 12)); }
#ifndef RASTER
bool Blocked(float3 o, float3 d) {
    RayDesc r;
    r.Origin = o;
    r.Direction = d;
    r.TMin = 0;
    r.TMax = 1e5;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES |
             RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(scene, 0, 0x01, r);
    q.Proceed();
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}
#endif
// the game's sea (flat at 0): the modern water and its reflections light it
bool Sea(float3 p, float3 n) { return abs(p.y) < 1.5 && n.y > 0.8; }

#ifdef RASTER
SamplerState pointClamp : register(s0);
#include "ambient.hlsli"
#endif
// 1: half resolution, one hemisphere ray a pixel -> raw (bounce rgb, occlusion). ta the colour copy
float4 trace(O i) : SV_Target {
    int2 hp = int2(i.p.xy);
    int2 p = min(hp * int(misc.w), FullMax());
    float d = tdepth.Load(int3(p, 0));
    if (d <= 0) return float4(0, 0, 0, 1);
    float3 P = WorldAt(float2(p) + 0.5, d);
    if (!all(isfinite(P))) return float4(0, 0, 0, 1);
    float3 N = SurfaceNormal(p, P);
    if (Sea(P, N)) return float4(0, 0, 0, 1);
#ifdef RASTER
    // Four azimuths, each with 24 elevation sectors. Near samples claim
    // sectors first, so hidden surfaces never contribute a second bounce.
    float dist = length(P-eye.xyz);
    float radius = amb.w + dist*0.012;
    float pixel = max(0.001,length(WorldAt(float2(p)+float2(1.5,0.5),d)-P));
    float reach = clamp(radius*1.8/pixel,4,80);
    float2 rnd = Noise(uint2(hp),misc.z>1 ? uint(eye.w)%8 : 0);
    float angle = 1.5707963*rnd.x;
    float2 axis = float2(cos(angle),sin(angle));
    float4 aoTerm=float4(N,1);
    if(misc.x>0 || (misc.y>0 && options.x>0)) aoTerm=ambientAt(p,N,radius,rnd);
    float3 bent=options.x>0 ? aoTerm.xyz : N;
    float occ=1-aoTerm.w;
    float3 bounce = 0;
    [loop] for (int a=0;a<4 && misc.y>0 && options.y>0;a++) {
        uint mask = 0;
        [loop] for (int j=0;j<5;j++) {
            float u = (j+0.5+0.5*rnd.y)*0.2;
            int2 q = p+int2(round(axis*(1+reach*u*u)));
            if (any(q<0) || any(q>FullMax())) break;
            float z = DepthAt(q);
            if (z<=0) continue;
            float3 delta = WorldAt(float2(q)+0.5,z)-P;
            float len = length(delta);
            if (!(len>0.001 && len<radius*2)) continue;
            float up = saturate(dot(N,delta)/len-0.055);
            if (up<=0) continue;
            // Uniform sin^2 elevation bins approximate cosine-weighted solid angle.
            float back = saturate(up-(0.35*radius+pixel)/len);
            uint hi = uint(round(24*up*up)), lo = uint(round(24*back*back));
            uint bits = ((1u<<hi)-1u) ^ ((1u<<lo)-1u);
            float area = countbits(bits & ~mask)/96.0;
            mask |= bits;

            if (area>0 && misc.y>0)
                bounce += area*(1-smoothstep(0.3*radius,2*radius,len))*Lin(ta.Load(int3(q,0)).rgb);
        }
        axis = float2(-axis.y,axis.x);
    }
    // Integrate one cosine-weighted sky direction each frame through
    // the same history filter as the local indirect light.
    if (misc.y>0 && sun_col.w>0 && dot(bent,bent)>1e-5) {
        float3 skyDir = CosDir(normalize(bent),rnd.yx);
        if (skyDir.y>0.01) {
            uint sw,sh;
            tb.GetDimensions(sw,sh);
            float2 uv = float2(atan2(skyDir.z,skyDir.x)*0.15915494+0.5,acos(saturate(skyDir.y))*0.31830989);
            float3 sky = max(0,tb.Load(int3(min(uint2(uv*float2(sw,sh)),uint2(sw-1,sh-1)),0)).rgb);
            bounce += 0.075*(sky/(1+sky))*saturate(1-occ)*smoothstep(0,0.15,skyDir.y);
        }
    }
    if(misc.y>0 && options.z>0) bounce+=0.18*probeLight(P,bent)*aoTerm.w;
    return float4(bounce,aoTerm.w);
#else
    float3 R = CosDir(N, Noise(uint2(hp), uint(eye.w)));
    RayDesc r;
    r.Origin = P + N * max(ReceiverBias(P), BladeLift(p, P));
    r.Direction = R;
    r.TMin = 0.02;
    r.TMax = sun_col.w;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(scene, 0, 0x01, r);
    q.Proceed();
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return float4(0, 0, 0, 1);
    float t = q.CommittedRayT();
    float radius = amb.w;
    // Preserve close contacts. The old squared falloff left only one
    // quarter of the occlusion halfway through the search radius.
    float ao = smoothstep(0.0, radius, t);
    if (misc.y <= 0) return float4(0,0,0,ao);
    float3 h = r.Origin + R * t;
    uint3 ix = indices.Load3((q.CommittedPrimitiveIndex() + q.CommittedInstanceID()) * 12);
    float3 va = Vertex(ix.x), vb = Vertex(ix.y), vc = Vertex(ix.z);
    float3 n = cross(vb - va, vc - va);
    n = dot(n, n) > 0 ? normalize(n) : float3(0, 1, 0);
    if (dot(n, R) > 0) n = -n;
    float3 L = 0;
    bool found = false;
    float4 c = mul(vp, float4(h, 1));
    if (c.w > 0) {
        float2 uv = float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);
        if (all(uv > 0) && all(uv < 1)) {
            int2 sp = int2(uv * size.zw);
            float sd = tdepth.Load(int3(sp, 0));
            float hd = length(h - eye.xyz);
            if (sd > 0 && length(WorldAt(float2(sp) + 0.5, sd) - h) < 0.4 + 0.01 * t + hd * 0.004) {
                L = Lin(ta.Load(int3(sp, 0)).rgb);
                found = true;
            }
        }
    }
    if (!found) {
        float ndl = saturate(dot(n, sun.xyz));
        if (ndl > 0 && Blocked(h + n * 0.3, sun.xyz)) ndl = 0;
        L = 0.3 * (sun_col.rgb * ndl + amb.rgb);
    }
    // no hard edge at the end of the ray
    L *= 1 - smoothstep(0.6 * r.TMax, r.TMax, t);
    return float4(L, ao);
#endif
}

// 2: half resolution, accumulation -> hist (rgb, ao), meta (distance, samples). ta raw, tb hist, tc meta (last frame)
struct T { float4 h : SV_Target0; float2 m : SV_Target1; };
float DistAtHalf(int2 q) {
    int2 fp = min(q * int(misc.w), FullMax());
    float qd = DepthAt(fp);
    return qd > 0 ? length(WorldAt(float2(fp) + 0.5, qd) - eye.xyz) : -1;
}
T temporal(O i) {
    int2 hp = int2(i.p.xy);
    int2 p = min(hp * int(misc.w), FullMax());
    float d = tdepth.Load(int3(p, 0));
    T o;
    if (d <= 0) {
        o.h = float4(0, 0, 0, 1);
        o.m = float2(-1, 0);
        return o;
    }
    float3 P = WorldAt(float2(p) + 0.5, d);
    float dist = length(P - eye.xyz);
    float tol = 0.03 * dist + 0.1;
    float4 sum = 0;
    float ws = 0;
    [unroll] for (int y = -1; y <= 1; y++) {
        [unroll] for (int x = -1; x <= 1; x++) {
            int2 q = clamp(hp + int2(x, y), 0, HalfMax());
            float qd = DistAtHalf(q);
            if (qd < 0) continue;
            float w = saturate(1 - abs(qd - dist) / tol) * (x == 0 && y == 0 ? 2.0 : 1.0);
            sum += ta.Load(int3(q, 0)) * w;
            ws += w;
        }
    }
    float4 cur = ws > 0 ? sum / ws : ta.Load(int3(hp, 0));
    float4 hist = cur;
    float count = 0;
    if (prev_eye.w > 0) {
        float4 c = mul(prev_vp, float4(P, 1));
        if (c.w > 0) {
            float2 uv = float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);
            // Trace samples full-resolution pixels hp * divisor, centred
            // at hp * divisor + 0.5. Invert that mapping even for odd sizes.
            float2 hpp = (uv * size.zw - 0.5) / misc.w;
            int2 b = int2(floor(hpp));
            float2 f = hpp - float2(b);
            float pd = length(P - prev_eye.xyz);
            float4 acc = 0;
            float wacc = 0, cacc = 0;
            [unroll] for (int j = 0; j < 4; j++) {
                int2 o2 = int2(j & 1, j >> 1);
                int2 q = b + o2;
                if (any(q < 0) || any(q > HalfMax())) continue;
                float2 m = tc.Load(int3(q, 0)).xy;
                float bw = (o2.x ? f.x : 1 - f.x) * (o2.y ? f.y : 1 - f.y);
                float w = abs(m.x - pd) < 0.03 * pd + 0.15 ? bw : 0;
                acc += tb.Load(int3(q, 0)) * w;
                cacc += m.y * w;
                wacc += w;
            }
            if (wacc > 0.05) {
                hist = acc / wacc;
                count = cacc / wacc;
            }
        }
    }
    count = min(count + 1, misc.z);
    o.h = lerp(hist, cur, 1.0 / count);
    o.m = float2(dist, count);
    return o;
}

// 3: full resolution -> the colour target. ta the colour copy, tb hist, tc meta (this frame)
float4 composite(O i) : SV_Target {
    int2 p = int2(i.p.xy);
    float d = tdepth.Load(int3(p, 0));
    if (d <= 0) discard;
    float3 P = WorldAt(float2(p) + 0.5, d);
    float dist = length(P - eye.xyz);
    if (!all(isfinite(P))) discard;
    float3 N = SurfaceNormal(p, P);
    float2 hc = float2(p) / misc.w;
    int2 b = int2(floor(hc)) - 1;
    float tol = 0.03 * dist + 0.1;
    float4 acc = 0;
    float ws = 0;
    [unroll] for (int y = 0; y < 4; y++) {
        [unroll] for (int x = 0; x < 4; x++) {
            int2 q = clamp(b + int2(x, y), 0, HalfMax());
            float2 m = tc.Load(int3(q, 0)).xy;
            if (m.x < 0) continue;
            float2 off = float2(q) - hc;
            float w = exp(-dot(off, off) * 0.6) * saturate(1 - abs(m.x - dist) / tol) * (0.25 + saturate(m.y / 8));
            acc += tb.Load(int3(q, 0)) * w;
            ws += w;
        }
    }
    if (ws < 1e-4) discard;
    float4 g = acc / ws;
    float3 lin = Lin(ta.Load(int3(p, 0)).rgb);
    float3 S = sun_col.rgb, A = amb.rgb;
    if (dot(S + A, 1) < 0.03) {
        S = 0.8;
        A = 0.35;
    }
    float ndl = saturate(dot(N, sun.xyz));
    // lin already includes filtered sun visibility. Re-tracing a binary
    // centre ray here reintroduces per-face shadow edges into the bounce.
    float3 E = A + S * ndl;
    float3 albedo = saturate(lin / max(E, 0.04));
    float ao = lerp(1, saturate(g.a), saturate(misc.x));
    ao = pow(ao, 1 + max(misc.x - 1, 0));  // past 100%: a stronger curve
    // the bounce, bounded: the game's own lighting (its ambient, the light cubes indoors) already holds most of the
    // bounce, and where its sun and ambient constants are not the light (the hangar) the albedo estimate reads 1
    // everywhere; unbounded, a closed room's light was added again in full and clipped every bright texture flat.
    // At most half the pixel's own light more, at 100%, so the texture's detail is always kept
    float3 bounce = min(albedo * g.rgb * misc.y, lin * 0.5 * misc.y);
    // Guest ambient constants can be zero even on bright lightmapped
    // terrain. Apply visibility to the incoming diffuse light instead of
    // subtracting c6. Preserve a direct-light floor on sunlit surfaces.
    float diffuse = lerp(0.88, 0.55, ndl);
    float3 outc = lin * (1 - diffuse * (1 - ao)) + bounce * ao;
    outc = max(outc, lin * 0.2);
    return float4(pow(max(outc, 0), 1 / 2.2), 1);
}
)";

struct Constants {
    float inv_vp[16], vp[16], prev_vp[16];
    float sun[4], sun_col[4], amb[4], eye[4], prev_eye[4], size[4], misc[4], options[4];
};
static_assert(sizeof(Constants) <= 512, "constants");

}  // namespace

bool RtGi::Init(ID3D12Device* dev, ID3D12CommandQueue* queue, const DeviceCaps& caps, ReleaseFn release) {
    const bool raster = app::Get().raster_lighting;
    std::string source = std::string(raster ? "#define RASTER 1\n" : "") + kGiHlsl;
    if ((!raster && !caps.RayQuery()) || !dxc::Available()) return false;
    dev_ = dev;
    release_ = std::move(release);
    std::string err;
    vs_.Attach(raster ? RasterBlob(ambient_vs) : dxc::Compile(source.c_str(), "vs", "vs_6_5", err));
    if (!vs_) {
        LOGE("rt gi: shader compile failed: %s", err.c_str());
        return false;
    }
    if (raster) {
        ps_[0].Attach(RasterBlob(ambient_trace));
        ps_[1].Attach(RasterBlob(ambient_temporal));
        ps_[2].Attach(RasterBlob(ambient_composite));
        ps_[3].Attach(RasterBlob(ambient_updateProbes));
        for (auto& shader : ps_) if (!shader) return false;
    } else {
    const char* entries[3] = {"trace", "temporal", "composite"};
    for (int k = 0; k < 3; k++) {
        ps_[k].Attach(dxc::Compile(source.c_str(), entries[k], raster ? "ps_6_0" : "ps_6_5", err));
        if (!ps_[k]) {
            LOGE("rt gi: %s shader compile failed: %s", entries[k], err.c_str());
            return false;
        }
    }
    }
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 3, 0, 0};
    D3D12_ROOT_PARAMETER params[5] = {};
    for (int k = 0; k < 3; k++) {
        params[k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[k].Descriptor = {UINT(k), 0};
        params[k].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[3].Descriptor = {0, 0};
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable = {1, &srv};
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC point{};
    point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    point.MaxLOD = D3D12_FLOAT32_MAX;
    point.MaxAnisotropy = 1;
    point.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    point.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC d{5, params, 1, &point, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> rs, rerr;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rerr)) ||
        FAILED(dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&root_)))) {
        LOGE("rt gi: root signature failed");
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 7, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)))) return false;
    rtv_inc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = uint64_t(kSlots) * kCbSize;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&cb_))) ||
        FAILED(cb_->Map(0, nullptr, reinterpret_cast<void**>(&cb_map_))))
        return false;
    timer_.Init(dev_.Get(), queue);
    return true;
}

void RtGi::To(ID3D12GraphicsCommandList* cl, Tex& t, D3D12_RESOURCE_STATES s) {
    if (t.state == s || !t.res) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = t.res.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = t.state;
    b.Transition.StateAfter = s;
    cl->ResourceBarrier(1, &b);
    t.state = s;
}

bool RtGi::MakeTex(Tex& t, DXGI_FORMAT fmt, uint32_t w, uint32_t h, bool rt) {
    if (t.res) {
        if (release_) release_(std::move(t.res));
        t.res.Reset();
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Flags = rt ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
    t.state = rt ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = fmt;
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t.state, rt ? &cv : nullptr,
                                                   IID_PPV_ARGS(&t.res)));
}

bool RtGi::Ensure(uint32_t w, uint32_t h, uint32_t divisor) {
    if (w == w_ && h == h_ && divisor_ == divisor && raw_.res) return true;
    w_ = h_ = 0;
    have_history_ = false;
    const uint32_t hw = (w + divisor - 1) / divisor, hh = (h + divisor - 1) / divisor;
    Tex* rts[5] = {&raw_, &hist_[0], &hist_[1], &meta_[0], &meta_[1]};
    const DXGI_FORMAT fmts[5] = {kRawFormat, kRawFormat, kRawFormat, kMetaFormat, kMetaFormat};
    for (int k = 0; k < 5; k++) {
        if (!MakeTex(*rts[k], fmts[k], hw, hh, true)) return false;
        D3D12_CPU_DESCRIPTOR_HANDLE r = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        r.ptr += SIZE_T(k) * rtv_inc_;
        dev_->CreateRenderTargetView(rts[k]->res.Get(), nullptr, r);
    }
    if (ps_[3]) for (int k=0;k<2;k++) {
        if (!MakeTex(probes_[k],kRawFormat,512,32,true)) return false;
        auto handle=rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr+=SIZE_T(5+k)*rtv_inc_;
        dev_->CreateRenderTargetView(probes_[k].res.Get(),nullptr,handle);
    }
    w_ = w;
    h_ = h;
    divisor_ = divisor;
    return true;
}

void RtGi::CopyColor(ID3D12GraphicsCommandList* cl, ID3D12Resource* colour) {
    have_colour_ = false;
    if (!colour || !root_) return;
    D3D12_RESOURCE_DESC d = colour->GetDesc();
    if (colour_.res) {
        D3D12_RESOURCE_DESC have = colour_.res->GetDesc();
        if (have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) {
            if (release_) release_(std::move(colour_.res));
            colour_.res.Reset();
        }
    }
    if (!colour_.res) {
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        colour_.state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, colour_.state, nullptr,
                                                 IID_PPV_ARGS(&colour_.res))))
            return;
    }
    To(cl, colour_, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(colour_.res.Get(), colour);
    To(cl, colour_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    have_colour_ = true;
}

ID3D12PipelineState* RtGi::Pipeline(int pass, DXGI_FORMAT fmt) {
    const uint32_t key = uint32_t(pass) << 16 | (pass == 2 ? uint32_t(fmt) : 0u);
    auto& pso = psos_[key];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs_->GetBufferPointer(), vs_->GetBufferSize()};
    d.PS = {ps_[pass]->GetBufferPointer(), ps_[pass]->GetBufferSize()};
    for (int k = 0; k < 2; k++) d.BlendState.RenderTarget[k].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (pass == 2)  // the colour target keeps its alpha
        d.BlendState.RenderTarget[0].RenderTargetWriteMask =
            D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.SampleDesc.Count = 1;
    if (pass == 0 || pass == 3) {
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = kRawFormat;
    } else if (pass == 1) {
        d.NumRenderTargets = 2;
        d.RTVFormats[0] = kRawFormat;
        d.RTVFormats[1] = kMetaFormat;
    } else {
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = fmt;
    }
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) {
        LOGE("rt gi: pipeline %d for format %u failed", pass, uint32_t(fmt));
        pso.Reset();
        return nullptr;
    }
    return pso.Get();
}

void RtGi::Apply(ID3D12GraphicsCommandList* cl, uint64_t frame, const Views& views, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                 DXGI_FORMAT fmt, ID3D12Resource* depth, uint32_t w, uint32_t h, D3D12_GPU_VIRTUAL_ADDRESS tlas,
                 D3D12_GPU_VIRTUAL_ADDRESS positions, D3D12_GPU_VIRTUAL_ADDRESS indices, const Params& p) {
    if (!root_ || !have_colour_ || !depth || !w || !h) return;
    D3D12_RESOURCE_DESC cd = colour_.res->GetDesc();
    if (cd.Width != w || cd.Height != h) return;
    const uint32_t divisor = effects_budget::Divisor(app::Get().rt_light_divisor);
    if (!Ensure(w, h, divisor)) return;
    ID3D12PipelineState* pso[3] = {Pipeline(0, fmt), Pipeline(1, fmt), Pipeline(2, fmt)};
    const auto& settings=app::Get();
    const bool probes=ps_[3] && p.gi>0 && settings.raster_probes;
    auto* probePass = probes ? Pipeline(3,fmt) : nullptr;
    if (probes && !probePass) return;
    const uint32_t mask = settings.raster_bent_normals | (settings.raster_ssilvb<<1) |
        (probes<<2) | (settings.raster_sky_ibl<<3) | (settings.raster_hiz<<4) |
        (settings.raster_temporal<<5) | ((p.ao>0)<<6) | ((p.gi>0)<<7);
    const bool optionsChanged = mask!=last_options_;
    if (optionsChanged) have_history_=false;
    last_options_=mask;
    if (!pso[0] || !pso[1] || !pso[2]) return;
    const bool history = have_history_ && frame == last_frame_ + 1;
    const int prev = cur_, cur = cur_ ^ 1;
    const uint32_t hw = (w + divisor - 1) / divisor, hh = (h + divisor - 1) / divisor;

    Constants c{};
    std::memcpy(c.inv_vp, p.inv_vp, sizeof(c.inv_vp));
    std::memcpy(c.vp, p.vp, sizeof(c.vp));
    std::memcpy(c.prev_vp, history ? prev_vp_ : p.vp, sizeof(c.prev_vp));
    float len = std::sqrt(p.sun[0] * p.sun[0] + p.sun[1] * p.sun[1] + p.sun[2] * p.sun[2]);
    if (len < 1e-6f) len = 1;
    for (int k = 0; k < 3; k++) {
        c.sun[k] = p.sun[k] / len;
        c.sun_col[k] = p.sun_col[k];
        c.amb[k] = p.ambient[k];
        c.eye[k] = p.eye[k];
        c.prev_eye[k] = history ? prev_eye_[k] : p.eye[k];
    }
    c.sun[3] = p.shadow;
    c.sun_col[3] = tlas ? p.gi_range : (p.sky ? 1.0f : 0.0f);
    c.amb[3] = p.ao_radius;
    c.eye[3] = float(frame % 1024);
    c.prev_eye[3] = history ? 1.0f : 0.0f;
    c.size[0] = float(hw);
    c.size[1] = float(hh);
    c.size[2] = float(w);
    c.size[3] = float(h);
    c.misc[0] = p.ao;
    c.misc[1] = p.gi;
    c.misc[3] = float(divisor);
    c.options[0]=settings.raster_bent_normals;
    c.options[1]=settings.raster_ssilvb;
    c.options[2]=probes;
    c.misc[2] = tlas || settings.raster_temporal ? 16 : 1;  // samples kept: about a quarter second at 60 fps
    cb_slot_ = (cb_slot_ + 1) % kSlots;
    std::memcpy(cb_map_ + size_t(cb_slot_) * kCbSize, &c, sizeof(c));
    const D3D12_GPU_VIRTUAL_ADDRESS cb = cb_->GetGPUVirtualAddress() + uint64_t(cb_slot_) * kCbSize;

    // each pass its own t3-t7 (5 views: trace 0, temporal 5, composite 10, probes 15)
    auto cpu = [&](uint32_t k) { return D3D12_CPU_DESCRIPTOR_HANDLE{views.cpu.ptr + SIZE_T(k) * views.inc}; };
    auto gpu = [&](uint32_t k) { return D3D12_GPU_DESCRIPTOR_HANDLE{views.gpu.ptr + UINT64(k) * views.inc}; };
    auto view = [&](ID3D12Resource* r, DXGI_FORMAT f, uint32_t k) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = r == depth ? depth->GetDesc().MipLevels : 1;
        v.Format = f;
        dev_->CreateShaderResourceView(r, &v, cpu(k));
    };
    const DXGI_FORMAT df = depth->GetDesc().Format==DXGI_FORMAT_R32_FLOAT ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    // t7 of each pass: the blades' flag (a null view reads 0)
    for (uint32_t k = 4; k < kViews; k += 5) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dev_->CreateShaderResourceView(p.grass, &v, cpu(k));
    }
    // trace: colour, depth (t5 t6 not read)
    view(colour_.res.Get(), cd.Format, 0);
    view(depth, df, 1);
    if (p.sky) view(p.sky, p.sky->GetDesc().Format, 2);
    else view(hist_[prev].res.Get(), kRawFormat, 2);
    if (probePass) {
        view(probes_[cur].res.Get(),kRawFormat,3);
        view(colour_.res.Get(),cd.Format,15);
        view(depth,df,16);
        view(hist_[prev].res.Get(),kRawFormat,17);
        view(probes_[prev].res.Get(),kRawFormat,18);
    } else view(meta_[prev].res.Get(), kMetaFormat, 3);
    // temporal: raw, depth, last frame's hist and meta
    view(raw_.res.Get(), kRawFormat, 5);
    view(depth, df, 6);
    view(hist_[prev].res.Get(), kRawFormat, 7);
    view(meta_[prev].res.Get(), kMetaFormat, 8);
    // composite: colour, depth, this frame's hist and meta
    view(colour_.res.Get(), cd.Format, 10);
    view(depth, df, 11);
    view(hist_[cur].res.Get(), kRawFormat, 12);
    view(meta_[cur].res.Get(), kMetaFormat, 13);

    auto rtvAt = [&](uint32_t k) {
        D3D12_CPU_DESCRIPTOR_HANDLE r = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        r.ptr += SIZE_T(k) * rtv_inc_;
        return r;
    };
    auto viewport = [&](uint32_t vw, uint32_t vh) {
        D3D12_VIEWPORT vpt{0, 0, float(vw), float(vh), 0, 1};
        D3D12_RECT sc{0, 0, LONG(vw), LONG(vh)};
        cl->RSSetViewports(1, &vpt);
        cl->RSSetScissorRects(1, &sc);
    };

    timer_.Begin(cl, uint32_t(frame));
    cl->SetGraphicsRootSignature(root_.Get());
    if (tlas) {
        cl->SetGraphicsRootShaderResourceView(0, tlas);
    cl->SetGraphicsRootShaderResourceView(1, positions);
    cl->SetGraphicsRootShaderResourceView(2, indices);
    }
    cl->SetGraphicsRootConstantBufferView(3, cb);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // 1 trace
    To(cl, hist_[prev], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    To(cl, meta_[prev], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (probePass) {
        To(cl,probes_[prev],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        To(cl,probes_[cur],D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto target=rtvAt(5+cur);
        cl->OMSetRenderTargets(1,&target,FALSE,nullptr);
        viewport(512,32);
        cl->SetPipelineState(probePass);
        cl->SetGraphicsRootDescriptorTable(4,gpu(15));
        cl->DrawInstanced(3,1,0,0);
        To(cl,probes_[cur],D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    To(cl, raw_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE raw_rtv = rtvAt(0);
    cl->OMSetRenderTargets(1, &raw_rtv, FALSE, nullptr);
    viewport(hw, hh);
    cl->SetPipelineState(pso[0]);
    cl->SetGraphicsRootDescriptorTable(4, gpu(0));
    cl->DrawInstanced(3, 1, 0, 0);

    // 2 temporal
    To(cl, raw_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    To(cl, hist_[cur], D3D12_RESOURCE_STATE_RENDER_TARGET);
    To(cl, meta_[cur], D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE mrt[2] = {rtvAt(1 + uint32_t(cur)), rtvAt(3 + uint32_t(cur))};
    cl->OMSetRenderTargets(2, mrt, FALSE, nullptr);
    cl->SetPipelineState(pso[1]);
    cl->SetGraphicsRootDescriptorTable(4, gpu(5));
    cl->DrawInstanced(3, 1, 0, 0);

    // 3 composite
    To(cl, hist_[cur], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    To(cl, meta_[cur], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    viewport(w, h);
    cl->SetPipelineState(pso[2]);
    cl->SetGraphicsRootDescriptorTable(4, gpu(10));
    cl->DrawInstanced(3, 1, 0, 0);
    timer_.End(cl);

    if (last_ao_ != p.ao || !have_history_ || optionsChanged) {
        LOGR("%s lighting submitted: AO %.0f%%, GI %.0f%%, %ux%u, divisor %u",
             tlas ? "DXR" : "Raster", p.ao*100, p.gi*100, hw, hh, divisor);
        last_ao_ = p.ao;
    }
    if (!tlas && (optionsChanged || !have_history_ || frame%600==0))
        LOGR("raster lighting submitted: %ux%u, depth levels %u, XeGTAO %d, bent normals %d, SSILVB %d, "
             "probe grid %d, sky IBL %d, temporal history %d", hw, hh, unsigned(depth->GetDesc().MipLevels),
             p.ao>0 || (p.gi>0 && settings.raster_bent_normals), p.gi>0 && settings.raster_bent_normals,
             p.gi>0 && settings.raster_ssilvb, probes, p.gi>0 && p.sky, history && settings.raster_temporal);
    cur_ = cur;
    std::memcpy(prev_vp_, p.vp, sizeof(prev_vp_));
    std::memcpy(prev_eye_, p.eye, sizeof(prev_eye_));
    last_frame_ = frame;
    have_history_ = true;
}

}  // namespace gpu
