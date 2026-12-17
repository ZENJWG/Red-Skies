#include "gpu/rt_shadows.h"
#include "gpu/pso_cache.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_set>

#include "core/log.h"
#include "app/app.h"
#include "gpu/dxc.h"
#include "gpu/ext.h"
#include "gpu/modern_sky.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

const char* kShadowHlsl = R"(
RaytracingAccelerationStructure scene : register(t0);
Texture2D<float> depth : register(t1);
// the alpha tested part: its indices (3 a triangle, at 0), then at cut_at.x their texture coordinates (2 floats a
// vertex), at .y each triangle's mask, at .z the masks (data offset, w | h << 16), at .w the masks' bytes
ByteAddressBuffer cut : register(t4);
cbuffer P : register(b0) {
    row_major float4x4 inv_vp;
    float4 sun;   // toward the sun, w the colour factor in shadow
    float4 eye;   // w 1: debug view, shadow red, facing away from the sun blue
    float4 size;  // target width, height, 1 / width, 1 / height
    uint4 cut_at;
    float4 soft;  // sun angular radius (radians), rays per pixel, reserved, 1 on
};
// soft shadows: pstrace's visibility, mean blocker distance, cloud transmittance and kind, for psresolve
Texture2D<float4> traced : register(t5);
// an alpha tested triangle met by the ray: whether the texel there is kept (blocks the sun)
bool CutoutKeeps(uint prim, float2 b) {
    uint3 ix = cut.Load3(prim * 12);
    float2 t0 = asfloat(cut.Load2(cut_at.x + ix.x * 8));
    float2 t1 = asfloat(cut.Load2(cut_at.x + ix.y * 8));
    float2 t2 = asfloat(cut.Load2(cut_at.x + ix.z * 8));
    float2 uv = t0 * (1.0 - b.x - b.y) + t1 * b.x + t2 * b.y;
    uint m = cut.Load(cut_at.y + prim * 4);
    uint2 hd = cut.Load2(cut_at.z + m * 8);
    uint w = hd.y & 0xFFFF, h = hd.y >> 16;
    uint2 tx = min(uint2(frac(uv) * float2(w, h)), uint2(w - 1, h - 1));
    uint at = cut_at.w + hd.x + tx.y * w + tx.x;
    return ((cut.Load(at & ~3u) >> ((at & 3u) * 8)) & 0xFF) >= 128;
}
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
// Reversed depth -> camera-relative position. Normals no longer subtract large
// absolute world coordinates. Return world space only when tracing or sampling clouds.
float3 Relative(float2 px, float d) {
    float2 ndc = float2(px.x * size.z * 2 - 1, 1 - px.y * size.w * 2);
    float4 h = mul(inv_vp, float4(ndc, d, 1));
    return h.xyz / h.w;
}
bool ValidDepth(float d) { return d > 0 && d < 1; }
bool InBounds(int2 px) { return all(px >= 0) && all(px < int2(size.xy)); }
float ReadDepth(int2 px) {
    if (!InBounds(px)) return 0;
    return depth.Load(int3(px, 0));
}
// Choose the closest plausible neighbour, never across sky or a depth discontinuity.
bool SurfaceStep(float2 px, float2 axis, float d, float3 p, float footprint, out float3 delta) {
    float a = ReadDepth(int2(px-axis)), b = ReadDepth(int2(px+axis));
    float3 da = 0, db = 0;
    float la = 1e30, lb = 1e30;
    if (ValidDepth(a)) { da = p-Relative(px-axis,a); la = length(da); }
    if (ValidDepth(b)) { db = Relative(px+axis,b)-p; lb = length(db); }
    delta = la <= lb ? da : db;
    return min(la,lb) <= max(footprint * 8.0, 0.04);
}
float Footprint(float2 px, float d, float3 p) {
    return max(length(Relative(px+float2(1,0),d)-p), length(Relative(px+float2(0,1),d)-p));
}
bool Surface(float2 px, out float3 p, out float3 n, out float dist, out float footprint, out bool normal_ok) {
    p = n = 0; dist = footprint = 0; normal_ok = false;
    float d = ReadDepth(int2(px));
    if (!ValidDepth(d)) return false;
    p = Relative(px,d);
    if (!all(isfinite(p))) return false;
    dist = length(p);
    footprint = Footprint(px,d,p);
    if (!isfinite(dist) || dist <= 1e-6) return false;
    float3 dx, dy;
    bool x_ok = SurfaceStep(px,float2(1,0),d,p,footprint,dx);
    bool y_ok = SurfaceStep(px,float2(0,1),d,p,footprint,dy);
    float3 candidate = cross(dy,dx);
    float nl = dot(candidate,candidate);
    normal_ok = x_ok && y_ok && isfinite(nl) && nl > 1e-20;
    // A valid receiver must not become unshadowed just because a neighbouring
    // depth belongs to another surface. Bias toward the visible side instead.
    n = normal_ok ? candidate * rsqrt(max(nl,1e-20)) : -p/dist;
    if (dot(n,p) > 0) n = -n;
    return true;
}
// Bias for float world-coordinate roundoff, not camera distance or pixel size.
// Keep the offset small enough to preserve local crevice shadows.
float ReceiverBias(float3 world) {
    float magnitude = max(max(abs(world.x), abs(world.y)), abs(world.z));
    return max(0.025, magnitude * (8.0 * 1.192092896e-7));
}
bool Blocked(float3 p, float3 n, float dist, float3 dir, bool nearest, out float t) {
    float bias = ReceiverBias(eye.xyz+p);
    RayDesc r;
    r.Origin = eye.xyz + (p + n*bias - p/max(dist,1e-3)*(0.25*bias) + dir*(0.10*bias));
    r.Direction = dir;
    r.TMin = bias * 0.5;
    r.TMax = 1e6;
    // The soft resolve needs a real blocker distance, not an arbitrary traversal
    // first hit. Let traversal find the closest committed triangle.
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene, nearest ? 0 : RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, 0xFF, r);
    while (q.Proceed()) {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            CutoutKeeps(q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
            q.CommitNonOpaqueTriangleHit();
    }
    t = 0;
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    t = min(q.CommittedRayT(), 60000.0); // finite when stored in RGBA16F
    return true;
}
// the modern sky's clouds between the point and the sun: base shape density through the layer
float CloudLight(float3 p) {
    float tc = 1;
    if (cloud2.w > 0 && cloud2.z > 0) {
        float2 seg = CloudSegment(p, sun.xyz, 20000.0);
        if (seg.y > seg.x) {
            float st = (seg.y - seg.x) / 10.0, od = 0;
            [loop] for (int k = 0; k < 10; k++) od += CloudDensity(p + sun.xyz * (seg.x + (k + 0.5) * st), false);
            tc = exp(-od * st * cloud0.w);
        }
    }
    return tc;
}
float4 Shade(float vis, float tc, bool away) {
    if (eye.w > 0) {
        if (away) return float4(0.6, 0.6, 1, 1);
        if (vis < 0.5) return float4(1, 0.15 + 0.85 * vis, 0.15 + 0.85 * vis, 1);
        return float4(1, lerp(0.2, 1.0, tc), 1, 1);  // debug: cloud shadow magenta
    }
    float lit = lerp(sun.w, 1.0, vis * tc);
    return float4(lit, lit, lit, 1);
}
// Continuous terminator over a fixed angular interval, never a distance fade.
// Uncertain normals must not veto a valid receiver's ray.
float SunWeight(float3 n, bool normal_ok) {
    return normal_ok ? smoothstep(-0.025, 0.025, dot(n,sun.xyz)) : 1.0;
}
// hard shadows: one ray straight at the sun
float4 psmain(O i) : SV_Target {
    float3 p, n;
    float dist, footprint, t;
    bool normal_ok;
    if (!Surface(i.p.xy, p, n, dist, footprint, normal_ok)) return 1;
    float facing = SunWeight(n,normal_ok);
    if (facing <= 0) return Shade(1, 1, true);
    float vis = Blocked(p, n, dist, sun.xyz, false, t) ? 0.0 : 1.0;
    return Shade(lerp(1.0,vis,facing), lerp(1.0,CloudLight(eye.xyz+p),facing), false);
}
// Fixed directions across the sun disc. A stable spatial resolve is preferable
// to unfiltered temporal noise when the ray budget is only one to four samples.
// soft shadows, the trace: soft.y rays at points across the sun's disc (fixed Vogel spiral). x the
// share that reaches the sun, y the mean distance to what blocks the others (0 none), z the clouds' transmittance,
// w 1 a lit-side surface, 0.5 facing away, 0 the sky
float4 pstrace(O i) : SV_Target {
    float3 p, n;
    float dist, footprint;
    bool normal_ok;
    if (!Surface(i.p.xy, p, n, dist, footprint, normal_ok)) return float4(1, 0, 1, 0);
    float facing = SunWeight(n,normal_ok);
    if (facing <= 0.0) return float4(1, 0, 1, 0.5);
    float3 up = abs(sun.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 tx = normalize(cross(up, sun.xyz)), ty = cross(sun.xyz, tx);
    int rays = max(int(soft.y), 1);
    float vis = 0, tsum = 0, hits = 0;
    [loop] for (int k = 0; k < rays; k++) {
        float r = rays == 1 ? 0 : sqrt((k + 0.5) / rays) * soft.x, a = k * 2.3999632, t;
        float3 dir = normalize(sun.xyz + (tx * cos(a) + ty * sin(a)) * r);
        if (Blocked(p, n, dist, dir, true, t)) tsum += t, hits += 1;
        else vis += 1;
    }
    return float4(lerp(1.0,vis / rays,facing), hits > 0 ? tsum / hits : 0, lerp(1.0,CloudLight(eye.xyz+p),facing), 1);
}
// soft shadows, the filter (as PCSS sizes its filter, from real blocker distances): the penumbra is as wide as the
// sun's disc seen from the surface past the blocker, 2 x distance x angular radius. The traced visibility is averaged
// over that width on screen (16 fixed taps), from points on the same surface only (their distance
// from the centre's plane), so the shadow is sharp where the blocker touches and softens as it rises, like the sun's
static const float GA = 2.3999632;
float4 psresolve(O i) : SV_Target {
    int2 c = int2(i.p.xy);
    float4 me = traced.Load(int3(c, 0));
    float3 p, n;
    float dist, footprint;
    bool normal_ok;
    bool surface = Surface(i.p.xy, p, n, dist, footprint, normal_ok);
    if (me.w < 0.25 || !surface) return 1;
    if (me.w < 0.75) return Shade(1, 1, true);
    // Keep the real trace at depth edges; do not borrow a different surface's shadow.
    if (!normal_ok) return Shade(me.x, me.z, false);
    // the blocker distance: the centre's, else the nearest blocked texels' around (a lit pixel inside a penumbra)
    float tb = me.y, tw = me.y > 0 ? 4 : 0;
    tb *= tw;
    [unroll] for (int k = 0; k < 8; k++) {
        float a = k * 0.7853982;
        int2 q = c + int2(round(float2(cos(a), sin(a)) * 6));
        if (!InBounds(q)) continue;
        float4 s = traced.Load(int3(q,0));
        if (s.y <= 0 || s.w <= 0.75) continue;
        float d = ReadDepth(q);
        if (!ValidDepth(d)) continue;
        float3 delta = Relative(float2(q)+0.5,d)-p;
        if (abs(dot(delta,n)) > max(footprint*3.0,0.04) || length(delta)>max(footprint*12.0,0.1)) continue;
        tb += s.y; tw += 1;
    }
    if (tw <= 0) return Shade(me.x, me.z, false);  // nothing blocks near: lit
    tb /= tw;
    // one pixel's width on that surface, and the penumbra's half width in pixels
    float px_world = footprint;
    float radius = clamp(tb * soft.x / max(px_world, 1e-4), 0, 40);
    if (radius < 1) return Shade(me.x, me.z, false);
    float vsum = me.x, wsum = 1;
    float plane = max(px_world * 2, 0.02);
    [loop] for (int j = 0; j < 16; j++) {
        float r = sqrt((j + 0.5) / 16) * radius, a = j * GA;
        int2 q = c + int2(round(float2(cos(a), sin(a)) * r));
        if (any(q < 0) || any(q >= int2(size.xy))) continue;
        float4 s = traced.Load(int3(q, 0));
        if (s.w < 0.75) continue;
        float d = ReadDepth(q);
        if (!ValidDepth(d)) continue;
        float3 delta = Relative(float2(q)+0.5,d)-p;
        float separation = abs(dot(delta,n));
        if (separation > plane*2 || length(delta) > max(px_world*(r+2)*2.5,0.1)) continue;
        float w = exp(-separation / plane);
        vsum += s.x * w;
        wsum += w;
    }
    return Shade(vsum / wsum, me.z, false);
}
)";

