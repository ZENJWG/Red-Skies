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
    float4 sim;         // dt (huge: everything cleared), the pools' size, the live pool (its count's index), the particles new this frame
    float4 opts;        // collision (0 off, 1 depth, 2 world, 3 hybrid), smoke steps, explosion steps, environment on
    float4 camr;        // the camera's right, w the soft particles' depth (scale)
    float4 camu;        // the camera's up, w half a pixel's angle
    float4 misc;        // emitters, heat distortion strength, blasts, the pass (0 additive, 1 blended)
    float4 lim;         // the GPU particles' draw distance, the sea (1: open water at height 0), past z drawn flat, 0
    float4 lights[16];  // 8 pairs: place and reach, colour and 0
    float4 blasts[16];  // 8 pairs: place and size, then its age (s)
    float4 camv;        // the camera's velocity (units a second), w the blended layer: 1 its history (temporal)
    float4 pvp[4];      // last frame's world to clip (the blended layer's history)
    float4 wisp;        // the cloud wisps' streaks (cloud_wisp_streaks, cloud_wisp_width): length and width scales; z the
                        // trails' slots (ribbons);
                        // w the particle atlas's sets made (D3D12Backend::ParticleAtlas, t3 for the GPU particles)
    float4 mom;         // the moments: x the warped depth's scale, y its near distance, z the sun's map on, w the sun's pass
    float4 shm[4];      // world to the sun's map: x, y -1 to 1 across it, z 0 to 1 along the light
    float4 mcr;         // the view camera's right (the sun's pass: the axes the game built its quads on)
    float4 mcu;         // the view camera's up, w the effects volume on (volume_fx: smoke, fire, dust, mist drawn by it)
    float4 grassc;      // the vegetation's field (gpu/vegetation.h): its finest texel, texels a side, levels (its fraction the pollen), and the
                        // clippings' emission (0: no grass this frame)
    float4 ocean;       // the simulated sea's surface for collision (modern_water: its displacement, t5 of the
                        // simulation): x 1 when drawn this frame, y z w its cascades' 1 / patch size
    float4 tier;        // x 1 fragments drawn as 3D meshes (particle_quality; else cards in the sprite pass), y 1 the
                        // tiled occlusion culling (cstiles: u8), z 1 the world's distance field made (t6), w the
                        // ground the wind's height is measured from (WindAt: 0 the sea, the particle viewer's stage)
    float4 sdfo;        // the distance field's grid (ParticleSdf): its lowest corner, w a cell's width
    float4 airo;        // the shared air's grid (air_field.h, t12 of the simulation): its lowest corner, w 1 when made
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
// as they are kept: 56 bytes, in halves what a half holds well (its speed is not: at a plane's speed a half's step is
// more than a frame's fall)
struct PK { float3 pos; float age; float3 vel; uint life_size; uint fam; float seed; float pad; float grow; uint2 carry; };
PK Pack(P p) {
    PK k;
    k.pos = p.pos, k.age = p.age, k.vel = p.vel, k.fam = p.fam, k.seed = p.seed, k.pad = p.pad, k.grow = p.grow;
    k.life_size = f32tof16(p.life)|f32tof16(p.size)<<16;
    k.carry = uint2(f32tof16(p.carry.x)|f32tof16(p.carry.y)<<16,f32tof16(p.carry.z));
    return k;
}
P Unpack(PK k) {
    P p;
    p.pos = k.pos, p.age = k.age, p.vel = k.vel, p.fam = k.fam, p.seed = k.seed, p.pad = k.pad, p.grow = k.grow;
    p.life = f16tof32(k.life_size), p.size = f16tof32(k.life_size>>16);
    p.carry = float3(f16tof32(k.carry.x),f16tof32(k.carry.x>>16),f16tof32(k.carry.y));
    return p;
}
struct E {
    float3 pos;
    float size;
    float3 vel;
    uint fam;
    uint first;
    uint count;
    float seed;
    float heat;
    float3 accel;       // (heat 10, ours in place of a game particle: how the game would move it, its growth and life)
    float cap;
    float grow;
    float life;
    float tint;
    float pad;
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
                  F_TRACER = 8, F_GLOW = 9, F_SHOCKWAVE = 11, F_EMBER = 14, F_RAIN = 15, F_FLAME = 16;
// the MiniEngine based system's own: fragments drawn as instanced meshes (metal shards, wood splinters, stone chunks,
// glass), granular grit, wind blown leaves, ash flakes; and an impact (an emitter alone: its material's response)
static const uint F_SHARD = 17, F_GRIT = 18, F_LEAF = 19, F_ASH = 20, F_FOAM = 21, F_IMPACT = 32;
// a surface's material (an impact emitter's fam >> 8, a particle's (fam >> 12) & 15)
static const uint M_NONE = 0, M_METAL = 1, M_WOOD = 2, M_STONE = 3, M_SAND = 4, M_WATER = 5, M_GLASS = 6, M_GRASS = 7;
// a particle's flags past its family (fam): 0x100 hot, 0x200 following, 0x400 a tracer's smoke, 0x800 a fireball,
// its material at bits 12 to 15, 0x10000 thrown off another (no more of its own), 0x20000 burning, 0x40000 at rest,
// 0x80000 a torn blade of the tall grass (a leaf drawn as a sliver, coloured as its grass: pad), 0x100000 ours in
// place of one of the game's particles from its birth: the game's path (carry its acceleration, bits 21 up its top
// speed), size and life, the smoke's colour (pad); its shape, light, opacity and fading ours
static const uint P_CHILD = 0x10000u, P_BURNING = 0x20000u, P_REST = 0x40000u, P_BLADE = 0x80000u,
                  P_GAME = 0x100000u;
uint MaterialOf(uint fam) { return (fam>>12)&15u; }
// a material's colour (its dust, grit and fragments)
float3 MaterialTint(uint m) {
    return m==M_METAL ? float3(.42,.42,.44) : m==M_WOOD ? float3(.45,.33,.2) : m==M_STONE ? float3(.5,.49,.47)
         : m==M_SAND ? float3(.62,.51,.36) : m==M_WATER ? float3(.74,.9,.92) : m==M_GLASS ? float3(.75,.85,.88)
         : m==M_GRASS ? float3(.3,.4,.16) : float3(.52,.44,.33);
}
Texture2D<float> depth : register(t0);
// the moments: the view's (t7 absorbance, t8 its four moments), the sun's (t9, t10)
Texture2D<float> mb0 : register(t7);
Texture2D<float4> mbm : register(t8);
Texture2D<float> sb0 : register(t9);
Texture2D<float4> sbm : register(t10);
SamplerState lin : register(s0);
SamplerState wrap : register(s1);
// the volumes' noise baked once (kNoise, d3d12 PuffNoise): t13 the warp (xyz) and the large billows already warped by
// it (w), over kNoiseA units of the billows' space; t14 the small billows and the wisps' erosion, over kNoiseB. Both
// repeat without a seam. Worked out afresh at every step of every layer (16 noises a step), a few puffs over the whole
// screen had taken 30 to 80 ms
Texture3D<float4> puffa : register(t13);
Texture3D<float2> puffb : register(t14);
static const float kNoiseA = 8, kNoiseB = 16/4.3;
