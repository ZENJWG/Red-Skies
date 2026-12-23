#pragma once
// The modern particle system (particle_system "modern", docs/GUIDE.md, Particles): the game keeps its particles'
// gameplay (when they start, where, how they move and how long they live); this draws them, and throws off its own
// GPU simulated particles. After the upscale, beside the explosion debris, at the output's size:
//   1. The game's particle draws of a replaced family (particle_effects.h Replaced: smoke, fire, explosions, dust,
//      mist, spray, sparks, tracers) are captured instead of drawn: their quads (world positions, texture
//      coordinates, colours) and textures. Each is drawn again here (vsquad, psquad) with its own texture: soft where
//      it meets the scene, lit by the sun, the sky and the effects' lights, smoke and dust marched as small volumes
//      that shade themselves (volumetric_smoke, particle_shadows), fire and explosions as burning, glowing volumes
//      (volumetric_explosions), sparks and tracers as bright light.
//   2. GPU particles: each game particle born (the hooks, particle_effects.h Spawn), each explosion and burning wreck
//      the effect lights find, emits particles of its family into a ring (csemit): sparks, embers and smoke from fire
//      and explosions, dust, mist, water droplets. cssim moves them (gravity, drag, buoyancy, the level's wind and
//      gusts, curl noise turbulence, the planes' wakes, the explosions' blasts, bounces off the depth buffer), culls
//      them to the view and their size on screen, and appends the live ones to two lists, counted into indirect draw
//      arguments. The budget: the ring's size by particle_quality; adaptive eases emission down near it.
//   3. Blended particles (smoke, dust, mist, spray, alpha blended fire) go into weighted blended order independent
//      transparency targets (at a reduced size by quality: half resolution smoke), composited over the frame
//      (pscomposite); additive ones (sparks, embers, tracers, flashes) straight onto the frame.
//   4. Heat distortion: the frame copied, then the air over fire and explosions bent through it (vsheat, psheat).
#include <cstdint>

namespace gpu::modern_particles {

// the budget by particle_quality: low, medium, high, ultra, cinematic
inline constexpr uint32_t kCapacity[5] = {32768, 65536, 131072, 262144, 524288};
inline constexpr float kEmission[5] = {0.4f, 0.7f, 1.0f, 1.5f, 2.0f};
// the order independent targets' size against the output's (half resolution smoke below cinematic)
inline constexpr float kOitScale[5] = {0.5f, 0.5f, 0.7071f, 0.7071f, 1.0f};
// the GPU time a frame the particles may take, ms, by particle_quality (their passes and Effekseer's, timed). Past it,
// with particle_budget adaptive, they step down in turn (kDegrade...) and back up once well under it
inline constexpr float kGpuBudgetMs[5] = {0.75f, 1.5f, 2.5f, 4.0f, 6.0f};
inline constexpr uint32_t kDegradeDistant = 1;    // emission past 40% of the draw distance halved
inline constexpr uint32_t kDegradeSteps = 2;      // smoke and fire marched in half the steps
inline constexpr uint32_t kDegradeRes = 3;        // the blended particles drawn at 3/4 their resolution
inline constexpr uint32_t kDegradeFlat = 4;       // smoke and fire past 35% of the draw distance drawn flat
inline constexpr uint32_t kDegradeSecondary = 5;  // embers, debris and thrown sparks halved (the game's own kept)
inline constexpr uint32_t kDegradeFluid = 6;      // the fluid simulation down to one instance
inline constexpr uint32_t kDegradeMax = 6;
// volume steps by volumetric_smoke / volumetric_explosions (0 off: flat, lit cards)
inline constexpr uint32_t kSteps[5] = {0, 3, 5, 8, 12};
inline constexpr uint32_t kMaxEmitters = 4096;
inline constexpr uint32_t kMaxQuadVerts = 196608;  // captured game particles' vertices a frame (32768 quads)
inline constexpr uint32_t kMaxHeat = 64;
inline constexpr uint32_t kParticleBytes = 64;
// the constants' rows before the wakes: vp 4, inv 4, eye, scr, dsz, sun, suncol, amb, wind, sim, opts, camr, camu,
// misc, lim, lights 16, blasts 16
inline constexpr uint32_t kHeadRows = 59;

// an emitter (upload): where, how big, its velocity, its family, its first new particle and how many
struct Emitter {
    float pos[3];
    float size;
    float vel[3];
    uint32_t family;
    uint32_t first, count;
    float seed;
    float heat;  // 0 cold, 1 burning (fire's smoke darker, its embers hotter); -1 (-2 hot): moves as the game's own
};
static_assert(sizeof(Emitter) == 48, "Emitter is a 48 byte structured element");
// a captured game particle's vertex (upload): world position, colour (RGBA8), texture coordinate, the corner's place
// on its quad (-1 to 1, 0 when it is not part of a quad), its family and blend, its quad's size; its velocity (units
// a second: the aircraft it rides on, for the motion pass), or for a tracer's streak (hw above 0) pos its middle, vel
// its axis (half its length) and hw half its width, built facing the camera in vsquad, pad[1] half its texture's
// span along its length
struct QuadVertex {
    float pos[3];
    uint32_t col;
    float uv[2];
    float loc[2];
    uint32_t info;  // family | additive << 8 | premultiplied << 9 | the streak along loc.x (not loc.y) << 10
    float size;
    float pad[2];
    float vel[3];
    float hw;
};
static_assert(sizeof(QuadVertex) == 64, "QuadVertex is a 64 byte structured element");

inline constexpr const char* kHead = R"(
cbuffer MP : register(b0) {
    float4 vp[4];       // world to clip, rows (depth not reversed)
    float4 inv[4];      // clip to world
    float4 eye;         // xyz the camera, w the time
    float4 scr;         // the target: width, height, 1/width, 1/height
    float4 dsz;         // a target pixel to its depth texel (x, y), the depth's width and height
    float4 sun;         // toward the sun, w lighting on
    float4 suncol;      // the sun's colour (linear), w the self shadowing (0 to 4)
    float4 amb;         // the sky's light (linear), w the fog's end (0 none)
    float4 wind;        // the wind (units a second), w aircraft turbulence on
    float4 sim;         // dt, the ring's size, its head, the particles new this frame
    float4 opts;        // collision (0 off, 1 depth, 2 world, 3 hybrid), smoke steps, explosion steps, environment on
    float4 camr;        // the camera's right, w the soft particles' depth (scale)
    float4 camu;        // the camera's up, w half a pixel's angle
    float4 misc;        // emitters, heat distortion strength, blasts, the pass (0 additive, 1 blended)
    float4 lim;         // the GPU particles' draw distance, the sea (1: open water at height 0), past z drawn flat, 0
    float4 lights[16];  // 8 pairs: place and reach, colour and 0
    float4 blasts[16];  // 8 pairs: place and size, then its age (s)
    float4 camv;        // the camera's velocity (units a second), w the blended layer: 1 its history (temporal)
    float4 pvp[4];      // last frame's world to clip (the blended layer's history)
    float4 wisp;        // the cloud wisps' streaks (cloud_wisp_streaks, cloud_wisp_width): length and width scales
    float4 wake[WAKE_ROWS];
};
cbuffer K : register(b1) { uint4 kc; };  // the draw's: x its first vertex, y its texture's blend
struct P {
    float3 pos;
    float age;
    float3 vel;     // its own motion: braked, blown, falling
    float life;
    float size;
    uint fam;
    float seed;
    float grow;
    float3 carry;   // its source's motion, kept as it is (sparks and embers move on as the game's particle does)
    float pad;
};
struct E {
    float3 pos;
    float size;
    float3 vel;
    uint fam;
    uint first;
    uint count;
    float seed;
    float heat;
};
struct QV {
    float3 pos;
    uint col;
    float2 uv;
    float2 loc;
    uint info;
    float size;
    float2 pad;
    float3 vel;
    float hw;
};
// the families (particle_effects.h Family)
static const uint F_SMOKE = 1, F_FIRE = 2, F_EXPLOSION = 3, F_DUST = 4, F_MIST = 5, F_WATER = 6, F_SPARK = 7,
                  F_TRACER = 8, F_GLOW = 9, F_EMBER = 14, F_RAIN = 15;
Texture2D<float> depth : register(t0);
SamplerState lin : register(s0);
SamplerState wrap : register(s1);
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
uint4 Pcg4(uint4 v) {
    v = v*1664525u+1013904223u;
    v.x += v.y*v.w; v.y += v.z*v.x; v.z += v.x*v.y; v.w += v.y*v.z;
    v ^= v>>16u;
    v.x += v.y*v.w; v.y += v.z*v.x; v.z += v.x*v.y; v.w += v.y*v.z;
    return v;
}
float4 Hash01(uint4 v) { return float4(Pcg4(v)>>8)*(1.0/16777216.0); }
float4 ToClip(float3 p) {
    return float4(dot(vp[0],float4(p,1)),dot(vp[1],float4(p,1)),dot(vp[2],float4(p,1)),dot(vp[3],float4(p,1)));
}
float3 Unproject(float2 ndc, float d) {
    float4 h = float4(ndc,1-d,1);
    float4 w = float4(dot(inv[0],h),dot(inv[1],h),dot(inv[2],h),dot(inv[3],h));
    return w.xyz/w.w;
}
// value noise and its sum of octaves: the smoke's and the fire's detail, the air's turbulence
float Noise3(float3 p) {
    float3 i = floor(p), f = frac(p);
    f = f*f*(3-2*f);
    uint3 c = uint3(int3(i)+int3(4096,4096,4096));
    float n000 = Hash01(uint4(c,7u)).x, n100 = Hash01(uint4(c+uint3(1,0,0),7u)).x;
    float n010 = Hash01(uint4(c+uint3(0,1,0),7u)).x, n110 = Hash01(uint4(c+uint3(1,1,0),7u)).x;
    float n001 = Hash01(uint4(c+uint3(0,0,1),7u)).x, n101 = Hash01(uint4(c+uint3(1,0,1),7u)).x;
    float n011 = Hash01(uint4(c+uint3(0,1,1),7u)).x, n111 = Hash01(uint4(c+uint3(1,1,1),7u)).x;
    return lerp(lerp(lerp(n000,n100,f.x),lerp(n010,n110,f.x),f.y),lerp(lerp(n001,n101,f.x),lerp(n011,n111,f.x),f.y),f.z);
}
float Fbm(float3 p) { return Noise3(p)*.55+Noise3(p*2.03+17.1)*.3+Noise3(p*4.1+31.7)*.15; }
// the colour of what glows at temperature T kelvin (a fit of the blackbody's, 1000 to 12000 K), red brought to 1
float3 Blackbody(float T) {
    float t = clamp(T,1000.,12000.)/100.;
    float r = t<=66 ? 1 : saturate(1.292936*pow(max(t-60,1.),-.1332047592));
    float g = t<=66 ? saturate(.3900815788*log(t)-.6318414438) : saturate(1.129890861*pow(max(t-60,1.),-.0755148492));
    float b = t>=66 ? 1 : t<=19 ? 0 : saturate(.5432067891*log(t-10)-1.19625408914);
    return float3(r,g,b);
}
// a puff's billows over its quad (loc -1 to 1): warped octaves, drifting slowly with its age, so the edge breaks into
// rounded lumps and the inside into thick and thin, never one smooth ball. 0 to 1, about .5 on average
float Billow(float2 loc, float seed, float age) {
    float3 p = float3(loc*2.3,seed*17.3+age*.18);
    float2 w = float2(Noise3(p*1.2+5.1),Noise3(p*1.2+9.7))-.5;
    p.xy += w*1.1;
    return Noise3(p*1.5)*.5+Noise3(p*3.1+11.3)*.3+Noise3(p*6.3+23.9)*.2;
}
// a captured puff's smoke at p in its sphere (radius 1; x, y on its quad, z along the view): cauliflower billows (domain
// warped octaves, churning slowly), thinning out to the sphere's edge and eroded there into wisps by a fine detail
// octave. detail 0: the billows alone (the light's march). 0 to 1
float SmokeDensity(float3 p, float seed, float t, bool detail) {
    float r = length(p);
    float3 q = p*1.7+float3(0,-t*.05,seed*17.3);
    float3 w = float3(Noise3(q*1.1+5.1),Noise3(q*1.1+9.7),Noise3(q*1.1+2.3))-.5;
    q += w*.95;
    float b = Noise3(q)*.55+Noise3(q*2.07+11.3)*.3+Noise3(q*4.3+23.9)*.15;
    float d = saturate((1-r)*1.7+(b-.5)*1.6-.12);
    if (detail && d>0) {
        float e = Noise3(q*8.9+41.3)*.6+Noise3(q*17.7+7.1)*.4;
        d = saturate(d-e*.45*(1-saturate(d*1.6)));
    }
    return d;
}
// a particle's size over its life (0 to 1) against its size at birth: it swells out (grow) over its first 45%, then
// shrinks by more than half as it thins and goes, never lingering at its largest
float PuffScale(float life, float grow) {
    return (1+grow*smoothstep(0.,.45,life))*(1-.6*smoothstep(.45,1.,life));
}
// how much of a puff is at loc: its sphere's thickness eaten from the edge by its billows
float PuffDensity(float2 loc, float seed, float age, out float n) {
    float r2 = dot(loc,loc);
    n = Billow(loc,seed,age);
    float th = sqrt(saturate(1-r2));
    return saturate((th*.85+(n-.5)*1.5-.12-.25*r2)*2.2);
}
// a volume's march offset at a pixel, 0 to 1: turning with the frame (lim.w, particle_temporal) so that its noise is
// accumulated over frames (by the upscaler before it, by the blended layer's history after it), else def
float MarchOffset(float2 px, float def) {
    if (lim.w<=0) return def;
    float2 q = px+5.588238*lim.w;
    return frac(52.9829189*frac(dot(q,float2(.06711056,.00583715))));
}
// the scene's depth (reversed) under a target pixel, as a distance from the camera
float SceneDist(float2 px) {
    int2 t = clamp(int2(px*dsz.xy),int2(0,0),int2(dsz.zw)-1);
    float d = depth.Load(int3(t,0));
    if (d<=0) return 1e9;
    float2 ndc = float2(px.x*scr.z*2-1,1-px.y*scr.w*2);
    return length(Unproject(ndc,d)-eye.xyz);
}
// the light on a particle at wp: the sky's from above, the sun's through it (forward scattering toward the sun:
// smoke glows when the sun is behind it), shade its self shadowing (1 lit), and the effects' lights near it
float HG(float c, float g) { float g2 = g*g; return (1-g2)/(12.566*pow(max(1+g2-2*g*c,1e-4),1.5)); }
float3 Lit(float3 wp, float3 n, float shade) {
    if (sun.w<.5) return amb.rgb*.6+suncol.rgb*.55;
    float3 V = normalize(wp-eye.xyz);
    float ph = HG(dot(V,sun.xyz),.45)*8.0;
    float3 c = amb.rgb*(.55+.45*saturate(n.y*.5+.5))+suncol.rgb*shade*(.35+ph);
    [unroll] for (uint i=0;i<8;++i) {
        float4 L = lights[2*i];
        if (L.w<=0) continue;
        float d = length(L.xyz-wp);
        float a = saturate(1-d/L.w);
        c += lights[2*i+1].rgb*a*a;
    }
    return c;
}
// fog toward the far distance, as the world's
float Fog(float d) { return amb.w>0 ? saturate(1-d/amb.w*.85) : 1; }
)";

