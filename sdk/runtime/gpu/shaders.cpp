#include "gpu/airflow.h"
#include "vegetation_shaders.gen.h"
#include "gpu/shaders.h"
#include "gpu/vertex.h"

#include <algorithm>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <array>

namespace gpu {

namespace {

std::string F(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

const char* kCommonHead = R"(
struct VOut {
    float4 pos : SV_Position;
    float4 d0 : COLOR0;
    float4 d1 : COLOR1;
    float4 b0 : COLOR2;
    float4 b1 : COLOR3;
    float4 tc0 : TEXCOORD0;
    float4 tc1 : TEXCOORD1;
    float4 tc2 : TEXCOORD2;
    float4 tc3 : TEXCOORD3;
    float fogamt : TEXCOORD4;
    // the mesh's smooth normal in the camera's axes for the material lighting: w 1 the fixed function's own, w 2 from
    // a vertex program's position rows (its x and y signs unknown), 0 none
    float4 vnrm : TEXCOORD7;  // TEXCOORD5 is QuadHlsl's e
    float3 wake_world : TEXCOORD6;
};
cbuffer VC : register(b0) { float4 c[192]; };
cbuffer DC : register(b1) {
    float4 surf;
    float4 fogp;
    float4 fogcolor;
    float4 misc;
    float4 pc[18];
    float4 tfactor;
    float4 texsize[4];
    float4 bumpmat[4];
    float4 bumplum[4];
    float4x4 wvp;
)";
const char* kCommonTail = R"(    float4 spread[4];
    float4x4 wv;
    float4x4 wvn;
    float4x4 tm[4];
    float4 mat[5];
    float4 amb;
    float4 lt[56];
    float4 rtshift;
    float4 zparams;
    float4 hud;
    float4 jitter;
    float4 sunfx;
    float4 sunfx2;
    float4 sway;
    float4 matc[6];
    float4 wake[73];
    float4 surface_params;
    float4 mesh_depth;
    float4 alpha_distance;
    float4 pvol[17];
    float4 windv[2];  // DrawConstants::wind
};
// Perspective-scaled foliage motion, shared by guest vertex programs and fixed-function vertices.
// Cap the screen displacement close to the camera, so near cards cannot tear across the view.
static float2 FoliageShift(float4 clip, float3 local, float u) {
    if (sway.x <= 0 || clip.w <= 0.01) return 0;
    // Sea Haven palm tips are at U 6945..7193, frond roots at
    // 11773..13712 and bark starts at 13438. Anchor both root strips.
    float weight = 1.0 - smoothstep(6945.0, 11773.0, u);
    if (sway.z == 2) weight = 1.0 - smoothstep(1000.0, 4900.0, u);
    if (sway.z == 3) weight = smoothstep(6600.0, 11500.0, u);
    if (sway.z == 4) weight = smoothstep(0.0, 1.5, local.y);
    if (weight <= 0) return 0;
    float ph = dot(local, float3(0.11, 0.05, 0.09)) + sway.w;
    float t = sway.y;
    float d = sin(t * 0.45 + ph * 0.3) * 0.5 + sin(t * 1.4 + ph) * 0.35 + sin(t * 3.3 + ph * 2.3) * 0.15;
    // downwind on screen (the wind's direction there, turned a little per tree and over time by the variation), with
    // the gusts swelling it and a slow surge passing from tree to tree
    float var = windv[0].w;
    float2 sd = windv[1].zw;
    sd = dot(sd, sd) > 0.0025 ? normalize(sd) : float2(1, 0);
    float turn = var * 0.5 * sin(t * 0.07 + sway.w * 1.9);
    sd = float2(sd.x * cos(turn) - sd.y * sin(turn), sd.x * sin(turn) + sd.y * cos(turn));
    float env = (1.0 + windv[1].x * 0.7) * (1.0 + 0.35 * var * sin(t * 0.19 + sway.w * 2.3));
    float2 shift = sway.x * env * (sd * (d + 0.25) + float2(-sd.y, sd.x) * 0.18 * sin(t * 2.1 + ph * 3.1));
    float limit = clip.w * 0.025;
    return weight * clamp(shift, -limit, limit);
}
)";
const char* kAirDrawHlsl = R"(
// All moving-air effects use the same capsule field as the volumetric sky.
float3 WakeWorld(float4 q) {
    if (wake[0].w<=0 || q.w<=.5) return 0;
    return wake[0].xyz + matc[3].xyz*(q.x*matc[0].x) + matc[4].xyz*(q.y*matc[0].y) + matc[5].xyz*(q.w*matc[0].z);
}
float2 WakeShift(float4 q, float3 p) {
    if (wake[0].w<=0 || q.w<=.5) return 0;
    float3 d = WakeAt(p).xyz;
    float2 shift = float2(dot(d,matc[3].xyz)/max(matc[0].x,1e-6),dot(d,matc[4].xyz)/max(matc[0].y,1e-6));
    return clamp(shift,-q.w*.12,q.w*.12);
}

)";

const ShaderHooks& Hooks() {
    static const ShaderHooks plain;
    return g_shader_hooks ? *g_shader_hooks : plain;
}

std::string Common() {
    return kCommonHead + Hooks().Constants() + kCommonTail + airflow::kKernelHlsl + airflow::kWakeAtHlsl + kAirDrawHlsl;
}

// vertex programs

const char* kVsHelpers = R"(
float4 mac_mul(float4 a, float4 b) { return (a == 0 || b == 0) ? (float4)0 : a * b; }
int mac_arl(float v) { return (int)floor(v + 1e-3); }
// magnitude clamped between 1 / 2^64 and 2^64, sign kept
float magclamp(float v) { float m = clamp(abs(v), 5.42101e-20, 1.84467e+19); return v < 0 ? -m : m; }
float4 ilu_rcp(float v) { return (1.0 / v).xxxx; }
float4 ilu_rcc(float v) { return magclamp(1.0 / v).xxxx; }
float4 ilu_rsq(float v) { return v == 0 ? (1.#INF).xxxx : (rsqrt(abs(v))).xxxx; }
// 2^floor(v), fraction, 2^v
float4 ilu_exp(float v) {
    float whole = floor(v);
    return float4(exp2(whole), v - whole, exp2(v), 1);
}
// exponent, mantissa, log2 of |v|; zero logs to negative infinity
float4 ilu_log(float v) {
    float mag = abs(v), l2 = log2(mag), ex = floor(l2);
    return mag == 0 ? float4(-1.#INF, 1, -1.#INF, 1) : float4(ex, mag / exp2(ex), l2, 1);
}
// power clamped to 128 less 1/256
float4 ilu_lit(float4 s) {
    const float cap = 127.99609375;
    float diffuse = max(s.x, 0);
    float spec = exp2(clamp(s.w, -cap, cap) * log2(max(s.y, 0)));
    return float4(1, diffuse, diffuse > 0 ? spec : 0, 1);
}
float fogfactor(float d) {
    if (fogp.w == 3) return (fogp.y - d) / (fogp.y - fogp.x);
    if (fogp.w == 1) return exp(-d * fogp.z);
    if (fogp.w == 2) return exp(-(d * fogp.z) * (d * fogp.z));
    return 1;
}
)";

struct Tok {
    const uint32_t* t;
    uint32_t f(int sub, int bit, int len) const { return (t[sub] >> bit) & ((1u << len) - 1); }
};

const char* kMask[16] = {"", "w", "z", "zw", "y", "yw", "yz", "yzw", "x", "xw", "xz", "xzw", "xy", "xyw", "xyz", "xyzw"};
const char* kLanes[5] = {"", "x", "xy", "xyz", "xyzw"};  // oFog takes one lane per mask bit, from x
const char* kOut[16] = {"oPos", "", "", "oD0", "oD1", "oFog", "oPts", "oB0", "oB1", "oT0", "oT1", "oT2", "oT3", "", "", ""};

// operand A 0, B 1, C 2
std::string Src(const Tok& k, int which, uint16_t regs) {
    uint32_t neg, sw[4], reg, mux;
    if (which == 0) {
        neg = k.f(1, 8, 1);
        sw[0] = k.f(1, 6, 2), sw[1] = k.f(1, 4, 2), sw[2] = k.f(1, 2, 2), sw[3] = k.f(1, 0, 2);
        reg = k.f(2, 28, 4), mux = k.f(2, 26, 2);
    } else if (which == 1) {
        neg = k.f(2, 25, 1);
        sw[0] = k.f(2, 23, 2), sw[1] = k.f(2, 21, 2), sw[2] = k.f(2, 19, 2), sw[3] = k.f(2, 17, 2);
        reg = k.f(2, 13, 4), mux = k.f(2, 11, 2);
    } else {
        neg = k.f(2, 10, 1);
        sw[0] = k.f(2, 8, 2), sw[1] = k.f(2, 6, 2), sw[2] = k.f(2, 4, 2), sw[3] = k.f(2, 2, 2);
        reg = k.f(2, 0, 2) << 2 | k.f(3, 30, 2), mux = k.f(3, 28, 2);
        uint32_t ilu = k.f(1, 25, 3);
        if (ilu >= 2 && ilu <= 6) sw[1] = sw[2] = sw[3] = sw[0];  // scalar ops read x
    }
    // mux: 1 temporary (R12 reads oPos), 2 input, 3 constant
    std::string base;
    if (mux == 1) {
        base = reg == 12 ? "oPos" : F("R%u", reg);
    } else if (mux == 2) {
        uint32_t v = k.f(1, 9, 4);
        base = (regs >> v) & 1 ? F("i.v%u", v) : (v == 3 ? "float4(1,1,1,1)" : "float4(0,0,0,1)");
    } else {
        uint32_t cr = k.f(1, 13, 8);
        base = k.f(3, 1, 1) ? F("c[clamp(a0 + %u, 0, 191)]", cr) : F("c[%u]", cr);
    }
    const char* xyzw = "xyzw";
    std::string s = F("(%s(%s).%c%c%c%c)", neg ? "-" : "", base.c_str(), xyzw[sw[0]], xyzw[sw[1]], xyzw[sw[2]], xyzw[sw[3]]);
    return s;
}

// MAC opcodes from 1: mov mul add mad dp3 dph dp4 dst min max slt sge arl
std::string MacExpr(uint32_t op, const std::string& a, const std::string& b, const std::string& c) {
    switch (op) {
        case 1: return a;
        case 2: return "mac_mul(" + a + ", " + b + ")";
        case 3: return "(" + a + " + " + c + ")";
        case 4: return "(mac_mul(" + a + ", " + b + ") + " + c + ")";
        case 5: return "dot(" + a + ".xyz, " + b + ".xyz).xxxx";
        case 6: return "dot(float4(" + a + ".xyz, 1), " + b + ").xxxx";
        case 7: return "dot(" + a + ", " + b + ").xxxx";
        case 8: return "float4(1, " + a + ".y * " + b + ".y, " + a + ".z, " + b + ".w)";
        case 9: return "min(" + a + ", " + b + ")";
        case 10: return "max(" + a + ", " + b + ")";
        case 11: return "(float4)(" + a + " < " + b + ")";
        case 12: return "(float4)(" + a + " >= " + b + ")";
        case 13: return a;
        default: return "(float4)0";
    }
}

// ILU opcodes from 1: mov rcp rcc rsq exp log lit
std::string IluExpr(uint32_t op, const std::string& c) {
    switch (op) {
        case 1: return c;
        case 2: return "ilu_rcp(" + c + ".x)";
        case 3: return "ilu_rcc(" + c + ".x)";
        case 4: return "ilu_rsq(" + c + ".x)";
        case 5: return "ilu_exp(" + c + ".x)";
        case 6: return "ilu_log(" + c + ".x)";
        case 7: return "ilu_lit(" + c + ")";
        default: return "(float4)0";
    }
}

std::string RegDest(uint32_t r) { return r == 12 ? "oPos" : F("R%u", r); }

std::string VsInputStruct(uint16_t regs) {
    std::string s = "struct VIn {\n";
    for (int r = 0; r < 16; r++)
        if ((regs >> r) & 1) s += F("    float4 v%d : ATTR%d;\n", r, r);
    if (!regs) s += "    uint id : SV_VertexID;\n";
    return s + "};\n";
}

// the input struct and the head of main: elements read raw are finished into float4 i.vN first
std::string VsInputs(uint16_t regs, uint64_t decode) {
    if (!decode) return VsInputStruct(regs) + "VOut main(VIn i) {\n";
    std::string raw = "struct VRaw {\n", in = "struct VIn {\n", body;
    bool packed = false;
    for (int r = 0; r < 16; r++) {
        if (!((regs >> r) & 1)) continue;
        uint32_t d = uint32_t(decode >> (r * 4)) & 15;
        const char* type = d == kDecodeInt || d == kDecodeIntW1 ? "int4" : d == kDecodePacked ? "uint" : "float4";
        raw += F("    %s v%d : ATTR%d;\n", type, r, r);
        in += F("    float4 v%d;\n", r);
        packed |= d == kDecodePacked;
        switch (d) {
            case kDecodeW1: body += F("    i.v%d = float4(ri.v%d.xyz, 1);\n", r, r); break;
            case kDecodeInt: body += F("    i.v%d = float4(ri.v%d);\n", r, r); break;
            case kDecodeIntW1: body += F("    i.v%d = float4(float3(ri.v%d.xyz), 1);\n", r, r); break;
            case kDecodePacked: body += F("    i.v%d = UnpackNp3(ri.v%d);\n", r, r); break;
            case kDecodeFloat2H: body += F("    i.v%d = float4(ri.v%d.xy, 0, ri.v%d.z);\n", r, r, r); break;
            default: body += F("    i.v%d = ri.v%d;\n", r, r); break;
        }
    }
    std::string s = raw + "};\n" + in + "};\n";
    if (packed)
        s += "float4 UnpackNp3(uint u) {\n"
             "    int3 v = int3(int(u << 21) >> 21, int(u << 10) >> 21, int(u) >> 22);\n"
             "    return float4(max(float3(v) / float3(1023, 1023, 511), -1), 1);\n"
             "}\n";
    return s + "VOut main(VRaw ri) {\n    VIn i;\n" + body;
}

const char* kVsEpilogue = R"(
    VOut o;
    precise float4 p = oPos;
    // w 0 is screen space; clamped to 2^-64 its clip coordinates near 1e-20 lose draws on AMD, w 1 draws the same
    p.w = p.w == 0 ? 1 : magclamp(p.w);
    precise float4 q;
    // full screen passes drawn half a pixel up-left for the console's integer pixel centers stop half a pixel short
    // of the far edges on D3D12's, which upscaled leaves the last host columns and rows undrawn
    // surf.w set: a point, which stays put since pulled out it would leave the target
    if (surf.w == 0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;
    if (surf.w == 0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;
    q.x = p.x * 2 / surf.x - 1;
    q.y = 1 - p.y * 2 / surf.y;
    q.z = p.z * surf.z;
    q.xyz *= p.w;
    q.w = p.w;
    // w - z of one vector's dp4s as one dot keeps the near plane's offset; then the viewport's z scale and offset
    precise float wz = q.w - q.z;
    if (all(clip_zv == clip_wv)) {
        float scale = c[58].z * surf.z;
        precise float clipDepth = dot(clip_wv, clip_wr - clip_zr);
        if (jitter.z != 0 && all(clip_zr == c[98]) && all(clip_wr == c[99]))
            clipDepth = dot(clip_wv, mesh_depth);
        wz = scale * clipDepth + q.w * (1 - scale - c[59].z * surf.z);
    }
    if (wake[70].w > 0) {
        // c14-c16 are the world rows for the title's solid terrain. Do not
        // shift the terrain itself when sampling local wakes in the pixel shader.
        float4 localGround = float4(SWAY_POS.xyz,1);
        o.wake_world = float3(dot(c[110],localGround),dot(c[111],localGround),dot(c[112],localGround));
    } else {
        o.wake_world = WakeWorld(q);
        q.xy += WakeShift(q,o.wake_world);
    }
    q.xy += FoliageShift(q, SWAY_POS.xyz, SWAY_U);
    q.xy += jitter.xy * q.w;  // an upscaler's sub-pixel offset (DLSS, FSR, XeSS), 0 otherwise
    o.pos = q;
    o.d0 = saturate(oD0);
    o.d1 = saturate(oD1);
    o.b0 = saturate(oB0);
    o.b1 = saturate(oB1);
    o.tc0 = oT0;
    o.tc1 = oT1;
    o.tc2 = oT2;
    o.tc3 = oT3;
    o.fogamt = fogfactor(oFog.x);
    o.vnrm = oNrm;
    return o;
}
)";

const char* kVsPrologue = R"(
    int a0 = 0;
    // precise: EQUAL depth passes need bit exact positions
    precise float4 R0 = 0, R1 = 0, R2 = 0, R3 = 0, R4 = 0, R5 = 0, R6 = 0, R7 = 0, R8 = 0, R9 = 0, R10 = 0, R11 = 0;
    precise float4 oPos = 0;
    precise float4 clip_zv = 0, clip_zr = 0, clip_wv = 1, clip_wr = 0;  // the vector and row of each dp4
    float4 oD0 = float4(0, 0, 0, 1), oD1 = 0, oB0 = float4(0, 0, 0, 1), oB1 = 0, oFog = 0, oPts = 1;
    float4 oT0 = float4(0, 0, 0, 1), oT1 = float4(0, 0, 0, 1), oT2 = float4(0, 0, 0, 1), oT3 = float4(0, 0, 0, 1);
    float4 oNrm = 0;
    float4 nrm_xr = 0, nrm_yr = 0, nrm_wr = 0;  // the rows of clip x, y and w a vertex program took from the position
)";

// combiners

struct In {
    uint32_t reg, chan, mod;
};
In ParseIn(uint32_t v) { return {v & 0xF, v & 0x10, v & 0xE0}; }

struct Ps {
    const PixelKey& k;
    int stage = 0;
    std::string e, f;  // final combiner E F for EF_PROD
    bool clamp_sum = false, inv_v1 = false, inv_r0 = false;
    std::string code;

    std::string Var(uint32_t reg) {
        uint32_t flags = k.count >> 8;  // PS_COMBINERCOUNT flags: 0x10 unique C0 per stage, 0x100 unique C1
        switch (reg) {
            case 0: return "float4(0,0,0,0)";
            case 1: return F("pc[%d]", stage == 8 ? 16 : ((flags & 0x10) ? stage * 2 : 0));
            case 2: return F("pc[%d]", stage == 8 ? 17 : ((flags & 0x100) ? stage * 2 + 1 : 1));
            case 3: return "fogin";
            case 4: return "v0";
            case 5: return "v1";
            case 8: return "t0";
            case 9: return "t1";
            case 10: return "t2";
            case 11: return "t3";
            case 12: return "r0";
            case 13: return "r1";
            case 14:
                return F("%s(float4(%s.rgb + %s.rgb, 0))", clamp_sum ? "saturate" : "", inv_v1 ? "(1 - v1)" : "v1",
                         inv_r0 ? "(1 - r0)" : "r0");
            case 15: return "float4(" + e + " * " + f + ", 0)";
            default: return "float4(0,0,0,0)";
        }
    }

    std::string Input(In in, bool alpha) {
        std::string r = Var(in.reg);
        if (!alpha) r += in.chan ? ".aaa" : ".rgb";
        else r += in.chan ? ".a" : ".b";
        switch (in.mod) {
            // PS_INPUTMAPPING
            case 0x00: return "max(" + r + ", 0)";
            case 0x20: return "(1 - saturate(" + r + "))";
            case 0x40: return "(2 * max(" + r + ", 0) - 1)";
            case 0x60: return "(-2 * max(" + r + ", 0) + 1)";
            case 0x80: return "(max(" + r + ", 0) - 0.5)";
            case 0xA0: return "(-max(" + r + ", 0) + 0.5)";
            case 0xC0: return r;
            default: return "-" + r;
        }
    }

    static std::string Map(const std::string& v, uint32_t m) {
        switch (m) {
            // PS_COMBINEROUTPUT bias and shift
            case 0x08: return "(" + v + " - 0.5)";
            case 0x10: return "(" + v + " * 2)";
            case 0x18: return "((" + v + " - 0.5) * 2)";
            case 0x20: return "(" + v + " * 4)";
            case 0x30: return "(" + v + " / 2)";
            default: return v;
        }
    }

    static const char* Dest(uint32_t reg) {
        switch (reg) {
            case 4: return "v0";
            case 5: return "v1";
            case 8: return "t0";
            case 9: return "t1";
            case 10: return "t2";
            case 11: return "t3";
            case 12: return "r0";
            case 13: return "r1";
            default: return nullptr;
        }
    }

    // rgb and alpha halves read the registers before either writes, so the writes come back to the caller
    std::string Stage(uint32_t inputs, uint32_t output, bool alpha) {
        In d = ParseIn(inputs & 0xFF), c = ParseIn((inputs >> 8) & 0xFF), b = ParseIn((inputs >> 16) & 0xFF),
           a = ParseIn(inputs >> 24);
        // fl: 1 cd dot, 2 ab dot, 4 mux, 0x38 mapping, 0x40 and 0x80 blue to alpha
        uint32_t cd_dst = output & 0xF, ab_dst = (output >> 4) & 0xF, sum_dst = (output >> 8) & 0xF, fl = output >> 12;
        const char* m = alpha ? "a" : "rgb";
        const char* T = alpha ? "float" : "float3";
        const char* n = alpha ? "a" : "c";
        std::string A = Input(a, alpha), B = Input(b, alpha), C = Input(c, alpha), D = Input(d, alpha);
        std::string ab = (fl & 2) ? "dot(" + A + ", " + B + ")" : "(" + A + " * " + B + ")";
        std::string cd = (fl & 1) ? "dot(" + C + ", " + D + ")" : "(" + C + " * " + D + ")";
        uint32_t map = fl & 0x38;
        code += F("%s ab%s = clamp((%s)%s, -1, 1);\n", T, n, T, Map(ab, map).c_str());
        code += F("%s cd%s = clamp((%s)%s, -1, 1);\n", T, n, T, Map(cd, map).c_str());
        std::string sum = (fl & 4) ? F("((%s) ? (%s)%s : (%s)%s)",
                                       ((k.count >> 8) & 1) ? "r0.a >= 0.5" : "(uint(r0.a * 255) & 1) == 1", T,
                                       cd.c_str(), T, ab.c_str())
                                   : "(" + ab + " + " + cd + ")";
        code += F("%s ms%s = clamp((%s)%s, -1, 1);\n", T, n, T, Map(sum, map).c_str());
        std::string post;
        if (const char* r = Dest(ab_dst)) {
            post += F("%s.%s = ab%s;\n", r, m, n);
            if (!alpha && (fl & 0x80)) post += F("%s.a = abc.b;\n", r);
        }
        if (const char* r = Dest(cd_dst)) {
            post += F("%s.%s = cd%s;\n", r, m, n);
            if (!alpha && (fl & 0x40)) post += F("%s.a = cdc.b;\n", r);
        }
        if (const char* r = Dest(sum_dst)) post += F("%s.%s = ms%s;\n", r, m, n);
        return post;
    }
};

// a dot stage's operand: the source stage's rgb, raw or read back as signed bytes
std::string DotInput(uint32_t map, uint32_t src) {
    switch (map) {
        case 1: return F("sbyte(t%u.rgb, 128, 128, 127)", src);        // offset by 128
        case 2: return F("sbyte(t%u.rgb, -0.5, 255.5, 127.5)", src);  // two's complement, (2b + 1) / 255
        case 3: return F("sbyte(t%u.rgb, 0, 256, 127)", src);         // two's complement
        default: return F("t%u.rgb", src);
    }
}

// stage i's coordinates as the title wrote them, over 0..1. The console draws half a pixel right and down of the
// host unless a program writes positions raw: a render target is read where the console's offset puts it
std::string TexUv(const TexInfo& t, int i, const std::string& uv) {
    std::string n = "(" + uv + ")";
    if (t.rect) n += F(" / texsize[%d].xy", i);
    n += F(" + texsize[%d].zw", i);
    if (!(t.flags & kTexTarget)) return n;
    std::string step = "ddx(" + n + ") + ddy(" + n + ")";
    return n + F(" + rtshift[%d] * (", i) + step + ")";
}

// stage n holds a plain 2D bump map whose du (blue) and dv (green) are signed (D3DTSIGN_BSIGNED | D3DTSIGN_GSIGNED)
bool SignedBump(const PixelKey& k, uint32_t n) {
    const TexInfo& t = k.tex[n];
    return ((k.colorsign >> (n * 4)) & 0xC) == 0xC && t.kind == kTex2D && !t.shadow && !(t.flags & (kTexWide | kTexUpscale));
}

// The terrain's own surface under and beyond the vegetation (gpu/vegetation.h): what grows on it by its texture's class
// (VegetationClassifyPS), its colour drawn toward the plants', moss and lichen on its rock (MossMaterial). Then, where
// no blades are drawn (tall grass off, or a GPU without mesh shaders), virtual blades on its tangent plane: each cell a
// fixed world-space seed, only their visibility and curvature change with range. The colour pass shares terrain depth,
// fog and shadow coverage.
// a tree's leaves: thin, lit through by the sun behind them, warmer and greener than the light they turn back; its
// trunk and dead fronds (not green) left as they are. wake[66] toward the sun, how much; 67 its light
const char* kLeafHlsl = R"(
float3 leafLight(float3 col, float3 P, float fog) {
    float3 face = cross(ddx(P),ddy(P));
    float area = dot(face,face);
    if (area<1e-18) return col;
    float3 V = normalize(wake[0].xyz-P), N = face*rsqrt(area);
    N *= dot(N,V)<0 ? -1 : 1;
    float green = smoothstep(.0,.12,(col.g-.55*col.r-.45*col.b)/max(col.g,.05));
    float behind = saturate(-dot(N,wake[66].xyz)), toward = saturate(-dot(V,wake[66].xyz));
    float through = behind*.45+pow(toward,6)*.55;
    float lum = dot(col,float3(.299,.587,.114));
    float3 leaf = (col*.75+lum*float3(.34,.42,.06))*wake[67].xyz;
    // crowns stand out: what faces the sky a little lighter, what faces down in the crown's own shade
    float shade = 1+.10*dot(N,wake[66].xyz)*saturate(wake[66].y*2);
    return saturate(lerp(col,col*shade+leaf*through*wake[66].w*.9,green*fog));
}
)";
const char* kGroundCoverHlsl = R"(
float3 grassSeed(float2 cell) {
    float3 h = frac(cell.xyx * float3(.1031,.1030,.0973));
    h += dot(h,h.yzx+33.33);
    return frac((h.xxy+h.yzz)*h.zyx);
}
// wake[66]: toward the sun, the wetness; 67 its light, the painted blades on; 68 the sky's light, moss on (1)
// matte: the ground as the game lit it, before the relief, the sun's glint and the reflections
float3 groundCover(float3 col, float3 matte, float3 albedo, float3 P, float fog) {
    float3 dx = ddx(P), dy = ddy(P);
    float3 eyeRay = wake[0].xyz-P;
    float range2 = dot(eyeRay,eyeRay);
    float3 face = cross(dx,dy);
    float area = dot(face,face);
    // (the mirrored ground under the sea grows nothing)
    if (fog<.004 || range2<1e-5 || area<1e-18 || P.y<-1) return col;
    float3 N = face*rsqrt(area);
    float dist = sqrt(range2);
    float3 V = eyeRay/dist;
    N *= dot(N,V)<0 ? -1 : 1;
    float pixel = max(.0002,sqrt(max(dot(dx,dx),dot(dy,dy))));
    float3 cover = saturate(vegCover(albedo,P,abs(N.y)));
    // plants and moss do not shine as the bare rock does: its glints and reflections, taken for the light the moss stands
    // in and tinted green, made it glow
    const float3 kLum = float3(.299,.587,.114);
    float most = dot(matte,kLum)*1.2+.01;
    float3 dull = col*min(1,most/max(dot(col,kLum),1e-4));
    float3 bare = lerp(col,dull,saturate(max(cover.x,cover.y)*2));
    float3 base = bare;
    if (wake[68].w>.5)
        base = mossMaterial(bare,albedo,P,N,V,cover.y,wake[66].xyz,saturate(max(cover.z*.5,wake[66].w)),wake[67].xyz,wake[68].xyz,pixel);
    base = lerp(col,vegTint(base,cover.x),fog);
    float mask = cover.x*fog;
    if (wake[67].w<.5 || mask<.002 || dist>900 || pixel>=.65) return base;
    // Fade to the far tier before its mesh switch. Both tiers share the
    // same cell spacing and rank order, even while the camera is moving.
    float lod = smoothstep(.65,1.,dist/wake[69].z);
    float quality = lerp(wake[69].x,wake[69].y,lod)*.5;
    mask *= (1-smoothstep(420,900,dist))*smoothstep(-.15,.18,N.y);
    if (mask<.002) return base;
    float patchiness = mossNoise(P*.42);
    float facing = dot(V,N);
    float blades = mask*smoothstep(.55,.87,N.y)*smoothstep(.06,.26,facing);
    blades *= (1-smoothstep(.032,.14,pixel))*(1-smoothstep(65+65*quality,120+120*quality,dist));
    if (blades<.003) return base;

    float time = wake[70].x;
    float2 windDir = float2(cos(wake[69].w),sin(wake[69].w));  // the level's wind (gpu/wind.h)
    // swirled across the ground by broad eddies drifting downwind (wind_variation), as the tall grass
    {
        float2 q = P.xz*.0045-windDir*wake[70].y*.0045*time;
        float a = (.55*sin(q.x*1.3+sin(q.y*.9+time*.05)*1.7)+.35*sin(q.y*1.9-q.x*.7+time*.031))*.8*windv[0].w;
        windDir = float2(windDir.x*cos(a)-windDir.y*sin(a),windDir.x*sin(a)+windDir.y*cos(a));
    }
    // waves running downwind through it, the sweep a meadow shows
    float gust = .69+.19*sin(dot(P.xz,float2(.49,.28))-time*.9)
                    +.12*sin(dot(P.xz,float2(-1.36,2.32))-time*1.6);
    gust *= 1+(.12+.18*saturate(windv[0].w))*sin(dot(P.xz,windDir)*.32-time*(1.1+wake[70].y*.1));
    float4 wakeForce = WakeAt(P);
    float2 bend = (windDir*gust*(wake[70].y*.038)+wakeForce.xz*.095)*wake[70].z;
    float flatten = saturate((abs(wakeForce.y)*.05+wakeForce.w)*wake[70].z);
    bend *= rsqrt(1+dot(bend,bend));

    // Project each bent stem back along the view ray to the terrain.
    // Gravity shortens its vertical reach as the tip leans. Roots stay fixed.
    const float spacing = .225;
    float2 cellP = P.xz/spacing;
    float2 centre = floor(cellP);
    float aa = clamp(pixel*.48,.001,.055);
    float shoots = quality*(1-smoothstep(.009,.031,pixel))*(1-smoothstep(24,62,dist));
    float density = (.42+.52*quality)*(.62+.38*patchiness);
    float3 leaves = 0;
    float weight = 0;
    [loop] for (uint k=0;k<9;++k) {
        float2 cell = centre+float2(k%3u,k/3u)-1;
        float3 seed = grassSeed(cell);
        float opacity = 1-smoothstep(density-.08,density+.08,seed.z);
        if (opacity<.001) continue;
        float2 root = (cell-cellP+.12+seed.xy*.76)*spacing;
        float2 lean = bend+(seed.yx-.5)*.76;
        float height = (.105+.135*frac(seed.x*19.73))*(1-.55*flatten);
        float3 tip = float3(lean.x,1,lean.y)*height*rsqrt(1+dot(lean,lean));
        tip.y -= height*min(.24,(.05+.12*seed.x)*dot(lean,lean));
        float2 projected = tip.xz-V.xz*(dot(tip,N)/max(.17,facing));
        // Constrain long glancing projections to the local cell neighbourhood.
        projected *= min(1.,.19/max(.00001,length(projected)));
        float t = saturate(-dot(root,projected)/max(1e-7,dot(projected,projected)));
        float2 curve = -lean*height*.44*t*(1-t);
        float2 rel = root+projected*t+curve;
        float width = (.008+.008*seed.y)*(1-.88*t);
        float stroke = (1-smoothstep(width-aa,width+aa,length(rel)))*saturate(width/aa);
        if (shoots>.001) {
            float2 side = projected*.76+float2(-projected.y,projected.x)*(seed.x<.5 ? -.44 : .44);
            float u = saturate(-dot(root,side)/max(1e-7,dot(side,side)));
            float r = length(root+side*u-lean*height*.28*u*(1-u));
            float sw = (.007+.005*seed.y)*(1-.9*u);
            float second = shoots*(1-smoothstep(sw-aa,sw+aa,r))*saturate(sw/aa);
            t = lerp(t,u,second);
            stroke = max(stroke,second);
        }
        float w = opacity*stroke;
        float3 tint = lerp(float3(.37,.54,.32),float3(1.36,1.49,.83),t);
        leaves += w*col*tint*(.84+.34*seed.x);
        weight += w;
    }
    return lerp(base,leaves/max(.001,weight),blades*saturate(weight));
}
)";