D3D12_RESOURCE_DESC Buffer(uint64_t size, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

}  // namespace

// v0 of vertex i as x y z, by the input assembler's format and the shader's decode
bool ReadVertexElement(const Assembled& a, int reg, uint32_t i, float out[4]) {
    if (reg < 0 || reg > 15 || !(a.regs & (1u << reg))) return false;
    const VertexElement& e = a.elements[size_t(reg)];
    if (e.buffer >= a.buffer_count) return false;
    const VertexBuffer& b = a.buffers[e.buffer];
    uint64_t at = uint64_t(i) * b.stride + e.offset;
    const uint8_t* p = b.src + at;
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    auto fits = [&](uint32_t n) { return b.src && at + n <= b.bytes; };
    auto floats = [&](int n) {
        if (!fits(uint32_t(n) * 4)) return false;
        std::memcpy(out, p, size_t(n) * 4);
        for (int k = 0; k < n; k++)
            if (!std::isfinite(out[k])) return false;
        return true;
    };
    auto shorts = [&](int n, bool norm) {
        if (!fits(uint32_t(n) * 2)) return false;
        int16_t v[4];
        std::memcpy(v, p, size_t(n) * 2);
        for (int k = 0; k < n; k++) out[k] = norm ? std::max(float(v[k]) / 32767.0f, -1.0f) : float(v[k]);
        return true;
    };
    auto bytes = [&](int n) {
        if (!fits(uint32_t(n))) return false;
        for (int k = 0; k < n; k++) out[k] = float(p[k]) / 255.0f;
        return true;
    };
    switch (DXGI_FORMAT(e.format)) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return floats(4);
        case DXGI_FORMAT_R32G32B32_FLOAT: return floats(3);
        case DXGI_FORMAT_R32G32_FLOAT: return floats(2);
        case DXGI_FORMAT_R32_FLOAT: return floats(1);
        case DXGI_FORMAT_R16G16B16A16_SNORM: return shorts(4, true);
        case DXGI_FORMAT_R16G16_SNORM: return shorts(2, true);
        case DXGI_FORMAT_R16_SNORM: return shorts(1, true);
        case DXGI_FORMAT_R16G16B16A16_SINT: return shorts(4, false);
        case DXGI_FORMAT_R16G16_SINT: return shorts(2, false);
        case DXGI_FORMAT_R16_SINT: return shorts(1, false);
        case DXGI_FORMAT_R8G8B8A8_UNORM: return bytes(4);
        case DXGI_FORMAT_R8G8_UNORM: return bytes(2);
        case DXGI_FORMAT_R8_UNORM: return bytes(1);
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            if (!bytes(4)) return false;
            std::swap(out[0], out[2]);
            return true;
        case DXGI_FORMAT_R16G16_FLOAT: {
            if (!fits(4)) return false;
            uint16_t v[2];
            std::memcpy(v, p, 4);
            for (int k = 0; k < 2; k++) {
                uint32_t h = v[k], sign = (h >> 15) & 1, ex = (h >> 10) & 31, man = h & 1023;
                float f = ex == 0 ? std::ldexp(float(man), -24) : ex == 31 ? 0.0f : std::ldexp(float(man | 1024), int(ex) - 25);
                out[k] = sign ? -f : f;
            }
            return true;
        }
        default:
            return false;
    }
}

