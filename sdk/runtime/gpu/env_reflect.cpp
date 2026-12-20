#include "gpu/env_reflect.h"
#include "gpu/pso_cache.h"

#include <cstring>
#include <string>

#include "core/log.h"
#include "gpu/dxc.h"
#include "gpu/ext.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

// the info a pixel shader made with PixelKey::env writes (shaders.cpp kEnvHlsl): x the reflection direction
// (octahedral, 16 bits a component), y the game's weight of its reflection (10 bits a channel over 0 to 2; bit 30: a
// modulating pass, drawn with the cube at its neutral, bit 31: a 2x one, whose neutral is mid grey), z the game's cube texel (10 bits a channel: the reflection's brightness is matched to it), w
// the pixel's depth. All 0 where no env draw wrote
const char* kEnvReflectHlsl = R"(
RaytracingAccelerationStructure scene : register(t0);
Texture2D<float4> colour : register(t1);
Texture2D<float> depth : register(t2);
Texture2D<uint4> info : register(t3);
Texture2D<float4> sky : register(t4);  // the modern sky around the camera, radiance, longitude x latitude
ByteAddressBuffer positions : register(t5);
ByteAddressBuffer indices : register(t6);
SamplerState clamp_linear : register(s0);
cbuffer P : register(b0) {
    row_major float4x4 vp;
    row_major float4x4 inv_vp;
    float4 eye, sun, sun_col, amb, size;
    float4 misc;  // x: the sky map is there, y: the sky's exposure, z: glossy (Fresnel and the sun's glint)
};
static const float PI = 3.14159265;
// the sky a ray that hits nothing sees, as display colour: the modern sky's own, or the level's light without it.
// Downward rays (over the sea, which is not in the scene) see the sky mirrored and darkened as the water would
float3 SkyColour(float3 R) {
    float down = R.y < 0 ? 1 : 0;
    R.y = abs(R.y);
    float3 c;
    if (misc.x > 0) {
        float2 uv = float2(atan2(R.z, R.x) / (2.0 * PI) + 0.5, acos(clamp(R.y, -1.0, 1.0)) / PI);
        float3 L = sky.SampleLevel(clamp_linear, uv, 0).rgb;
        c = pow(saturate(1 - exp(-L * misc.y)), 1 / 2.2);
    } else {
        float up = saturate(R.y * 2);
        float glow = pow(saturate(dot(R, sun.xyz)), 8);
        c = saturate(lerp(amb.rgb * 1.6 + 0.1, amb.rgb * 1.1 + 0.05, up) + sun_col.rgb * 0.3 * glow);
    }
    return lerp(c, c * 0.35, down);
}
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 WorldAt(float2 px, float d) {
    float2 ndc = float2(px.x * size.z * 2 - 1, 1 - px.y * size.w * 2);
    float4 h = mul(inv_vp, float4(ndc, 1 - d, 1));
    return h.xyz / h.w;
}
float3 Vertex(uint i) { return asfloat(positions.Load3(i * 12)); }
float3 Unpack10(uint u) { return float3(u & 1023, (u >> 10) & 1023, (u >> 20) & 1023) / 1023.0; }
float3 OctDir(uint u) {
    float2 o = float2(u & 0xFFFF, u >> 16) / 65535.0 * 2 - 1;
    float3 n = float3(o.x, 1 - abs(o.x) - abs(o.y), o.y);
    if (n.y < 0) n.xz = (1 - abs(n.zx)) * float2(n.x >= 0 ? 1 : -1, n.z >= 0 ? 1 : -1);
    return normalize(n);
}
// how far apart, as an angle, the reflection directions of this pixel and its neighbours are: on a curved mirror (a
// canopy) a pixel sees a wide patch of sky
float Spread(int2 px, float3 R) {
    float c = 1.0;
    [unroll] for (uint k = 0; k < 4; k++) {
        int2 o = k == 0 ? int2(1, 0) : k == 1 ? int2(-1, 0) : k == 2 ? int2(0, 1) : int2(0, -1);
        uint4 n = info.Load(int3(px + o, 0));
        if (n.y != 0) c = min(c, dot(R, OctDir(n.x)));
    }
    return acos(clamp(c, -1.0, 1.0));
}
// the sky over that whole patch, not one point of it: the sky map has no mips, and one point a pixel caught single
// specks of cloud, white and blue sparkles crawling over the glass as it moved
float3 SkyOver(float3 R, float spread) {
    if (spread < 0.01) return SkyColour(R);
    float rad = min(spread, 0.6) * 0.6;
    float3 T = normalize(abs(R.y) < 0.9 ? cross(R, float3(0, 1, 0)) : cross(R, float3(1, 0, 0)));
    float3 B = cross(R, T);
    float3 sum = SkyColour(R);
    [unroll] for (uint k = 0; k < 12; k++) {
        float a = float(k) * 2.39996, s = sqrt((float(k) + 0.5) / 12.0) * rad;  // a sunflower disc
        sum += SkyColour(normalize(R + (T * cos(a) + B * sin(a)) * s));
    }
    return sum / 13.0;
}
float4 ps(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    uint4 e = info.Load(int3(px, 0));
    if (e.y == 0) discard;
    float d = depth.Load(int3(px, 0)), at = asfloat(e.w);
    // nothing nearer drawn since (an env pass without depth writes lies at or in front of the depth)
    if (d <= 0 || d > at + 2e-6 + at * 1e-3) discard;
    float3 w = Unpack10(e.y) * 2;
    float3 R = OctDir(e.x);
    float spread = Spread(px, R);
    float3 col = SkyOver(R, spread);  // a miss: the sky, never the game's cube map
    float3 p = WorldAt(i.p.xy, d);
    float dist = length(eye.xyz - p);
    // glossy: as real paint, lacquer and metal, more of the reflection at grazing angles and less face on (Schlick's
    // Fresnel, about the game's own weight: from 0.7 of it face on to nearly twice it at a glancing angle). The
    // normal is half way between the reflection and the eye
    float glint = 0;
    if (misc.z > 0) {
        float3 V = normalize(eye.xyz - p);
        float3 N = normalize(R + V);
        float f = pow(1.0 - saturate(dot(N, V)), 5.0);
        w *= lerp(0.7, 1.9, f);
        // the sun's own glint where the reflection looks into it (checked below: only when the ray met nothing)
        glint = pow(saturate(dot(R, sun.xyz)), 900.0) * 6.0 * saturate(sun.y * 6.0);
    }
    RayDesc r;
    r.Origin = p + R * (0.05 + dist * 0.002);
    r.Direction = R;
    // a curved mirror (a canopy) is flat triangles under smooth normals: a ray leaving one meets its neighbours, or
    // the frame around it, a hand's width away. Those hits were lit flat, triangle by triangle, and sparkled white
    // over the glass; anything that near is the surface itself, so the ray starts past it
    r.TMin = 0.25 + dist * 0.004;
    r.TMax = misc.w>=1.5?30000.0:misc.w>=0.5?10000.0:4000.0;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> q;
    bool traced = r.TMin < r.TMax && (misc.w>=1.5 || (dist < r.TMax && spread < (misc.w>=0.5?0.55:0.30)));
    bool hit=false;
    if (traced) { q.TraceRayInline(scene, 0, 0x01, r); q.Proceed(); hit=q.CommittedStatus()==COMMITTED_TRIANGLE_HIT; }
    if (hit) {
        glint = 0;
        float t = q.CommittedRayT();
        float3 h = r.Origin + R * t;
        bool found = false;
        float4 c = mul(vp, float4(h, 1));
        if (c.w > 0) {
            float2 uv = float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);
            if (all(uv > 0) && all(uv < 1)) {
                int2 hp = int2(uv * size.xy);
                float hd = depth.Load(int3(hp, 0));
                if (hd > 0 && length(WorldAt(hp + 0.5, hd) - h) < 2.0 + 0.03 * t) {
                    // filtered, not one pixel: a curved mirror squeezes the screen, and single pixels of it
                    // (foam, a lit edge) sparkled from pixel to pixel and frame to frame
                    col = colour.SampleLevel(clamp_linear, clamp(uv, size.zw * 0.5, 1 - size.zw * 0.5), 0).rgb;
                    // and over the patch of screen the pixel's spread of rays lands on, as the sky is
                    float3 side = normalize(abs(R.y) < 0.9 ? cross(R, float3(0, 1, 0)) : cross(R, float3(1, 0, 0)));
                    float4 c2 = mul(vp, float4(h + side * (min(spread, 0.6) * 0.6 * t), 1));
                    float ur = c2.w > 0 ? min(length(float2(c2.x / c2.w - c.x / c.w, c2.y / c2.w - c.y / c.w)) * 0.5, 0.04) : 0;
                    if (ur > size.z * 1.5) {
                        uint samples=misc.w>=1.5?8u:misc.w>=0.5?4u:2u;
                        [loop] for (uint k = 0; k < samples; k++) {
                            float a = float(k) * 2.39996, s = sqrt((float(k) + 0.5) / float(samples)) * ur;
                            float2 u2 = uv + float2(cos(a), sin(a) * size.x * size.w) * s;
                            col += colour.SampleLevel(clamp_linear, clamp(u2, size.zw * 0.5, 1 - size.zw * 0.5), 0).rgb;
                        }
                        col /= float(samples+1);
                    }
                    found = true;
                }
            }
        }
        if (!found) {
            uint3 ix = indices.Load3((q.CommittedPrimitiveIndex() + q.CommittedInstanceID()) * 12);
            float3 a = Vertex(ix.x), b = Vertex(ix.y), f = Vertex(ix.z);
            float3 n = cross(b - a, f - a);
            n = dot(n, n) > 0 ? normalize(n) : float3(0, 1, 0);
            if (dot(n, R) > 0) n = -n;
            float ndl = saturate(dot(n, sun.xyz));
            if (ndl > 0 && misc.w>=0.5) {
                RayDesc sr;
                sr.Origin = h + n * 0.3;
                sr.Direction = sun.xyz;
                sr.TMin = 0;
                sr.TMax = 1e5;
                RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES |
                         RAY_FLAG_FORCE_OPAQUE> sq;
                sq.TraceRayInline(scene, 0, 0x01, sr);
                sq.Proceed();
                if (sq.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ndl = 0;
            }
            col = saturate(0.45 * (sun_col.rgb * ndl + amb.rgb));
        }
    }
    // as bright as the game's own reflection there, at most a quarter more: its cube maps are dim and soft by design,
    // and a traced ray returns the full colour of what it meets. In a closed room (the hangar) every ray met the
    // room's bright walls and their colour, added at a weight up to 2, clipped every shiny surface to one flat tan.
    // The traced reflection keeps its shape and colour; the game's keeps its brightness
    float3 game = Unpack10(e.z);
    const float3 Y = float3(0.2126, 0.7152, 0.0722);
    float lg = dot(game, Y), lc = dot(col, Y);
    col *= min(lg * 1.25 / max(lc, 1e-3), 1.0);
    col += sun_col.rgb * glint;  // past the matching: the game's dim cube never had the sun's disc
    float3 base = colour.Load(int3(px, 0)).rgb;
    if (e.y & 0x40000000u) {
        // modulating: the target was times (neutral + weight x (cube - neutral)); the cube's place taken by col
        bool twice = (e.y & 0x80000000u) != 0;
        float m = twice ? 2.0 : 1.0, neutral = twice ? 0.5 : 1.0;
        return float4(max(base * (1 + m * w * (col - neutral)), 0), 1);
    }
    return float4(base + w * col, 1);
}
)";