// emission and simulation (compute)
inline constexpr const char* kSim = R"(
RWStructuredBuffer<P> parts : register(u0);
RWStructuredBuffer<uint> lists : register(u1);
RWByteAddressBuffer args : register(u2);
StructuredBuffer<E> emitters : register(t2);

// a new particle of emitter e, its i-th: the family it throws off and how
P Born(E e, uint i) {
    float4 r = Hash01(uint4(asuint(e.seed),i,e.fam,91u));
    float4 q = Hash01(uint4(asuint(e.seed),i,e.fam,92u));
    float z = r.x*2-1, a = r.y*6.2831853;
    float3 dir = float3(sqrt(saturate(1-z*z))*cos(a),z,sqrt(saturate(1-z*z))*sin(a));
    uint t = e.fam;
    // an explosion: a few dozen puffs of smoke whatever its size (hundreds piled into one dark ball), the rest
    // sparks and embers
    if (e.fam==F_EXPLOSION) {
        // mostly smoke: the debris throws the explosion's sparks and embers (d3d12 DebrisApply)
        float ps = clamp(18.0/max(float(e.count),1.0),.05,.8);
        t = r.w<ps ? F_SMOKE : r.w<ps+(1-ps)*.15 ? F_SPARK : F_EMBER;
    }
    else if (e.fam==F_FIRE) t = r.w<.25 ? F_EMBER : F_SMOKE;
    else if (e.fam==F_TRACER) t = F_SPARK;
    else if (e.fam==F_GLOW) t = F_EMBER;
    float s = max(e.size,.2);
    P p;
    // heat -1 or -2: the spark or ember of one of the game's own particles (or of a sprite of its, on an aircraft):
    // born where it is, moving only as it moves (its velocity, nothing added: no scatter, fall, drag, wind or wake),
    // a brief glint on the game's own motion
    bool follow = e.heat<-.5 && (t==F_SPARK || t==F_EMBER);
    // heat 2 on smoke: a tracer's smoke (tracer_smoke), a thin trail of it left in the air along the shot
    bool trail = t==F_SMOKE && e.fam==F_SMOKE && e.heat>1.5 && e.heat<2.5;
    bool hot = (e.heat>.5 || e.heat<-1.5) && !trail;
    p.fam = t | (hot ? 0x100u : 0u) | (follow ? 0x200u : 0u) | (trail ? 0x400u : 0u);
    p.seed = q.x;
    p.age = 0;
    p.grow = 0;
    p.carry = 0;
    p.pad = 0;
    p.pos = e.pos+dir*s*.35*q.y;
    if (follow) {
        p.pos = e.pos;
        p.carry = e.vel;
        p.vel = 0;
        p.life = .15+.25*q.w;
        p.size = t==F_SPARK ? .04+.08*q.z*sqrt(s) : .05+.1*q.z*sqrt(s);
        return p;
    }
    // rain: anywhere in the box of half size s round the camera (e.pos, its top at the camera's height and above),
    // falling as the emitter's velocity says (the drops' speed with the wind's drift)
    if (t==F_RAIN) {
        p.pos = e.pos+float3((r.z*2-1)*s,(q.y*1.2-.2)*s,(r.w*2-1)*s);
        p.vel = e.vel*(.9+.2*q.z);
        p.life = 2.5+q.w;
        p.size = .012+.01*q.z;
        return p;
    }
    // sparks and embers move on as their source does: its velocity carried unchanged, their own scatter braked and
    // falling on top of it
    if (t==F_SPARK) {
        p.carry = e.vel;
        p.vel = dir*(8+22*q.z)*sqrt(s);
        p.life = .35+.65*q.w;
        p.size = .04+.08*q.z*sqrt(s);
    } else if (t==F_EMBER) {
        p.carry = e.vel;
        p.vel = dir*(2+6*q.z)*sqrt(s)+float3(0,2.5,0);
        p.life = 1.4+2.2*q.w;
        p.size = .05+.1*q.z*sqrt(s);
    } else if (t==F_WATER) {
        p.vel = e.vel*.3+float3(dir.x*2,3+7*q.z,dir.z*2)*sqrt(s);
        p.life = .6+.8*q.w;
        p.size = (.08+.2*q.z)*sqrt(s);
    } else if (t==F_DUST) {
        p.vel = e.vel*.15+dir*(.5+2*q.z)*sqrt(s)+float3(0,.6,0);
        p.life = 2+3*q.w;
        p.size = s*(.35+.4*q.z);
        p.grow = 1.2+1.5*q.y;
    } else if (t==F_MIST) {
        p.vel = e.vel*.1+dir*(.3+q.z);
        p.life = 4+4*q.w;
        p.size = s*(.5+.5*q.z);
        p.grow = .8+q.y;
    } else if (e.fam==F_EXPLOSION) {
        // thrown out of the blast in every direction and braked hard by the air (cssim), sizes from small to large,
        // then rising, spreading and going: an uneven, billowing cloud about the blast's own size, for a few seconds
        float se = clamp(s,2.,60.);
        p.pos = e.pos+dir*se*(.1+.45*q.y);
        p.vel = e.vel*.15+dir*(1.5+3.5*q.z)*sqrt(se)+float3(0,1,0);
        p.life = 3+3.5*q.w;
        p.size = se*(.12+.16*q.z*q.z);
        p.grow = 1.3+1.4*q.y;
    } else if (trail) {
        // a tracer's smoke: small puffs left where it passed, hardly moving, spreading a little and thinning as the
        // air takes them (the curl noise below bends the line into the wavering trail a burning tracer leaves)
        p.pos = e.pos+dir*s*.08*q.y;
        p.vel = dir*(.1+.3*q.z);
        p.life = 3+3*q.w;
        p.size = s*(.55+.45*q.z);
        p.grow = .7+.6*q.y;
    } else {  // smoke
        bool fiery = e.fam==F_FIRE;
        float se = min(s,fiery ? 4. : 6.);
        p.vel = e.vel*.15+dir*(.5+1.8*q.z)*sqrt(se)+float3(0,fiery ? 1.5 : .4,0);
        p.life = 2.5+2.5*q.w;
        p.size = se*(fiery ? .25+.3*q.z*q.z : .22+.28*q.z);
        p.grow = 1+1.2*q.y;
    }
    return p;
}