bool ReadVertexPosition(const Assembled& a, uint32_t i, float out[3]) {
    const VertexElement& e = a.elements[0];
    const VertexBuffer& b = a.buffers[e.buffer];
    uint64_t at = uint64_t(i) * b.stride + e.offset;
    const uint8_t* p = b.src + at;
    uint32_t decode = a.decode & 0xF;
    switch (DXGI_FORMAT(e.format)) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT: {
            if (at + 12 > b.bytes) return false;
            float v[3];
            std::memcpy(v, p, 12);
            if (decode == kDecodeFloat2H) v[2] = 0;  // x y w: a 2D position
            std::memcpy(out, v, 12);
            return true;
        }
        case DXGI_FORMAT_R16G16B16A16_SINT: {
            if (at + 6 > b.bytes) return false;
            int16_t v[3];
            std::memcpy(v, p, 6);
            for (int k = 0; k < 3; k++) out[k] = float(v[k]);
            return true;
        }
        case DXGI_FORMAT_R16G16B16A16_SNORM: {
            if (at + 6 > b.bytes) return false;
            int16_t v[3];
            std::memcpy(v, p, 6);
            for (int k = 0; k < 3; k++) out[k] = std::max(float(v[k]) / 32767.0f, -1.0f);
            return true;
        }
        default:
            return false;
    }
}

namespace {
bool ReadPosition(const Assembled& a, uint32_t i, float out[3]) { return ReadVertexPosition(a, i, out); }

// the register holding the draw's first texture coordinate: the XDK's TEXCOORD0 (v9) when present, else the lowest
// other register in a 2 component format, else v9 or the lowest after v0 in any format but a colour; -1 none
int TexcoordRegister(const Assembled& a) {
    auto has = [&](int r) { return (a.regs & (1u << r)) != 0; };
    auto two = [&](int r) {
        if (!has(r)) return false;
        DXGI_FORMAT f = DXGI_FORMAT(a.elements[size_t(r)].format);
        return f == DXGI_FORMAT_R32G32_FLOAT || f == DXGI_FORMAT_R16G16_SNORM || f == DXGI_FORMAT_R16G16_FLOAT ||
               f == DXGI_FORMAT_R16G16_SINT;
    };
    if (two(9)) return 9;
    for (int r = 1; r < 16; r++)
        if (two(r)) return r;
    if (has(9)) return 9;
    return -1;
}
}  // namespace

