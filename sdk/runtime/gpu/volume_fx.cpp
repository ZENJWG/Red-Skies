// The shared effects volume (volume_fx.h)
#include "volume_fx.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gpu {
namespace {
constexpr DXGI_FORMAT kHalf4 = DXGI_FORMAT_R16G16B16A16_FLOAT, kFloat2 = DXGI_FORMAT_R32G32_FLOAT;
constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                kReadAll = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                kIndirect = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
constexpr uint32_t kTiles = (4096 / 8) * (2304 / 8);
constexpr uint32_t kReadFrames = 4;
// the constants (SparseVolumeCommon.hlsl VC)
struct Constants {
    float grid[4];
    int32_t lo[8][4], lop[8][4];
    float res[4], set[4], misc[4], pvp[16], prev[4];
    uint32_t in[4];
    float look[4];
    float site[8][4];
};
static_assert(sizeof(Constants) == 16 * (1 + 8 + 8 + 3 + 4 + 1 + 1 + 1 + 8));
}  // namespace

bool VolumeFx::Fail(const char* what) {
    failed_ = true;
    ready_ = false;
    host_.log(what);
    return false;
}
void VolumeFx::To(ID3D12GraphicsCommandList* cl, Res& r, D3D12_RESOURCE_STATES want) {
    if (r.s == want || !r.r) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r.r.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, r.s, want};
    cl->ResourceBarrier(1, &b);
    r.s = want;
}
void VolumeFx::Uav(ID3D12GraphicsCommandList* cl, std::initializer_list<Res*> rs) {
    D3D12_RESOURCE_BARRIER b[8]{};
    uint32_t n = 0;
    for (Res* r : rs) b[n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, b[n++].UAV.pResource = r->r.Get();
    cl->ResourceBarrier(n, b);
}
bool VolumeFx::Buffer(Res& r, uint64_t bytes, bool uav, D3D12_HEAP_TYPE heap) {
    D3D12_HEAP_PROPERTIES hp{heap};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (uav) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r.s = heap == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
    return SUCCEEDED(host_.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, r.s, nullptr, IID_PPV_ARGS(r.r.ReleaseAndGetAddressOf())));
}
bool VolumeFx::Volume(Res& r, DXGI_FORMAT f) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    d.Width = d.Height = kAtlas, d.DepthOrArraySize = kAtlas, d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r.s = kUav;
    return SUCCEEDED(host_.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, r.s, nullptr, IID_PPV_ARGS(r.r.ReleaseAndGetAddressOf())));
}
bool VolumeFx::Image(Res& r, DXGI_FORMAT f, uint32_t w, uint32_t h) {
    if (r.r) host_.retire(std::move(r.r));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w, d.Height = h, d.DepthOrArraySize = 1, d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r.s = kUav;
    return SUCCEEDED(host_.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, r.s, nullptr, IID_PPV_ARGS(r.r.ReleaseAndGetAddressOf())));
}
void VolumeFx::Srv(D3D12_CPU_DESCRIPTOR_HANDLE at, ID3D12Resource* r, DXGI_FORMAT f, bool vol) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = f;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.ViewDimension = vol ? D3D12_SRV_DIMENSION_TEXTURE3D : D3D12_SRV_DIMENSION_TEXTURE2D;
    if (vol) d.Texture3D.MipLevels = 1;
    else d.Texture2D.MipLevels = 1;
    host_.dev->CreateShaderResourceView(r, &d, at);
}
void VolumeFx::Uaview(D3D12_CPU_DESCRIPTOR_HANDLE at, ID3D12Resource* r, DXGI_FORMAT f, bool vol) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = vol ? D3D12_UAV_DIMENSION_TEXTURE3D : D3D12_UAV_DIMENSION_TEXTURE2D;
    if (vol) d.Texture3D.WSize = kAtlas;
    host_.dev->CreateUnorderedAccessView(r, nullptr, &d, at);
}

