// The vegetation (sdk/runtime/gpu/vegetation) run without the game: made up terrain with the game's own textures, the
// D3D12 debug layer on, each pass timed, frames written as raw RGBA8. vegetation_test.py builds this, runs it and makes
// the pictures.   vegetation_test <work folder> <scene> <width> <height> <debug 0/1/2> [name=value ...]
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
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "../../sdk/runtime/gpu/airflow.h"
#include "../../sdk/runtime/gpu/vegetation.h"
#include "vegetation_shaders.gen.h"
using Microsoft::WRL::ComPtr;
#define CK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAILED %s line %d %08lx\n", #x, __LINE__, (unsigned long)hr_); exit(2); } } while (0)
struct V3 { float x, y, z; };
static V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 norm(V3 a) { const float l = std::sqrt(dot(a, a)); return {a.x / l, a.y / l, a.z / l}; }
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
static float hash(int x, int y, int s) { uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(s) * 2246822519u; h = (h ^ (h >> 13)) * 1274126177u; return float((h ^ (h >> 16)) & 0xFFFFFF) / 16777216.0f; }
static float noise(float x, float y, int s) {
    const int i = int(std::floor(x)), j = int(std::floor(y));
    float f = x - i, g = y - j;
    f = f * f * (3 - 2 * f), g = g * g * (3 - 2 * g);
    return (hash(i, j, s) * (1 - f) + hash(i + 1, j, s) * f) * (1 - g) + (hash(i, j + 1, s) * (1 - f) + hash(i + 1, j + 1, s) * f) * g;
}
static float fbm(float x, float y, int s) { return noise(x, y, s) * .5f + noise(x * 2.1f, y * 2.1f, s + 1) * .27f + noise(x * 4.3f, y * 4.3f, s + 2) * .15f + noise(x * 9, y * 9, s + 3) * .08f; }
static float smooth(float a, float b, float x) { const float t = std::clamp((x - a) / (b - a), 0.f, 1.f); return t * t * (3 - 2 * t); }

// the terrain's draw as the game's pixel shader does it: the texture lit, moss, the mask
static const char* const kTerrain = R"(
cbuffer T : register(b0) { float4 vp[4]; float4 eye; float4 sun, suncol, sky; float4 jit; float4 opt; };
cbuffer TK : register(b1) { uint cls_; };
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s1);
struct TV { float4 pos : SV_Position; float3 P : TEXCOORD0; float2 uv : TEXCOORD1; };
TV vst(float3 P : POSITION, float2 uv : TEXCOORD) {
    TV o;
    float4 q = float4(dot(vp[0],float4(P,1)),dot(vp[1],float4(P,1)),dot(vp[2],float4(P,1)),dot(vp[3],float4(P,1)));
    q.xy += jit.xy*q.w;
    q.z = q.w-q.z;
    o.pos = q; o.P = P; o.uv = uv;
    return o;
}
struct TO { float4 c : SV_Target0; uint2 m : SV_Target1; };
TO pst(TV i) {
    TO o;
    float3 a = tex.Sample(smp,i.uv).rgb;
    float3 N = normalize(cross(ddx(i.P),ddy(i.P))), V = normalize(eye.xyz-i.P);
    if (dot(N,V)<0) N = -N;
    float3 c = a*(suncol.rgb*saturate(dot(N,sun.xyz))+sky.rgb);
    float px = max(length(ddx(i.P)),length(ddy(i.P)));
    o.m = vegMaskOut(a,i.P,c,i.pos.z);
    c = vegTint(c,vegCover(a,i.P,abs(N.y)).x);
    if (opt.x>0) c = mossMaterial(c,a,i.P,N,V,vegCover(a,i.P,abs(N.y)).y,sun.xyz,suncol.w,suncol.rgb,sky.rgb,px);
    o.c = float4(c,1);
    return o;
}
float4 vsky(uint id : SV_VertexID, out float2 uv : TEXCOORD) : SV_Position { uv = float2((id<<1)&2,id&2); return float4(uv*float2(2,-2)+float2(-1,1),0,1); }
cbuffer S : register(b0) { float4 inv_[4]; float4 seye, ssun, sbase, sglow; };
)";
static const char* const kSky = R"(
cbuffer S : register(b0) { float4 inv_[4]; float4 seye, ssun, sbase, sglow; };
float4 vsky(uint id : SV_VertexID, out float2 uv : TEXCOORD) : SV_Position { uv = float2((id<<1)&2,id&2); return float4(uv*float2(2,-2)+float2(-1,1),0,1); }
float4 psky(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target {
    float4 h = float4(uv*float2(2,-2)+float2(-1,1),.5,1);
    float4 w = float4(dot(inv_[0],h),dot(inv_[1],h),dot(inv_[2],h),dot(inv_[3],h));
    float3 d = normalize(w.xyz/w.w-seye.xyz);
    float s = saturate(dot(d,ssun.xyz));
    float3 c = lerp(sglow.rgb,sbase.rgb,smoothstep(-.05,.5,d.y))+sglow.rgb*(pow(s,8)*.35+pow(s,600)*2);
    return float4(c,1);
}
)";

