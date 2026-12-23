#pragma once
// Tall grass and moss (ground_cover with grass_blades or moss_blades): real blades and leaves over the green terrain,
// not the ground shader's painted ones. Mesh shader grass after AMD GPUOpen's "Procedural grass rendering" (mesh
// shaders): patches on a grid fixed in the world, each one an amplification shader thread that culls it and a mesh
// shader group that makes its blades as quadratic Bezier curves.
//
// The terrain draws that grow ground cover write a mask at the render size (kMaskFormat): their depth, the lit colour
// of the ground, how grassy it is and how mossy. Nothing is placed from the screen, though: the screen only feeds a
// world space field, and the blades are placed from the field alone. After the world, before the ray traced shadows
// and the upscale:
//   1. csclear, csfield (twice): the mask's ground goes into the field, kFieldLevels levels of kFieldN x kFieldN
//      texels around the camera, the finest kFieldTexel units a texel, each coarser twice as large (toroidal: a texel
//      knows its world cell, so one that has scrolled away reads as empty). Each texel keeps the ground's height at
//      its centre (from the plane of the pixel nearest that centre), its normal, colour, grass and moss, eased toward
//      each new sight of it. It is kept from frame to frame, so the ground under the blades does not move as the
//      camera does, and ground looked at a moment ago (under the screen's bottom edge) still has its grass.
//   2. asmain, an amplification thread per patch: nested square rings of patches around the camera, each ring's
//      patches twice the size of the one inside it. A patch is dropped beyond the distance, out of the view, or where
//      the field has no grass (moss), else handed to a mesh group.
//   3. msmain, mesh groups per patch, kBladesPerGroup blades a group of 8 vertices and 6 triangles (4 rows along
//      the curve): the amplification thread counts the blades the patch can hold and hands it as many groups as they
//      need, so none is ever dropped. A blade belongs to a cell of some level and has a rank; it is drawn where the distance's thinning
//      (keep = (d0/d)^2) is above its rank, and grows in from nothing as it passes, so blades thin out with distance
//      without popping and the same blade is the same in any ring. Its root, normal, colour and cover come from the
//      field at its own place. Wind (gpu/wind.h), the planes' wakes and explosions bend its tip.
// The field holds one height a column, so it cannot hold a wall, a cliff or an overhang. Those go into the surfaces
// (cssurf): a hash of world cells, each keeping a sample of the surface in it (point, normal, colour, cover), its cell
// larger with the distance (as the rings thin). Blades grow from them on the plane of the sample, in any direction
// the surface faces. The field takes ground up to about 45 degrees, the surfaces the rest, sharing a band between.
// A blade grows out along its ground's normal, turned toward the sky, and gravity bows it: one standing up is upright,
// one out of a wall arcs over and down, one under an overhang hangs.
// The pixel shader writes the colour and the blade flag (the ground's normal, read by the RT shadows and GI); a second
// pass blends the soft edges (not under an upscaler); a motion variant (MOTION) gives the upscalers each blade's sway.
#include <cstdint>

#include <dxgiformat.h>

namespace gpu::grass {

// x depth, y the colour (rgb8, halved) and the grass (8 bits at the top), z the moss (low 8 bits)
inline constexpr DXGI_FORMAT kMaskFormat = DXGI_FORMAT_R32G32B32A32_UINT;
inline constexpr uint32_t kBlasts = 8;
// the field: texels a side (a power of two), levels, the finest level's texel (world units), 32 bytes a texel
inline constexpr uint32_t kFieldN = 512;
inline constexpr uint32_t kFieldLevels = 9;
inline constexpr float kFieldTexel = 0.25f;
inline constexpr uint32_t kFieldBytes = 32;
// the patches: a ring's half side in its patches (even), the thinning's start in base cells (d0 = kKeep x cell; the
// rings need kRing >= 2 kKeep + 1), the most levels of rings, patches an amplification group
inline constexpr uint32_t kKeep = 36;
inline constexpr uint32_t kRing = 2 * kKeep + 2;
inline constexpr uint32_t kMaxRings = 12;
inline constexpr uint32_t kPatchGroup = 64;
inline constexpr uint32_t kBladesPerGroup = 32;
// the constants' rows before the wakes: vp 4, inv 4, eye, scr, field, kinds 2, wind 2, jitter, gusts 3, blasts 16,
// last frame's vp 4 and eye, rings, fade, surfaces
inline constexpr uint32_t kHeadRows = 43;
// the surfaces' hash (grass_blades.h kBody: kSurfBuckets, kSurfWays the same): slots, 32 bytes a slot, and the
// mesh groups a patch can take at most (its candidates over kBladesPerGroup)
inline constexpr uint32_t kSurfSlots = 65536 * 4;
inline constexpr uint32_t kSurfBytes = 32;

// the terrain's pixel shader: what it writes to the mask (after the ground cover's HLSL, which has mossNoise)
inline constexpr const char* kMaskHlsl = R"(
uint4 grassMaskOut(float3 albedo, float3 P, float fog, float3 col, float z) {
    // not by the fog: the game's fog goes by the view's depth, so a turn or a move of the camera changed how grassy
    // the same ground read. The mirrored ground the game draws under the sea for its reflection writes none.
    // Green: hue from yellow-green to blue-green (olive and dry grass in, sand and earth out), dark moss too
    float green = (albedo.g-.6*albedo.r-.4*albedo.b)/max(.06,albedo.g);
    float m = smoothstep(.04,.14,green)*smoothstep(.025,.08,albedo.g);
    float3 face = cross(ddx(P),ddy(P));
    float area = dot(face,face);
    if (area<1e-18 || m<.02 || P.y<-1) return uint4(asuint(z),0,0,0);
    // the grass: every green part, on any slope (the field takes the gentle ground, the surfaces walls and cliffs).
    // The moss: under it, thickest in the ground cover's own patches and cushions
    float mossy = smoothstep(.17,.70,mossNoise(P*.42)*.63+mossNoise(P*3.6)*.37);
    float grass = m;
    float moss = m*(.45+.55*mossy);
    uint3 c = uint3(saturate(col*.5)*255+.5);
    return uint4(asuint(z), c.r | (c.g<<8) | (c.b<<16) | (uint(saturate(grass)*255+.5)<<24),
                 uint(saturate(moss)*255+.5), 0);
}
)";

// the passes; WAKE_ROWS is defined before it (shaders.h kWakeRows), the airflow kernel (airflow.h) follows kHead
inline constexpr const char* kHead = R"(
cbuffer G : register(b0) {
    float4 vp[4];       // world to clip, rows (depth not reversed)
    float4 inv[4];      // clip to world
    float4 eye;         // xyz the camera, w the time
    float4 scr;         // width, height, 1/width, 1/height
    float4 fieldc;      // the finest texel (units), texels a side, levels, the coverage (grass_coverage, 1 = 100%)
    float4 kindc[2];    // grass, moss: base cell, height scale, the farthest, on (1) or off (0)
    float4 windc;       // the wind's direction xz, speed (m/s), sway
    float4 wind2;       // its gusts' fronts' speed, a pixel's angle, blasts, the variation (wind_variation, 0 to 2)
    float4 jit;         // xy jitter (clip), zw the blades' and leaves' thickness
    float4 gusts[3];    // start, duration, power (a fraction of the wind added), its direction off the wind's
    float4 blasts[16];  // pairs: place and size, then its age (s)
    float4 pvp[4];      // last frame's world to clip (the motion pass)
    float4 peye;        // xyz last frame's camera, w the seconds since
    float4 rings;       // a ring's half side (patches), grass's top ring, moss's top ring, kKeep
    float4 fadec;       // x 1 under an upscaler (a blade fades by a dither it resolves; else blended), y the frame
    float4 surfc;       // the surfaces: x the frame (24 bits), y 1 when emptied (a new level, a cut)
    float4 wake[WAKE_ROWS];
};
// the kind (0 grass, 1 moss) for the blades; for the field's passes 0 (nearest), 1 (write), the clear's 1 (reset)
cbuffer K : register(b1) { uint kind; };
Texture2D<uint4> mask : register(t0);
)";