bool RtShadows::Init(ID3D12Device* dev, const DeviceCaps& caps, ReleaseFn release) {
    release_ = std::move(release);
    if (!caps.RayQuery()) {
        LOGR("rt shadows: need DXR 1.1 and Shader Model 6.5");
        return false;
    }
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev_)))) return false;
    std::string err;
    std::string src = std::string(ModernSky::CloudHlsl()) + kShadowHlsl;
    vs_.Attach(dxc::Compile(src.c_str(), "vs", "vs_6_5", err));
    if (vs_) ps_.Attach(dxc::Compile(src.c_str(), "psmain", "ps_6_5", err));
    if (ps_) ps_trace_.Attach(dxc::Compile(src.c_str(), "pstrace", "ps_6_5", err));
    if (ps_trace_) ps_resolve_.Attach(dxc::Compile(src.c_str(), "psresolve", "ps_6_5", err));
    if (!vs_ || !ps_ || !ps_trace_ || !ps_resolve_) {
        LOGE("rt shadows: shader compile failed: %s", err.c_str());
        return false;
    }
    // t1 depth, t2 t3 the cloud noise; t5 the soft shadows' trace (4th in the table)
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 1, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 5, 0, 3}};
    D3D12_ROOT_PARAMETER params[5] = {};
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // t4 the alpha tested part
    params[4].Descriptor = {4, 0};
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // t0 the scene
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;  // t1 depth
    params[1].DescriptorTable = {2, ranges};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;  // b0
    params[2].Constants = {0, 0, 36};
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;  // b1 the clouds
    params[3].Constants = {1, 0, 16};
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)))) return false;
    }
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{5, params, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> rs, rerr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rerr)) ||
        FAILED(dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&root_)))) {
        LOGE("rt shadows: root signature failed");
        return false;
    }
    LOGR("rt shadows: ready (inline ray queries, soft shadows from the sun's disc)");
    return true;
}

void RtShadows::Clear() {
    frame_++;
    // the frame rate, smoothed, so the kept last kRetainSeconds at any of them
    double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (frame_clock_ > 0) frame_dt_ += (std::clamp(now - frame_clock_, 1e-4, 0.25) - frame_dt_) * 0.02;
    frame_clock_ = now;
    retain_frames_ = uint32_t(std::clamp(kRetainSeconds / frame_dt_, 1800.0, 30000.0));
    // frames with no Apply (menus, a toggle) still age the kept
    if ((frame_ & 255) == 0)
        for (auto it = cache_.begin(); it != cache_.end();)
            it = frame_ - it->second.last > retain_frames_ ? cache_.erase(it) : std::next(it);
    frame_tris_ = 0;
    draws_ = skipped_ = repeats_ = cutout_draws_ = 0;
    skip_no_uv_ = skip_uv_ = skip_pos_ = skip_mask_ = 0;
    built_ = false;
    shadow_drawn_ = false;
    failure_ = "not attempted";
}

namespace {

uint64_t Mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xFF51AFD7ED558CCDull;
}

}  // namespace

bool RtShadows::AddDraw(const Assembled& a, const float world[12], std::shared_ptr<const CutoutMask> mask,
                         const UvMap* uv_map) {
    if (a.topology != Topology::Triangles || !a.buffer_count) return false;
    UvMap uv;
    if (mask) {
        if (uv_map && uv_map->reg >= 0 && (a.regs & (1u << uv_map->reg))) uv = *uv_map;
        else uv.reg = TexcoordRegister(a);
        if (uv.reg < 0 || !mask->w || !mask->h) {
            skipped_++;
            (uv.reg < 0 ? skip_no_uv_ : skip_mask_)++;
            return false;
        }
    }
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    if (n < 3) return true;
    auto index = [&](uint32_t k) -> int64_t {
        if (!a.index_count) return k;
        uint32_t v = a.index16 ? static_cast<const uint16_t*>(a.index_src)[k] : static_cast<const uint32_t*>(a.index_src)[k];
        return int64_t(v) + a.base_vertex;
    };
    // the key: World, the counts, and up to 16 indices with their positions spread over the draw
    uint64_t key = Mix(a.mesh_revision, n);
    key = Mix(key, a.mesh_source_key);
    uint64_t family = !mask && a.mesh_source_key ? Mix(0xC6A4A7935BD1E995ull, a.mesh_source_key) : 0;
    key = Mix(key, uint64_t(a.strip) | uint64_t(a.index16) << 1 | uint64_t(a.elements[0].format) << 8);
    key = Mix(key, reinterpret_cast<uintptr_t>(mask.get()));
    if (mask) {
        uint32_t bits[4];
        std::memcpy(bits, uv.scale, 8);
        std::memcpy(bits + 2, uv.offset, 8);
        key = Mix(key, uint64_t(uv.reg) | uint64_t(uv.lane[0]) << 8 | uint64_t(uv.lane[1]) << 16);
        key = Mix(Mix(key, uint64_t(bits[0]) << 32 | bits[1]), uint64_t(bits[2]) << 32 | bits[3]);
    }
    for (int k = 0; k < 12; k++) {
        uint32_t bits;
        std::memcpy(&bits, &world[k], 4);
        key = Mix(key, bits);
        if (family) family = Mix(family, bits);
    }
    // The generated source key covers every referenced position and index; a
    // replacement revision covers its immutable expanded geometry. Avoid scanning
    // the high-poly terrain again (dynamic lighting channels are irrelevant).
    if (!a.mesh_source_key || mask) for (uint32_t k = 0, step = std::max(n / 16, 1u); k < n; k += step) {
        int64_t v = index(k);
        key = Mix(key, uint64_t(v));
        float o[3];
        if (v >= 0 && ReadPosition(a, uint32_t(v), o)) {
            uint64_t xy, z = 0;
            std::memcpy(&xy, o, 8);
            std::memcpy(&z, o + 2, 4);
            key = Mix(Mix(key, xy), z);
        }
    }
    auto [it, fresh] = cache_.try_emplace(key);
    Entry& e = it->second;
    if (!fresh) {
        if (e.last == frame_) {
            repeats_++;  // the same triangles again this frame (a second pass)
            return true;
        }
        e.frames++;
        e.last = frame_;
        frame_tris_ += e.idx.size() / 3;
        draws_++;
        if (e.mask) cutout_draws_++;
        return true;
    }
    e.serial = ++entry_serial_;
    e.lod_family = family;
    e.mask = std::move(mask);
    // each vertex the draw reads, moved to world space once
    const bool dense = a.vertex_count && a.vertex_count <= 262144u && uint64_t(a.vertex_count) <= uint64_t(n)*4;
    std::vector<uint32_t> remap;
    std::unordered_map<int64_t, uint32_t> seen;
    if (dense) remap.assign(a.vertex_count, UINT32_MAX);
    else seen.reserve(std::min(n,a.vertex_count ? a.vertex_count : n));
    const size_t expected=std::min(n,a.vertex_count ? a.vertex_count : n);
    e.pos.reserve(expected*3);
    if(e.mask) e.uv.reserve(expected*2);
    e.idx.reserve(a.strip ? size_t(n-2)*3 : n);
    for (int k = 0; k < 3; k++) {
        e.lo[k] = 3.4e38f;
        e.hi[k] = -3.4e38f;
    }
    bool bad_uv = false;
    auto vertex = [&](uint32_t k, uint32_t& out) -> bool {
        int64_t v = index(k);
        if (v < 0 || uint64_t(v)>=a.vertex_count) return false;
        uint32_t mapped;
        bool added;
        if (dense) {
            auto& slot=remap[size_t(v)];
            added=slot==UINT32_MAX;
            if(added) slot=uint32_t(e.pos.size()/3);
            mapped=slot;
        } else {
            auto [vt,fresh]=seen.try_emplace(v,uint32_t(e.pos.size()/3));
            mapped=vt->second; added=fresh;
        }
        if (added) {
            float o[3], t[4];
            if (!ReadPosition(a, uint32_t(v), o)) return false;
            if (e.mask) {
                if (!ReadVertexElement(a, uv.reg, uint32_t(v), t)) {
                    bad_uv = true;
                    return false;
                }
                for (int c = 0; c < 2; c++) e.uv.push_back(t[uv.lane[c] & 3] * uv.scale[c] + uv.offset[c]);
            }
            for (int r = 0; r < 3; r++) {
                float w = world[r * 4] * o[0] + world[r * 4 + 1] * o[1] + world[r * 4 + 2] * o[2] + world[r * 4 + 3];
                e.pos.push_back(w);
                e.lo[r] = std::min(e.lo[r], w);
                e.hi[r] = std::max(e.hi[r], w);
            }
        }
        out = mapped;
        return true;
    };
    uint32_t tris = a.strip ? n - 2 : n / 3;
    for (uint32_t t = 0; t < tris; t++) {
        uint32_t k0 = a.strip ? t : t * 3, i[3];
        if (!vertex(k0, i[0]) || !vertex(k0 + 1, i[1]) || !vertex(k0 + 2, i[2])) {
            cache_.erase(it);
            skipped_++;
            (bad_uv ? skip_uv_ : skip_pos_)++;
            return false;
        }
        if (i[0] == i[1] || i[1] == i[2] || i[0] == i[2]) continue;  // a strip's joins
        e.idx.insert(e.idx.end(), i, i + 3);
    }
    e.first = e.last = frame_;
    e.frames = 1;
    frame_tris_ += e.idx.size() / 3;
    draws_++;
    if (e.mask) cutout_draws_++;
    return true;
}