// a thread a new particle: its emitter found by its place among the emitters' firsts, written over the ring's
// oldest
[numthreads(64,1,1)]
void csemit(uint id : SV_DispatchThreadID) {
    uint n = (uint)sim.w, ne = (uint)misc.x;
    if (id>=n || ne==0) return;
    uint lo = 0, hi = ne-1;
    [loop] while (lo<hi) {
        uint mid = (lo+hi+1)>>1;
        if (emitters[mid].first<=id) lo = mid; else hi = mid-1;
    }
    E e = emitters[lo];
    uint cap = (uint)sim.y;
    parts[((uint)sim.z+id)%cap] = Born(e,id-e.first);
}

// the air's turbulence: a curl of three noises, a slow roll carried with the wind
float3 Curl(float3 p) {
    const float e = .5;
    float3 dx = float3(e,0,0), dy = float3(0,e,0), dz = float3(0,0,e);
    float a = Noise3(p+dy)-Noise3(p-dy), b = Noise3(p+dz+31.4)-Noise3(p-dz+31.4);
    float c = Noise3(p+dz+57.1)-Noise3(p-dz+57.1), d = Noise3(p+dx+71.9)-Noise3(p-dx+71.9);
    float f = Noise3(p+dx+13.7)-Noise3(p-dx+13.7), g = Noise3(p+dy+93.3)-Noise3(p-dy+93.3);
    return float3(a-b,c-d,f-g)/(2*e);
}

#ifdef WORLD
// the world as the ray traced scene holds it (world space, every opaque draw it took: land, ships, buildings, planes)
RaytracingAccelerationStructure world : register(t3);
bool WorldRay(float3 o, float3 d, float reach, out float t) {
    t = 0;
    // a ray from a broken place (NaN, infinity) can run on in the traversal until Windows removes the device
    if (any(!isfinite(o)) || any(!isfinite(d)) || !isfinite(reach) || !(reach>0) || dot(d,d)<.5) return false;
    reach = min(reach,1e5);
    RayDesc r;
    r.Origin = o;
    r.Direction = d;
    r.TMin = 0;
    r.TMax = reach;
    // the first hit, as the ray traced shadows take it: a step's ray is short, so the first is as good as the nearest,
    // and the search over the whole scene that a nearest hit needs is not made (one of those, after an explosion
    // broke something, ran on until Windows removed the device)
    RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline(world, 0, 0x01, r);
    q.Proceed();
    t = q.CommittedRayT();
    return q.CommittedStatus()==COMMITTED_TRIANGLE_HIT;
}
// the step from a to b met the world: where, and the surface's facing from two more rays beside the first
bool WorldHit(float3 a, float3 b, out float3 hit, out float3 n) {
    hit = b;
    n = float3(0,1,0);
    float3 d = b-a;
    float len = length(d);
    if (len<1e-4) return false;
    d /= len;
    float th;
    if (!WorldRay(a,d,len,th)) return false;
    hit = a+d*th;
    float3 side = normalize(cross(d,abs(d.y)<.9 ? float3(0,1,0) : float3(1,0,0))), lift = cross(side,d);
    float t1, t2;
    const float e = .15;
    if (WorldRay(a+side*e,d,len+2,t1) && WorldRay(a+lift*e,d,len+2,t2)) {
        float3 cn = cross(a+side*e+d*t1-hit,a+lift*e+d*t2-hit);
        n = dot(cn,cn)>1e-12 ? normalize(cn) : -d;  // (the three hits in a line: no facing to take)
        if (dot(n,d)>0) n = -n;
    } else {
        n = -d;
    }
    return true;
}
#endif

// off a surface at S facing n: what hits it stops moving with its source, bounces and loses most of its speed
void Bounce(inout float3 v, inout float3 carry, inout float3 np, uint t, float3 S, float3 n) {
    v += carry;
    carry = 0;
    float vn = dot(v,n);
    if (vn<0) v -= n*vn*(t==F_SPARK ? 1.45 : 1.2);
    v *= t==F_SPARK ? .6 : .35;
    np = S+n*.05;
}

