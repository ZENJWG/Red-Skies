#include "gpu/rt_shadows.h"
#include "gpu/debris_world.h"
#include "gpu/raster/embedded.h"
#include "gpu/raster/shadow.inc"
#include "gpu/pso_cache.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_set>

#include "core/log.h"
#include "app/app.h"
#include "gpu/dxc.h"
#include "gpu/ext.h"
#include "gpu/modern_sky.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

const char* kShadowHlsl = R"(
#ifdef RASTER
ByteAddressBuffer vertices : register(t0);
Texture2D<float> atlas : register(t6);
#else
RaytracingAccelerationStructure scene : register(t0);
#endif
Texture2D<float> depth : register(t1);
Texture2D<float2> haze : register(t7);
// 1 while the pixel Surface read was a blade (Blocked starts its ray above the blade's ground)
static float gBlade = 0;
// the tall grass and moss (D3D12Backend::GrassFlagView): rgb the ground's normal, a where a blade was drawn; a null
// view (0) without
Texture2D<float4> grassflag : register(t8);
// the alpha tested part: its indices (3 a triangle, at 0), then at cut_at.x their texture coordinates (2 floats a
// vertex), at .y each triangle's mask, at .z the masks (data offset, w | h << 16), at .w the masks' bytes
ByteAddressBuffer cut : register(t4);
cbuffer P : register(b0) {
    row_major float4x4 inv_vp;
    float4 sun;   // toward the sun, w the colour factor in shadow
    float4 eye;   // w 1: debug view, shadow red, facing away from the sun blue
    float4 size;  // target width, height, 1 / width, 1 / height
    uint4 cut_at;
    float4 soft;  // sun angular radius (radians), rays per pixel, z 1: the front end (shadows from the depth), 1 on
    float4 tune;  // the settings: ray bias scale (rt_shadow_bias), edge filter scale (rt_shadow_filter); z how much
                  // the sky leaves distant clouds to its painted dome (Params::dome_clouds)
};
// soft shadows: pstrace's visibility, mean blocker distance, cloud transmittance and kind, for psresolve
Texture2D<float4> traced : register(t5);
// an alpha tested triangle met by the ray: whether the texel there is kept (blocks the sun)
bool CutoutKeeps(uint prim, float2 b) {
    uint3 ix = cut.Load3(prim * 12);
    float2 t0 = asfloat(cut.Load2(cut_at.x + ix.x * 8));
    float2 t1 = asfloat(cut.Load2(cut_at.x + ix.y * 8));
    float2 t2 = asfloat(cut.Load2(cut_at.x + ix.z * 8));
    float2 uv = t0 * (1.0 - b.x - b.y) + t1 * b.x + t2 * b.y;
    uint m = cut.Load(cut_at.y + prim * 4);
    uint2 hd = cut.Load2(cut_at.z + m * 8);
    uint w = hd.y & 0xFFFF, h = hd.y >> 16;
    uint2 tx = min(uint2(frac(uv) * float2(w, h)), uint2(w - 1, h - 1));
    uint at = cut_at.w + hd.x + tx.y * w + tx.x;
    return ((cut.Load(at & ~3u) >> ((at & 3u) * 8)) & 0xFF) >= 128;
}
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
// Reversed depth -> camera-relative position. Normals no longer subtract large
// absolute world coordinates. Return world space only when tracing or sampling clouds.
float3 Relative(float2 px, float d) {
    float2 ndc = float2(px.x * size.z * 2 - 1, 1 - px.y * size.w * 2);
    float4 h = mul(inv_vp, float4(ndc, d, 1));
    return h.xyz / h.w;
}
bool ValidDepth(float d) { return d > 0 && d < 1; }
bool InBounds(int2 px) { return all(px >= 0) && all(px < int2(size.xy)); }
float ReadDepth(int2 px) {
    if (!InBounds(px)) return 0;
    return depth.Load(int3(px, 0));
}
// Choose the closest plausible neighbour, never across sky or a depth discontinuity.
bool SurfaceStep(float2 px, float2 axis, float d, float3 p, float footprint, out float3 delta) {
    // Convert the pixel centre before stepping. int(-0.5) would read pixel zero again.
    int2 centre = int2(px), stepPx = int2(axis);
    float a = ReadDepth(centre-stepPx), b = ReadDepth(centre+stepPx);
    float3 da = 0, db = 0;
    float la = 1e30, lb = 1e30;
    if (ValidDepth(a)) { da = p-Relative(px-axis,a); la = length(da); }
    if (ValidDepth(b)) { db = Relative(px+axis,b)-p; lb = length(db); }
    delta = la <= lb ? da : db;
    return min(la,lb) <= max(footprint * 8.0, 0.04);
}
float Footprint(float2 px, float d, float3 p) {
    return max(length(Relative(px+float2(1,0),d)-p), length(Relative(px+float2(0,1),d)-p));
}
// the tall grass and moss (the blades' flag: rgb the ground's normal at the clump, a coverage). A blade, and the
// ground between blades, faces the way the ground does: the normal the depth gives among blades a pixel or two wide
// turns with the view, tilts the ground between them (its rays into the terrain: dark occlusion, spread onto the
// blades by the upsample, darker the farther as the grass thickens on screen) and the blades brightened and dimmed
// as the camera moved. w how much (0: not grass). A pixel next to a blade takes that blade's ground when it lies
// near it in depth (not a wall or a plane behind the grass)
float4 GroundNormal(int2 p, float3 c) {
    float4 g = grassflag.Load(int3(clamp(p, 0, int2(size.xy)-1), 0));
    if (g.a > 0.5) return float4(normalize(g.rgb * 2 - 1), 1);
    float best = g.a;
    float3 n = g.rgb;
    int2 at = p;
    static const int2 kAround[12] = {int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),int2(2,0),int2(-2,0),int2(0,2),
                                     int2(0,-2),int2(2,2),int2(-2,2),int2(2,-2),int2(-2,-2)};
    [unroll] for (int k = 0; k < 12; k++) {
        int2 q = clamp(p + kAround[k], 0, int2(size.xy)-1);
        float4 h = grassflag.Load(int3(q, 0));
        if (h.a > best) { best = h.a; n = h.rgb; at = q; }
    }
    if (best < 0.02) return 0;
    if (any(at != p)) {
        float3 b = Relative(float2(at)+0.5,ReadDepth(at));
        float dc = length(c - 0), db = length(b - 0);
        if (!(abs(dc - db) < max(1.5, 0.04 * dc))) return 0;
    }
    return float4(normalize(n * 2 - 1), saturate(best * 2));
}
bool Surface(float2 px, out float3 p, out float3 n, out float dist, out float footprint, out bool normal_ok) {
    p = n = 0; dist = footprint = 0; normal_ok = false;
    float d = ReadDepth(int2(px));
    if (!ValidDepth(d)) return false;
    p = Relative(px,d);
    if (!all(isfinite(p))) return false;
    dist = length(p);
    footprint = Footprint(px,d,p);
    if (!isfinite(dist) || dist <= 1e-6) return false;
    float3 dx, dy;
    bool x_ok = SurfaceStep(px,float2(1,0),d,p,footprint,dx);
    bool y_ok = SurfaceStep(px,float2(0,1),d,p,footprint,dy);
    float3 candidate = cross(dy,dx);
    float nl = dot(candidate,candidate);
    normal_ok = x_ok && y_ok && isfinite(nl) && nl > 1e-20;
    // A valid receiver must not become unshadowed just because a neighbouring
    // depth belongs to another surface. Bias toward the visible side instead.
    n = normal_ok ? candidate * rsqrt(max(nl,1e-20)) : -p/dist;
    if (dot(n,p) > 0) n = -n;
    // a blade (its own pixel, not the ground beside it) faces its ground's way: the normal its depth gives turns with
    // the view. The ground beside a blade keeps its own: given the clump's normal (a smoother one, from metres
    // around at a distance) a rock's facet could take the wrong side of the sun, start its ray inside the rock and
    // shadow itself in dark patches wherever the moss grew
    gBlade = 0;
    float4 g = GroundNormal(int2(px), p);
    if (g.w >= 1) {
        n = g.xyz;
        normal_ok = true;
        gBlade = 1;
    }
    return true;
}
float4x4 Inverse4(float4x4 m) {
    float n11 = m[0][0], n12 = m[1][0], n13 = m[2][0], n14 = m[3][0];
    float n21 = m[0][1], n22 = m[1][1], n23 = m[2][1], n24 = m[3][1];
    float n31 = m[0][2], n32 = m[1][2], n33 = m[2][2], n34 = m[3][2];
    float n41 = m[0][3], n42 = m[1][3], n43 = m[2][3], n44 = m[3][3];
    float t11 = n23*n34*n42 - n24*n33*n42 + n24*n32*n43 - n22*n34*n43 - n23*n32*n44 + n22*n33*n44;
    float t12 = n14*n33*n42 - n13*n34*n42 - n14*n32*n43 + n12*n34*n43 + n13*n32*n44 - n12*n33*n44;
    float t13 = n13*n24*n42 - n14*n23*n42 + n14*n22*n43 - n12*n24*n43 - n13*n22*n44 + n12*n23*n44;
    float t14 = n14*n23*n32 - n13*n24*n32 - n14*n22*n33 + n12*n24*n33 + n13*n22*n34 - n12*n23*n34;
    float idet = 1.0 / (n11*t11 + n21*t12 + n31*t13 + n41*t14);
    float4x4 r;
    r[0][0] = t11*idet;
    r[0][1] = (n24*n33*n41 - n23*n34*n41 - n24*n31*n43 + n21*n34*n43 + n23*n31*n44 - n21*n33*n44)*idet;
    r[0][2] = (n22*n34*n41 - n24*n32*n41 + n24*n31*n42 - n21*n34*n42 - n22*n31*n44 + n21*n32*n44)*idet;
    r[0][3] = (n23*n32*n41 - n22*n33*n41 - n23*n31*n42 + n21*n33*n42 + n22*n31*n43 - n21*n32*n43)*idet;
    r[1][0] = t12*idet;
    r[1][1] = (n13*n34*n41 - n14*n33*n41 + n14*n31*n43 - n11*n34*n43 - n13*n31*n44 + n11*n33*n44)*idet;
    r[1][2] = (n14*n32*n41 - n12*n34*n41 - n14*n31*n42 + n11*n34*n42 + n12*n31*n44 - n11*n32*n44)*idet;
    r[1][3] = (n12*n33*n41 - n13*n32*n41 + n13*n31*n42 - n11*n33*n42 - n12*n31*n43 + n11*n32*n43)*idet;
    r[2][0] = t13*idet;
    r[2][1] = (n14*n23*n41 - n13*n24*n41 - n14*n21*n43 + n11*n24*n43 + n13*n21*n44 - n11*n23*n44)*idet;
    r[2][2] = (n12*n24*n41 - n14*n22*n41 + n14*n21*n42 - n11*n24*n42 - n12*n21*n44 + n11*n22*n44)*idet;
    r[2][3] = (n13*n22*n41 - n12*n23*n41 - n13*n21*n42 + n11*n23*n42 + n12*n21*n43 - n11*n22*n43)*idet;
    r[3][0] = t14*idet;
    r[3][1] = (n13*n24*n31 - n14*n23*n31 + n14*n21*n33 - n11*n24*n33 - n13*n21*n34 + n11*n23*n34)*idet;
    r[3][2] = (n14*n22*n31 - n12*n24*n31 - n14*n21*n32 + n11*n24*n32 + n12*n21*n34 - n11*n22*n34)*idet;
    r[3][3] = (n12*n23*n31 - n13*n22*n31 + n13*n21*n32 - n11*n23*n32 - n12*n21*n33 + n11*n22*n33)*idet;
    return r;
}
// The front end's shadows, from the depth buffer: toward the lamp in steps from the point, each step projected to
// the screen and compared with the surface drawn there. The menus' backdrops are moved by their vertex programs (the
// title screen's banner waves): the ray traced scene holds their vertices unmoved, a flat sheet the drawn cloth
// dips behind in rows. The depth is the cloth as drawn, so its folds shadow each other. t: the distance to the
// blocker, for the soft resolve's penumbra
float ScreenShadow(float2 px, float3 p, float dist, float footprint, float3 dir, out float t) {
    t = 0;
    float4x4 vp = Inverse4(inv_vp);
    float range = dist * 0.35, thick = dist * 0.04;
    float start = footprint * 2.0 + dist * 0.002;
    float jitter = frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
    const int steps = 28;
    [loop] for (int i = 0; i < steps; i++) {
        float s = (i + jitter) / steps;
        float at = start + range * s * s;
        float3 q = p + dir * at;
        float4 h = mul(vp, float4(q, 1));
        if (h.w <= 1e-6) break;
        float2 sp = float2((h.x / h.w + 1) * 0.5 * size.x, (1 - h.y / h.w) * 0.5 * size.y);
        if (any(sp < 0) || any(sp >= size.xy)) break;
        float2 centre = floor(sp) + 0.5;
        float d = ReadDepth(int2(centre));
        if (!ValidDepth(d)) continue;
        float drawn = length(Relative(centre, d)), ours = length(q);
        if (drawn < ours - max(start, footprint * 2.0) && drawn > ours - thick) {
            t = at;
            return 0;
        }
    }
    return 1;
}
// Visibility is independent of receiver orientation. The game's vertex
// lighting already shades slopes. Reweighting blocked pixels by the depth
// normal creates bright islands in regions behind a single occluder.
// Bias for float world-coordinate roundoff, not camera distance or pixel size.
// Keep the offset small enough to preserve local crevice shadows.
float ReceiverBias(float3 world) {
    float magnitude = max(max(abs(world.x), abs(world.y)), abs(world.z));
    return max(0.025, magnitude * (8.0 * 1.192092896e-7)) * tune.x;
}
#ifndef RASTER
bool Blocked(float3 p, float3 n, float dist, float footprint, float3 dir, bool nearest, out float t) {
    // Allow more roundoff at shallow incidence without increasing TMin
    // or moving the origin farther on surfaces facing the light.
    float bias = ReceiverBias(eye.xyz+p);
    // The depth normal is face-flat, even where the game shades a smooth
    // hill. Use it only to put the origin on the outgoing side of this
    // sample's plane. A neighbouring face must not veto a distant blocker.
    float incidence = dot(n,dir);
    // Each sun-disc sample must start outside the depth reconstruction
    // error band even at tangency. Keep only the minimum offset there,
    // and taper the camera pull so it cannot undo that clearance.
    float side = incidence < 0.0 ? -1.0 : 1.0;
    // a blade stands on its ground, a little into it (the root's sink, the glue's error at a distance): its ray
    // starts above that ground, outward whatever side the sun is on (behind the face, the rock still blocks it)
    if (gBlade > 0) side = 1.0;
    float ramp = saturate(abs(incidence) / 0.15);
    float grazing = 1.0 - saturate(abs(incidence));
    // Depth is sampled on rasterized triangles. On distant slopes even
    // subpixel reconstruction errors can exceed the float precision bias.
    // Limit the extra clearance to the origin, keeping TMin and contact hits.
    float clearance = min(0.35, footprint * (0.08 + 0.16 * grazing)) * tune.x;
    float normalBias = max(bias, clearance) * max(1.0, ramp * (1.0 + 2.0 * grazing * grazing));
    if (gBlade > 0) normalBias = max(normalBias, max(0.1, footprint * 2.0));
    RayDesc r;
    r.Origin = eye.xyz + (p + n*normalBias*side - p/max(dist,1e-3)*(0.25*bias*ramp) + dir*(0.10*bias));
    r.Direction = dir;
    r.TMin = bias * 0.5;
    r.TMax = 1e6;
    // The soft resolve needs a real blocker distance, not an arbitrary traversal
    // first hit. Let traversal find the closest committed triangle.
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene, nearest ? 0 : RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, 0xFF, r);
    while (q.Proceed()) {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            CutoutKeeps(q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
            q.CommitNonOpaqueTriangleHit();
    }
    t = 0;
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    t = min(q.CommittedRayT(), 60000.0); // finite when stored in RGBA16F
    return true;
}
// the modern sky's clouds between the point and the sun: base shape density through the layer
#endif
float CloudLight(float3 p) {
    float tc = 1;
    if (cloud2.w > 0 && cloud2.z > 0) {
        // as a cloud shadow map reads it (Unreal's, Frostbite's): the clouds' density along the sun's direction
        // through the layer above the point, nothing else in the way. Not CloudSegment: its sea level sphere, round
        // under the game's flat world, met a low sun's ray from some points and not from others a little higher:
        // straight cut edges on the sea and bands at one height across rocks
        float R = cloud2.x, alt = Altitude(p), thick = cloud0.y - cloud0.x;
        float2 sb = RaySphere(p, sun.xyz, R + cloud0.x), sk = RaySphere(p, sun.xyz, R + cloud0.y);
        float2 seg = alt < cloud0.x ? float2(sb.y, sk.y)
                   : alt < cloud0.y ? float2(0, sb.x > 0 && sb.y > sb.x ? sb.x : sk.y) : float2(1, -1);
        // at most four layers' thickness through it (Frostbite's Beer shadow map keeps a maximum optical depth): a
        // low sun's long grazing path shades as a thick cloud, not a black slab
        seg.y = min(seg.y, seg.x + 4.0 * thick);
        if (seg.y > seg.x) {
            // soft edges as PCSS gives them: each sample taken off the ray across the sun's disc, as far as the sun's
            // radius at its distance (a fixed pattern about the ray, nothing that moves frame to frame), so the
            // penumbra widens with the cloud's height above the ground
            float3 ax = normalize(cross(abs(sun.y) < 0.98 ? float3(0, 1, 0) : float3(1, 0, 0), sun.xyz));
            float3 ay = cross(sun.xyz, ax);
            float radius = max(soft.x, 0.0046513);
            static const float2 kDisc[10] = {float2(0.0, 0.0), float2(0.71, 0.0), float2(-0.36, 0.62),
                float2(-0.36, -0.62), float2(0.31, 0.95), float2(-1.0, 0.0), float2(0.31, -0.95),
                float2(0.81, 0.59), float2(-0.81, 0.59), float2(0.0, -1.0)};
            float st = (seg.y - seg.x) / 10.0, od = 0;
            [loop] for (int k = 0; k < 10; k++) {
                float at = seg.x + (k + 0.5) * st;
                float3 q = p + sun.xyz * at + (ax * kDisc[k].x + ay * kDisc[k].y) * (at * radius);
                // only the clouds the sky draws as volumes: in a mission it leaves those past a few km from the
                // camera to its painted dome (MarchClouds' caller, the same fade), and a shadow of a cloud not drawn
                // reads as one from nowhere
                float drawn = 1.0 - tune.z * smoothstep(1000.0, 6000.0, length(q - eye.xyz));
                od += CloudDensity(q, false) * drawn;
            }
            // absorbed, a little scattered on through (Wrenninge's multiple scattering, as Nubis uses): a middling
            // cloud's shadow lighter than its dense core's
            float tau = od * st * cloud0.w;
            tc = max(exp(-tau), 0.25 * exp(-0.1 * tau));
        }
    }
    return tc;
}
float4 Shade(int2 px, float vis, float tc, bool away) {
    if (eye.w > 0) {
        if (away) return float4(0.6, 0.6, 1, 1);
        if (vis < 0.5) return float4(1, 0.15 + 0.85 * vis, 0.15 + 0.85 * vis, 1);
        return float4(1, lerp(0.2, 1.0, tc), 1, 1);  // debug: cloud shadow magenta
    }
    // The underlying depth belongs to the opaque scene. Only the part
    // visible through smoke and cloud banks receives its sun shadow.
    float2 layer = haze.Load(int3(px,0));
    float lit = lerp(sun.w, 1.0, vis * tc);
    if (layer.x > 0) {
        float z = sqrt(saturate(ReadDepth(px)));
        float front = smoothstep(0.99,1.0,layer.y/max(1e-8,layer.x*z));
        lit = lerp(lit,1.0,saturate(layer.x)*front);
    }
    return float4(lit, lit, lit, 1);
}
#ifdef RASTER
// Four orthographic maps. Quantize the origin in light space to keep
// stationary receivers locked to the same texels during flight.
float Span(uint k) { return k == 0 ? 320 : k == 1 ? 1440 : k == 2 ? 6400 : 20000; }
void LightBasis(out float3 x, out float3 y) {
    float3 z = sun.xyz;
    x = normalize(cross(abs(z.y)<0.98 ? float3(0,1,0) : float3(1,0,0),z));
    y = cross(z,x);
}
float3 LightPosition(float3 world, uint k) {
    float3 x,y,z = sun.xyz;
    LightBasis(x,y);
    float stepSize = Span(k)/1024;
    float2 center = round(float2(dot(eye.xyz,x),dot(eye.xyz,y))/stepSize)*stepSize;
    return float3((float2(dot(world,x),dot(world,y))-center)*2/Span(k),
                  0.5-dot(world-eye.xyz,z)/24000);
}
float4 caster(uint id : SV_VertexID) : SV_Position {
    return float4(LightPosition(asfloat(vertices.Load3(id*12)),cut_at.x),1);
}
// Compare each tap at the depth of the receiver plane under that
// texel. The atlas Y axis is inverted and depth decreases toward the sun.
float TapDepth(float center, float2 slope, float2 delta) {
    return center + min(0.0, dot(slope,delta));
}
float Visibility(float3 p, uint k, float nl, float2 gradient) {
    float3 v = LightPosition(p,k);
    float2 tex = (v.xy*float2(0.5,-0.5)+0.5)*1024-0.5;
    float unitDepth = Span(k)/(1024*24000);
    float2 slope = gradient * unitDepth;
    float receiver = v.z - (0.32+1.45*(1-nl))*unitDepth*tune.x;
    float2 f = frac(tex);
    int2 b = int2(floor(tex));
    float sum = 0;
    // Bilinear PCF, with an extra ring for soft sun shadows.
    int r = 0;
    if (soft.w > 0 && soft.x > 0) {
        // Blocker search in the local cascade, followed by a bounded
        // penumbra filter. Depth covers 24 km in each orthographic map.
        float separation = 0, blockers = 0;
        [unroll] for (int a=0;a<4;a++) {
            int2 tap = clamp(b+int2((a&1)*3-1,(a>>1)*3-1),0,1023);
            float delta = TapDepth(receiver,slope,float2(tap)-tex)-atlas.Load(int3(tap+int2(k*1024,0),0));
            if (delta>0) { separation+=delta; blockers++; }
        }
        float penumbra = separation*24000*soft.x/max(1,blockers);
        r = int(clamp(round(penumbra*1024/Span(k)),0,2));
    }
    [loop] for (int j=-r;j<=1+r;j++)
    [loop] for (int i=-r;i<=1+r;i++) {
        float2 w = saturate(1+r-abs(float2(i,j)-f));
        int2 tap = clamp(b+int2(i,j),0,1023);
        int2 t = tap+int2(k*1024,0);
        float tapReceiver = TapDepth(receiver,slope,float2(tap)-tex);
        sum += w.x*w.y*step(tapReceiver,atlas.Load(int3(t,0)));
    }
    return sum/((1+2*r)*(1+2*r));
}
float4 RasterMask(O i) {
    float3 p,n;
    float dist,fp;
    bool valid;
    if (!Surface(i.p.xy,p,n,dist,fp,valid)) return float4(1,0,1,0);
    if (soft.z > 0) {
        float hit;
        return float4(ScreenShadow(i.p.xy, p, dist, fp, sun.xyz, hit), 0, 1, 1);
    }
    // A steep or back-facing receiver can still lie behind another ridge.
    // Use the reconstructed normal for comparison bias only, as in DXR.
    float3 x,y;
    LightBasis(x,y);
    float incidence = dot(n,sun.xyz);
    float nl = valid ? saturate(abs(incidence)) : 0.5;
    // Bound extrapolation at silhouettes, where the plane becomes edge-on.
    float2 gradient = valid ? float2(dot(n,x),-dot(n,y)) * sign(incidence) / max(nl,0.08) : 0;
    uint k = dist<155 ? 0 : dist<700 ? 1 : dist<3100 ? 2 : 3;
    float3 world = eye.xyz+p;
    float vis = 1;
    if (dist<9600) {
        float endRange = k==0 ? 155 : k==1 ? 700 : k==2 ? 3100 : 9600;
        float blend = smoothstep(0.83*endRange,endRange,dist);
        vis = Visibility(world,k,nl,gradient);
        if (blend>0) vis = lerp(vis,k<3 ? Visibility(world,k+1,nl,gradient) : 1,blend);
    }
    return float4(vis,0,CloudLight(world),1);
}
float4 pstrace(O i) : SV_Target { return RasterMask(i); }
float4 psmain(O i) : SV_Target {
    float4 mask = RasterMask(i);
    return mask.w > 0 ? Shade(int2(i.p.xy),mask.x,mask.z,false) : 1;
}
#else
// hard shadows: one ray straight at the sun
float4 psmain(O i) : SV_Target {
    float3 p, n;
    float dist, footprint, t;
    bool normal_ok;
    if (!Surface(i.p.xy, p, n, dist, footprint, normal_ok)) return 1;
    if (eye.w > 0 && normal_ok && dot(n,sun.xyz) <= 0) return Shade(int2(i.p.xy), 1, 1, true);
    if (soft.z > 0) return Shade(int2(i.p.xy), ScreenShadow(i.p.xy, p, dist, footprint, sun.xyz, t), 1, false);
    float vis = Blocked(p, n, dist, footprint, sun.xyz, false, t) ? 0.0 : 1.0;
    return Shade(int2(i.p.xy), vis, CloudLight(eye.xyz+p), false);
}
// Fixed directions across the sun disc. A stable spatial resolve is preferable
// to unfiltered temporal noise when the ray budget is only one to four samples.
// soft shadows, the trace: soft.y rays at points across the sun's disc (fixed Vogel spiral). x the
// share that reaches the sun, y the mean distance to what blocks the others (0 none), z the clouds' transmittance,
// w 1 a receiver, 0.5 debug back face, 0 the sky
float4 pstrace(O i) : SV_Target {
    float3 p, n;
    float dist, footprint;
    bool normal_ok;
    if (!Surface(i.p.xy, p, n, dist, footprint, normal_ok)) return float4(1, 0, 1, 0);
    if (eye.w > 0 && normal_ok && dot(n,sun.xyz) <= 0) return float4(1, 0, 1, 0.5);
    if (soft.z > 0) {
        float hit;
        float v = ScreenShadow(i.p.xy, p, dist, footprint, sun.xyz, hit);
        return float4(v, hit, 1, 1);
    }
    float3 up = abs(sun.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 tx = normalize(cross(up, sun.xyz)), ty = cross(sun.xyz, tx);
    int rays = max(int(soft.y), 1);
    float vis = 0, tsum = 0, hits = 0;
    [loop] for (int k = 0; k < rays; k++) {
        float r = rays == 1 ? 0 : sqrt((k + 0.5) / rays) * soft.x, a = k * 2.3999632, t;
        float3 dir = normalize(sun.xyz + (tx * cos(a) + ty * sin(a)) * r);
        if (Blocked(p, n, dist, footprint, dir, true, t)) tsum += t, hits += 1;
        else vis += 1;
    }
    return float4(vis / rays, hits > 0 ? tsum / hits : 0, CloudLight(eye.xyz+p), 1);
}
#endif
// Filter geometric visibility only. Keep cloud illumination and surface
// colour unfiltered.
static const float GA = 2.3999632;
float4 psresolve(O i) : SV_Target {
    int2 c = int2(i.p.xy);
    float4 me = traced.Load(int3(c, 0));
    // The trace already classified sky and debug pixels. Neither needs a
    // second normal reconstruction or any penumbra taps.
    if (me.w < 0.25) return 1;
    if (me.w < 0.75) return Shade(int2(i.p.xy), 1, 1, true);
    float3 p, n;
    float dist, footprint;
    bool normal_ok;
    bool surface = Surface(i.p.xy, p, n, dist, footprint, normal_ok);
    if (!surface) return 1;
    // Keep the real trace at depth edges; do not borrow a different surface's shadow. The filter off: the trace
    if (!normal_ok || tune.y <= 0) return Shade(int2(i.p.xy), me.x, me.z, false);
    // The minimum transition grows from close contact to distant terrain.
    // Express it in display proportions so internal resolution can change.
    float farWeight = smoothstep(18.0,180.0,dist);
    float radius = clamp(size.y / 1080.0 * lerp(1.4,8.0,farWeight)
                         * sqrt(soft.x / 0.0046513) * tune.y, 1.0, 36.0);
#ifndef RASTER
    // For separated blockers the sun disc adds a wider penumbra.
    // Weight by occluded fraction so a single distant ray cannot switch
    // the whole neighbourhood to a wide penumbra.
    float tw = 2.0 * (1.0-me.x);
    float tb = min(me.y * soft.x / max(footprint,1e-4),40.0) * tw;
    [unroll] for (int k = 0; k < 8; k++) {
        float a = k * 0.7853982;
        int2 q = c + int2(round(float2(cos(a), sin(a)) * 6));
        if (!InBounds(q)) continue;
        float4 s = traced.Load(int3(q,0));
        if (s.y <= 0 || s.w <= 0.75) continue;
        float d = ReadDepth(q);
        if (!ValidDepth(d)) continue;
        float3 delta = Relative(float2(q)+0.5,d)-p;
        float reach = max(footprint*6.0,0.05);
        float w = (1.0-s.x) * (1.0-smoothstep(0.3,1.3,abs(dot(delta,n))/reach))
                            * (1.0-smoothstep(1.8,4.0,length(delta)/reach));
        tb += min(s.y * soft.x / max(footprint,1e-4),40.0) * w;
        tw += w;
    }
    float disc = tb / max(2.0,tw);
    radius = min(40.0,sqrt(radius*radius + disc*disc));
#endif
    float vsum = me.x, wsum = 1;
    [loop] for (int j = 0; j < 24; j++) {
        float r = sqrt((j + 0.5) / 24) * radius, a = j * GA;
        int2 q = c + int2(round(float2(cos(a), sin(a)) * r));
        if (any(q < 0) || any(q >= int2(size.xy))) continue;
        float4 s = traced.Load(int3(q, 0));
        if (s.w < 0.75) continue;
        float d = ReadDepth(q);
        if (!ValidDepth(d)) continue;
        float3 delta = Relative(float2(q)+0.5,d)-p;
        float separation = abs(dot(delta,n));
        // Allow adjacent facets on a curved cliff to contribute. Attenuate
        // continuously across creases, rejecting foreground/background gaps.
        float reach = max(footprint*(r+1.0),0.01);
        float w = (1-smoothstep(1.8,4.0,length(delta)/reach))
                * (1-smoothstep(0.3,1.3,separation/reach))
                * exp(-1.6*r*r/(radius*radius));
        vsum += s.x * w;
        wsum += w;
    }
    return Shade(int2(i.p.xy), vsum / wsum, me.z, false);
}
)";