void RtShadows::StaticTriangles(float x, float z, float radius, std::vector<float>& out, bool coastal) const {
    out.clear();
    for (const auto& [key, e] : cache_) {
        if (e.frames < kStaticFrames || frame_ - e.last > retain_frames_) continue;
        if (e.hi[0] < x - radius || e.lo[0] > x + radius || e.hi[2] < z - radius || e.lo[2] > z + radius) continue;
        // Only geometry reaching the sea can define its bed. A stationary or paused
        // aircraft can look static to this cache; its altitude must not become land.
        if (coastal && e.lo[1] > 4.0f) continue;
        for (size_t i = 0; i + 2 < e.idx.size(); i += 3) {
            if (coastal && std::min({e.pos[size_t(e.idx[i])*3+1], e.pos[size_t(e.idx[i+1])*3+1],
                                    e.pos[size_t(e.idx[i+2])*3+1]}) > 4.0f) continue;
            for (int k = 0; k < 3; k++) {
                const float* v = &e.pos[size_t(e.idx[i + k]) * 3];
                out.insert(out.end(), v, v + 3);
            }
        }
    }
}

bool RtShadows::Keep(const Entry& e, const float vp[16]) const {
    if (e.last == frame_) return true;
    if (e.frames < kStaticFrames || frame_ - e.last > retain_frames_) return false;
    // Short grace for confirmed static refined casters only. A transient missed
    // draw must not erase the caster; Gather still removes superseded LODs first.
    if (e.lod_family && frame_ - e.last <= 3) return true;
    // on screen and not drawn: gone, or swapped for another level of detail. On screen here means its middle well
    // inside the view: the game culls by its own, tighter tests, and a draw only touching the screen's edge (its box
    // reaching in) was dropped though the game had culled it as off screen, its shadow going and coming back as the
    // camera turned
    {
        float m[3] = {(e.lo[0] + e.hi[0]) * 0.5f, (e.lo[1] + e.hi[1]) * 0.5f, (e.lo[2] + e.hi[2]) * 0.5f}, q[4];
        for (int r = 0; r < 4; r++) q[r] = vp[r * 4] * m[0] + vp[r * 4 + 1] * m[1] + vp[r * 4 + 2] * m[2] + vp[r * 4 + 3];
        if (!(q[3] > 0 && std::fabs(q[0]) < 0.9f * q[3] && std::fabs(q[1]) < 0.9f * q[3] && q[2] > 0 && q[2] < q[3]))
            return true;
    }
    // and not wholly off screen: all 8 corners outside one clip plane, x or y beyond +-w, z below 0 or past w
    float c[8][4];
    for (int k = 0; k < 8; k++) {
        float p[3] = {(k & 1) ? e.hi[0] : e.lo[0], (k & 2) ? e.hi[1] : e.lo[1], (k & 4) ? e.hi[2] : e.lo[2]};
        for (int r = 0; r < 4; r++) c[k][r] = vp[r * 4] * p[0] + vp[r * 4 + 1] * p[1] + vp[r * 4 + 2] * p[2] + vp[r * 4 + 3];
    }
    auto all = [&](auto outside) {
        for (int k = 0; k < 8; k++)
            if (!outside(c[k])) return false;
        return true;
    };
    return all([](const float* q) { return q[0] < -q[3]; }) || all([](const float* q) { return q[0] > q[3]; }) ||
           all([](const float* q) { return q[1] < -q[3]; }) || all([](const float* q) { return q[1] > q[3]; }) ||
           all([](const float* q) { return q[2] < 0; }) || all([](const float* q) { return q[2] > q[3]; });
}

