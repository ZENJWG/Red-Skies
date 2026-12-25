// The vegetation (vegetation.h)
#include "vegetation.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "vegetation_shaders.gen.h"

namespace gpu {
namespace {
constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                kReadAll = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                kIndirect = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
constexpr DXGI_FORMAT kHalf4 = DXGI_FORMAT_R16G16B16A16_FLOAT, kFloat2 = DXGI_FORMAT_R32G32_FLOAT;
constexpr uint32_t kReadFrames = 4, kCounts = 16, kArgWords = 4 + 4 * Vegetation::kLists;
constexpr uint32_t kSrvs = 11, kUavs = 3;  // the tables: t0 and t10 to t19; u10 to u12
// the root signature's parameters
enum Root : uint32_t { kRootCb, kRootK, kRootT1, kRootT7 = kRootT1 + 6, kRootU0, kRootU14 = kRootU0 + 10, kRootSrv, kRootUav,
                       kRootHiZ, kRootCount };
// a pipeline state stream's subobject, aligned as D3D12 reads them
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, class V>
struct alignas(void*) Sub {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
    V value{};
};
struct MeshStream {
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sample_mask;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rtvs;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsv;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sample;
};
D3D12_SHADER_BYTECODE Code(ID3DBlob* b) { return b ? D3D12_SHADER_BYTECODE{b->GetBufferPointer(), b->GetBufferSize()} : D3D12_SHADER_BYTECODE{}; }
D3D12_CPU_DESCRIPTOR_HANDLE At(D3D12_CPU_DESCRIPTOR_HANDLE h, uint32_t i, uint32_t inc) { h.ptr += size_t(i) * inc; return h; }
D3D12_GPU_DESCRIPTOR_HANDLE At(D3D12_GPU_DESCRIPTOR_HANDLE h, uint32_t i, uint32_t inc) { h.ptr += uint64_t(i) * inc; return h; }
void Set4(float* p, float a, float b, float c, float d) { p[0] = a, p[1] = b, p[2] = c, p[3] = d; }
}  // namespace

// the constants, as VegetationCommon.hlsl's G (the wakes' rows after them)
struct Vegetation::Constants {
    float vp[16], inv[16], pvp[16], eye[4], peye[4], scr[4], fieldc[4], kindc[2][4], windc[4], wind2[4], jit[4], gusts[3][4],
        blasts[16][4], rings[4], fadec[4], surfc[4], airo[4], sun[4], suncol[4], amb[4], look[4], simc[4], simd[4], simp[4],
        simw[4], canw[4], caps[4], extra[4], craft[4];
};

bool Vegetation::Fail(const char* what) {
    failed_ = true;
    host_.log(what);
    return false;
}
void Vegetation::To(ID3D12GraphicsCommandList* cl, Res& r, D3D12_RESOURCE_STATES want) {
    if (r.s == want || !r.r) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r.r.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, r.s, want};
    cl->ResourceBarrier(1, &b);
    r.s = want;
}
void Vegetation::Uav(ID3D12GraphicsCommandList* cl, std::initializer_list<Res*> rs) {
    D3D12_RESOURCE_BARRIER b[8]{};
    uint32_t n = 0;
    for (Res* r : rs) b[n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, b[n++].UAV.pResource = r->r.Get();
    cl->ResourceBarrier(n, b);
}
bool Vegetation::Buffer(Res& r, uint64_t bytes, D3D12_HEAP_TYPE heap) {
    D3D12_HEAP_PROPERTIES hp{heap};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (heap == D3D12_HEAP_TYPE_DEFAULT) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r.s = heap == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
    return SUCCEEDED(host_.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, r.s, nullptr, IID_PPV_ARGS(r.r.ReleaseAndGetAddressOf())));
}
bool Vegetation::Image(Res& r, DXGI_FORMAT f, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, D3D12_RESOURCE_FLAGS fl,
                       D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* clear) {
    if (r.r) host_.retire(std::move(r.r));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w, d.Height = h, d.DepthOrArraySize = UINT16(layers), d.MipLevels = UINT16(mips), d.Format = f, d.SampleDesc.Count = 1;
    d.Flags = fl;
    r.s = s;
    return SUCCEEDED(host_.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, s, clear, IID_PPV_ARGS(r.r.ReleaseAndGetAddressOf())));
}