// Screen derivatives track the scale and rotation of each original HUD sprite.
const char* kMarkerHlsl = R"(
float markerBox(float2 p, float2 halfSize, float radius) {
    float2 d = abs(p) - halfSize + radius;
    return length(max(d,0)) + min(max(d.x,d.y),0) - radius;
}
float4 hudMarker(float2 uv, uint style) {
    float2 p = (uv-.5)*(style >= 6 ? 64.0 : 32.0);
    float pixel = clamp(max(length(ddx(p)),length(ddy(p))), .015, 2.5);
    float aa = .62*pixel;
    float2 a = abs(p);
    float2 q = float2(max(a.x,a.y),min(a.x,a.y));
    float d;
    float3 ink = 1;
    if (style == 1 || style == 2) {
        // Corner brackets for hostiles, separate broad bars for allies.
        float end = style == 1 ? 5.94 : 8.0;
        float offset = style == 1 ? 9.0 : 0.0;
        float2 bar = float2(q.x-14, q.y-offset-end*.5);
        d = markerBox(bar, float2(.94,end*.5), .19);
        ink = .86 + .14*saturate(.6-bar.x);
    } else if (style == 3) {
        // Four inward-pointing tracking wedges.
        d = max(q.x-14.9, (q.y+9.15-q.x)*.707107);
        ink = .84 + .16*saturate((14.4-q.x)*.35);
    } else if (style == 4 || style == 5) {
        // Direction arrow with a concave trailing edge.
        d = max((a.x+.46*p.y-5.6)*.9085, (-p.y-3.6-.4*a.x)*.9285);
        if (style == 5) d = abs(d+.66)-.66;
        ink = .88 + .12*saturate(.5-p.x*.4);
    } else {
        // Four interrupted brass arcs, alignment ticks and centre pip.
        float r = length(p);
        float arc = max(abs(r-15.6)-.54, q.y-7.2);
        float tick = markerBox(q-float2(16.1,0),float2(3.65,.83),.27);
        float pin = r-1.24;
        d = min(pin,min(arc,tick));
        float shine = saturate(.58-.28*p.y+.12*p.x);
        ink = lerp(float3(.93,.67,.29),float3(1,.95,.69),shine);
        if (pin < 0) ink = float3(1,.98,.80);
        if (style == 7) {
            float crossBar = markerBox(float2((q.x+q.y)*.707107-8,(q.x-q.y)*.707107),
                                       float2(6.9,1.02),.4);
            ink = lerp(ink,float3(.20,.92,.38),smoothstep(-aa,aa,d-crossBar));
            d = min(d,crossBar);
        }
    }
    // A dark keyline against clouds and a narrow lit edge against terrain.
    // Leave the draw's team tint, blend state and animated opacity intact.
    float border = max(.42,.72*pixel);
    float coverage = 1-smoothstep(border-aa,border+aa,d);
    float fill = 1-smoothstep(-aa,aa,d);
    float bevel = 1-smoothstep(-.55-aa,-.12+aa,d);
    float3 color = lerp(float3(.075,.064,.055),ink*(.84+.16*bevel),fill);
    return float4(color*saturate(coverage*3),coverage);
}
)";

// the high quality HUD's other sprites (TexInfo::art, HudArt in d3d12.cpp): gauges, map frames, numerals, map and
// radar symbols, weapon icons and panels, each redrawn as shapes in its original's colours, as hudMarker draws the
// target markers. In pieces: a string literal's limit.
const char* kHudArtHlsl =
R"(// The high quality HUD's artwork: every HUD sprite redrawn as shapes (signed distances in the original's texels,
// y down), the same way hudMarker draws the target markers. Colours are the originals'; edges one screen pixel.
float hsBox(float2 p, float2 c, float2 h, float r) {
    float2 d = abs(p-c)-h+r;
    return length(max(d,0.0)) + min(max(d.x,d.y),0.0) - r;
}
float hsSeg(float2 p, float2 a, float2 b) {
    float2 pa = p-a, ba = b-a;
    float h = saturate(dot(pa,ba)/dot(ba,ba));
    return length(pa-ba*h);
}
// signed distance to the line a-b, positive on the right (clockwise, y down) side
float hsSide(float2 p, float2 a, float2 b) {
    float2 n = float2(a.y-b.y, b.x-a.x);
    return dot(p-a, n)/length(n);
}
// convex polygons, either winding
float hsTri(float2 p, float2 a, float2 b, float2 c) {
    float d = max(max(hsSide(p,a,b), hsSide(p,b,c)), hsSide(p,c,a));
    return min(d, max(max(hsSide(p,b,a), hsSide(p,c,b)), hsSide(p,a,c)));
}
float hsQuad(float2 p, float2 a, float2 b, float2 c, float2 d) {
    float e = max(max(hsSide(p,a,b), hsSide(p,b,c)), max(hsSide(p,c,d), hsSide(p,d,a)));
    return min(e, max(max(hsSide(p,b,a), hsSide(p,c,b)), max(hsSide(p,d,c), hsSide(p,a,d))));
}
// distance to a circle's arc: from angle a0 (radians, from +x toward +y) over span
float hsArc(float2 p, float2 c, float r, float a0, float span) {
    float2 v = p-c;
    float t = atan2(v.y,v.x)-a0;
    t -= 6.2831853*floor(t/6.2831853);
    if (t <= span) return abs(length(v)-r);
    float2 e0 = c+r*float2(cos(a0),sin(a0));
    float2 e1 = c+r*float2(cos(a0+span),sin(a0+span));
    return min(length(p-e0), length(p-e1));
}
float hsEll(float2 p, float2 c, float2 r) {
    float2 q = (p-c)/r;
    return (length(q)-1.0)*min(r.x,r.y);
}
// radial ticks every step radians (angle from the top, clockwise), from r0 to r1, half width w
float hsTicks(float a, float r, float step, float r0, float r1, float w) {
    float s = a/step;
    float t = (s-floor(s+0.5))*step*r;
    return max(abs(t)-w, max(r0-r, r-r1));
}
float hsCov(float d, float aa) { return 1.0-smoothstep(-aa, aa, d); }
// paint colour c at opacity a inside d < 0 over o (straight alpha)
float4 hsOver(float4 o, float d, float3 c, float a, float aa) {
    float k = a*hsCov(d, aa);
    float na = k+o.w*(1.0-k);
    float3 rgb = (c*k+float3(o.x,o.y,o.z)*(o.w*(1.0-k)))/max(na,1e-4);
    return float4(rgb, na);
}
// a filled shape with a dark keyline of width w around it
float4 hsInk(float4 o, float d, float3 c, float3 keyline, float w, float aa) {
    o = hsOver(o, d-w, keyline, 1.0, aa);
    return hsOver(o, d, c, 1.0, aa);
}
float3 hsRgb(float r, float g, float b) { return float3(r,g,b)/255.0; }

// ---- the brass gauges: outer ring with caps and side tabs, ticks, bezel -----------------------------------------
float4 hsRing(float4 o, float2 v, float aa, float r0, float r1, bool caps) {
    float r = length(v);
    float ring = abs(r-(r0+r1)*0.5)-(r1-r0)*0.5;
    if (caps) ring = min(ring, max(abs(r-41.7)-1.5, abs(v.x)-16.0));
    float3 cream = lerp(hsRgb(196,186,166), hsRgb(255,247,230), smoothstep(r0, r1+1.5, r));
    o = hsOver(o, ring-1.0, hsRgb(33,20,8), 1.0, aa);
    o = hsOver(o, ring, cream, 1.0, aa);
    if (caps) {
        // side tabs where the gauge is clamped to the panel
        float2 t = float2(abs(v.x)-39.5, v.y+1.2);
        float tab = hsBox(t, float2(0.0,0.0), float2(3.0,2.6), 0.6);
        o = hsOver(o, tab-1.0, hsRgb(33,20,8), 1.0, aa);
        o = hsOver(o, tab, lerp(hsRgb(219,210,190), hsRgb(252,247,235), saturate(-v.y*0.5+0.5)), 1.0, aa);
    }
    return o;
}
float hsAngle(float2 v) { return atan2(v.x, -v.y); }
float4 hsGaugeTicks(float4 o, float2 v, float aa, float r0, float r1) {
    float a = hsAngle(v), r = length(v);
    float d = min(hsTicks(a, r, 0.7853982, r0, r1, 0.55), hsTicks(a, r, 0.1963495, r1-3.0, r1, 0.5));
    return hsOver(o, d, hsRgb(185,170,166), 0.66, aa);
}
float4 hsBezel(float4 o, float2 v, float aa) {
    float r = length(v);
    float d = abs(r-24.9)-3.6;
    o = hsOver(o, d, hsRgb(25,16,8), 1.0, aa);
    float3 metal = lerp(hsRgb(60,56,46), hsRgb(150,146,130), smoothstep(25.5, 27.2, r));
    metal = lerp(metal, hsRgb(30,24,16), 1.0-smoothstep(0.0,0.9,abs(r-24.6)));
    return hsOver(o, abs(r-24.6)-2.6, metal, 1.0, aa);
}
// horizontal metal band and the read-out window (the glass on dial_frame, a plate on dial_frame_aa)
float4 hsBand(float4 o, float2 v, float aa, bool plate) {
    float r = length(v);
    // the band's arms reach from the bezel to the ring
    float arm = max(hsBox(v, float2(0.0,-1.0), float2(41.0,8.5), 0.0), 25.0-abs(v.x));
    float3 m = hsRgb(66,60,50);
    m = lerp(m, hsRgb(170,168,150), 1.0-smoothstep(0.0,0.8,abs(v.y+8.0)));
    m = lerp(m, hsRgb(150,148,134), 1.0-smoothstep(0.0,0.8,abs(v.y-4.0)));
    m = lerp(m, hsRgb(40,32,25), 1.0-smoothstep(0.0,0.9,abs(v.y+6.5)));
    o = hsOver(o, arm-1.0, hsRgb(25,16,8), 1.0, aa);
    o = hsOver(o, arm, m, 1.0, aa);
    // under the window: the lower plate, its rim lit at the top
    float low = max(r-22.0, 14.5-v.y);
    float3 pm = lerp(hsRgb(72,70,62), hsRgb(58,61,49), saturate((v.y-16.0)/8.0));
    pm = lerp(pm, hsRgb(118,120,112), 1.0-smoothstep(0.0,0.8,abs(v.y-15.3)));
    pm = lerp(pm, hsRgb(173,170,156), (1.0-smoothstep(0.0,0.8,abs(r-21.0)))*step(20.0,v.y));
    o = hsOver(o, low, pm, 1.0, aa);
    // the read-out strip across the window
    float win = hsBox(v, float2(0.0,7.5), float2(19.6,6.7), 0.5);
    o = hsOver(o, win, hsRgb(25,16,16), 1.0, aa);
    o = hsOver(o, max(abs(v.y+2.2)-0.8, abs(v.x)-20.0), hsRgb(115,113,107), 1.0, aa);
    float inner = hsBox(v, float2(0.0,7.5), float2(19.0,6.0), 0.3);
    if (plate) {
        float3 pl = lerp(hsRgb(88,86,78), hsRgb(70,69,62), saturate((v.y-1.5)/12.0));
        o = hsOver(o, inner, pl, 1.0, aa);
        float rv = min(length(abs(v-float2(0.0,7.5))-float2(16.5,3.8))-0.9, 99.0);
        o = hsOver(o, rv, hsRgb(150,146,132), 1.0, aa);
    } else {
        float g = abs(v.y-7.5)/6.0;
        o = hsOver(o, inner, hsRgb(90,93,90), 1.0, aa);
        o.w = lerp(o.w, lerp(0.20, 0.49, g*g), hsCov(inner, aa));
    }
    return o;
}
float4 hsDial(float2 p, float aa, uint id) {
    float2 v = p-64.0;
    float r = length(v);
    float4 o = float4(0,0,0,0);
    if (id == 3) {
        // the multiplayer gauge: two outlined half rings round a black face
        float sector = max(abs(r-34.9)-7.4, 9.4-abs(v.y));
        o = hsGaugeTicks(o, v, aa, 28.5, 36.5);
        float edge = abs(sector+1.1)-1.1;
        o = hsOver(o, edge-0.9, hsRgb(41,32,16), 1.0, aa);
        o = hsOver(o, edge, lerp(hsRgb(197,196,184), hsRgb(240,234,220), saturate(-v.y*0.03+0.5)), 1.0, aa);
        o = hsOver(o, r-21.6, float3(0,0,0), 1.0, aa);
        float ring = abs(r-22.6)-0.8;
        o = hsOver(o, ring-0.7, hsRgb(41,32,16), 1.0, aa);
        o = hsOver(o, ring, hsRgb(230,223,214), 1.0, aa);
        float tabs = min(hsBox(abs(v), float2(25.0,0.0), float2(2.6,2.0), 0.5),
                         hsBox(abs(v), float2(0.0,23.0), float2(3.0,1.4), 0.5));
        o = hsOver(o, tabs-0.8, hsRgb(41,32,16), 1.0, aa);
        return hsOver(o, tabs, hsRgb(230,223,206), 1.0, aa);
    }
    if (id == 4) {
        // the radar's frame: a tinted face, clear in the forward wedge, and the player's plane at its centre
        float a = hsAngle(v);
        float face = r-39.2;
        float wedge = (abs(a)-0.7853982)*max(r,1.0);
        o = hsOver(o, face, hsRgb(58,61,58), 0.25, aa);
        o.w *= lerp(0.0, 1.0, smoothstep(-aa, aa, max(wedge, 1.0-r+0.0)) );
        o = hsRing(o, v, aa, 39.2, 41.0, true);
        float plane = min(min(hsBox(v, float2(0.0,0.0), float2(1.0,5.0), 0.4),
                              hsBox(v, float2(0.0,-1.8), float2(5.5,1.0), 0.4)),
                          hsBox(v, float2(0.0,3.4), float2(2.9,0.7), 0.3));
        return hsOver(o, plane, hsRgb(222,214,196), 1.0, aa);
    }
    if (id == 5) {
        // the gauge's black face and its graduations
        o = hsOver(o, r-40.0, float3(0,0,0), 1.0, aa);
        float a = hsAngle(v);
        float d = min(hsTicks(a, r, 0.7853982, 28.8, 39.6, 0.75), hsTicks(a, r, 0.1963495, 33.6, 39.6, 0.55));
        return hsOver(o, d, hsRgb(168,168,168), 1.0, aa);
    }
    // dial_frame (1) and dial_frame_aa (2)
    if (id == 2) {
        // the anti aircraft gauge: its lower half riveted plate
        o = hsGaugeTicks(o, v, aa, 28.5, 36.5);
        float low = max(r-38.0, -v.y);
        float3 m = lerp(hsRgb(84,82,74), hsRgb(62,60,52), saturate(v.y/36.0));
        o = hsOver(o, low, m, 1.0, aa);
        float aRiv = hsAngle(v);
        float2 rv = float2(sin(floor(aRiv/0.5236)*0.5236+0.2618), -cos(floor(aRiv/0.5236)*0.5236+0.2618))*32.5;
        o = hsOver(o, max(length(v-rv)-1.1, -v.y+12.0), hsRgb(150,146,132), 1.0, aa);
    }
    if (id == 1) o = hsGaugeTicks(o, v, aa, 28.5, 36.5);
    o = hsOver(o, r-21.6, float3(0,0,0), 0.99, aa);
    o = hsBand(o, v, aa, id == 2);
    o = hsBezel(o, v, aa);
    return hsRing(o, v, aa, 38.7, 40.7, true);
}

// ---- gauge needles' fills and masks ----------------------------------------------------------------------------
float4 hsHalf(float2 p, float aa, uint id) {
    float2 v = p-64.0;
    float r = length(v);
    if (id == 6) return float4(1,1,1, hsCov(max(r-39.0, v.y), aa));
    if (id == 7) return float4(1,1,1, hsCov(max(r-38.0, -v.y), aa));
    float d = max(abs(r-32.8)-5.7, id == 8 ? v.y+8.5 : 8.5-v.y);
    return float4(hsRgb(56,56,56), hsCov(d, aa));
}

// ---- digits: grey tiles, black figures (HUD_White_0..9) and the score's dollar ---------------------------------
float hsDigit(float2 p, uint n) {
    float d = 99.0;
    if (n == 0) d = abs(hsEll(p, float2(7.6,7.9), float2(2.8,4.4)));
    else if (n == 1) d = min(hsSeg(p, float2(8.6,3.4), float2(8.6,12.6)), hsSeg(p, float2(8.6,3.4), float2(6.4,5.2)));
    else if (n == 2) d = min(min(hsArc(p, float2(7.6,6.0), 2.5, 3.40, 3.70), hsSeg(p, float2(9.5,7.9), float2(4.9,12.6))),
                             hsSeg(p, float2(4.9,12.6), float2(10.8,12.6)));
    else if (n == 3) d = min(hsArc(p, float2(7.4,5.6), 2.2, 3.60, 4.30), hsArc(p, float2(7.4,10.2), 2.4, 4.00, 4.60));
    else if (n == 4) d = min(min(hsSeg(p, float2(9.0,3.4), float2(4.6,10.1)), hsSeg(p, float2(4.6,10.1), float2(11.0,10.1))),
                             hsSeg(p, float2(9.0,6.0), float2(9.0,12.6)));
    else if (n == 5) d = min(min(hsSeg(p, float2(5.9,3.4), float2(10.2,3.4)), hsSeg(p, float2(5.9,3.4), float2(5.4,7.6))),
                             hsArc(p, float2(7.6,9.8), 2.8, 4.10, 4.60));
    else if (n == 6) d = min(abs(hsEll(p, float2(7.6,10.0), float2(2.6,2.6))), hsArc(p, float2(10.6,9.6), 5.6, 3.00, 1.40));
    else if (n == 7) d = min(hsSeg(p, float2(4.8,3.4), float2(10.9,3.4)), hsSeg(p, float2(10.9,3.4), float2(6.6,12.6)));
    else if (n == 8) d = min(abs(hsEll(p, float2(7.6,5.6), float2(2.1,2.2))), abs(hsEll(p, float2(7.6,10.3), float2(2.6,2.4))));
    else { float2 q = float2(15.2,15.8)-p; d = min(abs(hsEll(q, float2(7.6,10.0), float2(2.6,2.6))), hsArc(q, float2(10.6,9.6), 5.6, 3.00, 1.40)); }
    return d-0.62;
}
float hsDollar(float2 p, float2 c, float s) {
    float2 q = (p-c)/s;
    float d = min(hsArc(q, float2(0.0,-2.0), 2.0, 1.2, 4.3), hsArc(q, float2(0.0,2.0), 2.0, 4.35, 4.3));
    d = min(d, hsSeg(q, float2(0.0,-5.6), float2(0.0,5.6)));
    return (d-1.0)*s;
}
float4 hsTile(float2 p, float aa, uint id) {
    if (id == 25) return float4(1,1,1, hsCov(hsDollar(p, float2(8.3,8.4), 1.15), aa));
    float3 c = hsRgb(189,190,189);
    if (p.x < 4.0) c = hsRgb(214,215,214);
    if (p.x >= 14.0) c = hsRgb(148,150,148);
    float4 o = float4(c, hsCov(2.0-p.x, aa*0.5));
    return hsOver(o, hsDigit(p, id-15), float3(0,0,0), 1.0, aa);
}
)"
R"(
// ---- radar and map symbols: badges (16), blips, icons (32) -----------------------------------------------------
float hsHouse(float2 p, float2 c, float s, bool door) {
    float2 q = (p-c)/s;
    float d = min(hsTri(q, float2(-4.2,0.2), float2(0.0,-3.8), float2(4.2,0.2)), hsBox(q, float2(0.0,1.8), float2(2.8,2.4), 0.0));
    if (door) d = max(d, -hsBox(q, float2(0.0,2.6), float2(0.8,1.6), 0.0));
    return d*s;
}
float hsSpanner(float2 p, float2 c, float s) {
    float2 q = (p-c)/s;
    float d = hsSeg(q, float2(-2.4,-2.4), float2(2.4,2.4))-0.8;
    // open ended heads at both ends, their jaws facing outward
    float h0 = max(length(q-float2(-3.5,-3.5))-2.6, -(hsSeg(q, float2(-3.5,-3.5), float2(-7.0,-7.0))-0.95));
    float h1 = max(length(q-float2(3.5,3.5))-2.6, -(hsSeg(q, float2(3.5,3.5), float2(7.0,7.0))-0.95));
    return min(d, min(h0, h1))*s;
}
float hsPlaneTop(float2 p, float2 c, float s) {
    float2 q = (p-c)/s;
    float d = hsBox(q, float2(0.0,0.2), float2(0.75,6.6), 0.6);
    d = min(d, hsQuad(q, float2(-7.2,-2.6), float2(7.2,-2.6), float2(6.0,0.4), float2(-6.0,0.4)));
    d = min(d, hsBox(q, float2(0.0,6.3), float2(3.3,0.75), 0.3));
    d = min(d, hsBox(q, float2(0.0,-6.6), float2(3.3,0.45), 0.2));
    return d*s;
}
float hsFlag(float2 p, float2 c, float s) {
    float2 q = (p-c)/s;
    float pole = hsSeg(q, float2(-6.0,7.0), float2(0.6,-7.2))-0.7;
    float flag = hsQuad(q, float2(1.2,-6.4), float2(7.4,0.6), float2(3.8,3.6), float2(-1.8,0.0));
    flag = max(flag, -(hsSeg(q, float2(-6.0,7.0), float2(0.6,-7.2))-1.5));
    return min(pole, flag)*s;
}
float hsGun(float2 p, float2 c, float s) {
    float2 q = (p-c)/s;
    float d = hsBox(q, float2(-2.4,3.6), float2(4.8,3.2), 0.8);
    d = min(d, hsSeg(q, float2(-3.8,0.6), float2(3.6,-6.4))-0.75);
    d = min(d, hsSeg(q, float2(0.0,0.6), float2(7.2,-5.8))-0.75);
    return d*s;
}
float hsStar(float2 p, float2 c, float ro, float ri, float n) {
    float2 v = p-c;
    float a = atan2(v.x, -v.y);
    float seg = 6.2831853/n;
    float t = a-seg*floor(a/seg+0.5);
    float2 q = length(v)*float2(abs(sin(t)), cos(t));
    // one point: the triangle from its tip to the inner corners
    float2 tip = float2(0.0, ro), side = ri*float2(sin(seg*0.5), cos(seg*0.5));
    float s0 = hsSide(float2(0.0,0.0), side, tip);
    return s0 < 0.0 ? hsSide(q, side, tip) : -hsSide(q, side, tip);
}
float4 hsBadge(float2 p, float aa, uint id) {
    float2 v = p-8.0;
    float r = length(v);
    float3 rim, ring, fill;
    if (id == 26) { rim = hsRgb(61,199,61); ring = hsRgb(30,255,30); fill = hsRgb(43,213,43); }
    else if (id == 27) { rim = hsRgb(72,71,141); ring = hsRgb(0,0,201); fill = hsRgb(53,52,198); }
    else if (id == 28) { rim = hsRgb(143,74,73); ring = hsRgb(216,0,0); fill = hsRgb(199,50,50); }
    else if (id == 33 || id == 34) { rim = hsRgb(148,150,130); ring = hsRgb(34,48,109); fill = hsRgb(40,50,140); }
    else { rim = hsRgb(110,176,95); ring = hsRgb(82,167,75); fill = hsRgb(40,170,48); }
    float4 o = float4(rim, hsCov(r-6.9, aa));
    o = hsOver(o, r-6.1, ring, 1.0, aa);
    o = hsOver(o, r-4.9, fill, 1.0, aa);
    float3 w = hsRgb(250,253,250);
    float sym;
    if (id <= 28 || id == 30) sym = hsHouse(p, float2(8.0,8.6), 0.95, true);
    else if (id == 29) sym = hsSpanner(p, float2(8.0,8.0), 0.62);
    else if (id == 31) sym = hsPlaneTop(p, float2(8.0,8.0), 0.55);
    else if (id == 32) sym = hsGun(p, float2(8.3,8.3), 0.55);
    else if (id == 33) sym = hsDollar(p, float2(8.0,8.0), 0.62);
    else sym = hsFlag(p, float2(8.0,8.0), 0.5);
    return hsOver(o, sym, w, 1.0, aa*0.8);
}
float4 hsBlip(float2 p, float aa, uint id) {
    float2 v = p-float2(8.5,7.5);
    if (id == 39) return float4(1,1,1, hsCov(abs(length(p-float2(8.0,7.5))-4.3)-0.9, aa));
    float d = min(hsBox(v, float2(0,0), float2(2.6,2.6), 0.4), (abs(v.x)+abs(v.y)-3.6)*0.7071);
    float3 c = id == 35 ? hsRgb(0,240,0) : id == 36 ? hsRgb(248,64,64) : id == 37 ? hsRgb(56,56,208) : float3(1,1,1);
    return float4(c, hsCov(d, aa));
}
float4 hsIcon(float2 p, float aa, uint id) {
    float2 c = float2(16.0,16.0);
    float3 w = float3(1,1,1);
    if (id >= 46) {
        float r = length(p-c);
        if (id == 46) return float4(w, hsCov(r-11.0, aa));
        float4 o = float4(hsRgb(36,36,150), hsCov(r-11.0, aa));
        o = hsOver(o, r-9.6, hsRgb(56,58,206), 1.0, aa);
        o = hsOver(o, r-8.2, hsRgb(70,72,190), 1.0, aa);
        float sym;
        if (id == 47) {
            // a crate: its top lit, two faces below
            float top = hsQuad(p, float2(16.0,9.2), float2(22.4,12.2), float2(16.0,15.2), float2(9.6,12.2));
            float body = hsQuad(p, float2(9.6,12.2), float2(16.0,15.2), float2(22.4,12.2), float2(22.4,19.0));
            body = min(body, hsQuad(p, float2(9.6,12.2), float2(16.0,15.2), float2(16.0,22.4), float2(9.6,19.0)));
            body = min(body, hsQuad(p, float2(16.0,15.2), float2(22.4,12.2), float2(22.4,19.0), float2(16.0,22.4)));
            o = hsOver(o, body, hsRgb(200,204,226), 1.0, aa);
            o = hsOver(o, min(hsSeg(p, float2(16.0,15.2), float2(16.0,22.4)), min(hsSeg(p, float2(9.6,12.2), float2(16.0,15.2)), hsSeg(p, float2(16.0,15.2), float2(22.4,12.2))))-0.5, hsRgb(60,62,160), 1.0, aa);
            return hsOver(o, top, w, 1.0, aa);
        }
        if (id == 48) {
            sym = min(hsEll(p, float2(16.0,14.6), float2(6.8,4.6)), hsTri(p, float2(13.0,17.0), float2(16.5,18.0), float2(14.4,21.6)));
            return hsOver(o, sym, hsRgb(236,236,230), 1.0, aa);
        }
        // the sheriff's star
        sym = hsStar(p, c, 8.6, 4.4, 6.0);
        o = hsOver(o, sym, hsRgb(226,224,218), 1.0, aa);
        o = hsOver(o, abs(length(p-c)-2.6)-0.6, hsRgb(24,24,136), 1.0, aa);
        return o;
    }
    float d;
    if (id == 40) d = hsPlaneTop(p, float2(15.5,15.8), 1.1);
    else if (id == 41) d = hsFlag(p, float2(16.4,15.6), 1.05);
    else if (id == 42) d = hsGun(p, float2(16.2,15.2), 1.0);
    else if (id == 43) d = hsSpanner(p, float2(16.0,16.0), 1.25);
    else if (id == 44) d = hsDollar(p, float2(16.2,16.0), 1.4);
    else {
        // the base: a house drawn in outline, its door filled
        float h = hsHouse(p, float2(16.0,16.6), 1.9, false);
        d = max(h, -(h+1.6));
        d = min(d, hsBox(p, float2(16.0,20.8), float2(1.8,2.4), 0.0));
    }
    return float4(w, hsCov(d, aa));
}