D3D12_RESOURCE_DESC Buffer(uint64_t size, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

}  // namespace

// v0 of vertex i as x y z, by the input assembler's format and the shader's decode
bool ReadVertexElement(const Assembled& a, int reg, uint32_t i, float out[4]) {
    if (reg < 0 || reg > 15 || !(a.regs & (1u << reg))) return false;
    const VertexElement& e = a.elements[size_t(reg)];
    if (e.buffer >= a.buffer_count) return false;
    const VertexBuffer& b = a.buffers[e.buffer];
    uint64_t at = uint64_t(i) * b.stride + e.offset;
    const uint8_t* p = b.src + at;
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    auto fits = [&](uint32_t n) { return b.src && at + n <= b.bytes; };
    auto floats = [&](int n) {
        if (!fits(uint32_t(n) * 4)) return false;
        std::memcpy(out, p, size_t(n) * 4);
        for (int k = 0; k < n; k++)
            if (!std::isfinite(out[k])) return false;
        return true;
    };
    auto shorts = [&](int n, bool norm) {
        if (!fits(uint32_t(n) * 2)) return false;
        int16_t v[4];
        std::memcpy(v, p, size_t(n) * 2);
        for (int k = 0; k < n; k++) out[k] = norm ? std::max(float(v[k]) / 32767.0f, -1.0f) : float(v[k]);
        return true;
    };
    auto bytes = [&](int n) {
        if (!fits(uint32_t(n))) return false;
        for (int k = 0; k < n; k++) out[k] = float(p[k]) / 255.0f;
        return true;
    };
    switch (DXGI_FORMAT(e.format)) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return floats(4);
        case DXGI_FORMAT_R32G32B32_FLOAT: return floats(3);
        case DXGI_FORMAT_R32G32_FLOAT: return floats(2);
        case DXGI_FORMAT_R32_FLOAT: return floats(1);
        case DXGI_FORMAT_R16G16B16A16_SNORM: return shorts(4, true);
        case DXGI_FORMAT_R16G16_SNORM: return shorts(2, true);
        case DXGI_FORMAT_R16_SNORM: return shorts(1, true);
        case DXGI_FORMAT_R16G16B16A16_SINT: return shorts(4, false);
        case DXGI_FORMAT_R16G16_SINT: return shorts(2, false);
        case DXGI_FORMAT_R16_SINT: return shorts(1, false);
        case DXGI_FORMAT_R8G8B8A8_UNORM: return bytes(4);
        case DXGI_FORMAT_R8G8_UNORM: return bytes(2);
        case DXGI_FORMAT_R8_UNORM: return bytes(1);
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            if (!bytes(4)) return false;
            std::swap(out[0], out[2]);
            return true;
        case DXGI_FORMAT_R16G16_FLOAT: {
            if (!fits(4)) return false;
            uint16_t v[2];
            std::memcpy(v, p, 4);
            for (int k = 0; k < 2; k++) {
                uint32_t h = v[k], sign = (h >> 15) & 1, ex = (h >> 10) & 31, man = h & 1023;
                float f = ex == 0 ? std::ldexp(float(man), -24) : ex == 31 ? 0.0f : std::ldexp(float(man | 1024), int(ex) - 25);
                out[k] = sign ? -f : f;
            }
            return true;
        }
        default:
            return false;
    }
}