bool Vegetation::Init(const Host& h) {
    if (made_) return !failed_;
    if (failed_) return false;
    host_ = h;
    made_ = true;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7{};
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_5};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
    if (FAILED(host_.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof o7)) || o7.MeshShaderTier < D3D12_MESH_SHADER_TIER_1 ||
        FAILED(host_.dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) || sm.HighestShaderModel < D3D_SHADER_MODEL_6_5 ||
        FAILED(host_.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof o1)) || !o1.WaveOps)
        return Fail("vegetation: it needs mesh shaders and wave operations (Shader Model 6.5), which this GPU or driver lacks: tall grass off");
    D3D12_STATIC_SAMPLER_DESC sd[2]{};
    for (uint32_t i = 0; i < 2; i++) {
        sd[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sd[i].AddressU = sd[i].AddressV = sd[i].AddressW = i ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sd[i].MaxLOD = D3D12_FLOAT32_MAX, sd[i].ShaderRegister = i, sd[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        sd[i].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    }
    auto root = [&](const std::vector<D3D12_ROOT_PARAMETER>& p, D3D12_ROOT_SIGNATURE_FLAGS fl, ComPtr<ID3D12RootSignature>& out) {
        D3D12_ROOT_SIGNATURE_DESC d{UINT(p.size()), p.data(), 2, sd, fl};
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
    auto consts = [](uint32_t n) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, p.Constants = {1, 0, n};
        return p;
    };
    constexpr auto SRV = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    constexpr auto UAV = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    const D3D12_DESCRIPTOR_RANGE srvs[2] = {{SRV, 1, 0, 0, 0}, {SRV, 10, 10, 0, 1}};
    const D3D12_DESCRIPTOR_RANGE uavs[1] = {{UAV, kUavs, 10, 0, 0}};
    const D3D12_DESCRIPTOR_RANGE hz[2] = {{SRV, 1, 20, 0, 0}, {UAV, 1, 13, 0, 1}};
    std::vector<D3D12_ROOT_PARAMETER> p;
    p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_CBV, 0));
    p.push_back(consts(4));
    for (uint32_t t = 1; t <= 7; t++) p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_SRV, t));
    for (uint32_t u = 0; u <= 9; u++) p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_UAV, u));
    p.push_back(desc(D3D12_ROOT_PARAMETER_TYPE_UAV, 14));
    p.push_back(table(srvs, 2));
    p.push_back(table(uavs, 1));
    p.push_back(table(hz, 2));
    static_assert(kRootCount == 2 + 7 + 11 + 3);
    if (!root(p, D3D12_ROOT_SIGNATURE_FLAG_NONE, root_)) return Fail("vegetation: its root signature failed: tall grass off");
    const D3D12_DESCRIPTOR_RANGE tex[1] = {{SRV, 1, 0, 0, 0}};
    if (!root({desc(D3D12_ROOT_PARAMETER_TYPE_CBV, 0), consts(1), table(tex, 1)}, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT, cap_root_))
        return Fail("vegetation: the terrain's root signature failed: tall grass off");
    // what the GPU sends itself: compute groups, mesh groups
    D3D12_INDIRECT_ARGUMENT_DESC a{};
    a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC cs{12, 1, &a, 0};
    if (FAILED(host_.dev->CreateCommandSignature(&cs, nullptr, IID_PPV_ARGS(&dispatch_)))) return Fail("vegetation: no indirect dispatch: tall grass off");
    a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    if (FAILED(host_.dev->CreateCommandSignature(&cs, nullptr, IID_PPV_ARGS(&mesh_)))) return Fail("vegetation: no indirect mesh dispatch: tall grass off");
    const uint64_t texels = uint64_t(kFieldN) * kFieldN * kFieldLevels;
    const uint64_t inst = uint64_t(kMaxBlades) * 40, lists = (uint64_t(kMaxBlades) * 4 + uint64_t(kMaxPlants) * 6) * 4;
    if (!Buffer(field_, texels * kFieldBytes) || !Buffer(best_, texels * 4) || !Buffer(surf_, uint64_t(kSurfSlots) * 32) ||
        !Buffer(tag_, uint64_t(kSurfSlots) * 4) || !Buffer(sbest_, uint64_t(kSurfSlots) * 4) || !Buffer(patches_, uint64_t(kMaxPatches) * 4) ||
        !Buffer(inst_, inst) || !Buffer(lists_, lists) || !Buffer(counts_, kCounts * 4) || !Buffer(args_, kArgWords * 4) ||
        !Buffer(state_, uint64_t(kSurfSlots) * 16) || !Buffer(read_, kReadFrames * kCounts * 4, D3D12_HEAP_TYPE_READBACK))
        return Fail("vegetation: its buffers could not be made: tall grass off");
    read_.r->Map(0, nullptr, reinterpret_cast<void**>(&read_map_));
    std::memset(read_map_, 0, kReadFrames * kCounts * 4);
    constexpr auto UA = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_CLEAR_VALUE cz{}, cn{}, cm{};
    cz.Format = DXGI_FORMAT_D32_FLOAT, cn.Format = DXGI_FORMAT_R8G8B8A8_UNORM, cm.Format = kMaskFormat;
    for (int i = 0; i < 2; i++)
        if (!Image(sim_[i], kHalf4, kSimN, kSimN, kSimLevels, 1, UA, kUav) || !Image(harm_[i], DXGI_FORMAT_R8G8B8A8_UNORM, kSimN, kSimN, kSimLevels, 1, UA, kUav))
            return Fail("vegetation: its bending could not be made: tall grass off");
    if (!Image(canopy_, DXGI_FORMAT_R8G8_UNORM, kSimN, kSimN, kSimLevels, 1, UA, kUav) ||
        !Image(cap_z_, DXGI_FORMAT_R32_TYPELESS, kFieldN, kFieldN, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, kReadAll, &cz) ||
        !Image(cap_n_, DXGI_FORMAT_R8G8B8A8_UNORM, kFieldN, kFieldN, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kReadAll, &cn) ||
        !Image(cap_m_, kMaskFormat, kFieldN, kFieldN, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kReadAll, &cm))
        return Fail("vegetation: its textures could not be made: tall grass off");
    D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0}, dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(host_.dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&cap_rtv_))) || FAILED(host_.dev->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&cap_dsv_))))
        return Fail("vegetation: its views could not be made: tall grass off");
    const uint32_t rinc = host_.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    host_.dev->CreateRenderTargetView(cap_n_.r.Get(), nullptr, cap_rtv_->GetCPUDescriptorHandleForHeapStart());
    host_.dev->CreateRenderTargetView(cap_m_.r.Get(), nullptr, At(cap_rtv_->GetCPUDescriptorHandleForHeapStart(), 1, rinc));
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D, D3D12_DSV_FLAG_NONE, {}};
    host_.dev->CreateDepthStencilView(cap_z_.r.Get(), &dv, cap_dsv_->GetCPUDescriptorHandleForHeapStart());
    char msg[256];
    std::snprintf(msg, sizeof msg, "vegetation: a field of the ground of %u levels of %ux%u (%.0f MB), %u cells of steep ground (%.0f MB), room for %u blades (%.0f MB)",
                  kFieldLevels, kFieldN, kFieldN, double(texels * 20) / 1048576.0, kSurfSlots, double(kSurfSlots) * 56 / 1048576.0,
                  kMaxBlades, double(inst + lists) / 1048576.0);
    host_.log(msg);
    return true;
}

// the shaders, on the worker
void Vegetation::Compile() {
    namespace H = vegetation::hlsl;
    const auto t0 = std::chrono::steady_clock::now();
    const std::string base = "#define WAKE_ROWS " + std::to_string(host_.wake_rows) + "\n" + H::kHead + host_.wake_hlsl + H::kBody;
    const std::string motion = "#define MOTION 1\n" + base;
    static const char* const kCs[kPasses] = {"csclear", "csfield", "cscapture", "csvalid", "cssurf", "cssurfw", "cshiz", "cswind",
                                             "cswindsurf", "cscanopy", "csbegin", "csargs", "cscull", "cscullsurf", "csscatter"};
    const std::string compute = base + H::kCompute;
    bool ok = true;
    auto make = [&](ComPtr<ID3DBlob>& out, const std::string& src, const char* entry, const char* model) {
        out = host_.compile(src, entry, model);
        ok = ok && out;
    };
    for (uint32_t i = 0; i < kPasses; i++) make(blobs_.cs[i], compute, kCs[i], "cs_6_5");
    static const char* const kMs[kLists] = {H::kNear, H::kMedium, H::kFar, H::kMossLeaf, H::kFlower, H::kFern, H::kShrub, H::kIvy, H::kReed, H::kShell};
    for (uint32_t l = 0; l < kLists; l++) {
        make(blobs_.ms[l], base + H::kMesh + kMs[l], "msmain", "ms_6_5");
        if (l != kShell) make(blobs_.msm[l], motion + H::kMesh + kMs[l], "msmain", "ms_6_5");
    }
    make(blobs_.main, base + H::kMesh + H::kLighting, "psmain", "ps_6_5");
    make(blobs_.edge, base + H::kMesh + H::kLighting, "psedge", "ps_6_5");
    make(blobs_.edgez, base + H::kMesh + H::kLighting, "psedgez", "ps_6_5");
    make(blobs_.motion, motion + H::kMesh + H::kLighting + H::kMotion, "psmotion", "ps_6_5");
    make(blobs_.shell, base + H::kShellPS, "psshell", "ps_6_5");
    make(blobs_.full, compute + H::kGround, "vsfull", "vs_6_5");
    make(blobs_.ground, compute + H::kGround, "psground", "ps_6_5");
    const std::string cap = H::kCaptureHead + host_.noise_hlsl + H::kClassify + H::kCapture;
    make(blobs_.cap_vs, cap, "vscapture", "vs_6_0");
    make(blobs_.cap_ps, cap, "pscapture", "ps_6_0");
    if (!ok) { Fail("vegetation: its shaders did not compile: tall grass off"); return; }
    for (uint32_t i = 0; i < kPasses; i++) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root_.Get();
        d.CS = Code(blobs_.cs[i].Get());
        if (FAILED(host_.dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&cs_[i])))) { Fail("vegetation: its compute pipelines failed: tall grass off"); return; }
    }
    {
        const D3D12_INPUT_ELEMENT_DESC in[2] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                                                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = cap_root_.Get();
        d.VS = Code(blobs_.cap_vs.Get()), d.PS = Code(blobs_.cap_ps.Get());
        d.InputLayout = {in, 2};
        d.SampleMask = UINT_MAX, d.SampleDesc.Count = 1, d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_GREATER, FALSE, 0, 0, {}, {}};
        d.NumRenderTargets = 2, d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM, d.RTVFormats[1] = kMaskFormat, d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        for (int i = 0; i < 2; i++) d.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(host_.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&cap_pso_)))) { Fail("vegetation: the terrain's pipeline failed: tall grass off"); return; }
    }
    for (uint32_t l = 0; l < kShell; l++)
        if (!(motion_[l] = MeshPipeline(blobs_.msm[l].Get(), blobs_.motion.Get(), DXGI_FORMAT_R16G16_FLOAT, 2))) { Fail("vegetation: the motion's pipelines failed: tall grass off"); return; }
    char msg[96];
    std::snprintf(msg, sizeof msg, "vegetation: its shaders ready in %.0f ms (on a worker)",
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    host_.log(msg);
    compiled_ = true;
}