bool VolumeFx::Init(const Host& h) {
    if (ready_) return true;
    if (failed_) return false;
    host_ = h;
    D3D12_STATIC_SAMPLER_DESC sm[2]{};
    for (uint32_t i = 0; i < 2; i++) {
        sm[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sm[i].AddressU = sm[i].AddressV = sm[i].AddressW = i ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sm[i].MaxLOD = D3D12_FLOAT32_MAX, sm[i].ShaderRegister = i, sm[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        sm[i].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    }
    auto root = [&](const std::vector<D3D12_ROOT_PARAMETER>& p, ComPtr<ID3D12RootSignature>& out) {
        D3D12_ROOT_SIGNATURE_DESC d{UINT(p.size()), p.data(), 2, sm, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sig, err;
        return SUCCEEDED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) &&
               SUCCEEDED(host_.dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&out)));
    };
    auto desc = [](D3D12_ROOT_PARAMETER_TYPE t, uint32_t reg) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = t, p.Descriptor.ShaderRegister = reg;
        return p;
    };
    auto table = [](const D3D12_DESCRIPTOR_RANGE* r, uint32_t n) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p.DescriptorTable = {n, r};
        return p;
    };
    constexpr auto SRV = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    // the scene's depth, the noise, the fluid, the volume (its smoke, fire, light, last light), the marched images
    const D3D12_DESCRIPTOR_RANGE srvs[5] = {{SRV, 1, 0, 0, 0}, {SRV, 2, 13, 0, 1}, {SRV, 1, 24, 0, 3}, {SRV, 7, 30, 0, 4}, {SRV, 1, 28, 0, 11}};
    const D3D12_DESCRIPTOR_RANGE uavs[1] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 6, 7, 0, 0}};
    std::vector<D3D12_ROOT_PARAMETER> p;
    p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_CBV, 0));
    p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_CBV, 1));
    for (uint32_t u = 0; u < 7; u++) p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_UAV, u));                  // 2 to 8
    for (uint32_t t : {20u, 21u, 22u, 23u, 26u, 27u, 25u}) p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_SRV, t));  // 9 to 15
    p.push_back(table(srvs, 5));  // 16
    p.push_back(table(uavs, 1));  // 17
    for (uint32_t t : {29u, 37u, 38u}) p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_SRV, t));  // 18 to 20: the fluid's
    if (!root(p, root_)) return Fail("effects volume: its root signature failed: particles are drawn one by one");
    const D3D12_DESCRIPTOR_RANGE dr[3] = {{SRV, 1, 0, 0, 0}, {SRV, 2, 7, 0, 1}, {SRV, 2, 34, 0, 3}};
    std::vector<D3D12_ROOT_PARAMETER> q = {p[0], p[1], table(dr, 3)};
    if (!root(q, draw_root_)) return Fail("effects volume: its draws' root signature failed: particles are drawn one by one");
    static const char* const kNames[kPasses] = {"csvclear", "csvblobs", "csvalloc", "csvargs", "csvlink", "csvinject",
                                                "csvlight", "csvbounds", "csvmarch", "csvtemporal"};
    for (int i = 0; i < kPasses; i++) {
        ID3DBlob* cs = host_.compile("kVolume", kNames[i], "cs_6_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root_.Get();
        if (cs) d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        if (!cs || FAILED(host_.dev->CreateComputePipelineState(&d, IID_PPV_ARGS(cs_[i].ReleaseAndGetAddressOf()))))
            return Fail((std::string("effects volume: ") + kNames[i] + " failed: particles are drawn one by one").c_str());
    }
    ID3DBlob* vs = host_.compile("kVolumeDraw", "vsvfull", "vs_6_0");
    for (int i = 0; i < 3 && vs; i++) {
        ID3DBlob* ps = host_.compile("kVolumeDraw", i == 2 ? "psvmv" : i ? "psvoit" : "psvmom", "ps_6_0");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = draw_root_.Get();
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        if (ps) d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        d.SampleMask = ~0u, d.SampleDesc.Count = 1;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 2;
        d.RTVFormats[0] = i ? kHalf4 : DXGI_FORMAT_R32_FLOAT, d.RTVFormats[1] = i ? kHalf4 : DXGI_FORMAT_R32G32B32A32_FLOAT;
        for (int k = 0; k < 2; k++) {
            auto& b = d.BlendState.RenderTarget[k];
            b.BlendEnable = TRUE, b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            b.SrcBlend = b.DestBlend = b.SrcBlendAlpha = b.DestBlendAlpha = D3D12_BLEND_ONE;
            b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        d.BlendState.IndependentBlendEnable = TRUE;
        if (i == 2) {  // over the scene's motion by its weight
            d.NumRenderTargets = 1;
            d.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT, d.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
            auto& b = d.BlendState.RenderTarget[0];
            b.SrcBlend = D3D12_BLEND_SRC_ALPHA, b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            b.SrcBlendAlpha = D3D12_BLEND_ZERO;
        }
        if (!ps || FAILED(host_.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(draw_[i].ReleaseAndGetAddressOf())))) vs = nullptr;
    }
    if (!vs) return Fail("effects volume: its draws failed: particles are drawn one by one");
    D3D12_INDIRECT_ARGUMENT_DESC ia{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
    D3D12_COMMAND_SIGNATURE_DESC sd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &ia, 0};
    bool ok = SUCCEEDED(host_.dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&dispatch_)));
    for (Res& t : table_) ok = ok && Buffer(t, uint64_t(kLevels) * kTable * 4, true);
    ok = ok && Buffer(args_, 64, true) && Buffer(iargs_, 64, false) && Buffer(bricks_, kMaxBricks * 8ull, true) && Buffer(nodes_, kMaxNodes * 8ull, true) &&
         Buffer(heads_, kMaxBricks * 4ull, true) && Buffer(blobs_, kMaxBlobs * sizeof(Blob), true) &&
         Buffer(tiles_, kTiles * 24ull, true) && Buffer(read_, 64 * kReadFrames, false, D3D12_HEAP_TYPE_READBACK) &&
         Buffer(none_, 65536, true) && Volume(a_, kHalf4) && Volume(b_, kHalf4) && Volume(light_[0], kHalf4) && Volume(light_[1], kHalf4);
    if (!ok) return Fail("effects volume: its buffers could not be made: particles are drawn one by one");
    void* m = nullptr;
    if (SUCCEEDED(read_.r->Map(0, nullptr, &m))) read_map_ = static_cast<uint32_t*>(m), std::memset(m, 0, 64 * kReadFrames);
    host_.log("effects volume: ready: 8 levels of sparse bricks, 4096 bricks of 512 samples (82 MB)");
    ready_ = true;
    return true;
}