bool ReadVertexPosition(const Assembled& a, uint32_t i, float out[3]) {
    const VertexElement& e = a.elements[0];
    const VertexBuffer& b = a.buffers[e.buffer];
    uint64_t at = uint64_t(i) * b.stride + e.offset;
    const uint8_t* p = b.src + at;
    uint32_t decode = a.decode & 0xF;
    switch (DXGI_FORMAT(e.format)) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT: {
            if (at + 12 > b.bytes) return false;
            float v[3];
            std::memcpy(v, p, 12);
            if (decode == kDecodeFloat2H) v[2] = 0;  // x y w: a 2D position
            std::memcpy(out, v, 12);
            return true;
        }
        case DXGI_FORMAT_R16G16B16A16_SINT: {
            if (at + 6 > b.bytes) return false;
            int16_t v[3];
            std::memcpy(v, p, 6);
            for (int k = 0; k < 3; k++) out[k] = float(v[k]);
            return true;
        }
        case DXGI_FORMAT_R16G16B16A16_SNORM: {
            if (at + 6 > b.bytes) return false;
            int16_t v[3];
            std::memcpy(v, p, 6);
            for (int k = 0; k < 3; k++) out[k] = std::max(float(v[k]) / 32767.0f, -1.0f);
            return true;
        }
        default:
            return false;
    }
}