// kind: 0 solid, 1 the soft edges, 2 the motion, 3 the soft edges' depth
Vegetation::ComPtr<ID3D12PipelineState> Vegetation::MeshPipeline(ID3DBlob* ms, ID3DBlob* ps, DXGI_FORMAT color, int kind) {
    ComPtr<ID3D12Device2> dev2;
    ComPtr<ID3D12PipelineState> pso;
    if (!ms || !ps || FAILED(host_.dev->QueryInterface(IID_PPV_ARGS(&dev2)))) return pso;
    MeshStream s;
    s.root.value = root_.Get();
    s.ms.value = Code(ms), s.ps.value = Code(ps);
    s.sample_mask.value = UINT_MAX, s.sample.value = {1, 0};
    s.raster.value.FillMode = D3D12_FILL_MODE_SOLID, s.raster.value.CullMode = D3D12_CULL_MODE_NONE, s.raster.value.DepthClipEnable = TRUE;
    s.dsv.value = host_.depth;
    s.depth.value.DepthEnable = TRUE;
    s.depth.value.DepthWriteMask = kind == 1 || kind == 2 ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
    s.depth.value.DepthFunc = kind == 2 ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : kind == 1 ? D3D12_COMPARISON_FUNC_EQUAL : D3D12_COMPARISON_FUNC_GREATER;  // reversed
    if (kind == 2) {
        s.raster.value.DepthBias = 16, s.raster.value.SlopeScaledDepthBias = 0.5f;
        s.rtvs.value.NumRenderTargets = 1, s.rtvs.value.RTFormats[0] = color;
        s.blend.value.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    } else if (kind != 3) {
        s.rtvs.value.NumRenderTargets = 2, s.rtvs.value.RTFormats[0] = color, s.rtvs.value.RTFormats[1] = kFlagFormat;
        s.blend.value.IndependentBlendEnable = TRUE;
        // the colour alone: the target's alpha stays the ground's
        s.blend.value.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
        s.blend.value.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (kind == 1) {
            for (int k = 0; k < 2; k++) {
                D3D12_RENDER_TARGET_BLEND_DESC& b = s.blend.value.RenderTarget[k];
                b.BlendEnable = TRUE;
                b.SrcBlend = D3D12_BLEND_SRC_ALPHA, b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA, b.BlendOp = D3D12_BLEND_OP_ADD;
                b.SrcBlendAlpha = k ? D3D12_BLEND_ONE : D3D12_BLEND_ZERO, b.DestBlendAlpha = k ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ONE;
                b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            }
        }
    }
    D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof s, &s};
    if (FAILED(dev2->CreatePipelineState(&sd, IID_PPV_ARGS(&pso)))) pso.Reset();
    return pso;
}
bool Vegetation::MakePipelines(DXGI_FORMAT color) {
    Set set;
    for (uint32_t l = 0; l < kLists; l++) {
        set.main[l] = MeshPipeline(blobs_.ms[l].Get(), l == kShell ? blobs_.shell.Get() : blobs_.main.Get(), color, 0);
        if (!set.main[l]) return Fail("vegetation: its mesh pipelines failed: tall grass off");
        if (l == kShell) continue;
        set.edge[l] = MeshPipeline(blobs_.ms[l].Get(), blobs_.edge.Get(), color, 1);
        set.edgez[l] = MeshPipeline(blobs_.ms[l].Get(), blobs_.edgez.Get(), color, 3);
        if (!set.edge[l] || !set.edgez[l]) return Fail("vegetation: its mesh pipelines failed: tall grass off");
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = Code(blobs_.full.Get()), d.PS = Code(blobs_.ground.Get());
    d.SampleMask = UINT_MAX, d.SampleDesc.Count = 1, d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.NumRenderTargets = 1, d.RTVFormats[0] = color;
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.BlendEnable = TRUE;
    b.SrcBlend = D3D12_BLEND_ZERO, b.DestBlend = D3D12_BLEND_SRC_COLOR, b.BlendOp = D3D12_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D12_BLEND_ZERO, b.DestBlendAlpha = D3D12_BLEND_ONE, b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    if (FAILED(host_.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&set.ground)))) return Fail("vegetation: the ground's pipeline failed: tall grass off");
    sets_[color] = std::move(set);
    return true;
}
void Vegetation::Wait() {
    if (job_.valid()) job_.get();
    if (graph_job_.valid()) graph_job_.get();
}
// the culling and the scatter as a work graph (VegetationWorkGraph.hlsl), on a worker; not there: the compute passes
void Vegetation::MakeGraph() {
    namespace H = vegetation::hlsl;
    auto no = [&](const char* why) { host_.log((std::string("vegetation: no work graph (") + why + "): the compute passes instead").c_str()); };
    D3D12_FEATURE_DATA_D3D12_OPTIONS21 o{};
    if (FAILED(host_.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21, &o, sizeof o)) || o.WorkGraphsTier == D3D12_WORK_GRAPHS_TIER_NOT_SUPPORTED)
        return no("this GPU, driver or Windows has none");
    ComPtr<ID3D12Device5> dev;
    if (FAILED(host_.dev->QueryInterface(IID_PPV_ARGS(&dev)))) return no("an old Direct3D 12");
    const std::string src = "#define WAKE_ROWS " + std::to_string(host_.wake_rows) + "\n" + H::kHead + host_.wake_hlsl + H::kBody + H::kCompute + H::kGraph;
    ComPtr<ID3DBlob> lib = host_.compile(src, "main", "lib_6_8");
    if (!lib) return no("its shaders did not compile");
    D3D12_EXPORT_DESC ex[2] = {{L"vgcull", nullptr, D3D12_EXPORT_FLAG_NONE}, {L"vgscatter", nullptr, D3D12_EXPORT_FLAG_NONE}};
    D3D12_DXIL_LIBRARY_DESC ld{Code(lib.Get()), 2, ex};
    D3D12_GLOBAL_ROOT_SIGNATURE rs{root_.Get()};
    D3D12_WORK_GRAPH_DESC wg{};
    wg.ProgramName = L"vegetation", wg.Flags = D3D12_WORK_GRAPH_FLAG_INCLUDE_ALL_AVAILABLE_NODES;
    const D3D12_STATE_SUBOBJECT subs[3] = {{D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &ld}, {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &rs},
                                           {D3D12_STATE_SUBOBJECT_TYPE_WORK_GRAPH, &wg}};
    const D3D12_STATE_OBJECT_DESC sd{D3D12_STATE_OBJECT_TYPE_EXECUTABLE, 3, subs};
    ComPtr<ID3D12StateObject> so;
    ComPtr<ID3D12StateObjectProperties1> sp;
    ComPtr<ID3D12WorkGraphProperties> wp;
    if (FAILED(dev->CreateStateObject(&sd, IID_PPV_ARGS(&so))) || FAILED(so.As(&sp)) || FAILED(so.As(&wp))) return no("the driver refused it");
    const UINT at = wp->GetWorkGraphIndex(L"vegetation");
    D3D12_WORK_GRAPH_MEMORY_REQUIREMENTS mem{};
    wp->GetWorkGraphMemoryRequirements(at, &mem);
    // (as much as it can use, up to 256 MB; at least what it must have)
    const uint64_t bytes = std::max(mem.MinSizeInBytes, std::min<uint64_t>(mem.MaxSizeInBytes, 256ull << 20));
    if (bytes && !Buffer(graph_mem_, (bytes + 65535) & ~65535ull)) return no("no memory for it");
    graph_id_ = sp->GetProgramIdentifier(L"vegetation");
    graph_entry_ = wp->GetEntrypointIndex(at, {L"vgcull", 0});
    graph_ = so;
    char msg[128];
    std::snprintf(msg, sizeof msg, "vegetation: the culling and scatter run as a work graph (%.0f MB of its own memory)", double(bytes) / 1048576.0);
    host_.log(msg);
    graph_ready_ = true;
}
bool Vegetation::Ready(DXGI_FORMAT color) {
    if (!made_ || failed_) return false;
    if (job_.valid()) {
        if (job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        job_.get();
        if (failed_) return false;
    }
    if (sets_.count(color)) return true;
    job_ = std::async(std::launch::async, [this, color] {
        if (!compiled_) Compile();
        if (compiled_) MakePipelines(color);
    });
    return false;
}

void Vegetation::AddTerrain(ID3D12GraphicsCommandList* cl, uint64_t key, const TerrainMesh& m) {
    if (!m.vertices || !m.indices || terrain_.count(key)) return;
    Ground g;
    g.vbytes = m.vertices * 20, g.indices = m.indices, g.cls = m.cls, g.tex = m.tex, g.srv = m.srv;
    for (int c = 0; c < 3; c++) g.lo[c] = 1e30f, g.hi[c] = -1e30f;
    for (uint32_t i = 0; i < m.vertices; i++)
        for (int c = 0; c < 3; c++) {
            const float v = m.pos_uv[i * 5 + c];
            if (!std::isfinite(v)) return;
            g.lo[c] = std::min(g.lo[c], v), g.hi[c] = std::max(g.hi[c], v);
        }
    auto put = [&](ComPtr<ID3D12Resource>& r, const void* src, uint64_t bytes, D3D12_RESOURCE_STATES to) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(host_.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) return false;
        Upload u = host_.upload(bytes);
        std::memcpy(u.cpu, src, bytes);
        cl->CopyBufferRegion(r.Get(), 0, u.res, u.at, bytes);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {r.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, to};
        cl->ResourceBarrier(1, &b);
        return true;
    };
    if (!put(g.vb, m.pos_uv, g.vbytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) ||
        !put(g.ib, m.index, uint64_t(m.indices) * 4, D3D12_RESOURCE_STATE_INDEX_BUFFER)) return;
    terrain_.emplace(key, std::move(g));
    terrain_gen_++;
}
void Vegetation::DropTerrain() {
    for (auto& [k, g] : terrain_) {
        host_.retire(std::move(g.vb)), host_.retire(std::move(g.ib));
        if (g.tex) host_.retire(std::move(g.tex));
    }
    terrain_.clear();
    terrain_gen_++;
}