inline constexpr const char* kBody = R"(
float4 WakeAt(float3 p) {
    uint n = min((uint)wake[0].w,12u);
    if (n==0 || any(p<wake[71].xyz) || any(p>wake[72].xyz)) return 0;
    float4 sum = 0;
    [loop] for(uint i=0;i<n;++i)
        sum += AirCapsule(p,wake[1+3*i],wake[2+3*i],wake[3+3*i]);
    sum.xyz *= min(1.0,45.0/max(length(sum.xyz),.001));
    sum.w = min(sum.w,.78);
    return sum;
}
// integer hashing (PCG 4D): the blades' numbers from their cells, exact at any distance from the origin
uint4 Pcg4(uint4 v) {
    v = v*1664525u+1013904223u;
    v.x += v.y*v.w; v.y += v.z*v.x; v.z += v.x*v.y; v.w += v.y*v.z;
    v ^= v>>16u;
    v.x += v.y*v.w; v.y += v.z*v.x; v.z += v.x*v.y; v.w += v.y*v.z;
    return v;
}
float4 Hash01(uint4 v) { return float4(Pcg4(v)>>8)*(1.0/16777216.0); }

// the surfaces: kSurfWays slots a bucket of the hash, a kind's cell at level L its base cell x 2^L, the level by the
// distance (d0 = kKeep base cells, as the rings), the next level fading in over the last 30% of each
static const uint kSurfBuckets = 65536u, kSurfWays = 4u, kSurfLevels = 16u, kSurfCand = 192u;
static const uint kSurfSlots = kSurfBuckets*kSurfWays;
float SurfCell(uint k, uint L) { return kindc[k].x*exp2((float)L); }
float SurfD0(uint k) { return rings.w*kindc[k].x; }
float SurfLevelW(uint k, uint L, float d) {
    float x = log2(max(d,1e-3)/SurfD0(k))-float(L);
    return (L==0 ? 1 : smoothstep(-.3,0,x))*(1-smoothstep(.7,1,x));
}
uint4 SurfHash(int3 c, uint L, uint k) { return Pcg4(uint4(uint(c.x),uint(c.y),uint(c.z),L|(k<<8)|(5u<<16))); }
// how much of a place the field takes by its ground's up (the rest the surfaces')
float FieldShare(float ny) { return smoothstep(.62,.75,ny); }
// a unit normal in 16 bits (octahedral)
uint OctPack(float3 n) {
    n /= abs(n.x)+abs(n.y)+abs(n.z)+1e-9;
    float2 e = n.xy;
    if (n.z<0) e = (1-abs(n.yx))*float2(n.x>=0 ? 1 : -1, n.y>=0 ? 1 : -1);
    uint2 q = uint2(saturate(e*.5+.5)*255+.5);
    return q.x|(q.y<<8);
}
float3 OctUnpack(uint v) {
    float2 e = float2(v&255u,(v>>8)&255u)/255.0*2-1;
    float3 n = float3(e,1-abs(e.x)-abs(e.y));
    float t = saturate(-n.z);
    n.x += n.x>=0 ? -t : t;
    n.y += n.y>=0 ? -t : t;
    return normalize(n);
}
// candidate j of a surface sample's blades: a point of the sample's plane over a square round it, kept if it falls
// in the sample's own cell (the cells tile the surface; about 24 a cell's area kept)
bool SurfRoot(float3 P, float3 n, int3 c, float cs, uint hc, uint j, out float3 root, out float4 s) {
    s = Hash01(uint4(hc,j,7u,0u));
    float3 T = normalize(cross(n,abs(n.y)<.9 ? float3(0,1,0) : float3(1,0,0))), B = cross(n,T);
    float2 uv = (s.xy*2-1)*1.42*cs;
    root = P+T*uv.x+B*uv.y;
    return all(floor(root/cs)==float3(c));
}
float4 ToClip(float3 p) {
    return float4(dot(vp[0],float4(p,1)),dot(vp[1],float4(p,1)),dot(vp[2],float4(p,1)),dot(vp[3],float4(p,1)));
}
// a pixel of the frame back into the world, the render's jitter taken off
float3 Unproject(float2 px, float d) {
    float4 h = float4(px.x*scr.z*2-1-jit.x, 1-px.y*scr.w*2-jit.y, 1-d, 1);
    float4 w = float4(dot(inv[0],h),dot(inv[1],h),dot(inv[2],h),dot(inv[3],h));
    return w.xyz/w.w;
}
// the field: a texel's first uint4 is its height, the distance it was seen from, and its world cell (the toroidal
// slot's owner: x whole, then z shifted over the bit that marks it written), so a slot reused far away never reads
// as the ground there
uint2 CellTag(int2 c) { return uint2(uint(c.x),(uint(c.y)<<1)|1u); }
bool CellIs(uint4 a, int2 c) { return all(a.zw==CellTag(c)); }
uint FieldSlot(uint L, int2 c) {
    uint N = (uint)fieldc.y;
    return (L*N+(uint(c.y)&(N-1)))*N+(uint(c.x)&(N-1));
}
)";

// the field's passes: csclear over every texel (the nearest pixel's key reset; kind 1 the field emptied too), then
// csfield over the mask twice, kind 0 finding each texel's pixel nearest its centre, kind 1 that pixel writing it
inline constexpr const char* kField = R"(
RWStructuredBuffer<uint4> fieldw : register(u0);
RWStructuredBuffer<uint> best : register(u1);

[numthreads(64,1,1)]
void csclear(uint id : SV_DispatchThreadID) {
    uint n = (uint)fieldc.y*(uint)fieldc.y*(uint)fieldc.z;
    if (id>=n) return;
    best[id] = 0xFFFFFFFFu;
    if (kind!=0) fieldw[id*2] = 0;
}

bool MaskPoint(int2 px, out float3 P, out uint4 m) {
    px = clamp(px,int2(0,0),int2(scr.xy)-1);
    m = mask.Load(int3(px,0));
    float d = asfloat(m.x);
    P = 0;
    if (!(d>0) || d>=1) return false;
    P = Unproject(float2(px)+.5,d);
    return all(isfinite(P));  // (a broken point taken nowhere: it fed the passes' loops)
}

// the surface's normal at a pixel: two pixels out each way on the same surface (one sided at an edge); 0 where it
// cannot tell. Either way round
float3 MaskNormal(int2 px, float3 P, float dist) {
    float lim = dist*.03+.3;
    float3 Pa, Pb;
    uint4 t;
    bool xr = MaskPoint(px+int2(2,0),Pa,t) && abs(length(Pa-eye.xyz)-dist)<lim;
    bool xl = MaskPoint(px-int2(2,0),Pb,t) && abs(length(Pb-eye.xyz)-dist)<lim;
    float3 a = xr && xl ? Pa-Pb : xr ? Pa-P : xl ? P-Pb : 0;
    bool yd = MaskPoint(px+int2(0,2),Pa,t) && abs(length(Pa-eye.xyz)-dist)<lim;
    bool yu = MaskPoint(px-int2(0,2),Pb,t) && abs(length(Pb-eye.xyz)-dist)<lim;
    float3 b = yd && yu ? Pa-Pb : yd ? Pa-P : yu ? P-Pb : 0;
    float3 c = cross(b,a);
    float len = length(c);
    return len>1e-8 ? c/len : 0;
}