namespace {
bool ReadPosition(const Assembled& a, uint32_t i, float out[3]) { return ReadVertexPosition(a, i, out); }

// the register holding the draw's first texture coordinate: the XDK's TEXCOORD0 (v9) when present, else the lowest
// other register in a 2 component format, else v9 or the lowest after v0 in any format but a colour; -1 none
int TexcoordRegister(const Assembled& a) {
    auto has = [&](int r) { return (a.regs & (1u << r)) != 0; };
    auto two = [&](int r) {
        if (!has(r)) return false;
        DXGI_FORMAT f = DXGI_FORMAT(a.elements[size_t(r)].format);
        return f == DXGI_FORMAT_R32G32_FLOAT || f == DXGI_FORMAT_R16G16_SNORM || f == DXGI_FORMAT_R16G16_FLOAT ||
               f == DXGI_FORMAT_R16G16_SINT;
    };
    if (two(9)) return 9;
    for (int r = 1; r < 16; r++)
        if (two(r)) return r;
    if (has(9)) return 9;
    return -1;
}
}  // namespace

bool RtShadows::Init(ID3D12Device* dev, const DeviceCaps& caps, ReleaseFn release) {
    release_ = std::move(release);
    raster_ = app::Get().raster_lighting;
    if (!raster_ && !caps.RayQuery()) {
        LOGR("rt shadows: need DXR 1.1 and Shader Model 6.5");
        return false;
    }
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev_)))) return false;
    std::string err;
    std::string src = std::string(ModernSky::CloudHlsl()) + kShadowHlsl;
    if (raster_) {
        vs_.Attach(RasterBlob(shadow_vs));
        ps_.Attach(RasterBlob(shadow_psmain));
        ps_trace_.Attach(RasterBlob(shadow_pstrace));
        ps_resolve_.Attach(RasterBlob(shadow_psresolve));
        caster_.Attach(RasterBlob(shadow_caster));
        if (!vs_ || !ps_ || !ps_trace_ || !ps_resolve_ || !caster_) return false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = 4096;
        desc.Height = 1024;
        desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = DXGI_FORMAT_D32_FLOAT;
        clear.DepthStencil.Depth = 1;
        if (FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,&clear,IID_PPV_ARGS(&atlas_)))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV,1};
        if (FAILED(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&atlas_heap_)))) return false;
        D3D12_DEPTH_STENCIL_VIEW_DESC view{};
        view.Format = clear.Format;
        view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(atlas_.Get(),&view,atlas_heap_->GetCPUDescriptorHandleForHeapStart());
    } else {
    vs_.Attach(dxc::Compile(src.c_str(), "vs", "vs_6_5", err));
    if (vs_) ps_.Attach(dxc::Compile(src.c_str(), "psmain", "ps_6_5", err));
    if (ps_) ps_trace_.Attach(dxc::Compile(src.c_str(), "pstrace", "ps_6_5", err));
    if (ps_trace_) ps_resolve_.Attach(dxc::Compile(src.c_str(), "psresolve", "ps_6_5", err));
    if (!vs_ || !ps_ || !ps_trace_ || !ps_resolve_) {
        LOGE("rt shadows: shader compile failed: %s", err.c_str());
        return false;
    }
    }
    // t1 depth, t2 t3 the cloud noise; t5 the soft shadows' trace (4th in the table)
    // t7 the translucent coverage (6th), t8 the blades' flag (7th)
    D3D12_DESCRIPTOR_RANGE ranges[4] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 1, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 5, 0, 3},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 7, 0, 5},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 8, 0, 6}};
    D3D12_ROOT_PARAMETER params[5] = {};
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // t4 the alpha tested part
    params[4].Descriptor = {4, 0};
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // t0 the scene
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;  // t1 depth
    if (raster_) ranges[1].NumDescriptors = 2; // t5 mask, t6 cascade atlas
    params[1].DescriptorTable = {4, ranges};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;  // b0
    params[2].Constants = {0, 0, 40};
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;  // b1 the clouds
    params[3].Constants = {1, 0, 16};
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    {
        if (raster_) params[0].ShaderVisibility = params[2].ShaderVisibility = params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)))) return false;
    }
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{5, params, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> rs, rerr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rerr)) ||
        FAILED(dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&root_)))) {
        LOGE("rt shadows: root signature failed");
        return false;
    }
    if (raster_) LOGR("raster shadows: four stabilized 1024 cascades, filtered sun visibility");
    else LOGR("rt shadows: ready (inline ray queries, filtered sun visibility)");
    return true;
}

void RtShadows::Clear() {
    frame_++;
    // the frame rate, smoothed, so the kept last kRetainSeconds at any of them
    double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (frame_clock_ > 0) frame_dt_ += (std::clamp(now - frame_clock_, 1e-4, 0.25) - frame_dt_) * 0.02;
    frame_clock_ = now;
    // rt_shadow_memory: how long, in seconds
    const double keep_s = double(std::clamp(app::Get().rt_shadow_memory, 5u, 300u));
    retain_frames_ = uint32_t(std::clamp(keep_s / frame_dt_, 60.0, 120000.0));
    // frames with no Apply (menus, a toggle) still age the kept
    if ((frame_ & 255) == 0) {
        for (auto it = cache_.begin(); it != cache_.end();)
            it = frame_ - it->second->last > retain_frames_ ? cache_.erase(it) : std::next(it);
        std::erase_if(shapes_, [&](const auto& s) { return frame_ - s.second.last > kShapeFrames; });
        std::erase_if(shape_seen_, [&](const auto& s) { return frame_ - s.second > kShapeFrames; });
    }
    frame_tris_ = 0;
    draws_ = skipped_ = repeats_ = cutout_draws_ = 0;
    skip_no_uv_ = skip_uv_ = skip_pos_ = skip_mask_ = 0;
    built_ = false;
    shadow_drawn_ = false;
    scene_ = {};
    failure_ = "not attempted";
}

namespace {

uint64_t Mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xFF51AFD7ED558CCDull;
}

}  // namespace