[numthreads(64,1,1)]
void cssim(uint id : SV_DispatchThreadID) {
    uint cap = (uint)sim.y;
    if (id>=cap) return;
    P p = parts[id];
    if (!(p.age<p.life)) return;
    float dt = sim.x;
    uint t = p.fam&0xFFu;
    float3 v = p.vel;
    float3 air = opts.w>.5 ? wind.xyz : 0;
    // the game's own particle's spark or ember (Born): its motion alone
    bool follow = (p.fam&0x200u)!=0;
    // what pulls it: sparks and droplets fall and fly on; embers float on the fire's heat; smoke and dust rise and
    // drift with the air, slowing to it
    // (the faster through the air, the harder it brakes: a spark thrown at an aircraft's speed falls behind it)
    // (sparks fly through still air: shot and struck metal is not blown about by the wind)
    if (follow || t==F_RAIN) {}
    else if (t==F_SPARK) { v.y -= 9.8*dt; v *= exp(-(.6+.03*length(v))*dt); }
    else if (t==F_WATER) { v.y -= 9.8*dt; v *= exp(-.5*dt); }
    else if (t==F_EMBER) { v.y += (1.2*exp(-p.age)-1.5)*dt; v = lerp(v,air,1-exp(-(1.2+.04*length(v-air))*dt)); }
    else {
        float rise = t==F_DUST ? .15 : t==F_MIST ? 0 : (p.fam&0x400u)!=0 ? .08 : 1.1*exp(-p.age*.5);
        v.y += rise*dt;
        // smoke thrown out by a blast brakes hard at first (the air it shoves), then drifts with the wind
        float drag = t==F_MIST ? .7 : t==F_SMOKE ? 1.1+3.5*exp(-p.age*2.5) : 1.1;
        v = lerp(v,air+float3(0,t==F_DUST ? -.15 : 0,0),1-exp(-drag*dt));
    }
    if (!follow && opts.w>.5 && t!=F_SPARK && t!=F_WATER && t!=F_RAIN) {
        float3 c = Curl(p.pos*.06+float3(0,eye.w*.15,0)-air*eye.w*.02);
        v += c*(t==F_EMBER ? 3.0 : 1.6)*dt;
    }
    // the planes' wakes stir it: smoke, mist and dust are carried round their vortices and shoved out of the path,
    // embers and drops less, sparks not at all
    if (!follow && wind.w>.5 && t!=F_SPARK && t!=F_RAIN) {
        float4 w = WakeAt(p.pos);
        bool soft = t==F_SMOKE || t==F_MIST || t==F_DUST;
        v += w.xyz*(soft ? 4.0 : 1.0)*dt;
        if (soft) v = lerp(v,v+w.xyz*.35,saturate(w.w*4*dt));
    }
    // the explosions' blasts push it away
    if (!follow && opts.w>.5 && t!=F_RAIN) {
        uint nb = min((uint)misc.z,8u);
        [loop] for (uint j=0;j<nb;++j) {
            float4 B = blasts[2*j];
            float age = blasts[2*j+1].x;
            float3 d = p.pos-B.xyz;
            float r = length(d)+1e-3, reach = 5+B.w*3.5;
            if (r>reach || age>1.5) continue;
            v += d/r*(1-r/reach)*exp(-age*3)*B.w*6*dt;
        }
    }
    float3 np = p.pos+(v+p.carry)*dt;
    // into the sea: sparks and embers go out, droplets fall back in (the sea's own splash rings are drawn by it)
    if (lim.y>.5 && np.y<0 && p.pos.y>=0 && (t==F_SPARK || t==F_EMBER || t==F_WATER || t==F_RAIN)) {
        p.age = p.life;
        parts[id] = p;
        return;
    }
    // collision (opts.x): 1 depth, what the frame shows; 2 world, the ray traced scene; 3 hybrid, depth where the frame
    // shows what is ahead of it, the world elsewhere (off screen, behind the camera, behind what hides it)
    uint mode = (uint)(opts.x+.5);
    bool collides = !follow && (t==F_SPARK || t==F_EMBER || t==F_WATER || t==F_DUST || t==F_RAIN);
    bool screened = false;  // the depth buffer showed what lies ahead of it
    // bounced off what the frame shows: the depth under it, when it went behind the surface there by little
    if (collides && (mode==1 || mode==3)) {
        float4 c = ToClip(np);
        if (c.w>.1) {
            float2 ndc = c.xy/c.w;
            if (all(abs(ndc)<1)) {
                float2 px = float2(ndc.x*.5+.5,.5-ndc.y*.5)*dsz.zw;
                int2 tx = int2(px);
                float d = depth.Load(int3(tx,0));
                if (d>0) {
                    float3 S = Unproject(ndc,d);
                    float ds = length(S-eye.xyz), dp = length(np-eye.xyz);
                    screened = length(p.pos-eye.xyz)<=ds+.05;
                    // (only when it came from in front of it: one behind a surface all along, as a spark born at a
                    // gun's muzzle seen past the wing, did not hit it)
                    if (dp>ds && dp<ds+max(1.0,p.size*4) && length(p.pos-eye.xyz)<=ds+.05) {
                        float3 Sx = Unproject(ndc+float2(4.0/dsz.z,0),depth.Load(int3(min(tx+int2(2,0),int2(dsz.zw)-1),0)));
                        float3 Sy = Unproject(ndc-float2(0,4.0/dsz.w),depth.Load(int3(min(tx+int2(0,2),int2(dsz.zw)-1),0)));
                        // (the neighbours at the same point, at the screen's edge or on the sky: no facing to take,
                        // and normalising nothing had made the particle NaN, drawn black and its rays endless)
                        float3 cn = cross(Sy-S,Sx-S);
                        float3 n = dot(cn,cn)>1e-12 ? normalize(cn) : normalize(eye.xyz-S+1e-5);
                        if (dot(n,eye.xyz-S)<0) n = -n;
                        if (t==F_RAIN) p.age = p.life;  // a drop ends where it lands
                        else Bounce(v,p.carry,np,t,S,n);
                    }
                }
            }
        }
    }
#ifdef WORLD
    // off the world itself (not in its first moments: one born inside a plane's or a gun's mesh flies out of it)
    if (collides && (mode==2 || (mode==3 && !screened)) && p.age>.05) {
        float3 S, n;
        if (WorldHit(p.pos,np,S,n)) {
            if (t==F_RAIN) p.age = p.life;
            else Bounce(v,p.carry,np,t,S,n);
        }
    }
#endif
    // a particle gone NaN or infinite (a broken bounce, a blast at its very centre) ends here
    if (any(!isfinite(np)) || any(!isfinite(v)) || any(!isfinite(p.carry))) {
        p.age = p.life;
        parts[id] = p;
        return;
    }
    p.pos = np;
    p.vel = v;
    p.age += dt;
    parts[id] = p;
    if (!(p.age<p.life)) return;
    args.InterlockedAdd(32,1);
    // in view (with its size), and at least half a pixel across
    float sz = p.size*PuffScale(saturate(p.age/p.life),p.grow);
    float4 c = ToClip(p.pos);
    if (c.w<-sz) return;
    float k = sz*2/max(c.w,1e-3)+.02;
    if (abs(c.x)>c.w*(1+k)+sz || abs(c.y)>c.w*(1+k)+sz) return;
    float dist = length(p.pos-eye.xyz);
    if (dist>lim.x) return;
    if (sz<dist*camu.w*.5 && t!=F_SPARK && t!=F_EMBER && t!=F_RAIN) return;
    bool add = t==F_SPARK || t==F_EMBER;
    uint slot;
    args.InterlockedAdd(add ? 4 : 20,1,slot);
    lists[(add ? 0 : cap)+slot] = id;
}
)";

// the draws
inline constexpr const char* kDraw = R"(
StructuredBuffer<P> rparts : register(t1);
StructuredBuffer<uint> rlists : register(t2);
StructuredBuffer<QV> quads : register(t5);
StructuredBuffer<E> heats : register(t6);
Texture2D<float4> tex : register(t3);
Texture2D<float4> tex2 : register(t4);

struct VO {
    float4 pos : SV_Position;
    float4 col : COLOR0;       // the colour and opacity before the light
    float2 uv : TEXCOORD0;     // the texture's
    float2 loc : TEXCOORD1;    // the place on its quad, -1 to 1
    float3 wp : TEXCOORD2;     // world position
    nointerpolation float4 par : TEXCOORD3;  // family, life (0 to 1), size, seed
    nointerpolation uint info : TEXCOORD4;   // the captured draw's family and blend
    nointerpolation float3 mv : TEXCOORD5;   // its velocity (units a second), for the motion pass
};
#ifdef OIT
struct PO { float4 acc : SV_Target0; float rev : SV_Target1; };
// weighted blended order independent transparency (McGuire and Bavoil): the colour weighted by its opacity and
// nearness, and the product of what shows through
PO Out(float3 c, float a, float dist) {
    // nothing broken into the sums (a NaN there showed as a black hole for as long as the history kept it), opacity
    // no more than whole (more turned what shows through negative), light within reason
    if (any(!isfinite(c)) || !isfinite(a) || !isfinite(dist)) c = 0, a = 0;
    a = saturate(a);
    c = clamp(c,0,64);
    // the paper's weight; the sums are 32 bit floats (d3d12 mp_acc_): in half floats close thick smoke overflowed
    // them and thin smoke ran to nothing, either way a colour of nothing over a whole cover, the smoke turning black
    float z = dist*.02;
    float w = a*clamp(10/(1e-5+pow(z/5,2)+pow(z/200,6)),1e-2,3e3);
    PO o;
    o.acc = float4(c*a,a)*w;
    o.rev = a;
    return o;
}
#else
struct PO { float4 c : SV_Target0; };
PO Out(float3 c, float a, float dist) {
    if (any(!isfinite(c)) || !isfinite(a)) c = 0, a = 0;
    a = saturate(a);
    PO o; o.c = float4(clamp(c,0,64)*a,a); return o;
}
#endif