void Vegetation::Bind(ID3D12GraphicsCommandList* cl, bool graphics) {
    auto va = [](const Res& r) { return r.r->GetGPUVirtualAddress(); };
    const Res* const t[7] = {&field_, &surf_, &inst_, &lists_, &patches_, &state_, &args_};
    const Res* const u[10] = {&field_, &best_, &surf_, &tag_, &sbest_, &patches_, &inst_, &lists_, &counts_, &state_};
    if (graphics) {
        cl->SetGraphicsRootSignature(root_.Get());
        cl->SetGraphicsRootConstantBufferView(kRootCb, cb_);
        for (uint32_t i = 0; i < 7; i++) cl->SetGraphicsRootShaderResourceView(kRootT1 + i, va(*t[i]));
        cl->SetGraphicsRootDescriptorTable(kRootSrv, srv_.gpu);
    } else {
        cl->SetComputeRootSignature(root_.Get());
        cl->SetComputeRootConstantBufferView(kRootCb, cb_);
        for (uint32_t i = 0; i < 7; i++) cl->SetComputeRootShaderResourceView(kRootT1 + i, va(*t[i]));
        for (uint32_t i = 0; i < 10; i++) cl->SetComputeRootUnorderedAccessView(kRootU0 + i, va(*u[i]));
        cl->SetComputeRootUnorderedAccessView(kRootU14, va(args_));
        cl->SetComputeRootDescriptorTable(kRootSrv, srv_.gpu);
        cl->SetComputeRootDescriptorTable(kRootUav, uav_.gpu);
    }
}

