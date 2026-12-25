// The sparse fluid (sparse_fluid.h)
#include "sparse_fluid.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace gpu {
namespace {
constexpr DXGI_FORMAT kHalf4 = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                kIndirect = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
constexpr uint32_t kReadFrames = 4;
struct Constants {  // SparseFluidCommon.hlsl FC
    float grid[4];
    int32_t lo[2][4], loo[2][4];
    float air[4], set[4], burn[4], cool[4], low[4], atlas[4], world[4], world_size[4];
};
}  // namespace

bool SparseFluid::Fail(const char* what) {
    failed_ = true, ready_ = false;
    host_.log(what);
    return false;
}
void SparseFluid::To(ID3D12GraphicsCommandList* cl, Res& r, D3D12_RESOURCE_STATES want) {
    D3D12_RESOURCE_BARRIER b{};
    if (r.s == want) {
        if (want != kUav) return;
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, b.UAV.pResource = r.r.Get();
    } else {
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {r.r.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, r.s, want};
        r.s = want;
    }
    cl->ResourceBarrier(1, &b);
}

bool SparseFluid::Init(const VolumeFx::Host& h) {
    if (ready_) return true;
    if (failed_) return false;
    host_ = h;
    // (cells read and written in place)
    D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{kHalf4};
    if (FAILED(h.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) || !o.TypedUAVLoadAdditionalFormats ||
        FAILED(h.dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
        !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
        return Fail("sparse fluid: this GPU cannot read its cells in place: no fluid simulation");
    D3D12_STATIC_SAMPLER_DESC sm{};
    sm.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sm.AddressU = sm.AddressV = sm.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sm.MaxLOD = D3D12_FLOAT32_MAX, sm.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    std::vector<D3D12_ROOT_PARAMETER> p;
    auto desc = [&](D3D12_ROOT_PARAMETER_TYPE t, uint32_t reg) {
        D3D12_ROOT_PARAMETER x{};
        x.ParameterType = t, x.Descriptor.ShaderRegister = reg;
        p.push_back(x);
    };
    desc(D3D12_ROOT_PARAMETER_TYPE_CBV, 0);
    for (uint32_t i = 0; i < 6; i++) desc(D3D12_ROOT_PARAMETER_TYPE_UAV, i);  // 1 to 6
    for (uint32_t i = 0; i < 6; i++) desc(D3D12_ROOT_PARAMETER_TYPE_SRV, i);  // 7 to 12
    const D3D12_DESCRIPTOR_RANGE r[3] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 6, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 5, 6, 0, 5},
                                         {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 11, 0, 10}};
    D3D12_ROOT_PARAMETER t{};
    t.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, t.DescriptorTable = {3, r};
    p.push_back(t);  // 13
    D3D12_ROOT_SIGNATURE_DESC d{UINT(p.size()), p.data(), 1, &sm, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(h.dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root_))))
        return Fail("sparse fluid: its root signature failed: no fluid simulation");
    static const char* const kNames[kPasses] = {"csfclear", "csfkeep", "csfsource", "csfalloc", "csfargs", "csfnear", "csfadvect",
                                                "csfcurl", "csfreact", "csfdiv", "csfpress", "csfproject", "csfborder"};
    for (int i = 0; i < kPasses; i++) {
        ID3DBlob* cs = h.compile("kFluid", kNames[i], "cs_6_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = root_.Get();
        if (cs) cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        if (!cs || FAILED(h.dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(cs_[i].ReleaseAndGetAddressOf()))))
            return Fail((std::string("sparse fluid: ") + kNames[i] + " failed: no fluid simulation").c_str());
    }
    D3D12_INDIRECT_ARGUMENT_DESC ia{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
    D3D12_COMMAND_SIGNATURE_DESC sd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &ia, 0};
    if (FAILED(h.dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&dispatch_)))) return Fail("sparse fluid: no indirect dispatch: off");
    ready_ = true;
    return true;
}