constexpr UINT kConstants = sizeof(EnvReflect::Params) / 4;

}  // namespace

bool EnvReflect::Init(ID3D12Device* dev, const DeviceCaps& caps, ReleaseFn release) {
    if (!caps.RayQuery()) return false;
    dev_ = dev;
    release_ = std::move(release);
    std::string err;
    vs_.Attach(dxc::Compile(kEnvReflectHlsl, "vs", "vs_6_5", err));
    if (vs_) ps_.Attach(dxc::Compile(kEnvReflectHlsl, "ps", "ps_6_5", err));
    if (!ps_) {
        LOGE("env reflections: shader compile failed: %s", err.c_str());
        return false;
    }
    // t0 the scene, t5 t6 its positions and indices (root views), b0 constants, t1-t4 a table, s0 linear clamp
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kViews, 1, 0, 0};
    D3D12_ROOT_PARAMETER params[5] = {};
    const UINT regs[3] = {0, 5, 6};
    for (int k = 0; k < 3; k++) {
        params[k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[k].Descriptor = {regs[k], 0};
        params[k].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[3].Constants = {0, 0, kConstants};
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable = {1, &srv};
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;  // longitude wraps
    smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC d{5, params, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> rs, rerr;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rerr)) ||
        FAILED(dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&root_)))) {
        LOGE("env reflections: root signature failed");
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)))) return false;
    return true;
}