// ---- weapon icons: grey with black keylines ---------------------------------------------------------------------
float2 hsRot(float2 q, float a) { float s = sin(a), c = cos(a); return float2(c*q.x+s*q.y, -s*q.x+c*q.y); }
// a rocket pointing toward -x, its centre at c, rotated by a
float4 hsRocket(float4 o, float2 p, float2 c, float a, float aa) {
    float2 q = hsRot(p-c, a);
    float3 g = hsRgb(168,168,168), k = float3(0,0,0);
    float fins = hsQuad(q, float2(2.0,-4.6), float2(4.6,-4.6), float2(6.0,0.0), float2(2.0,0.0));
    fins = min(fins, hsQuad(q, float2(2.0,0.0), float2(6.0,0.0), float2(4.6,4.6), float2(2.0,4.6)));
    o = hsInk(o, fins, g, k, 1.0, aa);
    float body = hsBox(q, float2(1.5,0.0), float2(5.0,1.8), 0.5);
    float nose = hsBox(q, float2(-5.0,0.0), float2(3.0,1.1), 1.0);
    o = hsInk(o, min(body, nose), g, k, 1.0, aa);
    return hsOver(o, abs(q.x+1.9)-0.5+max(abs(q.y)-1.8, 0.0)*9.0, k, 1.0, aa);
}
// a shell (cannon, armor piercing) pointing toward -x
float4 hsShell(float4 o, float2 p, float2 c, float len, float aa) {
    float2 q = p-c;
    float3 g = hsRgb(168,168,168), k = float3(0,0,0);
    float body = max(hsBox(q, float2(0.0,0.0), float2(len,2.6), 0.0), length(q-float2(len-3.4,0.0))-len*1.1);
    float tip = hsEll(q, float2(-len+3.0,0.0), float2(3.5,2.6));
    float sh = min(max(hsBox(q, float2(0.0,0.0), float2(len,2.6), 0.0), -q.x-len+3.0), tip);
    o = hsInk(o, sh, g, k, 1.0, aa);
    o = hsOver(o, max(abs(q.x-len+3.2)-0.9, abs(q.y)-2.6), k, 1.0, aa);
    return o;
}
float4 hsBullet(float4 o, float2 p, float2 c, float aa) {
    float2 q = p-c;
    float s = min(hsBox(q, float2(0.6,0.0), float2(2.2,1.3), 0.2), hsEll(q, float2(-1.6,0.0), float2(1.6,1.3)));
    o = hsInk(o, s, hsRgb(168,168,168), float3(0,0,0), 1.0, aa);
    return hsOver(o, max(abs(q.x-0.9)-0.45, abs(q.y)-1.3), float3(0,0,0), 1.0, aa);
}
float4 hsAmmo(float2 p, float aa, uint id) {
    float4 o = float4(0,0,0,0);
    float3 g = hsRgb(168,168,168), k = float3(0,0,0);
    if (id == 50) {
        // shotgun: three shells standing in a box
        float box = hsBox(p, float2(16.5,16.5), float2(7.0,6.6), 0.0);
        o = hsInk(o, box, hsRgb(192,192,192), k, 1.0, aa);
        o = hsOver(o, min(abs(p.x-13.9)-0.55, abs(p.x-19.1)-0.55)+max(abs(p.y-16.0)-6.6,0.0)*9.0, k, 1.0, aa);
        o = hsOver(o, abs(p.y-20.6)-0.45+max(abs(p.x-16.5)-7.0,0.0)*9.0, k, 1.0, aa);
        return o;
    }
    if (id == 51) {
        float r = length(p-16.0);
        float d = min(abs(r-6.4)-1.4, max(hsSeg(p, float2(12.0,12.0), float2(20.0,20.0))-1.2, r-6.0));
        return hsInk(o, d, g, k, 1.0, aa);
    }
    if (id == 52) return hsRocket(o, p, float2(15.6,16.5), 0.0, aa);
    if (id == 53) {
        o = hsRocket(o, p, float2(16.0,11.8), -0.7853982, aa);
        return hsRocket(o, p, float2(16.6,21.5), 0.0, aa);
    }
    if (id == 54) {
        o = hsRocket(o, p, float2(14.8,11.0), 0.0, aa);
        o = hsRocket(o, p, float2(16.8,16.2), 0.0, aa);
        return hsRocket(o, p, float2(17.8,21.6), 0.0, aa);
    }
    if (id == 55) {
        o = hsShell(o, p, float2(14.6,11.6), 6.8, aa);
        return hsShell(o, p, float2(17.8,21.6), 6.8, aa);
    }
    if (id == 56) {
        o = hsOver(o, hsArc(p, float2(22.0,16.5), 11.5, 2.35, 1.55)-1.3, k, 1.0, aa);
        o = hsOver(o, hsArc(p, float2(22.0,16.5), 11.5, 2.35, 1.55)-0.5, g, 1.0, aa);
        return hsShell(o, p, float2(19.2,16.0), 6.4, aa);
    }
    if (id == 57) {
        float bolt = min(hsQuad(p, float2(16.0,8.6), float2(23.4,8.6), float2(18.6,15.8), float2(13.4,15.8)),
                         hsQuad(p, float2(14.0,14.6), float2(21.4,14.6), float2(14.0,25.4), float2(13.6,25.0)));
        return hsInk(o, bolt, g, k, 1.0, aa);
    }
    if (id == 58) {
        float2 q = hsRot(p-float2(16.0,17.0), 0.7853982);
        float tor = min(hsBox(q, float2(1.0,0.0), float2(6.0,1.4), 1.3), hsTri(q, float2(6.5,0.0), float2(9.0,-2.6), float2(9.0,2.6)));
        o = hsOver(o, abs(hsEll(p, float2(16.0,17.0), float2(7.4,7.4)))-0.6, hsRgb(120,120,120), 0.75, aa);
        return hsInk(o, tor, g, k, 1.0, aa);
    }
    if (id == 59) {
        float body = length(p-float2(16.0,19.2))-5.4;
        body = min(body, hsBox(p, float2(16.6,12.4), float2(1.6,2.0), 0.4));
        o = hsInk(o, body, g, k, 1.0, aa);
        o = hsOver(o, hsSeg(p, float2(17.4,10.6), float2(19.6,7.0))-0.55, k, 1.0, aa);
        return hsOver(o, length(p-float2(14.4,17.8))-1.2, hsRgb(220,220,220), 1.0, aa);
    }
    if (id == 60) {
        // concussion: a shock wave of broken rings and a white dart through it
        float2 v = p-16.0;
        float a = atan2(v.y, v.x), r = length(v);
        float dash = abs(frac(a*2.0+r*0.15)-0.5)-0.18;
        float rings = max(min(abs(r-13.0)-0.9, abs(r-9.5)-0.8), dash*4.0);
        o = hsOver(o, rings, hsRgb(104,104,104), 1.0, aa);
        float dart = min(hsBox(p, float2(19.0,16.0), float2(5.0,1.6), 0.6), hsTri(p, float2(24.0,12.4), float2(29.4,16.0), float2(24.0,19.6)));
        return hsInk(o, dart, hsRgb(200,200,200), hsRgb(64,72,64), 0.8, aa);
    }
    if (id == 61) {
        o = hsBullet(o, p, float2(11.6,12.0), aa);
        o = hsBullet(o, p, float2(19.6,12.0), aa);
        o = hsBullet(o, p, float2(13.6,19.6), aa);
        return hsBullet(o, p, float2(21.6,19.6), aa);
    }
    // gatling: the barrels' cluster from the side
    float g6 = hsBox(p, float2(16.0,15.6), float2(6.8,6.6), 1.2);
    o = hsInk(o, g6, hsRgb(80,80,80), k, 1.0, aa);
    float ribs = max(abs(frac((p.y-9.0)/3.2)-0.5)*3.2-0.55, g6+1.2);
    return hsOver(o, ribs, hsRgb(120,120,120), 1.0, aa);
}
)"
R"(
// ---- panels -----------------------------------------------------------------------------------------------------
float4 hsPanel(float2 p, float aa, uint id) {
    if (id == 10) return float4(1,1,1, hsCov(length(p-128.0)-39.0, aa));
    if (id == 12) return float4(1,1,1, hsCov(hsBox(p, float2(64.0,16.0), float2(54.0,7.0), 0.0), aa));
    if (id == 13 || id == 14) {
        float y = id == 13 ? p.y : 128.0-p.y;
        float3 c = y < 79.0 ? hsRgb(49,4,0) : (y < 81.0 ? float3(0,0,0) : hsRgb(132,138,148));
        return float4(c, hsCov(y-84.0, aa));
    }
    if (id == 63) return float4(0,0,0,1);
    if (id == 11) {
        // the boss's health meter frame: a cream border, a dark glass, quarter and sixteenth marks
        float outer = min(hsBox(p, float2(64.0,16.0), float2(55.5,8.0), 1.0), hsBox(p, float2(64.0,16.0), float2(18.0,9.4), 1.0));
        float inner = hsBox(p, float2(64.0,15.8), float2(52.0,4.2), 0.0);
        float4 o = float4(0,0,0,0);
        o = hsOver(o, outer, hsRgb(74,61,41), 0.85, aa);
        o = hsOver(o, max(outer+0.8, -(inner-1.0)), lerp(hsRgb(230,223,206), hsRgb(121,109,90), saturate((p.y-21.5)*0.8)), 1.0, aa);
        o = hsOver(o, max(abs(inner)-0.6, inner-0.6), hsRgb(74,61,41), 0.8, aa);
        o = hsOver(o, inner, float3(0,0,0), 0.2, aa);
        float s = (p.x-11.5)/6.75;
        float tick = max(abs(frac(s+0.5)-0.5)*6.75-0.6, max(abs(p.y-18.0)-1.5, abs(p.x-64.0)-50.0));
        float quarter = max(abs(frac((p.x-11.5)/27.0+0.5)-0.5)*27.0-0.6, max(abs(p.y-15.8)-4.2, abs(p.x-64.0)-50.0));
        return hsOver(o, min(tick, quarter), hsRgb(140,125,123), 0.5, aa);
    }
    if (id == 64) {
        // the pause menu's panel: dark glass, a lit line between two dark ones
        float b = hsBox(p, float2(228.5,52.5), float2(228.5,52.5), 0.0);
        float4 o = float4(hsRgb(88,82,80), hsCov(b, aa));
        o = hsOver(o, b+1.0, hsRgb(197,192,189), 1.0, aa);
        o = hsOver(o, b+2.0, hsRgb(33,28,25), 1.0, aa);
        return hsOver(o, b+3.0, float3(0,0,0), 147.0/255.0, aa);
    }
    if (id == 65) {
        // the threat arrow: red, strongest at its point and along its edges
        float d = max(hsTri(p, float2(1.4,128.0), float2(41.6,4.4), float2(41.6,251.6)), -hsTri(p, float2(29.6,128.0), float2(42.6,0.0), float2(42.6,256.0)));
        float edge = 1.0-smoothstep(0.0, 2.6, -d);
        float a = max(max(0.33, 1.0-(p.x-1.0)*0.025), 0.8*edge);
        return float4(hsRgb(255,85,82), a*hsCov(d, aa));
    }
    // the zoom view's overlay: grey round a soft white eye piece
    float2 e = (p-256.0)/float2(136.0,172.0);
    return float4(lerp(hsRgb(132,132,132), float3(1,1,1), 1.0-smoothstep(0.84, 1.0, length(e))), 1.0);
}

// art id per HudArt (d3d12.cpp), its size in texels
float2 hudArtSize(uint id) {
    if (id <= 9) return float2(128.0,128.0);
    if (id == 10) return float2(256.0,256.0);
    if (id <= 12) return float2(128.0,32.0);
    if (id <= 14) return float2(16.0,128.0);
    if (id <= 39) return float2(16.0,16.0);
    if (id <= 62) return float2(32.0,32.0);
    if (id == 63) return float2(4.0,4.0);
    if (id == 64) return float2(512.0,128.0);
    if (id == 65) return float2(64.0,256.0);
    return float2(512.0,512.0);
}
float4 hudArtAt(float2 p, float aa, uint id) {
    if (id <= 5) return hsDial(p, aa, id);
    if (id <= 9) return hsHalf(p, aa, id);
    if (id <= 14) return hsPanel(p, aa, id);
    if (id <= 25) return hsTile(p, aa, id);
    if (id <= 34) return hsBadge(p, aa, id);
    if (id <= 39) return hsBlip(p, aa, id);
    if (id <= 49) return hsIcon(p, aa, id);
    if (id <= 62) return hsAmmo(p, aa, id);
    return hsPanel(p, aa, id);
}
// the art in texture coordinates: the bars tile across, the rest clamped to their sprite
float4 hudArt(float2 uv, uint id) {
    float2 size = hudArtSize(id);
    float2 p = (id == 13 || id == 14) ? float2(frac(uv.x), saturate(uv.y))*size : saturate(uv)*size;
    float2 q = uv*size;
    float pixel = clamp(max(length(ddx(q)), length(ddy(q))), 0.015, 8.0);
    return hudArtAt(p, 0.62*pixel, id);
}
)";

// texture shader stage i, per its mode
// PixelKey::env_block at stage i: the cube's mean colour (its last mip on all six faces) for a base pass, else the
// texel through envpick with env_sel; empty for any other stage
std::string EnvBlockSample(const PixelKey& k, int i, const std::string& dir) {
    if ((k.env_block & kEnvStageMask) != uint32_t(i) + 1) return {};
    if (k.env_block & kEnvOpaque)
        return F("((tex%d.SampleLevel(smp%d, float3(1,0,0), 16) + tex%d.SampleLevel(smp%d, float3(-1,0,0), 16) + "
                 "tex%d.SampleLevel(smp%d, float3(0,1,0), 16) + tex%d.SampleLevel(smp%d, float3(0,-1,0), 16) + "
                 "tex%d.SampleLevel(smp%d, float3(0,0,1), 16) + tex%d.SampleLevel(smp%d, float3(0,0,-1), 16)) / 6)",
                 i, i, i, i, i, i, i, i, i, i, i, i);
    return F("envpick(tex%d.Sample(smp%d, %s), %s)", i, i, dir.c_str(), dir.c_str());
}

std::string TexFetch(const PixelKey& k, int i) {
    uint32_t mode = (k.tex_modes >> (i * 5)) & 0x1F;
    const TexInfo& t = k.tex[i];
    uint32_t in = i == 1 ? 0 : i == 2 ? (k.input_texture >> 16) & 0xF : (k.input_texture >> 20) & 0xF;
    uint32_t dm = i == 0 ? 0 : (k.dot_mapping >> ((i - 1) * 4)) & 0xF;
    const std::string tc = F("tc%d", i);
    const char* q = tc.c_str();
    auto put = [&](const std::string& v) { return F("float4 t%d = %s;\n", i, v.c_str()); };
    // dpN, or dpNn for stage N + 1's product taken early
    auto dp = [&](int n, int coord, uint32_t map, uint32_t src) {
        return F("float dp%d%s = dot(tc%d.xyz, %s);\n", n, coord == n ? "" : "n", coord, DotInput(map, src).c_str());
    };
    auto tex2d = [&](const std::string& uv) {
        if (t.art) return F("hudArt(%s, %u)", uv.c_str(), unsigned(t.art));
        if (k.text_stages & (1u << i)) return F("hudText(tex%d, %s, texsize[%d].xy)", i, uv.c_str(), i);
        if (k.text_stages & (16u << i))
            return F("hudSharp(tex%d, smp%d, %s, %s)", i, i, uv.c_str(), (k.text_stages & (4096u << i)) ? "2.0" : (k.text_stages & (256u << i)) ? "1.0" : "0.0");
        if (unsigned marker = t.flags >> kMarkerShift) return F("hudMarker(%s, %u)",uv.c_str(),marker);
        if (t.flags & kTexWide) return F("spreadtap(tex%d, smp%d, %s, spread[%d], %s)", i, i, uv.c_str(), i, Hooks().ReadScale(t).c_str());
        return F("tex%d.Sample(smp%d, %s)", i, i, uv.c_str());
    };
    auto cube = [&](const std::string& dir) {
        if ((k.env & kEnvStageMask) == uint32_t(i) + 1) return F("envpick(tex%d.Sample(smp%d, %s), %s)", i, i, dir.c_str(), dir.c_str());
        if (std::string b = EnvBlockSample(k, i, dir); !b.empty()) return b;
        std::string c = Hooks().Cube(t, i, dir);
        return c.empty() ? F("tex%d.Sample(smp%d, %s)", i, i, dir.c_str()) : c;
    };
    auto sample2 = [&](const std::string& uv) {
        if (t.kind == kTex2D) return tex2d(TexUv(t, i, uv));
        if (t.kind == kTexCube) return cube("float3(" + uv + ", 1)");
        if (t.kind == kTex3D) return F("tex%d.Sample(smp%d, float3(%s, 0))", i, i, uv.c_str());
        return std::string("float4(0,0,0,1)");
    };
    auto sample3 = [&](const std::string& uvw) {
        if (t.kind == kTex2D) return tex2d(TexUv(t, i, "(" + uvw + ").xy"));
        if (t.kind == kTexCube) return cube(uvw);
        if (t.kind == kTex3D) return F("tex%d.Sample(smp%d, %s)", i, i, uvw.c_str());
        return std::string("float4(0,0,0,1)");
    };
    auto depth = [&](const std::string& ref) {
        std::string uv = TexUv(t, i, F("%s.xy / %s.w", q, q));
        std::string rest = F(", %s, %d, i.pos.xy, texsize[%d].xy)", ref.c_str(), t.shadow, i);
        return put(F("shadow(tex%d, smp%d, ", i, i) + uv + rest);
    };
    std::string s;
    switch (mode) {
        // PS_TEXTUREMODES: 1 project2d, 2 project3d, 3 cubemap, 4 passthru, 5 clipplane, 6 and 7 bumpenvmap, 9 dot_st, 0xA dot_zw, 0xD dot_str_3d, 0xE dot_str_cube, 0xF dpndnt_ar, 0x10 dpndnt_gb, 0x11 dotproduct
        case 0: return put("float4(0,0,0,1)");
        case 1: return t.shadow ? depth("0") : put(sample2(F("%s.xy / %s.w", q, q)));
        case 2: return t.shadow ? depth(F("%s.z / %s.w", q, q)) : put(sample3(F("%s.xyz / %s.w", q, q)));
        case 3: return put(sample3(tc + ".xyz"));
        case 4: return put(tc);
        case 5:  // clip plane: a set compare_mode bit kills at >= 0, a clear one below 0
            s = put("0");
            for (int j = 0; j < 4; j++) s += F("if (%s.%c %s 0) discard;\n", q, "xyzw"[j], ((k.compare_mode >> (i * 4 + j)) & 1) ? ">=" : "<");
            return s;
        case 6:
        case 7:  // bump env map: signed du dv through the 2x2 matrix, 7 scales by luminance
            if (SignedBump(k, in) && ((k.tex_modes >> (in * 5)) & 0x1F) == 1)
                s = F("float2 duv%d = sbump(tex%u, smp%u, %s);\n", i, in, in, TexUv(k.tex[in], int(in), F("tc%u.xy / tc%u.w", in, in)).c_str());
            else
                s = F("float2 duv%d = sbyte(t%u.bgr, 0, 256, 127).xy;\n", i, in);
            s += put(sample2(F("%s.xy + float2(dot(bumpmat[%d].xz, duv%d), dot(bumpmat[%d].yw, duv%d))", q, i, i, i, i)));
            if (mode == 7) s += F("t%d *= bumplum[%d].x * t%u.r + bumplum[%d].y;\n", i, i, in, i);
            return s;
        case 9: return dp(i, i, dm, in) + put(sample2(F("float2(dp%d, dp%d)", i - 1, i)));
        case 0xA:
        case 0x11: return dp(i, i, dm, in) + put("0");
        case 0xB:  // reflect diffuse at stage 2: stage 3's product early for the normal
            s = dp(i, i, dm, in) + dp(i, i + 1, (k.dot_mapping >> 8) & 0xF, (k.input_texture >> 20) & 0xF);
            return s + put(sample3(F("float3(dp%d, dp%d, dp%dn)", i - 1, i, i)));
        case 0xC:  // reflect specular at stage 3: eye from the three w
            s = dp(i, i, dm, in);
            s += F("float3 nrm%d = float3(dp%d, dp%d, dp%d), eye%d = float3(tc%d.w, tc%d.w, tc%d.w);\n", i, i - 2, i - 1, i, i, i - 2,
                   i - 1, i);
            s += F("float3 refl%d = 2 * nrm%d * dot(nrm%d, eye%d) / dot(nrm%d, nrm%d) - eye%d;\n", i, i, i, i, i, i, i);
            return s + put(sample3(F("refl%d", i)));
        case 0xD:
        case 0xE: return dp(i, i, dm, in) + put(sample3(F("float3(dp%d, dp%d, dp%d)", i - 2, i - 1, i)));
        case 0xF: return put(sample2(F("t%u.ar", in)));
        case 0x10: return put(sample2(F("t%u.gb", in)));
        default: return put("0");
    }
}

const char* kPsSbyte = R"(
// unorm to byte b, less lo under 128 or hi from 128, over d
float3 sbyte(float3 u, float lo, float hi, float d) { float3 b = u * 255; return (b - (b >= 128 ? hi : lo)) / d; }
float4 signedbytes(float4 u) { float4 b = u * 255; return (b - (b >= 128 ? 256 : 0)) / 127; }
// du dv (blue, green) of a bump map with signed channels (D3DTSS_COLORSIGN): the console converts each texel to signed
// before it filters, so -1 and +1 neighbours blend to 0 instead of to the 128 wrap; bilinear over the base level
float2 sbump(Texture2D t, SamplerState s, float2 uv) {
    float w, h;
    t.GetDimensions(w, h);
    float2 f = frac(uv * float2(w, h) - 0.5);
    float4 b = signedbytes(t.GatherBlue(s, uv)), g = signedbytes(t.GatherGreen(s, uv));
    float2 top = lerp(float2(b.w, g.w), float2(b.z, g.z), f.x), bottom = lerp(float2(b.x, g.x), float2(b.y, g.y), f.x);
    return lerp(top, bottom, f.y);
}
)";
const char* kPsTail = R"(// a texel of a video frame, deinterlaced: a row that differs from both its neighbours the same way is a comb from
// the other field, and is blended with them; elsewhere the texel is left as it is
float4 vtexel(Texture2D t, int2 p, int2 hi) {
    float4 c = t.Load(int3(clamp(p, 0, hi), 0));
    float4 u = t.Load(int3(clamp(p - int2(0, 1), 0, hi), 0)), d = t.Load(int3(clamp(p + int2(0, 1), 0, hi), 0));
    float3 a = c.rgb - u.rgb, b = c.rgb - d.rgb;
    float comb = dot(a * b, float3(0.299, 0.587, 0.114));
    return comb > 0.001 ? (u + 2 * c + d) * 0.25 : c;
}
// upscale (kTexUpscale): Catmull-Rom bicubic over 4x4 texels, read directly so the stage's sampler does not matter
float4 upscale(Texture2D t, float2 uv, float2 size) {
    float2 sp = uv * size - 0.5, f = frac(sp);
    int2 b = int2(floor(sp)) - 1, hi = int2(size) - 1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    float wx[4] = {w0.x, w1.x, w2.x, w3.x}, wy[4] = {w0.y, w1.y, w2.y, w3.y};
    float4 c = 0;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) c += vtexel(t, b + int2(x, y), hi) * (wx[x] * wy[y]);
    return saturate(c);
}
float4 spreadtap(Texture2D t, SamplerState s, float2 uv, float4 w, float m) {
    float4 c = 0;
    int n = (int)w.z;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float4 v = t.SampleLevel(s, uv + w.xy * (float2(x, y) - (n - 1) * 0.5), 0);
            c += float4(saturate(v.rgb * m), v.a);
        }
    return c / (n * n);
}
void alphatest(inout float a, float coverage, float2 pixel) {
    int f = (int)misc.y;
    int v = (int)round(a * 255), r = (int)misc.x;
    // A subpixel lattice can average below the cutoff across an entire
    // mip. Preserve fractional coverage without filling transparent holes.
    if (coverage > 0 && v > 0) {
        float pattern = frac(52.9829189 * frac(dot(floor(pixel),float2(0.06711056,0.00583715))));
        float threshold = alpha_distance.z > 0 ? 1.0 : 1.0 + 253.0 * pattern;
        r = (int)round(lerp(float(r),threshold,coverage));
        // The threshold already accounts for opacity at subpixel scale.
        // Blending by the same alpha again exposes the sky colour under
        // the cage while its depth blocks the terrain drawn behind it.
        if (alpha_distance.w > 0) a = lerp(a, 1.0, coverage);
    }
    bool ok = f == 0 ? false : f == 1 ? v < r : f == 2 ? v == r : f == 3 ? v <= r : f == 4 ? v > r : f == 5 ? v != r : f == 6 ? v >= r : true;
    if (!ok) discard;
    // Leaf cards use binary visibility for every depth-writing sample.
    if (alpha_distance.w == 2.0) a = 1.0;
}
)";

std::string PsHelpers() { return kPsSbyte + Hooks().Shadow() + kPsTail; }