bool RtShadows::AddDraw(const Assembled& a, const float world[12], std::shared_ptr<const CutoutMask> mask,
                         const UvMap* uv_map, bool static_only, const std::vector<float>* moved) {
    if (moved && moved->size() < size_t(a.vertex_count) * 3) moved = nullptr;
    auto position = [&](uint32_t v, float o[3]) {
        if (moved) {
            if (v >= a.vertex_count) return false;
            std::memcpy(o, moved->data() + size_t(v) * 3, 12);
            return true;
        }
        return ReadPosition(a, v, o);
    };
    if (a.topology != Topology::Triangles || !a.buffer_count) return false;
    UvMap uv;
    if (mask) {
        if (uv_map && uv_map->reg >= 0 && (a.regs & (1u << uv_map->reg))) uv = *uv_map;
        else uv.reg = TexcoordRegister(a);
        if (uv.reg < 0 || !mask->w || !mask->h) {
            skipped_++;
            (uv.reg < 0 ? skip_no_uv_ : skip_mask_)++;
            return false;
        }
    }
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    if (n < 3) return true;
    auto index = [&](uint32_t k) -> int64_t {
        if (!a.index_count) return k;
        uint32_t v = a.index16 ? static_cast<const uint16_t*>(a.index_src)[k] : static_cast<const uint32_t*>(a.index_src)[k];
        return int64_t(v) + a.base_vertex;
    };
    // the key: World, the counts, and up to 16 indices with their positions spread over the draw
    uint64_t key = Mix(a.mesh_revision, n);
    key = Mix(key, a.mesh_source_key);
    uint64_t family = a.mesh_source_key ? Mix(0xC6A4A7935BD1E995ull, a.mesh_source_key) : 0;
    key = Mix(key, uint64_t(a.strip) | uint64_t(a.index16) << 1 | uint64_t(a.elements[0].format) << 8);
    key = Mix(key, reinterpret_cast<uintptr_t>(mask.get()));
    if (mask) {
        uint32_t bits[4];
        std::memcpy(bits, uv.scale, 8);
        std::memcpy(bits + 2, uv.offset, 8);
        key = Mix(key, uint64_t(uv.reg) | uint64_t(uv.lane[0]) << 8 | uint64_t(uv.lane[1]) << 16);
        key = Mix(Mix(key, uint64_t(bits[0]) << 32 | bits[1]), uint64_t(bits[2]) << 32 | bits[3]);
    }
    // The same identity without World: the mesh in its own space.
    uint64_t shape = Mix(key, 0x5BD1E9955BD1E995ull);
    for (int k = 0; k < 12; k++) {
        uint32_t bits;
        std::memcpy(&bits, &world[k], 4);
        key = Mix(key, bits);
        if (family) family = Mix(family, bits);
    }
    // The generated source key covers every referenced position and index; a
    // replacement revision covers its immutable expanded geometry. Avoid scanning
    // the high-poly terrain again (dynamic lighting channels are irrelevant).
    if (!a.mesh_source_key || mask || moved) for (uint32_t k = 0, step = std::max(n / 16, 1u); k < n; k += step) {
        int64_t v = index(k);
        key = Mix(key, uint64_t(v));
        shape = Mix(shape, uint64_t(v));
        float o[3];
        if (v >= 0 && position(uint32_t(v), o)) {
            uint64_t xy, z = 0;
            std::memcpy(&xy, o, 8);
            std::memcpy(&z, o + 2, 4);
            key = Mix(Mix(key, xy), z);
            shape = Mix(Mix(shape, xy), z);
        }
    }
    auto [it, fresh] = cache_.try_emplace(key);
    if (fresh) it->second = std::make_shared<Entry>();
    Entry& e = *it->second;
    if (!fresh) {
        if (e.last == frame_) {
            repeats_++;  // the same triangles again this frame (a second pass)
            return true;
        }
        e.frames++;
        e.last = frame_;
        if (e.serial) {
            frame_tris_ += e.idx.size() / 3;
            draws_++;
            if (e.mask) cutout_draws_++;
            return true;
        }
    } else {
        e.first = e.last = frame_;
        e.frames = 1;
    }
    // The separate shore cache only consumes confirmed static geometry.
    // Count distinct sightings before allocating/transforming moving meshes.
    if (static_only && e.frames < kStaticFrames) return true;
    e.serial = ++entry_serial_;
    e.lod_family = family;
    e.mask = std::move(mask);
    for (int k = 0; k < 3; k++) {
        e.lo[k] = 3.4e38f;
        e.hi[k] = -3.4e38f;
    }
    if (auto found = shapes_.find(shape); found != shapes_.end()) {
        Shape& s = found->second;
        s.last = frame_;
        shape_reuses_++;
        e.idx = s.idx;
        e.uv = s.uv;
        e.pos.resize(s.local.size());
        for (size_t v = 0; v + 2 < s.local.size(); v += 3) {
            const float* o = &s.local[v];
            for (int r = 0; r < 3; r++) {
                float w = world[r * 4] * o[0] + world[r * 4 + 1] * o[1] + world[r * 4 + 2] * o[2] + world[r * 4 + 3];
                e.pos[v + size_t(r)] = w;
                e.lo[r] = std::min(e.lo[r], w);
                e.hi[r] = std::max(e.hi[r], w);
            }
        }
        frame_tris_ += e.idx.size() / 3;
        draws_++;
        if (e.mask) cutout_draws_++;
        return true;
    }
    // A shape met a second time under another World is worth keeping.
    std::vector<float> local;
    bool keep_shape = false;
    if (a.vertex_count <= kShapeMaxVertices) {
        auto [seen_at, first] = shape_seen_.try_emplace(shape, frame_);
        keep_shape = !first;
        if (keep_shape) local.reserve(std::min(n, a.vertex_count ? a.vertex_count : n) * size_t(3));
    }
    // each vertex the draw reads, moved to world space once
    const bool dense = a.vertex_count && a.vertex_count <= 262144u && uint64_t(a.vertex_count) <= uint64_t(n)*4;
    std::vector<uint32_t> remap;
    std::unordered_map<int64_t, uint32_t> seen;
    if (dense) remap.assign(a.vertex_count, UINT32_MAX);
    else seen.reserve(std::min(n,a.vertex_count ? a.vertex_count : n));
    const size_t expected=std::min(n,a.vertex_count ? a.vertex_count : n);
    e.pos.reserve(expected*3);
    if(e.mask) e.uv.reserve(expected*2);
    e.idx.reserve(a.strip ? size_t(n-2)*3 : n);
    bool bad_uv = false;
    auto vertex = [&](uint32_t k, uint32_t& out) -> bool {
        int64_t v = index(k);
        if (v < 0 || uint64_t(v)>=a.vertex_count) return false;
        uint32_t mapped;
        bool added;
        if (dense) {
            auto& slot=remap[size_t(v)];
            added=slot==UINT32_MAX;
            if(added) slot=uint32_t(e.pos.size()/3);
            mapped=slot;
        } else {
            auto [vt,fresh]=seen.try_emplace(v,uint32_t(e.pos.size()/3));
            mapped=vt->second; added=fresh;
        }
        if (added) {
            float o[3], t[4];
            if (!position(uint32_t(v), o)) return false;
            if (e.mask) {
                if (!ReadVertexElement(a, uv.reg, uint32_t(v), t)) {
                    bad_uv = true;
                    return false;
                }
                for (int c = 0; c < 2; c++) e.uv.push_back(t[uv.lane[c] & 3] * uv.scale[c] + uv.offset[c]);
            }
            if (keep_shape) local.insert(local.end(), o, o + 3);
            for (int r = 0; r < 3; r++) {
                float w = world[r * 4] * o[0] + world[r * 4 + 1] * o[1] + world[r * 4 + 2] * o[2] + world[r * 4 + 3];
                e.pos.push_back(w);
                e.lo[r] = std::min(e.lo[r], w);
                e.hi[r] = std::max(e.hi[r], w);
            }
        }
        out = mapped;
        return true;
    };
    uint32_t tris = a.strip ? n - 2 : n / 3;
    for (uint32_t t = 0; t < tris; t++) {
        uint32_t k0 = a.strip ? t : t * 3, i[3];
        if (!vertex(k0, i[0]) || !vertex(k0 + 1, i[1]) || !vertex(k0 + 2, i[2])) {
            cache_.erase(it);
            skipped_++;
            (bad_uv ? skip_uv_ : skip_pos_)++;
            return false;
        }
        if (i[0] == i[1] || i[1] == i[2] || i[0] == i[2]) continue;  // a strip's joins
        e.idx.insert(e.idx.end(), i, i + 3);
    }
    if (keep_shape) shapes_[shape] = Shape{std::move(local), e.idx, e.uv, frame_};
    frame_tris_ += e.idx.size() / 3;
    draws_++;
    if (e.mask) cutout_draws_++;
    return true;
}

void RtShadows::AddTriangles(const float* v, uint32_t verts, uint32_t stride) {
    if (own_key_) cache_.erase(own_key_);
    own_key_ = 0;
    verts -= verts % 3;
    if (verts < 3 || stride < 3) return;
    auto e = std::make_shared<Entry>();
    e->own = true;
    e->first = e->last = frame_;
    e->frames = 1;
    e->serial = ++entry_serial_;
    for (int k = 0; k < 3; k++) e->lo[k] = 3.4e38f, e->hi[k] = -3.4e38f;
    e->pos.resize(size_t(verts) * 3);
    e->idx.resize(verts);
    for (uint32_t i = 0; i < verts; i++) {
        for (int k = 0; k < 3; k++) {
            const float w = v[size_t(i) * stride + k];
            e->pos[size_t(i) * 3 + k] = w;
            e->lo[k] = std::min(e->lo[k], w);
            e->hi[k] = std::max(e->hi[k], w);
        }
        e->idx[i] = i;
    }
    own_key_ = Mix(0x5EB1A57C0FFEEull, ++own_serial_);
    cache_[own_key_] = std::move(e);
    frame_tris_ += verts / 3;
    draws_++;
}

void RtShadows::CollisionScene(shards::Scene& out, const float eye[3], float distance) {
    out.meshes.reserve(cache_.size());
    for (auto& [_,ptr] : cache_) {
        auto& e=*ptr;
        if (e.own || e.mask || e.idx.empty() || (e.last!=frame_ && (e.frames<kStaticFrames || frame_-e.last>2))) continue;
        float d2=0;
        for (int i=0;i<3;++i) {
            float d=std::max({e.lo[i]-eye[i],eye[i]-e.hi[i],0.f});
            d2+=d*d;
        }
        if (!(d2<distance*distance)) continue;
        if (!e.collision_blocks && e.idx.size()>576) e.collision_blocks=std::make_shared<shards::Blocks>();
        out.meshes.push_back({{shards::Read(e.lo),shards::Read(e.hi)},ptr,e.pos.data(),&e.idx,
                              e.collision_blocks,e.frames<2,{}});
    }
}

// Only the render thread inspects age/bounds. Once published, vertex and
// index streams are immutable. Pin them across cache eviction for the worker.
RtShadows::MistSnapshot RtShadows::SnapshotMist(float x, float z, float radius) const {
    MistSnapshot snapshot;
    for (const auto& [key, mesh] : cache_) {
        const auto& e = *mesh;
        if (e.frames < kStaticFrames || frame_ - e.last > retain_frames_) continue;
        if (e.hi[0] < x - radius || e.lo[0] > x + radius || e.hi[2] < z - radius || e.lo[2] > z + radius) continue;
        snapshot.floats += e.idx.size() * 3;
        snapshot.meshes.push_back(mesh);
    }
    return snapshot;
}

std::vector<float> RtShadows::MistSnapshot::Expand() const {
    std::vector<float> out(floats);
    size_t offset = 0;
    for (const auto& mesh : meshes)
        for (auto index : mesh->idx) {
            std::memcpy(out.data() + offset, mesh->pos.data() + size_t(index) * 3, 3 * sizeof(float));
            offset += 3;
        }
    return out;
}

void RtShadows::StaticTriangles(float x, float z, float radius, std::vector<float>& out, bool coastal) const {
    out.clear();
    for (const auto& [key, mesh] : cache_) {
        const auto& e = *mesh;
        if (e.frames < kStaticFrames || frame_ - e.last > retain_frames_) continue;
        if (e.hi[0] < x - radius || e.lo[0] > x + radius || e.hi[2] < z - radius || e.lo[2] > z + radius) continue;
        // Only geometry reaching the sea can define its bed. A stationary or paused
        // aircraft can look static to this cache; its altitude must not become land.
        if (coastal && e.lo[1] > 4.0f) continue;
        for (size_t i = 0; i + 2 < e.idx.size(); i += 3) {
            if (coastal && std::min({e.pos[size_t(e.idx[i])*3+1], e.pos[size_t(e.idx[i+1])*3+1],
                                    e.pos[size_t(e.idx[i+2])*3+1]}) > 4.0f) continue;
            for (int k = 0; k < 3; k++) {
                const float* v = &e.pos[size_t(e.idx[i + k]) * 3];
                out.insert(out.end(), v, v + 3);
            }
        }
    }
}

bool RtShadows::Keep(Entry& e, const float vp[16]) {
    if (e.last == frame_) return true;
    if (e.frames < kStaticFrames || frame_ - e.last > retain_frames_) return false;
    // Keep a caster while its centre is outside the inner frustum. Once
    // it returns, give the game three frames to resubmit it. Counting from
    // last alone expired the grace period while the camera was turned away.
    const float m[3] = {(e.lo[0]+e.hi[0])*0.5f, (e.lo[1]+e.hi[1])*0.5f, (e.lo[2]+e.hi[2])*0.5f};
    float q[4];
    for (int r = 0; r < 4; ++r)
        q[r] = vp[r*4]*m[0] + vp[r*4+1]*m[1] + vp[r*4+2]*m[2] + vp[r*4+3];
    if (!(q[3] > 0 && std::fabs(q[0]) < 0.9f*q[3] && std::fabs(q[1]) < 0.9f*q[3] &&
          q[2] > 0 && q[2] < q[3])) {
        e.last_outside = frame_;
        return true;
    }
    // An interior box centre rules out all eight corners being outside the
    // same clip plane. No corner transforms are needed here.
    // rt_shadow_grace: frames the game may leave a caster in view undrawn (a LOD or culling flicker) before its
    // shadow goes; 3 had cut patches out of shadows where the game skipped a hill or building for a few frames
    if (frame_ - std::max(e.last, e.last_outside) > std::clamp(app::Get().rt_shadow_grace, 3u, 240u)) return false;
    ++grace_draws_;
    return true;
}

