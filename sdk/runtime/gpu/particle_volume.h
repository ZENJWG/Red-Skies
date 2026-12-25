#pragma once
// The modern particles' fluid simulation (fluid_simulation selective or full; docs/GUIDE.md, Particles): a local
// smoke and fire grid round the nearest big explosions and burning wrecks, simulated on the GPU and ray marched over
// the frame. Two solvers fill the grids: NVIDIA Flow (nvidia_flow, gpu/flow_fluid.h: on a Vulkan device beside this
// renderer, its results read back and unpacked by kFlowInHlsl), else Red Skies' own: a stable fluids grid
// (semi-Lagrangian advection, buoyancy from temperature, vorticity confinement, a Jacobi pressure projection) of
// velocity and temperature (one texture) and density. Either way the grids are drawn alike (kDrawHlsl).
//
// Each instance: two velocity and temperature grids (RGBA16F: cells a second, temperature 0 to 1), two density grids,
// two pressure grids and a divergence grid (R16F), N cells a side over a box L units across. A frame: csadvect (the
// grids carried along themselves, the source fed, buoyancy, the wind, cooling and fading), csdiv, cspressure (Jacobi,
// kJacobi times), csproject (the velocity made divergence free). Then the box drawn: its back faces, each pixel
// marching from where its ray enters the box to where it leaves or meets the scene: smoke lit by the sun and the sky,
// fire glowing by its temperature (a blackbody's colour).
#include <cstdint>