// PixelKey::env: the env stage's sample goes through envpick, which keeps its direction and texel and hands the
// combiners env_sel in its place; the info for gpu/env_reflect.cpp is packed by envoct and envpack
const char* kVolumeHlsl = R"(
// 3D particles (PixelKey::volume): the game's sprite replaced by an object of our own. Its card only says where
// (the quad, solved in the world from its texture coordinates: centre, size and plane), what colour and how faded,
// and the texture's kind (DrawConstants::pvol[6].w, [11]); its picture is not drawn. Smoke and fire are volumes
// marched along the view ray, lit by the sun through themselves or glowing by their heat; glows are balls of light
// gas with a halo; debris puffs are grainy dust; shockwaves are shells of hot gas in the card's plane; tracers
// are glowing filaments: all volumes. Every one shaped by world space noise, so no two look alike
float pvHash(float3 p) {
    p = frac(p * 0.3183099 + 0.1);
    p *= 17.0;
    return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
}
float pvNoise(float3 x) {
    float3 i = floor(x), f = frac(x);
    f = f * f * (3 - 2 * f);
    return lerp(lerp(lerp(pvHash(i), pvHash(i + float3(1, 0, 0)), f.x),
                     lerp(pvHash(i + float3(0, 1, 0)), pvHash(i + float3(1, 1, 0)), f.x), f.y),
                lerp(lerp(pvHash(i + float3(0, 0, 1)), pvHash(i + float3(1, 0, 1)), f.x),
                     lerp(pvHash(i + float3(0, 1, 1)), pvHash(i + float3(1, 1, 1)), f.x), f.y), f.z);
}
// octaves faded out once a pixel spans their cells
float pvFbm(float3 p, float px, int octaves) {
    float s = 0, a = 0.5, w = 0;
    [loop] for (int o = 0; o < octaves; o++) {
        s += a * lerp(0.5, pvNoise(p), saturate(2 - px * 3));
        w += a;
        p = p * 2.03 + float3(17.1, 3.7, 9.2);
        px *= 2.03;
        a *= 0.5;
    }
    return s / w;
}
// a scattering puff's light brought into the frame's range by its brightest channel, its hue kept: clipped channel
// by channel, a puff lit toward the low sun went from orange to yellow, green and white across it (rainbow rings)
float3 pvFit(float3 c) {
    c = max(c, 0);
    float m = max(c.r, max(c.g, c.b));
    return m > 0.7 ? c * ((0.7 + 0.3 * (1 - exp(-(m - 0.7) / 0.3))) / m) : c;
}
float3 pvFire(float heat) {
    float3 c = lerp(float3(0.30, 0.03, 0.00), float3(1.00, 0.32, 0.04), smoothstep(0.00, 0.45, heat));
    c = lerp(c, float3(1.00, 0.78, 0.36), smoothstep(0.40, 0.80, heat));
    return lerp(c, float3(1.00, 0.97, 0.88), smoothstep(0.80, 1.20, heat));
}
float3 pvRotate(float3 p, float a, float b) {
    float ca = cos(a), sa = sin(a), cb = cos(b), sb = sin(b);
    p.xz = float2(p.x * ca - p.z * sa, p.x * sa + p.z * ca);
    p.xy = float2(p.x * cb - p.y * sb, p.x * sb + p.y * cb);
    return p;
}
// the light at a point: ambient, and the sun reaching it (trans), normalized to the scene's brightness
float3 pvLight(float trans, float ambk) {
    float3 sunc = pvol[9].rgb, amb = pvol[10].rgb;
    float norm = max(dot(amb + sunc * 0.8, float3(0.299, 0.587, 0.114)), 0.05);
    return (amb * ambk + sunc * trans) / norm;
}
// collisions: how far a world point is behind the scene's surface along its own line of sight (the ground, a rock, a
// wall, a plane, as the depth buffer has them), negative in front of it; -1e9 off screen, in front of the sky or
// with no depth. surf: where that line of sight meets the surface
float pvBehind(float3 q, float3 eye, out float3 surf) {
    surf = q;
#ifdef PV_DEPTH
    if (pvol[16].w < 0.5) return -1e9;
    float4 h = float4(q, 1);
    float4 cl = float4(dot(pvol[12], h), dot(pvol[13], h), dot(pvol[14], h), dot(pvol[15], h));
    if (cl.w <= 1e-4) return -1e9;
    float2 ndc = cl.xy / cl.w;
    if (any(abs(ndc) > 1)) return -1e9;
    float2 px = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) / pvol[7].xy;
    float sd = soft_depth.Load(int3(px, 0));
    if (sd <= 0) return -1e9;
    float3 dq = q - eye;
    float dist = length(dq);
    float sdist;
    if (zparams.x != 0) {
        sdist = dist * (zparams.x * zparams.y / max(sd + zparams.x, 1e-12)) / cl.w;   // a w buffer: by view depth
    } else {
        float4 hs = float4(ndc, 1 - sd, 1);
        float4 ws = float4(dot(pvol[0], hs), dot(pvol[1], hs), dot(pvol[2], hs), dot(pvol[3], hs));
        sdist = distance(ws.xyz / (abs(ws.w) > 1e-8 ? ws.w : 1e-8), eye);
    }
    surf = eye + dq * (sdist / max(dist, 1e-5));
    return dist - sdist;
#else
    return -1e9;
#endif
}
// the distance between a ray (o, unit d) and the segment a-b, and how far along the ray it is closest
float2 pvSeg(float3 o, float3 d, float3 a, float3 b) {
    float3 u = b - a, w = o - a;
    float bu = dot(d, u), cu = dot(u, u), dw = dot(d, w), uw = dot(u, w);
    float den = max(cu - bu * bu, 1e-8);
    float s = saturate((uw - bu * dw) / den);
    float3 q = a + u * s;
    float tr = max(dot(q - o, d), 0);
    return float2(length(o + d * tr - q), tr);
}
float pvBox(float3 q, float3 b) {
    float3 e = abs(q) - b;
    return length(max(e, 0)) + min(max(e.x, max(e.y, e.z)), 0);
}
float3 pvHash3(float n) {
    return float3(pvHash(float3(n, 1.7, 3.1)), pvHash(float3(5.3, n, 7.9)), pvHash(float3(2.2, 9.4, n)));
}
// debris (mode 9): one to six solid pieces tumbling in the card's place; sub: 0 rock, 1 dirt clods, 2 wood
// splinters, 3 a shell casing, 4 glass shards, 5 water drops. The distance to the nearest, its index in id
static int pv_count;
static float pv_sub, pv_seed, pv_t, pv_R;
static float3 pv_C;
static float3 pv_at[6];    // each piece's centre, after its collision with the scene
static float pv_rest[6];   // 1 a piece come to rest on a surface (it stops tumbling)
void pvPlace(float3 eye) {
    [loop] for (int i = 0; i < pv_count; i++) {
        float3 h = pvHash3(pv_seed * 31 + i * 7.13);
        float r = pv_R * (pv_count == 1 ? 0.55 : (i == 0 ? 0.42 : 0.2 + 0.16 * h.x));
        float3 off = pv_count == 1 ? 0 : (h * 2 - 1) * pv_R;
        float lo = length(off), room = max(pv_R - r * 1.4, 0);
        off = lo > room ? off * room / max(lo, 1e-5) : off;
        if (i == 0 && pv_count > 1) off *= 0.3;
        float3 c = pv_C + off;
        // a piece inside the ground, a rock or a plane (behind its surface by less than the effect's size) is
        // pushed back out onto it and lies there, instead of sinking through
        float3 surf;
        float b = pvBehind(c, pvol[4].xyz, surf);
        pv_rest[i] = 0;
        if (b > -r && b < pv_R * 2) {
            c = surf - normalize(surf - pvol[4].xyz + 1e-6) * r * 0.9;
            pv_rest[i] = 1;
        }
        pv_at[i] = c;
    }
}
float pvPiece(float3 S, int i, out float3 q, out float r) {
    float3 h = pvHash3(pv_seed * 31 + i * 7.13);
    r = pv_R * (pv_count == 1 ? 0.55 : (i == 0 ? 0.42 : 0.2 + 0.16 * h.x));
    float3 lp = S - pv_at[i];
    // tumbling, each at its own rate about its own axes, until it lands (water drops do not tumble)
    float spin = pv_sub > 4.5 ? 0 : (1.5 + 3 * h.y) * (h.z > 0.5 ? 1 : -1) * (1 - pv_rest[i]);
    float tt = pv_rest[i] > 0.5 ? h.z * 40 : pv_t;
    q = pv_sub > 4.5 ? lp : pvRotate(lp, tt * spin + h.x * 6.28, tt * spin * 0.7 + h.y * 6.28);
    float d;
    float nz = pvNoise(q / r * 2.3 + i * 11.7 + pv_seed * 5) - 0.5;
    if (pv_sub < 0.5) {
        // a rock: a broken, faceted chunk
        float3 sh = float3(0.85, 0.62, 0.72) * (0.85 + 0.3 * h);
        d = max(pvBox(q, r * sh), (abs(q.x) + abs(q.y) + abs(q.z) - r * 1.25) * 0.57735) + r * 0.16 * nz;
    } else if (pv_sub < 1.5) {
        d = length(q) - r * 0.8 + r * 0.38 * nz;       // a clod of earth
    } else if (pv_sub < 2.5) {
        d = pvBox(q, r * float3(1.5, 0.2, 0.32)) + r * 0.05 * nz;   // a wood splinter
    } else if (pv_sub < 3.5) {
        d = max(length(q.yz) - r * 0.36, abs(q.x) - r * 1.3) - r * 0.03;   // a shell casing
    } else if (pv_sub < 4.5) {
        d = max(pvBox(q, r * float3(1, 0.035, 0.8)), dot(q, normalize(float3(1, 0, 1.3))) - r * 0.25);   // glass
    } else {
        d = length(q * float3(1, 0.8, 1)) * 0.95 - r * 0.55;   // a falling drop of water, drawn out
    }
    return d;
}
float pvPieces(float3 S, out int id) {
    float best = 1e9;
    id = 0;
    [loop] for (int i = 0; i < pv_count; i++) {
        float3 q;
        float r;
        float d = pvPiece(S, i, q, r);
        if (d < best) best = d, id = i;
    }
    return best;
}
float4 pvObjects(float3 eye, float3 rd, float3 C, float R, float scene, float seed, float t, float fpx, float sub,
                 float3 tint, float3 L) {
    pv_sub = sub, pv_seed = seed, pv_t = t, pv_R = R, pv_C = C;
    pv_count = sub < 0.5 ? 3 : sub < 1.5 ? 6 : sub < 2.5 ? 3 : sub < 3.5 ? 1 : sub < 4.5 ? 5 : 6;
    pvPlace(eye);
    float3 oc = eye - C;
    float b = dot(oc, rd), hh = b * b - (dot(oc, oc) - R * R);
    if (hh <= 0) return 0;
    float sq = sqrt(hh);
    // the pieces may lie a little outside the bounds once pushed out of a surface; the scene's surface still ends
    // the ray
    float t0 = max(-b - sq * 1.3, 0.05), t1 = min(-b + sq * 1.3, scene);
    if (t1 <= t0) return 0;
    float tt = t0, dmin = 1e9, tmin = t0;
    int id = 0;
    bool hit = false;
    [loop] for (int k = 0; k < 40; k++) {
        int j;
        float d = pvPieces(eye + rd * tt, j);
        if (d < dmin) dmin = d, tmin = tt, id = j;
        if (d < max(fpx * 0.35, R * 0.002)) { hit = true; break; }
        tt += max(d * 0.8, fpx * 0.25);
        if (tt > t1) break;
    }
    // antialiased silhouette: a near miss within a pixel covers part of it
    float cover = hit ? 1 : saturate(1 - dmin / max(fpx, 1e-4));
    if (cover <= 0) return 0;
    float3 S = eye + rd * tmin;
    float e = max(fpx * 0.5, R * 0.004);
    float3 q;
    float r;
    float3 n = normalize(float3(1, -1, -1) * pvPiece(S + float3(e, -e, -e), id, q, r) +
                         float3(-1, -1, 1) * pvPiece(S + float3(-e, -e, e), id, q, r) +
                         float3(-1, 1, -1) * pvPiece(S + float3(-e, e, -e), id, q, r) +
                         float3(1, 1, 1) * pvPiece(S + float3(e, e, e), id, q, r) + 1e-9);
    pvPiece(S, id, q, r);
    float3 h = pvHash3(seed * 31 + id * 7.13);
    float grain = pvNoise(q / r * 6 + id * 3.1);
    float3 albedo;
    if (sub < 0.5) albedo = tint * (0.7 + 0.25 * h.x) * (0.75 + 0.5 * grain);
    else if (sub < 1.5) albedo = tint * (0.6 + 0.3 * h.x) * (0.7 + 0.5 * grain);
    else if (sub < 2.5) albedo = tint * (0.75 + 0.2 * h.x) * (0.82 + 0.18 * sin(q.x / r * 26 + grain * 5));
    else if (sub < 3.5) albedo = float3(0.80, 0.58, 0.24) * (0.9 + 0.1 * grain);
    else if (sub < 4.5) albedo = lerp(tint, float3(0.75, 0.88, 0.86), 0.6);
    else albedo = lerp(tint, float3(0.70, 0.80, 0.90), 0.5);
    float3 sunc = pvol[9].rgb, amb = pvol[10].rgb;
    float norm = max(dot(amb + sunc * 0.8, float3(0.299, 0.587, 0.114)), 0.05);
    float ao = saturate(0.55 + 0.45 * dot(n, normalize(S - C + 1e-6)));
    float diff = saturate(dot(n, L));
    float3 lit = (amb * (0.6 + 0.4 * n.y) * ao + sunc * diff) / norm;
    float3 hv = normalize(L - rd);
    float fres = 0.04 + 0.96 * pow(1 - saturate(dot(n, -rd)), 5);
    float3 col;
    if (sub > 2.5) {
        // metal, glass and water: a sharp highlight from the sun, the sky in the edges
        float gloss = sub < 3.5 ? 40 : 160;
        float3 spec = sunc / norm * pow(saturate(dot(n, hv)), gloss) * (sub < 3.5 ? 2.5 : 6);
        float3 sky = amb / norm * (0.6 + 0.4 * n.y);
        if (sub < 3.5) col = albedo * lit * 0.8 + spec * albedo + sky * albedo * 0.3;
        else {
            col = albedo * lit * 0.45 + spec + sky * fres;
            cover *= saturate(0.28 + 0.7 * fres + dot(spec, 0.33));
        }
    } else {
        float rough = pow(saturate(dot(n, hv)), 12) * 0.08;
        col = albedo * lit + sunc / norm * rough;
    }
    return float4(col, cover);
}
// lights (6), sparks (7), electric arcs (8) and light shafts (10): their light, unpremultiplied for a blended draw
// as the volumes' (rgb, cover). card: the game's own picture, its background taken out
float4 pvGlow(float mode, float3 eye, float3 rd, float3 P, float3 C, float R, float3 Tu, float3 Tv, float scene,
              float seed, float t, float fpx, float3 tint, float warm, float4 card, float4 d0, bool additive) {
    float3 toC = C - eye;
    float tc = dot(toC, rd);
    float3 cp = eye + rd * tc;
    float d = length(cp - C) / R;
    float vis = saturate((scene - tc) / max(R * 0.5, 1e-3) + 0.5);   // its middle behind a wall: hidden
    float3 light = 0;
    float cover = 0;
    float flick = 0.88 + 0.24 * pvNoise(float3(seed * 13, t * 9, 0.5));
    if (mode < 6.5) {
        // a light: a small white hot core, a glow round it falling off as light does, a faint shimmer of the
        // air in it and a faint star glint along the card's axes
        float core = exp(-pow(d / 0.07, 2));
        float hz = pvFbm(float3((cp - C) / (R * 0.35) + seed * 13 + float3(0, -t * 0.4, 0)), fpx / (R * 0.35), 2);
        float halo = 0.45 / (1 + pow(d / 0.11, 2)) * (1 - smoothstep(0.5, 1, d)) * (0.75 + 0.5 * hz);
        float2 g = float2(dot(cp - C, normalize(Tu + 1e-9)), dot(cp - C, normalize(Tv + 1e-9))) / R;
        float glint = (exp(-abs(g.y) / 0.012) * saturate(1 - abs(g.x) * 1.3) +
                       exp(-abs(g.x) / 0.012) * saturate(1 - abs(g.y) * 1.3)) * 0.1;
        light = (lerp(tint, 1, 0.7) * core * 2.4 + tint * (halo + glint)) * vis * flick;
        cover = saturate(core + halo * 1.6 + glint) * vis;
        // inside the sprite's own glow: its picture fades to nothing before the quad's edge, so must the light
        // (a quad drawn from part of its texture would otherwise show its square)
        float vb = max(d0.r, max(d0.g, d0.b));
        float m = saturate(additive ? max(card.r, max(card.g, card.b)) / max(vb, 0.05) : card.a / max(d0.a, 0.05));
        float env = smoothstep(0.0, 0.3, m) * saturate(1.15 - d);
        light *= env;
        cover *= env;
    } else if (mode < 7.5) {
        // sparks: hot embers flung out of the middle, falling, cooling from white to deep orange, each a short
        // streak of its motion, and the flash where they came from
        bool hot = tint.r > tint.b * 1.25 || warm > 0.5;
        [loop] for (int i = 0; i < 12; i++) {
            float3 h = pvHash3(seed * 17 + i * 3.71);
            float life = 0.35 + 0.6 * h.z;
            float ph = frac(t / life + pvHash(float3(i * 3.3, seed, 1.1)));
            float3 dir = normalize(h * 2 - 1 + float3(0, 0.4, 0));
            float3 v = dir * R * (0.7 + 0.6 * h.x) / life;
            float3 g = float3(0, -1.6 * R / (life * life), 0);
            float s = ph * life;
            // flown in steps: gravity, the wind carrying it (light embers more), and a bounce off whatever it
            // hits (the ground, a rock, a wall, a plane), losing most of its speed
            float3 p1 = C, vv = v;
            float3 wv = pvol[16].xyz * (0.5 + 0.5 * h.y);
            float sdt = s / 4;
            [loop] for (int j = 0; j < 4; j++) {
                float3 pn = p1 + (vv + wv) * sdt + 0.5 * g * sdt * sdt;
                float3 vn = vv + g * sdt;
                float3 surf;
                float bh = pvBehind(pn, eye, surf);
                if (bh > 0 && bh < R) {
                    vn = float3(vn.x * 0.55, abs(vn.y) * 0.35 + 0.1 * length(vn), vn.z * 0.55);
                    pn = p1;
                }
                p1 = pn;
                vv = vn;
            }
            float3 p0 = p1 - (vv + wv) * 0.045;
            float2 sd = pvSeg(eye, rd, p0, p1);
            float w = max(R * 0.016, fpx * 0.7);
            float e = exp(-pow(sd.x / w, 2)) * (sd.y < scene ? 1 : 0) * (1 - ph) * (R * 0.016 / w + 0.3) *
                      (1 - smoothstep(0.85, 1.0, length(p1 - C) / R));   // the card's edge
            float3 c = hot ? pvFire(1.25 - ph * 1.1) : lerp(float3(1, 1, 1), tint, ph);
            light += c * e * 2.2;
        }
        float flash = exp(-pow(d / 0.12, 2)) * 0.5 * flick * vis;
        light += (hot ? pvFire(1.1) : tint) * flash;
        cover = saturate(max(light.r, max(light.g, light.b)));
    } else {
        // the card's own shape (the bolt's path, the shaft's cone): how strongly each pixel is in it
        float vb = max(d0.r, max(d0.g, d0.b));
        float m = additive ? max(card.r, max(card.g, card.b)) / max(vb, 0.05) : card.a / max(d0.a, 0.05);
        m = saturate(m);
        if (mode < 8.5) {
            // an electric arc: a white hot crackling core in its own colour's glow, flickering on and off
            float crack = 0.5 + 1.0 * pvNoise(P / max(R * 0.08, fpx) + float3(0, t * 37, seed * 9));
            float on = 0.35 + 0.65 * step(0.32, pvNoise(float3(seed * 31, t * 21, 1.7)));
            float core = smoothstep(0.45, 0.85, m);
            float3 arc = lerp(tint, float3(0.6, 0.75, 1.0), 0.35);
            light = (core * 2.6 + arc * m * m * 1.3) * crack * on;
            cover = saturate(core + m * m) * on;
        } else {
            // a light shaft: the light scattered by the air in it, dust drifting through and catching it
            float cell = max(R * 0.22, fpx * 3);
            float3 sp = P / cell + seed * 7 + float3(0, -t * 0.05, t * 0.03);
            float n = pvFbm(sp, fpx / cell, 3);
            float mcell = max(R * 0.012, fpx * 1.5);
            float mo = pvNoise(P / mcell + float3(t * 0.15, -t * 0.25, 0));
            float mote = smoothstep(0.88, 0.97, mo) * saturate(R * 0.012 / max(fpx, 1e-4));
            light = tint * m * (0.5 + 0.9 * n + 1.8 * mote);
            cover = saturate(m * (0.6 + 0.6 * n));
        }
    }
    return additive ? float4(light, cover) : float4(light / max(cover, 1e-3), cover);
}
// ---- the clouds of smoke, mist and dust: the sky's cloud model (modern_sky.cpp, MarchClouds) made small ----
// Each puff a cluster of billows (their number, sizes, spread and stretch its own), its shape a Perlin-Worley
// noise eroding them, lit as the sky's clouds are: the light's depth toward the sun through it, multiple scattering
// as octaves (each weaker, deeper, less forward) with a forward lobe and silver lining and a weak back lobe, Beer-Powder
// darkening the crevices facing the sun, and the open sky above lighting its top, its core and underside deep.
float3 pvHash33(float3 p) {
    p = frac(p * float3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yxz + 33.33);
    return frac((p.xxy + p.yxx) * p.zyx);
}
// cellular (Worley) noise, 1 at a cell's point, 0 between cells
float pvWorley(float3 p) {
    float3 i = floor(p), f = frac(p);
    float d = 1;
    [unroll] for (int z = -1; z <= 1; z++)
        [unroll] for (int y = -1; y <= 1; y++)
            [unroll] for (int x = -1; x <= 1; x++) {
                float3 o = float3(x, y, z);
                d = min(d, length(o + pvHash33(i + o) - f));
            }
    return 1 - saturate(d);
}
struct PvCloud {
    float3 c[5];
    float r[5];
    float3 squash;
    int n;
    float cell, dens, ext;
};
PvCloud pvCloudMake(float3 C, float R, float seed, float kind) {
    // kind 0 smoke, 1 mist (low, wide, thin), 2 dust (dense, lumpy)
    PvCloud k;
    // smooth in seed (sines, not a hash): the seed follows the puff's place, so its look changes only as it moves
    float3 h0 = 0.5 + 0.5 * sin(seed * float3(23.1, 31.7, 17.3) + float3(0.4, 1.9, 3.1));
    k.n = kind > 0.5 && kind < 1.5 ? 5 : 3 + (int)(h0.x * 2.99);
    k.squash = kind > 0.5 && kind < 1.5 ? float3(1, 2.2 + h0.y, 1) : float3(1, 1 + 0.35 * (h0.y - 0.5), 1);
    float spread = kind > 0.5 && kind < 1.5 ? 0.58 : 0.42;
    [unroll] for (int i = 0; i < 5; i++) {
        float3 h = 0.5 + 0.5 * sin(seed * float3(19.3, 27.1, 13.7) + float3(i * 2.39, i * 4.11 + 1.3, i * 1.77 + 2.6));
        float3 d = h * 2 - 1;
        d.y *= kind > 0.5 && kind < 1.5 ? 0.25 : 0.7;
        k.c[i] = C + d * R * spread * (i == 0 ? 0.15 : 1.0);
        k.r[i] = R * (i == 0 ? 0.52 : 0.28 + 0.22 * h.z) * (kind > 0.5 && kind < 1.5 ? 0.9 : 1.0);
    }
    k.cell = R * (kind > 1.5 ? 0.35 : 0.55);
    k.dens = kind > 0.5 && kind < 1.5 ? 0.55 : (kind > 1.5 ? 1.2 : 1.0);
    k.ext = (kind > 0.5 && kind < 1.5 ? 2.2 : (kind > 1.5 ? 6.0 : 4.5)) / R;
    return k;
}
// the billows' union, 0 outside to 1 at a billow's middle
float pvCloudShape(PvCloud k, float3 p) {
    float s = 0;
    [unroll] for (int i = 0; i < 5; i++) {
        if (i >= k.n) break;
        float3 v = (p - k.c[i]) * k.squash;
        s = max(s, 1 - length(v) / k.r[i]);
    }
    return s;
}
float pvRemap(float v, float a, float b, float c, float d) { return c + (saturate((v - a) / max(b - a, 1e-4)) * (d - c)); }
float pvCloudDensity(PvCloud k, float3 p, float3 drift, float px, bool full) {
    float shape = pvCloudShape(k, p);
    if (shape <= -0.15) return 0;
    // about the puff's own middle: at the world's own places (thousands of units out) the hash lost its precision
    float3 q = (p - k.c[0]) / k.cell + drift;
    float pn = pvFbm(q, px / k.cell, full ? 3 : 1);
    // Perlin-Worley: the soft noise pushed into billows by the cells
    // the cells faded to their mean once a pixel spans a good part of one, as pvFbm fades its octaves: left in,
    // they aliased into a mesh of dots on every small or far puff (DLSS's jitter making it shimmer), the sun's and
    // the sky's light unevenly mixed in it showing as coloured fringes
    float cpx = px / k.cell;
    float pw = pn;
    if (full) pw = pvRemap(pn, 0.0, 1.0, lerp(0.45, pvWorley(q * 1.3), saturate(1.5 - cpx * 1.3 * 2.5)) * 0.55, 1.0);
    float base = pvRemap(saturate(shape * 1.6 + 0.12), 1 - pw, 1, 0, 1);
    if (!full || base <= 0) return base * k.dens;
    // the edges worn by a finer cellular octave (wisps where it is thin)
    float det = lerp(0.45, pvWorley(q * 3.1 + drift * 0.7), saturate(1.5 - cpx * 3.1 * 2.5));
    return saturate(pvRemap(base, det * 0.35, 1, 0, 1)) * k.dens;
}
float pvHG(float c, float g) { return (1 - g * g) / (12.566371 * pow(max(1 + g * g - 2 * g * c, 1e-4), 1.5)); }
// in-scattered light (premultiplied by cover) and the cover along the ray from t0 to t1
float4 pvCloudMarch(PvCloud k, float3 eye, float3 rd, float t0, float t1, float3 drift, float fpx, float3 L, float3 albedo,
                    float strength, float R) {
    float3 sunc = pvol[9].rgb, amb = pvol[10].rgb;
    float norm = max(dot(amb + sunc * 0.8, float3(0.299, 0.587, 0.114)), 0.05);
    int steps = (int)clamp(6 + 18 * strength * saturate(R / max(fpx * 6, 1e-3)), 5, 24);
    float dt = (t1 - t0) / steps;
    float cosang = dot(rd, L);
    float3 acc = 0;
    float T = 1;
    float ls = R * 0.22;   // the light's steps toward the sun
    [loop] for (int i = 0; i < steps; i++) {
        float3 p = eye + rd * (t0 + (i + 0.5) * dt);
        float c = pvCloudDensity(k, p, drift, fpx, true);
        if (c <= 0.002) continue;
        float od = 0;
        [unroll] for (int j = 0; j < 3; j++) od += pvCloudDensity(k, p + L * ls * (j + 0.6), drift, fpx, false) * ls;
        od *= k.ext;
        float ms = 0, oa = 1, ob = 1, oc = 1;
        [unroll] for (int o = 0; o < 3; o++) {
            float ph = min(max(pvHG(cosang, 0.6 * oc), 0.6 * pvHG(cosang, 0.74 * oc)) * 12.566371, 2.5) +
                       0.25 * pvHG(cosang, -0.3) * 12.566371;
            ms += oa * exp(-od * ob) * ph;
            oa *= 0.5;
            ob *= 0.35;
            oc *= 0.5;
        }
        float powder = lerp(1.0, saturate(1.0 - exp(-od * 2.0)) * 2.0, 0.5 * saturate(1.0 - cosang));
        // the open sky above: dimmed by the cloud over the point, so tops glow and the underside goes deep
        float above = pvCloudDensity(k, p + float3(0, R * 0.35, 0), drift, fpx, false);
        float open = pow(saturate(1.0 - above * 1.4), 0.5);
        float hf = saturate(0.5 + dot(p - k.c[0], float3(0, 1, 0)) / R);
        float3 light = sunc * ms * powder * 0.55 + amb * (lerp(0.45, 1.1, hf) * open + 0.25);
        float a = 1 - exp(-c * k.ext * dt);
        acc += T * a * light / norm * albedo;
        T *= 1 - a;
        if (T < 0.01) break;
    }
    return float4(acc, 1 - T);
}
float4 ParticleVolume(float4 outc, float4 pos, float4 d0, float2 uv, float scene_w, uint prim) {
    float strength = saturate(pvol[5].w);
    // the pixel in the world: inverse(View x Projection) at the forward depth 1 - pos.z, taken as its far plane
    // point less pos.z times the depth column, the same sum without 1 - pos.z: for a far card pos.z (reversed) is
    // tiny and 1 - pos.z rounded to a few steps of float, so the place jumped from pixel to pixel and each 2 x 2
    // block solved the puff a different middle, size and plane (a mesh of dots, the puffs' shading thrown off)
    float4 h1 = float4(pos.x * pvol[7].x * 2 - 1, 1 - pos.y * pvol[7].y * 2, 1, 1);
    float4 far1 = float4(dot(pvol[0], h1), dot(pvol[1], h1), dot(pvol[2], h1), dot(pvol[3], h1));
    float4 wp = far1 - pos.z * float4(pvol[0].z, pvol[1].z, pvol[2].z, pvol[3].z);
    float3 P = wp.xyz / (abs(wp.w) > 1e-12 ? wp.w : 1e-12);
    float3 dx = ddx(P), dy = ddy(P);
    float2 du = ddx(uv), dv = ddy(uv);
    float fpx = min(max(length(dx), length(dy)), 1e4);   // world units a pixel
    float3 eye = pvol[4].xyz;
    float dist = distance(P, eye);
    bool additive = pvol[6].z > 1.5;
    bool one = pvol[7].w > 0.5;        // drawn with a source factor of one (premultiplied, or plain additive)
    float mode = pvol[6].w;
    float warm = pvol[7].z;
    float t = pvol[4].w;
    float3 wind = pvol[5].xyz;
    float3 L = pvol[8].w > 0 ? pvol[8].xyz : float3(0, 1, 0);
    // the card's background taken out (mode 3 keeps the card)
    float vcol = additive ? max(d0.r, max(d0.g, d0.b)) : d0.a;
    vcol = vcol > 0.004 ? vcol : 1;
    float fl = saturate((additive ? pvol[6].x : pvol[6].y) * vcol);
    float dens0 = additive ? max(outc.r, max(outc.g, outc.b)) : outc.a;
    float keep = dens0 > 1e-4 ? saturate((dens0 - fl) / max(1 - fl, 1e-3)) / dens0 : 0;
    float4 card = outc;
    if (additive) card.rgb *= keep;
    else card.a *= keep;
    // the quad in the world: P = C + Tu (u - uc) + Tv (v - vc)
    float det = du.x * dv.y - du.y * dv.x;
    bool solved = abs(det) > 1e-14;
    det = solved ? det : 1;
    float3 Tu = (dx * dv.y - dy * du.y) / det, Tv = (dy * du.x - dx * dv.x) / det;
    bool inside = all(uv > -0.02) && all(uv < 1.02);
    float2 uc = inside ? float2(0.5, 0.5) : floor(uv) + 0.5;
    float3 C = P + Tu * (uc.x - uv.x) + Tv * (uc.y - uv.y);
    float lu = length(Tu), lv = length(Tv);
    float R = 0.5 * min(lu, lv);
    bool valid = solved && R > 1e-3 && R < 5000 && all(isfinite(C)) && dist < 20000 && fpx < 1e4;
    float near_fx = 1 - smoothstep(8000, 16000, dist);
    if (!valid || (mode > 2.5 && mode < 3.5)) return valid ? lerp(outc, card, near_fx) : outc;
    // the object's colour: the picture's bright colour times the vertex colour, its fade the vertex alpha
    float3 tint = pvol[11].rgb * (d0.a > 0 || any(d0.rgb > 0) ? d0.rgb : 1);
    float fade = additive && !one ? d0.a : (additive ? 1 : d0.a * pvol[11].w);
    float3 rd = normalize(P - eye);
    float scene = scene_w < 1e8 ? scene_w * dist / max(pos.w, 1e-4) : 1e9;   // along the ray to what is behind
    // each particle its own look, kept as it moves: its quad's place in the draw (two triangles a quad)
    float seed = pvHash(float3((prim >> 1) * 1.37 + 0.5, 5.1, 2.3));
    float4 res = 0;   // rgb the light (or colour) and a the cover, unpremultiplied for a blended draw
    // every kind a volume marched front to back through its bounds: smoke and dust scatter the sun and sky (a
    // shadow ray through themselves a step), fire, glows, shockwaves and tracers emit light by their heat
    float3 N = normalize(cross(Tu, Tv) + 1e-9);
    float3 ax = normalize((lu > lv ? Tu : Tv) + 1e-9);
    float half = 0.5 * max(lu, lv);
    float Rb = mode > 4.5 ? half : R;           // the bounds: a tracer's reach along its length
    float3 oc = eye - C;
    float b = dot(oc, rd), cc = dot(oc, oc) - Rb * Rb, hh = b * b - cc;
    if (mode > 8.5 && mode < 9.5) {
        res = pvObjects(eye, rd, C, R, scene, seed, t, fpx, pvol[5].y, tint, L);
    } else if (mode > 5.5) {
        res = pvGlow(mode, eye, rd, P, C, R, Tu, Tv, scene, seed, t, fpx, tint, warm, card, d0, additive);
    } else if (hh > 0) {
        float sq = sqrt(hh);
        float t0 = max(-b - sq, 0.05), t1 = min(-b + sq, scene);
        bool emissive = (mode > 0.5 && mode < 1.5) || mode > 3.5 || (warm > 0.5 && mode < 0.5);
        if (t1 > t0 && !emissive && mode < 2.5) {
            // smoke, mist and dust: the sky's clouds made small (pvCloudMarch); its albedo the picture's colour,
            // lifted toward white (the sprite's colour has the game's lighting in it already)
            float kind = mode > 1.5 ? 2 : (pvol[5].y > 0.5 ? 1 : 0);
            // its own look from where it is (a smooth field), not from its triangle's index: the game sorts its
            // particles anew each frame, and a look by index jumped from puff to puff (flicker)
            float cseed = pvNoise(C / max(R * 3.0, 1e-3) + 0.37) * 3.0;
            PvCloud k = pvCloudMake(C, R, cseed, kind);
            // its shape churning slowly as it goes (the sprite itself carries it with the wind); mist slowest
            float churn = kind > 0.5 && kind < 1.5 ? 0.015 : 0.06;
            float3 drift = cseed * 5.7 + float3(0.3, -1.0, 0.6) * t * churn;
            float3 albedo = lerp(float3(1, 1, 1), tint / max(max(tint.r, max(tint.g, tint.b)), 0.05), kind > 1.5 ? 0.7 : 0.35);
            albedo *= kind > 1.5 ? 0.75 : (kind > 0.5 ? 1.0 : 0.85);
            float4 cl = pvCloudMarch(k, eye, rd, t0, t1, drift, fpx, L, albedo, strength, R);
            res = float4(pvFit(cl.rgb / max(cl.a, 1e-3)), cl.a);
        } else if (t1 > t0) {
            float cell = max(R * (mode > 1.5 && mode < 2.5 ? 0.3 : 0.6), fpx * 3);
            // mist (cloud puffs): thin, soft and lit through, not a smoke puff's torn, self-shadowed body
            bool mist = mode < 0.5 && pvol[5].y > 0.5 && !emissive;
            // more steps the more of the screen it covers; each at its step's middle, the same for every pixel:
            // a jitter per pixel (with nothing to average it over frames) shows as grain
            int steps = (int)clamp(5 + 15 * strength * saturate(Rb / max(fpx * 8, 1e-3)), 4, 20);
            float dt = (t1 - t0) / steps;
            float jit = 0.5;
            float sigma = (emissive ? 1.2 : (mist ? 1.3 : 3.6)) / R;
            // the sun through it: scattered forward (Henyey-Greenstein, toward the camera when it is behind)
            float cth = dot(rd, L), gg = mist ? 0.55 : 0.35;
            float phase = min(lerp(1, (1 - gg * gg) / pow(max(1 + gg * gg - 2 * gg * cth, 1e-3), 1.5), 0.5), 3);
            float rise = mode > 1.5 && mode < 2.5 ? 0.05 : 0.18 + 1.3 * warm;
            float flick = 0.85 + 0.3 * pvNoise(float3(C.xz * 0.07, t * 7 + seed * 9));
            float T = 1;
            float3 col = 0;
            // the wind leans the puff over downwind (a third of its size at most), its top more than its base
            float3 wl = pvol[16].xyz * 0.05;
            float wlen = length(wl);
            wl = wlen > R * 0.3 ? wl * (R * 0.3 / wlen) : wl;
            [loop] for (int k = 0; k < steps; ++k) {
                float3 S = eye + rd * (t0 + (k + jit) * dt);
                float3 l = (S - C - wl * saturate(0.5 + (S.y - C.y) / R)) / R;
                float r2 = dot(l, l);
                float3 nq = (S - C - wind * 0.6) / cell + seed * 17 - float3(0, t * rise, 0);
                float n = pvFbm(nq, fpx / cell, 3);
                float dens = 0, emit = 0;
                if (mist) {
                    // mist: a soft body, thickest in the middle, gently uneven
                    dens = pow(saturate((1 - r2) * (0.75 + 0.5 * n)), 1.6);
                } else if (mode < 0.5) {
                    // smoke or fire: a billowing puff, denser in the middle, its surface torn by the noise
                    dens = saturate((1 - r2) * 1.6 * (0.25 + 1.2 * n) - 0.35);
                    emit = warm > 0.5 ? saturate(dens * 1.5 * (1.2 - 0.6 * sqrt(r2)) + 0.25 * (n - 0.5)) : 0;
                } else if (mode < 1.5) {
                    // a glow: hot gas, its core bright, shimmering
                    dens = exp(-r2 * 5) * (0.6 + 0.8 * n);
                    emit = dens;
                } else if (mode < 2.5) {
                    // debris dust: a dense, grainy cloud of dirt and splinters
                    dens = saturate((1 - r2) * 2.0 * (0.15 + 1.5 * n) - 0.5);
                } else if (mode < 4.5) {
                    // a shockwave: a shell of hot gas round the card's plane
                    float hgt = dot(l, N);
                    float rad = length(l - N * hgt);
                    float wv = 0.07 + 0.09 * n;
                    dens = exp(-pow((rad - 0.78) / wv, 2) - pow(hgt / 0.12, 2)) * (0.5 + n);
                    emit = dens;
                } else {
                    // a tracer: a filament of hot gas along its length
                    float3 ls = S - C;
                    float along = dot(ls, ax);
                    float perp = length(ls - ax * along) / max(R * 0.55, fpx * 0.8);
                    dens = exp(-perp * perp * 3) * saturate(1.3 - abs(along) / half) * (0.7 + 0.6 * n);
                    emit = dens;
                }
                if (dens <= 0.003) continue;
                float a = 1 - exp(-dens * sigma * dt);
                float3 c;
                if (emissive) {
                    float heat = mode < 0.5 ? emit : saturate(emit * 1.3);
                    float3 hot = mode < 0.5 ? pvFire(heat * 1.1) : lerp(tint, float3(1, 1, 1), saturate(heat * 1.2 - 0.3));
                    c = hot * (0.35 + 2.2 * heat) * pvol[11].w * flick / max(sigma * R / 1.2, 1e-3) * (mode < 0.5 ? 1 : 1.6);
                } else {
                    // the sun's light through the puff toward it
                    float3 ls = l + L * 0.5;
                    float nl = pvFbm(nq + L * 0.5 * R / cell, fpx / cell, 2);
                    float k2 = mode > 1.5 ? 2.0 : 1.6;
                    float dl = mist ? pow(saturate((1 - dot(ls, ls)) * (0.75 + 0.5 * nl)), 1.6)
                                    : saturate((1 - dot(ls, ls)) * k2 * (0.25 + 1.2 * nl) - 0.35);
                    float sunT = exp(-dl * sigma * R * 0.5);
                    // light scattered many times inside keeps a dense middle from going dark (most in mist)
                    float multi = (mist ? 0.55 : 0.3) * (1 - sunT * 0.5);
                    c = tint * pvLight((0.25 + 0.9 * sunT) * phase + multi, (mist ? 0.8 : 0.55) + 0.45 * saturate(1 - r2));
                }
                col += T * a * c;
                T *= 1 - a;
                if (T < 0.02) break;
            }
            float cover = 1 - T;
            if (emissive) {
                float3 light = col * (mode < 0.5 ? tint * 1.2 : 1);
                res = additive ? float4(light, saturate(cover * 2)) : float4(light / max(cover, 1e-3), cover);
            } else {
                res = float4(pvFit(col / max(cover, 1e-3)), cover);
            }
        }
    }
    // to what the draw's blend wants: additive adds rgb (times alpha unless its source is one); blended over by
    // alpha (premultiplied when its source is one)
    float4 o;
    if (additive) o = one ? float4(res.rgb * fade, 1) : float4(res.rgb, fade);
    else o = one ? float4(res.rgb * res.a * fade, res.a * fade) : float4(res.rgb, res.a * fade);
    // far away eased back to the card, its background taken out
    float k = strength * near_fx;
    return lerp(card, o, k);
}
)";

