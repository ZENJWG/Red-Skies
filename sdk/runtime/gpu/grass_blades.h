#pragma once
// Tall grass and moss (ground_cover with grass_blades or moss_blades): real blades and leaves over the green terrain,
// not the ground shader's painted ones.
//
// The terrain draws that grow ground cover also write a mask at the render size (kMaskFormat): their depth, the lit and
// fogged colour of the ground, how grassy it is (the shader's green test on flat ground) and how mossy (its moss
// patches, on steeper ground too). After the world, before the ray traced shadows and the upscale:
//   1. csmain, a thread for each S x S block of the screen: the ground under the block's centre, and for each kind the
//      clumps of its world grid around it whose root falls in the block. A clump belongs to exactly one block (the one
//      its root is seen in), so none is drawn twice, and the grids are fixed in the world, so the blades stay put as the
//      camera moves. Far away a grid's cells double (levels), so a cell is never smaller than a block on screen. Blocks
//      on the screen's edges also take the clumps whose roots lie just outside it: tall blades rooted below the bottom
//      edge still reach up into the picture. Grass clumps go to the first half of the buffer, moss to the second, each
//      counted into its own indirect draw.
//   2. vs/psmain, drawn indirectly, kind by kind (the root constant), an instance per clump. Grass: curved blades from
//      root to tip. Moss: a cushion of small round leaves splayed out from the clump's middle, now and then in flower.
//      Both are coloured from the ground they grow out of (lit, shadowed and fogged as it is), darker at the root and
//      lighter at the tip, and move with the wind (gpu/wind.h: its direction, speed and gusts sweeping over the ground
//      as fronts, eddies carried along), the planes' wakes and the blasts of explosions (a ring running out, then a
//      push away that rocks back). They write depth (the upscaler's history follows them, the ray traced shadows fall
//      on them).
#include <cstdint>

#include <dxgiformat.h>

namespace gpu::grass {

// x depth, y the colour (rgb8, halved) and the grass (8 bits at the top), z the moss (low 8 bits)
inline constexpr DXGI_FORMAT kMaskFormat = DXGI_FORMAT_R32G32B32A32_UINT;
inline constexpr uint32_t kCapacity = 262144;  // clumps a frame, of each kind
inline constexpr uint32_t kRootBytes = 32;
inline constexpr uint32_t kVertsPerBlade = 21;  // three quads and the tip
inline constexpr uint32_t kBlasts = 8;
// the constants' rows before the wakes: vp 4, inv 4, eye, scr, grid, kinds 2, wind 2, jitter, gusts 3, blasts 16,
// last frame's vp 4 and eye
inline constexpr uint32_t kHeadRows = 40;

// the terrain's pixel shader: what it writes to the mask (after the ground cover's HLSL, which has mossNoise)
inline constexpr const char* kMaskHlsl = R"(
uint4 grassMaskOut(float3 albedo, float3 P, float fog, float3 col, float z) {
    float green = (albedo.g-.66*albedo.r-.34*albedo.b)/max(.08,albedo.g);
    float m = smoothstep(.05,.17,green)*smoothstep(.06,.19,albedo.g)*saturate(fog);
    float3 face = cross(ddx(P),ddy(P));
    float area = dot(face,face);
    if (area<1e-18 || m<.02) return uint4(asuint(z),0,0,0);
    float ny = abs(face.y)*rsqrt(area);
    // the moss: the ground cover's own patches and cushions, on steeper ground as well
    float mossy = smoothstep(.17,.70,mossNoise(P*.42)*.63+mossNoise(P*3.6)*.37);
    float moss = m*(.3+.7*mossy)*smoothstep(.1,.32,ny);
    // the grass: flat ground, in meadows and thinner patches large enough to read from the air, thinner in the moss
    float grass = m*smoothstep(.36,.62,ny)*(.7+.3*smoothstep(.2,.75,mossNoise(P*.045)))*(1-.35*mossy);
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
    float4 grid;        // block size S, blocks across, blocks down, capacity (of each kind)
    float4 kindc[2];    // grass, moss: base cell, height scale, the farthest, blades a clump
    float4 windc;       // the wind's direction xz, speed (m/s), sway
    float4 wind2;       // its gusts' fronts' speed, a pixel's angle, blasts, 0
    float4 jit;         // jitter (clip)
    float4 gusts[3];    // start, duration, power (a fraction of the wind added)
    float4 blasts[16];  // pairs: place and size, then its age (s)
    float4 pvp[4];      // last frame's world to clip (the motion pass)
    float4 peye;        // xyz last frame's camera, w the seconds since
    float4 wake[WAKE_ROWS];
};
struct Root {
    float4 pos;   // xyz the clump's root, w its cell
    uint4 data;   // x the mask's colour and grass, y normal xz (snorm16), z seed, w the moss (low 8) and level (<< 8)
};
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
float4 hash4(float3 p) {
    float4 q = frac(p.xyzx*float4(.1031,.1030,.0973,.1099));
    q += dot(q,q.wzxy+33.33);
    return frac((q.xxyz+q.yzzw)*q.zywx);
}
float4 ToClip(float3 p) {
    return float4(dot(vp[0],float4(p,1)),dot(vp[1],float4(p,1)),dot(vp[2],float4(p,1)),dot(vp[3],float4(p,1)));
}
float3 Unproject(float2 px, float d) {
    float4 h = float4(px.x*scr.z*2-1, 1-px.y*scr.w*2, 1-d, 1);
    float4 w = float4(dot(inv[0],h),dot(inv[1],h),dot(inv[2],h),dot(inv[3],h));
    return w.xyz/w.w;
}
// the level of a kind's grid a clump this far away is on: its cell at least a block wide on screen (at a 20 degree
// view of the ground)
uint LevelAt(float dist, uint k) {
    float need = grid.x*wind2.y*dist/(.35*kindc[k].x);
    return need<=1 ? 0u : min(6u,(uint)ceil(log2(need)));
}
)";