void RtShadows::Gather(const float vp[16]) {

    kept_ = 0;
    kept_tris_ = 0;
    // the oldest kept go first when there are too many
    std::vector<std::pair<uint32_t, Entry*>> keep;
    keep.reserve(cache_.size());
    // A retained off-screen detailed rock must not coexist with its newly
    // drawn low-detail version (or vice versa). Both would block the same ray.
    std::unordered_set<uint64_t> active_lods;
    for (const auto& [key, e] : cache_)
        if (e.last == frame_ && e.lod_family) active_lods.insert(e.lod_family);
    for (auto it = cache_.begin(); it != cache_.end();) {
        const auto& e = it->second;
        const bool superseded = e.last != frame_ && e.lod_family && active_lods.contains(e.lod_family);
        if (superseded || !Keep(e, vp)) {
            it = cache_.erase(it);
            continue;
        }
        if (it->second.mask && !app::Get().rt_cutout_geometry) { ++it; continue; }
        keep.emplace_back(it->second.last, &it->second);
        ++it;
    }
    std::sort(keep.begin(), keep.end(), [](auto& x, auto& y) {
        return x.first != y.first ? x.first > y.first : x.second->serial < y.second->serial;
    });
    size_t retained_tris = 0;
    std::vector<Entry*> selected;
    std::vector<uint64_t> opaque, cutout;
    for (auto& [last, e] : keep) {
        size_t t = e->idx.size() / 3;
        // The budget is for retained geometry, not visible triangles. A dense
        // visible scene must not suddenly evict every offscreen shadow caster.
        if (last != frame_) {
            if (retained_tris + t > kRetainTriangles) continue;
            retained_tris += t;
            ++kept_; kept_tris_ += t;
        }
        selected.push_back(e);
    }
    // Preserve primitive indices for the shader's flat opaque and cutout streams.
    std::sort(selected.begin(), selected.end(), [](auto* a, auto* b) { return a->serial < b->serial; });
    for (auto* e : selected) (e->mask ? cutout : opaque).push_back(e->serial);
    const bool reuse = app::Get().rt_reuse_scene;
    const bool opaque_changed = !reuse || opaque != opaque_serials_;
    const bool cutout_changed = !reuse || cutout != cutout_serials_;
    if (!opaque_changed && !cutout_changed) return;
    ++scene_revision_;
    if (opaque_changed) {
        ++opaque_revision_;
        opaque_serials_ = std::move(opaque);
        positions_.clear(); indices_.clear();
    }
    if (cutout_changed) {
        ++cutout_revision_;
        cutout_serials_ = std::move(cutout);
        cpos_.clear(); cuv_.clear(); cidx_.clear(); ctri_.clear(); masks_.clear();
    }
    std::unordered_map<const CutoutMask*, uint32_t> mask_ids;
    for (auto* e : selected) {
        if (e->mask) {
            if (!cutout_changed) continue;
            size_t t = e->idx.size() / 3;
            auto [mt, added] = mask_ids.try_emplace(e->mask.get(), uint32_t(masks_.size()));
            if (added) masks_.push_back(e->mask);
            uint32_t base = uint32_t(cpos_.size() / 3);
            cpos_.insert(cpos_.end(), e->pos.begin(), e->pos.end());
            cuv_.insert(cuv_.end(), e->uv.begin(), e->uv.end());
            for (uint32_t i : e->idx) cidx_.push_back(base + i);
            ctri_.insert(ctri_.end(), t, mt->second);
        } else {
            if (!opaque_changed) continue;
            uint32_t base = uint32_t(positions_.size() / 3);
            positions_.insert(positions_.end(), e->pos.begin(), e->pos.end());
            for (uint32_t i : e->idx) indices_.push_back(base + i);
        }
    }
}

bool RtShadows::Ensure(ComPtr<ID3D12Resource>& r, uint64_t& have, uint64_t want, bool upload,
                       D3D12_RESOURCE_STATES state) {
    if (r && have >= want) return true;
    want = std::max<uint64_t>(want + want / 2, 64 << 10);  // room to grow
    if (r && release_) release_(std::move(r));
    r.Reset();
    D3D12_HEAP_PROPERTIES hp{upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = Buffer(want, upload ? D3D12_RESOURCE_FLAG_NONE
                                                : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)))) {
        have = 0;
        return false;
    }
    have = want;
    return true;
}

ID3D12PipelineState* RtShadows::Pipeline(DXGI_FORMAT fmt, int kind) {
    auto& pso = psos_[uint32_t(fmt) | uint32_t(kind) << 16];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs_->GetBufferPointer(), vs_->GetBufferSize()};
    ID3DBlob* ps = kind == 1 ? ps_trace_.Get() : kind == 2 ? ps_resolve_.Get() : ps_.Get();
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    auto& b = d.BlendState.RenderTarget[0];
    // colour times the shadow factor, alpha kept (the trace writes its own target whole)
    b.BlendEnable = kind != 1;
    b.SrcBlend = D3D12_BLEND_ZERO;
    b.DestBlend = D3D12_BLEND_SRC_COLOR;
    b.BlendOp = D3D12_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D12_BLEND_ZERO;
    b.DestBlendAlpha = D3D12_BLEND_ONE;
    b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.RenderTargetWriteMask = kind == 1 ? D3D12_COLOR_WRITE_ENABLE_ALL
                                        : D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                                              D3D12_COLOR_WRITE_ENABLE_BLUE;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = fmt;
    d.SampleDesc.Count = 1;
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) {
        LOGE("rt shadows: pipeline for format %u failed", uint32_t(fmt));
        return nullptr;
    }
    return pso.Get();
}

// Some drivers initialize their DXR builder on the first recorded build.
// Run a minimal indexed build during loading. Keep it separate from the
// live scene and retire its buffers with the loading frame's fence.
void RtShadows::WarmBuild(ID3D12GraphicsCommandList* cl) {
    ComPtr<ID3D12GraphicsCommandList4> list;
    if (!release_ || FAILED(cl->QueryInterface(IID_PPV_ARGS(&list)))) return;
    Slot tmp{};
    struct Triangle { float v[9]; uint32_t i[3]; };
    constexpr Triangle triangle{{0,0,0, 1,0,0, 0,1,0}, {0,1,2}};
    if (!Ensure(tmp.upload, tmp.upload_size, sizeof(triangle), true, D3D12_RESOURCE_STATE_GENERIC_READ)) return;
    void* mapped = nullptr;
    if (FAILED(tmp.upload->Map(0, nullptr, &mapped))) return;
    std::memcpy(mapped, &triangle, sizeof(triangle));
    tmp.upload->Unmap(0, nullptr);
    D3D12_RAYTRACING_GEOMETRY_DESC geo{};
    geo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geo.Triangles.VertexBuffer = {tmp.upload->GetGPUVirtualAddress(), 12};
    geo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geo.Triangles.VertexCount = geo.Triangles.IndexCount = 3;
    geo.Triangles.IndexBuffer = tmp.upload->GetGPUVirtualAddress() + sizeof(triangle.v);
    geo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
    build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    build.Inputs.NumDescs = 1;
    build.Inputs.pGeometryDescs = &geo;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
    dev_->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &info);
    if (!info.ResultDataMaxSizeInBytes ||
        !Ensure(tmp.blas, tmp.blas_size, info.ResultDataMaxSizeInBytes, false,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) ||
        !Ensure(tmp.scratch, tmp.scratch_size, info.ScratchDataSizeInBytes, false,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) return;
    build.DestAccelerationStructureData = tmp.blas->GetGPUVirtualAddress();
    build.ScratchAccelerationStructureData = tmp.scratch->GetGPUVirtualAddress();
    list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    release_(std::move(tmp.upload));
    release_(std::move(tmp.scratch));
    release_(std::move(tmp.blas));
}