bool SparseFluid::Make(uint32_t bricks) {
    auto put = [&](Res& r, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES s, D3D12_HEAP_TYPE heap) {
        if (r.r) host_.retire(std::move(r.r));
        D3D12_HEAP_PROPERTIES hp{heap};
        r.s = s;
        return SUCCEEDED(host_.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, s, nullptr, IID_PPV_ARGS(r.r.ReleaseAndGetAddressOf())));
    };
    auto buffer = [&](Res& r, uint64_t n, bool uav = true, D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = n, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1;
        d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (uav) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return put(r, d, heap == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON, heap);
    };
    dim_[0] = dim_[1] = 16, dim_[2] = std::max(bricks / 256, 1u);
    cap_ = dim_[0] * dim_[1] * dim_[2];
    auto image = [&](Res& r) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        d.Width = dim_[0] * 10, d.Height = dim_[1] * 10, d.DepthOrArraySize = UINT16(dim_[2] * 10), d.MipLevels = 1;
        d.Format = kHalf4, d.SampleDesc.Count = 1, d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return put(r, d, kUav, D3D12_HEAP_TYPE_DEFAULT);
    };
    bool ok = true;
    for (int i = 0; i < 2; i++)
        ok = ok && buffer(tab_[i], uint64_t(kDomains) * kTable * 4) && buffer(args_[i], 32) && buffer(iargs_[i], 32, false) &&
             buffer(bricks_[i], cap_ * 8ull) && buffer(act_[i], cap_ * 4ull) && buffer(pres_[i], cap_ * 512ull * 8) && image(s_[i]) && image(v_[i]);
    ok = ok && buffer(near_, cap_ * 24ull) && image(st_) && image(vt_) && image(curl_);
    if (ok && !read_.r) {
        ok = buffer(read_, 32 * kReadFrames, false, D3D12_HEAP_TYPE_READBACK);
        void* m = nullptr;
        if (ok && SUCCEEDED(read_.r->Map(0, nullptr, &m))) read_map_ = static_cast<uint32_t*>(m), std::memset(m, 0, 32 * kReadFrames);
    }
    have_ = false;
    if (!ok) return cap_ = 0, Fail("sparse fluid: its grids could not be made: no fluid simulation");
    char b[128];
    std::snprintf(b, sizeof b, "sparse fluid: %u bricks of 512 cells (%u MB)", cap_, uint32_t((uint64_t(cap_) * 1000 * 8 * 7 + uint64_t(cap_) * 512 * 16) >> 20));
    host_.log(b);
    return true;
}

void SparseFluid::Step(ID3D12GraphicsCommandList* cl, const Frame& f) {
    if (!ready_) return;
    if (cap_ != std::max(f.q.bricks / 256, 1u) * 256 && !Make(f.q.bricks)) return;
    if (f.cut) have_ = false, idle_ = 0, acc_ = 0;
    if (read_map_ && step_ >= kReadFrames) {
        const uint32_t* r = read_map_ + (step_ % kReadFrames) * 8;
        stats_ = {r[0], r[4]};
    }
    const bool fed = f.sources && std::any_of(f.sources->begin(), f.sources->end(), [](const Source& s) { return s.push <= 0; });
    // nothing there and nothing to come: no work at all
    if (fed) idle_ = 0;
    if (!have_ && !fed) return;
    rate_ = std::clamp(f.q.rate, 10.0f, 60.0f);
    acc_ += std::min(f.dt, 0.1f) * rate_;
    int n = 0;
    for (; acc_ >= 1.0f && n < 2; n++, acc_ -= 1.0f) One(cl, f, 1.0f / rate_);
    acc_ = std::min(acc_, 1.0f);
    if (n && !fed) {
        idle_ = stats_.bricks == 0 ? idle_ + 1 : 0;
        if (idle_ > kReadFrames + 4) have_ = false, idle_ = 0;
    }
}