void RtShadows::Gather(const float vp[16]) {

    kept_ = grace_draws_ = 0;
    kept_tris_ = 0;
    // the oldest kept go first when there are too many
    std::vector<std::pair<uint32_t, Entry*>> keep;
    keep.reserve(cache_.size());
    // A retained off-screen detailed rock must not coexist with its newly
    // drawn low-detail version (or vice versa). Both would block the same ray.
    std::unordered_set<uint64_t> active_lods;
    for (const auto& [key, e] : cache_)
        if (e->last == frame_ && e->lod_family) active_lods.insert(e->lod_family);
    for (auto it = cache_.begin(); it != cache_.end();) {
        auto& e = *it->second;
        const bool superseded = e.last != frame_ && e.lod_family && active_lods.contains(e.lod_family);
        if (superseded || !Keep(e, vp)) {
            it = cache_.erase(it);
            continue;
        }
        if (e.mask && !app::Get().rt_cutout_geometry) { ++it; continue; }
        keep.emplace_back(e.last, it->second.get());
        ++it;
    }
    std::sort(keep.begin(), keep.end(), [](auto& x, auto& y) {
        return x.first != y.first ? x.first > y.first : x.second->serial < y.second->serial;
    });
    size_t retained_tris = 0;
    std::vector<Entry*> selected;
    std::vector<uint64_t> opaque, cutout;
    for (auto& [last, e] : keep) {
        size_t t = e->idx.size() / 3;
        // The budget is for retained geometry, not visible triangles. A dense
        // visible scene must not suddenly evict every offscreen shadow caster.
        if (last != frame_) {
            if (retained_tris + t > size_t(std::clamp(app::Get().rt_shadow_memory_tris, 1u, 32u)) << 20) continue;
            retained_tris += t;
            ++kept_; kept_tris_ += t;
        }
        selected.push_back(e);
    }
    // Preserve primitive indices for the shader's flat opaque and cutout streams.
    std::sort(selected.begin(), selected.end(), [](auto* a, auto* b) { return a->serial < b->serial; });
    const bool reuse = app::Get().rt_reuse_scene;
    // settled opaque geometry goes to the static part, refreshed at most every kStaticRefresh frames; everything
    // else (the planes, whose world matrix makes them new entries each frame) to the small dynamic part
    std::vector<uint64_t> dynamic;
    bool static_changed = !reuse;
    // The static part is one BLAS: any change rebuilds all of it. Refined (High
    // preset) scenery makes that build cost grow with the level's triangle count,
    // so a large static part is refreshed less often; new geometry rides in the
    // dynamic part meanwhile.
    const uint32_t static_tris = uint32_t(std::min<size_t>(static_indices_ / 3, UINT32_MAX));
    const uint32_t refresh = kStaticRefresh * std::clamp(static_tris / 250000u, 1u, 4u);
    // A static entry gone from the selection (a rock's other level of detail superseding it, or expired) is rebuilt
    // out now, not at the next refresh: until then the old shape stayed in the static part beside the new one drawn,
    // and where the two differ the surface on screen lay inside the other and shadowed itself in dark patches that
    // came and went as the camera's distance switched the levels
    bool static_stale = false;
    if (reuse && !opaque_serials_.empty()) {
        std::vector<uint64_t> present;
        present.reserve(selected.size());
        for (auto* e : selected) present.push_back(e->serial);  // selected is sorted by serial
        for (uint64_t sv : opaque_serials_)
            if (!std::binary_search(present.begin(), present.end(), sv)) { static_stale = true; break; }
    }
    if (!reuse || static_stale || uint32_t(frame_ - static_frame_) >= refresh) {
        static_frame_ = frame_;
        for (auto* e : selected)
            if (!e->mask && (!reuse || uint32_t(frame_ - e->first) >= kSettleFrames)) opaque.push_back(e->serial);
        if (opaque != opaque_serials_) static_changed = true;
    }
    for (auto* e : selected) {
        if (e->mask) cutout.push_back(e->serial);
        else if (!static_changed ? !std::binary_search(opaque_serials_.begin(), opaque_serials_.end(), e->serial)
                                 : !std::binary_search(opaque.begin(), opaque.end(), e->serial))
            dynamic.push_back(e->serial);
    }
    const bool cutout_changed = !reuse || cutout != cutout_serials_;
    const bool dynamic_changed = static_changed || dynamic != dynamic_serials_;
    if (!static_changed && !dynamic_changed && !cutout_changed) return;
    ++scene_revision_;
    // Keep bounds in the same order as the packed index stream, including
    // retained entries no longer present in the current frame's selection.
    auto recordCaster = [&](const Entry& e, UINT first) {
        CasterRange range{};
        range.first = first;
        range.count = UINT(e.idx.size());
        for (int i=0; i<3; ++i) {
            range.center[i] = (e.lo[i]+e.hi[i])*.5f;
            range.extent[i] = (e.hi[i]-e.lo[i])*.5f;
        }
        casters_.push_back(range);
    };
    size_t prefix_v = static_vertices_, prefix_i = static_indices_;
    if (static_changed) {
        // Entries are immutable and sorted by unique creation serial: the start of the old static part usually stays.
        size_t stable = 0, vertices = 0, indices = 0;
        if (reuse) for (const auto* e : selected) {
            if (e->mask || !std::binary_search(opaque.begin(), opaque.end(), e->serial)) continue;
            if (stable == opaque_serials_.size() || opaque_serials_[stable] != e->serial) break;
            ++stable;
            vertices += e->pos.size();
            indices += e->idx.size();
        }
        prefix_v = vertices;
        prefix_i = indices;
        if (raster_) casters_.resize(stable);
        positions_.resize(vertices);
        indices_.resize(indices);
        ++opaque_revision_;
        opaque_serials_ = std::move(opaque);
        for (auto* e : selected) {
            if (e->mask || !std::binary_search(opaque_serials_.begin(), opaque_serials_.end(), e->serial)) continue;
            if (stable) { --stable; continue; }
            if (raster_) recordCaster(*e, UINT(indices_.size()));
            uint32_t base = uint32_t(positions_.size() / 3);
            positions_.insert(positions_.end(), e->pos.begin(), e->pos.end());
            for (uint32_t i : e->idx) indices_.push_back(base + i);
        }
        static_vertices_ = positions_.size();
        static_indices_ = indices_.size();
        static_casters_ = casters_.size();
    }
    if (dynamic_changed) {
        positions_.resize(static_vertices_);
        indices_.resize(static_indices_);
        if (raster_) casters_.resize(static_casters_);
        for (auto* e : selected) {
            if (e->mask || !std::binary_search(dynamic.begin(), dynamic.end(), e->serial)) continue;
            if (raster_) recordCaster(*e, UINT(indices_.size()));
            uint32_t base = uint32_t(positions_.size() / 3);
            positions_.insert(positions_.end(), e->pos.begin(), e->pos.end());
            for (uint32_t i : e->idx) indices_.push_back(base + i);
        }
        ++dynamic_revision_;
        dynamic_serials_ = std::move(dynamic);
    }
    // A slot can be several frames behind. Only bytes unchanged across every intervening gather can still be reused
    // in that upload buffer: the static part's common start, or all of it when only the dynamic part changed.
    if (static_changed || dynamic_changed) {
        // The unchanged start of the static part is the same bytes in every slot for
        // DXR too: re-copying all of it made each refresh a multi-megabyte memcpy
        // per slot with refined meshes. The BLAS is still rebuilt from the whole range.
        const size_t keep_v = static_changed ? prefix_v : static_vertices_;
        const size_t keep_i = static_changed ? prefix_i : static_indices_;
        for (auto& slot : slots_) {
            slot.valid_vertices = std::min<uint64_t>(slot.valid_vertices, keep_v * sizeof(float));
            slot.valid_indices = std::min<uint64_t>(slot.valid_indices, keep_i * sizeof(uint32_t));
        }
    }
    if (cutout_changed) {
        ++cutout_revision_;
        cutout_serials_ = std::move(cutout);
        cpos_.clear(); cuv_.clear(); cidx_.clear(); ctri_.clear(); masks_.clear();
        std::unordered_map<const CutoutMask*, uint32_t> mask_ids;
        for (auto* e : selected) {
            if (!e->mask) continue;
            size_t t = e->idx.size() / 3;
            auto [mt, added] = mask_ids.try_emplace(e->mask.get(), uint32_t(masks_.size()));
            if (added) masks_.push_back(e->mask);
            uint32_t base = uint32_t(cpos_.size() / 3);
            cpos_.insert(cpos_.end(), e->pos.begin(), e->pos.end());
            cuv_.insert(cuv_.end(), e->uv.begin(), e->uv.end());
            for (uint32_t i : e->idx) cidx_.push_back(base + i);
            ctri_.insert(ctri_.end(), t, mt->second);
        }
    }
}

bool RtShadows::Ensure(ComPtr<ID3D12Resource>& r, uint64_t& have, uint64_t want, bool upload,
                       D3D12_RESOURCE_STATES state) {
    if (r && have >= want) return true;
    want = std::max<uint64_t>(want + want / 2, 64 << 10);  // room to grow
    if (r && release_) release_(std::move(r));
    r.Reset();
    D3D12_HEAP_PROPERTIES hp{upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = Buffer(want, upload ? D3D12_RESOURCE_FLAG_NONE
                                                : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)))) {
        have = 0;
        return false;
    }
    have = want;
    return true;
}

ID3D12PipelineState* RtShadows::Pipeline(DXGI_FORMAT fmt, int kind) {
    auto& pso = psos_[uint32_t(fmt) | uint32_t(kind) << 16];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs_->GetBufferPointer(), vs_->GetBufferSize()};
    ID3DBlob* ps = kind == 1 ? ps_trace_.Get() : kind == 2 ? ps_resolve_.Get() : ps_.Get();
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    auto& b = d.BlendState.RenderTarget[0];
    // colour times the shadow factor, alpha kept (the trace writes its own target whole)
    b.BlendEnable = kind != 1;
    b.SrcBlend = D3D12_BLEND_ZERO;
    b.DestBlend = D3D12_BLEND_SRC_COLOR;
    b.BlendOp = D3D12_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D12_BLEND_ZERO;
    b.DestBlendAlpha = D3D12_BLEND_ONE;
    b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.RenderTargetWriteMask = kind == 1 ? D3D12_COLOR_WRITE_ENABLE_ALL
                                        : D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                                              D3D12_COLOR_WRITE_ENABLE_BLUE;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = fmt;
    d.SampleDesc.Count = 1;
    if (kind == 3) {
        d.VS = {caster_->GetBufferPointer(),caster_->GetBufferSize()};
        d.PS = {};
        d.BlendState.RenderTarget[0].BlendEnable = FALSE;
        d.NumRenderTargets = 0;
        d.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
        d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        d.DepthStencilState.DepthEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    }
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) {
        LOGE("rt shadows: pipeline for format %u failed", uint32_t(fmt));
        return nullptr;
    }
    return pso.Get();
}