[numthreads(8,8,1)]
void csfield(uint3 id : SV_DispatchThreadID) {
    int2 px = int2(id.xy);
    if (any(px>=int2(scr.xy))) return;
    float3 P;
    uint4 m;
    if (!MaskPoint(px,P,m) || P.y<-1) return;  // under the sea: the game's mirrored ground
    float dist = length(P-eye.xyz);
    float foot = max(dist*wind2.y,1e-5);
    if (!isfinite(dist) || !isfinite(foot)) return;
    // the ground's normal (up where it cannot tell). A wall, a cliff or an overhang is the surfaces' (cssurf), not a
    // height of the ground: left out, so the ground's heights by a wall stay the ground's
    float3 n = float3(0,1,0);
    float3 nc = MaskNormal(px,P,dist);
    if (dot(nc,nc)>.5) n = nc.y<0 ? -nc : nc;
    if (n.y<.55) return;
    uint N = (uint)fieldc.y, NL = min((uint)fieldc.z,16u);
    [loop] for (uint L=0; L<16u; ++L) {
        if (L>=NL) break;
        float tx = fieldc.x*exp2((float)L);
        // a level coarser than 64 pixels here is left to the finer ones (it would take thousands of pixels a texel);
        // one finer than half a pixel to the coarser
        if (L>0 && tx>64*foot) break;
        if (tx<.5*foot && L+1<NL) continue;
        // only some pixels where a texel covers many: a few candidates a texel, not thousands on one atomic
        int k = clamp((int)floor(log2(tx/(2*foot))),0,5);
        if (((uint(px.x)|uint(px.y))&((1u<<k)-1u))!=0) continue;
        int2 c = int2(floor(P.xz/tx));
        // inside the level's window around the camera only: past it the slot belongs to a nearer cell
        int2 cc = int2(floor(eye.xz/tx));
        if (any(abs(c-cc)>=int(N/2)-1)) continue;
        float2 ctr = (float2(c)+.5)*tx;
        uint key = asuint(length(P.xz-ctr));
        uint bi = FieldSlot(L,c);
        if (kind==0) {
            InterlockedMin(best[bi],key);
            continue;
        }
        if (best[bi]!=key) continue;
        uint4 a = fieldw[bi*2], b = fieldw[bi*2+1];
        float hc = P.y-(n.x*(ctr.x-P.x)+n.z*(ctr.y-P.z))/max(n.y,.25);
        hc = clamp(hc,P.y-2*tx,P.y+2*tx);
        float3 col = float3(m.y&255u,(m.y>>8)&255u,(m.y>>16)&255u)/255.0;
        float gr = (m.y>>24)/255.0, mo = (m.z&255u)/255.0;
        float2 nxz = n.xz;
        float nd = dist;
        if (CellIs(a,c)) {
            // eased toward each sight of it, faster from nearer: the ground under a blade never jumps
            float od = asfloat(a.y);
            float al = dist<od*.8 ? .5 : .12;
            hc = lerp(asfloat(a.x),hc,al);
            nd = lerp(od,dist,al);
            col = lerp(float3(b.x&255u,(b.x>>8)&255u,(b.x>>16)&255u)/255.0,col,al);
            gr = lerp((b.x>>24)/255.0,gr,al);
            mo = lerp((b.y&255u)/255.0,mo,al);
            nxz = lerp((float2((b.y>>8)&255u,(b.y>>16)&255u)-127.5)/127.5,nxz,al);
        }
        uint3 ci = uint3(saturate(col)*255+.5);
        uint2 ni = uint2(saturate(nxz*.5+.5)*255+.5);
        fieldw[bi*2] = uint4(asuint(hc),asuint(nd),CellTag(c));
        fieldw[bi*2+1] = uint4(ci.r | (ci.g<<8) | (ci.b<<16) | (uint(saturate(gr)*255+.5)<<24),
                               uint(saturate(mo)*255+.5) | (ni.x<<8) | (ni.y<<16), 0, 0);
    }
}

// after the writes, each texel checked against the frame: where the scene is seen well past the ground the field
// holds there (the sea, the sky or a valley behind it), that ground was taken from a wrong sight of it (a camera cut,
// a moving view) and the texel is emptied, so no grass floats in the air. Ground hidden behind something nearer stays
Texture2D<float> sdepth : register(t3);
[numthreads(64,1,1)]
void csvalid(uint id : SV_DispatchThreadID) {
    uint N = (uint)fieldc.y, NL = (uint)fieldc.z;
    if (id>=N*N*NL) return;
    uint4 a = fieldw[id*2];
    if ((a.w&1u)==0) return;
    float tx = fieldc.x*exp2((float)(id/(N*N)));
    int2 c = int2(int(a.z),int(a.w)>>1);
    float3 P = float3((float(c.x)+.5)*tx,asfloat(a.x),(float(c.y)+.5)*tx);
    float4 h = ToClip(P);
    if (h.w<.5) return;
    float2 ndc = h.xy/h.w+jit.xy;
    if (any(abs(ndc)>.98)) return;
    int2 px = int2(float2(ndc.x*.5+.5,.5-ndc.y*.5)*scr.xy);
    // the nearest scene depth (reversed: the largest) round it, so a ridge's edge against the sky keeps its grass
    int2 lim = int2(scr.xy)-1;
    float d = 0;
    [unroll] for (int k=0; k<9; ++k)
        d = max(d,sdepth.Load(int3(clamp(px+int2(k%3-1,k/3-1)*3,0,lim),0)));
    float dp = length(P-eye.xyz);
    float ds = d>0 ? length(Unproject(float2(px)+.5,d)-eye.xyz) : 1e9;
    if (ds>dp+3*tx+.5+dp*.02) fieldw[id*2] = 0;
}

// the surfaces: a slot is (tag (0 empty), point) then (colour, grass; moss, normal, level, kind; the distance it was
// seen from; the frame it was last seen). stag the slots' tags (claimed atomically), sbest the nearest pixel's key
RWStructuredBuffer<uint4> surfw : register(u2);
RWStructuredBuffer<uint> stag : register(u3);
RWStructuredBuffer<uint> sbest : register(u4);

// each slot before the writes: the key reset; emptied on a reset, when not seen for 30 s, or claimed and never written
[numthreads(64,1,1)]
void cssclear(uint id : SV_DispatchThreadID) {
    if (id>=kSurfSlots) return;
    sbest[id] = 0xFFFFFFFFu;
    uint t = stag[id];
    if (t==0) return;
    uint4 a = surfw[id*2], b = surfw[id*2+1];
    uint age = ((uint)surfc.x-b.w)&0xFFFFFFu;
    if (surfc.y>0 || a.x!=t || age>1800u) {
        stag[id] = 0;
        surfw[id*2] = 0;
    }
}

// a pixel of the mask on steep ground, a wall, a cliff or an overhang: its point, cover, normal (the side seen) and
// colour, false where it holds none
bool SurfPixel(int2 px, out float3 P, out float gr, out float mo, out float dist, out float foot, out float3 n,
               out float3 col) {
    uint4 m;
    gr = 0, mo = 0, dist = 0, foot = 0, n = 0, col = 0;
    if (!MaskPoint(px,P,m) || P.y<-1) return false;
    gr = (m.y>>24)/255.0, mo = (m.z&255u)/255.0;
    if (max(gr*kindc[0].w,mo*kindc[1].w)<.02) return false;
    dist = length(P-eye.xyz);
    foot = max(dist*wind2.y,1e-5);
    if (!isfinite(dist) || !isfinite(foot)) return false;
    n = MaskNormal(px,P,dist);
    if (dot(n,n)<.5 || any(!isfinite(n))) return false;
    if (dot(n,eye.xyz-P)<0) n = -n;  // the side seen
    if (FieldShare(n.y)>=.999) return false;
    col = float3(m.y&255u,(m.y>>8)&255u,(m.y>>16)&255u)/255.0;
    return true;
}

// a kind's levels at a distance: the level here and the next as it fades in (two at most)
uint SurfLevels(uint k, float dist, out uint L0) {
    float x = log2(max(dist,1e-3)/max(SurfD0(k),1e-6));
    L0 = 0;
    if (!isfinite(x)) return 0;
    x = clamp(x,0.,float(kSurfLevels-1));
    L0 = min((uint)x,kSurfLevels-1);
    return frac(x)>=.7 && L0+1<kSurfLevels ? 2u : 1u;
}

// the mask's pixels on steep ground, walls, cliffs and overhangs into their cells: each claims its cell's slot and
// keeps the nearest pixel to the cell's centre (the key: that distance's top 9 bits over the pixel's index), which
// cssurfw then writes. One pass a pixel: a second one a pixel, writing from it, hung the GPU here until Windows
// removed the device
[numthreads(8,8,1)]
void cssurf(uint3 id : SV_DispatchThreadID) {
    int2 px = int2(id.xy);
    if (any(px>=int2(scr.xy))) return;
    float3 P, n, col;
    float gr, mo, dist, foot;
    if (!SurfPixel(px,P,gr,mo,dist,foot,n,col)) return;
    uint pix = (uint(px.y)*uint(scr.x)+uint(px.x))&0x7FFFFFu;
    [unroll] for (uint k=0; k<2; ++k) {
        float cv = k==0 ? gr : mo;
        if (kindc[k].w<=0 || cv<.02 || dist>kindc[k].z*1.05) continue;
        uint L0;
        uint nl = SurfLevels(k,dist,L0);
        [unroll] for (uint li=0; li<2u; ++li) {
            if (li>=nl) break;
            uint L = L0+li;
            float cs = SurfCell(k,L);
            // a few pixels a cell, not hundreds on one atomic
            int sk = clamp((int)floor(log2(cs/(4*foot))),0,4);
            if (((uint(px.x)|uint(px.y))&((1u<<sk)-1u))!=0) continue;
            int3 c = int3(floor(P/cs));
            uint4 h = SurfHash(c,L,k);
            uint tag = h.x|1u, base = (h.y&(kSurfBuckets-1u))*kSurfWays, slot = 0xFFFFFFFFu;
            [unroll] for (uint w=0; w<kSurfWays; ++w) {
                if (slot==0xFFFFFFFFu) {
                    uint o;
                    InterlockedCompareExchange(stag[base+w],0u,tag,o);
                    if (o==0u || o==tag) slot = base+w;
                }
            }
            if (slot==0xFFFFFFFFu) continue;
            float rel = saturate(length(P-(float3(c)+.5)*cs)/(cs*.8661));
            InterlockedMin(sbest[slot],(min(uint(rel*511+.5),511u)<<23)|pix);
        }
    }
}

