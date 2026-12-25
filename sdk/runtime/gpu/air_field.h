#pragma once
// The shared air: one GPU velocity field round the camera that the effects move in, so the propellers' wash, the
// explosions' blasts and the level's wind push smoke, dust, embers, spray and NVIDIA Flow's smoke and fire alike.
//
// A world space 3D texture (kNx x kNy x kNz cells of kCell units, R16G16B16A16F, two of them in turn) follows the
// camera in whole cells. Each frame csairfield (Shader Model 6.6 with DXC, else 5.0) moves last frame's air along
// itself and the wind (semi-Lagrangian), lets it settle, and stirs in:
//   - propeller wash: behind each aircraft near the camera, a slipstream (pushed back, widening, fading along its
//     length) turning about the aircraft's axis (the swirl a propeller gives it);
//   - blasts: a front of air running out from each explosion, then carried on and settling, so smoke well away from
//     the blast still drifts a little after the bang.
// xyz is the air's motion apart from the level's wind (added where it is read), w how stirred it is (0 to 1).
// The planes' wakes (gpu/airflow.h's capsules) are not stirred in: every effect already reads them exactly, sharper
// than these cells could hold. csairprobe adds them back where the CPU needs the whole air: at the NVIDIA Flow boxes
// (their wind), read back kFrames later.
//
// Read by the GPU particles' simulation (gpu_particles.h cssim: AirAt, t12) and, through the probes, by Flow.
#include <cstdint>

#include "gpu/shaders.h"  // kWakeRows

namespace gpu::air_field {

inline constexpr uint32_t kNx = 96, kNy = 32, kNz = 96;  // 576 x 192 x 576 units round the camera
inline constexpr float kCell = 6.0f;
inline constexpr float kBelow = 64.0f;  // of the grid's height, this much below the camera
inline constexpr uint32_t kWash = 8, kBlasts = 8, kProbes = 16;

// b0 of both passes
struct Constants {
    float origin[4];             // the grid's lowest corner; w the frame's seconds
    float prev[4];               // last frame's corner; w 1 when last frame's field is there to carry on
    float wind[4];               // the level's wind (units a second); w how fast stirred air settles (a second)
    float misc[4];               // x washes, y blasts, z probes, w 1 when the wake rows hold this frame's capsules
    float wash[kWash][2][4];     // [0] the propeller's place, its slipstream's radius; [1] forward (unit) times the
                                 // speed it pushes the air back at, w the swirl's speed
    float blast[kBlasts][2][4];  // [0] place, size; [1] x its age (s), y its strength
    float probe[kProbes][4];     // where csairprobe reads the whole air
    float wake[kWakeRows][4];    // the planes' wakes (gpu/airflow.h rows), for the probes
};
static_assert(sizeof(Constants) % 16 == 0);

// after "#define WAKE_ROWS", gpu/airflow.h kKernelHlsl and kWakeAtHlsl follow kHead
inline constexpr const char* kHead = R"(
#define AIR_N uint3(96,32,96)
#define AIR_CELL 6.0
#define AIR_WASH 8
#define AIR_BLASTS 8
#define AIR_PROBES 16
cbuffer AirC : register(b0) {
    float4 origin, prev, wind, misc;
    float4 wash[2*AIR_WASH];
    float4 blast[2*AIR_BLASTS];
    float4 probe[AIR_PROBES];
    float4 wake[WAKE_ROWS];
};
Texture3D<float4> airIn : register(t0);
RWTexture3D<float4> airOut : register(u0);
RWStructuredBuffer<float4> probes : register(u1);
SamplerState lin : register(s0);
)";