namespace gpu::fluid {

inline constexpr uint32_t kSelectiveCells = 48;  // fluid_simulation selective: one instance, 48 cells a side
inline constexpr uint32_t kFullCells = 64;       // full: two instances, 64 cells a side
inline constexpr uint32_t kMaxInstances = 2;
inline constexpr uint32_t kJacobi = 16;
inline constexpr float kReach = 400.0f;  // how far from the camera an explosion or fire may be to be simulated
inline constexpr float kLinger = 8.0f;   // seconds an instance lives on once its source is gone

// the constants of every pass (b0), 4 floats a row
struct Constants {
    float grid[4];    // cells a side, 1/cells, dt in seconds, a cell's size in units
    float origin[4];  // the box's low corner (units), w how strongly the source feeds this frame (0 to 1)
    float src[4];     // the source's middle in cells, w its radius in cells
    float srcv[4];    // the source's outward speed (cells a second), temperature, density a second, kind (1 explosion)
    float wind[4];    // the wind in cells a second, w the buoyancy (cells a second a second at temperature 1)
    float misc[4];    // fading a second: density, velocity, temperature; w vorticity confinement
    float vp[16];     // world to clip, rows (depth not reversed)
    float inv[16];    // clip to world
    float eye[4];     // the camera
    float scr[4];     // target pixel to depth texel (x, y), 1/width, 1/height
    float sun[4];     // toward the sun
    float suncol[4];  // the sun's colour (linear)
    float amb[4];     // the sky's light (linear)
    float box[4];     // the box's low corner, w its size (units)
    float rp[4];      // march steps, density scale, glow scale, 0
};
static_assert(sizeof(Constants) % 16 == 0);

inline constexpr const char* kSimHlsl = R"(
cbuffer F : register(b0) {
    float4 grid, origin, src, srcv, wind, misc;
    float4 vp[4], inv[4], eye, scr, sun, suncol, amb, box, rp;
};
Texture3D<float4> vIn : register(t0);
Texture3D<float> fIn : register(t1);
Texture3D<float> gIn : register(t2);
RWTexture3D<float4> vOut : register(u0);
RWTexture3D<float> fOut : register(u1);
SamplerState lin : register(s0);

int3 Clamp(int3 c) { return clamp(c,int3(0,0,0),int3((int)grid.x-1,(int)grid.x-1,(int)grid.x-1)); }
float4 V(int3 c) { return vIn.Load(int4(Clamp(c),0)); }
float F(int3 c) { return fIn.Load(int4(Clamp(c),0)); }

[numthreads(4,4,4)]
void csclear(uint3 id : SV_DispatchThreadID) {
    if (any(id>=(uint)grid.x)) return;
    vOut[id] = 0;
    fOut[id] = 0;
}

// carried along: each cell takes what was where the flow came from; then the forces and the source
[numthreads(4,4,4)]
void csadvect(uint3 id : SV_DispatchThreadID) {
    float n = grid.x, dt = grid.z;
    if (any(id>=(uint)n)) return;
    int3 i = int3(id);
    float3 c = float3(id)+.5;
    float4 v0 = V(i);
    float3 from = (c-v0.xyz*dt)*grid.y;
    float4 v = vIn.SampleLevel(lin,from,0);
    float d = fIn.SampleLevel(lin,from,0);
    // vorticity confinement: the swirls the grid smears out pushed back round
    float3 w = float3(V(i+int3(0,1,0)).z-V(i-int3(0,1,0)).z-V(i+int3(0,0,1)).y+V(i-int3(0,0,1)).y,
                      V(i+int3(0,0,1)).x-V(i-int3(0,0,1)).x-V(i+int3(1,0,0)).z+V(i-int3(1,0,0)).z,
                      V(i+int3(1,0,0)).y-V(i-int3(1,0,0)).y-V(i+int3(0,1,0)).x+V(i-int3(0,1,0)).x)*.5;
    float wl = length(w);
    if (wl>1e-4) {
        float gx = length(V(i+int3(1,0,0)).xyz)-length(V(i-int3(1,0,0)).xyz);
        float gy = length(V(i+int3(0,1,0)).xyz)-length(V(i-int3(0,1,0)).xyz);
        float gz = length(V(i+int3(0,0,1)).xyz)-length(V(i-int3(0,0,1)).xyz);
        float3 g = float3(gx,gy,gz);
        float gl = length(g);
        if (gl>1e-4) v.xyz += cross(g/gl,w)*misc.w*dt;
    }
    // hot gas rises; everything drifts toward the wind
    v.y += v.w*wind.w*dt;
    v.xyz = lerp(v.xyz,wind.xyz,1-exp(-.25*dt));
    // the source: an explosion bursts outward hot and thick; a fire rises steadily
    float3 o = c-src.xyz;
    float r = length(o);
    float feed = origin.w*saturate(1-r/max(src.w,1));
    if (feed>0) {
        float3 push = srcv.w>.5 ? o/max(r,.5)*srcv.x : float3(o.x*.2,srcv.x,o.z*.2);
        v.xyz = lerp(v.xyz,push,saturate(feed*(srcv.w>.5 ? 1 : 4*dt)));
        v.w = max(v.w,srcv.y*feed);
        d += srcv.z*feed*dt;
    }
    // it fades, slows and cools; nothing leaves the box's walls
    d *= exp(-misc.x*dt);
    v.xyz *= exp(-misc.y*dt);
    v.w *= exp(-misc.z*dt);
    float edge = min(min(min(c.x,n-c.x),min(c.y,n-c.y)),min(c.z,n-c.z));
    float bf = saturate((edge-.5)/2.5);
    vOut[id] = float4(v.xyz*bf,v.w*bf);
    fOut[id] = max(d,0)*bf;
}

[numthreads(4,4,4)]
void csdiv(uint3 id : SV_DispatchThreadID) {
    if (any(id>=(uint)grid.x)) return;
    int3 i = int3(id);
    fOut[id] = .5*(V(i+int3(1,0,0)).x-V(i-int3(1,0,0)).x+V(i+int3(0,1,0)).y-V(i-int3(0,1,0)).y+
                   V(i+int3(0,0,1)).z-V(i-int3(0,0,1)).z);
}

// one Jacobi step of the pressure: fIn the last, gIn the divergence
[numthreads(4,4,4)]
void cspressure(uint3 id : SV_DispatchThreadID) {
    if (any(id>=(uint)grid.x)) return;
    int3 i = int3(id);
    fOut[id] = (F(i+int3(1,0,0))+F(i-int3(1,0,0))+F(i+int3(0,1,0))+F(i-int3(0,1,0))+F(i+int3(0,0,1))+F(i-int3(0,0,1))-
                gIn.Load(int4(i,0)))/6;
}

// the velocity less the pressure's gradient: what flows in flows out
[numthreads(4,4,4)]
void csproject(uint3 id : SV_DispatchThreadID) {
    if (any(id>=(uint)grid.x)) return;
    int3 i = int3(id);
    float4 v = V(i);
    v.xyz -= .5*float3(F(i+int3(1,0,0))-F(i-int3(1,0,0)),F(i+int3(0,1,0))-F(i-int3(0,1,0)),F(i+int3(0,0,1))-F(i-int3(0,0,1)));
    vOut[id] = v;
}
)";