float SoftFade(float4 pos, float dist, float size) {
    float sd = SceneDist(pos.xy);
    return saturate((sd-dist)/max(size*camr.w,.05))*saturate((dist-.3)/max(size,.3));
}

// the GPU particles: camera facing quads, sparks stretched along their flight
VO vsgpu(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    VO o = (VO)0;
    uint cap = (uint)sim.y;
    uint id = rlists[(misc.w>.5 ? cap : 0)+iid];
    P p = rparts[id];
    uint t = p.fam&0xFFu;
    float life = saturate(p.age/max(p.life,1e-3));
    float sz = p.size*PuffScale(life,p.grow);
    static const float2 kC[6] = {float2(-1,-1),float2(1,-1),float2(-1,1),float2(-1,1),float2(1,-1),float2(1,1)};
    float2 c = kC[vid%6u];
    float3 R = camr.xyz, U = camu.xyz;
    if (t==F_RAIN) {
        // a drop: a thin streak along its fall against the camera's motion, as a shutter sees it
        float3 mv = p.vel-camv.xyz, to = normalize(p.pos-eye.xyz);
        float3 vv = mv-to*dot(mv,to);
        float sp = max(length(vv),1e-3);
        if (length(vv)>1e-3) {  // (one falling straight at the camera keeps the camera's axes)
            U = vv/sp;
            R = normalize(cross(U,to));
        }
        float len = .25+min(sp*.03,1.5);
        o.wp = p.pos+R*c.x*sz-U*(c.y*.5+.5)*len;
    } else if (t==F_SPARK || t==F_EMBER) {
        // streaked along its motion; one moving as the game's particle does (Born: follow) along its motion against
        // the camera's, as a shutter would blur it: a tracer's ahead along the shot, a glint riding with a following
        // aircraft's guns hardly at all
        bool follow = (p.fam&0x200u)!=0;
        float3 mv = follow ? p.carry-camv.xyz : p.vel;
        float3 vv = mv-normalize(p.pos-eye.xyz)*dot(mv,normalize(p.pos-eye.xyz));
        float sp = length(vv);
        if (sp>.5) {
            U = vv/sp;
            R = normalize(cross(U,normalize(p.pos-eye.xyz)));
            float len = sz+min(sp*(follow ? .025 : t==F_SPARK ? .06 : .035),t==F_SPARK ? 6. : 3.);
            o.wp = p.pos+R*c.x*sz-U*(c.y*.5+.5)*len;
        } else {
            o.wp = p.pos+(R*c.x+U*c.y)*sz;
        }
    } else if (t==F_MIST && (p.fam&0x100u)!=0 && wisp.x>0) {
        // a cloud wisp (from the game's cloud puffs round the plane): drawn out into a streak along its motion against
        // the camera's, the way the plane flies through it (left, right, up, down or straight on), longer the faster
        float3 to = normalize(p.pos-eye.xyz), mv = p.vel-camv.xyz;
        float3 vv = mv-to*dot(mv,to);
        float sp = length(vv);
        if (sp>.5) {
            U = vv/sp;
            R = normalize(cross(U,to));
        }
        float len = sz*(1+min(sp*.02,6.)*wisp.x), w = sz*.45*wisp.y;
        o.wp = p.pos+R*c.x*w+U*c.y*len;
    } else {
        float a = p.seed*6.2831853+p.age*(p.seed-.5)*.6;
        float2 rc = float2(c.x*cos(a)-c.y*sin(a),c.x*sin(a)+c.y*cos(a));
        o.wp = p.pos+(R*rc.x+U*rc.y)*sz;
    }
    float4 q = ToClip(o.wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.loc = c;
    o.uv = c*.5+.5;
    o.par = float4(float(t),life,sz,p.seed+float(p.fam>>8));
    o.mv = p.vel;
    return o;
}

PO psgpu(VO i) {
    uint t = (uint)i.par.x;
    float life = i.par.y, sz = i.par.z, seed = frac(i.par.w);
    uint flags = (uint)i.par.w;  // its family's bits over 8: 1 hot, 2 following, 4 a tracer's smoke
    bool hot = (flags&3u)!=0, trail = (flags&4u)!=0;
    float dist = length(i.wp-eye.xyz);
    if (t==F_RAIN) {
        // grey white water lit by the sky and the sun, thin across, fading in and out over its fall
        float across = 1-abs(i.loc.x);
        float a = .22*across*smoothstep(0,.1,life)*(1-smoothstep(.85,1,life))*SoftFade(i.pos,dist,.2)*Fog(dist);
        float3 c = amb.rgb*.9+suncol.rgb*.15+.08;
        return Out(c,a,dist);
    }
    float r2 = dot(i.loc,i.loc);
    if (r2>=1) discard;
    float soft = SoftFade(i.pos,dist,sz);
    if (t==F_SPARK || t==F_EMBER) {
        float core = exp(-r2*4);
        float fade = t==F_SPARK ? 1-life : sin(3.14159*sqrt(life))*(.7+.3*sin(eye.w*13+seed*40));
        // an ember cools as it flies: from yellow white heat down to a dull red
        float3 c = t==F_SPARK ? lerp(float3(4,3.2,2),float3(3,1.2,.3),life)
                 : Blackbody(lerp(hot ? 2400. : 2000.,1000.,life))*float3(3.2,2.6,2.2)*(hot ? 1.3 : 1);
        float a = core*fade*soft*Fog(dist);
        PO o;
#ifdef OIT
        o.acc = 0; o.rev = 0;
#else
        o.c = float4(c*a,0);
#endif
        return o;
    }
    // a puff: a sphere's thickness eaten by its billows, which drift as it ages; where a plane's wake runs through
    // it, its billows are swirled along the wake's flow and its middle thinned (a tunnel with rolling edges)
    float th = sqrt(1-r2), n;
    float4 wk = wind.w>.5 ? WakeAt(i.wp) : 0;
    float2 swirl = float2(dot(wk.xyz,camr.xyz),dot(wk.xyz,camu.xyz))/max(sz,1.)*.7;
    swirl *= min(1.0,1.6/max(length(swirl),1e-4));
    float dens = PuffDensity(i.loc-swirl,seed,i.par.y*8,n)*(1-.95*saturate(wk.w*1.5));
    // smoke from fire starts dark and greys as it cools and spreads; plain smoke is grey
    // spray and its mist: white water with the sea's blue green in it
    // a cloud wisp (mist marked hot: from the game's cloud puffs round the plane): grey white as a thin cloud is,
    // streaked along its flight past the camera (vsgpu): fine strands along it, thinning toward its ends
    bool cw = t==F_MIST && hot;
    if (cw && wisp.x>0) {
        float strands = Fbm(float3(i.loc.x*3.2,i.loc.y*.35,seed*7.));
        dens = saturate(dens*.45+saturate(strands*1.5-.15)*.75)*(1-i.loc.y*i.loc.y*.6);
    }
    float3 base = trail ? lerp(float3(.36,.36,.38),float3(.52,.52,.54),life)
                : cw ? float3(.8,.82,.86) : t==F_DUST ? float3(.46,.38,.28) : t==F_MIST ? float3(.84,.93,.95)
                : t==F_WATER ? float3(.74,.9,.92)
                : (hot ? lerp(float3(.2,.19,.18),float3(.5,.49,.48),smoothstep(.05,.6,life)) : float3(.5,.5,.51));
    float alpha = trail ? .26 : t==F_WATER ? .55 : t==F_MIST ? .22 : t==F_DUST ? .4 : .3;
    // thinner as it spreads out
    alpha *= dens*smoothstep(0,.025,life)*(1-smoothstep(.45,1,life))*lerp(1,.5,life)*soft*Fog(dist);
    // the billows' own shape in the normal: lumps catch the sun on their sunward side
    float3 V = normalize(eye.xyz-i.wp);
    float2 gl = float2(Billow(i.loc+float2(.06,0),seed,i.par.y*8)-n,Billow(i.loc+float2(0,.06),seed,i.par.y*8)-n)/.06;
    float3 nrm = normalize(float3((i.loc.x-gl.x*.35)*camr.xyz+(i.loc.y-gl.y*.35)*camu.xyz)+V*th);
    float self = saturate(dot(nrm,sun.xyz)*.5+.5);
    // thin edges let the light through, thick middles shade themselves; spray and mist scatter the light all
    // through them (white water, bright even away from the sun)
    float shade = lerp(1,.25+.75*self,saturate(suncol.w/4))*(.7+.3*(1-dens));
    bool wet = (t==F_WATER || t==F_MIST) && !cw;
    if (wet) shade = lerp(shade,1,.6);
    // lit in linear light, written to the frame (gamma) as the debris' are: unconverted, every puff came out far
    // too dark and the low sun's orange turned it brown
    float3 c = pow(saturate(base*Lit(i.wp,nrm,shade)*(wet ? 1.3 : 1)),1/2.2);
    if (alpha<.003) discard;
    return Out(c,alpha,dist);
}

// the game's own particles, captured: its quads with its texture
VO vsquad(uint vid : SV_VertexID) {
    VO o = (VO)0;
    QV v = quads[vid];
    o.wp = v.pos;
    o.mv = v.vel;
    float gain = 1;
    if (v.hw>0) {
        // a tracer's streak, built here from its middle, axis and width: the game's is a flat strip fixed in the
        // world, gone to nothing seen edge on (from behind a plane flying straight, firing ahead). Its length kept
        // along its axis, its width turned to face the camera and at least three pixels across (camu.w is half a
        // pixel: the old minimum came out a pixel wide, which the texture's soft edges dimmed to nothing); seen end
        // on, a dot of light as long as it is wide (its head). Its place and motion are the game's own
        bool alu = (v.info&0x400u)!=0;
        float along = alu ? v.loc.x : v.loc.y, across = alu ? v.loc.y : v.loc.x;
        float3 A = v.vel, V = v.pos-eye.xyz;
        float dist = max(length(V),1e-3);
        V /= dist;
        float hw = max(v.hw,dist*camu.w*3.);
        float3 S = cross(A,V)+camr.xyz*(length(A)*.02+1e-5);
        float3 Ap = A-V*dot(A,V);
        float lp = length(Ap);
        float3 Ad = lp>1e-5 ? Ap/lp : camu.xyz;
        o.wp = v.pos+A*along+Ad*(along*max(hw-lp,0.))+normalize(S)*(across*hw);
        // as bright over the wider strip as the thin one was, but not dimmed below 80%: it is a light seen from far
        gain = max(v.hw/hw,.8);
        // seen end on (shorter on screen than wide, a dot): its near end, perspective's larger, covers the dot, and a
        // tracer's texture fades to nothing toward its tail (the end toward a camera behind the guns), so the dot
        // showed the faded tail alone. psquad then takes the brightest of its texture along its length: mv.x half
        // that span, mv.y how much a dot it is (the motion pass skips tracers: mv unused there)
        o.mv = float3(v.pad.y,1-smoothstep(hw,hw*3,lp),0);
    }
    float4 q = ToClip(o.wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.uv = v.uv;
    o.loc = v.loc;
    o.col = float4(v.col&255u,(v.col>>8)&255u,(v.col>>16)&255u,v.col>>24)/255.0;
    o.par = float4(gain,0,v.size,v.pad.x);
    o.info = v.info;
    return o;
}

PO psquad(VO i) {
    uint fam = i.info&0xFFu;
    bool add = (i.info&0x100u)!=0, premul = (i.info&0x200u)!=0;
    float4 tx = tex.Sample(wrap,i.uv);
    float4 c = tx*i.col;
    // premultiplied:, its colour taken back out of its alpha; additive (ONE, ONE), its alpha ignored as the blend did
    if (premul) { if (add) c.a = 1; else c.rgb = c.a>1e-3 ? c.rgb/c.a : 0; }
    float dist = length(i.wp-eye.xyz);
    float size = max(i.par.z,.1);
    // a tracer is a thin streak: softened against the scene and the camera over its width, not its length
    // (which faded the tracers near the guns, and over water close below, out altogether)
    float soft = SoftFade(i.pos,dist,fam==F_TRACER ? min(size,.5) : size);
    float r2 = dot(i.loc,i.loc);
    bool onquad = any(i.loc!=0);
    float th = onquad ? sqrt(saturate(1-r2)) : 1;
    float seed = i.par.w;
    // no vanilla picture on a puff: smoke, dust, mist, spray and sparks take only the game's colour, fade and flipbook
    // from its texture (the average over it, the top of its mips) and draw a shape of ours. Their pictures (blast3's
    // dark starburst, the water drops' ragged white discs, the spark bursts) had read as balls of radial spikes
    float4 avg = tex.SampleLevel(wrap,i.uv,14)*i.col;
    if (premul) { if (add) avg.a = 1; else avg.rgb = avg.a>1e-3 ? avg.rgb/avg.a : 0; }
    if (onquad && fam!=F_FIRE && fam!=F_EXPLOSION && fam!=F_TRACER && fam!=F_SPARK) {
        // the game's colour; its shape and opacity are the volume's (below)
        if (add) c = float4(avg.rgb*2,1);
        else c = float4(avg.rgb,1);
    }
    if (fam==F_FIRE || fam==F_EXPLOSION) {
        // burning: the texture's light, hotter where it is bright, with a volume's turbulence when volumetric
        uint steps = dist>lim.z ? 0 : (uint)opts.z;
        // fewer steps the more of the screen it covers (a close fireball's every pixel marched had slowed the frame)
        steps = min(steps,(uint)max(1.,opts.z*saturate(180*dist*camu.w*2/max(size,.1))+.5));
        float flick = 1;
        if (steps>0) {
            float acc = 0;
            float jo = MarchOffset(i.pos.xy,.5);
            [loop] for (uint s=0; s<steps; ++s) {
                float z = (float(s)+jo)/float(steps)*2-1;
                acc += Fbm(float3(i.loc*2.2+seed*9,z*th*1.5+eye.w*1.7));
            }
            flick = .6+.8*acc/float(steps);
        }
        if (fam==F_EXPLOSION && onquad) {
            // an explosion's fireball (the game's sprite, as the game moves it): ours, not the game's picture, whose
            // spiked starburst, brightened and stacked sprite over sprite, had drawn as white balls of radial spikes in
            // every blast. A billowing ball of burning gas over the quad, its brightness the picture's average (the
            // top of its mips: the game's fade and flipbook carried through, the spikes averaged away), a yellow
            // orange heart cooling to a dull red edge, kept below white where they stack
            float amp = saturate(dot(avg.rgb,float3(.3,.59,.11))*(add ? 2.2 : 1.6));
            float b = Billow(i.loc,seed,eye.w*2);
            float rr = length(i.loc)/(.55+.5*b);
            float dens = saturate(1-rr);
            dens = dens*dens*(3-2*dens);
            float heat = dens*dens;
            float3 hotc = Blackbody(1000+1200*heat)*(.35+.75*heat);
            c.rgb = hotc*amp*dens*flick;
            c.a = add ? 1 : saturate(avg.a*2*dens);
        } else {
        float lum = dot(c.rgb,float3(.3,.59,.11));
        // its temperature from how bright the texture burns there: the dim edges a deep red, an orange body, a
        // yellow orange core. The game's fireball sprites last seconds and stack, so the lift stays small: a hotter
        // core (3000 K, nearly doubled) had kept a cream white flash burning in the smoke
        float hot = saturate((lum-.25)/.75);
        float3 hotc = Blackbody(1000+1500*hot*hot);
        c.rgb = lerp(c.rgb,hotc*lum,.55)*(1.0+.35*hot*hot)*flick;
        }
        // faded to nothing before the sprite's edges: the brightening above lifted its texture's faint border, and a
        // gun's flame over a bright sky showed its quad as a square cut out of the air
        if (onquad) c *= 1-smoothstep(.72,.98,max(abs(i.loc.x),abs(i.loc.y)));
        // faded out as the camera flies into it: a large fireball (a blimp's) close by had covered the screen in its
        // added light, stacked sprite over sprite
        c *= smoothstep(0.,1.,saturate((dist-size*.5)/max(size*1.5,.5)));
    } else if (fam==F_TRACER) {
        // a pyrotechnic tracer (a pellet of magnesium and a strontium or barium salt burning in its base): white hot
        // where it burns, the salt's colour (the game's texture's tint) in the glow round it, the streak the
        // shutter's. Brighter with distance, as a real one reads for kilometres: far off it is under a pixel wide and
        // would otherwise fade to nothing. Its shape, place and motion are the game's own
        if (i.mv.y>0 && i.mv.x>0) {
            // a dot (end on): the brightest of the texture along the tracer's length, its head, where it burns
            bool alu = (i.info&0x400u)!=0;
            float ua = alu ? i.uv.x : i.uv.y, la = alu ? i.loc.x : i.loc.y;
            float mid = ua-la*i.mv.x;
            float4 best = c;
            float bl = max(c.r,max(c.g,c.b))*c.a;
            [unroll] for (int k=0; k<9; ++k) {
                float2 u2 = i.uv;
                float t = mid+(k/4.-1)*i.mv.x*.95;
                if (alu) u2.x = t; else u2.y = t;
                float4 s = tex.SampleLevel(wrap,u2,0)*i.col;
                if (premul) { if (add) s.a = 1; else s.rgb = s.a>1e-3 ? s.rgb/s.a : 0; }
                float sl = max(s.r,max(s.g,s.b))*s.a;
                if (sl>bl) best = s, bl = sl;
            }
            c = lerp(c,best,i.mv.y);
        }
        float lum = max(c.r,max(c.g,c.b));
        float3 tint = c.rgb/max(lum,1e-4);
        float core = smoothstep(.55,1.,lum);
        float reach = 1+smoothstep(150.,2500.,dist);
        c.rgb = lerp(tint,float3(1,.97,.9),core*.8)*lum*(1.8+2.2*core)*reach*(i.par.x>0 ? i.par.x : 1.);
    } else if (fam==F_SPARK) {
        // sparks of ours, not the game's spark burst (a starburst on the explosion's large card): a few small hot
        // points scattered over the inner third of the card and a faint core, as bright as the picture was on average
        if (onquad) {
            float amp = saturate(dot(avg.rgb,float3(.3,.59,.11))*(add ? 3 : 2));
            float sp = .5*exp(-r2*160);
            [unroll] for (int k=0; k<6; ++k) {
                float2 h = frac(sin(float2(seed*91.7+k*12.9898,seed*47.3+k*78.233))*43758.5453);
                float2 d = i.loc-(h-.5)*.7;
                sp += exp(-dot(d,d)*2500);
            }
            c = float4(float3(1,.72,.38)*3*amp*sp,1);
            if (!add) c.a = saturate(sp);
        } else c.rgb *= 2.2;
    } else {
        // smoke, dust, mist, spray: lit as a volume of the texture's shape that shades itself. Spray takes the sea's
        // white blue green whatever the texture's tint
        bool wet = fam==F_WATER || fam==F_MIST;
        if (fam==F_WATER) c.rgb = lerp(c.rgb,max(dot(c.rgb,float3(.3,.59,.11)),.55)*float3(.8,.95,1.),.75);
        // a trail ribbon (no place on a puff: a rocket's smoke stretched along its path): grey white whatever the
        // texture's tint, which the low sun's light had turned a muddy brown
        if (!onquad) c.rgb = lerp(c.rgb,max(dot(c.rgb,float3(.3,.59,.11)),.5)*float3(.93,.94,.96),.8);
        uint steps = dist>lim.z ? 0 : (uint)opts.y;
        // fewer steps the more of the screen it covers (close smoke after an explosion had slowed the frame)
        steps = min(steps,(uint)max(1.,opts.y*saturate(180*dist*camu.w*2/max(size,.1))+.5));
        float shade = 1;
        float3 nrm = normalize(eye.xyz-i.wp);
        if (onquad) nrm = normalize(i.loc.x*camr.xyz+i.loc.y*camu.xyz+nrm*th);
        float self = saturate(dot(nrm,sun.xyz)*.5+.5);
        if (onquad) {
            // a puff: a volume of smoke marched along the view through its sphere, front to back. Its opacity from its
            // density (as thick as the game's colour and fade say), lit by the sun through itself (the light left
            // after the smoke between each step and the sun): bright where the sun falls on it, dark in its core and
            // on its far side, thin wisps glowing. A plane's wake through it swirls it and clears a rolling tunnel
            float4 wk = wind.w>.5 ? WakeAt(i.wp) : 0;
            float2 swirl = float2(dot(wk.xyz,camr.xyz),dot(wk.xyz,camu.xyz))/max(size,1.)*.7;
            swirl *= min(1.0,1.6/max(length(swirl),1e-4));
            float3 sl = float3(dot(sun.xyz,camr.xyz),dot(sun.xyz,camu.xyz),dot(sun.xyz,normalize(i.wp-eye.xyz)));
            uint vs = clamp(steps,4u,12u);
            float dz = 2*th/float(vs);
            float jo = MarchOffset(i.pos.xy,.5);
            float thick = saturate(avg.a*1.8)*(1-.95*saturate(wk.w*1.5));
            float ext = 6.5*thick;
            float T = 1, lsum = 0, hsum = 0, wsum = 0;
            [loop] for (uint s=0; s<vs; ++s) {
                float3 sp = float3(i.loc*.97-swirl,-th+(float(s)+jo)*dz);
                float d = SmokeDensity(sp,seed,eye.w,true);
                if (d<=.002) continue;
                float od = SmokeDensity(sp+sl*.3,seed,eye.w,false)+SmokeDensity(sp+sl*.75,seed,eye.w,false);
                float tl = exp(-od*.42*ext);
                float a = 1-exp(-d*ext*dz);
                float wgt = T*a;
                lsum += wgt*tl, hsum += wgt*(sp.y*.5+.5), wsum += wgt;
                T *= 1-a;
                if (T<.01) break;
            }
            float cover = 1-T;
            shade = wsum>1e-5 ? lsum/wsum : 1;
            float height = wsum>1e-5 ? hsum/wsum : .5;
            // the sky's light from above, less deep inside (the dense heart darker than its rim)
            shade = shade*saturate(suncol.w/2+.25)+(1-saturate(suncol.w/2+.25))*.6;
            c.rgb *= .7+.45*height;
            if (add) c.rgb *= cover;
            else c.a = cover;
        } else if (steps>0) {
            // marched toward the sun through the puff's sphere: the light left after its density
            float tr = 0;
            float3 sl = float3(dot(sun.xyz,camr.xyz),dot(sun.xyz,camu.xyz),dot(sun.xyz,normalize(i.wp-eye.xyz)));
            float jo = MarchOffset(i.pos.xy,1.);
            [loop] for (uint s=1; s<=steps; ++s) {
                float3 q = float3(i.loc,0)+sl*((float(s)-1+jo)/float(steps))*1.2;
                float rr = dot(q,q);
                if (rr<1) tr += (1-rr)*(.6+.8*Fbm(q*1.8+seed*11+eye.w*.05));
            }
            shade = exp(-tr*2.2/float(steps)*saturate(suncol.w/2+.25));
        } else {
            shade = lerp(1,.3+.7*self,saturate(suncol.w/4));
        }
        // the texture's colour into linear light, lit, and back to the frame's gamma (as the debris' smoke)
        if (wet) shade = lerp(shade,1,.6);
        if (sun.w>.5) c.rgb = pow(saturate(pow(max(c.rgb,0),2.2)*Lit(i.wp,nrm,shade)*(wet ? 1.5 : 1.15)),1/2.2);
    }
    // a tracer is a light: the haze dims it far less than it hides a puff of smoke (faded out altogether toward the
    // fog's end, the tracers fired ahead were gone a short way past the guns)
    c.a *= soft*(fam==F_TRACER ? lerp(Fog(dist),1.,.8) : Fog(dist));
    if (c.a<.003 && !add) discard;
#ifdef OIT
    return Out(c.rgb,c.a,dist);
#else
    if (any(!isfinite(c))) discard;
    PO o;
    o.c = float4(clamp(c.rgb,0,64)*saturate(c.a),add ? 0 : saturate(c.a));
    return o;
#endif
}

// the effects' own motion for the upscaler and the frame generator (D3D12Backend::EffectsMotion): a pixel an effect
// covers moved as the effect moves at its own depth (the camera's move, and the effect's velocity over the frame),
// not as the scene behind it, weighted by how much the effects changed it (the reactive mask, t4) and by the shape's
// cover. pvp holds this frame's clip space to last frame's (the upscaler's), wind.xy the jitter, sim.x the step
float4 EffectMotion(float4 pos, float3 wp, float3 vel, float w) {
    w *= saturate(tex2.Load(int3(pos.xy,0)).r/.85);
    if (w<.01) discard;
    float2 ndc = float2(pos.x*scr.z*2-1,1-pos.y*scr.w*2)-wind.xy;
    float4 c = float4(ndc,pos.z,1);
    float4 q = float4(dot(pvp[0],c),dot(pvp[1],c),dot(pvp[2],c),dot(pvp[3],c));
    float2 prev = q.w>1e-6 ? q.xy/q.w : ndc;
    float4 a = ToClip(wp), b = ToClip(wp-vel*sim.x);
    if (a.w>1e-3 && b.w>1e-3) prev += b.xy/b.w-a.xy/a.w;
    float2 mv = prev-ndc;
    return float4(mv.x*.5*scr.x,-mv.y*.5*scr.y,0,w);
}
float4 psquadmv(VO i) : SV_Target {
    uint fam = i.info&0xFFu;
    // sparks and tracers: fast thin streaks the game moves (their motion unknown here), left to the scene's
    if (fam==F_TRACER || fam==F_SPARK) discard;
    // as strong as the shape psquad draws (a puff of ours over its quad, not the game's picture: its spikes and
    // corners had moved where nothing was drawn)
    float r2 = dot(i.loc,i.loc);
    bool onquad = any(i.loc!=0);
    float4 c = (onquad ? tex.SampleLevel(wrap,i.uv,14) : tex.Sample(wrap,i.uv))*i.col;
    float a = (i.info&0x100u)!=0 ? max(c.r,max(c.g,c.b)) : c.a;
    if (onquad) a *= exp(-3.2*r2)*2;
    return EffectMotion(i.pos,i.wp,i.mv,saturate(a*3));
}
float4 psgpumv(VO i) : SV_Target {
    uint t = (uint)i.par.x;
    float r2 = dot(i.loc,i.loc);
    if (t==F_RAIN || r2>=1) discard;
    // its motion as strong as it shows (its billowed shape and fade, as psgpu draws it): over its whole disc, an
    // explosion's puffs flying out of the blast had handed their outward motion to the fireball showing through their
    // thin edges and gaps, and the upscaler and frame generator dragged its light outward into spiked radial streaks
    float w;
    if (t==F_SPARK || t==F_EMBER) {
        w = saturate(exp(-r2*4)*1.5);
    } else {
        float life = i.par.y, n;
        float dens = PuffDensity(i.loc,frac(i.par.w),life*8,n);
        float a = .3*dens*smoothstep(0,.025,life)*(1-smoothstep(.45,1,life))*lerp(1,.5,life);
        w = saturate(a*3);
    }
    return EffectMotion(i.pos,i.wp,i.mv,w);
}
// an Effekseer effect (its place and reach, t6): a disc facing the camera on the near side of the space it fills
VO vsspot(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    VO o = (VO)0;
    E e = heats[iid];
    static const float2 kC[6] = {float2(-1,-1),float2(1,-1),float2(-1,1),float2(-1,1),float2(1,-1),float2(1,1)};
    float2 c = kC[vid%6u];
    float3 to = e.pos-eye.xyz;
    float d = length(to);
    float3 ctr = e.pos-to/max(d,1e-3)*min(e.size*.5,max(d-1,0.)*.5);
    o.wp = ctr+(camr.xyz*c.x+camu.xyz*c.y)*e.size;
    float4 q = ToClip(o.wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.loc = c;
    o.mv = e.vel;
    return o;
}
float4 psspotmv(VO i) : SV_Target {
    float r2 = dot(i.loc,i.loc);
    if (r2>=1) discard;
    return EffectMotion(i.pos,i.wp,i.mv,saturate((1-r2)*2));
}

// the order independent targets over the frame
float4 vsfull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id<<1)&2,id&2);
    return float4(uv*float2(2,-2)+float2(-1,1),0,1);
}
// up from the reduced size depth aware (a joint bilateral filter): of the four texels round it, those whose scene lies
// at this pixel's distance count, so smoke softened against a near edge does not halo over what is behind it
float4 pscomposite(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy*scr.zw;
    uint lw, lh;
    tex.GetDimensions(lw,lh);
    float2 lsz = float2(lw,lh);
    float2 lp = uv*lsz-.5, b = floor(lp), f = lp-b;
    float dc = min(SceneDist(pos.xy),1e6);
    float4 acc = 0;
    float rev = 0, wsum = 0;
    [unroll] for (uint k=0;k<4;++k) {
        float2 o = float2(k&1u,k>>1);
        int2 at = clamp(int2(b+o),int2(0,0),int2(lsz)-1);
        float wb = (o.x>0 ? f.x : 1-f.x)*(o.y>0 ? f.y : 1-f.y);
        float di = min(SceneDist((float2(at)+.5)/lsz*scr.xy),1e6);
        float w = (wb+1e-4)*exp(-abs(di-dc)/max(dc*.03,.1));
        acc += tex.Load(int3(at,0))*w;
        rev += tex2.Load(int3(at,0)).r*w;
        wsum += w;
    }
    if (wsum<1e-6) {
        acc = tex.SampleLevel(lin,uv,0);
        rev = tex2.SampleLevel(lin,uv,0).r;
    } else {
        acc /= wsum;
        rev /= wsum;
    }
    // (broken sums, or a cover with no colour summed: nothing drawn there rather than a black hole)
    if (any(!isfinite(acc)) || !isfinite(rev) || acc.a<1e-20) discard;
    // the temporal layer (camv.w): premultiplied, its cover in alpha
    if (camv.w>.5) {
        if (acc.a<=.001) discard;
        return float4(acc.rgb/acc.a,acc.a);
    }
    if (rev>=.999) discard;
    float3 c = acc.rgb/max(acc.a,1e-5);
    return float4(c,1-rev);
}