// each claimed slot written from its nearest pixel, eased toward each new sight as the field is
[numthreads(64,1,1)]
void cssurfw(uint id : SV_DispatchThreadID) {
    if (id>=kSurfSlots) return;
    uint key = sbest[id], tag = stag[id];
    if (key==0xFFFFFFFFu || tag==0) return;
    uint W = max((uint)scr.x,1u), pix = key&0x7FFFFFu;
    int2 px = int2(pix%W,pix/W);
    if (any(px>=int2(scr.xy))) return;
    float3 P, n, col;
    float gr, mo, dist, foot;
    if (!SurfPixel(px,P,gr,mo,dist,foot,n,col)) return;
    // which of the pixel's kinds and levels this slot is
    // (its own names: a loop's variables last the whole function in older HLSL, and k and L below had been
    // redefinitions, the shader failing and the grass and moss never drawn)
    uint fk = 2, fl = 0;
    [unroll] for (uint kk=0; kk<2; ++kk) {
        float cv = kk==0 ? gr : mo;
        if (kindc[kk].w<=0 || cv<.02 || dist>kindc[kk].z*1.05) continue;
        uint L0;
        uint nl = SurfLevels(kk,dist,L0);
        [unroll] for (uint li=0; li<2u; ++li) {
            if (li>=nl) break;
            uint lv = L0+li;
            uint4 h = SurfHash(int3(floor(P/SurfCell(kk,lv))),lv,kk);
            uint base = (h.y&(kSurfBuckets-1u))*kSurfWays;
            if ((h.x|1u)==tag && id>=base && id<base+kSurfWays) fk = kk, fl = lv;
        }
    }
    if (fk>1) return;
    uint k = fk, L = fl, slot = id;
    uint4 a = surfw[slot*2], b = surfw[slot*2+1];
    float3 q = P, nn = n, cl = col;
    float g2 = gr, m2 = mo, nd = dist;
    if (a.x==tag) {
        float od = asfloat(b.z);
        float al = dist<od*.8 ? .5 : .15;
        q = lerp(asfloat(a.yzw),P,al);
        nn = normalize(lerp(OctUnpack((b.y>>8)&0xFFFFu),n,al)+1e-5);
        cl = lerp(float3(b.x&255u,(b.x>>8)&255u,(b.x>>16)&255u)/255.0,col,al);
        g2 = lerp((b.x>>24)/255.0,gr,al);
        m2 = lerp((b.y&255u)/255.0,mo,al);
        nd = lerp(od,dist,al);
    }
    uint3 ci = uint3(saturate(cl)*255+.5);
    surfw[slot*2] = uint4(tag,asuint(q));
    surfw[slot*2+1] = uint4(ci.r | (ci.g<<8) | (ci.b<<16) | (uint(saturate(g2)*255+.5)<<24),
                            uint(saturate(m2)*255+.5) | (OctPack(nn)<<8) | (L<<24) | (k<<28),
                            asuint(nd), (uint)surfc.x);
}

// after the writes: a slot far off its level's distance (another level holds it now), past the farthest, or seen
// through in the frame (the surface is not there) is emptied
[numthreads(64,1,1)]
void cssvalid(uint id : SV_DispatchThreadID) {
    if (id>=kSurfSlots) return;
    uint t = stag[id];
    if (t==0) return;
    uint4 a = surfw[id*2], b = surfw[id*2+1];
    if (a.x!=t) return;
    uint L = (b.y>>24)&15u, k = (b.y>>28)&1u;
    float3 P = asfloat(a.yzw);
    float dp = length(P-eye.xyz);
    float x = log2(max(dp,1e-3)/SurfD0(k))-float(L);
    bool drop = x<-1.5 || x>2 || dp>kindc[k].z*1.15 || kindc[k].w<=0;
    if (!drop) {
        float4 h = ToClip(P);
        float2 ndc = h.xy/max(h.w,1e-6)+jit.xy;
        if (h.w>.5 && all(abs(ndc)<.98)) {
            int2 px = int2(float2(ndc.x*.5+.5,.5-ndc.y*.5)*scr.xy);
            int2 lim = int2(scr.xy)-1;
            float d = 0;
            [unroll] for (int q=0; q<9; ++q)
                d = max(d,sdepth.Load(int3(clamp(px+int2(q%3-1,q/3-1)*3,0,lim),0)));
            float ds = d>0 ? length(Unproject(float2(px)+.5,d)-eye.xyz) : 1e9;
            float cs = SurfCell(k,L);
            if (ds>dp+3*cs+.5+dp*.02) drop = true;
        }
    }
    if (drop) {
        stag[id] = 0;
        surfw[id*2] = 0;
    }
})";

inline constexpr const char* kDraw = R"(
StructuredBuffer<uint4> field : register(t1);
StructuredBuffer<uint4> surf : register(t2);

// the field at a world point: the finest level whose four texels around it are all known, blended bilinearly (a
// coarser one where the finer has only some). The ground's height, cover (grass, moss), normal and colour
struct Ground {
    float h;
    float2 cov;
    float3 n;
    float3 col;
};
bool FieldAt(float2 xz, out Ground g) {
    g.h = 0; g.cov = 0; g.n = float3(0,1,0); g.col = 0;
    uint NL = min((uint)fieldc.z,16u);
    if (any(!isfinite(xz))) return false;
    [loop] for (uint L=0; L<16u; ++L) {
        if (L>=NL) break;
        float tx = fieldc.x*exp2((float)L);
        float2 u = xz/tx-.5;
        int2 i = int2(floor(u));
        float2 f = u-float2(i);
        float ws = 0, h = 0;
        float2 cv = 0, nn = 0;
        float3 cl = 0;
        [unroll] for (uint q=0; q<4; ++q) {
            int2 o = int2(q&1u,q>>1);
            float w = (o.x!=0 ? f.x : 1-f.x)*(o.y!=0 ? f.y : 1-f.y);
            int2 c = i+o;
            uint s = FieldSlot(L,c);
            uint4 a = field[s*2];
            if (!CellIs(a,c)) continue;
            uint4 b = field[s*2+1];
            ws += w;
            h += asfloat(a.x)*w;
            cv += float2((b.x>>24)/255.0,(b.y&255u)/255.0)*w;
            nn += (float2((b.y>>8)&255u,(b.y>>16)&255u)-127.5)/127.5*w;
            cl += float3(b.x&255u,(b.x>>8)&255u,(b.x>>16)&255u)*w;
        }
        if (ws>.999 || (ws>.3 && L+1==NL)) {
            float r = 1/ws;
            g.h = h*r;
            g.cov = cv*r;
            nn *= r;
            g.n = float3(nn.x,sqrt(saturate(1-dot(nn,nn))),nn.y);
            g.col = cl*r*(2.0/255.0);  // the mask's colour is halved
            return true;
        }
    }
    return false;
}

// a blade stands on the ground the frame shows: a point a little under its root must be behind that ground (or what
// hides it) from the camera. Where the frame shows the sky, the sea or a far valley past that point, the field's
// height there came from a nearby cliff, ridge or pillar and the blade would float beside it in the air. The sink
// covers the field's error (a few pixels' worth); a root off the screen is kept. From the mask (the cover's terrain's
// depth, before any blade: the motion pass drops the same blades)
// the scene's surface at q's pixel no farther than q: q on or under what is drawn there (off screen or too near to
// tell: yes)
bool SurfaceAt(float3 q) {
    float4 h = ToClip(q);
    if (h.w<.05) return true;
    float2 ndc = h.xy/h.w+jit.xy;
    if (any(abs(ndc)>=.995)) return true;
    int2 px = clamp(int2(float2(ndc.x*.5+.5,.5-ndc.y*.5)*scr.xy),int2(0,0),int2(scr.xy)-1);
    float d = asfloat(mask.Load(int3(px,0)).x);
    if (!(d>0) || d>=1) return false;
    float ds = length(Unproject(float2(px)+.5,d)-eye.xyz), dq = length(q-eye.xyz);
    return ds<dq+.05+dq*.004;
}
// past a crest: the sky at q's pixel, or ground far beyond q (the next hill's, behind the ridge). Off screen or too
// near to tell: no. A field a little over the ground (its coarseness) only puts the ground a little beyond
bool PastCrest(float3 q) {
    float4 h = ToClip(q);
    if (h.w<.05) return false;
    float2 ndc = h.xy/h.w+jit.xy;
    if (any(abs(ndc)>=.995)) return false;
    int2 px = clamp(int2(float2(ndc.x*.5+.5,.5-ndc.y*.5)*scr.xy),int2(0,0),int2(scr.xy)-1);
    float d = asfloat(mask.Load(int3(px,0)).x);
    if (!(d>0) || d>=1) return true;
    float ds = length(Unproject(float2(px)+.5,d)-eye.xyz), dq = length(q-eye.xyz);
    return ds>dq+max(20.,dq*.3);
}
// a blade's root on the drawn ground: a point a little under it (3 pixels, for the field's coarseness and the
// jitter) on or under what is drawn there, and the point just under it (under a pixel) not past a crest. The first
// alone let a root float up to 3 pixels over a ridge against the sky (that point fell on the hillside below the crest)
bool GroundedN(float3 root, float3 n, float dist) {
    float px = dist*wind2.y;
    return SurfaceAt(root-n*(.15+3*px)) && !PastCrest(root-n*(.04+.6*px));
}
bool Grounded(float3 root, float dist) { return GroundedN(root,float3(0,1,0),dist); }