// NVIDIA Flow's cells (gpu/flow_fluid.h: half2 smoke and temperature, n*n*n a box, x fastest) into a box's grids: the
// temperature into the velocity grid's w (the march reads only it), the smoke into the density grid.
// misc.x Flow's temperature scale, misc.y its smoke to density, rp.w the box's first cell
inline constexpr const char* kFlowInHlsl = R"(
cbuffer F : register(b0) {
    float4 grid, origin, src, srcv, wind, misc;
    float4 vp[4], inv[4], eye, scr, sun, suncol, amb, box, rp;
};
Buffer<uint> cells : register(t0);
RWTexture3D<float4> vOut : register(u0);
RWTexture3D<float> fOut : register(u1);
[numthreads(4,4,4)]
void csflowin(uint3 id : SV_DispatchThreadID) {
    uint n = (uint)grid.x;
    if (any(id >= n)) return;
    uint v = cells[(uint)rp.w + id.x + n*(id.y + n*id.z)];
    float smoke = f16tof32(v & 0xffffu), temp = f16tof32(v >> 16);
    // faded to nothing at the box's walls, as Red Skies' own solver's grids (Flow's smoke runs on past them)
    float3 c = float3(id) + .5;
    float edge = min(min(min(c.x, n - c.x), min(c.y, n - c.y)), min(c.z, n - c.z));
    float bf = saturate((edge - .5) / 2.5);
    vOut[id] = float4(0, 0, 0, (1 - exp(-max(temp, 0) * misc.x)) * bf);
    fOut[id] = max(smoke, 0) * misc.y * bf;
}
)";

inline constexpr const char* kDrawHlsl = R"(
cbuffer F : register(b0) {
    float4 grid, origin, src, srcv, wind, misc;
    float4 vp[4], inv[4], eye, scr, sun, suncol, amb, box, rp;
};
Texture3D<float4> vel : register(t0);
Texture3D<float> den : register(t1);
Texture2D<float> depth : register(t2);
SamplerState lin : register(s0);