// the blended layer's temporal accumulation (particle_temporal, after the upscale), at its reduced size: this frame
// resolved, premultiplied by its cover (tex the sums, tex2 what shows through)
float4 psoitresolve(float4 pos : SV_Position) : SV_Target {
    int3 t = int3(pos.xy,0);
    float4 acc = tex.Load(t);
    float a = 1-tex2.Load(t).r;
    if (any(!isfinite(acc)) || !isfinite(a)) return 0;
    return float4(acc.rgb/max(acc.a,1e-5)*a,a);
}
// then blended with the history (tex2) where this pixel's scene was last frame (pvp), the history clamped to this
// frame's 3x3 neighbours so that moving smoke leaves no trail; camv.w 0: no history (a cut, a new level)
float4 psoittemporal(float4 pos : SV_Position) : SV_Target {
    int2 at = int2(pos.xy);
    uint w, h;
    tex.GetDimensions(w,h);
    float4 cur = tex.Load(int3(at,0));
    if (any(!isfinite(cur))) cur = 0;
    if (camv.w<.5) return cur;
    float4 lo = cur, hi = cur;
    [unroll] for (int y=-1;y<=1;++y) {
        [unroll] for (int x=-1;x<=1;++x) {
            float4 n = tex.Load(int3(clamp(at+int2(x,y),int2(0,0),int2(w,h)-1),0));
            lo = min(lo,n);
            hi = max(hi,n);
        }
    }
    float2 ndc = float2(pos.x*scr.z*2-1,1-pos.y*scr.w*2);
    float3 dir = normalize(Unproject(ndc,.5)-eye.xyz);
    float3 wp = eye.xyz+dir*min(SceneDist(pos.xy),1500.);
    float4 q = float4(dot(pvp[0],float4(wp,1)),dot(pvp[1],float4(wp,1)),dot(pvp[2],float4(wp,1)),dot(pvp[3],float4(wp,1)));
    if (q.w<=1e-4) return cur;
    float2 uv = float2(q.x/q.w*.5+.5,.5-q.y/q.w*.5);
    if (any(uv<0) || any(uv>1)) return cur;
    float4 hist = tex2.SampleLevel(lin,uv,0);
    if (any(!isfinite(hist))) return cur;  // (a broken history is not carried on)
    hist = clamp(hist,lo,hi);
    return lerp(hist,cur,.25);
}

