// The effects volume (sdk/runtime/gpu/volume_fx) run without the game: a few made up effects, the D3D12 debug layer on,
// each pass timed, the last frame written as raw RGBA8. volume_test.py compiles the shaders and this, runs it and makes
// the picture.   volume_test <shader folder> <out.raw> <width> <height> <scene> <debug 0/1>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "../../sdk/runtime/gpu/fx_ribbons.h"
#include "../../sdk/runtime/gpu/sparse_fluid.h"
#include "../../sdk/runtime/gpu/volume_fx.h"
using Microsoft::WRL::ComPtr;
#define CK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAILED %s line %d %08lx\n", #x, __LINE__, (unsigned long)hr_); exit(2); } } while (0)
struct MP {
    float vp[16], inv[16], eye[4], scr[4], dsz[4], sun[4], suncol[4], amb[4], wind[4], sim[4], opts[4], camr[4], camu[4], misc[4], lim[4];
    float lights[64], blasts[64], camv[4], pvp[16], wisp[4], mom[4], shm[16], mcr[4], mcu[4], grassc[4], ocean[4], tier[4], sdfo[4], airo[4], wake[73 * 4];
};
struct P { float pos[3], age, vel[3], life, size; uint32_t fam; float seed, grow, carry[3], pad; };
struct PK { float pos[3], age, vel[3]; uint16_t life, size; uint32_t fam; float seed, pad, grow; uint16_t carry[4]; };  // as the shaders keep it (Pack)
static_assert(sizeof(PK) == 56);
static uint16_t to_half(float v) {
    if (v == 0) return 0;
    int e;
    const float m = frexpf(fabsf(v), &e);
    return uint16_t((v < 0 ? 0x8000 : 0) | (e < -13 ? int(ldexpf(m, e + 24) + .5f) : ((e + 14) << 10) + int((m * 2 - 1) * 1024 + .5f)));
}
static float of_half(uint16_t h) { const int e = h >> 10 & 31, f = h & 1023; const float v = e ? ldexpf(float(1024 + f), e - 25) : ldexpf(float(f), -24); return h & 0x8000 ? -v : v; }
static PK pack(const P& p) {
    PK k{};
    memcpy(k.pos, p.pos, 12), memcpy(k.vel, p.vel, 12), k.age = p.age, k.life = to_half(p.life), k.size = to_half(p.size), k.fam = p.fam, k.seed = p.seed, k.pad = p.pad, k.grow = p.grow;
    for (int i = 0; i < 3; i++) k.carry[i] = to_half(p.carry[i]);
    return k;
}
static float rnd() { return float(rand()) / float(RAND_MAX); }
static bool invert(const float m[16], float o[16]) {
    double a[4][8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i);
    for (int i = 0; i < 4; i++) {
        int p = i;
        for (int k = i; k < 4; k++) if (fabs(a[k][i]) > fabs(a[p][i])) p = k;
        for (int j = 0; j < 8; j++) std::swap(a[i][j], a[p][j]);
        for (int j = 7; j >= 0; j--) a[i][j] /= a[i][i];
        for (int k = 0; k < 4; k++) if (k != i) for (int j = 7; j >= 0; j--) a[k][j] -= a[k][i] * a[i][j];
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) o[i * 4 + j] = float(a[i][j + 4]);
    return true;
}
static float tint(float r, float g, float b) { return float(int(r * 255) * 65536 + int(g * 255) * 256 + int(b * 255)); }
int main(int argc, char** argv) {
    const std::string dir = argv[1];
    const uint32_t W = atoi(argv[3]), H = atoi(argv[4]);
    const std::string scene = argv[5];
    const bool debug = atoi(argv[6]) != 0;
    if (debug) {
        ComPtr<ID3D12Debug> d;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) {
            d->EnableDebugLayer();
            ComPtr<ID3D12Debug1> d1;
            if (SUCCEEDED(d.As(&d1)) && atoi(argv[6]) > 1) d1->SetEnableGPUBasedValidation(TRUE);
        } else printf("no debug layer\n");
    }
    ComPtr<IDXGIFactory6> fac;
    CK(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)));
    ComPtr<IDXGIAdapter1> ad;
    fac->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad));
    ComPtr<ID3D12Device> dev;
    CK(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
    ComPtr<ID3D12InfoQueue> iq;
    dev.As(&iq);
    ComPtr<ID3D12CommandQueue> q;
    D3D12_COMMAND_QUEUE_DESC qd{};
    CK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
    ComPtr<ID3D12CommandAllocator> al;
    CK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
    ComPtr<ID3D12GraphicsCommandList> cl;
    CK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&cl)));
    ComPtr<ID3D12Fence> fence;
    CK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    uint64_t fv = 0;
    HANDLE ev = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    ComPtr<ID3D12DescriptorHeap> heap, rheap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
    D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CK(dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rheap)));
    const uint32_t inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), rinc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    auto buffer = [&](uint64_t n, D3D12_HEAP_TYPE t, D3D12_RESOURCE_STATES s) {
        D3D12_HEAP_PROPERTIES hp{t};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = n, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, s, nullptr, IID_PPV_ARGS(&r)));
        return r;
    };
    ComPtr<ID3D12Resource> up = buffer(64 << 20, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* upm;
    CK(up->Map(0, nullptr, (void**)&upm));
    uint64_t upat = 0;
    uint32_t slot = 0;
    auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
        cl->ResourceBarrier(1, &x);
    };
    auto flush = [&] {
        { const HRESULT ch = cl->Close(); if (FAILED(ch)) printf("Close failed %08lx\n", (unsigned long)ch); }
        ID3D12CommandList* l[] = {cl.Get()};
        q->ExecuteCommandLists(1, l);
        q->Signal(fence.Get(), ++fv);
        fence->SetEventOnCompletion(fv, ev);
        WaitForSingleObject(ev, INFINITE);
        al->Reset();
        cl->Reset(al.Get(), nullptr);
        upat = 0, slot = 0;
        ID3D12DescriptorHeap* h[] = {heap.Get()};
        cl->SetDescriptorHeaps(1, h);
        if (iq) {
            for (UINT64 i = 0; i < iq->GetNumStoredMessages(); i++) {
                SIZE_T n = 0;
                iq->GetMessage(i, nullptr, &n);
                std::vector<char> b(n);
                auto* m = (D3D12_MESSAGE*)b.data();
                iq->GetMessage(i, m, &n);
                static std::map<int, int> seen;
                if (m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && m->ID != D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE && seen[m->ID]++ < 2) printf("D3D12: %s\n", m->pDescription);
            }
            iq->ClearStoredMessages();
        }
        CK(dev->GetDeviceRemovedReason());
    };
    ID3D12DescriptorHeap* hs[] = {heap.Get()};
    cl->SetDescriptorHeaps(1, hs);
    auto image = [&](DXGI_FORMAT f, uint32_t w, uint32_t h, uint32_t d3, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES s) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = d3 > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w, d.Height = h, d.DepthOrArraySize = UINT16(d3), d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1, d.Flags = fl;
        ComPtr<ID3D12Resource> r;
        CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, s, nullptr, IID_PPV_ARGS(&r)));
        return r;
    };
    std::vector<ComPtr<ID3DBlob>> blobs;
    gpu::VolumeFx fx;
    gpu::VolumeFx::Host host;
    host.dev = dev.Get(), host.inc = inc;
    auto load = [&](const std::string& name) -> ID3DBlob* {
        ComPtr<ID3DBlob> b;
        std::wstring w(name.begin(), name.end());
        if (FAILED(D3DReadFileToBlob(w.c_str(), &b))) return printf("no %s\n", name.c_str()), nullptr;
        blobs.push_back(b);
        return b.Get();
    };
    host.compile = [&](const char*, const char* e, const char*) { return load(dir + "/" + e + ".dxil"); };
    host.upload = [&](uint64_t n) {
        upat = (upat + 255) & ~255ull;
        gpu::VolumeFx::Upload u{upm + upat, up->GetGPUVirtualAddress() + upat};
        upat += n;
        if (upat > (64u << 20)) printf("upload full\n"), exit(3);
        return u;
    };
    host.slots = [&](uint32_t n) {
        gpu::VolumeFx::Slots s{heap->GetCPUDescriptorHandleForHeapStart(), heap->GetGPUDescriptorHandleForHeapStart()};
        s.cpu.ptr += size_t(slot) * inc, s.gpu.ptr += uint64_t(slot) * inc;
        slot += n;
        return s;
    };
    std::vector<ComPtr<ID3D12Resource>> kept;
    host.retire = [&](ComPtr<ID3D12Resource> r) { kept.push_back(r); };
    host.log = [](const char* t) { printf("%s\n", t); };
    if (!fx.Init(host)) return 1;
    gpu::SparseFluid fluid;
    const bool sim = scene.rfind("boom", 0) == 0 || scene.rfind("fire", 0) == 0 || scene.rfind("wall", 0) == 0;
    if (sim && !fluid.Init(host)) return 1;
    // the baked noise
    ComPtr<ID3D12Resource> noise[2];
    {
        D3D12_DESCRIPTOR_RANGE r{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p.DescriptorTable = {1, &r};
        D3D12_ROOT_SIGNATURE_DESC d{1, &p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> s, e;
        CK(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &s, &e));
        ComPtr<ID3D12RootSignature> rs;
        CK(dev->CreateRootSignature(0, s->GetBufferPointer(), s->GetBufferSize(), IID_PPV_ARGS(&rs)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs.Get();
        ID3DBlob* cs = load(dir + "/csnoise.dxil");
        cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        ComPtr<ID3D12PipelineState> pso;
        CK(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso)));
        auto sl = host.slots(2);
        for (int i = 0; i < 2; i++) {
            noise[i] = image(i ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, 128, 128, 128, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = i ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D, u.Texture3D.WSize = 128;
            auto h = sl.cpu;
            h.ptr += i * inc;
            dev->CreateUnorderedAccessView(noise[i].Get(), nullptr, &u, h);
        }
        cl->SetComputeRootSignature(rs.Get());
        cl->SetPipelineState(pso.Get());
        cl->SetComputeRootDescriptorTable(0, sl.gpu);
        cl->Dispatch(32, 32, 32);
        for (auto& n : noise) barrier(n.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        flush();
    }
    // the view: 60 degrees, from 12 up, toward +z
    const float eye[3] = {0, 14, 0}, tanh = 0.55f, asp = float(W) / float(H), zn = 0.5f, zf = 20000.0f;
    float vp[16] = {1 / (tanh * asp), 0, 0, 0, 0, 1 / tanh, 0, -eye[1] / tanh, 0, 0, zf / (zf - zn), -zn * zf / (zf - zn), 0, 0, 1, 0}, inv[16];
    invert(vp, inv);
    const float dscale = 1.0f;
    (void)dscale;
    std::vector<float> dep(W * H), bg(W * H * 3);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            const float ny = 1 - 2 * (y + .5f) / H, dy = ny * tanh;
            float z = zf * .99f;
            if (dy < 0) z = std::min(z, -eye[1] / dy);
            const float ndcz = (z * zf / (zf - zn) - zn * zf / (zf - zn)) / z;
            dep[y * W + x] = z > zf * .98f ? 0 : 1 - ndcz;
            float* b = &bg[(y * W + x) * 3];
            if (dy < 0) { float c = .5f + .12f * float((int(floor(z * .1f)) + int(floor((x + .5f - W * .5f) / W * z * .2f))) & 1); b[0] = .28f * c, b[1] = .42f * c, b[2] = .5f * c; }
            else { float k = std::min(1.f, ny); b[0] = .62f - .3f * k, b[1] = .74f - .25f * k, b[2] = .86f - .12f * k; }
        }
    auto dtex = image(DXGI_FORMAT_R32_FLOAT, W, H, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    {
        const uint32_t pitch = (W * 4 + 255) & ~255u;
        auto u = host.upload(uint64_t(pitch) * H);
        for (uint32_t y = 0; y < H; y++) memcpy((uint8_t*)u.cpu + y * pitch, &dep[y * W], W * 4);
        D3D12_TEXTURE_COPY_LOCATION d{dtex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, s{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        s.PlacedFootprint = {uint64_t((uint8_t*)u.cpu - upm), {DXGI_FORMAT_R32_FLOAT, W, H, 1, pitch}};
        cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        barrier(dtex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        flush();
    }
    // the GPU particles themselves (kSim): born, moved, packed and listed for two seconds, then every count checked
    // against what is really there; and the bent air (psheat, psheatbend) over the made up background
    if (scene == "sim") {
        auto root = [&](std::vector<D3D12_ROOT_PARAMETER> p) {
            D3D12_STATIC_SAMPLER_DESC sm[2]{};
            for (int i = 0; i < 2; i++) sm[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR, sm[i].AddressU = sm[i].AddressV = sm[i].AddressW = i ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP, sm[i].MaxLOD = 1e30f, sm[i].ShaderRegister = i;
            D3D12_ROOT_SIGNATURE_DESC d{UINT(p.size()), p.data(), 2, sm, D3D12_ROOT_SIGNATURE_FLAG_NONE};
            ComPtr<ID3DBlob> s, e;
            CK(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &s, &e));
            ComPtr<ID3D12RootSignature> r;
            CK(dev->CreateRootSignature(0, s->GetBufferPointer(), s->GetBufferSize(), IID_PPV_ARGS(&r)));
            return r;
        };
        auto direct = [](D3D12_ROOT_PARAMETER_TYPE t, uint32_t reg) { D3D12_ROOT_PARAMETER p{}; p.ParameterType = t, p.Descriptor.ShaderRegister = reg; return p; };
        auto table = [](const D3D12_DESCRIPTOR_RANGE* r, uint32_t n) { D3D12_ROOT_PARAMETER p{}; p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p.DescriptorTable = {n, r}; return p; };
        const auto CBV = D3D12_ROOT_PARAMETER_TYPE_CBV, SRV = D3D12_ROOT_PARAMETER_TYPE_SRV, UAV = D3D12_ROOT_PARAMETER_TYPE_UAV;
        const auto R = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        // t0 the depth, t5 the sea, t6 the distance field, t12 the air, t13 and t14 the noise
        const D3D12_DESCRIPTOR_RANGE cr[5] = {{R, 1, 0, 0, 0}, {R, 1, 5, 0, 1}, {R, 1, 6, 0, 2}, {R, 1, 12, 0, 3}, {R, 2, 13, 0, 4}};
        auto cs_root = root({direct(CBV, 0), direct(UAV, 0), direct(UAV, 1), direct(UAV, 2), direct(UAV, 3), direct(UAV, 4), direct(UAV, 5), direct(UAV, 6), direct(UAV, 8), direct(SRV, 2), direct(SRV, 4), table(cr, 5)});
        auto cs = [&](const char* e) {
            ID3DBlob* b = load(dir + "/" + e + ".dxil");
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = cs_root.Get(), d.CS = {b->GetBufferPointer(), b->GetBufferSize()};
            ComPtr<ID3D12PipelineState> p;
            CK(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)));
            return p;
        };
        auto begin = cs("csbegin"), emit = cs("csemit"), cargs = cs("csargs"), move = cs("cssim"), fin = cs("csfinal"), trail0 = cs("cstrailinit"), tiles = cs("cstiles"), hzb = cs("cshzb");
        const uint32_t cap = 32768, slots = 256;
        auto ubuf = [&](uint64_t n) {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = n, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> r;
            CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)));
            return r;
        };
        ComPtr<ID3D12Resource> pool[2] = {ubuf(cap * 56), ubuf(cap * 56)};
        auto lists = ubuf(cap * 20), args = ubuf(256), dargs = ubuf(32), trails = ubuf(slots * 9 * 16), tfree = ubuf(slots * 4), tl = ubuf(512 * 272 * 4);
        struct E { float pos[3], size, vel[3]; uint32_t fam, first, count; float seed, heat, accel[3], cap, grow, life, tint, pad; };
        ComPtr<ID3D12QueryHeap> qh2;
        D3D12_QUERY_HEAP_DESC qd2{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
        CK(dev->CreateQueryHeap(&qd2, IID_PPV_ARGS(&qh2)));
        auto back = buffer(cap * 64 + cap * 20 + 512 + 65536, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        uint64_t hz2;
        q->GetTimestampFrequency(&hz2);
        double ms = 0, worst = 0;
        int bad = 0;
        for (int f = 0; f < 120; f++) {
            MP m{};
            memcpy(m.vp, vp, 64), memcpy(m.inv, inv, 64), memcpy(m.eye, eye, 12), m.eye[3] = 100 + f / 60.f;
            float scr[4] = {float(W), float(H), 1.f / W, 1.f / H}, dsz[4] = {1, 1, float(W), float(H)};
            memcpy(m.scr, scr, 16), memcpy(m.dsz, dsz, 16);
            const uint32_t pi = f & 1;
            std::vector<E> em;
            uint32_t total = 0;
            auto add = [&](float x, float y, float z, float size, uint32_t fam, uint32_t n) { E e{}; e.pos[0] = x, e.pos[1] = y, e.pos[2] = z, e.size = size, e.fam = fam, e.first = total, e.count = n, e.seed = rnd() * 4096; total += n; em.push_back(e); };
            if (f && f < 60) add(0, 20, 60, 10, 3, 200), add(30, 20, 600, 10, 3, 200), add(0, 14, -90, 4, 7, 150), add(-20, 3, 50, 5, 6, 100);
            m.sim[0] = f ? 1 / 60.f : 1e6f, m.sim[1] = float(cap), m.sim[2] = float(pi), m.sim[3] = float(total);
            m.opts[0] = 1, m.opts[1] = m.opts[2] = 8, m.opts[3] = 1, m.wind[0] = 4, m.misc[0] = float(em.size()), m.lim[0] = 3000, m.lim[2] = 1e9f, m.wisp[2] = float(slots);
            m.camr[0] = 1, m.camu[1] = 1, m.camu[3] = tanh / H, m.tier[1] = 1, m.mcu[3] = 1;
            auto cb = host.upload(sizeof(m)), eb = host.upload(em.size() * 80 + 80);
            memcpy(cb.cpu, &m, sizeof(m)), memcpy(eb.cpu, em.data(), em.size() * 80);
            auto s = host.slots(6);
            auto view = [&](uint32_t i, ID3D12Resource* r, DXGI_FORMAT fm, int kind) {
                D3D12_SHADER_RESOURCE_VIEW_DESC d{};
                d.Format = fm, d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                if (kind == 0) d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, d.Texture2D.MipLevels = 1;
                else if (kind == 1) d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY, d.Texture2DArray.MipLevels = 1, d.Texture2DArray.ArraySize = 3;
                else d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D, d.Texture3D.MipLevels = 1;
                auto h = s.cpu;
                h.ptr += size_t(i) * inc;
                dev->CreateShaderResourceView(r, &d, h);
            };
            view(0, dtex.Get(), DXGI_FORMAT_R32_FLOAT, 0), view(1, nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT, 1), view(2, nullptr, DXGI_FORMAT_R16_FLOAT, 2);
            view(3, nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT, 2), view(4, noise[0].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 2), view(5, noise[1].Get(), DXGI_FORMAT_R16G16_FLOAT, 2);
            cl->SetComputeRootSignature(cs_root.Get());
            cl->SetComputeRootConstantBufferView(0, cb.gpu);
            ID3D12Resource* us[8] = {pool[pi].Get(), lists.Get(), args.Get(), pool[pi ^ 1].Get(), dargs.Get(), trails.Get(), tfree.Get(), tl.Get()};
            for (int i = 0; i < 8; i++) cl->SetComputeRootUnorderedAccessView(1 + i, us[i]->GetGPUVirtualAddress());
            cl->SetComputeRootShaderResourceView(9, eb.gpu), cl->SetComputeRootShaderResourceView(10, eb.gpu);
            cl->SetComputeRootDescriptorTable(11, s.gpu);
            auto run = [&](ID3D12PipelineState* p, uint32_t x, uint32_t y = 1) {
                cl->SetPipelineState(p), cl->Dispatch(x, y, 1);
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                cl->ResourceBarrier(1, &b);
            };
            cl->EndQuery(qh2.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            if (!f) run(trail0.Get(), slots / 64);
            run(begin.Get(), 1);
            if (total) run(emit.Get(), (total + 63) / 64);
            run(cargs.Get(), 1), run(tiles.Get(), (W + 15) / 16, (H + 15) / 16), run(hzb.Get(), (W + 255) / 256, (H + 255) / 256);
            run(move.Get(), cap / 64);  // (every group: the game's are counted by csargs)
            run(fin.Get(), 1);
            cl->EndQuery(qh2.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
            cl->ResolveQueryData(qh2.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, back.Get(), cap * 84 + 256);
            const auto U = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, C = D3D12_RESOURCE_STATE_COPY_SOURCE;
            ID3D12Resource* out3[4] = {pool[pi ^ 1].Get(), lists.Get(), args.Get(), tl.Get()};
            const uint64_t n3[4] = {cap * 56, cap * 20, 256, 65536}, o3[4] = {0, cap * 64, cap * 84, cap * 84 + 512};
            for (int i = 0; i < 4; i++) barrier(out3[i], U, C), cl->CopyBufferRegion(back.Get(), o3[i], out3[i], 0, n3[i]), barrier(out3[i], C, U);
            flush();
            uint8_t* bm;
            back->Map(0, nullptr, (void**)&bm);
            const uint32_t* a = (uint32_t*)(bm + cap * 84);
            const uint64_t* ts = (uint64_t*)(bm + cap * 84 + 256);
            const double t = double(ts[1] - ts[0]) / hz2 * 1e3;
            ms += t, worst = std::max(worst, t);
            {
                // the coarser tiles against the finest: each the farthest of those under it
                const float* tv = (float*)(bm + cap * 84 + 512);
                const uint32_t w0 = (W + 15) / 16, h0 = (H + 15) / 16;
                uint32_t at = w0 * h0, off = 0, spread = 0;
                for (uint32_t side : {4u, 16u}) {
                    const uint32_t w = (w0 + side - 1) / side, h = (h0 + side - 1) / side;
                    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++, at++) {
                        float far_ = 0, near_ = 1e30f;
                        for (uint32_t v = y * side; v < std::min(h0, (y + 1) * side); v++) for (uint32_t u = x * side; u < std::min(w0, (x + 1) * side); u++) far_ = std::max(far_, tv[v * w0 + u]), near_ = std::min(near_, tv[v * w0 + u]);
                        off += tv[at] != far_, spread += near_ != far_;
                    }
                }
                if (off) bad++, printf("  %u coarser tiles wrong\n", off);
                if (f == 119) printf("coarser tiles: %u, %u of them over differing depths, %u wrong\n", at - w0 * h0, spread, off);
            }
            const uint32_t alive = a[8];
            const PK* ps = (PK*)bm;
            std::map<std::tuple<float, float, float>, uint32_t> seen;
            for (uint32_t i = 0; i < alive; i++) {
                const auto [it, fresh] = seen.insert({{ps[i].seed, ps[i].pos[0], ps[i].age}, i});
                // (two sparks struck off one another at once differ in their speed alone)
                if (ps[i].age < of_half(ps[i].life) && (fresh || memcmp(&ps[i], &ps[it->second], 56))) continue;
                const PK &x = ps[i], &y = ps[it->second];
                printf("  frame %d, %u of %u: family %u age %g life %g seed %g at %g %g %g; like %u: family %u age %g life %g at %g %g %g, same %d\n", f, i, alive, x.fam & 255, x.age, of_half(x.life), x.seed, x.pos[0], x.pos[1], x.pos[2], it->second, y.fam & 255, y.age, of_half(y.life), y.pos[0], y.pos[1], y.pos[2], int(!memcmp(&x, &y, 56)));
                bad++;
            }
            // additive, blended, meshes, trails, the volume
            const uint32_t cnt[5] = {a[1], a[5], a[21], a[25], a[32]};
            for (int l = 0; l < 5; l++) {
                std::set<uint32_t> ids;
                const uint32_t* li = (uint32_t*)(bm + cap * 64) + l * cap;
                for (uint32_t i = 0; i < cnt[l] && i < cap; i++) if (li[i] >= alive || !ids.insert(li[i]).second) bad++;
            }
            float share, layers;
            memcpy(&share, a + 9, 4), memcpy(&layers, a + 10, 4);
            if (f % 20 == 19) printf("sim %3d: asked %u, alive %u; lists %u additive, %u blended, %u meshes, %u trails, %u volume; share %.2f, covered %.2f times, %d wrong\n", f, total, alive, cnt[0], cnt[1], cnt[2], cnt[3], cnt[4], share, layers, bad);
            back->Unmap(0, nullptr);
        }
        printf("sim: %.3f ms a frame, %.3f the dearest; %s\n", ms / 120, worst, bad ? "COUNTS WRONG" : "every count right");
        // the bent air
        const D3D12_DESCRIPTOR_RANGE gr[3] = {{R, 1, 0, 0, 0}, {R, 2, 3, 0, 1}, {R, 2, 13, 0, 3}};
        auto g_root = root({direct(CBV, 0), direct(SRV, 6), table(gr, 3)});
        auto draw = [&](const char* v, const char* p, DXGI_FORMAT fm, bool add) {
            ID3DBlob *vb = load(dir + "/" + v + ".dxil"), *pb = load(dir + "/" + p + ".dxil");
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = g_root.Get(), d.VS = {vb->GetBufferPointer(), vb->GetBufferSize()}, d.PS = {pb->GetBufferPointer(), pb->GetBufferSize()};
            d.SampleMask = ~0u, d.SampleDesc.Count = 1, d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, d.NumRenderTargets = 1, d.RTVFormats[0] = fm;
            auto& b = d.BlendState.RenderTarget[0];
            b.BlendEnable = add, b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD, b.SrcBlend = b.DestBlend = b.SrcBlendAlpha = b.DestBlendAlpha = D3D12_BLEND_ONE, b.RenderTargetWriteMask = 15;
            ComPtr<ID3D12PipelineState> o;
            CK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&o)));
            return o;
        };
        auto pa = draw("vsheat", "psheat", DXGI_FORMAT_R16G16_FLOAT, true), pb = draw("vsfull", "psheatbend", DXGI_FORMAT_R8G8B8A8_UNORM, false);
        const uint32_t bw = (W + 1) / 2, bh = (H + 1) / 2, pitch = (W * 4 + 255) & ~255u;
        const auto RT = D3D12_RESOURCE_STATE_RENDER_TARGET, PS = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        auto bent = image(DXGI_FORMAT_R16G16_FLOAT, bw, bh, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RT);
        auto pic = image(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        auto cpy = image(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto u = host.upload(uint64_t(pitch) * H);
        for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) for (int k = 0; k < 4; k++) ((uint8_t*)u.cpu)[y * pitch + x * 4 + k] = k == 3 ? 255 : uint8_t(std::clamp(bg[(y * W + x) * 3 + k], 0.f, 1.f) * 255);
        for (auto* r : {pic.Get(), cpy.Get()}) {
            D3D12_TEXTURE_COPY_LOCATION d{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, s{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            s.PlacedFootprint = {uint64_t((uint8_t*)u.cpu - upm), {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, pitch}};
            cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        }
        barrier(pic.Get(), D3D12_RESOURCE_STATE_COPY_DEST, RT), barrier(cpy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, PS);
        D3D12_CPU_DESCRIPTOR_HANDLE rv[2] = {rheap->GetCPUDescriptorHandleForHeapStart(), rheap->GetCPUDescriptorHandleForHeapStart()};
        rv[1].ptr += rinc;
        dev->CreateRenderTargetView(bent.Get(), nullptr, rv[0]), dev->CreateRenderTargetView(pic.Get(), nullptr, rv[1]);
        MP m{};
        memcpy(m.vp, vp, 64), memcpy(m.inv, inv, 64), memcpy(m.eye, eye, 12), m.eye[3] = 3;
        float scr[4] = {float(W), float(H), 1.f / W, 1.f / H}, dsz[4] = {1, 1, float(W), float(H)};
        memcpy(m.scr, scr, 16), memcpy(m.dsz, dsz, 16), m.camr[0] = 1, m.camu[1] = 1, m.camu[3] = tanh / H, m.misc[1] = 1;
        E hs2[2]{};
        hs2[0].pos[0] = -14, hs2[0].pos[1] = 5, hs2[0].pos[2] = 50, hs2[0].size = 4, hs2[0].heat = 1, hs2[0].fam = 2;
        hs2[1].pos[0] = 16, hs2[1].pos[1] = 12, hs2[1].pos[2] = 60, hs2[1].size = 14, hs2[1].heat = 1, hs2[1].fam = 99;
        auto cb = host.upload(sizeof(m)), eb = host.upload(sizeof(hs2));
        memcpy(cb.cpu, &m, sizeof(m)), memcpy(eb.cpu, hs2, sizeof(hs2));
        D3D12_GPU_DESCRIPTOR_HANDLE tb[2];
        for (int k = 0; k < 2; k++) {
            auto s = host.slots(5);
            ID3D12Resource* rs[5] = {dtex.Get(), k ? cpy.Get() : nullptr, k ? bent.Get() : nullptr, noise[0].Get(), noise[1].Get()};
            const DXGI_FORMAT fs[5] = {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT};
            for (int i = 0; i < 5; i++) {
                D3D12_SHADER_RESOURCE_VIEW_DESC d{};
                d.Format = fs[i], d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                if (i < 3) d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, d.Texture2D.MipLevels = 1;
                else d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D, d.Texture3D.MipLevels = 1;
                auto h = s.cpu;
                h.ptr += size_t(i) * inc;
                dev->CreateShaderResourceView(rs[i], &d, h);
            }
            tb[k] = s.gpu;
        }
        for (int k = 0; k < 2; k++) {
            const uint32_t w2 = k ? W : bw, h2 = k ? H : bh;
            D3D12_VIEWPORT v{0, 0, float(w2), float(h2), 0, 1};
            D3D12_RECT sr{0, 0, LONG(w2), LONG(h2)};
            const float zero[4] = {};
            if (!k) cl->ClearRenderTargetView(rv[0], zero, 0, nullptr);
            else barrier(bent.Get(), RT, PS);
            cl->OMSetRenderTargets(1, &rv[k], FALSE, nullptr);
            cl->RSSetViewports(1, &v), cl->RSSetScissorRects(1, &sr);
            cl->SetGraphicsRootSignature(g_root.Get());
            cl->SetGraphicsRootConstantBufferView(0, cb.gpu), cl->SetGraphicsRootShaderResourceView(1, eb.gpu), cl->SetGraphicsRootDescriptorTable(2, tb[k]);
            cl->SetPipelineState(k ? pb.Get() : pa.Get());
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cl->DrawInstanced(k ? 3 : 6, k ? 1 : 2, 0, 0);
        }
        auto rb = buffer(uint64_t(pitch) * H, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        barrier(pic.Get(), RT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION s{pic.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, d{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        d.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, pitch}};
        cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        flush();
        uint8_t* bm;
        rb->Map(0, nullptr, (void**)&bm);
        std::ofstream o(argv[2], std::ios::binary);
        for (uint32_t y = 0; y < H; y++) o.write((char*)bm + y * pitch, W * 4);
        return bad != 0;
    }
    const DXGI_FORMAT tf[4] = {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};
    ComPtr<ID3D12Resource> rt[4];
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[4];
    for (int i = 0; i < 4; i++) {
        rt[i] = image(tf[i], W, H, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtv[i] = rheap->GetCPUDescriptorHandleForHeapStart();
        rtv[i].ptr += i * rinc;
        dev->CreateRenderTargetView(rt[i].Get(), nullptr, rtv[i]);
    }
    ComPtr<ID3D12QueryHeap> qh;
    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 8, 0};
    CK(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh)));
    auto qb = buffer(64, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    uint64_t hz;
    q->GetTimestampFrequency(&hz);
    // the effects
    srand(7);
    std::vector<P> parts;
    auto add = [&](float x, float y, float z, float size, uint32_t fam, float life01, float life, float r = .5f, float g = .5f, float b = .5f) {
        P p{};
        p.pos[0] = x, p.pos[1] = y, p.pos[2] = z, p.size = size, p.fam = fam, p.life = life, p.age = life01 * life, p.seed = rnd() * 97, p.grow = 0;
        if (fam & 0x100000u) p.pad = tint(r, g, b);
        parts.push_back(p);
    };
    const uint32_t GAME = 0x100000u, SMOKE = 1, FLAME = 16, DUST = 4, MIST = 5, WATER = 6, HOT = 0x100;
    if (scene == "sheet") {
        add(-30, 26, 60, 8, SMOKE | GAME, .2f, 3, .5f, .5f, .5f);
        add(-10, 26, 60, 8, SMOKE | GAME, .3f, 3, .12f, .12f, .12f);
        add(10, 26, 60, 8, FLAME | GAME, .2f, 1);
        add(30, 26, 60, 8, FLAME | GAME, .7f, 1);
        add(-30, 7, 60, 6, DUST | GAME, .2f, 2, .7f, .6f, .45f);
        add(-10, 7, 60, 6, MIST, .2f, 2);
        add(10, 7, 60, 6, WATER, .2f, 2);
        for (int i = 0; i < 12; i++) add(30 + (rnd() - .5f) * 9, 7 + (rnd() - .5f) * 7, 60 + (rnd() - .5f) * 8, 5, SMOKE | GAME, .2f + .3f * rnd(), 3, .4f, .4f, .42f);
    } else if (scene == "blast") {
        for (int i = 0; i < 26; i++) { float a = rnd() * 6.283f, u = rnd() * 2 - 1, r = 9 * cbrtf(rnd()), s = sqrtf(1 - u * u); add(r * s * cosf(a), 18 + r * u, 70 + r * s * sinf(a), 5 + 3 * rnd(), FLAME | GAME, .15f + .5f * rnd(), 1); }
        for (int i = 0; i < 30; i++) { float a = rnd() * 6.283f, u = rnd() * 2 - 1, r = 9 + 6 * rnd(), s = sqrtf(1 - u * u); add(r * s * cosf(a), 21 + r * u, 70 + r * s * sinf(a), 6 + 3 * rnd(), SMOKE | GAME, .15f + .4f * rnd(), 3, .2f, .19f, .18f); }
    } else if (scene == "trail") {
        for (int i = 0; i < 160; i++) { float t = i / 160.f; add(-45 + 100 * t + rnd(), 12 + 20 * t + (rnd() - .5f) * t * 3, 60 + 60 * t, 1.2f + 4 * (1 - t), SMOKE | GAME, .05f + .8f * (1 - t), 4, .16f, .16f, .17f); }
    } else if (scene == "close") {
        for (int i = 0; i < 40; i++) add((rnd() - .5f) * 14, 14 + (rnd() - .5f) * 8, 9 + 14 * rnd(), 6, SMOKE | GAME, .15f + .4f * rnd(), 3, .45f, .45f, .46f);
    } else if (scene == "many") {
        for (int k = 0; k < 40; k++) { float cx = (rnd() - .5f) * 300, cy = 10 + 60 * rnd(), cz = 60 + 300 * rnd(); for (int i = 0; i < 40; i++) add(cx + (rnd() - .5f) * 20, cy + (rnd() - .5f) * 20, cz + (rnd() - .5f) * 20, 4 + 4 * rnd(), i % 4 ? SMOKE | GAME : FLAME | GAME, .1f + .5f * rnd(), 3, .35f, .34f, .33f); }
    } else if (scene == "splash") {
        for (int i = 0; i < 30; i++) add((rnd() - .5f) * 9, 1 + 14 * rnd(), 50 + (rnd() - .5f) * 9, 2.5f + 2 * rnd(), (i % 3 ? WATER : MIST) | GAME, .1f + .4f * rnd(), 2, .85f, .9f, .92f);
    }
    (void)HOT;
    gpu::FxRibbons ribbons;
    std::vector<gpu::VolumeFx::Blob> lengths;
    double sum[4] = {}, n = 0;
    // boom1.5: a blast, 1.5 s old; fire4: a fire burning in the wind for 4 s
    const float until = sim ? float(atof(scene.c_str() + 4)) : 1;
    const bool ribbon = scene == "ribbon";
    const int frames = sim ? int(until * 60) + 1 : ribbon ? 210 : 60;
    double fsum = 0, fmax = 0;
    uint32_t most = 0;
    for (int f = 0; f < frames; f++) {
        const float dt = 1 / 60.f;
        MP m{};
        memcpy(m.vp, vp, 64), memcpy(m.inv, inv, 64);
        memcpy(m.eye, eye, 12), m.eye[3] = 100 + f * dt;
        float scr[4] = {float(W), float(H), 1.f / W, 1.f / H}, dsz[4] = {1, 1, float(W), float(H)};
        memcpy(m.scr, scr, 16), memcpy(m.dsz, dsz, 16);
        float sl = sqrtf(.5f * .5f + .7f * .7f + .3f * .3f);
        float sun[4] = {.5f / sl, .7f / sl, -.3f / sl, 1}, sc[4] = {1.15f, 1.05f, .9f, 1}, am[4] = {.32f, .38f, .48f, 0};
        memcpy(m.sun, sun, 16), memcpy(m.suncol, sc, 16), memcpy(m.amb, am, 16);
        m.camr[0] = 1, m.camr[3] = 1, m.camu[1] = 1, m.camu[3] = tanh / H;
        m.mom[0] = 1 / logf(4000 / .5f), m.mom[1] = .5f;
        if (scene == "blast") { float L[8] = {0, 18, 70, 60, 3, 1.4f, .5f, 0}; memcpy(m.lights, L, 32); }
        auto cb = host.upload(sizeof(m));
        memcpy(cb.cpu, &m, sizeof(m));
        auto pb = host.upload(parts.size() * 64 + 64), lb = host.upload(parts.size() * 4 + 16), cn = host.upload(256);
        for (size_t i = 0; i < parts.size(); i++) ((PK*)pb.cpu)[i] = pack(parts[i]);
        for (uint32_t i = 0; i < parts.size(); i++) ((uint32_t*)lb.cpu)[i] = i;
        memset(cn.cpu, 0, 256);
        ((uint32_t*)cn.cpu)[32] = uint32_t(parts.size());
        gpu::VolumeFx::Frame F;
        F.mp = cb.gpu, F.vp = vp, F.eye = eye, F.depth = dtex.Get(), F.depth_fmt = DXGI_FORMAT_R32_FLOAT;
        F.noise[0] = noise[0].Get(), F.noise[1] = noise[1].Get();
        F.parts = pb.gpu, F.lists = lb.gpu, F.counts = cn.gpu, F.list_max = 16384;
        if (ribbon) {
            // a burning plane passing in a turn, a second farther off, a rocket
            const float t = f * dt, w[3] = {3, 0, 1};
            auto feed = [&](uint64_t key, float x, float y, float z, float vx, float vz, gpu::FxRibbons::Look k) {
                const float p[3] = {x, y, z}, v[3] = {vx * .2f, 0, vz * .2f};
                ribbons.Feed(key, p, v, k, t);
            };
            gpu::FxRibbons::Look k;
            k.radius = .9f, k.grow = 4, k.life = 4, k.dense = 5, k.col[0] = k.col[1] = k.col[2] = .05f;
            feed(1, -42 + 26 * t, 14 + 6 * sinf(t * 1.1f), 45 + 10 * t, 26, 10, k);
            k.col[0] = k.col[1] = k.col[2] = .5f, k.dense = 2.5f;
            feed(2, 110 - 60 * t, 48, 150, -60, 0, k);
            k.radius = .4f, k.life = 3, k.grow = 5, k.dense = 3;
            feed(3, -20 + 60 * t, 3 + 3 * t, 40 + 60 * t, 60, 60, k);
            ribbons.Step(dt, w);
            lengths.clear();
            ribbons.Blobs(eye, lengths);
            F.extra = &lengths;
        }
        F.out_w = W, F.out_h = H, F.full_w = float(W), F.full_h = float(H);
        cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 3);
        if (sim) {
            std::vector<gpu::SparseFluid::Source> src;
            gpu::SparseFluid::Source s{};
            const float t = f * dt;
            if (scene[0] == 'b' && t < 0.22f) {
                s.pos[1] = 16, s.pos[2] = 70, s.r = 6, s.vel[1] = 6, s.heat = 1.5f, s.fuel = 1.6f, s.soot = .5f, s.burst = 26, s.seed = 3;
                src.push_back(s);
            } else if (scene[0] == 'f') {
                s.pos[0] = -14, s.pos[1] = 2, s.pos[2] = 60, s.r = 3, s.vel[1] = 5, s.heat = 1.1f, s.fuel = .9f, s.soot = .15f, s.burst = 1, s.seed = 3 + t * 2;
                src.push_back(s);
            }
            // wall4: the fire under a slab (24 across, 2 thick, 12 up) as the world's distance field gives it
            static ComPtr<ID3D12Resource> slab;
            if (scene[0] == 'w') {
                s.pos[0] = -14, s.pos[1] = 2, s.pos[2] = 60, s.r = 3, s.vel[1] = 5, s.heat = 1.1f, s.fuel = .9f, s.soot = .15f, s.burst = 1, s.seed = 3 + t * 2;
                src.push_back(s);
                const float at[3] = {-14 - 80, -20, 60 - 80};
                if (!slab) {
                    slab = image(DXGI_FORMAT_R16_FLOAT, 64, 32, 64, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
                    auto u = host.upload(256 * 32 * 64 + 512);
                    const uint64_t o = ((uint8_t*)u.cpu - upm + 511) & ~511ull;
                    for (int z = 0; z < 64; z++) for (int y = 0; y < 32; y++) for (int x = 0; x < 64; x++) {
                        const float q[3] = {at[0] + (x + .5f) * 2.5f + 14, at[1] + (y + .5f) * 2.5f - 13, at[2] + (z + .5f) * 2.5f - 60}, b[3] = {12, 1, 12};
                        float o2 = 0, in = 1e9f;
                        for (int k = 0; k < 3; k++) { const float e = fabsf(q[k]) - b[k]; o2 += e > 0 ? e * e : 0, in = std::min(in, fabsf(e)); }
                        ((uint16_t*)(upm + o + (z * 32 + y) * 256))[x] = to_half(std::min(o2 > 0 ? sqrtf(o2) : in, 7.5f));
                    }
                    D3D12_TEXTURE_COPY_LOCATION d{slab.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, c{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                    c.PlacedFootprint = {o, {DXGI_FORMAT_R16_FLOAT, 64, 32, 64, 256}};
                    cl->CopyTextureRegion(&d, 0, 0, 0, &c, nullptr);
                    barrier(slab.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
            }
            gpu::SparseFluid::Frame G;
            if (scene[0] == 'w') G.world = slab.Get(), G.world_cell = 2.5f, G.world_at[0] = -94, G.world_at[1] = -20, G.world_at[2] = -20, G.world_size[0] = 64, G.world_size[1] = 32, G.world_size[2] = 64;
            G.q.cell = .35f, G.q.bricks = 2048, G.eye = eye, G.wind[0] = scene[0] == 'f' ? 6.f : scene[0] == 'w' ? 0 : 1.5f, G.ground = 0, G.dt = dt, G.sources = &src;
            fluid.Step(cl.Get(), G);
            F.fluid = fluid.View();
        }
        cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        fx.Build(cl.Get(), F);
        cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        const float zero[4] = {};
        for (auto& r : rtv) cl->ClearRenderTargetView(r, zero, 0, nullptr);
        D3D12_VIEWPORT v{0, 0, float(W), float(H), 0, 1};
        D3D12_RECT sr{0, 0, LONG(W), LONG(H)};
        cl->RSSetViewports(1, &v), cl->RSSetScissorRects(1, &sr);
        const auto PS = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, RT = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier(rt[0].Get(), RT, PS), barrier(rt[1].Get(), RT, PS);
        cl->OMSetRenderTargets(2, &rtv[2], TRUE, nullptr);
        fx.DrawBlend(cl.Get(), rt[0].Get(), rt[1].Get());
        barrier(rt[0].Get(), PS, RT), barrier(rt[1].Get(), PS, RT);
        cl->OMSetRenderTargets(2, &rtv[0], TRUE, nullptr);
        fx.DrawMoments(cl.Get());
        cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
        cl->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, qb.Get(), 0);
        flush();
        uint64_t* ts;
        qb->Map(0, nullptr, (void**)&ts);
        if (sim) { const double ms = double(ts[0] - ts[3]) / hz * 1e3; fsum += ms, fmax = std::max(fmax, ms); }
        most = std::max(most, fluid.Last().bricks);
        if (f >= 20 || sim) sum[0] += double(ts[1] - ts[0]) / hz * 1e3, sum[1] += double(ts[2] - ts[1]) / hz * 1e3, n++;
        qb->Unmap(0, nullptr);
    }
    auto st = fx.Last();
    printf("%s: volume %.2f ms, drawn in %.2f ms; %u blobs, %u nodes, %u of %u bricks\n", scene.c_str(), sum[0] / n, sum[1] / n, st.blobs, st.nodes, st.bricks, st.wanted);
    if (sim) printf("  fluid %.2f ms a frame, %.2f ms the dearest; %u bricks now, %u at most\n", fsum / frames, fmax, fluid.Last().bricks, most);
    const uint32_t pitch[2] = {(W * 4 + 255) & ~255u, (W * 8 + 255) & ~255u};
    auto rb = buffer(uint64_t(pitch[0] + pitch[1]) * H, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    uint64_t off = 0;
    for (int i = 0; i < 2; i++) {
        ID3D12Resource* r = rt[i * 2].Get();
        barrier(r, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION s{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, d{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        d.PlacedFootprint = {off, {tf[i * 2], W, H, 1, pitch[i]}};
        cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        off = (off + uint64_t(pitch[i]) * H + 511) & ~511ull;
    }
    flush();
    uint8_t* m;
    rb->Map(0, nullptr, (void**)&m);
    auto half = [](uint16_t h) { int e = h >> 10 & 31, f = h & 1023; float v = e ? ldexpf(float(1024 + f), e - 25) : ldexpf(float(f), -24); return h & 0x8000 ? -v : v; };
    std::vector<uint8_t> out(W * H * 4);
    const uint64_t o2 = (uint64_t(pitch[0]) * H + 511) & ~511ull;
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            const float b0 = ((float*)(m + uint64_t(y) * pitch[0]))[x], cov = 1 - expf(-b0);
            const uint16_t* a = (uint16_t*)(m + o2 + uint64_t(y) * pitch[1]) + x * 4;
            const float aa = half(a[3]);
            for (int k = 0; k < 3; k++) {
                const float c = (aa > 1e-4f ? half(a[k]) / aa * cov : 0) + bg[(y * W + x) * 3 + k] * (1 - cov);
                out[(y * W + x) * 4 + k] = uint8_t(std::clamp(c, 0.f, 1.f) * 255 + .5f);
            }
            out[(y * W + x) * 4 + 3] = 255;
        }
    std::ofstream(argv[2], std::ios::binary).write((char*)out.data(), out.size());
}