void EnvReflect::To(ID3D12GraphicsCommandList* cl, Tex& t, D3D12_RESOURCE_STATES s) {
    if (t.state == s) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = t.res.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = t.state;
    b.Transition.StateAfter = s;
    cl->ResourceBarrier(1, &b);
    t.state = s;
}

bool EnvReflect::Begin(ID3D12GraphicsCommandList* cl, uint64_t frame, uint32_t w, uint32_t h) {
    if (info_.res) {
        D3D12_RESOURCE_DESC have = info_.res->GetDesc();
        if (have.Width != w || have.Height != h) {
            if (release_) release_(std::move(info_.res));
            info_.res.Reset();
        }
    }
    if (!info_.res) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = kInfoFormat;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_CLEAR_VALUE cv{kInfoFormat, {0, 0, 0, 0}};
        info_.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, info_.state, &cv,
                                                 IID_PPV_ARGS(&info_.res)))) {
            info_.res.Reset();
            return false;
        }
        dev_->CreateRenderTargetView(info_.res.Get(), nullptr, Rtv());
        begun_ = ~0ull;
    }
    To(cl, info_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (begun_ != frame) {
        const float zero[4] = {0, 0, 0, 0};
        cl->ClearRenderTargetView(Rtv(), zero, 0, nullptr);
        begun_ = frame;
    }
    return true;
}