struct Scene {
    std::string name;
    int cls = 8;
    std::string tex;
    V3 eye{0, 0, 0}, at{0, 0, 1}, sun{.4f, .6f, .3f};
    float suncol[3] = {1.0f, .93f, .8f}, sky[3] = {.34f, .40f, .48f}, skytop[3] = {.30f, .48f, .74f}, glow[3] = {.70f, .78f, .86f};
    float wind = 6, move = 0, wet = 0;
    bool sea = false;
    int blast = 0, plane = 0;
};
int main(int argc, char** argv) {
    const std::string dir = argv[1];
    Scene sc;
    sc.name = argv[2];
    const uint32_t W = atoi(argv[3]), H = atoi(argv[4]);
    const int debug = atoi(argv[5]);
    std::map<std::string, float> opt;
    for (int i = 6; i < argc; i++) if (const char* e = strchr(argv[i], (char)61)) opt[std::string((const char*)argv[i], size_t(e - argv[i]))] = float(atof(e + 1));
    auto get = [&](const char* n, float d) { auto i = opt.find(n); return i == opt.end() ? d : i->second; };
    // the ground's height at a place, by scene
    const std::string& s = sc.name;
    auto height = [&](float x, float z) -> float {
        if (s == "island") {
            // a steep island cliff, green at its foot and over its top
            const float r = std::sqrt(x * x + (z - 130) * (z - 130)) + (fbm(x * .03f, z * .03f, 3) - .5f) * 44;
            return -6 + 74 * smooth(96, 58, r) + 20 * smooth(150, 92, r) + (fbm(x * .11f, z * .11f, 9) - .5f) * 7 * smooth(140, 90, r);
        }
        if (s == "shoal") return fbm(x * .03f, z * .03f, 6) * 1.4f - .4f;  // level with the sea: nothing may grow
        if (s == "rock") return 18 * smooth(9, 14, z + (fbm(x * .2f, z * .2f, 4) - .5f) * 5) + fbm(x * .35f, z * .35f, 5) * 1.4f + 3;
        if (s == "desert") return fbm(x * .008f, z * .008f, 6) * 16 + 20;
        if (s == "jungle") return fbm(x * .02f, z * .02f, 7) * 18 + fbm(x * .2f, z * .2f, 8) * .8f + 4;
        return fbm(x * .009f, z * .009f, 1) * 34 + fbm(x * .06f, z * .06f, 2) * 2.5f + 6;
    };
    float up = 2.2f, look = 0;
    if (s == "island") sc.cls = 3, sc.tex = "683ce366677e5931", sc.eye = {-40, 24, 6}, sc.at = {6, 22, 90}, sc.sun = {.25f, .16f, .95f}, sc.sea = true, up = -1e9f;
    else if (s == "rock") sc.cls = 6, sc.tex = "83cd7ae6daa951fc", sc.eye = {0, 0, 4}, sc.at = {1.5f, 6.5f, 10}, sc.sun = {-.5f, .6f, -.6f}, up = 1.5f;
    else if (s == "desert") sc.cls = 1, sc.tex = "90e2f2723a5a751c", sc.sun = {.6f, .5f, .3f}, up = 3, look = -1;
    else if (s == "jungle") sc.cls = 2, sc.tex = "c4f37ea23b56b95e", sc.sun = {-.5f, .55f, .5f}, up = 2.6f, look = -.8f;
    else sc.cls = 8, sc.tex = "a382d449fc42c7c6", sc.sun = {.35f, .42f, .8f}, look = -.3f;
    if (s == "shoal") up = 25, look = -6, sc.sea = get("sea", 1) > 0;
    if (s == "close") up = 1.0f, look = -.25f;
    if (s == "high") up = 60, look = -26;
    if (s == "blast") up = 7, look = -2.5f, sc.blast = 1;
    if (s == "plane") up = 9, look = -3, sc.plane = 1;
    if (s == "fly") up = 25, look = -6, sc.move = 90;
    if (s == "sunset") sc.sun = {.1f, .14f, .98f};
    sc.wind = get("wind", sc.wind);
    if (opt.count("sunx")) sc.sun = {get("sunx", 0), get("suny", .5f), get("sunz", 1)};
    sc.sun = norm(sc.sun);
    if (sc.sun.y < .25f) { sc.suncol[1] = .72f, sc.suncol[2] = .46f, sc.sky[0] = .52f, sc.sky[1] = .47f, sc.sky[2] = .52f, sc.glow[0] = .95f, sc.glow[1] = .62f, sc.glow[2] = .40f, sc.skytop[0] = .30f, sc.skytop[1] = .36f, sc.skytop[2] = .55f; }
    if (up > -1e8f) {
        sc.eye.y = height(sc.eye.x, sc.eye.z) + up;
        if (s != "rock") sc.at = {sc.eye.x + .5f, sc.eye.y + look, sc.eye.z + 10};
        else sc.at.y = sc.eye.y + 1.2f;
    }
    if (opt.count("up")) sc.eye.y = height(sc.eye.x, sc.eye.z) + get("up", 2), sc.at.y = sc.eye.y + get("look", -.5f);

    if (debug) {
        ComPtr<ID3D12Debug> d;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) {
            d->EnableDebugLayer();
            ComPtr<ID3D12Debug1> d1;
            if (SUCCEEDED(d.As(&d1)) && debug > 1) d1->SetEnableGPUBasedValidation(TRUE);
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
    ComPtr<ID3D12DescriptorHeap> heap, rheap, dheap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rheap)));
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    CK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dheap)));
    const uint32_t inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), rinc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    auto buffer = [&](uint64_t n, D3D12_HEAP_TYPE t, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{t};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = n, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r)));
        return r;
    };
    constexpr uint64_t kUp = 256ull << 20;
    ComPtr<ID3D12Resource> upb = buffer(kUp, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* upm;
    CK(upb->Map(0, nullptr, (void**)&upm));
    uint64_t upat = 0;
    uint32_t slot = 0;
    int messages = 0;
    auto flush = [&] {
        { const HRESULT ch = cl->Close(); if (FAILED(ch)) printf("Close failed %08lx\n", (unsigned long)ch), exit(4); }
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
                if (m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && m->ID != D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE && m->ID != D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE) { messages++; if (seen[m->ID]++ < 2) printf("D3D12: %.600s\n", m->pDescription); }
            }
            iq->ClearStoredMessages();
        }
        CK(dev->GetDeviceRemovedReason());
    };
    ID3D12DescriptorHeap* hs[] = {heap.Get()};
    cl->SetDescriptorHeaps(1, hs);
    auto image = [&](DXGI_FORMAT f, uint32_t w, uint32_t h, uint32_t mips, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w, d.Height = h, d.DepthOrArraySize = 1, d.MipLevels = UINT16(mips), d.Format = f, d.SampleDesc.Count = 1, d.Flags = fl;
        ComPtr<ID3D12Resource> r;
        CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r)));
        return r;
    };
    // DXC, its results kept on disk by their source
    std::mutex dxc_lock;
    auto compile = [&](const std::string& src, const char* entry, const char* model) -> ComPtr<ID3DBlob> {
        uint64_t h = 14695981039346656037ull;
        for (const char* p = entry; *p; p++) h = (h ^ uint8_t(*p)) * 1099511628211ull;
        for (char c : src) h = (h ^ uint8_t(c)) * 1099511628211ull;
        char n[64];
        snprintf(n, sizeof n, "/dxil/%016llx", (unsigned long long)h);
        const std::string base = dir + n;
        ComPtr<ID3DBlob> b;
        const std::wstring o(std::filesystem::path(base + ".dxil").wstring());
        if (SUCCEEDED(D3DReadFileToBlob(o.c_str(), &b))) return b;
        std::ofstream(base + ".hlsl", std::ios::binary) << src;
        const std::string cmd = "cmd /c \"\"" + std::string(getenv(strncmp(model, "lib", 3) ? "RS_DXC" : "RS_DXC_NEW")) + "\" -nologo -HV 2018 -T " + model + " -E " + entry + " -Fo \"" + base + ".dxil\" \"" + base + ".hlsl\" 2>\"" + base + ".txt\"\"";
        if (system(cmd.c_str()) != 0) { printf("%s did not compile: %s.txt\n", entry, base.c_str()); return nullptr; }
        D3DReadFileToBlob(o.c_str(), &b);
        return b;
    };
    gpu::Vegetation veg;
    gpu::Vegetation::Host host;
    host.dev = dev.Get(), host.inc = inc, host.wake_rows = 73;
    host.wake_hlsl = std::string(gpu::airflow::kKernelHlsl) + gpu::airflow::kWakeAtHlsl;
    std::ifstream nf(dir + "/noise.hlsl");
    host.noise_hlsl = std::string(std::istreambuf_iterator<char>(nf), {});
    host.compile = compile;
    host.upload = [&](uint64_t n) {
        upat = (upat + 255) & ~255ull;
        gpu::Vegetation::Upload u{upm + upat, upb->GetGPUVirtualAddress() + upat, upb.Get(), upat};
        upat += n;
        if (upat > kUp) printf("upload full\n"), exit(3);
        return u;
    };
    host.slots = [&](uint32_t n) {
        gpu::Vegetation::Slots r{heap->GetCPUDescriptorHandleForHeapStart(), heap->GetGPUDescriptorHandleForHeapStart()};
        r.cpu.ptr += size_t(slot) * inc, r.gpu.ptr += uint64_t(slot) * inc;
        slot += n;
        return r;
    };
    std::vector<ComPtr<ID3D12Resource>> kept;
    host.retire = [&](ComPtr<ID3D12Resource> r) { kept.push_back(r); };
    host.log = [](const char* t) { printf("%s\n", t); };
    if (!veg.Init(host)) return 1;
    const DXGI_FORMAT kColor = DXGI_FORMAT_B8G8R8A8_UNORM;
    veg.Ready(kColor);
    veg.Wait();
    if (!veg.Ready(kColor)) return 1;

    // the targets
    struct Img { ComPtr<ID3D12Resource> r; D3D12_RESOURCE_STATES s; };
    constexpr auto RTF = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    Img color{image(kColor, W, H, 1, RTF, D3D12_RESOURCE_STATE_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET};
    Img mask{image(gpu::Vegetation::kMaskFormat, W, H, 1, RTF, D3D12_RESOURCE_STATE_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET};
    Img flag{image(gpu::Vegetation::kFlagFormat, W, H, 1, RTF, D3D12_RESOURCE_STATE_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET};
    Img motion{image(DXGI_FORMAT_R16G16_FLOAT, W, H, 1, RTF, D3D12_RESOURCE_STATE_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET};
    Img depth{image(DXGI_FORMAT_R32G8X24_TYPELESS, W, H, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE), D3D12_RESOURCE_STATE_DEPTH_WRITE};
    Img* all[] = {&color, &mask, &flag, &motion, &depth};
    auto to = [&](Img& i, D3D12_RESOURCE_STATES st) {
        if (i.s == st) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {i.r.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, i.s, st};
        cl->ResourceBarrier(1, &b);
        i.s = st;
    };
    auto rtv = [&](uint32_t i) { auto h = rheap->GetCPUDescriptorHandleForHeapStart(); h.ptr += size_t(i) * rinc; return h; };
    dev->CreateRenderTargetView(color.r.Get(), nullptr, rtv(0));
    dev->CreateRenderTargetView(mask.r.Get(), nullptr, rtv(1));
    dev->CreateRenderTargetView(flag.r.Get(), nullptr, rtv(2));
    dev->CreateRenderTargetView(motion.r.Get(), nullptr, rtv(3));
    const auto dsv = dheap->GetCPUDescriptorHandleForHeapStart();
    D3D12_DEPTH_STENCIL_VIEW_DESC dvd{DXGI_FORMAT_D32_FLOAT_S8X24_UINT, D3D12_DSV_DIMENSION_TEXTURE2D, D3D12_DSV_FLAG_NONE, {}};
    dev->CreateDepthStencilView(depth.r.Get(), &dvd, dsv);

    // the texture, with its mips
    std::ifstream tf(dir + "/" + sc.tex + ".rgba", std::ios::binary);
    uint32_t tw = 0, th = 0;
    tf.read((char*)&tw, 4), tf.read((char*)&th, 4);
    if (!tw) return printf("no texture %s\n", sc.tex.c_str()), 1;
    std::vector<uint8_t> px(size_t(tw) * th * 4);
    tf.read((char*)px.data(), px.size());
    uint32_t mips = 1;
    while ((std::max(tw, th) >> mips) >= 1) mips++;
    ComPtr<ID3D12Resource> tex = image(DXGI_FORMAT_R8G8B8A8_UNORM, tw, th, mips, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    for (uint32_t m = 0, w = tw, h = th; m < mips; m++) {
        const uint32_t row = (w * 4 + 255) & ~255u;
        upat = (upat + 511) & ~511ull;
        for (uint32_t y = 0; y < h; y++) memcpy(upm + upat + size_t(y) * row, &px[size_t(y) * w * 4], w * 4);
        D3D12_TEXTURE_COPY_LOCATION a{}, b{};
        a.pResource = tex.Get(), a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, a.SubresourceIndex = m;
        b.pResource = upb.Get(), b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, b.PlacedFootprint = {upat, {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, row}};
        cl->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
        upat += uint64_t(row) * h;
        const uint32_t nw = std::max(w / 2, 1u), nh = std::max(h / 2, 1u);
        std::vector<uint8_t> n(size_t(nw) * nh * 4);
        for (uint32_t y = 0; y < nh; y++) for (uint32_t x = 0; x < nw; x++) for (int c = 0; c < 4; c++)
            n[(size_t(y) * nw + x) * 4 + c] = uint8_t((px[(size_t(std::min(y * 2, h - 1)) * w + std::min(x * 2, w - 1)) * 4 + c] + px[(size_t(std::min(y * 2 + 1, h - 1)) * w + std::min(x * 2, w - 1)) * 4 + c] +
                                                        px[(size_t(std::min(y * 2, h - 1)) * w + std::min(x * 2 + 1, w - 1)) * 4 + c] + px[(size_t(std::min(y * 2 + 1, h - 1)) * w + std::min(x * 2 + 1, w - 1)) * 4 + c] + 2) / 4);
        px = std::move(n), w = nw, h = nh;
    }
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        cl->ResourceBarrier(1, &b);
    }
    // the ground: tiles of a grid, as the game's meshes come
    const float step = s == "rock" ? .5f : 2.0f, half = s == "rock" ? 80.f : s == "island" ? 260.f : 1500.f;
    const int N = int(2 * half / step), T = 128;
    struct Tile { ComPtr<ID3D12Resource> vb, ib; uint32_t vn, in; };
    std::vector<Tile> tiles;
    uint64_t tris = 0;
    for (int tz = 0; tz < N; tz += T) for (int tx = 0; tx < N; tx += T) {
        const int nx = std::min(T, N - tx), nz = std::min(T, N - tz);
        std::vector<float> v;
        std::vector<uint32_t> ix;
        for (int j = 0; j <= nz; j++) for (int i = 0; i <= nx; i++) {
            const float x = -half + (tx + i) * step, z = -half + (tz + j) * step, y = height(x, z);
            float u, w;
            if (s == "island") u = std::atan2(x, z - 130) * 3.5f, w = 1.0f - std::clamp((y + 6) / 95.0f, 0.f, 1.f) * .97f - .02f;
            else if (s == "rock") u = x / 14, w = -(y + z * .5f) / 14;
            else if (s == "desert" || s == "jungle") u = x / 1400 + .4f, w = z / 1400 + .55f;
            else u = x / 9, w = z / 9;
            for (float f : {x, y, z, u, w}) v.push_back(f);
        }
        for (int j = 0; j < nz; j++) for (int i = 0; i < nx; i++) {
            const uint32_t a = j * (nx + 1) + i, b = a + 1, c = a + nx + 1, d = c + 1;
            for (uint32_t k : {a, c, b, b, c, d}) ix.push_back(k);
        }
        Tile t;
        t.vn = uint32_t(v.size() / 5), t.in = uint32_t(ix.size());
        tris += t.in / 3;
        t.vb = buffer(v.size() * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        t.ib = buffer(ix.size() * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* m;
        t.vb->Map(0, nullptr, &m), memcpy(m, v.data(), v.size() * 4), t.vb->Unmap(0, nullptr);
        t.ib->Map(0, nullptr, &m), memcpy(m, ix.data(), ix.size() * 4), t.ib->Unmap(0, nullptr);
        if (get("terrain", 1) > 0) {
            gpu::Vegetation::TerrainMesh tm;
            tm.pos_uv = v.data(), tm.vertices = t.vn, tm.index = ix.data(), tm.indices = t.in, tm.cls = sc.cls, tm.tex = tex.Get();
            tm.srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM, tm.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, tm.srv.Texture2D.MipLevels = mips, tm.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            veg.AddTerrain(cl.Get(), tiles.size() + 1, tm);
        }
        tiles.push_back(t);
        if (upat > kUp / 2) flush();
    }
    flush();
    // its pipelines
    ComPtr<ID3D12RootSignature> trs;
    {
        D3D12_DESCRIPTOR_RANGE r{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER p[3]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, p[1].Constants = {1, 0, 1};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p[2].DescriptorTable = {1, &r};
        D3D12_STATIC_SAMPLER_DESC sm{};
        sm.Filter = D3D12_FILTER_ANISOTROPIC, sm.MaxAnisotropy = 8, sm.AddressU = sm.AddressV = sm.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP, sm.MaxLOD = 99, sm.ShaderRegister = 1, sm.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        D3D12_ROOT_SIGNATURE_DESC d{3, p, 1, &sm, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        ComPtr<ID3DBlob> sg, e;
        CK(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &sg, &e));
        CK(dev->CreateRootSignature(0, sg->GetBufferPointer(), sg->GetBufferSize(), IID_PPV_ARGS(&trs)));
    }
    ComPtr<ID3D12PipelineState> tpso, spso;
    {
        namespace HL = gpu::vegetation::hlsl;
        std::string t = kTerrain;
        t.resize(t.find("float4 vsky"));
        const std::string src = "#define VEG_CLASS " + std::to_string(sc.cls) + "\n" + host.noise_hlsl + HL::kClassify + HL::kMossMaterial + t;
        ComPtr<ID3DBlob> vs = compile(src, "vst", "vs_6_0"), ps = compile(src, "pst", "ps_6_0"), svs = compile(kSky, "vsky", "vs_6_0"), sps = compile(kSky, "psky", "ps_6_0");
        if (!vs || !ps || !svs || !sps) return 1;
        const D3D12_INPUT_ELEMENT_DESC in[2] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}, {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = trs.Get();
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()}, d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        d.InputLayout = {in, 2}, d.SampleMask = UINT_MAX, d.SampleDesc.Count = 1, d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.DepthStencilState.DepthEnable = TRUE, d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL, d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
        d.NumRenderTargets = 2, d.RTVFormats[0] = kColor, d.RTVFormats[1] = gpu::Vegetation::kMaskFormat, d.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        for (int i = 0; i < 2; i++) d.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        CK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&tpso)));
        d.VS = {svs->GetBufferPointer(), svs->GetBufferSize()}, d.PS = {sps->GetBufferPointer(), sps->GetBufferSize()};
        d.InputLayout = {}, d.DepthStencilState.DepthEnable = FALSE, d.DSVFormat = DXGI_FORMAT_UNKNOWN, d.NumRenderTargets = 1, d.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
        CK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&spso)));
    }
    // the passes' times
    ComPtr<ID3D12QueryHeap> qh;
    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 64, 0};
    CK(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh)));
    ComPtr<ID3D12Resource> qr = buffer(64 * 8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    uint64_t freq;
    q->GetTimestampFrequency(&freq);
    std::vector<std::string> names;
    std::map<std::string, std::vector<double>> times;
    const uint32_t crow = (W * 4 + 255) & ~255u;
    ComPtr<ID3D12Resource> rb = buffer(uint64_t(crow) * H, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    const float aspect = float(W) / H, tanh_ = .52f / get("zoom", 1), zn = .3f, zf = 12000;
    const int frames = int(get("frames", 90)), keep = int(get("keep", 1));
    const float dt = 1.0f / get("fps", 60);
    float gpu_ms = 0;
    uint32_t seen = 0;
    std::vector<uint8_t> last, cur(size_t(W) * H * 4);
    std::vector<double> diffs;
    for (int fr = 0; fr < frames; fr++) {
        const double time = 100 + fr * dt;
        V3 eye = sc.eye, at = sc.at;
        const float mv = get("move", sc.move) * (fr * dt);
        eye.z += mv, at.z += mv;
        if (sc.move > 0) { const float g = height(eye.x, eye.z) + up; at.y += g - eye.y, eye.y = g; }
        const float pan = get("pan", 0) * fr * dt;
        at.x += pan;
        const V3 fw = norm(at - eye), rt = norm(cross({0, 1, 0}, fw)), u = cross(fw, rt);
        const float sx = 1 / (tanh_ * aspect), sy = 1 / tanh_, a = zf / (zf - zn), b = -zn * a;
        const float vp[16] = {rt.x * sx, rt.y * sx, rt.z * sx, -dot(rt, eye) * sx, u.x * sy, u.y * sy, u.z * sy, -dot(u, eye) * sy,
                              fw.x * a, fw.y * a, fw.z * a, -dot(fw, eye) * a + b, fw.x, fw.y, fw.z, -dot(fw, eye)};
        float inv[16];
        invert(vp, inv);
        const bool ups = get("ups", 0) > 0;
        const float jx = ups ? (fmodf((fr % 8 + 1) * .5f, 1) - .5f + .25f * ((fr >> 1) & 1)) * 2 / W : 0, jy = ups ? (fmodf((fr % 8 + 1) / 3.f, 1) - .5f) * 2 / H : 0;
        to(color, D3D12_RESOURCE_STATE_RENDER_TARGET), to(mask, D3D12_RESOURCE_STATE_RENDER_TARGET), to(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        const D3D12_VIEWPORT vw{0, 0, float(W), float(H), 0, 1};
        const D3D12_RECT rc{0, 0, LONG(W), LONG(H)};
        cl->RSSetViewports(1, &vw), cl->RSSetScissorRects(1, &rc);
        cl->SetGraphicsRootSignature(trs.Get());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        {
            auto c = host.upload(256);
            float* p = (float*)c.cpu;
            memcpy(p, inv, 64);
            const float v[16] = {eye.x, eye.y, eye.z, 0, sc.sun.x, sc.sun.y, sc.sun.z, 0, sc.skytop[0], sc.skytop[1], sc.skytop[2], 0, sc.glow[0], sc.glow[1], sc.glow[2], 0};
            memcpy(p + 16, v, 64);
            auto r0 = rtv(0);
            cl->OMSetRenderTargets(1, &r0, FALSE, nullptr);
            cl->SetPipelineState(spso.Get());
            cl->SetGraphicsRootConstantBufferView(0, c.gpu);
            cl->DrawInstanced(3, 1, 0, 0);
        }
        const float zero[4] = {};
        cl->ClearRenderTargetView(rtv(1), zero, 0, nullptr);
        cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0, 0, 0, nullptr);
        auto r0 = rtv(0);
        cl->OMSetRenderTargets(2, &r0, TRUE, &dsv);
        {
            auto c = host.upload(256);
            float* p = (float*)c.cpu;
            memcpy(p, vp, 64);
            const float v[24] = {eye.x, eye.y, eye.z, 0, sc.sun.x, sc.sun.y, sc.sun.z, 0, sc.suncol[0], sc.suncol[1], sc.suncol[2], get("wet", 0), sc.sky[0], sc.sky[1], sc.sky[2], 0, jx, jy, 0, 0, get("moss", 1), 0, 0, 0};
            memcpy(p + 16, v, sizeof v);
            auto t = host.slots(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, sv.Texture2D.MipLevels = mips, sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            dev->CreateShaderResourceView(tex.Get(), &sv, t.cpu);
            cl->SetPipelineState(tpso.Get());
            cl->SetGraphicsRootConstantBufferView(0, c.gpu);
            cl->SetGraphicsRoot32BitConstant(1, sc.cls, 0);
            cl->SetGraphicsRootDescriptorTable(2, t.gpu);
            for (const Tile& k : tiles) {
                D3D12_VERTEX_BUFFER_VIEW vb{k.vb->GetGPUVirtualAddress(), k.vn * 20, 20};
                D3D12_INDEX_BUFFER_VIEW ib{k.ib->GetGPUVirtualAddress(), k.in * 4, DXGI_FORMAT_R32_UINT};
                cl->IASetVertexBuffers(0, 1, &vb), cl->IASetIndexBuffer(&ib);
                cl->DrawIndexedInstanced(k.in, 1, 0, 0, 0);
            }
        }
        names.clear();
        gpu::Vegetation::Frame f;
        auto mark = [&](const char* n) { cl->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(names.size())); names.push_back(n); };
        mark("start");
        gpu::Vegetation::Look& k = f.look;
        k.grass = get("grass", 1) > 0, k.moss = get("moss", 1) > 0;
        k.density = get("density", 1), k.moss_density = get("moss_density", 1), k.height = get("height", 1), k.moss_height = get("moss_height", 1), k.width = get("width", 1), k.moss_width = get("moss_width", 1);
        k.coverage = get("coverage", 1), k.distance = get("distance", 1500), k.moss_distance = get("moss_distance", 60);
        k.species = get("species", 1) > 0, k.flowers = get("flowers", .6f), k.transmission = get("trans", 1), k.shadows = int(get("shadows", 1)), k.moss_mode = int(get("moss_mode", 1));
        k.near_px = get("near", 70), k.far_px = get("far", 12), k.wind_hz = int(get("hz", 30)), k.budget_ms = get("budget", 0), k.season = int(get("season", 0)), k.sway = get("sway", 1);
        k.work_graphs = get("graph", 0) > 0;
        f.w = W, f.h = H;
        f.color = {color.r.Get(), rtv(0), kColor}, f.flag = {flag.r.Get(), rtv(2), gpu::Vegetation::kFlagFormat}, f.depth = {depth.r.Get(), dsv, DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
        f.mask = mask.r.Get();
        f.vp = vp, f.inv = inv, f.eye[0] = eye.x, f.eye[1] = eye.y, f.eye[2] = eye.z;
        f.time = time, f.frame = fr, f.jitter[0] = jx, f.jitter[1] = jy, f.pixel = 2 * tanh_ / H, f.upscaling = ups;
        f.wind[0] = .8f, f.wind[1] = .6f, f.wind_speed = sc.wind, f.wind_variation = 1;
        f.gusts[0] = {100.2f, 3.0f, .5f, .2f};
        for (int c = 0; c < 3; c++) f.sun[c] = (&sc.sun.x)[c], f.sun_col[c] = sc.suncol[c], f.sky[c] = sc.sky[c];
        f.wetness = get("wet", 0), f.sea = sc.sea, f.craft[0] = eye.x, f.craft[1] = eye.y - get("below", 1), f.craft[2] = eye.z + 12, f.craft[3] = get("craft", 0), f.gpu_ms = gpu_ms, f.gpu_seen = seen;
        gpu::Vegetation::Blast bl{};
        if (sc.blast) {
            const float bx = eye.x + 1, bz = eye.z + 24;
            bl = {{bx, height(bx, bz) + 1, bz}, 6, float(fr * dt) - .3f};
            if (bl.age >= 0 && bl.age < 4) f.blasts = &bl, f.blast_count = 1;
        }
        // a plane over the grass: a capsule of its wake behind it
        float wake[73 * 4] = {};
        if (sc.plane) {
            gpu::airflow::Volume vol;
            const float pz = eye.z + 5 + fr * dt * 40, py = height(eye.x, pz) + 5;
            for (int i = 0; i < 6; i++) {
                const float age = i * .15f, r[3][4] = {{eye.x, py, pz - (i + 1) * 6.0f, 9 * (1 + .38f * age)}, {0, 0, 6, 3}, {6, -10, .3f, age}};
                vol.Add(r);
            }
            memcpy(wake, &vol, sizeof vol);
            wake[3] = float(vol.Count());
            memcpy(wake + 71 * 4, vol.lo, 12), memcpy(wake + 72 * 4, vol.hi, 12);
            f.wake = wake;
        }
        f.to = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES st) { for (Img* i : all) if (i->r.Get() == r) to(*i, st); };
        f.mark = mark;
        if (get("veg", 1) > 0 && !veg.Draw(cl.Get(), f)) printf("not drawn\n");
        if (k.work_graphs) veg.Wait();  // (its worker, so that the pictures are of it)
        if (get("motion", 1) > 0 && get("veg", 1) > 0) {
            to(motion, D3D12_RESOURCE_STATE_RENDER_TARGET);
            auto r3 = rtv(3);
            cl->ClearRenderTargetView(r3, zero, 0, nullptr);
            cl->OMSetRenderTargets(1, &r3, FALSE, &dsv);
            veg.Motion(cl.Get());
            mark("motion");
        }
        cl->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, UINT(names.size()), qr.Get(), 0);
        to(color, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION ca{}, cb{};
        ca.pResource = color.r.Get(), ca.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cb.pResource = rb.Get(), cb.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, cb.PlacedFootprint = {0, {kColor, W, H, 1, crow}};
        cl->CopyTextureRegion(&cb, 0, 0, 0, &ca, nullptr);
        flush();
        uint64_t* ts;
        qr->Map(0, nullptr, (void**)&ts);
        if (fr >= frames / 3) {
            for (size_t i = 1; i < names.size(); i++) times[names[i]].push_back(double(ts[i] - ts[i - 1]) * 1000 / freq);
            size_t end = 0;
            for (size_t i = 0; i < names.size(); i++) if (names[i] == "edges") end = i;
            times["= all"].push_back(double(ts[end] - ts[0]) * 1000 / freq);
        }
        gpu_ms = float(double(ts[names.size() - 1] - ts[0]) * 1000 / freq), seen++;
        qr->Unmap(0, nullptr);
        uint8_t* m;
        rb->Map(0, nullptr, (void**)&m);
        for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) for (int c = 0; c < 3; c++) cur[(size_t(y) * W + x) * 4 + c] = m[size_t(y) * crow + x * 4 + 2 - c];
        for (size_t i = 3; i < cur.size(); i += 4) cur[i] = 255;
        rb->Unmap(0, nullptr);
        // how much the picture changed since the last frame
        if (!last.empty() && fr >= frames / 2) {
            double d = 0;
            for (size_t i = 0; i < cur.size(); i++) d += std::abs(int(cur[i]) - int(last[i]));
            diffs.push_back(d / (cur.size() * .75));
        }
        last = cur;
        const int from = frames - keep * int(get("every", 1));
        if (fr >= from && (fr - from) % int(get("every", 1)) == int(get("every", 1)) - 1) {
            const std::string o = dir + "/" + s + (keep > 1 ? "_" + std::to_string((fr - from) / int(get("every", 1))) : "") + ".raw";
            std::ofstream(o, std::ios::binary).write((const char*)cur.data(), cur.size());
        }
    }
    const auto& st = veg.Last();
    printf("%s %ux%u: %u patches, %u blades (near %u mid %u far %u moss %u flower %u fern %u shrub %u ivy %u reed %u shells %u), %ssteep cells %u of %u, share %.2f, %llu tris of ground\n", s.c_str(), W, H, st.patches, st.blades,
           st.list[0], st.list[1], st.list[2], st.list[3], st.list[4], st.list[5], st.list[6], st.list[7], st.list[8], st.list[9], st.graph ? "work graph, " : "", st.steep_kept, st.steep, st.share, (unsigned long long)tris);
    double dsum = 0;
    for (double d : diffs) dsum += d;
    printf("  ms:");
    for (auto& [n, v] : times) { std::sort(v.begin(), v.end()); printf(" %s %.3f", n.c_str(), v[v.size() / 2]); }
    printf("\n  change a frame %.3f of 255; %d D3D12 messages\n", diffs.empty() ? 0 : dsum / diffs.size(), messages);
    return messages ? 5 : 0;
}