void RtShadows::Apply(ID3D12GraphicsCommandList* cl, uint32_t slot, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt,
                      D3D12_GPU_DESCRIPTOR_HANDLE depth_srv, D3D12_CPU_DESCRIPTOR_HANDLE traced_srv, uint32_t w,
                      uint32_t h, const Params& p, const CloudConstants& cloud, bool shadows) {
    failure_ = "invalid target";
    if (!w || !h) return;
    Gather(p.vp);
    failure_ = "no opaque triangles";
    if (indices_.empty()) return;
    ComPtr<ID3D12GraphicsCommandList4> cl4;
    failure_ = "DXR command list unavailable";
    if (FAILED(cl->QueryInterface(IID_PPV_ARGS(&cl4)))) return;
    ID3D12PipelineState* pso = Pipeline(fmt, 0);
    failure_ = "shadow pipeline unavailable";
    if (!pso) return;
    failure_ = "scene allocation or map failed";
    Slot& s = slots_[slot % kSlots];

    // this frame's upload buffer: the opaque positions and indices, the alpha tested positions, their blob (indices,
    // texture coordinates, each triangle's mask, the mask table and the masks' bytes) and the instances
    const bool cutouts = !cidx_.empty();
    auto align = [](uint64_t v) { return (v + 255) & ~255ull; };
    auto a16 = [](uint64_t v) { return (v + 15) & ~15ull; };
    uint64_t vbytes = positions_.size() * sizeof(float);
    uint64_t ioff = align(vbytes);
    uint64_t ibytes = indices_.size() * sizeof(uint32_t);
    uint64_t cpoff = align(ioff + ibytes);
    uint64_t cpbytes = cpos_.size() * sizeof(float);
    uint64_t blob = align(cpoff + cpbytes);
    // offsets inside the blob
    uint64_t b_uv = a16(cidx_.size() * 4), b_tri = a16(b_uv + cuv_.size() * 4), b_hdr = a16(b_tri + ctri_.size() * 4);
    uint64_t b_data = a16(b_hdr + masks_.size() * 8), mask_bytes = 0;
    for (const auto& m : masks_) mask_bytes += m->alpha.size();
    uint64_t instoff = align(blob + b_data + mask_bytes + 4);
    uint64_t total = instoff + 2 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
    const bool reuse = app::Get().rt_reuse_scene && s.scene_revision == scene_revision_ && s.map && s.tlas;
    if (reuse) ++scene_reuses_; else ++scene_builds_;
    if (!reuse) {
        const bool reuse_opaque = app::Get().rt_reuse_scene && s.blas && opaque_revision_ != 0 &&
                                  s.opaque_revision == opaque_revision_;
        const bool reuse_cutout = app::Get().rt_reuse_scene && cutouts && s.cblas && cutout_revision_ != 0 &&
                                  s.cutout_revision == cutout_revision_;
        s.scene_revision = s.opaque_revision = s.cutout_revision = 0; // publish only after successful recording
        if (!s.map || s.upload_size < total) {
            s.map = nullptr;
            if (!Ensure(s.upload, s.upload_size, total, true, D3D12_RESOURCE_STATE_GENERIC_READ)) return;
            if (FAILED(s.upload->Map(0, nullptr, reinterpret_cast<void**>(&s.map)))) return;
        }
        std::memcpy(s.map, positions_.data(), vbytes);
        std::memcpy(s.map + ioff, indices_.data(), ibytes);
        if (cutouts) {
            std::memcpy(s.map + cpoff, cpos_.data(), cpbytes);
            uint8_t* bl = s.map + blob;
            std::memcpy(bl, cidx_.data(), cidx_.size() * 4);
            std::memcpy(bl + b_uv, cuv_.data(), cuv_.size() * 4);
            std::memcpy(bl + b_tri, ctri_.data(), ctri_.size() * 4);
            uint64_t at = 0;
            for (size_t k = 0; k < masks_.size(); k++) {
                const CutoutMask* m = masks_[k].get();
                uint32_t hdr[2] = {uint32_t(at), m->w | m->h << 16};
                std::memcpy(bl + b_hdr + k * 8, hdr, 8);
                std::memcpy(bl + b_data + at, m->alpha.data(), m->alpha.size());
                at += m->alpha.size();
            }
        }
        D3D12_GPU_VIRTUAL_ADDRESS up = s.upload->GetGPUVirtualAddress();

        D3D12_RAYTRACING_GEOMETRY_DESC geo{};
        geo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        geo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geo.Triangles.VertexBuffer = {up, 12};
        geo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geo.Triangles.VertexCount = UINT(positions_.size() / 3);
        geo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        geo.Triangles.IndexCount = UINT(indices_.size());
        geo.Triangles.IndexBuffer = up + ioff;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottom{};
        bottom.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        bottom.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        bottom.NumDescs = 1;
        bottom.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        bottom.pGeometryDescs = &geo;
        // the alpha tested part: not opaque, so the shadow ray tests each triangle it meets against its mask
        D3D12_RAYTRACING_GEOMETRY_DESC cgeo = geo;
        cgeo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
        cgeo.Triangles.VertexBuffer = {up + cpoff, 12};
        cgeo.Triangles.VertexCount = UINT(cpos_.size() / 3);
        cgeo.Triangles.IndexCount = UINT(cidx_.size());
        cgeo.Triangles.IndexBuffer = up + blob;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS cbottom = bottom;
        cbottom.pGeometryDescs = &cgeo;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bi{}, ci{}, ti{};
        if (!reuse_opaque) dev_->GetRaytracingAccelerationStructurePrebuildInfo(&bottom, &bi);
        if (cutouts && !reuse_cutout) dev_->GetRaytracingAccelerationStructurePrebuildInfo(&cbottom, &ci);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
        top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        top.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        top.NumDescs = cutouts ? 2 : 1;
        top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        top.InstanceDescs = up + instoff;
        dev_->GetRaytracingAccelerationStructurePrebuildInfo(&top, &ti);
        const auto as_state = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
        uint64_t scratch = std::max({bi.ScratchDataSizeInBytes, ci.ScratchDataSizeInBytes, ti.ScratchDataSizeInBytes});
        if ((!reuse_opaque && !Ensure(s.blas, s.blas_size, bi.ResultDataMaxSizeInBytes, false, as_state)) ||
            (cutouts && !reuse_cutout && !Ensure(s.cblas, s.cblas_size, ci.ResultDataMaxSizeInBytes, false, as_state)) ||
            !Ensure(s.tlas, s.tlas_size, ti.ResultDataMaxSizeInBytes, false, as_state) ||
            !Ensure(s.scratch, s.scratch_size, scratch, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
            (cutouts && !reuse_cutout && !Ensure(s.cscratch, s.cscratch_size, ci.ScratchDataSizeInBytes, false,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS))) {
            return;
        }
        D3D12_RAYTRACING_INSTANCE_DESC inst[2] = {};
        inst[0].Transform[0][0] = inst[0].Transform[1][1] = inst[0].Transform[2][2] = 1;
        inst[0].InstanceMask = 0x01;  // the opaque world: what reflections and GI trace
        inst[0].AccelerationStructure = s.blas->GetGPUVirtualAddress();
        if (cutouts) {
            inst[1] = inst[0];
            inst[1].InstanceMask = 0x02;  // alpha tested: the shadows only
            inst[1].InstanceID = 1;
            inst[1].AccelerationStructure = s.cblas->GetGPUVirtualAddress();
        }
        std::memcpy(s.map + instoff, inst, sizeof(inst));

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.Inputs = bottom;
        build.DestAccelerationStructureData = s.blas->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = s.scratch->GetGPUVirtualAddress();
        if (!reuse_opaque) cl4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        else ++opaque_blas_reuses_;
        if (reuse_cutout) ++cutout_blas_reuses_;
        if (cutouts && !reuse_cutout) {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC cb{};
            cb.Inputs = cbottom;
            cb.DestAccelerationStructureData = s.cblas->GetGPUVirtualAddress();
            cb.ScratchAccelerationStructureData = s.cscratch->GetGPUVirtualAddress();
            cl4->BuildRaytracingAccelerationStructure(&cb, 0, nullptr);
        }
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // no resource: every UAV write, the scratch and the BLAS
        cl4->ResourceBarrier(1, &uav);
        build.Inputs = top;
        build.DestAccelerationStructureData = s.tlas->GetGPUVirtualAddress();
        cl4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        cl4->ResourceBarrier(1, &uav);
        s.scene_revision = scene_revision_;
        s.opaque_revision = opaque_revision_;
        s.cutout_revision = cutouts ? cutout_revision_ : 0;
    }
    const auto scene_up = s.upload->GetGPUVirtualAddress();
    built_ = true;
    scene_ = {s.tlas->GetGPUVirtualAddress(), scene_up, scene_up + ioff};
    failure_ = "scene only";
    if (!shadows) return;

    // the shadow pass
    struct {
        float inv_vp[16], sun[4], eye[4], size[4];
        uint32_t cut_at[4];
        float soft[4];
    } c;
    static_assert(sizeof(c) == 36 * 4);
    std::memcpy(c.inv_vp, p.inv_shadow_vp, sizeof(c.inv_vp));
    float len = std::sqrt(p.sun[0] * p.sun[0] + p.sun[1] * p.sun[1] + p.sun[2] * p.sun[2]);
    failure_ = "invalid sun direction";
    if (!std::isfinite(len) || len <= 1e-6f) return;
    for (int k = 0; k < 3; k++) c.sun[k] = p.sun[k] / len;
    c.sun[3] = p.sun[3];
    std::memcpy(c.eye, p.eye, sizeof(c.eye));
    c.size[0] = float(w);
    c.size[1] = float(h);
    c.size[2] = 1.0f / float(w);
    c.size[3] = 1.0f / float(h);
    c.cut_at[0] = uint32_t(b_uv);
    c.cut_at[1] = uint32_t(b_tri);
    c.cut_at[2] = uint32_t(b_hdr);
    c.cut_at[3] = uint32_t(b_data);
    std::memcpy(c.soft, p.soft, sizeof(c.soft));
    // soft: the trace into its own target, then the filter over the colour; else one hard ray a pixel
    bool soft = p.soft[3] > 0 && p.soft[0] > 0 && EnsureTraced(w, h);
    ID3D12PipelineState* trace = soft ? Pipeline(DXGI_FORMAT_R16G16B16A16_FLOAT, 1) : nullptr;
    ID3D12PipelineState* resolve = soft ? Pipeline(fmt, 2) : nullptr;
    soft = soft && trace && resolve;
    if (soft) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(traced_.Get(), &sv, traced_srv);
    }
    cl->SetGraphicsRootSignature(root_.Get());
    cl->SetGraphicsRootShaderResourceView(0, s.tlas->GetGPUVirtualAddress());
    cl->SetGraphicsRootDescriptorTable(1, depth_srv);
    cl->SetGraphicsRoot32BitConstants(2, 36, &c, 0);
    cl->SetGraphicsRootShaderResourceView(4, scene_up + blob);
    cl->SetGraphicsRoot32BitConstants(3, 16, &cloud, 0);
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto to = [&](D3D12_RESOURCE_STATES want) {
        if (traced_state_ == want) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = traced_.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = traced_state_;
        b.Transition.StateAfter = want;
        cl->ResourceBarrier(1, &b);
        traced_state_ = want;
    };
    if (soft) {
        to(D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE trtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        cl->SetPipelineState(trace);
        cl->OMSetRenderTargets(1, &trtv, FALSE, nullptr);
        cl->DrawInstanced(3, 1, 0, 0);
        to(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->SetPipelineState(resolve);
    } else {
        cl->SetPipelineState(pso);
    }
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->DrawInstanced(3, 1, 0, 0);
    shadow_drawn_ = true;
    failure_ = nullptr;
}

bool RtShadows::EnsureTraced(uint32_t w, uint32_t h) {
    if (traced_ && traced_w_ == w && traced_h_ == h) return true;
    if (traced_ && release_) release_(std::move(traced_));
    traced_.Reset();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    traced_state_ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, traced_state_, nullptr,
                                             IID_PPV_ARGS(&traced_))))
        return false;
    dev_->CreateRenderTargetView(traced_.Get(), nullptr, rtv_heap_->GetCPUDescriptorHandleForHeapStart());
    traced_w_ = w;
    traced_h_ = h;
    return true;
}

}  // namespace gpu
