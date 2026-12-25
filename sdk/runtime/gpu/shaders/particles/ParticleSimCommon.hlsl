// the live pool (u0: emitted onto, read by cssim), the other (u3: the survivors packed into it), the draw lists (u1),
// the counts and draw arguments (u2: Args below), the indirect dispatch's thread groups (u4)
RWStructuredBuffer<PK> parts : register(u0);
RWStructuredBuffer<uint> lists : register(u1);
RWByteAddressBuffer args : register(u2);
RWStructuredBuffer<PK> outp : register(u3);
RWByteAddressBuffer dargs : register(u4);
// the trails (ribbons behind sparks and embers): a persistent pool of slots (u5: kTrailPts points and a header each)
// handed out from a free list (u6, its count at A_TFREE: MiniEngine's dead list): taken at a particle's birth, given
// back at its death
RWStructuredBuffer<float4> trails : register(u5);
RWStructuredBuffer<uint> tfree : register(u6);
StructuredBuffer<E> emitters : register(t2);
// the simulated sea's displacement (modern_water: kCascades layers, x y z displacement and foam): the waves' height
// under a point, the cascades summed as the sea's own vertex shader sums them (ocean.x 0: the flat sea at height 0)
Texture2DArray<float4> seadisp : register(t5);
float SeaAt(float2 xz) {
    if (ocean.x<.5) return 0;
    float h = 0;
    [unroll] for (uint c=0;c<3;++c) h += seadisp.SampleLevel(wrap,float3(xz*ocean[c+1],c),0).y;
    return h;
}
// the static world's distance field round the camera (particle_sdf.h: unsigned, the distance to the nearest surface
// within a few cells of one), t6 of the simulation: where it is, and which way is away from the surface
Texture3D<float> sdf : register(t6);
float SdfAt(float3 q) {
    float3 u = (q-sdfo.xyz)/(sdfo.w*float3(SDF_NX,SDF_NY,SDF_NZ));
    if (tier.z<.5 || any(u<0) || any(u>1) || any(!isfinite(u))) return 1e9;
    return sdf.SampleLevel(lin,u,0);
}
float3 SdfAway(float3 q) {
    float e = sdfo.w*.5;
    float3 g = float3(SdfAt(q+float3(e,0,0))-SdfAt(q-float3(e,0,0)),SdfAt(q+float3(0,e,0))-SdfAt(q-float3(0,e,0)),
                      SdfAt(q+float3(0,0,e))-SdfAt(q-float3(0,0,e)));
    return dot(g,g)>1e-10 && all(abs(g)<1e8) ? normalize(g) : float3(0,1,0);
}
// the shared air (air_field.h, t12 of the simulation): the propellers' wash and the blasts' air, round the camera;
// xyz its motion apart from the level's wind, w how stirred it is
Texture3D<float4> airf : register(t12);
// the wind at a height: weaker near the ground and the sea, full aloft, as the atmosphere's boundary layer holds it
// (the 1/7 power law: the whole of wind.xyz from 100 units up, 0.72 of it at 10, 0.6 at the ground, where NVIDIA
// Flow's boxes take the same share), so a fire's smoke leans little low down and bends over as it rises
float3 WindAt(float3 q) { return wind.xyz*clamp(pow(max(q.y-tier.w,1.)/100.,1./7.),.6,1.); }
// inside the shared air's grid (where it carries the blasts' air itself)
bool InAir(float3 q) {
    float3 u = (q-airo.xyz)/(AIR_CELL*float3(AIR_NX,AIR_NY,AIR_NZ));
    return airo.w>.5 && all(u>=0) && all(u<=1);
}
float4 AirAt(float3 q) {
    float3 u = (q-airo.xyz)/(AIR_CELL*float3(AIR_NX,AIR_NY,AIR_NZ));
    if (airo.w<.5 || any(u<0) || any(u>1) || any(!isfinite(u))) return 0;
    return airf.SampleLevel(lin,u,0);
}
// the tiled occlusion culling's tiles (cstiles): the farthest the frame's depth shows over each 16 pixels square
RWStructuredBuffer<float> tiles : register(u8);
groupshared uint gfar;