inline constexpr const char* kCompute = R"(
Texture2D<uint4> mask : register(t0);
RWStructuredBuffer<Root> roots : register(u0);
RWByteAddressBuffer args : register(u1);

bool Ground(int2 px, out float3 P, out uint4 m) {
    px = clamp(px,int2(0,0),int2(scr.xy)-1);
    m = mask.Load(int3(px,0));
    float d = asfloat(m.x);
    P = 0;
    if (((m.y>>24)<6 && (m.z&255u)<6) || !(d>0) || d>=1) return false;
    P = Unproject(float2(px)+.5,d);
    return true;
}

[numthreads(8,8,1)]
void csmain(uint3 id : SV_DispatchThreadID) {
    int2 g = int2(id.xy);
    if (g.x>=(int)grid.y || g.y>=(int)grid.z) return;
    int2 px = int2((float2(g)+.5)*grid.x);
    float3 P;
    uint4 m;
    if (!Ground(px,P,m)) return;
    float dist = length(P-eye.xyz);
    // the ground's slope from two neighbours on the same surface
    float3 N = float3(0,1,0);
    float3 Px, Py;
    uint4 mx, my;
    int2 sx = int2(px.x+2<(int)scr.x ? 2 : -2,0), sy = int2(0,px.y+2<(int)scr.y ? 2 : -2);
    if (Ground(px+sx,Px,mx) && Ground(px+sy,Py,my)) {
        float3 a = (Px-P)*sign(float(sx.x)), b = (Py-P)*sign(float(sy.y));
        float3 n = cross(b,a);
        float len = length(n);
        if (len>1e-6 && length(a)<dist*.05 && length(b)<dist*.05) N = n/len;
        if (N.y<0) N = -N;
    }
    int reach = (g.x==0 || g.y==0 || g.x==(int)grid.y-1 || g.y==(int)grid.z-1) ? 2 : 1;
    int2 nn = int2(round(clamp(N.xz,-1,1)*32767));
    uint packedN = (uint(nn.x)&0xFFFF) | (uint(nn.y)<<16);
    [loop] for (uint k=0; k<2; ++k) {
        float strength = k==0 ? (m.y>>24)/255.0 : (m.z&255u)/255.0;
        if (strength<.025 || kindc[k].w<1 || dist>kindc[k].z || N.y<(k==0 ? .36 : .1)) continue;
        uint level = LevelAt(dist,k);
        uint first = level>0 ? level-1 : 0, last = min(level+1,6u);
        for (uint lv=first; lv<=last; ++lv) {
            float cell = kindc[k].x*exp2(float(lv));
            float2 c0 = floor(P.xz/cell);
            for (int dz=-reach; dz<=reach; ++dz) {
                for (int dx=-reach; dx<=reach; ++dx) {
                    float2 c = c0+float2(dx,dz);
                    float4 h = hash4(float3(c,float(lv)*17.17+float(k)*5.3));
                    if (h.w>strength*1.6) continue;  // thinner cover: fewer clumps
                    float3 r;
                    r.xz = (c+.1+.8*h.xy)*cell;
                    r.y = P.y-(N.x*(r.x-P.x)+N.z*(r.z-P.z))/N.y;
                    float rd = length(r-eye.xyz);
                    if (rd>kindc[k].z || LevelAt(rd,k)!=lv) continue;
                    float4 q = ToClip(r);
                    if (q.w<.05) continue;
                    float2 s = float2((q.x/q.w*.5+.5)*scr.x, (.5-q.y/q.w*.5)*scr.y);
                    if (any(s<-.3*scr.xy) || any(s>1.3*scr.xy)) continue;
                    int2 b = clamp(int2(floor(s/grid.x)),int2(0,0),int2(grid.yz)-1);
                    if (any(b!=g)) continue;
                    uint idx;
                    args.InterlockedAdd(k*16+4,1,idx);
                    if (idx>=(uint)grid.w) break;
                    Root o;
                    o.pos = float4(r,cell);
                    o.data = uint4(m.y, packedN, asuint(h.z), (m.z&255u) | (lv<<8));
                    roots[k*(uint)grid.w+idx] = o;
                }
            }
        }
    }
}
)";