ID3D12PipelineState* EnvReflect::Pipeline(DXGI_FORMAT fmt) {
    auto& pso = psos_[uint32_t(fmt)];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs_->GetBufferPointer(), vs_->GetBufferSize()};
    d.PS = {ps_->GetBufferPointer(), ps_->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask =
        D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = fmt;
    d.SampleDesc.Count = 1;
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) {
        LOGE("env reflections: pipeline for format %u failed", uint32_t(fmt));
        return nullptr;
    }
    return pso.Get();
}

void EnvReflect::Apply(ID3D12GraphicsCommandList* cl, const Views& views, ID3D12Resource* colour,
                       D3D12_RESOURCE_STATES& colour_state, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt,
                       ID3D12Resource* depth, ID3D12Resource* sky, const Params& p, D3D12_GPU_VIRTUAL_ADDRESS tlas,
                       D3D12_GPU_VIRTUAL_ADDRESS positions, D3D12_GPU_VIRTUAL_ADDRESS indices) {
    if (!info_.res || !colour || !depth) return;
    D3D12_RESOURCE_DESC cd = colour->GetDesc(), id = info_.res->GetDesc();
    if (cd.Width != id.Width || cd.Height != id.Height) return;
    ID3D12PipelineState* pso = Pipeline(fmt);
    if (!pso) return;
    // the frame so far, read where a reflected ray lands on screen
    if (copy_.res) {
        D3D12_RESOURCE_DESC have = copy_.res->GetDesc();
        if (have.Width != cd.Width || have.Height != cd.Height || have.Format != cd.Format) {
            if (release_) release_(std::move(copy_.res));
            copy_.res.Reset();
        }
    }
    if (!copy_.res) {
        D3D12_RESOURCE_DESC d = cd;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        copy_.state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, copy_.state, nullptr,
                                                 IID_PPV_ARGS(&copy_.res)))) {
            copy_.res.Reset();
            return;
        }
    }
    auto colour_to = [&](D3D12_RESOURCE_STATES s) {
        if (colour_state == s) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = colour;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = colour_state;
        b.Transition.StateAfter = s;
        cl->ResourceBarrier(1, &b);
        colour_state = s;
    };
    colour_to(D3D12_RESOURCE_STATE_COPY_SOURCE);
    To(cl, copy_, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(copy_.res.Get(), colour);
    To(cl, copy_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    colour_to(D3D12_RESOURCE_STATE_RENDER_TARGET);
    To(cl, info_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    auto cpu = [&](uint32_t k) { return D3D12_CPU_DESCRIPTOR_HANDLE{views.cpu.ptr + SIZE_T(k) * views.inc}; };
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    v.Format = cd.Format;
    dev_->CreateShaderResourceView(copy_.res.Get(), &v, cpu(0));
    v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dev_->CreateShaderResourceView(depth, &v, cpu(1));
    v.Format = kInfoFormat;
    dev_->CreateShaderResourceView(info_.res.Get(), &v, cpu(2));
    v.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    dev_->CreateShaderResourceView(sky, &v, cpu(3));  // null: a null view, and misc.x says so
    cl->SetGraphicsRootSignature(root_.Get());
    cl->SetPipelineState(pso);
    cl->SetGraphicsRootShaderResourceView(0, tlas);
    cl->SetGraphicsRootShaderResourceView(1, positions);
    cl->SetGraphicsRootShaderResourceView(2, indices);
    cl->SetGraphicsRoot32BitConstants(3, kConstants, &p, 0);
    cl->SetGraphicsRootDescriptorTable(4, views.gpu);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vpt{0, 0, float(cd.Width), float(cd.Height), 0, 1};
    D3D12_RECT sc{0, 0, LONG(cd.Width), LONG(cd.Height)};
    cl->RSSetViewports(1, &vpt);
    cl->RSSetScissorRects(1, &sc);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);
    To(cl, info_, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

}  // namespace gpu