const char* kEnvHlsl = R"(static float env_sel;
static float3 env_dir, env_rgb;
float4 envpick(float4 t, float3 d) {
    env_dir = d;
    env_rgb = t.rgb;
    return float4(env_sel, env_sel, env_sel, t.a);
}
// a direction as two 16 bit octahedral coordinates, y up
uint envoct(float3 d) {
    d /= max(abs(d.x) + abs(d.y) + abs(d.z), 1e-20);
    float2 o = d.y >= 0 ? d.xz : (1 - abs(d.zx)) * float2(d.x >= 0 ? 1 : -1, d.z >= 0 ? 1 : -1);
    uint2 q = uint2(round(saturate(o * 0.5 + 0.5) * 65535));
    return q.x | (q.y << 16);
}
uint envpack(float3 v) {
    uint3 q = uint3(round(saturate(v) * 1023));
    return q.x | (q.y << 10) | (q.z << 20);
}
struct EnvOut {
    float4 c : SV_Target0;
    uint4 info : SV_Target1;
};
)";

// PixelKey::material: the texture pack's material map (t4) lights the surface in the camera's axes, its place from
// the pixel's depth (w) and the projection's scale, its facing from the place's slopes, the map's tangents from the
// texture coordinates' slopes (a cotangent frame, so any mapping, mirrored too). The game's own lighting is kept and
// scaled by how much more or less light the bumped normal takes than the flat one from the sun and the sky; on top,
// the sun's highlight (GGX, its size by the roughness) and the sky's reflection, metal tinted by its colour. Fog fades
// it all
const char* kMaterialHlsl = R"(
#ifndef RS_DIFFUSE_MATERIAL
Texture2D mat_map : register(t4);
#endif
struct MatOut {
    float4 c : SV_Target0;
    uint4 m : SV_Target1;
};
uint matoct(float3 d) {
    d /= max(abs(d.x) + abs(d.y) + abs(d.z), 1e-20);
    float2 o = d.y >= 0 ? d.xz : (1 - abs(d.zx)) * float2(d.x >= 0 ? 1 : -1, d.z >= 0 ? 1 : -1);
    uint2 q = uint2(round(saturate(o * 0.5 + 0.5) * 65535));
    return q.x | (q.y << 16);
}
// the world's normal (octahedral), roughness and metallic (16 bits each), the depth to tell this pixel from what is
// drawn over it later, and 1: a material was written
uint4 matpack(float3 n, float r, float m, float z) {
    uint2 q = uint2(round(saturate(float2(r, m)) * 65535));
    return uint4(matoct(n), q.x | (q.y << 16), asuint(z), 1);
}
// the sun's GGX highlight on a normal, before Fresnel and colour
float matggx(float3 n, float3 L, float3 V, float3 H, float rough, float3 grain, float metal) {
    float nl = saturate(dot(n, L)), nv = saturate(dot(n, V)) + 1e-3;
    float a = max(rough * rough, 0.012), a2 = a * a;
    float nh = saturate(dot(n, H));
    float dd = nh * nh * (a2 - 1) + 1;
    // Stretch the GGX distribution along the UV tangent on brushed metals.
    // Reciprocal axis scales preserve its integrated energy.
    float3 tangent = grain-n*dot(n,grain);
    float tt = dot(tangent,tangent);
    if (metal>0.01 && tt>1e-12) {
        tangent *= rsqrt(tt);
        float hx = dot(H,tangent), hy = dot(H,cross(n,tangent));
        float aspect = 1+0.75*metal*(1-rough);
        dd = nh*nh*a2+hx*hx/aspect+hy*hy*aspect;
        dd = max(dd, a2*0.5);
    }
    float k = (rough + 1) * (rough + 1) / 8;
    return min(a2 / (3.14159 * dd * dd) / (4 * (nv * (1 - k) + k) * (nl * (1 - k) + k)), 60.0) * nl;
}
// the sky's reflection off a rough surface (Karis' fit of the split-sum's scale and bias)
float3 matenv(float3 F0, float rough, float nv) {
    float4 r = rough * float4(-1, -0.0275, -0.572, 0.022) + float4(1, 0.0425, 1.04, -0.04);
    float a = min(r.x * r.x, exp2(-9.28 * nv)) * r.x + r.y;
    float2 ab = float2(-1.04, 1.04) * a + r.zw;
    return F0 * ab.x + ab.y;
}
float3 material(float3 col, float2 uv, float4 pos, float fade, SamplerState s0, out float3 nw,
                out float rough, out float metal, float4 vnrm) {
#ifdef RS_DIFFUSE_MATERIAL
    // Only packed draws bind t4. Infer small slopes from the current base
    // colour, with a dielectric response independent of the diffuse alpha.
    uint width, height;
    tex0.GetDimensions(width, height);
    float2 size = max(float2(width, height), 1.0);
    float2 dx = ddx(uv), dy = ddy(uv);
    float footprint = max(length(dx*size), length(dy*size));
    // the slopes over what one pixel covers (at least a texel): measured a texel apart, an upscaled texture (a pack's,
    // several times the game's size) has almost no slope between neighbours and lost its bumps at every usual
    // distance; the material's distance fade below takes them away far off
    float2 stepUV = max(footprint, 1.0) * rcp(size);
    float3 du = tex0.SampleGrad(s0, uv + float2(stepUV.x,0), dx, dy).rgb
              - tex0.SampleGrad(s0, uv - float2(stepUV.x,0), dx, dy).rgb;
    float3 dv = tex0.SampleGrad(s0, uv + float2(0,stepUV.y), dx, dy).rgb
              - tex0.SampleGrad(s0, uv - float2(0,stepUV.y), dx, dy).rgb;
    const float3 luma = float3(.299,.587,.114);
    float2 slope = clamp(float2(-dot(du,luma),dot(dv,luma)), -1.0, 1.0);
    float4 pm = float4(.5 + slope*.25, .65 + .15*saturate(length(slope)), 0);
#else
    float4 pm = mat_map.Sample(s0, uv);
#endif
    rough = clamp(pm.b * surface_params.x, 0.05, 1.0);
    metal = saturate(pm.a * surface_params.y);
    nw = matc[4].xyz;
    if (matc[0].x <= 0) return col;
    float w = max(pos.w, 1e-4);
    float2 ndc = float2(pos.x * matc[0].z - 1, 1 - pos.y * matc[0].w);
    float3 P = float3(ndc * w * matc[0].xy, w);
    float3 dp1 = ddx(P), dp2 = ddy(P);
    float3 N = cross(dp1, dp2);
    float nl2 = dot(N, N);
    if (nl2 < 1e-24) return col;
    N *= rsqrt(nl2);
    float3 V = normalize(-P);
    if (dot(N, V) < 0) N = -N;
    // the mesh's smooth normal where the vertex shader gave one, so a curve's highlights and reflections run smoothly
    // over its triangles (a refined mesh's many small faces each lit its own way). From a vertex program its x and y
    // signs are found by the triangle's facing; taken only when it agrees with that facing within 60 degrees
    if (vnrm.w > 0.5 && dot(vnrm.xyz, vnrm.xyz) > 1e-12) {
        float3 s = normalize(vnrm.xyz), best = s;
        float bd = -2;
        [unroll] for (int c = 0; c < 4; c++) {
            float3 t = s * float3((c & 1) ? -1 : 1, (c & 2) ? -1 : 1, 1);
            if (dot(t, V) < 0) t = -t;
            float d = dot(t, N);
            if (d > bd && (vnrm.w > 1.5 || c == 0)) bd = d, best = t;
        }
        if (bd > 0.5) N = best;
    }
    // the gradients of u and v along the surface, the sign kept (normalising by the larger loses which way round)
    float2 du1 = ddx(uv), du2 = ddy(uv);
    float3 c2 = cross(dp2, N), c1 = cross(N, dp1);
    float3 T = c2 * du1.x + c1 * du2.x;
    float3 B = c2 * du1.y + c1 * du2.y;
    float sg = dot(cross(dp1, dp2), N) < 0 ? -1.0 : 1.0;
    float3 Np = N;
    if (dot(T, T) > 1e-30 && dot(B, B) > 1e-30) {
        // an orthonormal frame: the same bump tilts the same on every triangle, however stretched or skewed its
        // texture (scaled by the larger of the two before, a stretched triangle's bumps leaned less one way)
        float3 Tn = normalize(T * sg);
        float hand = dot(cross(Tn, B * sg), N) < 0 ? -1.0 : 1.0;
        float3 Bn = cross(N, Tn) * hand;
        // only the fine bumps: the map less its own blur around this texel (4 mips down, about 16 texels across). A
        // generated map carries broad slopes over whole regions as well, and each triangle of a low-poly rock turns
        // its region's slope its own way (its texture direction), which lit whole triangles lighter or darker, near
        // and far. The bumps fade out with distance (the same on every triangle: by each one's mip, a triangle whose
        // texture is stretched kept its bumps beside one whose texture is squeezed, which had lost them), so far
        // surfaces keep the game's light
#ifdef RS_DIFFUSE_MATERIAL
        float2 mean = float2(.5,.5);
#else
        float lod = mat_map.CalculateLevelOfDetail(s0, uv);
        float2 mean = mat_map.SampleLevel(s0, uv, lod + 4).rg;
#endif
        float keep = 1 - smoothstep(150.0, 600.0, w);
        float2 nxy = (pm.rg - mean) * 2 * matc[1].w * keep;
        float nl = length(nxy);
        if (nl > 0.6) nxy *= 0.6 / nl;  // no bump past about 37 degrees
        float nz = sqrt(saturate(1 - dot(nxy, nxy)));
        // OpenGL's green: up the image, against the console's v
        Np = normalize(nxy.x * Tn - nxy.y * Bn + nz * N);
    }
    float3 L = matc[1].xyz, U = matc[2].xyz;
    // N is the triangle's own flat facing (the game's smooth normals never reach this shader), so nothing here may
    // depend on it: any term that did lit a low-poly rock triangle by triangle, as the bumps shortened the normal toward
    // the face (darker the more a face met the sun), or a reflection or highlight followed each face's own angle. The
    // light follows the bumps' tilt along the surface alone, which averages to nothing over every triangle
    float3 tilt = Np - N * dot(Np, N);
    // a baked shadow: no sun there. The light the surface took is its colour over its own texel, so dark paint and
    // dark metal (low albedo, fully lit) keep their highlights; judged on the colour alone they never glinted
    const float3 lw = float3(0.299, 0.587, 0.114);
#ifdef RS_DIFFUSE_MATERIAL
    float lit = smoothstep(0.03, 0.2, dot(col, lw));
#else
    float lc = dot(col, lw);
    float lit = smoothstep(0.12, 0.45, lc / max(dot(tex0.Sample(s0, uv).rgb, lw), 0.03)) * smoothstep(0.004, 0.02, lc);
#endif
    // the game's light, more where a bump leans to the sun or the sky and less where it leans away
    // held evenly both ways (tanh): limits of 0.6 and 1.5 cut more of the dark side, so a triangle whose bumps swung
    // more (its face edge on to the sun) came out darker on average
    float sh = (0.8 * lit * dot(tilt, L) + 0.175 * dot(tilt, U)) / 1.3;
    float3 o = col * (1 + 0.4 * tanh(sh / 0.4));
    // metal: little of its own colour lit, the rest what it reflects
    float3 base = saturate(col);
    float3 F0 = lerp(0.04, base, metal);
    o *= 1 - 0.65 * metal;
    float shine = matc[2].w;
    // gloss: how far the surface's own facing may show in its reflections, for smooth surfaces only. A rough one
    // (rock, masonry: weight near 0) keeps the facing-free light above, so its low-poly triangles stay unlit by face;
    // without it a flat painted wing or a bare metal panel showed its roughness and metal only on its bumps
    float sleek = (1 - rough) * (1 - rough);
    float gloss = matc[4].w * sleek;
    // the sky's reflection at a typical angle, brighter on bumps (and, glossy, the surface) facing up; the fog's
    // colour (the sky at the horizon), blurred away by roughness
    float wsky = lerp(0.35 * sleek, 1.0, metal);
    float up = dot(tilt, U) + 0.5 * gloss * dot(reflect(-V, N), U);
    float3 env = fogcolor.rgb * 0.95 * matenv(F0, rough, 0.6) * saturate(1 + 0.6 * up);
    o += env * wsky * shine;
    // the sun's highlight off the bumps: their tilt on a surface taken as facing the eye, less that flat surface's
    // own highlight, so only the bumps glint
    float3 dnx = ddx(tilt), dny = ddy(tilt);
    float variance = min(0.06,0.15*(dot(dnx,dnx)+dot(dny,dny)));
    rough = sqrt(saturate(rough*rough+variance));
    float3 H = normalize(L + V);
    float3 F = F0 + (1 - F0) * pow(1 - saturate(dot(H, V)), 5);
    float3 Nv = normalize(tilt + V * sqrt(saturate(1 - dot(tilt, tilt))));
    float g = max(matggx(Nv, L, V, H, rough, T, metal*matc[3].w) - matggx(V, L, V, H, rough, T, metal*matc[3].w), 0);
    // the glossy surface's own highlight, on its bumped normal (half strength: one triangle's flat facing)
    if (gloss > 0.002) g += 0.5 * gloss * matggx(Np, L, V, H, rough, T, metal*matc[3].w);
    o += g * F * sunfx2.rgb * lit * shine;
    // the effect lights' normal, in the world
    nw = normalize(Np.x * matc[3].xyz + Np.y * matc[4].xyz + Np.z * matc[5].xyz);
    return lerp(col, saturate(o), fade);
}
)";

// fixed function texture stage arguments, D3DTA
std::string FfArg(uint32_t a, int stage, bool alpha) {
    std::string v;
    switch (a & 0xF) {
        case 0: v = "v0"; break;
        case 1: v = "cur"; break;
        case 2: v = F("t%d", stage); break;
        case 3: v = "tfactor"; break;
        case 4: v = "v1"; break;
        case 5: v = "tmp"; break;
        default: v = "cur"; break;
    }
    if (a & 0x20) v = "(" + v + ").aaaa";
    if (a & 0x10) v = "(1 - " + v + ")";
    return "(" + v + ")" + (alpha ? ".a" : ".rgb");
}

// D3DTOP
std::string FfOp(uint32_t op, const std::string& a1, const std::string& a2, const std::string& a0, int stage, bool alpha) {
    switch (op) {
        case 2: return a1;
        case 3: return a2;
        case 4: return a1 + " * " + a2;
        case 5: return a1 + " * " + a2 + " * 2";
        case 6: return a1 + " * " + a2 + " * 4";
        case 7: return a1 + " + " + a2;
        case 8: return a1 + " + " + a2 + " - 0.5";
        case 9: return "(" + a1 + " + " + a2 + " - 0.5) * 2";
        case 10: return a1 + " - " + a2;
        case 11: return a1 + " + " + a2 + " * (1 - " + a1 + ")";
        case 12: return "lerp(" + a2 + ", " + a1 + ", v0.a)";
        case 13: return "lerp(" + a2 + ", " + a1 + ", cur.a)";
        case 14: return F("lerp(%s, %s, t%d.a)", a2.c_str(), a1.c_str(), stage);
        case 15: return "lerp(" + a2 + ", " + a1 + ", tfactor.a)";
        case 16: return F("%s + %s * (1 - t%d.a)", a1.c_str(), a2.c_str(), stage);
        case 18: return alpha ? a1 : a1 + " + " + a2 + " * " + a1.substr(0, a1.size() - 4) + ".a";
        case 19: return alpha ? a1 : a1 + " * " + a2 + " + " + a1.substr(0, a1.size() - 4) + ".a";
        case 20: return alpha ? a1 : a1 + " + " + a2 + " * (1 - " + a1.substr(0, a1.size() - 4) + ".a)";
        case 21: return alpha ? a1 : "(1 - " + a1 + ") * " + a2 + " + " + a1.substr(0, a1.size() - 4) + ".a";
        case 22: return F("saturate(dot((%s - 0.5) * 2, (%s - 0.5) * 2))", alpha ? ("float3(" + a1 + ",0,0)").c_str() : a1.c_str(),
                          alpha ? ("float3(" + a2 + ",0,0)").c_str() : a2.c_str());
        case 23: return a0 + " + " + a1 + " * " + a2;
        case 24: return "lerp(" + a2 + ", " + a1 + ", " + a0 + ")";
        default: return alpha ? "cur.a" : "cur.rgb";
    }
}

}  // namespace