void VolumeFx::Build(ID3D12GraphicsCommandList* cl, const Frame& f) {
    cb_ = 0;
    if (!ready_) return;
    f_ = f;
    // (the march's size a multiple of nothing in particular: the tiles round up)
    const uint32_t w = std::clamp(uint32_t(f.full_w * f.q.scale + 0.5f), 64u, 4096u), h = std::clamp(uint32_t(f.full_h * f.q.scale + 0.5f), 64u, 2304u);
    if (!cur_.r || w != w_ || h != h_) {
        w_ = w, h_ = h;
        have_ = false, cb_ = 0;
        if (!Image(cur_, kHalf4, w, h) || !Image(curz_, kFloat2, w, h) || !Image(hist_[0], kHalf4, w, h) || !Image(hist_[1], kHalf4, w, h)) {
            Fail("effects volume: its images could not be made: particles are drawn one by one");
            return;
        }
    }
    frame_++;
    const uint32_t now = frame_ & 1u, last = now ^ 1u;
    if (read_map_) {
        const uint32_t* r = read_map_ + (frame_ % kReadFrames) * 16;
        stats_ = {r[0], r[1], r[2], r[10]};
        // out of bricks (or places in their lists): coarser cells for all, at once, and finer again slowly
        const float full = std::max(float(stats_.wanted) / float(std::min(f.q.bricks, kMaxBricks)), float(stats_.nodes) / float(kMaxNodes));
        if (full > 0.92f) coarser_ = std::max(coarser_ * 0.9f, 0.15f);
        else if (full < 0.6f) coarser_ = std::min(coarser_ * 1.01f, 1.0f);
    }
    const bool have = have_ && !f.cut;
    Constants c{};
    c.grid[0] = f.q.cell, c.grid[1] = float(std::min(f.q.bricks, kMaxBricks)), c.grid[2] = float(kMaxNodes), c.grid[3] = float(kMaxBlobs);
    for (uint32_t l = 0; l < kLevels; l++)
        for (int k = 0; k < 3; k++) {
            c.lop[l][k] = lo_[l][k];
            c.lo[l][k] = lo_[l][k] = int32_t(std::floor(f.eye[k] / (f.q.cell * float(1u << l) * 7.0f))) - int32_t(kSide / 2);
        }
    c.res[0] = float(w), c.res[1] = float(h), c.res[2] = 1.0f / float(w), c.res[3] = 1.0f / float(h);
    c.set[0] = f.q.steps, c.set[1] = f.q.detail * coarser_, c.set[2] = f.q.light_steps, c.set[3] = std::fmod(float(frame_ % 64) * 0.61803399f, 1.0f);
    c.misc[0] = c.misc[1] = have ? 1.0f : 0.0f, c.misc[2] = float(frame_ & 0xFFFF), c.misc[3] = float((w + 7) / 8);
    std::memcpy(c.pvp, pvp_, sizeof(pvp_));
    std::memcpy(c.prev, peye_, sizeof(peye_));
    const uint32_t extra = f.extra ? uint32_t(std::min<size_t>(f.extra->size(), 2048)) : 0;
    c.in[0] = f.list_first, c.in[1] = f.parts ? std::min(f.list_max, kMaxBlobs - extra) : 0;
    c.in[2] = f.q.fresh_light ? 1 : 0;
    c.look[0] = 1.0f, c.look[1] = 0.6f, c.look[2] = 0.6f;
    std::memcpy(&c.look[3], &extra, 4);
    if (f.fluid.on) {
        c.site[0][0] = f.fluid.cell[0], c.site[0][1] = f.fluid.cell[1], c.site[0][2] = f.fluid.between, c.site[0][3] = 1;
        for (int d = 0; d < 2; d++)
            for (int k = 0; k < 3; k++) c.site[1 + d][k] = float(f.fluid.lo[1][d][k]), c.site[3 + d][k] = float(f.fluid.lo[0][d][k]);
        for (int k = 0; k < 3; k++) c.site[5][k] = f.fluid.dim[k];
    }
    Upload cb = host_.upload(sizeof(c));
    std::memcpy(cb.cpu, &c, sizeof(c));
    cb_ = cb.gpu;
    Upload ex = host_.upload(std::max<uint64_t>(extra, 1) * sizeof(Blob));
    if (extra) std::memcpy(ex.cpu, f.extra->data(), extra * sizeof(Blob));

    Slots s = host_.slots(18);
    auto at = [&](uint32_t i) { D3D12_CPU_DESCRIPTOR_HANDLE x = s.cpu; x.ptr += size_t(i) * host_.inc; return x; };
    Srv(at(0), f.depth, f.depth_fmt, false);
    Srv(at(1), f.noise[0], kHalf4, true);
    Srv(at(2), f.noise[1], DXGI_FORMAT_R16G16_FLOAT, true);
    Srv(at(3), f.fluid.on ? f.fluid.state[0] : nullptr, kHalf4, true);
    Srv(at(11), f.fluid.on ? f.fluid.state[1] : nullptr, kHalf4, true);
    Srv(at(4), a_.r.Get(), kHalf4, true);
    Srv(at(5), b_.r.Get(), kHalf4, true);
    Srv(at(6), light_[now].r.Get(), kHalf4, true);
    Srv(at(7), light_[last].r.Get(), kHalf4, true);
    Srv(at(8), cur_.r.Get(), kHalf4, false);
    Srv(at(9), curz_.r.Get(), kFloat2, false);
    Srv(at(10), hist_[last].r.Get(), kHalf4, false);
    Uaview(at(12), a_.r.Get(), kHalf4, true);
    Uaview(at(13), b_.r.Get(), kHalf4, true);
    Uaview(at(14), light_[now].r.Get(), kHalf4, true);
    Uaview(at(15), cur_.r.Get(), kHalf4, false);
    Uaview(at(16), curz_.r.Get(), kFloat2, false);
    Uaview(at(17), hist_[now].r.Get(), kHalf4, false);

    for (Res* r : {&table_[now], &args_, &bricks_, &nodes_, &heads_, &blobs_, &tiles_, &a_, &b_, &light_[now], &cur_, &curz_, &hist_[now]})
        To(cl, *r, kUav);
    To(cl, table_[last], kRead);
    To(cl, light_[last], kRead);
    To(cl, hist_[last], kRead);
    To(cl, none_, kRead);
    const D3D12_GPU_VIRTUAL_ADDRESS none = none_.r->GetGPUVirtualAddress();
    cl->SetComputeRootSignature(root_.Get());
    cl->SetComputeRootConstantBufferView(0, f.mp);
    cl->SetComputeRootConstantBufferView(1, cb.gpu);
    Res* us[7] = {&table_[now], &args_, &bricks_, &nodes_, &heads_, &blobs_, &tiles_};
    for (uint32_t i = 0; i < 7; i++) cl->SetComputeRootUnorderedAccessView(2 + i, us[i]->r->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(9, f.parts ? f.parts : none);
    cl->SetComputeRootShaderResourceView(10, f.parts ? f.lists : none);
    cl->SetComputeRootShaderResourceView(11, f.parts ? f.counts : none);
    cl->SetComputeRootShaderResourceView(12, ex.gpu);
    cl->SetComputeRootShaderResourceView(13, none);
    cl->SetComputeRootShaderResourceView(14, table_[last].r->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(15, f.fluid.on ? f.fluid.table[0] : none);
    cl->SetComputeRootShaderResourceView(18, f.fluid.on ? f.fluid.table[1] : none);
    cl->SetComputeRootShaderResourceView(19, f.fluid.on ? f.fluid.bricks : none);
    cl->SetComputeRootShaderResourceView(20, f.fluid.on ? f.fluid.args : none);
    cl->SetComputeRootDescriptorTable(16, s.gpu);
    D3D12_GPU_DESCRIPTOR_HANDLE ug = s.gpu;
    ug.ptr += uint64_t(12) * host_.inc;
    cl->SetComputeRootDescriptorTable(17, ug);
    // (the counts go on being written while they start the passes: the arguments are a copy of them)
    auto counted = [&] {
        To(cl, args_, D3D12_RESOURCE_STATE_COPY_SOURCE);
        To(cl, iargs_, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyBufferRegion(iargs_.r.Get(), 0, args_.r.Get(), 0, 64);
        To(cl, args_, kUav);
        To(cl, iargs_, kIndirect);
    };
    auto run = [&](int pass, uint32_t x, uint32_t y = 1) {
        cl->SetPipelineState(cs_[pass].Get());
        cl->Dispatch(x, y, 1);
    };
    auto run_for = [&](int pass, uint32_t offset) {
        cl->SetPipelineState(cs_[pass].Get());
        cl->ExecuteIndirect(dispatch_.Get(), 1, iargs_.r.Get(), offset, nullptr, 0);
    };
    constexpr uint32_t kForBlobs = 16, kForBricks = 28;  // V_DBLOBS, V_DBRICKS
    const uint32_t tw = (w + 7) / 8, th = (h + 7) / 8;
    run(kClear, (std::max(kLevels * kTable, tw * th * 6) + 255) / 256);
    Uav(cl, {&table_[now], &args_, &tiles_});
    counted();
    run_for(kBlobs, kForBlobs);
    Uav(cl, {&table_[now], &args_, &blobs_});
    run(kAlloc, kLevels * kTable / 256);
    Uav(cl, {&table_[now], &args_, &bricks_, &heads_});
    run(kArgs, 1);
    Uav(cl, {&args_});
    run_for(kLink, kForBlobs);
    Uav(cl, {&args_, &nodes_, &heads_});
    counted();
    run_for(kInject, kForBricks);
    To(cl, a_, kRead);
    To(cl, b_, kRead);
    To(cl, table_[now], kRead);
    cl->SetComputeRootShaderResourceView(13, table_[now].r->GetGPUVirtualAddress());
    run_for(kLight, kForBricks);
    run_for(kBounds, kForBricks);
    Uav(cl, {&tiles_});
    To(cl, light_[now], kRead);
    run(kMarch, tw, th);
    To(cl, cur_, kRead);
    To(cl, curz_, kReadAll);
    run(kTemporal, tw, th);
    To(cl, hist_[now], kReadAll);
    if (read_map_) {
        To(cl, args_, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyBufferRegion(read_.r.Get(), (frame_ % kReadFrames) * 64, args_.r.Get(), 0, 64);
    }
    std::memcpy(pvp_, f.vp, sizeof(pvp_));
    std::memcpy(peye_, f.eye, sizeof(peye_));
    have_ = true;
}

D3D12_GPU_DESCRIPTOR_HANDLE VolumeFx::DrawTable(ID3D12Resource* mom0, ID3D12Resource* mom1, bool motion) {
    Slots s = host_.slots(5);
    auto at = [&](uint32_t i) { D3D12_CPU_DESCRIPTOR_HANDLE x = s.cpu; x.ptr += size_t(i) * host_.inc; return x; };
    Srv(at(0), motion ? nullptr : f_.depth, f_.depth_fmt, false);
    Srv(at(1), mom0, motion ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R32_FLOAT, false);
    Srv(at(2), mom1, DXGI_FORMAT_R32G32B32A32_FLOAT, false);
    Srv(at(3), hist_[frame_ & 1u].r.Get(), kHalf4, false);
    Srv(at(4), curz_.r.Get(), kFloat2, false);
    return s.gpu;
}
void VolumeFx::Draw(ID3D12GraphicsCommandList* cl, int which, ID3D12Resource* mom0, ID3D12Resource* mom1,
                    D3D12_GPU_VIRTUAL_ADDRESS mp) {
    if (!ready_ || !cb_ || !have_) return;
    const D3D12_GPU_DESCRIPTOR_HANDLE t = DrawTable(mom0, mom1, which == 2);
    cl->SetGraphicsRootSignature(draw_root_.Get());
    cl->SetPipelineState(draw_[which].Get());
    cl->SetGraphicsRootConstantBufferView(0, mp ? mp : f_.mp);
    cl->SetGraphicsRootConstantBufferView(1, cb_);
    cl->SetGraphicsRootDescriptorTable(2, t);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);
}
void VolumeFx::DrawMoments(ID3D12GraphicsCommandList* cl) { Draw(cl, 0, nullptr, nullptr); }
void VolumeFx::DrawBlend(ID3D12GraphicsCommandList* cl, ID3D12Resource* mom0, ID3D12Resource* mom1) { Draw(cl, 1, mom0, mom1); }
void VolumeFx::DrawMotion(ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS mp, ID3D12Resource* reactive) {
    Draw(cl, 2, reactive, nullptr, mp);
}

}  // namespace gpu