// heat distortion: a quad over each hot source, rising, bending the frame's copy behind it
struct HO {
    float4 pos : SV_Position;
    float2 loc : TEXCOORD0;
    nointerpolation float4 h : TEXCOORD1;  // strength, seed, size, 0
};
HO vsheat(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    HO o = (HO)0;
    E e = heats[iid];
    static const float2 kC[6] = {float2(-1,-1),float2(1,-1),float2(-1,1),float2(-1,1),float2(1,-1),float2(1,1)};
    float2 c = kC[vid%6u];
    float s = e.size*2.2;
    float3 wp = e.pos+float3(0,s*.6,0)+(camr.xyz*c.x+camu.xyz*c.y*1.4)*s;
    float4 q = ToClip(wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.loc = c;
    o.h = float4(e.heat,e.seed,s,0);
    return o;
}
float4 psheat(HO i) : SV_Target {
    float r2 = dot(i.loc,i.loc);
    if (r2>=1) discard;
    float fall = (1-r2)*(1-r2)*saturate(i.loc.y*.5+.8);
    float t = eye.w;
    float2 n = float2(Noise3(float3(i.loc*3+float2(0,-t*2.5),i.h.y*9)),Noise3(float3(i.loc*3+float2(5.2,-t*2.5),i.h.y*9+3)))-.5;
    float2 uv = i.pos.xy*scr.zw+n*misc.y*.012*i.h.x*fall;
    return float4(tex.SampleLevel(lin,uv,0).rgb,fall*saturate(i.h.x));
}
)";

}  // namespace gpu::modern_particles