const char* VolumeHlsl() { return kVolumeHlsl; }
// the Red Skies looks (PixelKey::fxlook): see shaders.h
static const char* const kFxLookHlsl = R"(
float FxHash(float2 p) { return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453); }
float FxLum(float4 c) { return max(c.r, max(c.g, c.b)); }
// the colour of a picture's average (its smallest mip), brought to 1 at its brightest
float3 FxTint(Texture2D tx, SamplerState sm, float4 d0) {
    float4 avg = tx.SampleLevel(sm, float2(0.5, 0.5), 16.0);
    float am = max(avg.r, max(avg.g, avg.b));
    return (am > 1e-3 ? avg.rgb / am : float3(1, 1, 1)) * d0.rgb;
}
float4 FxLook(uint look, float2 q, float4 d0, float w, float t, float2 sun, float3 sunc, Texture2D tx, SamplerState sm) {
    uint fw, fh; tx.GetDimensions(fw, fh);
    float2 p = q * 2 - 1;
    float r2 = dot(p, p);
    if (look == 1) {
        // a tracer (a pellet of magnesium and a strontium or barium salt burning in its base): the point of light
        // smeared over the distance it flies while the shutter is open, so an even bar with rounded ends (not a
        // comet's fading tail), a thin white hot core in a rim of the salt's colour (the game's picture's, at its
        // brightest), the glow round it the bloom's; brighter far off, where it is a pixel wide
        bool along_v = fh >= fw;
        float2 sa = along_v ? float2(0.5, 0.15) : float2(0.15, 0.5);
        float2 sb = along_v ? float2(0.5, 0.85) : float2(0.85, 0.5);
        float4 ta = tx.SampleLevel(sm, sa, 0), tm = tx.SampleLevel(sm, float2(0.5, 0.5), 0), tb = tx.SampleLevel(sm, sb, 0);
        float la = FxLum(ta) * ta.a, lm = FxLum(tm) * tm.a, lb = FxLum(tb) * tb.a;
        float4 tb4 = lm >= max(la, lb) ? tm : (lb >= la ? tb : ta);
        float3 tint = tb4.rgb / max(FxLum(tb4), 1e-4) * d0.rgb;
        float u = along_v ? q.y : q.x;
        // a thin bar: the middle 40% of the card's width; rounded ends, the bar's half width over its length
        float x = ((along_v ? q.x : q.y) * 2 - 1) / 0.4;
        float cap = 0.2 * float(min(fw, fh)) / float(max(fw, fh));
        float e = max(cap - u, u - (1 - cap)) / max(cap, 1e-3);
        float r = sqrt(x * x + max(e, 0) * max(e, 0));
        float core = exp(-r * r * 24.0), glow = exp(-r * r * 5.0) * 0.2;
        float I = 1 - smoothstep(0.85, 1.0, r);
        float reach = 1 + 0.6 * smoothstep(300.0, 2500.0, w);
        float3 col = lerp(tint * 0.9 + 0.1, float3(1.0, 0.97, 0.9), saturate(core * 0.9));
        return float4(col * (1 + 0.6 * core * I) * reach, saturate((core * 1.2 + glow) * I) * d0.a);
    }
    if (look == 2) {
        // a flame (a rocket's motor, the boost): its outline the game's picture blurred, no hard or ragged edge; its
        // colour by its heat, a deep orange at its fringe through yellow to a white core
        float4 env4 = tx.SampleBias(sm, q, 2.5);
        float env = FxLum(env4) * env4.a;
        float s = smoothstep(0.04, 0.55, env);
        float h = saturate(s * 0.75 + smoothstep(0.45, 0.9, env) * 0.5);
        float3 hot = lerp(float3(1.0, 0.33, 0.06), lerp(float3(1.0, 0.68, 0.22), float3(1.0, 0.96, 0.86), saturate(h * 2 - 1)), saturate(h * 2));
        return float4(hot * (1 + 0.7 * h * h), s * d0.a);
    }
    if (look == 5) {
        // a gun's muzzle flash: fuller than the game's picture's bright middle alone, but round: its outline mostly
        // the picture blurred far, faded inside the card, a white yellow core in a soft orange fringe
        float4 e4 = tx.SampleBias(sm, q, 3.0), b4 = tx.SampleBias(sm, q, 6.0);
        float env = lerp(FxLum(e4) * e4.a, FxLum(b4) * b4.a * 1.3, 0.65);
        float s = smoothstep(0.03, 0.45, env) * (1 - smoothstep(0.6, 1.0, r2));
        float h = saturate(s * 0.75 + smoothstep(0.35, 0.8, env) * 0.5);
        float3 hot = lerp(float3(1.0, 0.34, 0.06), lerp(float3(1.0, 0.70, 0.24), float3(1.0, 0.96, 0.86), saturate(h * 2 - 1)), saturate(h * 2));
        return float4(hot * (1.05 + 0.8 * h * h), s * d0.a);
    }
    if (look == 4) {
        // a lamp (a corona, a strobe, a beacon, a coloured flare, a headlight, a flak shell, a flak burst's flash): a
        // point of light seen through the eye or a lens. A small hot core, white where it is brightest, in the veiling
        // glare round it, which falls off as about 1 over the angle squared (Spencer et al. 1995, "Physically-Based
        // Glare Effects for Digital Images"), tinted the lamp's colour; faded well inside the card so no edge shows
        float3 tint = FxTint(tx, sm, d0);
        float core = exp(-r2 * 60.0);
        float glare = 0.012 / (0.012 + r2);
        float edge = 1 - smoothstep(0.3, 1.0, r2);
        float3 col = lerp(tint, max(tint.r, max(tint.g, tint.b)).xxx, saturate(core * 1.5));
        return float4(col * (1 + 0.8 * core), saturate(core + glare * 0.6) * edge * d0.a);
    }
    if (look == 3) {
        // a rocket's flare: the motor's light, a white hot core in a warm round halo
        float core = exp(-r2 * 20.0), halo = exp(-r2 * 3.5) * 0.5;
        float3 col = lerp(float3(1.0, 0.72, 0.42), float3(1.0, 0.97, 0.92), saturate(core * 1.2));
        return float4(col * (1 + 0.5 * core), saturate(core + halo) * (1 - smoothstep(0.8, 1.0, sqrt(r2))) * d0.a);
    }
    if (look == 6 || look == 7) {
        // a blast's shock front. In the air it shows only where it bends the light and, in damp air, as the
        // condensation it leaves for an instant (a Wilson cloud: a thin white veil just behind the front, Glasstone and
        // Dolan, "The Effects of Nuclear Weapons", 2.47); so a thin bright shell at the game's ring, a faint veil inside
        // it, fine streaks from the game's picture, gone soft at the card's edge. A ring of fire (firering): the same
        // front of burning gas, coloured by its heat, white yellow at the front through orange to a dull red behind
        float r = sqrt(r2);
        float4 c4 = tx.Sample(sm, q), b4 = tx.SampleBias(sm, q, 2.0);
        float env = FxLum(b4) * b4.a, fine = FxLum(c4) * c4.a;
        float front = pow(saturate(env * 1.15), 2.2);   // the shell: the picture's ring, sharpened
        float veil = saturate(env * 0.9) * (1 - front);  // behind it
        float streak = lerp(0.7, 1.25, saturate(fine * 1.4));
        float edge = 1 - smoothstep(0.9, 1.0, r);
        if (look == 6) {
            float3 tint = FxTint(tx, sm, d0);
            float3 col = lerp(tint, float3(1, 1, 1), 0.55) * (0.85 + 0.6 * front);
            return float4(col, saturate(front * 0.95 + veil * 0.3) * streak * edge * d0.a);
        }
        float h = saturate(front * 1.1 + 0.25 * fine);
        float flick = 0.9 + 0.1 * sin(t * 23.0 + r * 17.0);
        float3 hot = lerp(float3(0.75, 0.12, 0.02), lerp(float3(1.0, 0.45, 0.08), float3(1.0, 0.9, 0.62), saturate(h * 2 - 1)), saturate(h * 2));
        return float4(hot * (1 + 0.9 * h * h) * flick, saturate(front + veil * 0.55) * streak * edge * d0.a);
    }
    if (look == 8) {
        // an electric arc or lightning: a channel a few centimetres across, white hot (some 30000 K), in a glow of the
        // ionised air's violet blue (nitrogen's lines), its brightness stuttering as the current comes in strokes
        // tens of milliseconds apart (Rakov and Uman, "Lightning: Physics and Effects", 2003)
        float4 c4 = tx.Sample(sm, q), b4 = tx.SampleBias(sm, q, 3.0);
        float lum = FxLum(c4), halo = FxLum(b4);
        float3 hue = normalize(lerp(FxTint(tx, sm, d0), float3(0.62, 0.52, 1.0), 0.45) + 1e-4) * 1.5;
        float core = smoothstep(0.55, 0.95, lum);
        float body = smoothstep(0.12, 0.6, lum);
        float stroke = FxHash(float2(floor(t * 18.0), d0.a * 13.0 + float(fw)));
        float flick = stroke > 0.3 ? 0.8 + 0.4 * stroke : 0.3;
        float3 col = lerp(hue, float3(1.0, 0.98, 1.0), core) * (1 + 2.5 * core);
        return float4(col * flick, saturate(core + body * 0.55 + halo * 0.35) * d0.a);
    }
    if (look >= 9 && look <= 11) {
        // a fragment: a solid piece lit by the sun, its relief the picture's (its shading taken as height), its edge
        // cut clean but smooth. Rock, wood and dirt are rough and matte; glass (10) is clear with a sharp glint off
        // its faces; a shell casing (11) is brass, a metal, its colour in its highlights
        float4 c4 = tx.Sample(sm, q);
        float lum = dot(c4.rgb, float3(0.3, 0.59, 0.11));
        float2 g = float2(ddx_fine(lum), ddy_fine(lum)) * 5 + float2(ddx_fine(c4.a), ddy_fine(c4.a)) * 2;
        float3 n = normalize(float3(-g, 1));
        float2 s2 = dot(sun, sun) > 1e-4 ? sun : float2(0.35, -0.8);
        float3 L = normalize(float3(s2, 0.75));
        float dif = saturate(dot(n, L));
        float3 H = normalize(L + float3(0, 0, 1));
        float3 base = c4.rgb * d0.rgb;
        float cut = smoothstep(0.3, 0.6, c4.a) * d0.a;
        float3 light = 0.42 + 0.85 * dif * sunc;
        if (look == 10) {
            float spec = pow(saturate(dot(n, H)), 80.0) * 3.0;
            return float4(base * 0.6 * light + spec * sunc, saturate(c4.a * 0.5 + spec) * d0.a);
        }
        if (look == 11) {
            float spec = pow(saturate(dot(n, H)), 28.0) * 1.6;
            float3 brass = lerp(base, base * float3(1.0, 0.8, 0.5), 0.35);
            return float4(brass * (0.3 + 0.6 * dif * sunc) + spec * sunc * float3(1.0, 0.85, 0.55), cut);
        }
        return float4(base * light, cut);
    }
    if (look == 12) {
        // a broad dim glow (a room's light, a soft glow): light scattered through the air round its source, falling
        // off smoothly with no hot middle, its colour and strength the picture's own
        float4 avg = tx.SampleLevel(sm, float2(0.5, 0.5), 16.0);
        float g = exp(-r2 * 3.0) * (1 - smoothstep(0.55, 1.0, r2));
        return float4(avg.rgb * d0.rgb * (1.3 + 1.0 * exp(-r2 * 6.0)), g * d0.a);
    }
    if (look == 13) {
        // a light shaft: a beam through hazy air, seen by the light the haze scatters toward the eye, so soft edged
        // and smooth, with motes of dust drifting through it that catch the light
        float4 b4 = tx.SampleBias(sm, q, 1.5);
        float env = FxLum(b4) * b4.a;
        float3 tint = FxTint(tx, sm, d0);
        float2 mq = q * 34.0 + float2(sin(t * 0.21) * 0.6, t * 0.35);
        float2 cell = floor(mq), f = frac(mq) - 0.5;
        float hm = FxHash(cell);
        float mote = hm > 0.9 ? exp(-dot(f, f) * 90.0) * (0.5 + 0.5 * sin(t * 2.3 + hm * 60.0)) : 0;
        return float4(tint * (1 + mote * 2.5), saturate(env * 0.9 + mote * env * 1.5) * d0.a);
    }
    return tx.Sample(sm, q) * d0;
}
)";
const char* FxLookHlsl() { return kFxLookHlsl; }

// (for the ground cover, and gpu/vegetation.h's own drawing of the terrain)
const char* kGroundNoiseHlsl = R"(
float mossNoise(float3 p) {
    // Smooth lattice in a skew projection, including vertical cliff faces.
    float2 q = p.xz + p.y*float2(.47,-.76);
    float2 cell = floor(q), f = frac(q);
    f = f*f*(3-2*f);
    float4 v = frac((dot(cell,float2(1,71))+float4(0,1,71,72))*.1031);
    v = frac(v*(v+33.33)*(v+v));
    return lerp(lerp(v.x,v.y,f.x),lerp(v.z,v.w,f.x),f.y);
}
)";

bool PixelKey::operator==(const PixelKey& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }

std::string ShaderHooks::Constants() const { return "    float4 ext;\n"; }

std::string ShaderHooks::Shadow() const {
    std::string r = g_reversed_depth ? "1 - clamp(z, 0, mx) / mx" : "clamp(z, 0, mx) / mx";
    return R"(// the sampler compares, a linear filter blends the four results like the console does
float4 shadow(Texture2D<float> t, SamplerComparisonState s, float2 uv, float z, int fmt, float2 px, float2 size) {
    float mx = fmt == 2 ? 65535.0 : 16777215.0;
    return t.SampleCmpLevelZero(s, uv, )" + r + R"().xxxx;
}
)";
}

std::string ShaderHooks::Output() const { return "outc.rgb = saturate(outc.rgb);\n"; }

uint64_t Hash(const void* p, size_t n, uint64_t h) {
    // 16 bytes a step through a 64 x 64 -> 128 bit multiply: it runs over textures every frame and keys every draw
    constexpr uint64_t k0 = 0x9E3779B97F4A7C15ull, k1 = 0xE7037ED1A0B428DBull;
    auto mix = [](uint64_t a, uint64_t b) {
        unsigned __int128 r = static_cast<unsigned __int128>(a) * b;
        return uint64_t(r) ^ uint64_t(r >> 64);
    };
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint64_t seed = h ^ k0;
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint64_t x, y;
        std::memcpy(&x, b + i, 8);
        std::memcpy(&y, b + i + 8, 8);
        seed = mix(x ^ k1, y ^ seed);
    }
    if (size_t r = n - i) {
        uint64_t x = 0, y = 0;
        if (r >= 8) {
            std::memcpy(&x, b + i, 8);
            std::memcpy(&y, b + n - 8, 8);
        } else {
            std::memcpy(&x, b + i, r);
        }
        seed = mix(x ^ k1, y ^ seed ^ r);
    }
    return mix(seed ^ k0, uint64_t(n) ^ k1);
}

namespace {

// D3DTOP and D3DTA values PixelKey::ff holds
constexpr uint32_t kTopSelectArg1 = 2;
constexpr uint32_t kTopSelectArg2 = 3;
constexpr uint32_t kTopBlendTextureAlpha = 14;
constexpr uint32_t kTopBlendTextureAlphaPm = 16;
constexpr uint32_t kTopModulateAlphaAddColor = 18;
constexpr uint32_t kTopModulateInvColorAddAlpha = 21;
constexpr uint32_t kTopMultiplyAdd = 23;
constexpr uint32_t kTopLerp = 24;
constexpr uint32_t kTaCurrent = 1;
constexpr uint32_t kTaTexture = 2;

// args in PixelKey::ff order: arg1, arg2, arg0
bool ReadsTexture(uint32_t op, const uint32_t* args, bool alpha) {
    if (op == kTopBlendTextureAlpha || op == kTopBlendTextureAlphaPm) return true;
    bool alpha_arg1_only = alpha && op >= kTopModulateAlphaAddColor && op <= kTopModulateInvColorAddAlpha;
    bool uses_arg1 = op != kTopSelectArg2;
    bool uses_arg2 = op != kTopSelectArg1 && !alpha_arg1_only;
    bool uses_arg0 = op == kTopMultiplyAdd || op == kTopLerp;
    auto texture = [](uint32_t a) { return (a & 0xF) == kTaTexture; };
    return (uses_arg1 && texture(args[0])) || (uses_arg2 && texture(args[1])) || (uses_arg0 && texture(args[2]));
}

// the XDK's combiner builder turns a stage op that reads a missing texture into a pass of the current colour
void PassMissingTexture(uint32_t* f) {
    if (f[0] > 1 && ReadsTexture(f[0], f + 1, false)) {
        f[0] = kTopSelectArg1;
        f[1] = kTaCurrent;
    }
    if (f[4] > 1 && ReadsTexture(f[4], f + 5, true)) {
        f[4] = kTopSelectArg1;
        f[5] = kTaCurrent;
    }
}

}  // namespace

PixelKey MakePixelKey(const State& s, const TexInfo tex[4]) {
    PixelKey k;
    std::memset(&k, 0, sizeof(k));
    for (int i = 0; i < 4; i++) {
        k.tex[i] = tex[i];
        if (s.tss[size_t(i)][kTssAlphaKill] == 4) k.alphakill |= 1u << i;  // D3DTALPHAKILL_ENABLE
        k.colorsign |= (s.tss[size_t(i)][kTssColorSign] >> 28) << (i * 4);
    }
    k.flat = s.simple[kMShadeMode >> 2] == 0x1D00;  // D3DSHADE_FLAT
    k.two_sided = s.rs[kRsTwoSidedLighting] != 0;
    k.alphatest = s.simple[kMAlphaTestEnable >> 2] != 0;
    if (s.ps) {
        const uint32_t* d = s.ps->def;
        k.programmable = 1;
        // D3DPIXELSHADERDEF dwords: alpha inputs 0, final 8 and 9, alpha outputs 26, rgb inputs 34, compare mode 42, rgb outputs 45, count 53, dot mapping 55, input texture 56
        k.count = d[53];
        for (int i = 0; i < 8; i++) {
            k.a_in[i] = d[i];
            k.a_out[i] = d[26 + i];
            k.rgb_in[i] = d[34 + i];
            k.rgb_out[i] = d[45 + i];
        }
        k.final_abcd = d[8];
        k.final_efg = d[9];
        // the stage modes follow the bound textures, as D3D's lazy shader stage setup does
        uint32_t modes = s.rs[kRsPsTextureModes];
        for (int i = 0; i < 4; i++) {
            uint32_t m = (modes >> (i * 5)) & 0x1F;
            const TexInfo& t = tex[i];
            if (!t.kind && m != 4 && m != 5 && m != 0xA && m != 0x11) m = 0;
            else if (m >= 1 && m <= 3) m = t.kind == kTexCube ? 3 : (t.kind == kTex3D || t.shadow) ? 2 : 1;
            else if (m == 0xD || m == 0xE) m = t.kind == kTexCube ? 0xE : 0xD;
            k.tex_modes |= m << (i * 5);
        }
        k.dot_mapping = d[55];
        k.input_texture = d[56];
        k.compare_mode = d[42];
        return k;
    }
    // the console's stages divide by q; a vertex program's q is its own
    bool program = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    for (int i = 0; i < 4; i++) {
        const auto& t = s.tss[size_t(i)];
        uint32_t v[9] = {t[kTssColorOp], t[kTssColorArg1], t[kTssColorArg2], t[kTssColorArg0], t[kTssAlphaOp],
                         t[kTssAlphaArg1],  t[kTssAlphaArg2], t[kTssAlphaArg0], t[kTssResultArg]};
        std::memcpy(k.ff[i], v, sizeof(v));
        if (!tex[i].kind) PassMissingTexture(k.ff[i]);
        if (program || (t[kTssTextureTransformFlags] & 0x100)) k.proj |= 1u << i;  // D3DTTFF_PROJECTED
        if (t[kTssColorOp] <= 1) break;
    }
    return k;
}

constexpr uint32_t kMuxConstant = 3;
constexpr uint32_t kViewportOffsetConstant = 59;  // c-37: constants start at c-96

constexpr uint32_t kViewportScaleConstant = 58;  // c-38

// the constant an instruction reads without a0, through any of its operands: at most one
bool ReadsConstant(const Tok& k, uint32_t index) {
    bool constant = k.f(2, 26, 2) == kMuxConstant || k.f(2, 11, 2) == kMuxConstant || k.f(3, 28, 2) == kMuxConstant;
    bool relative = k.f(3, 1, 1);
    return constant && !relative && k.f(1, 13, 8) == index;
}

bool ReadsRelativeConstants(const std::vector<uint32_t>& prog) {
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        Tok k{&prog[n]};
        bool constant = k.f(2, 26, 2) == kMuxConstant || k.f(2, 11, 2) == kMuxConstant || k.f(3, 28, 2) == kMuxConstant;
        if (constant && k.f(3, 1, 1)) return true;
    }
    return false;
}

bool ReadsEyePosition(const std::vector<uint32_t>& prog) {
    for (size_t n = 0; n + 4 <= prog.size(); n += 4)
        if (ReadsConstant(Tok{&prog[n]}, 96 + 18)) return true;  // c18
    return false;
}

bool FindTexcoordSource(const std::vector<uint32_t>& prog, TexcoordSource& out) {
    constexpr uint32_t kMuxInput = 2, kOutT0 = 9, kLaneX = 8, kLaneY = 4;
    bool found = false;
    TexcoordSource t;
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        Tok k{&prog[n]};
        uint32_t omask = k.f(3, 12, 4);
        bool to_output = omask && k.f(3, 11, 1) && (k.f(3, 3, 8) & 0xF) == kOutT0;
        if (to_output && (omask & (kLaneX | kLaneY))) {
            // the last writer of x or y wins; it must write both
            found = false;
            if ((omask & (kLaneX | kLaneY)) != (kLaneX | kLaneY)) continue;
            bool use_ilu = k.f(3, 2, 1) == 1;
            uint32_t mac = k.f(1, 21, 4), ilu = k.f(1, 25, 3);
            t = TexcoordSource{};
            t.reg = int(k.f(1, 9, 4));
            if (use_ilu) {
                // ilu mov reads C
                if (ilu != 1 || k.f(3, 28, 2) != kMuxInput) continue;
                t.a_lane[0] = int(k.f(2, 8, 2));
                t.a_lane[1] = int(k.f(2, 6, 2));
                t.a_neg = k.f(2, 10, 1);
                found = true;
                continue;
            }
            // MAC: mov 1, mul 2, add 3, mad 4; A the input
            if (mac < 1 || mac > 4 || k.f(2, 26, 2) != kMuxInput) continue;
            t.a_lane[0] = int(k.f(1, 6, 2));
            t.a_lane[1] = int(k.f(1, 4, 2));
            t.a_neg = k.f(1, 8, 1);
            t.has_b = mac == 2 || mac == 4;
            t.has_c = mac == 3 || mac == 4;
            if ((t.has_b && k.f(2, 11, 2) != kMuxConstant) || (t.has_c && k.f(3, 28, 2) != kMuxConstant) ||
                ((t.has_b || t.has_c) && k.f(3, 1, 1)))
                continue;
            t.c = int(k.f(1, 13, 8));
            t.b_lane[0] = int(k.f(2, 23, 2));
            t.b_lane[1] = int(k.f(2, 21, 2));
            t.b_neg = k.f(2, 25, 1);
            t.c_lane[0] = int(k.f(2, 8, 2));
            t.c_lane[1] = int(k.f(2, 6, 2));
            t.c_neg = k.f(2, 10, 1);
            found = true;
        }
        if (k.f(3, 0, 1)) break;
    }
    if (found) out = t;
    return found;
}

bool ReadsViewportOffset(const std::vector<uint32_t>& prog) {
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        if (ReadsConstant(Tok{&prog[n]}, kViewportOffsetConstant)) return true;
    }
    return false;
}

constexpr uint32_t kMacDph = 6;
constexpr uint32_t kMacDp4 = 7;
constexpr uint32_t kMacArl = 13;
constexpr uint32_t kLaneZ = 2;  // kMask bits
constexpr uint32_t kLaneW = 1;

// the oPos lanes an instruction writes: by a dp4 or dph, and by anything else
struct PosLanes {
    uint32_t dot = 0;
    uint32_t other = 0;
};

PosLanes WrittenPosLanes(const Tok& k) {
    uint32_t mac = k.f(1, 21, 4), ilu = k.f(1, 25, 3);
    uint32_t r = k.f(3, 20, 4), omask = k.f(3, 12, 4);
    bool mac_writes = mac && mac != kMacArl;
    uint32_t mac_lanes = mac_writes && r == 12 ? k.f(3, 24, 4) : 0;
    uint32_t ilu_lanes = ilu && (mac ? 1 : r) == 12 ? k.f(3, 16, 4) : 0;
    if (omask && k.f(3, 11, 1) && (k.f(3, 3, 8) & 0xF) == 0) {
        bool use_ilu = k.f(3, 2, 1) == 1;
        if (use_ilu && ilu) ilu_lanes |= omask;
        if (!use_ilu && mac_writes) mac_lanes |= omask;
    }
    bool dot = mac == kMacDph || mac == kMacDp4;
    return {dot ? mac_lanes : 0, ilu_lanes | (dot ? 0 : mac_lanes)};
}

// clip z and w each from one dp4 or dph, z later only taken into the viewport: their w - z can be one dot
bool SeparableClipDepth(const std::vector<uint32_t>& prog) {
    int z = 0, w = 0;
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        Tok k{&prog[n]};
        PosLanes p = WrittenPosLanes(k);
        bool viewport = ReadsConstant(k, kViewportScaleConstant) || ReadsConstant(k, kViewportOffsetConstant);
        if ((p.dot & (kLaneZ | kLaneW)) == (kLaneZ | kLaneW) || (p.other & kLaneW)) return false;
        if ((p.other & kLaneZ) && !viewport) return false;
        z += (p.dot & kLaneZ) != 0;
        w += (p.dot & kLaneW) != 0;
        if (k.f(3, 0, 1)) break;
    }
    return z == 1 && w == 1;
}

// at the dp4 or dph of clip z or w, the epilogue's copy of its vector and row
std::string ClipSnapshot(const Tok& k, const std::string& a, const std::string& b) {
    PosLanes p = WrittenPosLanes(k);
    std::string v = k.f(1, 21, 4) == kMacDph ? "float4(" + a + ".xyz, 1)" : a;
    if (p.dot & kLaneZ) return "        clip_zv = " + v + ";\n        clip_zr = " + b + ";\n";
    if (p.dot & kLaneW) return "        clip_wv = " + v + ";\n        clip_wr = " + b + ";\n";
    return "";
}

std::string VertexProgramHlsl(const std::vector<uint32_t>& prog, uint16_t regs, uint64_t decode) {
    std::string s = Common();
    s += kVsHelpers;
    s += VsInputs(regs, decode);
    s += kVsPrologue;
    bool separable = SeparableClipDepth(prog);
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        Tok k{&prog[n]};
        uint32_t mac = k.f(1, 21, 4), ilu = k.f(1, 25, 3);
        if (mac || ilu) {
            std::string a = Src(k, 0, regs), b = Src(k, 1, regs), c = Src(k, 2, regs);
            s += "    {\n";
            if (mac) s += "        precise float4 mr = " + MacExpr(mac, a, b, c) + ";\n";
            if (separable) s += ClipSnapshot(k, a, b);
            // the rows that take the position input to clip x, y and w (from another vector, a world place the
            // program made first, the rows lack the model's own turn: no smooth normal then)
            if (mac == kMacDp4 || mac == kMacDph) {
                const PosLanes p = WrittenPosLanes(k);
                const bool from_input = a.rfind("i.v0", 0) == 0 && (a.size() == 4 || a[4] == '.');
                const std::string row = from_input ? b : std::string("float4(0, 0, 0, 0)");
                if (p.dot & 8) s += "        nrm_xr = " + row + ";\n";
                if (p.dot & 4) s += "        nrm_yr = " + row + ";\n";
                if (p.dot & 1) s += "        nrm_wr = " + row + ";\n";
            }
            if (ilu) s += "        precise float4 ir = " + IluExpr(ilu, c) + ";\n";
            uint32_t r = k.f(3, 20, 4), omask = k.f(3, 12, 4);
            if (mac == 13) {
                s += "        a0 = mac_arl(mr.x);\n";
            } else if (mac) {
                uint32_t m = k.f(3, 24, 4);
                if (ilu && r == 1) m = 0;
                if (m && r <= 12) s += F("        %s.%s = mr.%s;\n", RegDest(r).c_str(), kMask[m], kMask[m]);
            }
            if (ilu) {
                uint32_t m = k.f(3, 16, 4), ir = mac ? 1 : r;
                if (m && ir <= 12) s += F("        %s.%s = ir.%s;\n", RegDest(ir).c_str(), kMask[m], kMask[m]);
            }
            bool use_ilu = k.f(3, 2, 1) == 1;
            if (omask && k.f(3, 11, 1) && ((use_ilu && ilu) || (!use_ilu && mac && mac != 13))) {
                uint32_t o = k.f(3, 3, 8) & 0xF;
                const char* src = use_ilu ? "ir" : "mr";
                if (kOut[o][0]) {
                    const char* msk = o == 5 ? kLanes[std::popcount(omask)] : kMask[omask];
                    s += F("        %s.%s = %s.%s;\n", kOut[o], msk, src, msk);
                }
            }
            s += "    }\n";
        }
        if (k.f(3, 0, 1)) break;  // last instruction
    }
    // the smooth normal: the input the mesh packs read as one (a packed normal, else v2) through the position's rows,
    // each made square to w's and normalised: the projection's own scale on x and y, and any offset taken into x and y
    // with w, fall away, leaving the model's turn into the camera's axes (their signs settled by the pixel shader)
    int nreg = -1;
    for (int r = 1; r < 16 && nreg < 0; r++)
        if (((regs >> r) & 1) && (uint32_t(decode >> (r * 4)) & 15) == kDecodePacked) nreg = r;
    if (nreg < 0 && ((regs >> 2) & 1)) nreg = 2;
    if (nreg > 0)
        s += F("    {\n"
               "        float3 W = nrm_wr.xyz, X = nrm_xr.xyz, Y = nrm_yr.xyz;\n"
               "        float ww = dot(W, W);\n"
               "        if (ww > 1e-20) {\n"
               "            X -= W * dot(X, W) / ww, Y -= W * dot(Y, W) / ww;\n"
               "            float3 n = i.v%d.xyz;\n"
               "            if (dot(X, X) > 1e-20 && dot(Y, Y) > 1e-20 && dot(n, n) > 1e-12)\n"
               "                oNrm = float4(dot(n, normalize(X)), dot(n, normalize(Y)), dot(n, W * rsqrt(ww)), 2);\n"
               "        }\n"
               "    }\n", nreg);
    s += (regs & 1) ? "#define SWAY_POS i.v0\n" : "#define SWAY_POS float4(0, 0, 0, 0)\n";
    s += (regs & 4) ? "#define SWAY_U i.v2.x\n" : "#define SWAY_U 0.0\n";
    s += kVsEpilogue;
    return s;
}