// the wind's direction at a point: the level's, swirled across the ground by broad eddies drifting downwind, so the
// grass of one hillside leans another way than the next and the pattern sweeps on (wind_variation, wind2.w)
float2 Turn(float2 d, float a) { float c = cos(a), s = sin(a); return float2(d.x*c-d.y*s,d.x*s+d.y*c); }
float2 WindDirAt(float2 xz, float t) {
    float var = wind2.w;
    if (var<=0) return windc.xy;
    float2 q = xz*.0045-windc.xy*windc.z*.0045*t;
    float a = .55*sin(q.x*1.3+sin(q.y*.9+t*.05)*1.7)+.35*sin(q.y*1.9-q.x*.7+t*.031)+.2*sin((q.x+q.y)*3.1+t*.11);
    return Turn(windc.xy,a*.8*var);
}

// how the wind, the planes' wakes and the explosions lean a blade at p: stiff 1 for grass, less for moss
float2 Lean(float3 p, float stiff, float phase, float t, out float flatten) {
    float2 dir = WindDirAt(p.xz,t), perp = float2(-dir.y,dir.x);
    float speed = windc.z;
    // the gusts as fronts sweeping over the ground, each along its own direction (gusts[i].w off the wind's), uneven
    // across it; their push leans the grass their way
    float gust = 0;
    float2 push = 0;
    [unroll] for (uint i=0;i<3;++i) {
        float2 gd = Turn(windc.xy,gusts[i].w);
        float tau = t-dot(p.xz-eye.xz,gd)/max(wind2.x,1.);
        float u = (tau-gusts[i].x)/max(gusts[i].y,.1);
        if (u>0 && u<1) {
            float e = sin(3.14159*u);
            float g = gusts[i].z*e*e*(.7+.3*sin(dot(p.xz,float2(-gd.y,gd.x))*.045+gusts[i].x));
            gust += g;
            push += gd*g;
        }
    }
    // eddies carried along with the wind: a slow roll over the field, not a shimmer
    float2 q = p.xz-dir*speed*.42*t;
    float eddy = .5*sin(dot(q,float2(.1,.065)))+.3*sin(dot(q,float2(-.17,.13))+1.7)+.2*sin(dot(q,float2(.3,-.23))+t*.45);
    // waves running downwind through the grass, the sweep a meadow shows in the wind (stronger with the variation)
    float wave = sin(dot(p.xz,dir)*.32-t*(1.1+speed*.1)+eddy*1.6)*.6+sin(dot(p.xz,dir)*.11-t*(.5+speed*.04)+q.y*.03)*.4;
    float v = speed*(1+gust)*(.85+.25*eddy)*(1+(.12+.18*saturate(wind2.w))*wave);
    float bend = .95*(1-exp(-v/11));
    float2 way = normalize(dir*(1+gust*.2)+push*.9+1e-5);
    float2 lean = way*bend*(1+.06*sin(t*(.9+v*.03)+phase*1.7));
    lean += perp*(.03+.07*saturate(v/20))*sin(t*(1.4+v*.05)+phase);
    // the blasts: a ring running out from each explosion, then a push away from it that rocks back and settles
    flatten = 0;
    uint nb = min((uint)wind2.z,8u);
    [loop] for (uint j=0;j<nb;++j) {
        float4 B = blasts[2*j];
        float age = blasts[2*j+1].x-(eye.w-t);
        float reach = 5+B.w*3.5;
        float2 d = p.xz-B.xz;
        float r = length(d)+1e-3;
        if (r>reach*1.6 || abs(p.y-B.y)>reach || age>4 || age<0) continue;
        float w = max(2.5,B.w*.8);
        float x = (r-age*75)/w;
        float ring = exp(-x*x)*exp(-age*1.2);
        float linger = (1-smoothstep(0,reach,r))*exp(-age/1.4)*(.65+.35*cos(age*8));
        lean += d/r*(ring*1.4+linger*.6)*saturate(B.w/3+.3);
        flatten = max(flatten,ring*.5);
    }
    float4 wf = WakeAt(p);
    lean += wf.xz*.095;
    flatten = max(flatten,saturate(abs(wf.y)*.05+wf.w));
    flatten *= windc.w;
    return lean*stiff*windc.w;
}

// the rings: level lv's patches are kindc.x x 2^lv units, a square of 2R a side centred on the camera (snapped to the
// next level's patches) less the square of the level inside it. The top level has no hole outside
float PatchSize(uint lv) { return kindc[kind].x*exp2((float)lv); }
uint TopRing() { return (uint)(kind==0 ? rings.y : rings.z); }

// a blade: blade k of level M's cell ci. Each level's cell owns the ranks [4^-(M+1), 4^-M) (the top level [0, 4^-M)),
// 18 blades (24 at the top), spread over the cell by its quadrants (k's base 4 digits, turned per cell) so no
// smaller patch holds more than a few of a larger cell's blades. Its place (xz), rank and numbers
static const uint kOwn = 18, kTopOwn = 24;
void BladeAt(uint M, int2 ci, uint k, out float2 xz, out float rank, out float4 s) {
    uint top = TopRing();
    uint cnt = M==top ? kTopOwn : kOwn;
    float hi = exp2(-2.0*M), lo = M==top ? 0 : hi*.25;
    s = Hash01(uint4(uint(ci.x),uint(ci.y),M|(kind<<8),k));
    uint perm = Pcg4(uint4(uint(ci.x),uint(ci.y),M|(kind<<8)|(1u<<16),77u)).x;
    rank = lo+(hi-lo)*(float(k)+s.w)/float(cnt);
    float S = PatchSize(M), sz = S;
    float2 o = 0;
    uint kk = k, depth = min(M,3u);
    for (uint d=0; d<depth; ++d) {
        uint q = ((kk&3u)+(perm>>(2*d)))&3u;
        kk >>= 2;
        sz *= .5;
        o += float2(q&1u,q>>1)*sz;
    }
    xz = float2(ci)*S+o+s.xy*sz;
}
// how much of the full density shows at distance d: all of it out to d0, then falling as 1/d^2 (as many blades a
// pixel far as near)
float Keep(float d) {
    float d0 = rings.w*kindc[kind].x;
    return min(1.0,d0*d0/max(d*d,1e-6));
}

// a mesh group's work: grp[i] the group's patch (its slot in cell[], or SURF the surface's slot) and which 32 of its
// blades. A patch takes as many groups as its candidates need: no blade dropped
static const uint kChunks = 8;  // 256 candidates at most (msmain's 2 a thread) over kBladesPerGroup
struct Payload {
    uint lv;
    int2 cell[64];
    uint grp[64*kChunks];
};

#ifndef MOTION
struct V {
    float4 pos : SV_Position;
    float3 col : COLOR0;
    float3 aa : TEXCOORD0;  // x across the blade from its middle, y the half width drawn solid, z coverage
    nointerpolation float3 gn : TEXCOORD1;  // the ground's normal at the blade (the blade flag's rgb)
    nointerpolation float fade : TEXCOORD2; // how far it has faded in (thinning in or out with distance)
};
#else
struct V {
    float4 pos : SV_Position;
    float3 cur : TEXCOORD0;   // clip xyw now, without jitter
    float3 prev : TEXCOORD1;  // clip xyw last frame
};
#endif

#ifdef AS_STAGE
groupshared Payload pl;
groupshared uint gsWave[2][64];

// the groups of the kept patches (surfaces) in order (the draw's order the same each frame: the soft edges blend
// alike): each thread's g groups, its payload entries made by put
uint GroupBase(uint tid, uint g, out uint all_) {
    uint lanes = WaveGetLaneCount(), wv = tid/lanes, nw = (64+lanes-1)/lanes;
    uint pre = WavePrefixSum(g), tot = WaveActiveSum(g);
    if (WaveIsFirstLane()) gsWave[0][wv] = tot;
    GroupMemoryBarrierWithGroupSync();
    uint base = 0;
    all_ = 0;
    for (uint w=0; w<nw; ++w) {
        if (w<wv) base += gsWave[0][w];
        all_ += gsWave[0][w];
    }
    return base+pre;
}