// Some drivers initialize their DXR builder on the first recorded build.
// Run a minimal indexed build during loading. Keep it separate from the
// live scene and retire its buffers with the loading frame's fence.
void RtShadows::WarmBuild(ID3D12GraphicsCommandList* cl) {
    ComPtr<ID3D12GraphicsCommandList4> list;
    if (!release_ || FAILED(cl->QueryInterface(IID_PPV_ARGS(&list)))) return;
    Slot tmp{};
    struct Triangle { float v[9]; uint32_t i[3]; };
    constexpr Triangle triangle{{0,0,0, 1,0,0, 0,1,0}, {0,1,2}};
    if (!Ensure(tmp.upload, tmp.upload_size, sizeof(triangle), true, D3D12_RESOURCE_STATE_GENERIC_READ)) return;
    void* mapped = nullptr;
    if (FAILED(tmp.upload->Map(0, nullptr, &mapped))) return;
    std::memcpy(mapped, &triangle, sizeof(triangle));
    tmp.upload->Unmap(0, nullptr);
    D3D12_RAYTRACING_GEOMETRY_DESC geo{};
    geo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geo.Triangles.VertexBuffer = {tmp.upload->GetGPUVirtualAddress(), 12};
    geo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geo.Triangles.VertexCount = geo.Triangles.IndexCount = 3;
    geo.Triangles.IndexBuffer = tmp.upload->GetGPUVirtualAddress() + sizeof(triangle.v);
    geo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
    build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    build.Inputs.NumDescs = 1;
    build.Inputs.pGeometryDescs = &geo;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
    dev_->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &info);
    if (!info.ResultDataMaxSizeInBytes ||
        !Ensure(tmp.blas, tmp.blas_size, info.ResultDataMaxSizeInBytes, false,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) ||
        !Ensure(tmp.scratch, tmp.scratch_size, info.ScratchDataSizeInBytes, false,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) return;
    build.DestAccelerationStructureData = tmp.blas->GetGPUVirtualAddress();
    build.ScratchAccelerationStructureData = tmp.scratch->GetGPUVirtualAddress();
    list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    release_(std::move(tmp.upload));
    release_(std::move(tmp.scratch));
    release_(std::move(tmp.blas));
}