inline constexpr const char* kDraw = R"(
StructuredBuffer<Root> clumps : register(t1);
cbuffer K : register(b1) { uint kind; };
struct V {
    float4 pos : SV_Position;
    float3 col : COLOR0;
};
static const float kT[5] = {0,.3,.58,.82,1};
static const float kGrassW[5] = {1,.74,.49,.26,0};
static const float kMossW[5] = {.4,.95,1,.62,0};

// how the wind, the planes' wakes and the explosions lean a blade at p: stiff 1 for grass, less for moss
float2 Lean(float3 p, float stiff, float phase, float t, out float flatten) {
    float2 dir = windc.xy, perp = float2(-dir.y,dir.x);
    float speed = windc.z;
    // the gusts as fronts sweeping over the ground along the wind, uneven across it
    float tau = t-dot(p.xz-eye.xz,dir)/max(wind2.x,1.);
    float gust = 0;
    [unroll] for (uint i=0;i<3;++i) {
        float u = (tau-gusts[i].x)/max(gusts[i].y,.1);
        if (u>0 && u<1) {
            float e = sin(3.14159*u);
            gust += gusts[i].z*e*e*(.7+.3*sin(dot(p.xz,perp)*.045+gusts[i].x));
        }
    }
    // eddies carried along with the wind
    // (the eddies drift at under half the wind's speed and are broad: a slow roll over the field, not a shimmer)
    float2 q = p.xz-dir*speed*.42*t;
    float eddy = .5*sin(dot(q,float2(.1,.065)))+.3*sin(dot(q,float2(-.17,.13))+1.7)+.2*sin(dot(q,float2(.3,-.23))+t*.45);
    float v = speed*(1+gust)*(.85+.25*eddy);
    float bend = .95*(1-exp(-v/11));
    float2 lean = dir*bend*(1+.06*sin(t*(.9+v*.03)+phase*1.7));
    lean += perp*(.03+.07*saturate(v/20))*sin(t*(1.4+v*.05)+phase);
    // the blasts: a ring running out from each explosion, then a push away from it that rocks back and settles
    flatten = 0;
    uint nb = min((uint)wind2.z,8u);
    [loop] for (uint j=0;j<nb;++j) {
        float4 B = blasts[2*j];
        float age = blasts[2*j+1].x-(eye.w-t);  // at the time t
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
    // the planes' wakes
    float4 wf = WakeAt(p);
    lean += wf.xz*.095;
    flatten = max(flatten,saturate(abs(wf.y)*.05+wf.w));
    flatten *= windc.w;
    return lean*stiff*windc.w;
}

// a blade's vertex at the time tm, turned to a camera at cam: false when the blade is not drawn. p its place, t how
// far up it, s its random numbers. The draw and the motion pass (vsmotion) place it alike
bool BladeVertex(Root R, uint vid, float tm, float3 cam, out float3 p, out float t, out float4 s) {
    p = 0;
    t = 0;
    const bool moss = kind!=0;
    uint blade = vid/21u, v = vid%21u;
    float strength = moss ? (R.data.w&255u)/255.0 : (R.data.x>>24)/255.0;
    s = hash4(float3(R.pos.xz*3.71,float(blade)*1.37+asfloat(R.data.z)*31.0));
    if (s.w>.45+.75*strength) return false;
    float2 nxz = float2(int(R.data.y<<16)>>16, int(R.data.y)>>16)/32767.0;
    float ny = sqrt(saturate(1-dot(nxz,nxz)));
    float cell = R.pos.w;
    float2 off;
    float spread = 0;  // moss: how far out from the cushion's middle, 0 to 1
    if (moss) {
        // a cushion: leaves over a disc, the middle ones tallest
        float rr = sqrt(s.x);
        float a = s.y*6.2831853;
        off = float2(cos(a),sin(a))*rr*cell*.62;
        spread = rr;
    } else {
        off = (s.xy-.5)*cell;
    }
    float3 root = R.pos.xyz+float3(off.x,-(nxz.x*off.x+nxz.y*off.y)/max(ny,.3),off.y);
    float dist = length(root-cam);
    float fade = 1-smoothstep(kindc[kind].z*.55,kindc[kind].z,dist);
    float height = moss ? kindc[1].y*(.035+.06*s.z)*(1-.45*spread*spread)*(.65+.35*strength)
                        : kindc[0].y*(.55+.6*s.z)*(.6+.4*strength);
    height *= fade;
    if (height<.006) return false;
    root.y -= moss ? .01 : .02+.04*height;  // into the ground a little: no gap on a slope
    float flatten;
    float2 lean = Lean(root+float3(0,height*.5,0), moss ? .18 : 1., s.x*6.2831853, tm, flatten);
    if (moss) {
        // splayed out from the cushion's middle, more at its edge
        float2 out2 = length(off)>1e-4 ? normalize(off) : float2(1,0);
        lean += out2*(.3+.9*spread)+(frac(s.zw*float2(9.1,5.7))-.5)*.4;
    } else {
        lean += (frac(s.zw*float2(13.7,7.3))-.5)*.75;
    }
    height *= 1-.6*flatten;
    lean *= rsqrt(1+.35*dot(lean,lean));
    // a ribbon: random, but half turned to the camera so few are seen edge on
    float yaw = s.x*6.2831853*7.0;
    float2 side = float2(cos(yaw),sin(yaw));
    float3 toEye = cam-root;
    float2 cs = normalize(float2(-toEye.z,toEye.x)+1e-5);
    side = normalize(lerp(side,cs*(dot(side,cs)<0 ? -1 : 1),.45)+1e-5);
    // the vertex: quads 0-2 (6 each) and the tip
    uint seg = v<18u ? v/6u : 3u, corner = v<18u ? v%6u : v-18u;
    uint row = seg+((v<18u ? (corner==2u || corner==3u || corner==5u) : corner==2u) ? 1u : 0u);
    float edge = v<18u ? ((corner==1u || corner==4u || corner==5u) ? .5 : -.5) : (corner==1u ? .5 : corner==2u ? 0. : -.5);
    t = kT[row];
    float pixel = dist*wind2.y;
    // a coarser grid far away has 4 times fewer clumps a level: its blades as much wider as its cells, so the
    // ground stays as covered as it is near (they keep about the width on screen the near ones have). At least
    // 1.6 pixels (moss 1.5): thinner, a swaying blade crawls over the pixels and shimmers
    float coarse = max(1.,cell/kindc[kind].x);
    float width = moss ? max(.016*(.75+.5*s.y)*sqrt(kindc[1].y)*coarse, 1.5*pixel)*kMossW[row]
                       : max(.045*sqrt(kindc[0].y)*(.8+.4*s.y)*coarse, 1.6*pixel)*kGrassW[row];
    float l2 = dot(lean,lean);
    p = root+float3(lean.x*t*t,(1-.38*l2)*t,lean.y*t*t)*height;
    p.xz += side*width*edge;
    return true;
}

V vs(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    V o;
    o.pos = float4(0,0,-2,1);
    o.col = 0;
    if (iid>=(uint)grid.w) return o;
    Root R = clumps[iid];
    float3 p;
    float t;
    float4 s;
    if (!BladeVertex(R,vid,eye.w,eye.xyz,p,t,s)) return o;
    float4 q = ToClip(p);
    q.xy += jit.xy*q.w;
    q.z = q.w-q.z;  // the frame's depth is reversed
    o.pos = q;
    float3 ground = float3(R.data.x&255u,(R.data.x>>8)&255u,(R.data.x>>16)&255u)*(2.0/255.0);
    if (kind!=0) {
        float shade = lerp(.62,1.28,t)*(.86+.28*s.y);
        o.col = ground*shade*lerp(float3(.95,1.06,.9),float3(1.04,1.12,.82),t);
        // a few cushions in flower: pale pink tips on some of their leaves
        float4 f = hash4(float3(R.pos.xz*.37,7.7));
        if (f.x<.07 && s.y>.72 && t>.7) {
            float lum = dot(ground,float3(.3,.59,.11));
            o.col = lerp(o.col,float3(1,.76,.86)*lum*2.3,.85);
        }
    } else {
        float shade = lerp(.5,1.18,t)*(.86+.28*s.y);
        o.col = ground*shade*lerp(float3(1,1,1),float3(1.1,1.08,.8),t*t);
    }
    return o;
}

// the motion pass, into the upscalers' motion (after the camera's, from the depth): each blade's own movement, its
// place last frame (peye.w seconds ago, from the camera then) less its place now, in render pixels. Without it a
// swaying blade is taken as still: the upscaler blends it with what was there before, and it shimmers
struct M {
    float4 pos : SV_Position;
    float3 cur : TEXCOORD0;   // clip xyw now, without jitter
    float3 prev : TEXCOORD1;  // clip xyw last frame
};
M vsmotion(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    M o;
    o.pos = float4(0,0,-2,1);
    o.cur = o.prev = float3(0,0,1);
    if (iid>=(uint)grid.w) return o;
    Root R = clumps[iid];
    float3 p, pp;
    float t;
    float4 s;
    if (!BladeVertex(R,vid,eye.w,eye.xyz,p,t,s)) return o;
    if (!BladeVertex(R,vid,eye.w-peye.w,peye.xyz,pp,t,s)) pp = p;
    float4 q = ToClip(p);
    o.cur = q.xyw;
    float4 c = float4(dot(pvp[0],float4(pp,1)),dot(pvp[1],float4(pp,1)),dot(pvp[2],float4(pp,1)),dot(pvp[3],float4(pp,1)));
    o.prev = c.xyw;
    q.xy += jit.xy*q.w;
    q.z = q.w-q.z;
    o.pos = q;
    return o;
}
float2 psmotion(M i) : SV_Target {
    float2 cur = i.cur.xy/max(i.cur.z,1e-6), prev = i.prev.z>1e-6 ? i.prev.xy/i.prev.z : cur;
    float2 mv = prev-cur;
    return float2(mv.x*.5*scr.x,-mv.y*.5*scr.y);
}
float4 psmain(V i) : SV_Target {
    return float4(i.col,1);
}
)";

}  // namespace gpu::grass