#ifndef SURF
// how many blades the patch's groups look at fall in it: its own cell's and each larger cell's inside it
uint PatchCandidates(uint lv, int2 pc) {
    uint top = TopRing();
    float S = PatchSize(lv);
    float2 plo = float2(pc)*S, phi = plo+S;
    uint cnt = lv==top ? kTopOwn : kOwn;
    [loop] for (uint M=lv+1; M<=top; ++M) {
        int2 ci = pc>>(M-lv);
        uint own = M==top ? kTopOwn : kOwn;
        [loop] for (uint k=0; k<own; ++k) {
            float2 xz;
            float rank;
            float4 s;
            BladeAt(M,ci,k,xz,rank,s);
            if (all(xz>=plo) && all(xz<phi)) cnt++;
        }
    }
    return cnt;
}

// a patch a thread: kept when it is in its ring (not the hole), within the distance, in view and on grass (moss)
[numthreads(64,1,1)]
void asmain(uint tid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    uint lv = gid.y, top = TopRing();
    int R = (int)rings.x, side = 2*R;
    uint idx = gid.x*64+tid;
    bool keep = false;
    int2 pc = 0;
    if (kindc[kind].w>0 && lv<=top && idx<uint(side*side)) {
        float S = PatchSize(lv);
        int2 bc = int2(round(eye.xz/(2*S)))*2;
        pc = bc-R+int2(idx%uint(side),idx/uint(side));
        keep = true;
        if (lv>0) {
            int2 hb = int2(round(eye.xz/S));
            if (all(pc>=hb-R/2) && all(pc<hb+R/2)) keep = false;
        }
        float2 lo = float2(pc)*S, hi = lo+S;
        float2 near = clamp(eye.xz,lo,hi);
        float far = kindc[kind].z;
        if (keep && length(near-eye.xz)>far) keep = false;
        if (keep) {
            // the field over the patch: a 3 x 3 of points for its cover and the height's range
            float cov = 0, hmin = 1e30, hmax = -1e30;
            [loop] for (uint q=0; q<9; ++q) {
                Ground g;
                if (!FieldAt(lo+float2(q%3u,q/3u)*.5*S,g)) continue;
                cov = max(cov,kind==0 ? g.cov.x : g.cov.y);
                hmin = min(hmin,g.h);
                hmax = max(hmax,g.h);
            }
            if (cov<.02) keep = false;
            if (keep) {
                // the box: the patch over that range, the tallest blade (leaning) above it, sloping ground between
                // the points below it
                float tall = kind==0 ? kindc[0].y*1.6 : kindc[1].y*.15;
                float y0 = hmin-.35*S-.5, y1 = hmax+.35*S+tall+.5;
                uint out0 = 0, out1 = 0, out2 = 0, out3 = 0, out4 = 0;
                [unroll] for (uint c=0; c<8; ++c) {
                    float3 p = float3((c&1u)!=0 ? hi.x : lo.x, (c&2u)!=0 ? y1 : y0, (c&4u)!=0 ? hi.y : lo.y);
                    float4 h = ToClip(p);
                    out0 += h.x<-h.w ? 1u : 0u;
                    out1 += h.x>h.w ? 1u : 0u;
                    out2 += h.y<-h.w ? 1u : 0u;
                    out3 += h.y>h.w ? 1u : 0u;
                    out4 += h.w<.01 ? 1u : 0u;
                }
                if (out0==8u || out1==8u || out2==8u || out3==8u || out4==8u) keep = false;
            }
        }
    }
    uint g = keep ? min((PatchCandidates(lv,pc)+31u)/32u,kChunks) : 0u;
    uint all_;
    uint at = GroupBase(tid,g,all_);
    if (keep) {
        pl.cell[tid] = pc;
        for (uint c2=0; c2<g; ++c2) pl.grp[at+c2] = tid|(c2<<8);
    }
    if (tid==0) pl.lv = lv;
    DispatchMesh(all_,1,1,pl);
}
#else
// a surface slot a thread: kept when it holds this kind, its level shows at its distance, within the distance and in
// view; as many groups as its candidates in its cell need
[numthreads(64,1,1)]
void asmain(uint tid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    uint id = gid.x*64+tid;
    uint g = 0;
    if (id<kSurfSlots && kindc[kind].w>0) {
        uint4 a = surf[id*2], b = surf[id*2+1];
        if (a.x!=0 && ((b.y>>28)&1u)==kind) {
            uint L = (b.y>>24)&15u;
            float3 P = asfloat(a.yzw), n = OctUnpack((b.y>>8)&0xFFFFu);
            float cs = SurfCell(kind,L);
            int3 c = int3(floor(P/cs));
            float d = length((float3(c)+.5)*cs-eye.xyz);
            float dn = max(d-cs*.87,1e-3), dfar = d+cs*.87;
            float d0 = SurfD0(kind);
            float xs = log2(dn/d0)-float(L), xe = log2(dfar/d0)-float(L);
            bool keep = dn<=kindc[kind].z && FieldShare(n.y)<.999 && xs<1 && (L==0 || xe>-.3);
            if (keep) {
                float tall = kind==0 ? kindc[0].y*1.6 : kindc[1].y*.15;
                float3 lo = float3(c)*cs-tall-.5, hi = lo+cs+2*tall+1;
                uint out0 = 0, out1 = 0, out2 = 0, out3 = 0, out4 = 0;
                [unroll] for (uint q=0; q<8; ++q) {
                    float3 p = float3((q&1u)!=0 ? hi.x : lo.x, (q&2u)!=0 ? hi.y : lo.y, (q&4u)!=0 ? hi.z : lo.z);
                    float4 h = ToClip(p);
                    out0 += h.x<-h.w ? 1u : 0u;
                    out1 += h.x>h.w ? 1u : 0u;
                    out2 += h.y<-h.w ? 1u : 0u;
                    out3 += h.y>h.w ? 1u : 0u;
                    out4 += h.w<.01 ? 1u : 0u;
                }
                if (out0==8u || out1==8u || out2==8u || out3==8u || out4==8u) keep = false;
            }
            if (keep) {
                uint hc = SurfHash(c,L,kind).z, cnt = 0;
                [loop] for (uint j=0; j<kSurfCand; ++j) {
                    float3 root;
                    float4 s;
                    if (SurfRoot(P,n,c,cs,hc,j,root,s)) cnt++;
                }
                g = min((cnt+31u)/32u,kChunks);
            }
        }
    }
    uint all_;
    uint at = GroupBase(tid,g,all_);
    for (uint c2=0; c2<g; ++c2) pl.grp[at+c2] = (id<<3)|c2;
    if (tid==0) pl.lv = 0;
    DispatchMesh(all_,1,1,pl);
}
#endif
#endif

#ifdef MS_STAGE
groupshared uint gsWave[2][64];

// the group's blades: up to kBladesPerGroup, from its candidates
groupshared float4 gsRoot[32];   // xyz the root on the ground, w the blade's height
groupshared float4 gsInfo[32];   // zw the cover, the keep
groupshared float3 gsN[32];      // the ground's normal (any way: a wall's, an overhang's)
groupshared uint4 gsId[32];      // the blade's cell, level and number (its numbers again: Hash01)
groupshared float3 gsCol[32];
groupshared float gsFade[32];    // how far it has faded in
groupshared float3 gsP0[32], gsP1[32], gsP2[32], gsSide[32];
groupshared float4 gsW[32];      // the foot's width, a pixel there, the shade's number, the flower (moss)
#ifdef MOTION
groupshared float3 gsQ0[32], gsQ1[32], gsQ2[32];
#endif