void SparseFluid::One(ID3D12GraphicsCommandList* cl, const Frame& f, float dt) {
    const uint32_t was = now_, now = now_ ^ 1u;
    cell_[0] = f.q.cell, cell_[1] = f.q.cell * kCoarser;
    time_ += dt, step_++;
    Constants c{};
    c.grid[0] = cell_[0], c.grid[1] = cell_[1], c.grid[2] = dt, c.grid[3] = float(std::fmod(time_, 1000.0));
    for (uint32_t d = 0; d < kDomains; d++)
        for (int k = 0; k < 3; k++) {
            lo_[now][d][k] = int32_t(std::floor(f.eye[k] / (cell_[d] * 8))) - int32_t(kSide / 2);
            c.lo[d][k] = lo_[now][d][k], c.loo[d][k] = lo_[was][d][k];
        }
    const uint32_t ns = f.sources ? uint32_t(std::min<size_t>(f.sources->size(), kMaxSources)) : 0;
    c.air[0] = f.wind[0], c.air[1] = f.wind[1], c.air[2] = f.wind[2], c.air[3] = f.ground;
    c.set[0] = 13.0f, c.set[1] = 0.35f, c.set[2] = float(cap_), c.set[3] = float(ns);
    c.burn[0] = 2.6f, c.burn[1] = 1.5f, c.burn[2] = 1.3f, c.burn[3] = 1.1f;
    c.cool[0] = 1.1f, c.cool[1] = 0.55f, c.cool[2] = 0.10f, c.cool[3] = 0.22f;
    for (int k = 0; k < 3; k++) c.atlas[k] = float(dim_[k]);
    c.atlas[3] = 0.004f;
    // the bricks running out: the thinnest smoke goes first, over all of it, not whichever bricks came last whole (a
    // cloud cut off along a straight line)
    const float full = std::clamp((float(stats_.wanted) / float(cap_) - 0.6f) / 0.35f, 0.0f, 1.5f);
    c.low[0] = 0.012f * std::exp2(4.0f * full), c.low[1] = 0.012f + 0.12f * full;
    if (f.world)
        for (int k = 0; k < 3; k++) c.world[k] = f.world_at[k], c.world[3] = f.world_cell, c.world_size[k] = float(f.world_size[k]);
    VolumeFx::Upload cb = host_.upload(sizeof(c)), sb = host_.upload(std::max(ns, 1u) * sizeof(Source));
    std::memcpy(cb.cpu, &c, sizeof(c));
    if (ns) std::memcpy(sb.cpu, f.sources->data(), ns * sizeof(Source));
    VolumeFx::Slots sl = host_.slots(11);
    auto at = [&](uint32_t i) { D3D12_CPU_DESCRIPTOR_HANDLE x = sl.cpu; x.ptr += size_t(i) * host_.inc; return x; };
    Res* srvs[5] = {&s_[was], &v_[was], &st_, &vt_, &curl_};
    Res* uavs[5] = {&s_[now], &v_[now], &st_, &vt_, &curl_};
    for (uint32_t i = 0; i < 5; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = kHalf4, sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D, sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture3D.MipLevels = 1;
        host_.dev->CreateShaderResourceView(srvs[i]->r.Get(), &sv, at(i));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = kHalf4, uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D, uv.Texture3D.WSize = dim_[2] * 10;
        host_.dev->CreateUnorderedAccessView(uavs[i]->r.Get(), nullptr, &uv, at(5 + i));
    }
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R16_FLOAT, sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D, sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture3D.MipLevels = 1;
        host_.dev->CreateShaderResourceView(f.world, &sv, at(10));
    }
    if (!have_) {
        // (nothing before it: the last step's table and counts emptied, by running the clear on them)
        To(cl, tab_[was], kUav), To(cl, args_[was], kUav);
    } else {
        To(cl, tab_[was], kRead), To(cl, args_[was], kRead);
    }
    for (Res* r : {&bricks_[was], &act_[was], &pres_[was], &s_[was], &v_[was]}) To(cl, *r, kRead);
    for (Res* r : {&tab_[now], &args_[now], &bricks_[now], &act_[now], &pres_[now], &near_, &s_[now], &v_[now], &st_, &vt_, &curl_}) To(cl, *r, kUav);
    cl->SetComputeRootSignature(root_.Get());
    cl->SetComputeRootConstantBufferView(0, cb.gpu);
    Res* us[6] = {&tab_[now], &args_[now], &bricks_[now], &act_[now], &pres_[now], &near_};
    for (uint32_t i = 0; i < 6; i++) cl->SetComputeRootUnorderedAccessView(1 + i, us[i]->r->GetGPUVirtualAddress());
    Res* ss[4] = {&tab_[was], &args_[was], &bricks_[was], &act_[was]};
    for (uint32_t i = 0; i < 4; i++) cl->SetComputeRootShaderResourceView(7 + i, ss[i]->r->GetGPUVirtualAddress());
    cl->SetComputeRootShaderResourceView(11, sb.gpu);
    cl->SetComputeRootShaderResourceView(12, pres_[was].r->GetGPUVirtualAddress());
    cl->SetComputeRootDescriptorTable(13, sl.gpu);
    auto run = [&](int pass, uint32_t n) { cl->SetPipelineState(cs_[pass].Get()), cl->Dispatch(n, 1, 1); };
    const uint32_t clear = kDomains * kTable / 256;
    if (!have_) {
        cl->SetComputeRootUnorderedAccessView(1, tab_[was].r->GetGPUVirtualAddress());
        cl->SetComputeRootUnorderedAccessView(2, args_[was].r->GetGPUVirtualAddress());
        run(kClear, clear);
        To(cl, tab_[was], kRead), To(cl, args_[was], kRead);
        cl->SetComputeRootUnorderedAccessView(1, tab_[now].r->GetGPUVirtualAddress());
        cl->SetComputeRootUnorderedAccessView(2, args_[now].r->GetGPUVirtualAddress());
    }
    run(kClear, clear);
    To(cl, tab_[now], kUav), To(cl, args_[now], kUav);
    run(kKeep, (cap_ + 63) / 64);
    if (ns) run(kSource, ns);
    To(cl, tab_[now], kUav);
    run(kAlloc, clear);
    for (Res* r : {&tab_[now], &args_[now], &bricks_[now], &act_[now]}) To(cl, *r, kUav);
    run(kArgs, 1);
    To(cl, args_[now], D3D12_RESOURCE_STATE_COPY_SOURCE);
    To(cl, iargs_[now], D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyBufferRegion(iargs_[now].r.Get(), 0, args_[now].r.Get(), 0, 32);
    if (read_map_) cl->CopyBufferRegion(read_.r.Get(), (step_ % kReadFrames) * 32, args_[now].r.Get(), 0, 32);
    To(cl, args_[now], kUav);
    To(cl, iargs_[now], kIndirect);
    auto each = [&](int pass) {
        cl->SetPipelineState(cs_[pass].Get());
        cl->ExecuteIndirect(dispatch_.Get(), 1, iargs_[now].r.Get(), 4, nullptr, 0);
    };
    each(kNear), To(cl, near_, kUav);
    each(kAdvect), To(cl, st_, kRead), To(cl, vt_, kRead);
    each(kCurl), To(cl, curl_, kRead);
    each(kReact), To(cl, s_[now], kUav), To(cl, v_[now], kUav);
    each(kDiv), To(cl, pres_[now], kUav);
    for (uint32_t i = 0; i < std::clamp(f.q.sweeps, 1u, 24u); i++) each(kPress), To(cl, pres_[now], kUav);
    each(kProject), To(cl, v_[now], kUav), To(cl, act_[now], kUav);
    each(kBorder);
    // what the volume reads
    for (Res* r : {&s_[now], &tab_[now], &args_[now], &bricks_[now]}) To(cl, *r, kRead);
    now_ = now;
    have_ = true;
}

VolumeFx::Fluid SparseFluid::View() const {
    VolumeFx::Fluid v;
    if (!ready_ || !have_) return v;
    const uint32_t n = now_, w = now_ ^ 1u;
    v.on = true;
    v.state[0] = s_[w].r.Get(), v.state[1] = s_[n].r.Get();
    v.table[0] = tab_[w].r->GetGPUVirtualAddress(), v.table[1] = tab_[n].r->GetGPUVirtualAddress();
    v.bricks = bricks_[n].r->GetGPUVirtualAddress(), v.args = args_[n].r->GetGPUVirtualAddress();
    for (uint32_t d = 0; d < kDomains; d++) {
        v.cell[d] = cell_[d];
        for (int k = 0; k < 3; k++) v.lo[0][d][k] = lo_[w][d][k], v.lo[1][d][k] = lo_[n][d][k];
    }
    for (int k = 0; k < 3; k++) v.dim[k] = float(dim_[k]);
    v.between = std::min(acc_, 1.0f);
    return v;
}

}  // namespace gpu