inline constexpr const char* kBody = R"(
// last frame's air at a world place (0 outside its grid, or with none)
float4 AirPrev(float3 p) {
    if (prev.w<.5) return 0;
    float3 u = (p-prev.xyz)/(float3(AIR_N)*AIR_CELL);
    if (any(u<0) || any(u>1) || any(!isfinite(u))) return 0;
    return airIn.SampleLevel(lin,u,0);
}
// a propeller's slipstream at p: where it reaches (0 to 1) in w, the air's motion there in xyz. Behind the
// propeller, widening by 0.15 of its length, fading along it; pushed straight back at the core and turned about the
// axis toward the rim (a swirl that is calm at the very middle)
float4 Wash(float3 p, float4 a, float4 b) {
    float push = length(b.xyz);
    if (push<1e-3 || a.w<=0) return 0;
    float3 fwd = b.xyz/push;
    float3 rel = p-a.xyz;
    float along = dot(rel,-fwd);
    float len = a.w*12;
    if (along<-a.w*.5 || along>len) return 0;
    float3 radial = rel+fwd*along;
    float rl = length(radial);
    float wr = a.w+max(along,0)*.15;
    float fr = exp(-rl*rl/max(wr*wr,1e-4));
    float fa = exp(-max(along,0)/max(len*.4,1e-4))*saturate(along/a.w+.5);
    float3 swirl = cross(fwd,radial)/max(rl,1e-3)*b.w*saturate(rl/max(a.w*.25,1e-3));
    float f = fr*fa;
    return float4((-fwd*push+swirl)*(a.w/wr),f);
}
[numthreads(4,4,4)]
void csairfield(uint3 id : SV_DispatchThreadID) {
    if (any(id>=AIR_N)) return;
    float dt = origin.w;
    float3 p = origin.xyz+(float3(id)+.5)*AIR_CELL;
    // carried along by itself and the wind, then settling
    float4 here = AirPrev(p);
    float4 v = AirPrev(p-(wind.xyz+here.xyz)*dt);
    v.xyz *= exp(-wind.w*dt);
    v.w *= exp(-1.5*dt);
    // the propellers' wash: the air drawn toward the slipstream's own motion, quickly at its core
    uint nw = min((uint)misc.x,(uint)AIR_WASH);
    [loop] for (uint i=0;i<nw;++i) {
        float4 w = Wash(p,wash[2*i],wash[2*i+1]);
        if (w.w<.01) continue;
        v.xyz = lerp(v.xyz,w.xyz,1-exp(-6*dt*w.w));
        v.w = max(v.w,w.w*saturate(length(w.xyz)/25));
    }
    // the blasts: a front running out at 70 units a second, pushing the air before it, weaker with distance
    uint nb = min((uint)misc.y,(uint)AIR_BLASTS);
    [loop] for (uint j=0;j<nb;++j) {
        float4 B = blast[2*j];
        float age = blast[2*j+1].x;
        float3 d = p-B.xyz;
        float r = length(d)+1e-3;
        float front = 4+70*age, width = max(2*AIR_CELL,B.w);
        float x = (r-front)/width;
        if (abs(x)>3 || age>2.5) continue;
        float shell = exp(-x*x);
        float k = blast[2*j+1].y*B.w*exp(-1.2*age)/(1+r/(B.w*4));
        v.xyz += d/r*k*shell*6*dt;
        v.w = max(v.w,shell*saturate(k/20));
    }
    float s = length(v.xyz);
    if (s>60) v.xyz *= 60/s;
    if (any(!isfinite(v))) v = 0;
    airOut[id] = v;
}
// the whole air (its stirring, the planes' wakes; the wind apart) at each probe, after csairfield
[numthreads(AIR_PROBES,1,1)]
void csairprobe(uint id : SV_DispatchThreadID) {
    if (id>=(uint)misc.z) return;
    float3 p = probe[id].xyz;
    float3 u = (p-origin.xyz)/AIR_CELL-.5;
    float4 v = 0;
    if (all(u>=0) && all(u<=float3(AIR_N)-1)) {
        // trilinear by hand (airOut is the field just written, read as it is)
        int3 c = int3(floor(u));
        float3 f = u-c;
        [unroll] for (uint k=0;k<8;++k) {
            int3 o = int3(k&1,(k>>1)&1,(k>>2)&1);
            float w = (o.x ? f.x : 1-f.x)*(o.y ? f.y : 1-f.y)*(o.z ? f.z : 1-f.z);
            v += airOut[uint3(min(c+o,int3(AIR_N)-1))]*w;
        }
    }
    float4 wk = misc.w>.5 ? WakeAt(p) : 0;
    probes[id] = float4(v.xyz+wk.xyz*1.5,max(v.w,wk.w));
}
)";

}  // namespace gpu::air_field