// the curve of a blade: its three control points and the ribbon's side, at the time tm
void Shape(uint b, float tm, out float3 p0, out float3 p1, out float3 p2, out float3 S3) {
    const bool moss = kind!=0;
    float4 R = gsRoot[b];
    uint4 id = gsId[b];
    float4 s = Hash01(uint4(id.x,id.y,id.z|(1u<<20),id.w));
    float3 n = gsN[b];
    float height = R.w;
    // grown out of its ground along the normal, turned toward the sky (grass much, moss hugging it): upright on the
    // flat, out and up from a wall, down from an overhang
    float3 U = normalize(n+float3(0,moss ? .25 : 1.2,0)+1e-5);
    p0 = R.xyz-U*(moss ? .01 : .02+.04*height);  // into the ground a little: no gap on a slope
    float flatten;
    float2 lean = Lean(p0+U*(height*.5),moss ? .18 : 1.,s.x*6.2831853,tm,flatten);
    float a = s.y*6.2831853;
    float2 d2 = float2(cos(a),sin(a));
    lean += d2*(moss ? .8+.6*s.w : .2+.35*s.w);
    height *= 1-.6*flatten;
    lean *= rsqrt(1+.35*dot(lean,lean));
    float l2 = dot(lean,lean);
    float3 L3 = float3(lean.x,0,lean.y);
    L3 -= U*dot(L3,U);
    // a quadratic Bezier: out along U, the tip out along the lean, and bowed by its weight: none standing up, a blade
    // out of a wall arcing over and down, one under an overhang hanging (moss, short and stiff, less)
    float up = 1-.38*l2;
    float sag = (moss ? .25 : .55)*saturate(1-U.y);
    float3 tip = normalize(U+float3(0,-sag,0))*up;
    p1 = p0+U*(up*.5*height);
    p2 = p0+(tip+L3)*height;
    // turned about its own axis: any way round, on any slope
    float yaw = s.z*6.2831853*7.0;
    float3 T = normalize(cross(U,abs(U.y)<.95 ? float3(0,1,0) : float3(1,0,0)));
    S3 = T*cos(yaw)+cross(U,T)*sin(yaw);
}

// a blade's height and fade from its weight (cover), its pass (thinning, the farthest), its distance; false when
// there is nothing to draw
bool Grow(float w, float pass, float dist, float cov, float sy, out float height, out float fade) {
    const bool moss = kind!=0;
    height = 0;
    fade = 0;
    if (w<.01 || pass<.004) return false;
    fade = smoothstep(0.,.55,pass);
    float grow = .3+.7*smoothstep(.1,1.,pass);
    height = moss ? kindc[1].y*(.035+.06*sy)*(.65+.35*cov) : kindc[0].y*(.55+.6*sy)*(.6+.4*cov);
    // shorter the farther it is, as a meadow looks toward the horizon: full by the camera, about half at the
    // farthest, without a step anywhere
    height *= .45+.55*exp(-2.2*dist/kindc[kind].z);
    height *= w*grow;
    // a few pixels tall at most: shrunk and faded out, not drawn as slivers that crawl over the pixels
    float pixel = dist*wind2.y;
    float px = smoothstep(1.,2.5,height/max(pixel,1e-6));
    height *= .5+.5*px;
    fade *= px;
    return height>=.004 && fade>=.01;
}