void RtShadows::Apply(ID3D12GraphicsCommandList* cl, uint32_t slot, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt,
                      D3D12_GPU_DESCRIPTOR_HANDLE depth_srv, D3D12_CPU_DESCRIPTOR_HANDLE traced_srv, uint32_t w,
                      uint32_t h, const Params& p, const CloudConstants& cloud, bool shadows) {
    failure_ = "invalid target";
    if (!w || !h) return;
    if (raster_ && !shadows && !(app::Get().raster_planar && app::Get().rt_reflections && app::Get().modern_water)) return;
    Gather(p.vp);
    failure_ = "no opaque triangles";
    if (indices_.empty()) return;
    ComPtr<ID3D12GraphicsCommandList4> cl4;
    failure_ = "DXR command list unavailable";
    if (!raster_ && FAILED(cl->QueryInterface(IID_PPV_ARGS(&cl4)))) return;
    ID3D12PipelineState* pso = Pipeline(fmt, 0);
    failure_ = "shadow pipeline unavailable";
    if (!pso) return;
    failure_ = "scene allocation or map failed";
    Slot& s = slots_[slot % kSlots];

    // this frame's upload buffer: the opaque positions and indices, the alpha tested positions, their blob (indices,
    // texture coordinates, each triangle's mask, the mask table and the masks' bytes) and the instances
    const bool cutouts = !cidx_.empty();
    auto align = [](uint64_t v) { return (v + 255) & ~255ull; };
    auto a16 = [](uint64_t v) { return (v + 15) & ~15ull; };
    uint64_t vbytes = positions_.size() * sizeof(float);
    // Avoid moving every static index when a plane enters or leaves the scene.
    uint64_t ioff = raster_ ? (vbytes + 0xfffff) & ~0xfffffull : align(vbytes);
    uint64_t ibytes = indices_.size() * sizeof(uint32_t);
    uint64_t cpoff = align(ioff + ibytes);
    uint64_t cpbytes = cpos_.size() * sizeof(float);
    uint64_t blob = align(cpoff + cpbytes);
    // offsets inside the blob
    uint64_t b_uv = a16(cidx_.size() * 4), b_tri = a16(b_uv + cuv_.size() * 4), b_hdr = a16(b_tri + ctri_.size() * 4);
    uint64_t b_data = a16(b_hdr + masks_.size() * 8), mask_bytes = 0;
    for (const auto& m : masks_) mask_bytes += m->alpha.size();
    uint64_t instoff = align(blob + b_data + mask_bytes + 4);
    uint64_t total = raster_ ? ioff + ibytes : instoff + 3 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
    const bool reuse = app::Get().rt_reuse_scene && s.scene_revision == scene_revision_ && s.map && (raster_ || s.tlas);
    if (reuse) ++scene_reuses_; else ++scene_builds_;
    if (!reuse) {
        const bool reuse_opaque = app::Get().rt_reuse_scene && s.blas && opaque_revision_ != 0 &&
                                  s.opaque_revision == opaque_revision_;
        const bool reuse_cutout = app::Get().rt_reuse_scene && cutouts && s.cblas && cutout_revision_ != 0 &&
                                  s.cutout_revision == cutout_revision_;
        const size_t dyn_indices = indices_.size() - static_indices_;
        const bool dynamic = dyn_indices != 0;
        const bool reuse_dynamic = app::Get().rt_reuse_scene && dynamic && s.dblas && dynamic_revision_ != 0 &&
                                   s.dynamic_revision == dynamic_revision_;
        s.scene_revision = s.opaque_revision = s.cutout_revision = s.dynamic_revision = 0; // publish only after successful recording
        if (!s.map || s.upload_size < total) {
            s.valid_vertices = s.valid_indices = 0;
            s.map = nullptr;
            if (!Ensure(s.upload, s.upload_size, total, true, D3D12_RESOURCE_STATE_GENERIC_READ)) return;
            if (FAILED(s.upload->Map(0, nullptr, reinterpret_cast<void**>(&s.map)))) return;
        }
        if (s.index_offset != ioff) s.valid_indices = 0;
        if (s.valid_vertices < vbytes)
            std::memcpy(s.map + s.valid_vertices, positions_.data() + s.valid_vertices / sizeof(float),
                        vbytes - s.valid_vertices);
        if (s.valid_indices < ibytes)
            std::memcpy(s.map + ioff + s.valid_indices, indices_.data() + s.valid_indices / sizeof(uint32_t),
                        ibytes - s.valid_indices);
        // Four shadow maps and the planar mirror read this stream. Stage its
        // changed suffix once in local memory, falling back to upload on OOM.
        if (raster_) {
            const bool fresh = !s.raster_geometry || s.raster_capacity < total;
            if (Ensure(s.raster_geometry, s.raster_capacity, total, false, D3D12_RESOURCE_STATE_COPY_DEST)) {
                const uint64_t v = fresh ? 0 : s.valid_vertices;
                const uint64_t i = fresh ? 0 : s.valid_indices;
                if (v < vbytes || i < ibytes) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition.pResource = s.raster_geometry.Get();
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_GENERIC_READ;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    if (!fresh) cl->ResourceBarrier(1,&b);
                    if (v < vbytes) cl->CopyBufferRegion(s.raster_geometry.Get(),v,s.upload.Get(),v,vbytes-v);
                    if (i < ibytes) cl->CopyBufferRegion(s.raster_geometry.Get(),ioff+i,s.upload.Get(),ioff+i,ibytes-i);
                    std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
                    cl->ResourceBarrier(1,&b);
                }
            }
        }
        s.valid_vertices = vbytes;
        s.valid_indices = ibytes;
        s.index_offset = ioff;
        if (raster_) {
            s.scene_revision = scene_revision_;
        } else {
            if (cutouts) {
                std::memcpy(s.map + cpoff, cpos_.data(), cpbytes);
                uint8_t* bl = s.map + blob;
                std::memcpy(bl, cidx_.data(), cidx_.size() * 4);
                std::memcpy(bl + b_uv, cuv_.data(), cuv_.size() * 4);
                std::memcpy(bl + b_tri, ctri_.data(), ctri_.size() * 4);
                uint64_t at = 0;
                for (size_t k = 0; k < masks_.size(); k++) {
                    const CutoutMask* m = masks_[k].get();
                    uint32_t hdr[2] = {uint32_t(at), m->w | m->h << 16};
                    std::memcpy(bl + b_hdr + k * 8, hdr, 8);
                    std::memcpy(bl + b_data + at, m->alpha.data(), m->alpha.size());
                    at += m->alpha.size();
                }
            }
            D3D12_GPU_VIRTUAL_ADDRESS up = s.upload->GetGPUVirtualAddress();

            D3D12_RAYTRACING_GEOMETRY_DESC geo{};
            geo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geo.Triangles.VertexBuffer = {up, 12};
            geo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geo.Triangles.VertexCount = UINT(static_vertices_ / 3);
            geo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            geo.Triangles.IndexCount = UINT(static_indices_);
            geo.Triangles.IndexBuffer = up + ioff;
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottom{};
            bottom.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            bottom.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            bottom.NumDescs = 1;
            bottom.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            bottom.pGeometryDescs = &geo;
            // the alpha tested part: not opaque, so the shadow ray tests each triangle it meets against its mask
            D3D12_RAYTRACING_GEOMETRY_DESC cgeo = geo;
            cgeo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
            cgeo.Triangles.VertexBuffer = {up + cpoff, 12};
            cgeo.Triangles.VertexCount = UINT(cpos_.size() / 3);
            cgeo.Triangles.IndexCount = UINT(cidx_.size());
            cgeo.Triangles.IndexBuffer = up + blob;
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS cbottom = bottom;
            cbottom.pGeometryDescs = &cgeo;
            // the dynamic part: its indices follow the static ones and number the whole vertex stream
            D3D12_RAYTRACING_GEOMETRY_DESC dgeo = geo;
            dgeo.Triangles.VertexCount = UINT(positions_.size() / 3);
            dgeo.Triangles.IndexCount = UINT(dyn_indices);
            dgeo.Triangles.IndexBuffer = up + ioff + static_indices_ * sizeof(uint32_t);
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS dbottom = bottom;
            dbottom.pGeometryDescs = &dgeo;
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bi{}, ci{}, ti{}, di{};
            if (dynamic && !reuse_dynamic) dev_->GetRaytracingAccelerationStructurePrebuildInfo(&dbottom, &di);
            if (!reuse_opaque) dev_->GetRaytracingAccelerationStructurePrebuildInfo(&bottom, &bi);
            if (cutouts && !reuse_cutout) dev_->GetRaytracingAccelerationStructurePrebuildInfo(&cbottom, &ci);
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
            top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            top.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            top.NumDescs = 1 + (cutouts ? 1 : 0) + (dynamic ? 1 : 0);
            top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            top.InstanceDescs = up + instoff;
            dev_->GetRaytracingAccelerationStructurePrebuildInfo(&top, &ti);
            const auto as_state = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
            uint64_t scratch = std::max({bi.ScratchDataSizeInBytes, ci.ScratchDataSizeInBytes, ti.ScratchDataSizeInBytes});
            if ((!reuse_opaque && !Ensure(s.blas, s.blas_size, bi.ResultDataMaxSizeInBytes, false, as_state)) ||
                (cutouts && !reuse_cutout && !Ensure(s.cblas, s.cblas_size, ci.ResultDataMaxSizeInBytes, false, as_state)) ||
                !Ensure(s.tlas, s.tlas_size, ti.ResultDataMaxSizeInBytes, false, as_state) ||
                !Ensure(s.scratch, s.scratch_size, scratch, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
                (cutouts && !reuse_cutout && !Ensure(s.cscratch, s.cscratch_size, ci.ScratchDataSizeInBytes, false,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) ||
                (dynamic && !reuse_dynamic && (!Ensure(s.dblas, s.dblas_size, di.ResultDataMaxSizeInBytes, false, as_state) ||
                    !Ensure(s.dscratch, s.dscratch_size, di.ScratchDataSizeInBytes, false,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS)))) {
                return;
            }
            D3D12_RAYTRACING_INSTANCE_DESC inst[3] = {};
            inst[0].Transform[0][0] = inst[0].Transform[1][1] = inst[0].Transform[2][2] = 1;
            inst[0].InstanceMask = 0x01;  // the opaque world: what reflections and GI trace
            inst[0].AccelerationStructure = s.blas->GetGPUVirtualAddress();
            if (cutouts) {
                inst[1] = inst[0];
                inst[1].InstanceMask = 0x02;  // alpha tested: the shadows only
                inst[1].InstanceID = 1;
                inst[1].AccelerationStructure = s.cblas->GetGPUVirtualAddress();
            }
            if (dynamic) {
                // InstanceID: the first triangle of the dynamic part in the flat index stream, which the hit
                // shaders add to the primitive index
                auto& d = inst[cutouts ? 2 : 1];
                d = inst[0];
                d.InstanceID = UINT(static_indices_ / 3);
                d.AccelerationStructure = s.dblas->GetGPUVirtualAddress();
            }
            std::memcpy(s.map + instoff, inst, sizeof(inst));

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.Inputs = bottom;
            build.DestAccelerationStructureData = s.blas->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = s.scratch->GetGPUVirtualAddress();
            if (!reuse_opaque) cl4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
            else ++opaque_blas_reuses_;
            if (reuse_cutout) ++cutout_blas_reuses_;
            if (dynamic && !reuse_dynamic) {
                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC db{};
                db.Inputs = dbottom;
                db.DestAccelerationStructureData = s.dblas->GetGPUVirtualAddress();
                db.ScratchAccelerationStructureData = s.dscratch->GetGPUVirtualAddress();
                cl4->BuildRaytracingAccelerationStructure(&db, 0, nullptr);
            }
            if (cutouts && !reuse_cutout) {
                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC cb{};
                cb.Inputs = cbottom;
                cb.DestAccelerationStructureData = s.cblas->GetGPUVirtualAddress();
                cb.ScratchAccelerationStructureData = s.cscratch->GetGPUVirtualAddress();
                cl4->BuildRaytracingAccelerationStructure(&cb, 0, nullptr);
            }
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // no resource: every UAV write, the scratch and the BLAS
            cl4->ResourceBarrier(1, &uav);
            build.Inputs = top;
            build.DestAccelerationStructureData = s.tlas->GetGPUVirtualAddress();
            cl4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
            cl4->ResourceBarrier(1, &uav);
            s.scene_revision = scene_revision_;
            s.opaque_revision = opaque_revision_;
            s.cutout_revision = cutouts ? cutout_revision_ : 0;
            s.dynamic_revision = dynamic ? dynamic_revision_ : 0;
        }
    }
    const auto scene_up = raster_ && s.raster_geometry ? s.raster_geometry->GetGPUVirtualAddress()
                                                     : s.upload->GetGPUVirtualAddress();
    built_ = !raster_;
    scene_ = {raster_ ? 0 : s.tlas->GetGPUVirtualAddress(), scene_up, scene_up + ioff};
    failure_ = "scene only";
    if (!shadows) return;

    // the shadow pass
    struct {
        float inv_vp[16], sun[4], eye[4], size[4];
        uint32_t cut_at[4];
        float soft[4];
        float tune[4];
    } c;
    static_assert(sizeof(c) == 40 * 4);
    c.tune[0] = float(std::clamp(app::Get().rt_shadow_bias, 10u, 400u)) / 100.0f;
    c.tune[1] = float(std::min(app::Get().rt_shadow_filter, 200u)) / 100.0f;
    c.tune[2] = std::clamp(p.dome_clouds, 0.0f, 1.0f);
    c.tune[3] = 0;
    std::memcpy(c.inv_vp, p.inv_shadow_vp, sizeof(c.inv_vp));
    float len = std::sqrt(p.sun[0] * p.sun[0] + p.sun[1] * p.sun[1] + p.sun[2] * p.sun[2]);
    failure_ = "invalid sun direction";
    if (!std::isfinite(len) || len <= 1e-6f) return;
    for (int k = 0; k < 3; k++) c.sun[k] = p.sun[k] / len;
    c.sun[3] = p.sun[3];
    std::memcpy(c.eye, p.eye, sizeof(c.eye));
    c.size[0] = float(w);
    c.size[1] = float(h);
    c.size[2] = 1.0f / float(w);
    c.size[3] = 1.0f / float(h);
    c.cut_at[0] = uint32_t(b_uv);
    c.cut_at[1] = uint32_t(b_tri);
    c.cut_at[2] = uint32_t(b_hdr);
    c.cut_at[3] = uint32_t(b_data);
    std::memcpy(c.soft, p.soft, sizeof(c.soft));
    // soft: the trace into its own target, then the filter over the colour; else one hard ray a pixel
    bool soft = p.soft[3] > 0 && p.soft[0] > 0 && EnsureTraced(w, h);
    ID3D12PipelineState* trace = soft ? Pipeline(DXGI_FORMAT_R16G16B16A16_FLOAT, 1) : nullptr;
    ID3D12PipelineState* resolve = soft ? Pipeline(fmt, 2) : nullptr;
    soft = soft && trace && resolve;
    if (soft) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(traced_.Get(), &sv, traced_srv);
    }
    cl->SetGraphicsRootSignature(root_.Get());
    if (raster_) {
        auto* caster = Pipeline(DXGI_FORMAT_UNKNOWN,3);
        if (!caster) return;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition.pResource = atlas_.Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        cl->ResourceBarrier(1,&barrier);
        auto dsv = atlas_heap_->GetCPUDescriptorHandleForHeapStart();
        cl->ClearDepthStencilView(dsv,D3D12_CLEAR_FLAG_DEPTH,1,0,0,nullptr);
        cl->OMSetRenderTargets(0,nullptr,FALSE,&dsv);
        cl->SetPipelineState(caster);
        cl->SetGraphicsRootShaderResourceView(0,scene_up);
        cl->SetGraphicsRootShaderResourceView(4,scene_up+ioff);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_INDEX_BUFFER_VIEW ib{scene_up+ioff,UINT(ibytes),DXGI_FORMAT_R32_UINT};
        cl->IASetIndexBuffer(&ib);
        // Match LightBasis in the caster shader. Test the two light-space
        // axes only: off-camera geometry can still shadow a visible receiver.
        const float* z = c.sun;
        float x[3] = {z[2],0,-z[0]};
        if (std::abs(z[1]) >= .98f) { x[0]=0; x[1]=-z[2]; x[2]=z[1]; }
        float scale = 1.f/std::sqrt(x[0]*x[0]+x[1]*x[1]+x[2]*x[2]);
        for (float& value : x) value *= scale;
        const float y[3] = {z[1]*x[2]-z[2]*x[1],z[2]*x[0]-z[0]*x[2],z[0]*x[1]-z[1]*x[0]};
        constexpr float spans[] = {320,1440,6400,20000};
        for (int k=0;k<4;k++) {
            D3D12_VIEWPORT view{float(k*1024),0,1024,1024,0,1};
            D3D12_RECT rect{k*1024,0,(k+1)*1024,1024};
            cl->RSSetViewports(1,&view);
            cl->RSSetScissorRects(1,&rect);
            c.cut_at[0] = k;
            cl->SetGraphicsRoot32BitConstants(2,40,&c,0);
            const float limit = spans[k]*(.5f+1.f/1024.f)+.1f; // include texel snapping
            UINT first = 0, end = 0;
            for (const auto& range : casters_) {
                auto outside = [&](const float* axis) {
                    float center = 0, radius = 0;
                    for (int i=0; i<3; ++i) {
                        center += axis[i]*(range.center[i]-c.eye[i]);
                        radius += std::abs(axis[i])*range.extent[i];
                    }
                    return std::abs(center) > limit+radius;
                };
                if (outside(x) || outside(y)) continue;
                // Bridge small gaps to bound CPU draw overhead.
                if (end == 0 || range.first-end >= 3072) {
                    if (end > first) cl->DrawIndexedInstanced(end-first,1,first,0,0);
                    first = range.first;
                }
                end = range.first+range.count;
            }
            if (end > first) cl->DrawIndexedInstanced(end-first,1,first,0,0);
        }
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
        cl->ResourceBarrier(1,&barrier);
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        auto atlas_srv = traced_srv;
        atlas_srv.ptr += dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        dev_->CreateShaderResourceView(atlas_.Get(),&sv,atlas_srv);
    } else cl->SetGraphicsRootShaderResourceView(0, s.tlas->GetGPUVirtualAddress());
    cl->SetGraphicsRootDescriptorTable(1, depth_srv);
    cl->SetGraphicsRoot32BitConstants(2, 40, &c, 0);
    if (!raster_) cl->SetGraphicsRootShaderResourceView(4, scene_up + blob);
    cl->SetGraphicsRoot32BitConstants(3, 16, &cloud, 0);
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto to = [&](D3D12_RESOURCE_STATES want) {
        if (traced_state_ == want) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = traced_.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = traced_state_;
        b.Transition.StateAfter = want;
        cl->ResourceBarrier(1, &b);
        traced_state_ = want;
    };
    if (soft) {
        to(D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE trtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        cl->SetPipelineState(trace);
        cl->OMSetRenderTargets(1, &trtv, FALSE, nullptr);
        cl->DrawInstanced(3, 1, 0, 0);
        to(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->SetPipelineState(resolve);
    } else {
        cl->SetPipelineState(pso);
    }
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->DrawInstanced(3, 1, 0, 0);
    shadow_drawn_ = true;
    failure_ = nullptr;
}

bool RtShadows::EnsureTraced(uint32_t w, uint32_t h) {
    if (traced_ && traced_w_ == w && traced_h_ == h) return true;
    if (traced_ && release_) release_(std::move(traced_));
    traced_.Reset();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    traced_state_ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, traced_state_, nullptr,
                                             IID_PPV_ARGS(&traced_))))
        return false;
    dev_->CreateRenderTargetView(traced_.Get(), nullptr, rtv_heap_->GetCPUDescriptorHandleForHeapStart());
    traced_w_ = w;
    traced_h_ = h;
    return true;
}

}  // namespace gpu
