#include "gpu/airflow.h"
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
    float2 shift = sway.x * float2(d, 0.18 * sin(t * 2.1 + ph * 3.1));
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

std::string Common() { return kCommonHead + Hooks().Constants() + kCommonTail + airflow::kKernelHlsl + kAirDrawHlsl; }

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

// Virtual grass blades on the terrain tangent plane. Each cell has a fixed
// world-space seed. Only blade visibility and curvature change with range.
// The colour pass shares terrain depth, fog and shadow coverage.
const char* kGroundCoverHlsl = R"(
float3 grassSeed(float2 cell) {
    float3 h = frac(cell.xyx * float3(.1031,.1030,.0973));
    h += dot(h,h.yzx+33.33);
    return frac((h.xxy+h.yzz)*h.zyx);
}
float mossNoise(float3 p) {
    // Smooth lattice in a skew projection, including vertical cliff faces.
    float2 q = p.xz + p.y*float2(.47,-.76);
    float2 cell = floor(q), f = frac(q);
    f = f*f*(3-2*f);
    float4 v = frac((dot(cell,float2(1,71))+float4(0,1,71,72))*.1031);
    v = frac(v*(v+33.33)*(v+v));
    return lerp(lerp(v.x,v.y,f.x),lerp(v.z,v.w,f.x),f.y);
}
float3 groundCover(float3 col, float3 albedo, float3 P, float fog) {
    float3 dx = ddx(P), dy = ddy(P);
    float3 eyeRay = wake[0].xyz-P;
    float range2 = dot(eyeRay,eyeRay);
    // Reject distant, grey, sandy and unlit texels before any noise or wake work.
    float green = (albedo.g-.66*albedo.r-.34*albedo.b)/max(.08,albedo.g);
    float mask = smoothstep(.044,.158,green)*smoothstep(.06,.19,albedo.g)*fog;
    if (mask<.002 || range2>810000 || range2<1e-5) return col;
    float3 face = cross(dx,dy);
    float area = dot(face,face);
    if (area<1e-18) return col;
    float3 N = face*rsqrt(area);
    float dist = sqrt(range2);
    float3 V = eyeRay/dist;
    N *= dot(N,V)<0 ? -1 : 1;
    float pixel = max(.0002,sqrt(max(dot(dx,dx),dot(dy,dy))));
    // Fade to the far tier before its mesh switch. Both tiers share the
    // same cell spacing and rank order, even while the camera is moving.
    float lod = smoothstep(.65,1.,dist/wake[69].z);
    float quality = lerp(wake[69].x,wake[69].y,lod)*.5;
    mask *= (1-smoothstep(420,900,dist))*smoothstep(-.15,.18,N.y);
    if (mask<.002 || pixel>=.65) return col;
    float patchiness = mossNoise(P*.42);
    float cushion = mossNoise(P*3.6);
    float moss = mask*smoothstep(.17,.70,patchiness*.63+cushion*.37);
    float grain = 0;
    if (pixel<.12) {
        grain = (mossNoise(P*21)-.5)*(1-smoothstep(.02,.12,pixel));
        if (quality>0 && pixel<.035)
            grain += (mossNoise(P*66)-.5)*quality*(1-smoothstep(.006,.035,pixel));
    }
    float tuft = saturate(cushion+grain*.45);
    float3 velvet = col*lerp(float3(.62,.81,.59),float3(1.07,1.18,.79),tuft);
    float3 base = lerp(col,velvet,moss*(1-smoothstep(.12,.65,pixel)));
    float facing = dot(V,N);
    float blades = mask*smoothstep(.55,.87,N.y)*smoothstep(.06,.26,facing);
    blades *= (1-smoothstep(.032,.14,pixel))*(1-smoothstep(65+65*quality,120+120*quality,dist));
    if (blades<.003) return base;

    float time = wake[70].x;
    float2 windDir = float2(.8,.6);
    float gust = .69+.19*sin(dot(P.xz,float2(.49,.28))-time*2.1)
                    +.12*sin(dot(P.xz,float2(-1.36,2.32))-time*3.9);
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

// texture shader stage i, per its mode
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
        if (k.text_stages & (1u << i)) return F("hudText(tex%d, %s, texsize[%d].xy)", i, uv.c_str(), i);
        if (unsigned marker = t.flags >> kMarkerShift) return F("hudMarker(%s, %u)",uv.c_str(),marker);
        if (t.flags & kTexWide) return F("spreadtap(tex%d, smp%d, %s, spread[%d], %s)", i, i, uv.c_str(), i, Hooks().ReadScale(t).c_str());
        return F("tex%d.Sample(smp%d, %s)", i, i, uv.c_str());
    };
    auto cube = [&](const std::string& dir) {
        if ((k.env & kEnvStageMask) == uint32_t(i) + 1) return F("envpick(tex%d.Sample(smp%d, %s), %s)", i, i, dir.c_str(), dir.c_str());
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
                out float rough, out float metal) {
#ifdef RS_DIFFUSE_MATERIAL
    // Only packed draws bind t4. Infer small slopes from the current base
    // colour, with a dielectric response independent of the diffuse alpha.
    uint width, height;
    tex0.GetDimensions(width, height);
    float2 size = max(float2(width, height), 1.0);
    float2 dx = ddx(uv), dy = ddy(uv);
    float footprint = max(length(dx*size), length(dy*size));
    float2 stepUV = rcp(size);
    float3 du = tex0.SampleGrad(s0, uv + float2(stepUV.x,0), dx, dy).rgb
              - tex0.SampleGrad(s0, uv - float2(stepUV.x,0), dx, dy).rgb;
    float3 dv = tex0.SampleGrad(s0, uv + float2(0,stepUV.y), dx, dy).rgb
              - tex0.SampleGrad(s0, uv - float2(0,stepUV.y), dx, dy).rgb;
    const float3 luma = float3(.299,.587,.114);
    float2 slope = float2(-dot(du,luma),dot(dv,luma)) * (1-smoothstep(.75,3.0,footprint));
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
    if (k.text_stages) s += R"(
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
    if (k.ground_cover) s += kGroundCoverHlsl;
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
    if (k.env) s += kEnvHlsl;
    if (k.soft) s += "Texture2D<float> soft_depth : register(t4);\n";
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
    s += k.haze ? "float4 main(VOut i, bool front : SV_IsFrontFace, out float4 haze : SV_Target1) : SV_Target0 {\n"
         : k.env ? "EnvOut main(VOut i, bool front : SV_IsFrontFace) {\n"
         : (k.material & kMaterialOut) ? "MatOut main(VOut i, bool front : SV_IsFrontFace) {\n"
                                       : (k.soft & kSoftGlow)
                                       // a glow: its depth pulled toward the camera, tested by the hardware as usual
                                       ? "float4 main(VOut i, bool front : SV_IsFrontFace, out float glow_depth : SV_Depth) : SV_Target {\n"
                                       : "float4 main(VOut i, bool front : SV_IsFrontFace) : SV_Target {\n";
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
            if (k.ground_cover == unsigned(i)+1) body += F("float3 groundAlbedo = t%d.rgb;\n", i);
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
            else if (t.kind == kTex2D && (k.text_stages & (1u << i)))
                body += F("float4 t%d = hudText(tex%d, %s, texsize[%d].xy);\n", i, i, uv.c_str(), i);
            else if (t.kind == kTex2D && (t.flags >> kMarkerShift))
                body += F("float4 t%d = hudMarker(%s, %u);\n", i, uv.c_str(), unsigned(t.flags >> kMarkerShift));
            else if (t.kind == kTex2D && (t.flags & kTexWide))
                body += F("float4 t%d = spreadtap(tex%d, smp%d, %s, spread[%d], %s);\n", i, i, i, uv.c_str(), i, Hooks().ReadScale(t).c_str());
            else if (t.kind == kTex2D && (t.flags & kTexUpscale))
                body += F("float4 t%d = upscale(tex%d, %s, texsize[%d].xy);\n", i, i, uv.c_str(), i);
            else if (t.kind == kTex2D) body += F("float4 t%d = tex%d.Sample(smp%d, %s);\n", i, i, i, uv.c_str());
            else if (t.kind == kTexCube && (k.env & kEnvStageMask) == uint32_t(i) + 1)
                body += F("float4 t%d = envpick(tex%d.Sample(smp%d, tc%d.xyz), tc%d.xyz);\n", i, i, i, i, i);
            else if (t.kind == kTexCube && !(cube = Hooks().Cube(t, i, F("tc%d.xyz", i))).empty()) body += F("float4 t%d = %s;\n", i, cube.c_str());
            else if (t.kind) body += F("float4 t%d = tex%d.Sample(smp%d, tc%d.xyz);\n", i, i, i, i);
            else body += F("float4 t%d = float4(1,1,1,1);\n", i);
            if (k.ground_cover == unsigned(i)+1) body += F("float3 groundAlbedo = t%d.rgb;\n", i);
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
    }
    if (k.cloud) {
        // Replace the colour combiner and alpha test, keeping the game's fade.
        body = F("float4 outc = MarchBank(tc0.xy, saturate(tex0.Sample(smp0, tc0.xy).a), %u.0);\n", k.cloud);
        if (k.cloud != 4) body += "outc.a *= saturate(v0.a);\n";
    } else if (k.alphatest) body += "alphatest(outc.a, maskCoverage, i.pos.xy);\n";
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
        if (k.soft & kSoftAlpha) body += "    outc.a *= fade;\n";
        if (k.soft & kSoftColour) body += "    outc.rgb *= fade;\n";
        if (k.soft & (kSoftMul | kSoftMul2)) body += F("    outc.rgb = lerp(%s, outc.rgb, fade);\n", neutral);
        body += "}\n";
    }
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
                "outc.rgb = material(outc.rgb, " + uv + ", i.pos, saturate(fogin.a), smp0, mat_n, mat_r, mat_m);\n";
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
        body += "outc.rgb = groundCover(outc.rgb, groundAlbedo, i.wake_world, fogin.a);\n";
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
