// The vegetation's constants, resources and shared functions (gpu/vegetation.h fills G in the same order). WAKE_ROWS is
// defined before it; airflow.h's kernel and WakeAt follow this file, the rest of the vegetation after them.
cbuffer G : register(b0) {
    float4 vp[4];       // world to clip, rows (depth not reversed)
    float4 inv[4];      // clip to world
    float4 pvp[4];      // last frame's world to clip (the motion pass)
    float4 eye;         // xyz the camera, w the time
    float4 peye;        // xyz last frame's camera, w the seconds since
    float4 scr;         // width, height, 1/width, 1/height
    float4 fieldc;      // the field: its finest texel (units), texels a side, levels; the coverage (1 = 100%)
    float4 kindc[2];    // grass, moss: base cell, height scale, the farthest, on (1) or off (0)
    float4 windc;       // the wind's direction xz, speed (m/s), sway
    float4 wind2;       // its gusts' fronts' speed, a pixel's angle, blasts, the variation (0 to 2)
    float4 jit;         // xy jitter (clip), zw the blades' and leaves' thickness
    float4 gusts[3];    // start, duration, power (a fraction of the wind added), its direction off the wind's
    float4 blasts[16];  // pairs: place and size, then its age (s)
    float4 rings;       // a ring's half side (patches), grass's top ring, moss's top ring, kKeep
    float4 fadec;       // x 1 under an upscaler (a blade fades by a dither it resolves; else blended), y the frame, z the
                        // GPU budget's share of the blades (1 all), w the soft edges' pass (1)
    float4 surfc;       // x the frame (24 bits), y 1 when emptied (a new level, a cut), z which pixel of 2x2 is read
    float4 airo;        // the shared air (air_field.h): xyz its grid's corner, w a cell's size (0: none fresh)
    float4 sun;         // xyz toward the sun, w how much light passes through a blade (0 off, 1)
    float4 suncol;      // rgb the sun's light, w the ground's wetness (rain, 0 to 1)
    float4 amb;         // rgb the sky's light, w the season (0 summer, 1 spring, 2 autumn, 3 winter)
    float4 look;        // x species on, y wildflowers and ground cover (0 to 1), z a blade's height in pixels above which
                        // it is drawn whole (near), w below which it is one triangle (far)
    float4 simc;        // the bending's grid: its finest texel, texels a side, levels; how far between its two steps (0 to 1)
    float4 simd;        // its step (s), x; the planes' wash, y; explosions, z; lasting damage, w (0 or 1)
    float4 simp;        // xz the camera at the bending's last step, y 1 when it is emptied, w the canopy's shadow (0, 1, 2 finer)
    float4 simw;        // xz the middle of the bending's window as it is read, zw the finest canopy level's
    float4 canw;        // xz the second canopy level's window's middle, zw the third's
    float4 caps;        // the most blades, the most patches, the most of each plant, moss: 0 material, 1 hybrid, 2 leaves
    float4 extra;       // x the sea lies at height 0 (1), y the seconds a burn lasts, z the seconds a flattening lasts, w 0
    float4 craft;       // the plane the camera follows: its place, half its span (0: none)
    float4 wake[WAKE_ROWS];
};
// the pass's own: x the kind (0 grass, 1 moss) or the pass, the rest as each says
cbuffer K : register(b1) { uint kind, karg, karg2, karg3; };
Texture2D<uint2> mask : register(t0);           // VegetationClassifyPS: colour and grass; depth's half, class, moss, wet
StructuredBuffer<uint4> field : register(t1);
StructuredBuffer<uint4> surf : register(t2);
struct Inst { float3 root; uint size, look, col, lean, plean, pose, misc; };
StructuredBuffer<Inst> inst : register(t3);     // this frame's blades and plants (VegetationScatterCS)
StructuredBuffer<uint> lists : register(t4);    // which of them each list draws
StructuredBuffer<uint> patches : register(t5);  // the patches VegetationCullCS kept
StructuredBuffer<uint4> sstate : register(t6);  // each surface's own bending: now, a step ago
Texture2D<float2> hiz : register(t10);          // the scene's depth, halved each level: x the farthest, y the nearest
Texture3D<float4> airf : register(t11);
Texture2D<float> sdepth : register(t12);        // the scene's depth (reversed)
Texture2DArray<float4> simnow : register(t13);  // the bending: how far xz, how fast xz
Texture2DArray<float4> simwas : register(t14);  // the step before
Texture2DArray<float4> harm : register(t15);    // lasting: flattened, burnt
Texture2DArray<float4> canopy : register(t16);  // the sun reaching the roots, the canopy's height (GrassCanopyCS)
SamplerState airs : register(s0);
SamplerState wrap : register(s1);

// the lists: blades drawn whole, simpler, as one triangle; moss leaves; then the plants, and moss' cushions
static const uint L_NEAR = 0, L_MID = 1, L_FAR = 2, L_MOSS = 3, L_FLOWER = 4, L_FERN = 5, L_SHRUB = 6, L_IVY = 7,
                  L_REED = 8, L_SHELL = 9, kLists = 10;
uint ListStartR(uint l) { uint B = (uint)caps.x, P = (uint)caps.z; return l<4u ? l*B : 4*B+(l-4)*P; }
uint ListMost(uint l) { return l<4u ? (uint)caps.x : (uint)caps.z; }

float4 GrassAir(float3 p) {
    if (airo.w<=0) return 0;
    uint w, h, d;
    airf.GetDimensions(w,h,d);
    float3 n = float3(w,h,d);
    float3 u = (p-airo.xyz)/(airo.w*n);
    if (any(u<0) || any(u>1) || any(!isfinite(u))) return 0;
    // faded over the grid's last two cells: no edge where the field stops
    float3 e = min(u,1-u)*n;
    return airf.SampleLevel(airs,u,0)*saturate(min(e.x,min(e.y,e.z))*.5);
}