FixedKey MakeFixedKey(const State& s) {
    FixedKey f;
    if (s.rs[kRsLighting]) {
        f.light = 1 | (s.rs[kRsSpecularEnable] ? 2 : 0) | (s.rs[kRsLocalViewer] ? 4 : 0) | (s.rs[kRsNormalizeNormals] ? 8 : 0);
        if (s.rs[kRsColorVertex])
            f.light |= (s.rs[kRsDiffuseMaterialSource] & 3) << 8 | (s.rs[kRsSpecularMaterialSource] & 3) << 10 |
                       (s.rs[kRsAmbientMaterialSource] & 3) << 12 | (s.rs[kRsEmissiveMaterialSource] & 3) << 14;
        for (int i = 0; i < 8; i++)
            if ((s.light_enable >> i) & 1) f.types |= (s.lights[size_t(i)][0] & 3) << (i * 2);
    }
    for (int t = 0; t < 4; t++) {
        uint32_t tci = s.tss[size_t(t)][kTssTexCoordIndex], ttf = s.tss[size_t(t)][kTssTextureTransformFlags];
        uint32_t set = tci & 3, size = 2;
        if (s.vs && (s.vs_handle & 1)) {
            uint32_t ty = s.vs->inputs[9 + set].type;
            size = ty == 0x16 ? 3 : std::min<uint32_t>(ty >> 4, 4);  // 0x16 NORMPACKED3
            if (ty >> 4 > 4) size = 3;
            if (!size) size = 2;
        } else {
            uint32_t code = (s.vs_handle >> (16 + set * 2)) & 3;
            size = code == 0 ? 2 : code == 1 ? 3 : code == 2 ? 4 : 1;
        }
        f.tex[t] = set | ((tci >> 16) & 7) << 4 | (ttf & 7) << 8 | (ttf & 0x100 ? 0x800 : 0) | size << 12;
    }
    return f;
}

// D3D's fixed function vertex pipeline: transform, lighting in view space, texture coordinate generation and transforms
std::string FixedVertexHlsl(uint16_t regs, bool pretransformed, uint64_t decode, const FixedKey& f) {
    std::string s = Common();
    s += kVsHelpers;
    s += VsInputs(regs, decode);
    s += kVsPrologue;
    auto v = [&](int r, const char* def) { return (regs >> r) & 1 ? F("i.v%d", r) : std::string(def); };
    bool lit = !pretransformed && (f.light & 1);
    if (pretransformed) {
        s += "    float4 rhw = " + v(0, "float4(0,0,0,1)") + ";\n";
        s += "    float w = rhw.w == 0 ? 1 : 1 / rhw.w;\n";
        s += "    oPos = float4(rhw.x * hud.x + hud.y, rhw.y * (1 + hud.z) + hud.w, rhw.z / surf.z, w);\n";
    } else {
        s += "    float4 ip = float4(" + v(0, "float4(0,0,0,1)") + ".xyz, 1);\n";
        s += "    precise float4 cp = mul(ip, wvp);\n";
        s += "    float3 vp = mul(ip, wv).xyz;\n";
        s += "    float3 vn = mul(float4(" + v(2, "float4(0,0,0,0)") + ".xyz, 0), wvn).xyz;\n";
        if (f.light & 8) s += "    vn = dot(vn, vn) > 0 ? normalize(vn) : vn;\n";
        if ((regs >> 2) & 1) s += "    oNrm = float4(vn, 1);\n";
    }
    if (lit) {
        // D3DMCS: 1 the vertex diffuse, 2 its specular, else the material
        auto src = [&](int field, const char* mat) {
            uint32_t m = (f.light >> (8 + field * 2)) & 3;
            if (m == 1 && ((regs >> 3) & 1)) return std::string("i.v3");
            if (m == 2 && ((regs >> 4) & 1)) return std::string("i.v4");
            return std::string(mat);
        };
        s += "    float4 md = " + src(0, "mat[0]") + ", ms = " + src(1, "mat[2]") + ", ma = " + src(2, "mat[1]") +
             ", me = " + src(3, "mat[3]") + ";\n";
        s += "    float3 la = 0, ld = 0, ls = 0;\n";
        s += (f.light & 4) ? "    float3 eye = -normalize(vp);\n" : "    float3 eye = float3(0, 0, 1);\n";
        for (int n = 0; n < 8; n++) {
            uint32_t type = (f.types >> (n * 2)) & 3;  // D3DLIGHTTYPE: 1 point, 2 spot, 3 directional
            if (!type) continue;
            int b = n * 7;
            s += "    {\n        float3 l;\n        float att = 1;\n";
            if (type == 3) {
                s += F("        l = -normalize(lt[%d].xyz);\n", b + 4);
            } else {
                s += F("        float3 d = lt[%d].xyz - vp;\n        float dist = length(d);\n        l = d / max(dist, 1e-6);\n", b + 3);
                s += F("        att = dist > lt[%d].w ? 0 : 1 / max(lt[%d].x + lt[%d].y * dist + lt[%d].z * dist * dist, 1e-6);\n", b + 3, b + 5,
                       b + 5, b + 5);
                if (type == 2) {
                    s += F("        float rho = dot(-l, normalize(lt[%d].xyz));\n", b + 4);
                    s += F("        att *= rho > lt[%d].x ? 1 : rho <= lt[%d].y ? 0 : pow(saturate((rho - lt[%d].y) / (lt[%d].x - lt[%d].y)), lt[%d].w);\n",
                           b + 6, b + 6, b + 6, b + 6, b + 6, b + 4);
                }
            }
            s += F("        la += att * lt[%d].rgb;\n", b + 2);
            s += "        float nl = dot(vn, l);\n";
            s += F("        ld += att * lt[%d].rgb * max(nl, 0);\n", b);
            if (f.light & 2) s += F("        if (nl > 0) ls += att * lt[%d].rgb * pow(max(dot(vn, normalize(l + eye)), 0), mat[4].x);\n", b + 1);
            s += "    }\n";
        }
        s += "    oD0 = float4(me.rgb + ma.rgb * (amb.rgb + la) + md.rgb * ld, md.a);\n";
        s += (f.light & 2) ? "    oD1 = float4(ms.rgb * ls, ms.a);\n" : "    oD1 = float4(0,0,0,0);\n";
    } else {
        s += "    oD0 = " + v(3, "float4(1,1,1,1)") + ";\n";
        s += "    oD1 = " + v(4, "float4(0,0,0,0)") + ";\n";
    }
    s += "    oB0 = oD0;\n    oB1 = oD1;\n";
    for (int t = 0; t < 4; t++) {
        uint32_t u = f.tex[t], set = u & 3, gen = (u >> 4) & 7, count = (u >> 8) & 7, size = (u >> 12) & 7;
        std::string in = v(9 + int(set), "float4(0,0,0,1)");
        if (pretransformed || (!gen && !count)) {
            s += F("    oT%d = %s;\n", t, in.c_str());
            continue;
        }
        // generated coordinates are view space; a transform takes the set with 1 after its last element
        std::string c = gen == 1 ? "float4(vn, 1)" : gen == 2 ? "float4(vp, 1)" : gen == 3 ? "float4(reflect(normalize(vp), vn), 1)"
                        : size == 1 ? F("float4(%s.x, 1, 0, 0)", in.c_str()) : size == 2 ? F("float4(%s.xy, 1, 0)", in.c_str())
                        : size == 3 ? F("float4(%s.xyz, 1)", in.c_str()) : in;
        if (!count) {
            s += F("    oT%d = %s;\n", t, c.c_str());
            continue;
        }
        s += F("    {\n        float4 tc = mul(%s, tm[%d]);\n", c.c_str(), t);
        if (u & 0x800) s += F("        oT%d = float4(tc.xy, tc.z, tc[%u]);\n", t, std::min<uint32_t>(count, 4) - 1);
        else s += F("        oT%d = float4(tc.xy, %s, 1);\n", t, count >= 3 ? "tc.z" : "0");
        s += "    }\n";
    }
    s += "    oFog = " + v(5, "float4(0,0,0,0)") + ";\n";
    s += (regs & 1) ? "#define SWAY_POS i.v0\n" : "#define SWAY_POS float4(0, 0, 0, 0)\n";
    s += (regs & 4) ? "#define SWAY_U i.v2.x\n" : "#define SWAY_U 0.0\n";
    if (pretransformed) return s + kVsEpilogue;
    s += R"(
    VOut o;
    o.wake_world = WakeWorld(cp);
    cp.xy += WakeShift(cp,o.wake_world);  // a blended effect stirred by a plane's wake, as kVsEpilogue's
    cp.xy += FoliageShift(cp, SWAY_POS.xyz, SWAY_U);
    // like the pretransformed ones, target sized passes end half a console pixel short of the far edges
    float2 sp = (float2(cp.x, -cp.y) / cp.w + 1) * 0.5 * surf.xy;
    if (surf.w == 0 && abs(sp.x - (surf.x - 0.5)) < 1e-3) cp.x = cp.w;
    if (surf.w == 0 && abs(sp.y - (surf.y - 0.5)) < 1e-3) cp.y = -cp.w;
    cp.xy += jitter.xy * cp.w;
    o.pos = cp;
    o.d0 = saturate(oD0);
    o.d1 = saturate(oD1);
    o.b0 = o.d0;
    o.b1 = o.d1;
    o.tc0 = oT0;
    o.tc1 = oT1;
    o.tc2 = oT2;
    o.tc3 = oT3;
    o.fogamt = fogfactor(abs(cp.z));
    o.vnrm = oNrm;
    return o;
}
)";
    return s;
}

std::string PixelHlsl(const PixelKey& k) {
    std::string s = Common();
    s += PsHelpers();
    for (int i = 0; i < 4; i++) {
        const TexInfo& t = k.tex[i];
        const char* type = t.shadow ? "Texture2D<float>" : t.kind == kTex3D ? "Texture3D" : t.kind == kTexCube ? "TextureCube" : "Texture2D";
        s += F("%s tex%d : register(t%d);\n%s smp%d : register(s%d);\n", type, i, i, t.shadow ? "SamplerComparisonState" : "SamplerState", i, i);
    }
    for (const auto& t : k.tex) {
        if (t.flags >> kMarkerShift) {
            s += kMarkerHlsl;
            break;
        }
    }
    for (const auto& t : k.tex) {
        if (t.art) {
            s += kHudArtHlsl;
            break;
        }
    }
    if (k.text_stages & 0xFFF0u) s += R"(
// HD 2D (text_stages bits 4-7, a shape's 8-11, flat colour art's 12-15): a premultiplied Catmull-Rom bicubic
// of the texels at the screen's resolution, its colours exactly the texture's (no dark or light fringes), and for a
// shape (glyphs, frames, symbols) its alpha's half way line redrawn sharp, one screen pixel of antialiasing; for flat
// colour art (shape 2: the title's start prompt and rating badge) its colours' edges too. Shrunk on screen: the mips
float hudAlphaAt(Texture2D t, SamplerState s, float2 uv, float2 gx, float2 gy) {
    return t.SampleGrad(s, uv, gx, gy).a;
}
float4 hudSharp(Texture2D t, SamplerState s, float2 uv, float shape) {
    uint tw, th;
    t.GetDimensions(tw, th);
    float2 size = float2(max(tw, 1u), max(th, 1u));
    float2 p = uv * size - .5, f = frac(p);
    float2 gx = ddx(uv), gy = ddy(uv);
    float2 fw = fwidth(p);
    float texels = max(fw.x, fw.y);  // texels a screen pixel
    float4 mip = t.Sample(s, uv);
    int2 base = int2(floor(p)) - 1, hi = int2(size) - 1;
    // clamped inside the picture, wrapped where it repeats (a scrolling radar or map)
    bool wrap = any(uv < -0.01) || any(uv > 1.01);
    float2 w[4] = {f*(-.5+f*(1-.5*f)), 1+f*f*(-2.5+1.5*f), f*(.5+f*(2-1.5*f)), f*f*(-.5+.5*f)};
    float4 c = 0;
    float amin = 1, amax = 0;  // the alpha's range over the centre 2x2 texels: an edge's two sides
    float lmin = 2, lmax = -1;  // and their darkest and brightest colours (flat colour art)
    float3 cdark = 0, clight = 0;
    // flat colour art's brightness through a cubic B-spline (smooth, no overshoot): its half way line runs straight
    // along a slanted or curved edge, not in the texels' steps
    float2 b[4] = {(1-f)*(1-f)*(1-f)/6, (4-6*f*f+3*f*f*f)/6, (1+3*f+3*f*f-3*f*f*f)/6, f*f*f/6};
    float lb = 0;
    [unroll] for (int y = 0; y < 4; ++y) {
        [unroll] for (int x = 0; x < 4; ++x) {
            int2 q = base + int2(x, y);
            q = clamp(wrap ? q - int2(floor(float2(q) / size) * size) : q, int2(0, 0), hi);
            float4 v = t.Load(int3(q, 0));
            c += float4(v.rgb * v.a, v.a) * (w[x].x * w[y].y);
            lb += dot(v.rgb, float3(.299, .587, .114)) * (b[x].x * b[y].y);
            if (x == 1 || x == 2) if (y == 1 || y == 2) {
                amin = min(amin, v.a); amax = max(amax, v.a);
                float l = dot(v.rgb, float3(.299, .587, .114));
                if (v.a > .5 && l < lmin) { lmin = l; cdark = v.rgb; }
                if (v.a > .5 && l > lmax) { lmax = l; clight = v.rgb; }
            }
        }
    }
    float a0 = saturate(c.a);
    float3 rgb = c.a > 1e-3 ? saturate(c.rgb / c.a) : mip.rgb;
    // shown at about its size or smaller the bicubic of level 0 aliases: toward the mips
    float small = smoothstep(0.9, 1.4, texels);
    rgb = lerp(rgb, mip.rgb, small);
    a0 = lerp(a0, mip.a, small);
    if (shape <= 0) {
        // a picture (radar, map, panel art): the bicubic as it is
        return float4(rgb, a0);
    }
    // a shape (glyphs, frames, symbols, needles, icons): the edge between its two sides' alphas drawn sharp at the
    // screen's resolution, one screen pixel of antialiasing; a translucent face keeps its own alpha (an edge from
    // 0 to 0.4 sharpens to 0.4, never to 1), and flat areas are untouched
    float range = amax - amin;
    float aw = max(fwidth(a0), 1e-3);
    float a = amin + range * saturate((a0 - (amin + 0.5 * range)) / aw + 0.5);
    float k = saturate(2.5 - texels) * smoothstep(0.1, 0.3, range);
    if (shape > 1.5 && lmax > lmin) {
        // flat colour art: where two colours meet, the edge half way between their brightness drawn sharp and the
        // sides their own colours; a soft gradient (a glow) or an even patch keeps the bicubic
        float lr = lmax - lmin;
        float t = saturate((lb - (lmin + 0.5 * lr)) / max(fwidth(lb), 1e-3) + 0.5);
        float kc = saturate(2.5 - texels) * smoothstep(0.08, 0.25, lr);
        rgb = lerp(rgb, lerp(cdark, clight, t), kc);
    }
    return float4(rgb, lerp(a0, a, k));
}
)";
    if (k.text_stages & 0xFu) s += R"(
float4 hudText(Texture2D t, float2 uv, float2 size) {
    // Cubic coverage, with no video deinterlacing. Filter colour in premultiplied space.
    float2 p = uv * size - .5, f = frac(p);
    int2 base = int2(floor(p)) - 1;
    float2 w[4] = {f*(-.5+f*(1-.5*f)), 1+f*f*(-2.5+1.5*f),
                   f*(.5+f*(2-1.5*f)), f*f*(-.5+.5*f)};
    float4 c = 0;
    [unroll] for (int y=0; y<4; ++y) {
        [unroll] for (int x=0; x<4; ++x) {
            float4 v = t.Load(int3(clamp(base+int2(x,y), int2(0,0), int2(size)-1),0));
            c += float4(v.rgb*v.a,v.a)*w[x].x*w[y].y;
        }
    }
    float zoom = saturate(1-length(fwidth(p))*.7);
    return saturate(float4(c.rgb/max(.001,c.a), c.a + zoom*.45*c.a*(1-c.a)*(2*c.a-1)));
}
)";
    if (k.ground_cover) {
        s += F("#define VEG_CLASS %u\n", k.ground_cover >> kCoverClass);
        s += kGroundNoiseHlsl;
        s += vegetation::hlsl::kClassify;
        s += vegetation::hlsl::kMossMaterial;
        s += kGroundCoverHlsl;
    }
    if (k.leaves) s += kLeafHlsl;
    if (k.cloud) s += R"(
float BankHash(float3 p) {
    p = frac(p * float3(.1031, .1030, .0973));
    p += dot(p, p.yzx + 33.33);
    return frac((p.x + p.y) * p.z);
}
float BankNoise(float3 p) {
    float3 b = floor(p), f = frac(p);
    f = f*f*(3-2*f);
    float4 a = float4(BankHash(b), BankHash(b+float3(1,0,0)), BankHash(b+float3(0,1,0)), BankHash(b+float3(1,1,0)));
    b.z += 1;
    float4 c = float4(BankHash(b), BankHash(b+float3(1,0,0)), BankHash(b+float3(0,1,0)), BankHash(b+float3(1,1,0)));
    float4 z = lerp(a,c,f.z);
    return lerp(lerp(z.x,z.y,f.x), lerp(z.z,z.w,f.x), f.y);
}
// The original vertices provide motion, projection and scale. The texture
// contributes only a coverage envelope, never the old cloud colour.
float4 MarchBank(float2 uv, float mask, float seed) {
    if (mask < 0.004) return 0;
    float3 pos = float3(uv * (seed == 4 ? 18 : 5), seed*13);
    float3 light = normalize(float3(sunfx.xy, .65));
    float tr = 1, radiance = 0;
    [loop] for (int j=0; j<8; ++j) {
        float h = (j+.5)*.25-1;
        float3 q = pos + float3(.32*h, .14*h, 1.8*h);
        float shape = BankNoise(q);
        float d = saturate(mask*1.35 + shape*.78 + BankNoise(q*2.83)*.32 - .86 - h*h*.69);
        float a = 1-exp(-d*.49);
        float shade = exp(-2.6*max(0, BankNoise(q+light*.62)+.4*d-.36));
        radiance += tr*a*(.52+.38*shade-.08*h);
        tr *= 1-a;
    }
    float3 hue = lerp(float3(.96,.98,1), float3(.18,.24,.34), saturate(sunfx.z));
    float lighting = radiance / max(.0001, 1-tr);
    float3 painted = sunfx2.rgb * clamp(.48 + .70 * lighting, .72, 1.10);
    float3 colour = lerp(hue * lighting, painted, saturate(sunfx2.w));
    return float4(colour, (1-tr)*mask*(.34+.52*saturate(sunfx.w)));
}
)";
    const bool env_pass = k.env_block && !(k.env_block & kEnvOpaque) && !k.env;
    if (k.env || env_pass) s += kEnvHlsl;
    // the scene's depth before the 3D particles, which collide with it
    if (k.soft) s += "Texture2D<float> soft_depth : register(t4);\n";
    if (k.volume) s += k.soft ? std::string("#define PV_DEPTH 1\n") + kVolumeHlsl : std::string(kVolumeHlsl);
    if (k.fxlook & 15) s += FxLookHlsl();
    if (k.material) {
        if (k.material & kMaterialAuto) s += "\n#define RS_DIFFUSE_MATERIAL 1\n";
        s += kMaterialHlsl;
    }
    if (k.pom) s += R"(