[outputtopology("triangle")]
[numthreads(128,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, in payload Payload ip,
            out vertices V verts[256], out indices uint3 tris[192]) {
    const bool moss = kind!=0;
    uint e = ip.grp[gid];
#ifndef SURF
    uint lv = ip.lv, top = TopRing();
    int2 pc = ip.cell[e&255u];
    uint chunk = e>>8;
    float S = PatchSize(lv);
    float2 plo = float2(pc)*S, phi = plo+S;
    // the candidates: the patch's own cell's blades, then each larger cell's around it (those that fall inside);
    // 18 + 18 x 10 + 24 at most (the 12 rings): within the 256 two a thread
    uint own = lv==top ? kTopOwn : kOwn;
    uint total = own+(lv<top ? kOwn*(top-lv-1)+kTopOwn : 0u);
#else
    uint sid = e>>3, chunk = e&7u;
    uint4 sa = surf[sid*2], sb = surf[sid*2+1];
    uint L = (sb.y>>24)&15u;
    float3 SP = asfloat(sa.yzw), SN = OctUnpack((sb.y>>8)&0xFFFFu);
    float cs = SurfCell(kind,L);
    int3 sc = int3(floor(SP/cs));
    uint hc = SurfHash(sc,L,kind).z;
    float scov = moss ? (sb.y&255u)/255.0 : (sb.x>>24)/255.0;
    float3 scol = float3(sb.x&255u,(sb.x>>8)&255u,(sb.x>>16)&255u)*(2.0/255.0);  // the mask's colour is halved
    float sshare = 1-FieldShare(SN.y);
    uint total = kSurfCand;
#endif
    bool take[2];
    float4 cR[2], cI[2];
    float3 cN[2];
    uint4 cId[2];
    float3 cC[2];
    float cF[2];
    [unroll] for (uint r=0; r<2; ++r) {
        take[r] = false;
        cR[r] = 0; cI[r] = 0; cN[r] = float3(0,1,0); cId[r] = 0; cC[r] = 0; cF[r] = 0;
        uint j = tid+128*r;
        if (j>=total) continue;
#ifndef SURF
        uint M, k;
        if (j<own) {
            M = lv, k = j;
        } else {
            uint jj = j-own, a = jj/kOwn;
            if (lv+1+a<top) M = lv+1+a, k = jj%kOwn;
            else M = top, k = jj-kOwn*(top-lv-1);
        }
        int2 ci = pc>>(M-lv);
        float2 xz;
        float rank;
        float4 s;
        BladeAt(M,ci,k,xz,rank,s);
        if (any(xz<plo) || any(xz>=phi)) continue;
        Ground g;
        if (!FieldAt(xz,g) || g.h<-1) continue;
        float cov = moss ? g.cov.y : g.cov.x;
        float3 root = float3(xz.x,g.h,xz.y);
        float dist = length(root-eye.xyz);
        float far = kindc[kind].z;
        if (dist>far) continue;
        float kp = Keep(dist);
        float4 s2 = Hash01(uint4(uint(ci.x),uint(ci.y),M|(kind<<8)|(2u<<16),k));
        // the weight: past its rank by the distance's thinning, on enough cover, on the field's share of the slope
        // (steeper is the surfaces'), inside the range; each a soft limit, the blade growing or shrinking with it
        float w = saturate((cov*1.4*fieldc.w-s2.x)/.2)*FieldShare(g.n.y);
        // its passing in and out: the distance's thinning past its rank, and the farthest edge. A blade coming in
        // fades in while still short (the first 55% of it), then grows on to its height; going out, the reverse
        float pass = saturate((kp-rank)/(.35*rank+1e-7))*(1-smoothstep(far*.8,far,dist));
        float height, fade;
        if (!Grow(w,pass,dist,cov,s2.y,height,fade)) continue;
        if (!Grounded(root,dist)) continue;
        cN[r] = g.n;
        cId[r] = uint4(uint(ci.x),uint(ci.y),M|(kind<<8),k);
        cC[r] = g.col;
#else
        float3 root;
        float4 s;
        if (!SurfRoot(SP,SN,sc,cs,hc,j,root,s)) continue;
        float dist = length(root-eye.xyz);
        float far = kindc[kind].z;
        if (dist>far) continue;
        float4 s2 = Hash01(uint4(hc,j,8u,kind));
        float d0 = SurfD0(kind);
        float kp = min(1.0,d0*d0/max(dist*dist,1e-6));
        float w = saturate((scov*1.4*fieldc.w-s2.x)/.2)*sshare;
        // its level's share at its distance past its rank (the next level's blades coming in as these go)
        float pass = saturate((SurfLevelW(kind,L,dist)-s2.z)/.25)*(1-smoothstep(far*.8,far,dist));
        float height, fade;
        if (!Grow(w,pass,dist,scov,s2.y,height,fade)) continue;
        if (!GroundedN(root,SN,dist)) continue;
        float cov = scov;
        cN[r] = SN;
        cId[r] = uint4(hc,j,L|(kind<<8)|(1u<<15),sid);
        cC[r] = scol;
#endif
        take[r] = true;
        cR[r] = float4(root,height);
        cI[r] = float4(0,0,cov,kp);
        cF[r] = fade;
    }
    // compacted in the candidates' order (the same blades in the same slots each frame)
    uint lanes = WaveGetLaneCount(), wv = tid/lanes, nw = (128+lanes-1)/lanes;
    uint pre0 = WavePrefixCountBits(take[0]), tot0 = WaveActiveCountBits(take[0]);
    uint pre1 = WavePrefixCountBits(take[1]), tot1 = WaveActiveCountBits(take[1]);
    if (WaveIsFirstLane()) gsWave[0][wv] = tot0, gsWave[1][wv] = tot1;
    GroupMemoryBarrierWithGroupSync();
    uint b0 = 0, b1 = 0, a0 = 0, a1 = 0;
    for (uint w=0; w<nw; ++w) {
        if (w<wv) b0 += gsWave[0][w], b1 += gsWave[1][w];
        a0 += gsWave[0][w];
        a1 += gsWave[1][w];
    }
    // this group's 32 of them (its chunk): the patch's others are its other groups'
    uint lo = chunk*32u;
    uint slot0 = b0+pre0-lo, slot1 = a0+b1+pre1-lo;  // (wrapping past 0 when before the chunk: out of range)
    if (take[0] && slot0<32) {
        gsRoot[slot0] = cR[0], gsInfo[slot0] = cI[0], gsId[slot0] = cId[0], gsCol[slot0] = cC[0], gsFade[slot0] = cF[0];
        gsN[slot0] = cN[0];
    }
    if (take[1] && slot1<32) {
        gsRoot[slot1] = cR[1], gsInfo[slot1] = cI[1], gsId[slot1] = cId[1], gsCol[slot1] = cC[1], gsFade[slot1] = cF[1];
        gsN[slot1] = cN[1];
    }
    uint n = a0+a1>lo ? min(a0+a1-lo,32u) : 0u;
    GroupMemoryBarrierWithGroupSync();
    // each blade's curve, once
    if (tid<n) {
        float3 p0, p1, p2, S3;
        Shape(tid,eye.w,p0,p1,p2,S3);
        gsP0[tid] = p0; gsP1[tid] = p1; gsP2[tid] = p2; gsSide[tid] = S3;
#ifdef MOTION
        Shape(tid,eye.w-peye.w,p0,p1,p2,S3);
        gsQ0[tid] = p0; gsQ1[tid] = p1; gsQ2[tid] = p2;
#endif
        float4 R = gsRoot[tid], I = gsInfo[tid];
        uint4 id = gsId[tid];
        float4 s = Hash01(uint4(id.x,id.y,id.z|(3u<<20),id.w));
        float pixel = length(R.xyz-eye.xyz)*wind2.y;
        // the width: the blades' own, wider where the distance thinned them (up to 3x: the cover holds), at least
        // 1.6 pixels at the foot (moss 1.5), solid
        float comp = min(rsqrt(max(I.w,1e-4)),3.0);
        float wb = moss ? max(min(.016*(.75+.5*s.y)*sqrt(kindc[1].y)*jit.w,R.w*.7*jit.w)*comp,1.5*pixel)
                        : max(min(.045*sqrt(kindc[0].y)*(.8+.4*s.y)*jit.z,R.w*.3*jit.z)*comp,1.6*pixel);
        float flower = 0;
        if (moss) {
            float4 f = Hash01(uint4(uint(int(floor(R.x*.4))),uint(int(floor(R.z*.4))),9u,kind));
            flower = f.x<.07 && s.x>.72 ? 1 : 0;
        }
        gsW[tid] = float4(wb,pixel,s.y,flower);
    }
    SetMeshOutputCounts(n*8,n*6);
    GroupMemoryBarrierWithGroupSync();
    // the vertices: 4 rows up the curve, 2 a row
    static const float kGrassW[4] = {1,.68,.36,0};
    static const float kMossW[4] = {.45,1,.72,0};
    [unroll] for (uint rv=0; rv<2; ++rv) {
        uint v = tid+128*rv;
        if (v>=n*8) continue;
        uint b = v>>3, row = (v&7u)>>1;
        float edge = (v&1u)!=0 ? .5 : -.5;
        float t = float(row)/3.0;
        float3 p0 = gsP0[b], p1 = gsP1[b], p2 = gsP2[b], S3 = gsSide[b];
        float4 W = gsW[b];
        float3 B = lerp(lerp(p0,p1,t),lerp(p1,p2,t),t);
        float width = W.x*(moss ? kMossW[row] : kGrassW[row]);
        float pixel = W.y;
        // drawn a pixel wider on each side than it is, never thinner than a pixel: the pixel shader fades the edge
        // (Coverage) and the thin tip fades to nothing rather than break into stairs
        float solid = max(width,pixel);
        float drawn = solid+2*pixel;
        float3 p = B+S3*drawn*edge;
        V o;
        float4 q = ToClip(p);
#ifdef MOTION
        float3 Q = lerp(lerp(gsQ0[b],gsQ1[b],t),lerp(gsQ1[b],gsQ2[b],t),t)+S3*drawn*edge;
        o.cur = q.xyw;
        float4 c = float4(dot(pvp[0],float4(Q,1)),dot(pvp[1],float4(Q,1)),dot(pvp[2],float4(Q,1)),dot(pvp[3],float4(Q,1)));
        o.prev = c.xyw;
#else
        o.aa = float3(drawn*edge,solid*.5,width/solid);
        o.gn = gsN[b];
        o.fade = gsFade[b];
        float3 ground = gsCol[b];
        if (moss) {
            // moss on rock: the rock's light and shade, a moss green's hue (not the rock's purple or grey)
            float lum = dot(ground,float3(.3,.59,.11));
            ground = lerp(ground,float3(.36,.5,.17)*(lum/.45),.65);
            float shade = lerp(.62,1.28,t)*(.86+.28*W.z);
            o.col = ground*shade*lerp(float3(.95,1.06,.9),float3(1.04,1.12,.82),t);
            if (W.w>0 && t>.6) o.col = lerp(o.col,float3(1,.76,.86)*lum*2.3,.85);  // a few in flower
        } else {
            float shade = lerp(.5,1.18,t)*(.86+.28*W.z);
            o.col = ground*shade*lerp(float3(1,1,1),float3(1.1,1.08,.8),t*t);
        }
#endif
        q.xy += jit.xy*q.w;
        q.z = q.w-q.z;  // the frame's depth is reversed
        o.pos = q;
        verts[v] = o;
    }
    // the triangles: 3 quads a blade
    [unroll] for (uint r2=0; r2<2; ++r2) {
        uint p = tid+128*r2;
        if (p>=n*6) continue;
        uint b = p/6u, qd = p%6u, o = b*8u+(qd>>1)*2u;
        tris[p] = (qd&1u)!=0 ? uint3(o+3,o+2,o+1) : uint3(o,o+1,o+2);
    }
}
#endif

#ifdef MOTION
// the motion pass, into the upscalers' motion: each blade's place last frame less its place now, in render pixels
float2 psmotion(V i) : SV_Target {
    float2 cur = i.cur.xy/max(i.cur.z,1e-6), prev = i.prev.z>1e-6 ? i.prev.xy/i.prev.z : cur;
    float2 mv = prev-cur;
    return float2(mv.x*.5*scr.x,-mv.y*.5*scr.y);
}
#else
// the blade's coverage of the pixel: its distance in pixels from the true edge, fully covered a half pixel inside
float Coverage(V i) {
    float d = (i.aa.y-abs(i.aa.x))/max(fwidth(i.aa.x),1e-7);
    return saturate(d+.5)*i.aa.z;
}
// the colour, and the blade flag (rgb the ground's normal at the blade, a the coverage), which the RT shadows,
// occlusion and bounce light read so a thin blade takes the ground's facing
struct G { float4 c : SV_Target0; float4 f : SV_Target1; };
// a fading blade: under an upscaler, kept in a share of its pixels that changes each frame (interleaved gradient
// noise), which the upscaler resolves into the fade; else drawn whole by the edge pass, blended by its fade
bool Faded(V i) {
    if (i.fade>=.999) return false;
    if (fadec.x<=0) return true;
    float2 q = i.pos.xy+5.588238*float(uint(fadec.y)&63u);
    return frac(52.9829189*frac(dot(q,float2(.06711056,.00583715))))>=i.fade;
}
G psmain(V i) {
    if (Coverage(i)<.5 || Faded(i)) discard;
    G o;
    o.c = float4(i.col,1);
    o.f = float4(i.gn*.5+.5,1);
    return o;
}
// the edge pass, after: the rest, blended over what is there by its coverage
G psedge(V i) {
    float c = Coverage(i), a = c*i.fade;
    if (a<.03 || (c>=.5 && i.fade>=.999)) discard;
    G o;
    o.c = float4(i.col,a);
    o.f = float4(i.gn*.5+.5,a);
    return o;
}
#endif

// grass_debug: the field under each pixel of ground (green the grass, blue the moss), a faint red where the field
// has nothing there. Steady here as the camera moves: the blades placed from it are too
float4 vsdebug(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id<<1)&2,id&2);
    return float4(uv*float2(2,-2)+float2(-1,1),0,1);
}
float4 psdebug(float4 pos : SV_Position) : SV_Target {
    uint4 m = mask.Load(int3(pos.xy,0));
    float d = asfloat(m.x);
    if (!(d>0) || d>=1) return 0;
    float3 P = Unproject(pos.xy,d);
    Ground g;
    if (!FieldAt(P.xz,g)) return float4(1,0,0,.25);
    return float4(0,g.cov.x,g.cov.y,.7*max(g.cov.x,g.cov.y));
}
)";

}  // namespace gpu::grass