struct VO {
    float4 pos : SV_Position;
    float3 wp : TEXCOORD0;
};
// the box's 36 corners, two triangles a face
VO vs(uint id : SV_VertexID) {
    static const uint kF[36] = {0,2,1, 1,2,3, 4,5,6, 5,7,6, 0,1,4, 1,5,4, 2,6,3, 3,6,7, 0,4,2, 2,4,6, 1,3,5, 3,7,5};
    uint k = kF[id%36u];
    float3 c = float3(k&1u,(k>>1)&1u,(k>>2)&1u);
    VO o;
    o.wp = box.xyz+c*box.w;
    float4 q = float4(dot(vp[0],float4(o.wp,1)),dot(vp[1],float4(o.wp,1)),dot(vp[2],float4(o.wp,1)),dot(vp[3],float4(o.wp,1)));
    q.z = q.w-q.z;
    o.pos = q;
    return o;
}
float3 Blackbody(float T) {
    float t = clamp(T,1000.,12000.)/100.;
    float r = t<=66 ? 1 : saturate(1.292936*pow(max(t-60,1.),-.1332047592));
    float g = t<=66 ? saturate(.3900815788*log(t)-.6318414438) : saturate(1.129890861*pow(max(t-60,1.),-.0755148492));
    float b = t>=66 ? 1 : t<=19 ? 0 : saturate(.5432067891*log(t-10)-1.19625408914);
    return float3(r,g,b);
}
// value noise in the world (a cheap integer hash: lowbias32)
float H3(int3 c) {
    uint h = uint(c.x)*0x8da6b343u ^ uint(c.y)*0xd8163841u ^ uint(c.z)*0xcb1ab31fu;
    h = (h^(h>>16))*0x7feb352du;
    h = (h^(h>>15))*0x846ca68bu;
    h ^= h>>16;
    return float(h&0xffffu)*(1.0/65535.0);
}
float N3(float3 p) {
    float3 i = floor(p), f = frac(p);
    f = f*f*(3-2*f);
    int3 c = int3(i);
    return lerp(lerp(lerp(H3(c),H3(c+int3(1,0,0)),f.x),lerp(H3(c+int3(0,1,0)),H3(c+int3(1,1,0)),f.x),f.y),
                lerp(lerp(H3(c+int3(0,0,1)),H3(c+int3(1,0,1)),f.x),lerp(H3(c+int3(0,1,1)),H3(c+int3(1,1,1)),f.x),f.y),f.z);
}
// the smoke's own detail: the grids (Flow's above all) are coarse and have none, so a blast's core and lobes were
// drawn as smooth balls with clean round outlines. Warped octaves in the world, rising slowly with the smoke (eye.w:
// the source's age), eat its thin outer smoke into torn wisps and give its body billows; its dense heart kept
float Detail(float3 p) {
    float3 q = p*.25+float3(0,-eye.w*.08,0);
    float3 w = float3(N3(q*.5+3.1),N3(q*.5+7.7),N3(q*.5+1.9))-.5;
    q += w*1.6;
    return N3(q)*.5+N3(q*2.1+5.3)*.3+N3(q*4.4+9.1)*.2;
}
float4 ps(VO i) : SV_Target {
    float3 ro = eye.xyz, rd = normalize(i.wp-eye.xyz);
    float3 inv_d = 1/(abs(rd)>1e-6 ? rd : 1e-6);
    float3 t0 = (box.xyz-ro)*inv_d, t1 = (box.xyz+box.w-ro)*inv_d;
    float3 lo = min(t0,t1), hi = max(t0,t1);
    float tn = max(max(max(lo.x,lo.y),lo.z),0), tf = min(min(hi.x,hi.y),hi.z);
    // the box is drawn both sides: only its far side, where the ray leaves it, marches (once a pixel)
    if (length(i.wp-ro)<tf*.999-.01) discard;
    // what the scene hides
    float d = depth.Load(int3(i.pos.xy*scr.xy,0));
    if (d>0) {
        float2 ndc = float2(i.pos.x*scr.z*2-1,1-i.pos.y*scr.w*2);
        float4 h = float4(ndc,1-d,1);
        float4 w = float4(dot(inv[0],h),dot(inv[1],h),dot(inv[2],h),dot(inv[3],h));
        tf = min(tf,length(w.xyz/w.w-ro));
    }
    if (tf<=tn) discard;
    uint steps = (uint)rp.x;
    float dt = (tf-tn)/float(steps);
    float tr = 1;
    float3 col = 0;
    // (the sun's light at a step: what the smoke 3 and 9 units toward the sun leaves of it, so billows have a lit and a
    // shaded side; evenly lit, each lobe was a flat disc)
    float3 sd = sun.xyz/max(box.w,1.);
    // each pixel's steps started at its own offset (interleaved gradient noise): at one offset for every pixel, the
    // steps through a smooth cloud showed as rings (one at each depth a step crossed a level of its density)
    float jit = frac(52.9829189*frac(dot(i.pos.xy,float2(.06711056,.00583715))));
    [loop] for (uint s=0; s<steps; ++s) {
        float3 p = ro+rd*(tn+(float(s)+jit)*dt);
        float3 uvw = (p-box.xyz)/box.w;
        float dn = den.SampleLevel(lin,uvw,0)*rp.y;
        float temp = vel.SampleLevel(lin,uvw,0).w;
        float tl = 1;
        if (dn>1e-4) {
            float e = Detail(p), m = saturate(dn/.3);
            dn *= saturate((e-.6*(1-m*m))/.2)*(.35+1.3*e);
            tl = exp(-(den.SampleLevel(lin,uvw+sd*3,0)*3+den.SampleLevel(lin,uvw+sd*9,0)*6)*rp.y*1.3);
        }
        float3 light = amb.rgb*(.85+.15*tl)+suncol.rgb*tl;
        // what stops the light: the soot, and the burning gas itself where it is hot (a fireball is opaque: its
        // glowing surface is seen). Its light as much as it absorbs (Kirchhoff: emissivity is absorptivity), so it
        // never sums past the gas's own glow; hottest (yellow white) in its core, orange, then red at its edge.
        // Summed unbounded along the ray before, the fire came out a flat white blob with a yellow rim
        float hotness = smoothstep(.08,.5,temp);
        float sigma = dn+hotness*2.5;
        float a = 1-exp(-sigma*dt);
        float as = sigma>1e-5 ? a*dn/sigma : 0;   // the soot's share: scattered daylight
        float lit = .8+.2*saturate(dot(-rd,sun.xyz)*.5+.5);
        float K = 900+1800*saturate(temp);
        float3 glow = Blackbody(K)*pow(K/2200.,4)*.6*hotness*rp.z;
        col += tr*(as*float3(.24,.22,.2)*light*lit+a*glow);
        tr *= 1-a;
        if (tr<.01) break;
    }
    float alpha = 1-tr;
    if (alpha<.003 && dot(col,1)<.003) discard;
    // into the frame's gamma, premultiplied
    float3 g = pow(saturate(col/max(alpha,1e-3)),1/2.2)*alpha;
    return float4(g+max(col-alpha,0)*.5,alpha);
}
)";

}  // namespace gpu::fluid