float2 traceRelief(float2 uv, float4 pos) {
    float2 dx = ddx(uv), dy = ddy(uv);
    float z = rcp(max(pos.w, 1e-6));
    float2 screen = pos.xy * matc[0].zw - 1;
    float3 p = float3(screen.x, -screen.y, 1) * float3(matc[0].xy, 1) * z;
    float3 px = ddx(p), py = ddy(p);
    float det = dx.x*dy.y - dy.x*dx.y;
    float3 n = cross(px, py);
    float fade = 1 - smoothstep(90.0, 320.0, z);
    if (fade <= 0 || abs(det) < 1e-12 || dot(n,n) < 1e-22) return 0;
    n = normalize(n);
    float3 v = normalize(-p);
    float facing = abs(dot(n, v));
    float3 t = normalize((px*dy.y - py*dx.y) * sign(det));
    float3 b = cross(n,t) * sign(det);
    // A bounded ray in the local UV frame. Fade out on edge-on triangles.
    float2 ray = -float2(dot(v,t), dot(v,b)) * abs(surface_params.z)
               * fade * smoothstep(.06, .25, facing) / max(.32, facing);
    int steps = max(4, (int)round(lerp(surface_params.w, 4.0, facing)));
    float2 start = uv - ray*.5;
    float prev = 0;
    float hit = 1;
    [loop] for (int j = 0; j <= steps; ++j) {
        float layer = float(j)/steps;
        float3 rgb = tex0.SampleGrad(smp0, start + layer*ray, dx, dy).rgb;
        float height = saturate(dot(rgb, float3(.299, .587, .114)));
        float delta = layer - (surface_params.z < 0 ? height : 1-height);
        if (delta >= 0) {
            hit = j == 0 ? 0 : layer - delta / max(delta-prev, 1e-5) / steps;
            break;
        }
        prev = delta;
    }
    return ray * (hit-.5);
}
)";
    {
        std::string entry = k.haze ? "float4 main(VOut i, bool front : SV_IsFrontFace, out float4 haze : SV_Target1) : SV_Target0 {\n"
         : k.env ? "EnvOut main(VOut i, bool front : SV_IsFrontFace) {\n"
         : (k.material & kMaterialOut) ? "MatOut main(VOut i, bool front : SV_IsFrontFace) {\n"
                                       : (k.soft & kSoftGlow)
                                       // a glow: its depth pulled toward the camera, tested by the hardware as usual
                                       ? "float4 main(VOut i, bool front : SV_IsFrontFace, out float glow_depth : SV_Depth) : SV_Target {\n"
                                       : "float4 main(VOut i, bool front : SV_IsFrontFace) : SV_Target {\n";
        // the tall grass mask after the colour (and the haze's or the material's target)
        if (k.ground_cover && k.grass_out) {
            size_t at = entry.find("SV_IsFrontFace") + std::strlen("SV_IsFrontFace");
            entry.insert(at, F(", out uint2 grass_mask : SV_Target%u", k.grass_out));
            entry += "    grass_mask = uint2(0, 0);\n";
        }
        // a 3D particle: which of the draw's triangles (each particle its own look); FXC wants it before the face
        if (k.volume) {
            size_t at = entry.find("bool front : SV_IsFrontFace");
            entry.insert(at, "uint pv_prim : SV_PrimitiveID, ");
        }
        s += entry;
    }
    s += "    float4 tc0 = i.tc0, tc1 = i.tc1, tc2 = i.tc2, tc3 = i.tc3;\n";
    if (k.alphatest && !k.cloud) s += R"(
    float maskCoverage = 0;
    if (alpha_distance.y > 0) {
        int stage = int(alpha_distance.x);
        float4 uv = stage == 0 ? tc0 : stage == 1 ? tc1 : stage == 2 ? tc2 : tc3;
        float2 texel = uv.xy * texsize[stage].xy / (abs(uv.w)>1e-6 ? uv.w : 1.0);
        float footprint = max(length(ddx(texel)),length(ddy(texel)));
        maskCoverage = smoothstep(1.0,4.0,footprint) * alpha_distance.y;
    }
)";
    if (k.pom) {
        // Apply before both guest shader paths so materials and diffuse stay aligned.
        if (k.programmable || (k.proj & 1))
            s += "    tc0.xy += tc0.w * traceRelief(tc0.xy / (abs(tc0.w) > 1e-6 ? tc0.w : 1.0) + texsize[0].zw, i.pos);\n";
        else
            s += "    tc0.xy += traceRelief(tc0.xy + texsize[0].zw, i.pos);\n";
    }
    s += k.two_sided ? "    float4 v0 = front ? i.d0 : i.b0, v1 = front ? i.d1 : i.b1;\n" : "    float4 v0 = i.d0, v1 = i.d1;\n";
    s += "    if (misc.w == 0) v1 = float4(0, 0, 0, 1);\n";
    s += "    float4 fogin = float4(fogcolor.rgb, saturate(i.fogamt));\n";
    std::string body;
    if (k.programmable) {
        for (int i = 0; i < 4; i++) {
            body += TexFetch(k, i);
            if ((k.ground_cover & kCoverStage) == unsigned(i)+1) body += F("float3 groundAlbedo = t%d.rgb;\n", i);
            body += Hooks().Fetched(k.tex[i], i);
        }
        for (int i = 0; i < 4; i++) {
            uint32_t m = (k.tex_modes >> (i * 5)) & 0x1F;
            bool fetch = m && m != 4 && m != 5 && m != 0xA && m != 0x11;
            if (fetch && ((k.alphakill >> i) & 1)) body += F("if (t%d.a == 0) discard;\n", i);
        }
        uint32_t mode0 = k.tex_modes & 0x1F;
        body += F("float4 r0 = float4(0, 0, 0, %s), r1 = 0;\n", mode0 ? "t0.a" : "1");
        Ps ps{k};
        uint32_t n = std::min<uint32_t>(k.count & 0xFF, 8);
        for (uint32_t st = 0; st < n; st++) {
            ps.stage = int(st);
            ps.code += "{\n";
            std::string wc = ps.Stage(k.rgb_in[st], k.rgb_out[st], false);
            std::string wa = ps.Stage(k.a_in[st], k.a_out[st], true);
            ps.code += wc + wa + "}\n";
        }
        body += ps.code;
        if (k.final_abcd || k.final_efg) {
            ps.stage = 8;
            uint32_t fl = k.final_efg & 0xFF;
            ps.clamp_sum = fl & 0x80;
            ps.inv_v1 = fl & 0x40;
            ps.inv_r0 = fl & 0x20;
            ps.e = ps.Input(ParseIn(k.final_efg >> 24), false);
            ps.f = ps.Input(ParseIn((k.final_efg >> 16) & 0xFF), false);
            std::string A = ps.Input(ParseIn(k.final_abcd >> 24), false), B = ps.Input(ParseIn((k.final_abcd >> 16) & 0xFF), false),
                        C = ps.Input(ParseIn((k.final_abcd >> 8) & 0xFF), false), D = ps.Input(ParseIn(k.final_abcd & 0xFF), false),
                        G = ps.Input(ParseIn((k.final_efg >> 8) & 0xFF), true);
            body += "float4 outc;\n";
            body += "outc.rgb = " + D + " + lerp(" + C + ", " + B + ", " + A + ");\n";
            body += "outc.a = " + G + ";\n";
        } else {
            // the final combiner reads r0 unsigned, a negative alpha reaches the alpha test as 0
            body += "float4 outc = float4(lerp(fogin.rgb, saturate(r0.rgb), fogin.a), saturate(r0.a));\n";
        }
    } else {
        body += "float4 cur = v0, tmp = 0;\n";
        // D3DTOP_BUMPENVMAP (25) and BUMPENVMAPLUMINANCE (26) at stage i: its texture is the du dv map, taken through
        // stage i's matrix into an offset on stage i + 1's coordinates (in that stage's units, texels for linear
        // textures); the luminance form also scales stage i + 1's texel; the bump stage passes the colour on
        uint32_t bumped = 0;  // the previous stage was a bump stage: 25 or 26
        for (int i = 0; i < 4; i++) {
            const uint32_t* f = k.ff[i];
            if (f[0] <= 1) break;
            const TexInfo& t = k.tex[i];
            std::string base = (k.proj >> i) & 1 ? F("tc%d.xy / tc%d.w", i, i) : F("tc%d.xy", i);
            if (bumped) base = F("(%s + float2(dot(bumpmat[%d].xz, duv%d), dot(bumpmat[%d].yw, duv%d)))", base.c_str(), i - 1, i - 1, i - 1, i - 1);
            std::string uv = TexUv(t, i, base);
            std::string cube;
            if (t.shadow)
                body += F("float4 t%d = shadow(tex%d, smp%d, ", i, i, i) + TexUv(t, i, F("tc%d.xy / tc%d.w", i, i)) +
                        F(", tc%d.z / tc%d.w, %d, i.pos.xy, texsize[%d].xy);\n", i, i, t.shadow, i);
            else if (t.kind == kTex2D && t.art)
                body += F("float4 t%d = hudArt(%s, %u);\n", i, uv.c_str(), unsigned(t.art));
            else if (t.kind == kTex2D && (k.text_stages & (1u << i)))
                body += F("float4 t%d = hudText(tex%d, %s, texsize[%d].xy);\n", i, i, uv.c_str(), i);
            else if (t.kind == kTex2D && (k.text_stages & (16u << i)) && !(t.flags >> kMarkerShift))
                body += F("float4 t%d = hudSharp(tex%d, smp%d, %s, %s);\n", i, i, i, uv.c_str(),
                          (k.text_stages & (4096u << i)) ? "2.0" : (k.text_stages & (256u << i)) ? "1.0" : "0.0");
            else if (t.kind == kTex2D && (t.flags >> kMarkerShift))
                body += F("float4 t%d = hudMarker(%s, %u);\n", i, uv.c_str(), unsigned(t.flags >> kMarkerShift));
            else if (t.kind == kTex2D && (t.flags & kTexWide))
                body += F("float4 t%d = spreadtap(tex%d, smp%d, %s, spread[%d], %s);\n", i, i, i, uv.c_str(), i, Hooks().ReadScale(t).c_str());
            else if (t.kind == kTex2D && (t.flags & kTexUpscale))
                body += F("float4 t%d = upscale(tex%d, %s, texsize[%d].xy);\n", i, i, uv.c_str(), i);
            else if (t.kind == kTex2D) body += F("float4 t%d = tex%d.Sample(smp%d, %s);\n", i, i, i, uv.c_str());
            else if (t.kind == kTexCube && (k.env & kEnvStageMask) == uint32_t(i) + 1)
                body += F("float4 t%d = envpick(tex%d.Sample(smp%d, tc%d.xyz), tc%d.xyz);\n", i, i, i, i, i);
            else if (std::string b; t.kind == kTexCube && !(b = EnvBlockSample(k, i, F("tc%d.xyz", i))).empty())
                body += F("float4 t%d = %s;\n", i, b.c_str());
            else if (t.kind == kTexCube && !(cube = Hooks().Cube(t, i, F("tc%d.xyz", i))).empty()) body += F("float4 t%d = %s;\n", i, cube.c_str());
            else if (t.kind) body += F("float4 t%d = tex%d.Sample(smp%d, tc%d.xyz);\n", i, i, i, i);
            else body += F("float4 t%d = float4(1,1,1,1);\n", i);
            if ((k.ground_cover & kCoverStage) == unsigned(i)+1) body += F("float3 groundAlbedo = t%d.rgb;\n", i);
            body += Hooks().Fetched(t, i);
            if (bumped == 26) body += F("t%d *= saturate(lum%d);\n", i, i - 1);
            bumped = 0;
            if ((k.alphakill >> i) & 1) body += F("if (t%d.a == 0) discard;\n", i);
            const char* dst = f[8] == 5 ? "tmp" : "cur";
            if ((f[0] == 25 || f[0] == 26) && i < 3) {
                bumped = f[0];
                if (SignedBump(k, uint32_t(i)))
                    body += F("float2 duv%d = sbump(tex%d, smp%d, %s);\n", i, i, i, uv.c_str());
                else
                    body += F("float2 duv%d = sbyte(t%d.bgr, 0, 256, 127).xy;\n", i, i);
                // luminance in red (X8L8V8U8 is X8R8G8B8 on the console), unsigned
                if (bumped == 26) body += F("float lum%d = t%d.r * bumplum[%d].x + bumplum[%d].y;\n", i, i, i, i);
                std::string a = f[4] <= 1 ? std::string("cur.a") : FfOp(f[4], FfArg(f[5], i, true), FfArg(f[6], i, true), FfArg(f[7], i, true), i, true);
                body += F("%s = float4(cur.rgb, saturate(%s));\n", dst, a.c_str());
                continue;
            }
            std::string rgb = FfOp(f[0], FfArg(f[1], i, false), FfArg(f[2], i, false), FfArg(f[3], i, false), i, false);
            std::string a = f[4] <= 1 ? std::string("cur.a") : FfOp(f[4], FfArg(f[5], i, true), FfArg(f[6], i, true), FfArg(f[7], i, true), i, true);
            body += F("{ float3 c3 = saturate(%s); float c1 = saturate(%s); %s = float4(c3, c1); }\n", rgb.c_str(), a.c_str(), dst);
        }
        body += "cur.rgb = saturate(cur.rgb + v1.rgb);\n";
        body += "float4 outc = float4(lerp(fogin.rgb, cur.rgb, fogin.a), cur.a);\n";
    }
    if (k.env) {
        // the cube texel white, then black: the second is drawn, the difference is the game's weight of the shine
        body = "float4 env_hi;\n{\nenv_sel = 1;\n" + body + "env_hi = outc;\n}\nenv_sel = 0;\n" + body;
        body += "float3 env_w = max(env_hi.rgb - outc.rgb, 0);\n";
        // blended by its alpha: that much of the shine reaches the target
        if (k.env & kEnvAlphaBlend) body += "env_w *= saturate(outc.a);\n";
        if (k.env & kEnvInvAlphaBlend) body += "env_w *= saturate(1 - outc.a);\n";
        // a modulating pass: drawn with the cube at its neutral, so the target keeps its colour
        if (k.env & kEnvModulate)
            body += F("outc.rgb = saturate(outc.rgb + env_w * %s);\n", k.env & kEnvModulate2x ? "0.5" : "1.0");
    } else if (env_pass) {
        // the game's shine or lighting pass blocked: drawn with the cube black, a modulating pass with it at its
        // neutral (the white minus black difference added back), so nothing of the game's cube reaches the target
        if (k.env_block & kEnvModulate) {
            body = "float4 env_hi;\n{\nenv_sel = 1;\n" + body + "env_hi = outc;\n}\nenv_sel = 0;\n" + body;
            body += F("outc.rgb = saturate(outc.rgb + max(env_hi.rgb - outc.rgb, 0) * %s);\n",
                      k.env_block & kEnvModulate2x ? "0.5" : "1.0");
        } else {
            body = "env_sel = 0;\n" + body;
        }
    }
    if (k.cloud) {
        // Replace the colour combiner and alpha test, keeping the game's fade.
        body = F("float4 outc = MarchBank(tc0.xy, saturate(tex0.Sample(smp0, tc0.xy).a), %u.0);\n", k.cloud);
        if (k.cloud != 4) body += "outc.a *= saturate(v0.a);\n";
    } else if (k.alphatest && !k.volume) body += "alphatest(outc.a, maskCoverage, i.pos.xy);\n";  // a volume's own edge
    if (k.volume) body += "float pv_scene = 1e9;\n";
    if (k.fxlook & 15) {
        // the Red Skies look on the game effects it leaves the game to place (PixelKey::fxlook, FxLookHlsl): drawn
        // from where each pixel lies on the game's card (its texture coordinates), placed, turned and moved by the
        // game as Crimson Skies does. A source of ONE (fxlook 16): the colour premultiplied by the shape
        const std::string raw = (k.programmable || (k.proj & 1)) ? "tc0.xy / tc0.w" : "tc0.xy";
        body += F("outc = FxLook(%uu, %s, i.d0, i.pos.w, windv[1].y, sunfx.xy, sunfx2.rgb, tex0, smp0);\n", k.fxlook & 15,
                  raw.c_str());
        if (k.fxlook & 16) body += "outc.rgb *= outc.a;\n";
    }
    if (k.soft) {
        // the scene's distance here from the depth copy. A z buffer reversed: d = 1 - z/w ~ near / w, so
        // w_scene = w * d / d_scene. A w buffer: d = zparams.x * (zparams.y / w - 1), so w = x y / (d + x).
        // Each sprite taken as a round puff of smoke or fire, not a flat card: it has depth behind its plane, 2% of the
        // distance (2 to 40 units) times the setting (zparams.w), deepest where it is densest and thin at its fringe.
        // Where a surface cuts through it, it fades by how much of that depth is left in front of the surface, so the
        // contact follows the puff's own shape instead of a straight band, and its wisps fade before its core. A puff
        // the camera is inside of (it covers the screen) fades too. In front of the sky (d 0) whole
        std::string dens = (k.soft & (kSoftAlpha)) ? "saturate(outc.a)"
                           : (k.soft & (kSoftMul | kSoftMul2)) ? "saturate(abs(outc.r - %N) + abs(outc.g - %N) + abs(outc.b - %N))"
                                                              : "saturate(max(outc.r, max(outc.g, outc.b)))";
        const char* neutral = (k.soft & kSoftMul2) ? "0.5" : "1.0";
        for (size_t at; (at = dens.find("%N")) != std::string::npos;) dens.replace(at, 2, neutral);
        body += "{\n"
                "    float sd = soft_depth.Load(int3(i.pos.xy, 0));\n"
                "    float wf = max(i.pos.w, 1e-4);\n"
                "    float ws = zparams.x != 0 ? zparams.x * zparams.y / max(sd + zparams.x, 1e-12)\n"
                "                              : wf * i.pos.z / max(sd, 1e-12);\n"
                "    float depth = clamp(wf * 0.02, 2.0, 40.0) * (zparams.w > 0 ? zparams.w : 1.0);\n"
                "    float dens = " + dens + ";\n"
                "    float deep = depth * (0.35 + 0.65 * sqrt(dens));\n"
                "    float fade = sd <= 0 ? 1 : saturate((ws - wf) / deep);\n";
        if (k.soft & kSoftGlow)
            body += "    float gr = max(-zparams.w, 0.5);\n"
                    "    fade = sd <= 0 ? 1 : saturate((ws - wf + gr) / gr);\n"
                    // the depth of the place gr nearer along the view: what stands in front of the light still hides
                    // it by the depth test, the wing or wall the light is on does not cut it
                    "    float wp = max(wf - gr, wf * 0.05);\n"
                    "    glow_depth = zparams.x != 0 ? saturate(zparams.x * (zparams.y / wp - 1)) : saturate(i.pos.z * wf / wp);\n";
        body += "    fade = fade * fade * (3 - 2 * fade);\n"
                "    fade *= saturate((wf - 1.0) / max(deep, 2.0));\n";
        if (k.volume) body += "    pv_scene = sd <= 0 ? 1e9 : ws;\n";
        if (k.soft & kSoftAlpha) body += "    outc.a *= fade;\n";
        if (k.soft & kSoftColour) body += "    outc.rgb *= fade;\n";
        if (k.soft & (kSoftMul | kSoftMul2)) body += F("    outc.rgb = lerp(%s, outc.rgb, fade);\n", neutral);
        body += "}\n";
    }
    if (k.volume) {
        const bool tex2d = k.tex[0].kind == kTex2D && !k.tex[0].shadow;
        std::string uv = tex2d ? TexUv(k.tex[0], 0, (k.programmable || (k.proj & 1)) ? "tc0.xy / tc0.w" : "tc0.xy")
                               : std::string("float2(0.5, 0.5)");
        body += "outc = ParticleVolume(outc, i.pos, i.d0, " + uv + ", pv_scene, pv_prim);\n";
    }
    // the tall grass and moss take their colour from the ground as the game lit it and fogged it, before the relief,
    // the material's highlights and reflections and the ground cover's painted blades: those follow the eye (the
    // sun's glint and the sky's reflection slide over the ground as the camera turns, the relief fades with the
    // distance) or the wind, and read under a root they made the 3D blades' colours ripple as the camera moved
    if (k.ground_cover) body += "float3 grassBase = outc.rgb;\n";
    if (k.relief) {
        // surface detail: the texture's brightness as height, its slope over a texel along u and v turned to screen
        // space by the coordinates' derivatives; the side of a bump facing the sun on screen brighter, the other darker.
        // Fog fades it out
        std::string uv = TexUv(k.tex[0], 0, (k.programmable || (k.proj & 1)) ? "tc0.xy / tc0.w" : "tc0.xy");
        body += "{\n"
                "    float2 ruv = " + uv + ";\n"
                "    float2 rdx = ddx(ruv), rdy = ddy(ruv);\n"
                "    float2 tx = 1.0 / max(texsize[0].xy, 1);\n"
                "    if (sunfx.w != 0) {\n"
                "        uint rw, rh; tex0.GetDimensions(rw, rh);\n"
                "        tx = abs(sunfx.w) / max(float2(rw, rh), 1);\n"
                "    }\n"
                "    const float3 L3 = float3(0.299, 0.587, 0.114);\n"
                "    float hu = dot(tex0.SampleGrad(smp0, ruv + float2(tx.x, 0), rdx, rdy).rgb, L3) - dot(tex0.SampleGrad(smp0, ruv - float2(tx.x, 0), rdx, rdy).rgb, L3);\n"
                "    float hv = dot(tex0.SampleGrad(smp0, ruv + float2(0, tx.y), rdx, rdy).rgb, L3) - dot(tex0.SampleGrad(smp0, ruv - float2(0, tx.y), rdx, rdy).rgb, L3);\n"
                "    float2 dh = float2(hu, hv) * 0.5;\n"
                "    float2 gs = float2(dot(dh, rdx / tx), dot(dh, rdy / tx));\n"
                "    float gl = length(gs);\n"
                "    float2 dir = gl > 1e-6 ? gs / gl : float2(0, 0);\n"
                "    float shade = clamp(1 - sunfx.z * 3.0 * length(dh) * dot(dir, sunfx.xy), 0.65, 1.35);\n"
                // Relief inferred from albedo is not a band-limited normal map. Fade the extra light
                // when a pixel covers several source texels (also with the modern fog replacing fogin).
                "    if (sunfx.w != 0) {\n"
                "        float3 N = normalize(float3(-dir * length(dh) * sign(sunfx.w) * sunfx.z * 4, 1));\n"
                "        shade = clamp(N.z + dot(N.xy, sunfx.xy) * 0.75, 0.5, 1.4);\n"
                "    }\n"
                "    float footprint = max(length(rdx / tx), length(rdy / tx));\n"
                "    float detail = 1 - smoothstep(0.75, 3.0, footprint);\n"
                "    outc.rgb = saturate(outc.rgb * lerp(1, shade, saturate(fogin.a) * detail));\n"
                "}\n";
    }
    if (k.material) {
        std::string uv = TexUv(k.tex[0], 0, (k.programmable || (k.proj & 1)) ? "tc0.xy / tc0.w" : "tc0.xy");
        body += "float3 mat_n; float mat_r, mat_m;\n"
                "outc.rgb = material(outc.rgb, " + uv + ", i.pos, saturate(fogin.a), smp0, mat_n, mat_r, mat_m, i.vnrm);\n";
    }
    if (k.smoke) {
        // smoke lighting: the slope of the effect's own alpha is its outline's facing on screen. The side toward the
        // sun lit, the dense core darker, the thin parts glowing when the camera looks toward the sun. Fire (bright
        // and warm) is left as it is
        body += "{\n"
                "    float sa = saturate(outc.a);\n"
                "    float2 ga = float2(ddx_fine(sa), ddy_fine(sa));\n"
                "    float gl = length(ga);\n"
                "    float2 n = gl > 1e-5 ? -ga / gl : float2(0, 0);\n"
                // the outline only (thin alpha), not the steps of a magnified 8-bit alpha inside; and only near
                // the eye: sky clouds (hundreds of units away, wide soft sprites) are left as the game drew them
                "    float edge = 4 * sa * (1 - sa) * saturate(gl * 3);\n"
                "    float near_fx = 1 - smoothstep(250, 500, i.pos.w);\n"
                "    float lum = dot(outc.rgb, float3(0.299, 0.587, 0.114));\n"
                "    float fire = saturate((outc.r - outc.b * 1.5) * 4) * saturate((lum - 0.45) * 4);\n"
                "    float shade = 0.88 + 0.35 * dot(n, sunfx.xy) * edge - 0.22 * sa;\n"
                "    float3 glow = sunfx2.rgb * pow(saturate(sunfx2.w), 4) * (1 - sa) * 0.6;\n"
                "    float3 lit = saturate(outc.rgb * shade + glow);\n"
                "    outc.rgb = lerp(outc.rgb, lerp(lit, outc.rgb, fire), sunfx.w * near_fx);\n"
                "}\n";
    }
    if (k.ground_cover)
        body += "outc.rgb = groundCover(outc.rgb, grassBase, groundAlbedo, i.wake_world, fogin.a);\n";
    if (k.leaves) body += "outc.rgb = leafLight(outc.rgb, i.wake_world, fogin.a);\n";
    if (k.airflow && !k.env && !k.material) body += R"(
    if (wake[0].w > 0) {
        float clear = WakeAt(i.wake_world).w;
        // Alpha-blended smoke/clouds thin out; additive sprites use colour too.
        outc.a *= 1-clear;
        if (wake[72].w > 1.5) outc.rgb *= 1-clear;
    }
)";
    body += Hooks().Output();
    // Store opacity and opacity-weighted sqrt(reversed depth) after soft
    // intersections and airflow. The square root preserves small FP16 depths.
    if (k.haze == 2) body += "haze = float4(float2(1, sqrt(saturate(i.pos.z))) * (1 - fogin.a), 0, 1);\n";
    else if (k.haze) body += "haze = float4(1, sqrt(saturate(i.pos.z)), 0, saturate(outc.a));\n";
    if (k.ground_cover && k.grass_out)
        body += "grass_mask = vegMaskOut(groundAlbedo, i.wake_world, grassBase, i.pos.z);\n";
    if (k.material & kMaterialOut)
        body += "MatOut mo;\nmo.c = outc;\nmo.m = matpack(mat_n, mat_r, mat_m, i.pos.z);\nreturn mo;\n}\n";
    else if (k.env)
        body += "EnvOut eo;\neo.c = outc;\n"
                "eo.info = uint4(envoct(env_dir), envpack(env_w * 0.5)" +
                std::string(k.env & kEnvModulate ? (k.env & kEnvModulate2x ? " | 0xC0000000u" : " | 0x40000000u") : "") +
                ", envpack(env_rgb), asuint(i.pos.z));\n"
                "return eo;\n}\n";
    else
        body += "return outc;\n}\n";
    s += body;
    return k.quad ? QuadHlsl(std::move(s)) : s;
}

// the vertex shader hands on the pixel position as drawn and as pulled (e), the pixel shader takes the stretch back out
std::string QuadHlsl(std::string s) {
    auto sub = [&](const char* at, const char* before, const char* after) {
        size_t p = s.find(at);
        if (p != std::string::npos) s.replace(p, std::strlen(at), std::string(before) + at + after);
    };
    sub("    float fogamt : TEXCOORD4;\n", "", "    noperspective float4 e : TEXCOORD5;\n");
    sub("    if (surf.w == 0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;\n", "    o.e.xy = p.xy;\n", "");
    sub("    if (surf.w == 0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;\n", "", "    o.e.zw = p.xy;\n");
    sub("    o.pos = cp;\n", "    o.e = float4(sp, (float2(cp.x, -cp.y) / cp.w + 1) * 0.5 * surf.xy);\n", "");
    sub("float4 main(VOut i, bool front", R"(float4 unstretch(float4 t, float4 e) {
    float2 d = e.zw - e.xy, g = float2(ddx(e.x), ddy(e.y));
    return t + (d.x ? d.x / g.x * ddx(t) : 0) + (d.y ? d.y / g.y * ddy(t) : 0);
}
)", "");
    for (int i = 0; i < 4; i++) sub(F("i.tc%d", i).c_str(), "unstretch(", ", i.e)");
    return s;
}

namespace {

// A w buffer's reversed depth comes from the clip w alone, zparams.x * (zparams.y / w - 1), exact where z / w had
// already rounded away; a z buffer's is 1 - z, given as w - z. zparams.z is the polygon offset in the units of each
const char* kReversedClipHlsl = R"(float ReversedClip(float wz, float w) {
    if (zparams.x != 0) return zparams.x * (zparams.y - (w + zparams.z));
    return wz - zparams.z * w;
}
)";

bool InsertAfter(std::string& s, const char* at, const char* text) {
    size_t p = s.find(at);
    if (p == std::string::npos) return false;
    s.insert(p + std::strlen(at), text);
    return true;
}

}  // namespace

std::string ReversedDepthHlsl(std::string s) {
    size_t entry = s.find("VOut main(");
    if (entry != std::string::npos) s.insert(entry, kReversedClipHlsl);
    InsertAfter(s, "    o.pos = q;\n", "    o.pos.z = ReversedClip(wz, q.w);\n");
    // w and z rounded apart lose the near plane's offset to cancellation once the far plane is distant, so fixed
    // function takes w - z from one column; the matrix's own rounding then moves every surface alike
    InsertAfter(s, "    o.pos = cp;\n",
                "    precise float wz = dot(ip, wvp._m03_m13_m23_m33 - wvp._m02_m12_m22_m32);\n"
                "    o.pos.z = ReversedClip(wz, cp.w);\n");
    return s;
}

// a point covers its console pixel, several host pixels on an upscaled target: drawn as a quad of that size
std::string PointHlsl() {
    return Common() + R"(
[maxvertexcount(4)]
void main(point VOut v[1], inout TriangleStream<VOut> strip) {
    float2 half_pixel = v[0].pos.w / surf.xy;  // in clip units, the target spans 2 across surf.xy pixels
    // a target is read half a host pixel back (surf.w host pixels per console pixel): left and top reach that far
    float2 back = (0.5 - 1e-3) * 2 * half_pixel / surf.w;
    for (int i = 0; i < 4; i++) {
        VOut o = v[0];
        o.pos.x += (i & 1) ? half_pixel.x : -half_pixel.x - back.x;
        o.pos.y += (i & 2) ? -half_pixel.y : half_pixel.y + back.y;
        strip.Append(o);
    }
}
)";
}

ProgramPosition::ProgramPosition(const std::vector<uint32_t>& prog, uint16_t in_regs) : regs(in_regs) {
    if (!SeparableClipDepth(prog)) return;
    int captures = 0;
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        Tok k{&prog[n]};
        Op op;
        op.mac = uint8_t(k.f(1, 21, 4));
        op.ilu = uint8_t(k.f(1, 25, 3));
        if (op.mac || op.ilu) {
            for (int which = 0; which < 3; which++) {
                Op::Src& o = op.src[which];
                uint32_t sw[4], reg, mux, neg;
                if (which == 0) {
                    neg = k.f(1, 8, 1);
                    sw[0] = k.f(1, 6, 2), sw[1] = k.f(1, 4, 2), sw[2] = k.f(1, 2, 2), sw[3] = k.f(1, 0, 2);
                    reg = k.f(2, 28, 4), mux = k.f(2, 26, 2);
                } else if (which == 1) {
                    neg = k.f(2, 25, 1);
                    sw[0] = k.f(2, 23, 2), sw[1] = k.f(2, 21, 2), sw[2] = k.f(2, 19, 2), sw[3] = k.f(2, 17, 2);
                    reg = k.f(2, 13, 4), mux = k.f(2, 11, 2);
                } else {
                    neg = k.f(2, 10, 1);
                    sw[0] = k.f(2, 8, 2), sw[1] = k.f(2, 6, 2), sw[2] = k.f(2, 4, 2), sw[3] = k.f(2, 2, 2);
                    reg = k.f(2, 0, 2) << 2 | k.f(3, 30, 2), mux = k.f(3, 28, 2);
                    if (op.ilu >= 2 && op.ilu <= 6) sw[1] = sw[2] = sw[3] = sw[0];
                }
                o.neg = neg;
                for (int l = 0; l < 4; l++) o.sw[l] = uint8_t(sw[l]);
                o.mux = uint8_t(mux);
                o.reg = uint8_t(mux == 2 ? k.f(1, 9, 4) : reg);
                o.c = uint16_t(k.f(1, 13, 8));
                o.relative = k.f(3, 1, 1);
            }
            uint32_t r = k.f(3, 20, 4), omask = k.f(3, 12, 4);
            if (op.mac && op.mac != kMacArl) {
                uint32_t m = k.f(3, 24, 4);
                if (op.ilu && r == 1) m = 0;
                if (m && r <= 12) op.mac_dest = uint8_t(r), op.mac_mask = uint8_t(m);
            }
            if (op.ilu) {
                uint32_t m = k.f(3, 16, 4), ir = op.mac ? 1 : r;
                if (m && ir <= 12) op.ilu_dest = uint8_t(ir), op.ilu_mask = uint8_t(m);
            }
            bool use_ilu = k.f(3, 2, 1) == 1;
            if (omask && k.f(3, 11, 1) && ((use_ilu && op.ilu) || (!use_ilu && op.mac && op.mac != kMacArl)) &&
                (k.f(3, 3, 8) & 0xF) == 0) {
                op.out_pos = true;
                op.out_ilu = use_ilu;
                op.out_mask = uint8_t(omask);
            }
            if (WrittenPosLanes(k).dot & kLaneW) {
                // the w row must be c3 (hardware 99), read directly: then the vector is in model space
                const Op::Src& b = op.src[1];
                if (b.mux != 3 || b.relative || b.c != 99) return;
                op.capture = true;
                op.dph = op.mac == kMacDph;
                captures++;
            }
            ops.push_back(op);
        }
        if (k.f(3, 0, 1)) break;
    }
    ok = captures == 1;
}

bool ProgramPosition::Eval(const float in[16][4], const std::array<std::array<float, 4>, 192>& c, float out[3]) const {
    if (!ok) return false;
    using V = std::array<float, 4>;
    V R[13] = {};  // R0-R11, R12 oPos
    int a0 = 0;
    auto src = [&](const Op::Src& o) {
        V base;
        if (o.mux == 1) {
            base = o.reg <= 12 ? R[o.reg] : V{};
        } else if (o.mux == 2) {
            if ((regs >> o.reg) & 1) base = {in[o.reg][0], in[o.reg][1], in[o.reg][2], in[o.reg][3]};
            else base = o.reg == 3 ? V{1, 1, 1, 1} : V{0, 0, 0, 1};
        } else {
            int i = o.relative ? std::clamp(a0 + int(o.c), 0, 191) : int(o.c);
            base = c[size_t(i)];
        }
        V v;
        for (int l = 0; l < 4; l++) v[l] = o.neg ? -base[o.sw[l]] : base[o.sw[l]];
        return v;
    };
    auto mul = [](float x, float y) { return x == 0 || y == 0 ? 0.0f : x * y; };
    auto clampmag = [](float v) {
        float m = std::clamp(std::fabs(v), 5.42101e-20f, 1.84467e+19f);
        return v < 0 ? -m : m;
    };
    auto write = [](V& d, const V& v, uint32_t mask) {
        for (int l = 0; l < 4; l++)
            if ((mask >> (3 - l)) & 1) d[l] = v[l];
    };
    for (const Op& op : ops) {
        V a = src(op.src[0]), b = src(op.src[1]), cc = src(op.src[2]), mr{}, ir{};
        if (op.capture) {
            out[0] = a[0], out[1] = a[1], out[2] = a[2];
            float w = op.dph ? 1.0f : a[3];
            if (w != 1.0f && std::fabs(w) > 1e-20f) out[0] /= w, out[1] /= w, out[2] /= w;
            if (!std::isfinite(out[0]) || !std::isfinite(out[1]) || !std::isfinite(out[2])) return false;
        }
        switch (op.mac) {
            case 1: mr = a; break;
            case 2: for (int l = 0; l < 4; l++) mr[l] = mul(a[l], b[l]); break;
            case 3: for (int l = 0; l < 4; l++) mr[l] = a[l] + cc[l]; break;
            case 4: for (int l = 0; l < 4; l++) mr[l] = mul(a[l], b[l]) + cc[l]; break;
            case 5: mr.fill(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]); break;
            case 6: mr.fill(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + b[3]); break;
            case 7: mr.fill(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]); break;
            case 8: mr = {1, a[1] * b[1], a[2], b[3]}; break;
            case 9: for (int l = 0; l < 4; l++) mr[l] = std::min(a[l], b[l]); break;
            case 10: for (int l = 0; l < 4; l++) mr[l] = std::max(a[l], b[l]); break;
            case 11: for (int l = 0; l < 4; l++) mr[l] = a[l] < b[l] ? 1.0f : 0.0f; break;
            case 12: for (int l = 0; l < 4; l++) mr[l] = a[l] >= b[l] ? 1.0f : 0.0f; break;
            case 13: a0 = int(std::floor(a[0] + 1e-3f)); break;
            default: break;
        }
        const float x = cc[0];
        switch (op.ilu) {
            case 1: ir = cc; break;
            case 2: ir.fill(1.0f / x); break;
            case 3: ir.fill(clampmag(1.0f / x)); break;
            case 4: ir.fill(x == 0 ? INFINITY : 1.0f / std::sqrt(std::fabs(x))); break;
            case 5: {
                float whole = std::floor(x);
                ir = {std::exp2(whole), x - whole, std::exp2(x), 1};
                break;
            }
            case 6: {
                float mag = std::fabs(x);
                if (mag == 0) {
                    ir = {-INFINITY, 1, -INFINITY, 1};
                } else {
                    float l2 = std::log2(mag), ex = std::floor(l2);
                    ir = {ex, mag / std::exp2(ex), l2, 1};
                }
                break;
            }
            case 7: {
                const float cap = 127.99609375f;
                float diffuse = std::max(cc[0], 0.0f);
                float spec = std::exp2(std::clamp(cc[3], -cap, cap) * std::log2(std::max(cc[1], 0.0f)));
                ir = {1, diffuse, diffuse > 0 ? spec : 0, 1};
                break;
            }
            default: break;
        }
        if (op.mac_mask) write(R[op.mac_dest], mr, op.mac_mask);
        if (op.ilu_mask) write(R[op.ilu_dest], ir, op.ilu_mask);
        if (op.out_pos) write(R[12], op.out_ilu ? ir : mr, op.out_mask);
    }
    return true;
}

}  // namespace gpu