// the terrain's triangles into the windows of the field's levels that have moved on (or gained meshes): the one furthest
// behind first, two a frame at most
void Vegetation::Capture(ID3D12GraphicsCommandList* cl, const Frame& f) {
    if (terrain_.empty()) return;
    for (int turn = 0; turn < 2; turn++) {
        uint32_t L = ~0u;
        float worst = 0;
        int32_t wx = 0, wz = 0;
        for (uint32_t l = 0; l < kFieldLevels; l++) {
            const float tx = kFieldTexel * float(1u << l);
            const int32_t snap = kFieldN / 16, half = kFieldN / 2;
            const int32_t x = int32_t(std::floor(f.eye[0] / tx / snap)) * snap - half, z = int32_t(std::floor(f.eye[2] / tx / snap)) * snap - half;
            const Window& w = cap_win_[l];
            float due = w.x == INT32_MIN ? 1000.0f : float(std::max(std::abs(int64_t(x) - w.x), std::abs(int64_t(z) - w.z))) / float(snap);
            // (new meshes: as they come, the levels in turn)
            if (due == 0 && w.gen != terrain_gen_) due = (step_ + l) % 16 == 0 ? 0.5f : 0.0f;
            if (due > worst) worst = due, L = l, wx = x, wz = z;
        }
        if (L == ~0u) return;
        cap_win_[L] = {wx, wz, terrain_gen_};
        const float tx = kFieldTexel * float(1u << L), side = tx * kFieldN, cx = wx * tx, cz = wz * tx;
        struct { float win[4], sunc[4], sunl[4], skyl[4]; } c{};
        for (int k = 0; k < 3; k++) c.sunc[k] = f.sun[k], c.sunl[k] = f.sun_col[k], c.skyl[k] = f.sky[k];
        To(cl, cap_z_, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        To(cl, cap_n_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        To(cl, cap_m_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const D3D12_CPU_DESCRIPTOR_HANDLE rt = cap_rtv_->GetCPUDescriptorHandleForHeapStart(), ds = cap_dsv_->GetCPUDescriptorHandleForHeapStart();
        const uint32_t rinc = host_.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        const float zero[4] = {};
        cl->ClearDepthStencilView(ds, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);
        cl->ClearRenderTargetView(rt, zero, 0, nullptr);
        cl->ClearRenderTargetView(At(rt, 1, rinc), zero, 0, nullptr);
        cl->OMSetRenderTargets(2, &rt, TRUE, &ds);
        const D3D12_VIEWPORT vp{0, 0, float(kFieldN), float(kFieldN), 0, 1};
        const D3D12_RECT sc{0, 0, LONG(kFieldN), LONG(kFieldN)};
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->SetGraphicsRootSignature(cap_root_.Get());
        cl->SetPipelineState(cap_pso_.Get());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (int textured = 0; textured < 2; textured++) {
            c.win[0] = cx, c.win[1] = cz, c.win[2] = 1 / side, c.win[3] = float(textured);
            Upload u = host_.upload(sizeof c);
            std::memcpy(u.cpu, &c, sizeof c);
            cl->SetGraphicsRootConstantBufferView(0, u.gpu);
            for (const auto& [key, g] : terrain_) {
                if ((g.tex != nullptr) != (textured != 0) || g.lo[0] > cx + side || g.hi[0] < cx || g.lo[2] > cz + side || g.hi[2] < cz) continue;
                Slots s = host_.slots(1);
                D3D12_SHADER_RESOURCE_VIEW_DESC none{};
                none.Format = DXGI_FORMAT_R8G8B8A8_UNORM, none.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, none.Texture2D.MipLevels = 1;
                none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                host_.dev->CreateShaderResourceView(g.tex.Get(), g.tex ? &g.srv : &none, s.cpu);
                cl->SetGraphicsRootDescriptorTable(2, s.gpu);
                cl->SetGraphicsRoot32BitConstant(1, g.cls, 0);
                const D3D12_VERTEX_BUFFER_VIEW vb{g.vb->GetGPUVirtualAddress(), g.vbytes, 20};
                const D3D12_INDEX_BUFFER_VIEW ib{g.ib->GetGPUVirtualAddress(), g.indices * 4, DXGI_FORMAT_R32_UINT};
                cl->IASetVertexBuffers(0, 1, &vb);
                cl->IASetIndexBuffer(&ib);
                cl->DrawIndexedInstanced(g.indices, 1, 0, 0, 0);
            }
        }
        To(cl, cap_z_, kReadAll);
        To(cl, cap_n_, kReadAll);
        To(cl, cap_m_, kReadAll);
        // into the field: its level, its window's corner, its texel with the pass (the rest of the constants are the frame's)
        const uint32_t k[4] = {0, L, uint32_t(wx), uint32_t(wz)};
        cl->SetComputeRoot32BitConstants(kRootK, 4, k, 0);
        cl->SetPipelineState(cs_[kCapturePut].Get());
        cl->Dispatch(kFieldN / 8, kFieldN / 8, 1);
        Uav(cl, {&field_});
    }
}

// the share of the blades the GPU's time and the buffers allow: eased, so a blade fades and never blinks
void Vegetation::Budget(const Frame& f) {
    if (f.gpu_seen == seen_) return;
    seen_ = f.gpu_seen;
    const float want = f.look.budget_ms;
    float to = share_;
    if (want > 0 && f.gpu_ms > want * 1.08f) to *= std::max(std::pow(want / f.gpu_ms, 0.12f), 0.93f);
    else if (want <= 0 || f.gpu_ms < want * 0.88f) to *= 1.008f;
    if (stats_.blades > kMaxBlades * 95 / 100 || stats_.patches > kMaxPatches * 97 / 100) to = std::min(to, share_ * 0.97f);
    share_ = std::clamp(to, 0.25f, 1.0f);
}

bool Vegetation::Draw(ID3D12GraphicsCommandList* cl, const Frame& f) {
    drawn_ = false;
    auto it = sets_.find(f.color.fmt);
    if (failed_ || it == sets_.end() || !f.mask || !f.vp || !f.inv) return false;
    const Look& k = f.look;
    const bool moss = k.moss && k.moss_mode > 0;
    if (!k.grass && !moss) return false;
    auto mark = [&](const char* n) { if (f.mark) f.mark(n); };
    ID3D12Device* const dev = host_.dev;
    // the readback of a few frames ago
    if (reads_ >= kReadFrames) {
        const uint32_t* c = read_map_ + (reads_ % kReadFrames) * kCounts;
        stats_.patches = c[0], stats_.blades = c[1];
        for (uint32_t l = 0; l < kLists; l++) stats_.list[l] = c[2 + l];
        stats_.steep = c[12], stats_.steep_kept = c[13];
    }
    Budget(f);
    stats_.share = share_;
    stats_.terrain = uint32_t(terrain_.size());
    // a jump of the camera (a new level, a cut): the field starts again
    float jump = 0;
    for (int c = 0; c < 3; c++) jump += (f.eye[c] - prev_eye_[c]) * (f.eye[c] - prev_eye_[c]);
    if (step_ && jump > 400.0f * 400.0f) reset_ = true;
    const bool reset = reset_;
    reset_ = false;
    if (reset) {
        for (Window& w : cap_win_) w = {};
        sim_time_ = -1;
        canopy_have_ = 0;
    }
    if (!hiz_.r || hiz_w_ != (f.w + 1) / 2 || hiz_h_ != (f.h + 1) / 2) {
        hiz_w_ = (f.w + 1) / 2, hiz_h_ = (f.h + 1) / 2, hiz_mips_ = 1;
        while (hiz_mips_ < 12 && (std::max(hiz_w_, hiz_h_) >> hiz_mips_) >= 1) hiz_mips_++;
        if (!Image(hiz_, kFloat2, hiz_w_, hiz_h_, 1, hiz_mips_, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kReadAll)) return Fail("vegetation: its depth pyramid failed: tall grass off");
    }
    // the constants
    Upload cb = host_.upload(sizeof(Constants) + host_.wake_rows * 16);
    std::memset(cb.cpu, 0, sizeof(Constants) + host_.wake_rows * 16);
    Constants& p = *static_cast<Constants*>(cb.cpu);
    if (f.wake) std::memcpy(static_cast<uint8_t*>(cb.cpu) + sizeof(Constants), f.wake, host_.wake_rows * 16);
    cb_ = cb.gpu;
    const float t = float(std::fmod(f.time, 6283.185307179586));
    const bool prev_ok = prev_frame_ + 1 == f.frame && f.time > prev_time_ && f.time - prev_time_ < 0.25 && !reset;
    const float dt = prev_ok ? float(f.time - prev_time_) : 0.0f;
    std::memcpy(p.vp, f.vp, 64), std::memcpy(p.inv, f.inv, 64), std::memcpy(p.pvp, prev_ok ? prev_vp_ : f.vp, 64);
    const float* pe = prev_ok ? prev_eye_ : f.eye;
    Set4(p.eye, f.eye[0], f.eye[1], f.eye[2], t);
    Set4(p.peye, pe[0], pe[1], pe[2], dt);
    Set4(p.scr, float(f.w), float(f.h), 1.0f / float(f.w), 1.0f / float(f.h));
    Set4(p.fieldc, kFieldTexel, float(kFieldN), float(kFieldLevels), std::clamp(k.coverage, 0.5f, 3.0f));
    // the base cells (24 blades a cell's area, VegetationScatterCS), finer with the density: grass about 60 blades a
    // square unit at 100%, moss about 600 leaves
    const float load = std::clamp(f.load, 0.05f, 1.0f), reach = std::sqrt(load);
    const float cell[2] = {0.63f / std::sqrt(std::max(k.density * load, 0.2f)), 0.2f / std::sqrt(std::max(k.moss_density * load, 0.2f))};
    const float far_[2] = {std::max(k.distance * reach, 40.0f), std::max(k.moss_distance * reach, 10.0f)};
    // the rings each kind needs: the top one's square reaches past the farthest blade
    uint32_t top[2];
    for (int i = 0; i < 2; i++)
        for (top[i] = 0; top[i] + 1 < kMaxRings && float(kRing) * cell[i] * std::exp2(float(top[i])) < far_[i] * 1.05f;) top[i]++;
    Set4(p.kindc[0], cell[0], k.height, far_[0], k.grass ? 1.0f : 0.0f);
    Set4(p.kindc[1], cell[1], k.moss_height, far_[1], moss ? 1.0f : 0.0f);
    Set4(p.windc, f.wind[0], f.wind[1], f.wind_speed, k.sway);
    const uint32_t blasts = std::min(f.blast_count, kBlasts);
    Set4(p.wind2, std::max(4.0f, f.wind_speed * 1.6f), f.pixel, float(blasts), f.wind_variation);
    Set4(p.jit, f.jitter[0], f.jitter[1], k.width, k.moss_width);
    for (int i = 0; i < 3; i++) Set4(p.gusts[i], f.gusts[i].start, f.gusts[i].duration, f.gusts[i].power, f.gusts[i].angle);
    for (uint32_t i = 0; i < blasts; i++) {
        const Blast& b = f.blasts[i];
        Set4(p.blasts[i * 2], b.pos[0], b.pos[1], b.pos[2], b.size);
        p.blasts[i * 2 + 1][0] = b.age;
    }
    Set4(p.rings, float(kRing), float(top[0]), float(top[1]), float(kKeep));
    Set4(p.fadec, f.upscaling ? 1.0f : 0.0f, float(f.frame % 64), share_, f.upscaling ? 0.0f : 1.0f);
    static constexpr uint32_t kQuad[4] = {0, 3, 1, 2};
    Set4(p.surfc, float(step_ & 0xFFFFFF), reset ? 1.0f : 0.0f, float(kQuad[step_ & 3]), 0);
    if (f.air && f.air_cell > 0) Set4(p.airo, f.air_origin[0], f.air_origin[1], f.air_origin[2], f.air_cell);
    Set4(p.sun, f.sun[0], f.sun[1], f.sun[2], k.transmission);
    Set4(p.suncol, f.sun_col[0], f.sun_col[1], f.sun_col[2], f.wetness);
    Set4(p.amb, f.sky[0], f.sky[1], f.sky[2], float(k.season));
    Set4(p.look, k.species ? 1.0f : 0.0f, k.flowers, k.near_px, k.far_px);
    // the bending's step: at its own rate, the blades between its last two; a frame longer than that is one step
    const float hz = float(std::clamp(k.wind_hz, 5, 120)), every = 1.0f / hz;
    const bool fresh = sim_time_ < 0 || f.time < sim_time_ || f.time - sim_time_ > 0.5;
    bool stepped = fresh;
    float len = every, between = 1;
    if (fresh) sim_time_ = f.time;
    else if (dt >= every) stepped = true, len = std::min(dt, 0.1f), sim_time_ = f.time;
    else if (f.time - sim_time_ >= every) stepped = true, sim_time_ += every, between = std::min(float(f.time - sim_time_) * hz, 1.0f);
    else between = std::min(float(f.time - sim_time_) * hz, 1.0f);
    Set4(p.simc, kSimTexel, float(kSimN), float(kSimLevels), between);
    Set4(p.simd, len, k.wash ? 1.0f : 0.0f, k.blasts ? 1.0f : 0.0f, k.damage ? 1.0f : 0.0f);
    Set4(p.simp, sim_eye_[0], fresh ? 1.0f : 0.0f, sim_eye_[1], float(k.shadows));
    if (stepped) sim_eye_[0] = f.eye[0], sim_eye_[1] = f.eye[2];
    // the canopy: a level a frame (all of them at first, or when the grass' height changes)
    const uint32_t can_from = canopy_have_ < 3 || last_height_ != k.height ? 0 : canopy_next_, can_n = canopy_have_ < 3 || last_height_ != k.height ? 3 : 1;
    if (k.shadows > 0) {
        for (uint32_t i = 0; i < can_n; i++) canopy_eye_[can_from + i][0] = f.eye[0], canopy_eye_[can_from + i][1] = f.eye[2];
        canopy_next_ = (canopy_next_ + 1) % 3, canopy_have_ = 3, last_height_ = k.height;
    }
    Set4(p.simw, sim_eye_[0], sim_eye_[1], canopy_eye_[0][0], canopy_eye_[0][1]);
    Set4(p.canw, canopy_eye_[1][0], canopy_eye_[1][1], canopy_eye_[2][0], canopy_eye_[2][1]);
    Set4(p.caps, float(kMaxBlades), float(kMaxPatches), float(kMaxPlants), float(k.moss_mode));
    Set4(p.craft, f.craft[0], f.craft[1], f.craft[2], f.craft[3]);
    Set4(p.extra, f.sea ? 1.0f : 0.0f, k.damage ? 240.0f : 1.0f, 25.0f, 0);

    // the views. t0 the mask, t10 the pyramid, 11 the air, 12 the depth, 13 and 14 the bending, 15 the damage, 16 the
    // canopy, 17 to 19 the terrain from above
    const uint32_t inc = host_.inc;
    auto srv = [&](D3D12_CPU_DESCRIPTOR_HANDLE at, ID3D12Resource* r, DXGI_FORMAT fmt, D3D12_SRV_DIMENSION dim, uint32_t mip = 0, uint32_t mips = 1) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt, d.ViewDimension = dim, d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (dim == D3D12_SRV_DIMENSION_TEXTURE2D) d.Texture2D.MostDetailedMip = mip, d.Texture2D.MipLevels = mips;
        else if (dim == D3D12_SRV_DIMENSION_TEXTURE3D) d.Texture3D.MipLevels = 1;
        else d.Texture2DArray.MipLevels = 1, d.Texture2DArray.ArraySize = kSimLevels;
        dev->CreateShaderResourceView(r, &d, at);
    };
    auto uav = [&](D3D12_CPU_DESCRIPTOR_HANDLE at, ID3D12Resource* r, DXGI_FORMAT fmt, bool array, uint32_t mip = 0) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = fmt, d.ViewDimension = array ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
        if (array) d.Texture2DArray.ArraySize = kSimLevels;
        else d.Texture2D.MipSlice = mip;
        dev->CreateUnorderedAccessView(r, nullptr, &d, at);
    };
    constexpr auto T2 = D3D12_SRV_DIMENSION_TEXTURE2D, TA = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    auto tables = [&] {
        srv_ = host_.slots(kSrvs), uav_ = host_.slots(kUavs);
        auto s = [&](uint32_t i) { return At(srv_.cpu, i, inc); };
        srv(s(0), f.mask, kMaskFormat, T2);
        srv(s(1), hiz_.r.Get(), kFloat2, T2, 0, hiz_mips_);
        srv(s(2), f.air && f.air_cell > 0 ? f.air : nullptr, kHalf4, D3D12_SRV_DIMENSION_TEXTURE3D);
        srv(s(3), f.depth.res, host_.depth_read, T2);
        srv(s(4), sim_[sim_at_].r.Get(), kHalf4, TA);
        srv(s(5), sim_[sim_at_ ^ 1].r.Get(), kHalf4, TA);
        srv(s(6), harm_[harm_at_].r.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, TA);
        srv(s(7), canopy_.r.Get(), DXGI_FORMAT_R8G8_UNORM, TA);
        srv(s(8), cap_z_.r.Get(), DXGI_FORMAT_R32_FLOAT, T2);
        srv(s(9), cap_n_.r.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, T2);
        srv(s(10), cap_m_.r.Get(), kMaskFormat, T2);
        uav(At(uav_.cpu, 0, inc), sim_[sim_at_ ^ 1].r.Get(), kHalf4, true);
        uav(At(uav_.cpu, 1, inc), harm_[harm_at_ ^ 1].r.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, true);
        uav(At(uav_.cpu, 2, inc), canopy_.r.Get(), DXGI_FORMAT_R8G8_UNORM, true);
    };
    tables();
    auto pass = [&](Pass w, uint32_t k0 = 0, uint32_t k1 = 0) {
        const uint32_t kk[4] = {k0, k1, 0, 0};
        cl->SetComputeRoot32BitConstants(kRootK, 4, kk, 0);
        cl->SetPipelineState(cs_[w].Get());
    };
    f.to(f.mask, kReadAll);
    f.to(f.depth.res, kReadAll);
    if (f.air && f.air_cell > 0) f.to(f.air, kReadAll);
    for (Res* r : {&field_, &best_, &surf_, &tag_, &sbest_}) To(cl, *r, kUav);
    Bind(cl, false);

    // the depth's pyramid
    {
        const Slots s = host_.slots(hiz_mips_ * 2);
        auto step = [&](uint32_t mip, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            D3D12_RESOURCE_BARRIER x{};
            x.Transition = {hiz_.r.Get(), mip, a, b};
            cl->ResourceBarrier(1, &x);
        };
        for (uint32_t m = 0; m < hiz_mips_; m++) {
            srv(At(s.cpu, m * 2, inc), hiz_.r.Get(), kFloat2, T2, m ? m - 1 : 0, 1);
            uav(At(s.cpu, m * 2 + 1, inc), hiz_.r.Get(), kFloat2, false, m);
            step(m, kReadAll, kUav);
            pass(kHiZ, m ? 1 : 0);
            cl->SetComputeRootDescriptorTable(kRootHiZ, At(s.gpu, m * 2, inc));
            cl->Dispatch((std::max(hiz_w_ >> m, 1u) + 7) / 8, (std::max(hiz_h_ >> m, 1u) + 7) / 8, 1);
            step(m, kUav, kReadAll);
        }
    }
    mark("pyramid");
    // the field: the keys reset (every 4096 frames, when their count of the frames turns over) or all of it emptied; the
    // nearest pixel to each texel's centre found, then that pixel writing it
    const uint32_t texels = kFieldN * kFieldN * kFieldLevels;
    if (reset || (step_ & 0xFFF) == 0) {
        pass(kClear, reset ? 1 : 0);
        cl->Dispatch((texels + 63) / 64, 1, 1);
        Uav(cl, {&field_, &best_, &surf_, &tag_, &sbest_});
    }
    if (reset) for (Res* r : {&state_}) To(cl, *r, kUav);
    const uint32_t qx = ((f.w + 1) / 2 + 7) / 8, qy = ((f.h + 1) / 2 + 7) / 8;
    for (uint32_t w : {0u, 1u}) {
        pass(kField, w);
        cl->Dispatch(qx, qy, 1);
        Uav(cl, {&field_, &best_});
    }
    mark("field");
    Capture(cl, f);
    mark("terrain");
    // the surfaces: each cell's nearest pixel found, then each slot written from it, aged and checked
    pass(kSurf);
    cl->Dispatch(qx, qy, 1);
    Uav(cl, {&tag_, &sbest_});
    pass(kSurfWrite);
    cl->Dispatch(kSurfSlots / 64, 1, 1);
    // the field checked against what the frame shows, an eighth a frame
    pass(kValid);
    cl->Dispatch((texels / 8 + 63) / 64, 1, 1);
    To(cl, field_, kReadAll);
    To(cl, surf_, kReadAll);
    mark("steep");
    // the bending
    if (stepped) {
        To(cl, sim_[sim_at_], kReadAll), To(cl, sim_[sim_at_ ^ 1], kUav);
        To(cl, harm_[harm_at_], kReadAll), To(cl, harm_[harm_at_ ^ 1], kUav);
        To(cl, state_, kUav);
        pass(kWind);
        cl->Dispatch(kSimN / 8, kSimN / 8, kSimLevels);
        pass(kWindSurf);
        cl->Dispatch(kSurfSlots / 64, 1, 1);
        if (fresh) {
            // (both steps the same at first)
            Uav(cl, {&sim_[sim_at_ ^ 1], &state_});
            To(cl, sim_[sim_at_ ^ 1], D3D12_RESOURCE_STATE_COPY_SOURCE), To(cl, sim_[sim_at_], D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(sim_[sim_at_].r.Get(), sim_[sim_at_ ^ 1].r.Get());
        }
        sim_at_ ^= 1, harm_at_ ^= 1;
        tables();
        cl->SetComputeRootDescriptorTable(kRootSrv, srv_.gpu);
        cl->SetComputeRootDescriptorTable(kRootUav, uav_.gpu);
    }
    To(cl, sim_[0], kReadAll), To(cl, sim_[1], kReadAll), To(cl, harm_[harm_at_], kReadAll), To(cl, state_, kReadAll);
    mark("wind");
    if (k.shadows > 0) {
        To(cl, canopy_, kUav);
        for (uint32_t i = 0; i < can_n; i++) {
            pass(kCanopy, 0, can_from + i);
            cl->Dispatch(kSimN / 8, kSimN / 8, 1);
        }
    }
    To(cl, canopy_, kReadAll);
    mark("canopy");
    // the patches, then their blades
    To(cl, counts_, kUav), To(cl, patches_, kUav), To(cl, args_, kUav), To(cl, inst_, kUav), To(cl, lists_, kUav);
    pass(kBegin);
    cl->Dispatch(1, 1, 1);
    Uav(cl, {&counts_});
    const uint32_t side = 2 * kRing;
    if (k.work_graphs && !graph_tried_) {
        graph_tried_ = true;
        graph_job_ = std::async(std::launch::async, [this] { MakeGraph(); });
    }
    ComPtr<ID3D12GraphicsCommandList10> cl10;
    stats_.graph = k.work_graphs && graph_ready_ && SUCCEEDED(cl->QueryInterface(IID_PPV_ARGS(&cl10)));
    if (stats_.graph) {
        struct Ring { uint32_t grid[3], kind, ring; };
        std::vector<Ring> rec;
        for (uint32_t i : {1u, 0u})
            if (i ? moss : k.grass)
                for (uint32_t l = 0; l <= top[i]; l++) rec.push_back({{(side * side + 63) / 64, 1, 1}, i, l});
        rec.push_back({{kSurfSlots / 64, 1, 1}, 2, 0});
        To(cl, graph_mem_, kUav);
        D3D12_SET_PROGRAM_DESC sp{};
        sp.Type = D3D12_PROGRAM_TYPE_WORK_GRAPH;
        sp.WorkGraph.ProgramIdentifier = graph_id_;
        sp.WorkGraph.Flags = graph_begun_ ? D3D12_SET_WORK_GRAPH_FLAG_NONE : D3D12_SET_WORK_GRAPH_FLAG_INITIALIZE;
        if (graph_mem_.r) sp.WorkGraph.BackingMemory = {graph_mem_.r->GetGPUVirtualAddress(), graph_mem_.r->GetDesc().Width};
        graph_begun_ = true;
        cl10->SetProgram(&sp);
        D3D12_DISPATCH_GRAPH_DESC dg{};
        dg.Mode = D3D12_DISPATCH_MODE_NODE_CPU_INPUT;
        dg.NodeCPUInput = {graph_entry_, UINT(rec.size()), rec.data(), sizeof(Ring)};
        cl10->DispatchGraph(&dg);
        if (graph_mem_.r) Uav(cl, {&graph_mem_});
        To(cl, patches_, kReadAll);
        mark("cull");
    } else {
        for (uint32_t i : {1u, 0u}) {
            if (!(i ? moss : k.grass)) continue;
            for (uint32_t l = 0; l <= top[i]; l++) {
                pass(kCull, i, l);
                cl->Dispatch((side * side + 63) / 64, 1, 1);
            }
        }
        pass(kCullSurf);
        cl->Dispatch(kSurfSlots / 64, 1, 1);
        Uav(cl, {&counts_, &patches_});
        pass(kArgs, 0);
        cl->Dispatch(1, 1, 1);
        To(cl, patches_, kReadAll);
        To(cl, args_, kIndirect | kReadAll);
        mark("cull");
        pass(kScatter);
        cl->ExecuteIndirect(dispatch_.Get(), 1, args_.r.Get(), 0, nullptr, 0);
    }
    Uav(cl, {&counts_, &inst_, &lists_});
    To(cl, args_, kUav);
    pass(kArgs, 1);
    cl->Dispatch(1, 1, 1);
    To(cl, args_, kIndirect | kReadAll);
    To(cl, inst_, kReadAll), To(cl, lists_, kReadAll);
    To(cl, counts_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyBufferRegion(read_.r.Get(), uint64_t(reads_ % kReadFrames) * kCounts * 4, counts_.r.Get(), 0, kCounts * 4);
    reads_++;
    mark("scatter");
    // the ground under them, then they
    const D3D12_VIEWPORT vp{0, 0, float(f.w), float(f.h), 0, 1};
    const D3D12_RECT sc{0, 0, LONG(f.w), LONG(f.h)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    f.to(f.color.res, D3D12_RESOURCE_STATE_RENDER_TARGET);
    f.to(f.flag.res, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Bind(cl, true);
    if (k.grass) {
        cl->OMSetRenderTargets(1, &f.color.view, FALSE, nullptr);
        cl->SetPipelineState(it->second.ground.Get());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->DrawInstanced(3, 1, 0, 0);
    }
    mark("ground");
    f.to(f.depth.res, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    const float zero[4] = {};
    cl->ClearRenderTargetView(f.flag.view, zero, 0, nullptr);
    const D3D12_CPU_DESCRIPTOR_HANDLE rt[2] = {f.color.view, f.flag.view};
    cl->OMSetRenderTargets(2, rt, FALSE, &f.depth.view);
    DrawLists(cl, 0, &it->second);
    mark("blades");
    // the soft edges over the solid; not under an upscaler, which smooths them itself
    if (!f.upscaling) DrawLists(cl, 3, &it->second), DrawLists(cl, 1, &it->second);
    mark("edges");
    std::memcpy(prev_vp_, f.vp, 64), std::memcpy(prev_eye_, f.eye, 12);
    prev_time_ = f.time, prev_frame_ = f.frame;
    step_++;
    drawn_ = true;
    return true;
}
void Vegetation::DrawLists(ID3D12GraphicsCommandList* cl, int kind, Set* set) {
    // the nearest and largest first: they hide the most
    static constexpr uint32_t kOrder[kLists] = {kShell, kNear, kMoss, kShrub, kFern, kIvy, kReed, kFlower, kMid, kFar};
    for (uint32_t l : kOrder) {
        if (l == kShell && kind) continue;
        ID3D12PipelineState* const pso = kind == 2 ? motion_[l].Get() : kind == 3 ? set->edgez[l].Get() : kind ? set->edge[l].Get() : set->main[l].Get();
        const uint32_t k[4] = {0, l, 0, 0};
        cl->SetGraphicsRoot32BitConstants(kRootK, 4, k, 0);
        cl->SetPipelineState(pso);
        cl->ExecuteIndirect(mesh_.Get(), 1, args_.r.Get(), (4 + uint64_t(l) * 4) * 4, nullptr, 0);
    }
}
bool Vegetation::Motion(ID3D12GraphicsCommandList* cl) {
    if (!drawn_ || failed_) return false;
    drawn_ = false;
    Bind(cl, true);
    DrawLists(cl, 2, nullptr);
    return true;
}
D3D12_GPU_VIRTUAL_ADDRESS Vegetation::Field(ID3D12GraphicsCommandList* cl) {
    if (!field_.r || !step_) return 0;
    To(cl, field_, kReadAll);
    return field_.r->GetGPUVirtualAddress();
}

}  // namespace gpu
