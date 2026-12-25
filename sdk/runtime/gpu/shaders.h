#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "gpu/state.h"

// HLSL for the title's shaders and for its fixed function state, per the XDK's definitions of both
namespace gpu {

enum TexKind : uint8_t { kTexNone, kTex2D, kTex3D, kTexCube };

struct TexInfo {
    uint8_t kind = kTexNone;
    uint8_t rect = 0;    // linear texture, coordinates in texels
    uint8_t shadow = 0;  // depth texture: 1 D24, 2 D16
    uint8_t flags = 0;   // kTexWide, kTexTarget; bits 0 and 1 are a backend extension's
    uint8_t art = 0;     // the high quality HUD: the sprite drawn by hudArt (HudArt in d3d12.cpp), 0 none
};
enum : uint8_t {
    kTexWide = 4,    // an upscaled target shrunk by the pass: each tap averaged over console texels
    kTexTarget = 8,  // a render target, read where the console's pixel offset puts it (DrawConstants::rtshift)
    kTexUpscale = 16,  // a large linear image magnified on screen (video frames, stills): upscale() instead of a tap
};

// Upper three TexInfo flag bits identify the HUD artwork in the pixel shader key.
constexpr unsigned kMarkerShift = 5;
enum HudMarker : uint8_t {
    kNoMarker, kCornerBracket, kFriendlyBracket, kTrackingCross,
    kPointerSolid, kPointerOutline, kGunsight, kFriendlyGunsight
};

constexpr uint32_t kEnvStageMask = 0xF;   // PixelKey::env: the stage + 1
constexpr uint32_t kEnvAlphaBlend = 0x10;     // the draw's colour reaches the target times its alpha
constexpr uint32_t kEnvInvAlphaBlend = 0x20;  // times one minus its alpha
// a modulating pass (the target times the draw's colour; twice that with kEnvModulate2x): drawn with the cube at its
// neutral (white, or mid grey for 2x) instead of black, the reflection then multiplies the target
constexpr uint32_t kEnvModulate = 0x40;
constexpr uint32_t kEnvModulate2x = 0x80;
// PixelKey::env_block: a base pass (depth writing or not blended): the cube reads its flat mean colour, not a reflection
constexpr uint32_t kEnvOpaque = 0x100;
constexpr uint32_t kSoftAlpha = 1, kSoftColour = 2;
// soft multiplying effects (shadows, scorch and darkening sprites): the colour eased to the blend's neutral, 1 (or 0.5
// for the 2x multiply), which leaves the target as it was
constexpr uint32_t kSoftMul = 4, kSoftMul2 = 8;
// a light's glow (corona): its depth pulled toward the camera by its radius (-zparams.w, SV_Depth) for the depth
// test, and faded softly where a surface comes in front of that, instead of cut by the wing or wall it sits on
constexpr uint32_t kSoftGlow = 16;
// PixelKey::material: lit by its material map; and its material written to SV_Target1 for the effect lights
constexpr uint32_t kMaterialOn = 1, kMaterialOut = 2, kMaterialAuto = 4;

constexpr uint32_t kCoverStage = 7, kCoverClass = 4;  // PixelKey::ground_cover: the stage + 1; the class' shift

struct PixelKey {
    uint32_t programmable = 0;
    // combiners, straight from D3DPIXELSHADERDEF
    uint32_t count = 0, rgb_in[8] = {}, rgb_out[8] = {}, a_in[8] = {}, a_out[8] = {}, final_abcd = 0, final_efg = 0;
    uint32_t tex_modes = 0, dot_mapping = 0, input_texture = 0, compare_mode = 0;
    // fixed function stages: colorop, arg1, arg2, arg0, alphaop, arg1, arg2, arg0, result
    uint32_t ff[4][9] = {};
    TexInfo tex[4];
    uint32_t alphakill = 0;  // bit per stage
    uint32_t flat = 0, two_sided = 0;
    uint32_t proj = 0;       // fixed function: bit per stage sampled at coordinates divided by w
    uint32_t quad = 0;       // a screen quad: QuadHlsl
    uint32_t alphatest = 0;  // alpha test on: only then may the shader discard, which turns off early depth tests
    uint32_t colorsign = 0;  // D3DTSS_COLORSIGN per stage, 4 bits each: A R G B signed (the top nibble of the state)
    // ray traced reflections in place of the environment map at stage env - 1 (gpu/env_reflect.h): the combiners run
    // with the cube texel black and white, the black result is drawn and SV_Target1 (uint4) gets the difference, the
    // reflection vector, the cube texel and the depth. 0: the cube is sampled as the game does. kEnvAlphaBlend,
    // kEnvInvAlphaBlend: the draw blends by its alpha, which scales the weight
    uint32_t env = 0;
    // the game's environment map at stage env_block - 1 blocked while the material maps (PBR) light the world alone:
    // a shine or lighting pass runs with the cube at its neutral (black, or the modulate's neutral) and so leaves the
    // target as it was; a base pass (kEnvOpaque) gets the cube's mean colour. Flags as env's
    uint32_t env_block = 0;
    // soft particle: faded where it meets the scene behind it, by the copy of the depth buffer at t4 (reversed depth).
    // kSoftAlpha fades the alpha (the blend reads it), kSoftColour the colour (additive with a source of ONE),
    // kSoftMul / kSoftMul2 the colour toward the multiply's neutral
    uint32_t soft = 0;
    // smoke lighting: an alpha blended effect shaded by the sun across its own alpha's slope (DrawConstants::sunfx)
    uint32_t smoke = 0;
    uint32_t haze = 0;  // second output for translucent coverage and depth
    uint32_t cloud = 0;  // 1-3 local cloud banks, 4 storm sheet
    uint32_t airflow = 0; // local wake pixel variant, only for blended world effects
    uint32_t text_stages = 0;  // bit per linear text texture
    // what grows on the draw: its terrain albedo's stage + 1 (kCoverStage), the class of that texture above it
    // (kCoverClass; terrain_material.h Class); zero outside eligible draws
    uint32_t ground_cover = 0;
    uint32_t grass_out = 0;    // with ground_cover: the vegetation's mask (gpu/vegetation.h) at SV_Target1 or 2
    uint32_t leaves = 0;       // a tree's or bush's cut out leaves: lit through by the sun behind them
    // surface detail: an opaque world draw given relief from stage 0's texture, its brightness read as height and
    // lit from the sun's side on screen
    uint32_t relief = 0;
    uint32_t pom = 0;
    // material map (PBR): an opaque world draw whose stage 0 texture has a texture pack material map, bound at t4
    // (R normal x, G normal y up, B roughness, A metallic), lit by the sun and sky in its place (DrawConstants::matcam).
    // kMaterialOut: SV_Target1 (uint4) gets the bumped normal, roughness, metallic and depth for the effect lights
    uint32_t material = 0;
    // 3D particles: a world effect's flat sprite drawn as a volume (DrawConstants::pvol): its card's background
    // taken out, world space noise moving with the wind (licking flames, billowing smoke lit through by the sun,
    // shimmering glows), different for every sprite
    uint32_t volume = 0;
    // the modern look on a game effect the modern particle system leaves to the game (its vertex program shapes and
    // turns it on the GPU, so the game draws it, placed and moved as Crimson Skies does): 1 a tracer (a white hot
    // core in a glow of its colour, bright far off), 2 a muzzle flash (a flame's colour by its heat, its card's faint
    // background taken out; a rocket's motor flame and the boost's too), 3 a rocket's flare (a white hot core in a warm glow),
    // 4 a lamp (a core in veiling glare, the lamp's colour), 5 a muzzle flash, 6 to 13 particles::RedSkiesLook's;
    // 16: a source of ONE, the colour premultiplied by the shape
    uint32_t fxlook = 0;
    bool operator==(const PixelKey& o) const;
};

uint64_t Hash(const void* p, size_t n, uint64_t h = 1469598103934665603ull);

PixelKey MakePixelKey(const State& s, const TexInfo tex[4]);

// vertex program microcode to HLSL, regs is the bit mask of v registers the draw supplies
// decode: VertexDecode per register, 4 bits each, for elements the input assembler hands over raw
std::string VertexProgramHlsl(const std::vector<uint32_t>& program, uint16_t regs, uint64_t decode = 0);
// the program reads c-37, the viewport offset that carries the XDK's half pixel screen space offset
bool ReadsViewportOffset(const std::vector<uint32_t>& program);
// the program reads c18, the eye's position: the title's env.h, which reflects the eye ray for a cube map. A program
// that sends a cube only the normal (diffuse.h's lighting cubes) does not
bool ReadsEyePosition(const std::vector<uint32_t>& program);
// the program reads constants through a0 (c[a0.x + n]): a bone or matrix palette, each vertex moved by its own
bool ReadsRelativeConstants(const std::vector<uint32_t>& program);
// how the program makes oT0's x and y: one instruction writing both from an input register, as
//   oT0.xy = A * B + C   (mov: no B or C; mul: no C; add: no B; mad: all three)
// A the input register's lanes (a_lane, negated by a_neg), B and C lanes of one constant register (c, not relative).
// False when oT0 comes from a temporary, a texture matrix (dp4s), relative constants or two instructions
struct TexcoordSource {
    int reg = -1;               // v register
    int a_lane[2] = {0, 1};
    bool a_neg = false;
    bool has_b = false, has_c = false;
    int c = -1;                 // the constant register (0 to 191) B and C read
    int b_lane[2] = {0, 1}, c_lane[2] = {0, 1};
    bool b_neg = false, c_neg = false;
};
bool FindTexcoordSource(const std::vector<uint32_t>& program, TexcoordSource& out);
// A vertex program run on the CPU as far as its position: the vector its clip w dp4 (or dph) takes with World x
// View x Projection's w row (c3), which is the vertex's final position in model space after whatever the program
// moved it by (the title screen's banner waves in its program). Decoded once; Eval is thread safe.
struct ProgramPosition {
    struct Op {
        uint8_t mac = 0, ilu = 0, mac_dest = 0, mac_mask = 0, ilu_dest = 0, ilu_mask = 0;
        bool out_pos = false, out_ilu = false;  // also written to oPos (lanes in out_mask)
        uint8_t out_mask = 0;
        bool capture = false, dph = false;
        struct Src {
            uint8_t mux = 0, reg = 0, sw[4] = {0, 1, 2, 3};
            bool neg = false, relative = false;
            uint16_t c = 0;
        } src[3];
    };
    std::vector<Op> ops;
    uint16_t regs = 0;
    bool ok = false;  // one clip w dot with c3: a position can be found
    explicit ProgramPosition(const std::vector<uint32_t>& program, uint16_t regs);
    // in: v0-v15 (registers the draw lacks as the hardware fills them); c: the 192 constants. out: x y z
    bool Eval(const float in[16][4], const std::array<std::array<float, 4>, 192>& c, float out[3]) const;
};
// fixed function vertex state a shader is built for
struct FixedKey {
    uint32_t light = 0;    // bit 0 lighting, 1 specular, 2 local viewer, 3 normalize, then D3DMCS 2 bits each from bit 8:
                           // diffuse, specular, ambient, emissive (material when the vertex lacks that colour)
    uint32_t types = 0;    // D3DLIGHTTYPE per light, 2 bits each, 0 off
    uint32_t tex[4] = {};  // per stage: coordinate set, texgen at bit 4, D3DTTFF count at bit 8, projected bit 11, set size at bit 12
};
FixedKey MakeFixedKey(const State& s);
std::string FixedVertexHlsl(uint16_t regs, bool pretransformed, uint64_t decode = 0, const FixedKey& f = {});
std::string PixelHlsl(const PixelKey& k);
// the terrain's noise (mossNoise), for the vegetation's own drawing of it (gpu/vegetation.h)
extern const char* kGroundNoiseHlsl;
// a screen quad's vertex or pixel shader: texture coordinates as the quad was drawn, before its far edges were pulled out
std::string QuadHlsl(std::string s);
// depth stored reversed (1 at the near clip, 0 at the far one) from DrawConstants::zparams, for a vertex shader
std::string ReversedDepthHlsl(std::string s);
// the geometry shader that draws a point as its console pixel
std::string PointHlsl();
// the 3D particles' HLSL (PixelKey::volume: ParticleVolume and its helpers), for the particle viewer's Enhanced side;
// it reads pvol[17] from a constant buffer the includer declares
const char* VolumeHlsl();
// the Red Skies looks of the game effects it leaves the game to place (PixelKey::fxlook, particles::RedSkiesLook):
// float4 FxLook(uint look, float2 q, float4 d0, float w, float t, float2 sun, float3 sunc, Texture2D tx,
// SamplerState sm), q the card's texture coordinates, d0 its vertex colour, w its distance, t seconds, sun the sun's
// direction on screen (y down), sunc its colour; the colour and the cover, not premultiplied
const char* FxLookHlsl();

// HLSL a backend extension adds; the defaults write the console path
struct ShaderHooks {
    virtual ~ShaderHooks() = default;
    // the cbuffer line for DrawConstants::ext
    virtual std::string Constants() const;
    // float4 shadow(Texture2D<float> t, SamplerComparisonState s, float2 uv, float z, int fmt, float2 px, float2 size)
    virtual std::string Shadow() const;
    // what spreadtap scales a render target's colour by
    virtual std::string ReadScale(const TexInfo&) const { return "1"; }
    // a cube sampled along dir at stage i, empty for a plain sample
    virtual std::string Cube(const TexInfo&, int, const std::string&) const { return {}; }
    // after stage i's fetch
    virtual std::string Fetched(const TexInfo&, int) const { return {}; }
    // outc to the target, after the alpha test
    virtual std::string Output() const;
};
inline const ShaderHooks* g_shader_hooks = nullptr;
inline bool g_reversed_depth = false;  // the renderer stores depth reversed: shadow compares turn r with it

// the constant buffer layout both stages share, register b1
// the planes' wakes for the blended effects (DrawConstants::wake): a header row, then 3 rows a segment
constexpr uint32_t kWakeSegs = 24, kWakeRows = 1 + 3 * kWakeSegs;

struct DrawConstants {
    float surf[4];      // target width, height, 1 / depth scale, 0
    float fog[4];       // start, end, density, mode
    float fog_color[4];
    float misc[4];      // alpha ref, alpha func, shadow func, specular
    float pc[18][4];    // combiner c0 c1 per stage, then final c0 c1
    float tfactor[4];
    float texsize[4][4];  // width, height, then a uv shift only renderer copies from before rtshift set
    float bump[4][4];   // 00 01 10 11
    float bumpl[4][4];  // scale offset
    float wvp[16];      // fixed function
    float ext[4];       // a backend extension's, declared by ShaderHooks::Constants
    float spread[4][4]; // kTexWide: tap step in uv, taps per axis
    // fixed function, lit in view space
    float wv[16];
    float wvn[16];       // normals: inverse transpose of wv
    float tm[4][16];     // texture transforms
    float mat[5][4];     // material diffuse, ambient, specular, emissive, power
    float amb[4];        // D3DRS_AMBIENT
    float lt[8][7][4];   // per light: diffuse, specular, ambient, position range, direction falloff, attenuation, cos theta/2 phi/2
    float rtshift[4];    // per kTexTarget stage: host pixels its reads move along x and y, negative up and left
    float zparams[4];    // ReversedDepthHlsl: a w buffer's scale (0 for a z buffer), its far w, the polygon offset
    float hud[4];        // pretransformed 2D kept in its 4:3 shape on any output: x scale and offset, y scale - 1 and offset
    float jitter[4];     // an upscaler's sub-pixel camera offset, in clip units (x y), for the world's 3D draws; else 0
    float sunfx[4];      // the sun's direction on screen (x right, y down), surface detail strength, smoke strength
    float sunfx2[4];     // the sun's colour (linear), how much the camera looks toward it (-1 to 1)
    float sway[4];       // foliage sway: amplitude (0 off), time, foliage profile, object phase
    // material maps (PixelKey::material), the camera's: [0] 1 / projection x and y scale, 2 / target width and height;
    // [1] toward the sun in the camera's axes (x right, y up, z ahead), bump strength; [2] the world's up in them,
    // shine strength; [3] [4] [5] the camera's right, up and ahead in the world (w: 1 while the effect lights read)
    float matcam[6][4];
    // the planes' wakes, for a blended effect's vertices (smoke, fire, explosions, dust; 0 segments for anything
    // else): [0] the eye, the count; then each segment: its start and radius; its length (start to end) and outward
    // push; its swirl (radians), drag along it and depletion. Rows 71/72 store union bounds and blend mode.
    // Terrain uses rows 69-70 for quality, distance and motion. The shared
    // airflow volume occupies rows 1-36 and its bounds use rows 71-72.
    float wake[kWakeRows][4];
    float surface_params[4];  // roughness, metallic, signed parallax depth, sample budget
    float mesh_depth[4];  // object-space reversed clip row when jitter.z is set
    float alpha_distance[4];  // mask stage, range weight, blend only, depth coverage (2 for foliage)
    // PixelKey::volume: [0-3] clip to world; [4] eye, time; [5] the wind's drift (world units), strength; [6] the
    // texture's background (colour, alpha) times the vertex colour's, kind (1 blended, 2 additive), glow;
    // [7] 1 / target width and height, fire, a source factor of one; [8] toward the sun (world), sun known;
    // [9] sun colour; [10] ambient; [11] the picture's bright colour, its brightness (or mean alpha)
    // [12-15] the world to clip transform (rows, as [0-3]), to find a point in the scene's depth; [16] the wind's
    // velocity (world units a second), the scene's depth bound (soft particles)
    float pvol[17][4];
    // the wind (gpu/wind.h) for the trees' sway and the painted blades: [0] its direction (x, z), its speed with the
    // gusts now, its variation (wind_variation, 0 to 2); [1] the gusts now (a fraction added), the time, the wind's
    // direction on screen (x right, y up)
    float wind[2][4];
};

}  // namespace gpu
