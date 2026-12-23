#include "gpu/effects_budget.h"
// The title's Direct3D 8 calls drawn with Direct3D 12
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <thread>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include <imgui.h>
#include <backends/imgui_impl_dx12.h>
#include <backends/imgui_impl_win32.h>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/dxc.h"
#include "gpu/depth_precision.h"
#include "gpu/cinematic_transition.h"
#include "gpu/hdr_output.h"
#include "gpu/loading_texture.h"
#include "gpu/terrain_material.h"
#include "gpu/gpu_timer.h"
#include "gpu/modern_sky.h"
#include "gpu/modern_water.h"
#include "gpu/framegen.h"
#include "gpu/low_latency.h"
#include "gpu/spray.h"
#include "gpu/aircraft_water_wake.h"
#include "gpu/debris.h"
#include "gpu/debris_world.h"
#include "gpu/pso_cache.h"
#include "gpu/post_fx.h"
#include "gpu/rain_motion.h"
#include "gpu/lightning.h"
#include "gpu/subtitles.h"
#include "gpu/upscaler.h"
#include "gpu/weather.h"
#include "gpu/rt_shadows.h"
#include "gpu/rt_gi.h"
#include "gpu/raster/depth.h"
#include "gpu/raster/embedded.h"
#include "gpu/raster/debris.inc"
#include "gpu/env_reflect.h"
#include "gpu/ext.h"
#include "gpu/movies.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "gpu/meshpack.h"
#include "gpu/foliage_material.h"
#include "gpu/grass_blades.h"
#include "gpu/gpu_particles.h"
#include "gpu/particle_volume.h"
#include "gpu/particle_effects.h"
#include "gpu/effekseer_layer.h"
#include "gpu/wind.h"
#include "gpu/upscale_resolution.h"
#include "gpu/texturedumper.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"
#include "gpu/gpu_fault.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

constexpr int kFrames = 3;
constexpr uint64_t kStaleFrames = 8;  // frames a target may go unused and still be read back
constexpr uint64_t kUploadSize = 64ull << 20;
// a draw starting with less than this left in the frame's ring waits for the GPU and starts the ring over
constexpr uint64_t kUploadReserve = 8ull << 20;
constexpr uint32_t kSrvCount = 3 * 32768;
constexpr uint32_t kSamplerCount = 2048;
constexpr uint32_t kRtvCount = 1024;
constexpr uint32_t kDsvCount = 256;
constexpr DXGI_FORMAT kBgra = DXGI_FORMAT_B8G8R8A8_UNORM;
constexpr uint32_t kQueries = 8192;  // occlusion queries in flight, several frames of counted draws
constexpr uint32_t kNoQuery = ~0u;

// perf diagnostic: where a frame's time goes, logged once a second with diag::Perf
using PerfClock = std::chrono::steady_clock;
double PerfMs(PerfClock::time_point t) {
    return std::chrono::duration<double, std::milli>(PerfClock::now() - t).count();
}
struct Perf {
    // milliseconds
    double draw = 0;
    double assemble = 0;
    double bind = 0;
    double sig = 0;
    double texup = 0;
    double compile = 0;
    double clear = 0;
    double copy = 0;
    double present = 0;
    double wait = 0;
    double swap = 0;
    double sync = 0;
    // counts and bytes
    uint64_t draws = 0;
    uint64_t verts = 0;
    uint64_t upload = 0;
    uint64_t overflow = 0;
    uint64_t sigs = 0;
    uint64_t sig_bytes = 0;
    uint64_t texups = 0;
    uint64_t texup_bytes = 0;
    uint64_t newtex = 0;
    uint64_t targets = 0;
    uint64_t rtups = 0;
    uint64_t shrinks = 0;
    uint64_t syncs = 0;
    uint64_t psos = 0;
    uint64_t shaders = 0;
    uint64_t raw = 0;
    uint64_t lates = 0;
};
Perf g_perf;
// always on: a span's milliseconds added to acc (the frame pacing log's breakdown)
struct MsScope {
    double& acc;
    PerfClock::time_point t = PerfClock::now();
    ~MsScope() { acc += PerfMs(t); }
};
struct PerfScope {
    double& acc;
    bool on = diag::Perf();
    PerfClock::time_point t = on ? PerfClock::now() : PerfClock::time_point{};
    ~PerfScope() {
        if (on) acc += PerfMs(t);
    }
};

// Compiled shaders kept on disk beside the exe (shadercache\), under the compile's hash and the compiler's version:
// a run after the first loads what earlier runs compiled instead of compiling on the render thread mid-frame (the
// stutter when a mission starts: the camera effects' and the level's shaders all at once)
namespace shader_cache {
std::filesystem::path Dir() { return app::ExeDir() / "shadercache"; }
// the hash Compile files a source, entry and model ("ps_6_0") under
uint64_t CompileHash(const std::string& src, const char* entry, const char* model) {
    uint64_t profile_seed = Hash(model, std::strlen(model));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    return Hash(src.data(), src.size(), entry_seed);
}
std::filesystem::path File(uint64_t hash, bool dxil) {
    std::string id = dxil ? "dxc " + dxc::Version() : "fxc 47";  // a new compiler compiles again
    char n[40];
    std::snprintf(n, sizeof n, "%016llx.%s", static_cast<unsigned long long>(Hash(id.data(), id.size(), hash)),
                  dxil ? "dxil" : "dxbc");
    return Dir() / n;
}
// null when not cached (or the file is not what it should be)
ID3DBlob* Load(uint64_t hash, bool dxil) {
    std::ifstream f(File(hash, dxil), std::ios::binary | std::ios::ate);
    if (!f) return nullptr;
    std::streamoff n = f.tellg();
    if (n < 32 || n > (64 << 20)) return nullptr;
    ID3DBlob* b = nullptr;
    if (FAILED(D3DCreateBlob(SIZE_T(n), &b))) return nullptr;
    f.seekg(0);
    const auto* p = static_cast<const uint8_t*>(b->GetBufferPointer());
    if (!f.read(static_cast<char*>(b->GetBufferPointer()), n) || std::memcmp(p, "DXBC", 4) != 0 ||
        dxc::IsDxil(p, size_t(n)) != dxil) {
        b->Release();
        return nullptr;
    }
    return b;
}
// written whole under a temporary name, then renamed into place
void Save(uint64_t hash, bool dxil, ID3DBlob* b) {
    std::error_code ec;
    std::filesystem::create_directories(Dir(), ec);
    std::filesystem::path path = File(hash, dxil), part = path;
    part += ".part" + std::to_string(GetCurrentThreadId());
    {
        std::ofstream f(part, std::ios::binary | std::ios::trunc);
        f.write(static_cast<const char*>(b->GetBufferPointer()), std::streamsize(b->GetBufferSize()));
        if (!f) {
            f.close();
            std::filesystem::remove(part, ec);
            return;
        }
    }
    std::filesystem::rename(part, path, ec);
    if (ec) std::filesystem::remove(part, ec);
}
}  // namespace shader_cache

// The pipelines made in earlier runs, kept on disk (shadercache\pipelines.bin, a D3D12 pipeline library): the game
// starts a new process for every level and the menus (the Xbox rebooted there), and each start made all its
// pipelines again, tens of them in the first frames of a level, each a driver compile. With the library a pipeline
// an earlier run made loads in a fraction of the time. A new driver or GPU starts it over
class PsoLibrary {
public:
    void Init(ID3D12Device* dev) {
        if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev1_)))) return;
        std::ifstream f(Path(), std::ios::binary | std::ios::ate);
        if (f) {
            std::streamoff n = f.tellg();
            if (n > 0 && n < (512ll << 20)) {
                blob_.resize(size_t(n));
                f.seekg(0);
                if (!f.read(blob_.data(), n)) blob_.clear();
            }
        }
        HRESULT hr = E_FAIL;
        if (!blob_.empty()) hr = dev1_->CreatePipelineLibrary(blob_.data(), blob_.size(), IID_PPV_ARGS(&lib_));
        if (FAILED(hr)) {
            if (!blob_.empty())
                LOGR("pipeline library: the saved one is for another driver or GPU (%08lX): starting over", hr);
            blob_.clear();
            lib_.Reset();
            if (FAILED(dev1_->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib_)))) lib_.Reset();
        } else {
            LOGR("pipeline library: %.1f MB of pipelines from earlier runs", double(blob_.size()) / (1 << 20));
        }
    }
    // null: not in the library (or made with a different description)
    ComPtr<ID3D12PipelineState> Load(uint64_t key, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
        ComPtr<ID3D12PipelineState> pso;
        if (!lib_) return pso;
        wchar_t name[24];
        Name(key, name);
        std::lock_guard<std::mutex> hold(lock_);
        if (FAILED(lib_->LoadGraphicsPipeline(name, &d, IID_PPV_ARGS(&pso)))) pso.Reset();
        else loaded_++;
        return pso;
    }
    ComPtr<ID3D12PipelineState> LoadCompute(uint64_t key, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d) {
        ComPtr<ID3D12PipelineState> pso;
        if (!lib_) return pso;
        wchar_t name[24];
        Name(key, name);
        std::lock_guard<std::mutex> hold(lock_);
        if (FAILED(lib_->LoadComputePipeline(name, &d, IID_PPV_ARGS(&pso)))) pso.Reset();
        else loaded_++;
        return pso;
    }
    void Store(uint64_t key, ID3D12PipelineState* pso) {
        if (!lib_ || !pso) return;
        wchar_t name[24];
        Name(key, name);
        std::lock_guard<std::mutex> hold(lock_);
        if (SUCCEEDED(lib_->StorePipeline(name, pso))) {
            stored_++;
            last_store_ = std::chrono::steady_clock::now();
        }
    }
    // the library written out on a worker a few seconds after the last new pipeline (not mid-burst, never on the
    // render thread); written whole under a temporary name, then renamed into place
    void MaybeSave() {
        if (!lib_ || saved_ == stored_.load()) return;
        if (saving_.valid()) {
            if (saving_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            saving_.get();
        }
        {
            std::lock_guard<std::mutex> hold(lock_);
            if (std::chrono::steady_clock::now() - last_store_ < std::chrono::seconds(3)) return;
        }
        uint32_t upto = stored_.load();
        saving_ = std::async(std::launch::async, [this, upto] {
            std::vector<char> out;
            {
                std::lock_guard<std::mutex> hold(lock_);
                size_t n = lib_->GetSerializedSize();
                if (n == 0 || n > (512ull << 20)) return;
                out.resize(n);
                if (FAILED(lib_->Serialize(out.data(), n))) return;
            }
            std::error_code ec;
            std::filesystem::create_directories(shader_cache::Dir(), ec);
            std::filesystem::path part = Path();
            part += ".part" + std::to_string(GetCurrentProcessId());
            {
                std::ofstream f(part, std::ios::binary | std::ios::trunc);
                f.write(out.data(), std::streamsize(out.size()));
                if (!f) {
                    f.close();
                    std::filesystem::remove(part, ec);
                    return;
                }
            }
            std::filesystem::rename(part, Path(), ec);
            if (ec) std::filesystem::remove(part, ec);
        });
        saved_ = upto;
    }
    uint32_t Loaded() const { return loaded_.load(); }
    uint32_t Stored() const { return stored_.load(); }

private:
    static std::filesystem::path Path() { return shader_cache::Dir() / "pipelines.bin"; }
    static void Name(uint64_t key, wchar_t (&out)[24]) {
        std::swprintf(out, 24, L"%016llx", static_cast<unsigned long long>(key));
    }
    ComPtr<ID3D12Device1> dev1_;
    ComPtr<ID3D12PipelineLibrary> lib_;
    std::vector<char> blob_;  // the library reads from it for as long as it lives
    std::mutex lock_;
    std::atomic<uint32_t> loaded_{0}, stored_{0};
    uint32_t saved_ = 0;
    std::chrono::steady_clock::time_point last_store_{};
    std::future<void> saving_;
};

PsoLibrary* g_pso_lib = nullptr;  // the backend's, once made (CreatePipelineCached)

}  // namespace

// a pass's pipeline: its key the shaders' bytes and the description's states (what LoadGraphicsPipeline checks too;
// a description that differs only in what the key leaves out fails that check and is made as before)
HRESULT CreatePipelineCached(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, ID3D12PipelineState** out) {
    if (!g_pso_lib) return dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(out));
    uint64_t h = 0x5041535350534F31ull;  // "PASSPSO1": apart from the game's draws' keys
    for (const D3D12_SHADER_BYTECODE* b : {&d.VS, &d.PS, &d.GS, &d.HS, &d.DS})
        h = Hash(b->pShaderBytecode ? b->pShaderBytecode : "", b->pShaderBytecode ? b->BytecodeLength : 0, h + 1);
    h = Hash(&d.BlendState, sizeof d.BlendState, h);
    h = Hash(&d.SampleMask, sizeof d.SampleMask, h);
    h = Hash(&d.RasterizerState, sizeof d.RasterizerState, h);
    h = Hash(&d.DepthStencilState, sizeof d.DepthStencilState, h);
    for (UINT i = 0; i < d.InputLayout.NumElements; i++) {
        const D3D12_INPUT_ELEMENT_DESC& e = d.InputLayout.pInputElementDescs[i];
        h = Hash(e.SemanticName, std::strlen(e.SemanticName), h);
        uint32_t v[6] = {e.SemanticIndex, uint32_t(e.Format), e.InputSlot, e.AlignedByteOffset, uint32_t(e.InputSlotClass),
                         e.InstanceDataStepRate};
        h = Hash(v, sizeof v, h);
    }
    uint32_t v[5] = {uint32_t(d.IBStripCutValue), uint32_t(d.PrimitiveTopologyType), d.NumRenderTargets,
                     uint32_t(d.DSVFormat), d.SampleDesc.Count};
    h = Hash(v, sizeof v, h);
    h = Hash(d.RTVFormats, sizeof d.RTVFormats, h);
    ComPtr<ID3D12PipelineState> pso = g_pso_lib->Load(h, d);
    if (!pso) {
        HRESULT hr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
        if (FAILED(hr)) return hr;
        g_pso_lib->Store(h, pso.Get());
    }
    *out = pso.Detach();
    return S_OK;
}

HRESULT CreateComputeCached(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d, ID3D12PipelineState** out) {
    if (!g_pso_lib) return dev->CreateComputePipelineState(&d, IID_PPV_ARGS(out));
    uint64_t h = Hash(d.CS.pShaderBytecode ? d.CS.pShaderBytecode : "", d.CS.pShaderBytecode ? d.CS.BytecodeLength : 0,
                      0x434F4D5055544531ull);  // "COMPUTE1"
    ComPtr<ID3D12PipelineState> pso = g_pso_lib->LoadCompute(h, d);
    if (!pso) {
        HRESULT hr = dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
        if (FAILED(hr)) return hr;
        g_pso_lib->Store(h, pso.Get());
    }
    *out = pso.Detach();
    return S_OK;
}

namespace {

// F3 captures only with diag::CaptureDir set
bool CaptureOn() {
    if (diag::CaptureDir().empty()) LOG_FIRST(1, "capture: set XBE_CAPTURE_DIR");
    return !diag::CaptureDir().empty();
}

const char* kBlitHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; float4 opts2; };
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
float4 psmain(O i) : SV_Target {
    float4 c = 0;
    int n = max((int)opts.z, 1);
    float2 px = fwidth(i.uv);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float2 uv = i.uv + px * ((float2(x, y) + 0.5) / n - 0.5);
            c += img.SampleLevel(ls, uv, 0);
        }
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
)";

// AMD FidelityFX Super Resolution 1 (MIT, ffx_fsr1.h), the FP32 path written for a pixel shader: easu upscales the
// frame to the output's size along its local edges (12 taps, deringed by the 4 nearest), rcas sharpens it, with the
// gamma lookup after (opts.x). easu: c0 to c3 are FsrEasuCon's; rcas: c0.x the sharpness as exp2(-stops), c0.zw the
// viewport's top left in the target
const char* kFsrHlsl = R"(
cbuffer F : register(b1) { float4 c0; float4 c1; float4 c2; float4 c3; float4 opts; };
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 grade(float3 c) {
    if (opts.x > 0) c = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return c;
}
void easuSet(inout float2 dir, inout float len, float w, float la, float lb, float lc, float ld, float le) {
    float dc = ld - lc, cb = lc - lb;
    float lenX = max(abs(dc), abs(cb));
    lenX = lenX > 0 ? 1.0 / lenX : 0;
    float dirX = ld - lb;
    dir.x += dirX * w;
    lenX = saturate(abs(dirX) * lenX);
    len += lenX * lenX * w;
    float ec = le - lc, ca = lc - la;
    float lenY = max(abs(ec), abs(ca));
    lenY = lenY > 0 ? 1.0 / lenY : 0;
    float dirY = le - la;
    dir.y += dirY * w;
    lenY = saturate(abs(dirY) * lenY);
    len += lenY * lenY * w;
}
void easuTap(inout float3 ac, inout float aw, float2 off, float2 dir, float2 len, float lob, float clp, float3 c) {
    float2 v = float2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x) * len;
    float d2 = min(dot(v, v), clp);
    float wb = 2.0 / 5.0 * d2 - 1, wa = lob * d2 - 1;
    wb *= wb;
    wa *= wa;
    wb = 25.0 / 16.0 * wb - (25.0 / 16.0 - 1.0);
    float w = wb * wa;
    ac += c * w;
    aw += w;
}
float4 easu(O i) : SV_Target {
    float2 pp = floor(i.p.xy) * c0.xy + c0.zw;
    float2 fp = floor(pp);
    pp -= fp;
    float2 p0 = fp * c1.xy + c1.zw, p1 = p0 + c2.xy, p2 = p0 + c2.zw, p3 = p0 + c3.xy;
    float4 bczzR = img.GatherRed(ls, p0), bczzG = img.GatherGreen(ls, p0), bczzB = img.GatherBlue(ls, p0);
    float4 ijfeR = img.GatherRed(ls, p1), ijfeG = img.GatherGreen(ls, p1), ijfeB = img.GatherBlue(ls, p1);
    float4 klhgR = img.GatherRed(ls, p2), klhgG = img.GatherGreen(ls, p2), klhgB = img.GatherBlue(ls, p2);
    float4 zzonR = img.GatherRed(ls, p3), zzonG = img.GatherGreen(ls, p3), zzonB = img.GatherBlue(ls, p3);
    float4 bczzL = bczzB * 0.5 + (bczzR * 0.5 + bczzG), ijfeL = ijfeB * 0.5 + (ijfeR * 0.5 + ijfeG);
    float4 klhgL = klhgB * 0.5 + (klhgR * 0.5 + klhgG), zzonL = zzonB * 0.5 + (zzonR * 0.5 + zzonG);
    float bL = bczzL.x, cL = bczzL.y, iL = ijfeL.x, jL = ijfeL.y, fL = ijfeL.z, eL = ijfeL.w;
    float kL = klhgL.x, lL = klhgL.y, hL = klhgL.z, gL = klhgL.w, oL = zzonL.z, nL = zzonL.w;
    float2 dir = 0;
    float len = 0;
    easuSet(dir, len, (1 - pp.x) * (1 - pp.y), bL, eL, fL, gL, jL);
    easuSet(dir, len, pp.x * (1 - pp.y), cL, fL, gL, hL, kL);
    easuSet(dir, len, (1 - pp.x) * pp.y, fL, iL, jL, kL, nL);
    easuSet(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);
    float dirR = dot(dir, dir);
    bool zro = dirR < 1.0 / 32768.0;
    dirR = zro ? 1 : rsqrt(dirR);
    dir.x = zro ? 1 : dir.x;
    dir *= dirR;
    len = len * 0.5;
    len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    float2 len2 = float2(1 + (stretch - 1) * len, 1 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;
    float3 f = float3(ijfeR.z, ijfeG.z, ijfeB.z), g = float3(klhgR.w, klhgG.w, klhgB.w);
    float3 j = float3(ijfeR.y, ijfeG.y, ijfeB.y), k = float3(klhgR.x, klhgG.x, klhgB.x);
    float3 mn = min(min(f, g), min(j, k)), mx = max(max(f, g), max(j, k));
    float3 ac = 0;
    float aw = 0;
    easuTap(ac, aw, float2(0, -1) - pp, dir, len2, lob, clp, float3(bczzR.x, bczzG.x, bczzB.x));
    easuTap(ac, aw, float2(1, -1) - pp, dir, len2, lob, clp, float3(bczzR.y, bczzG.y, bczzB.y));
    easuTap(ac, aw, float2(-1, 1) - pp, dir, len2, lob, clp, float3(ijfeR.x, ijfeG.x, ijfeB.x));
    easuTap(ac, aw, float2(0, 1) - pp, dir, len2, lob, clp, j);
    easuTap(ac, aw, float2(0, 0) - pp, dir, len2, lob, clp, f);
    easuTap(ac, aw, float2(-1, 0) - pp, dir, len2, lob, clp, float3(ijfeR.w, ijfeG.w, ijfeB.w));
    easuTap(ac, aw, float2(1, 1) - pp, dir, len2, lob, clp, k);
    easuTap(ac, aw, float2(2, 1) - pp, dir, len2, lob, clp, float3(klhgR.y, klhgG.y, klhgB.y));
    easuTap(ac, aw, float2(2, 0) - pp, dir, len2, lob, clp, float3(klhgR.z, klhgG.z, klhgB.z));
    easuTap(ac, aw, float2(1, 0) - pp, dir, len2, lob, clp, g);
    easuTap(ac, aw, float2(1, 2) - pp, dir, len2, lob, clp, float3(zzonR.z, zzonG.z, zzonB.z));
    easuTap(ac, aw, float2(0, 2) - pp, dir, len2, lob, clp, float3(zzonR.w, zzonG.w, zzonB.w));
    return float4(min(mx, max(mn, ac / aw)), 1);
}
float3 load(int2 p, int2 size) { return img.Load(int3(clamp(p, int2(0, 0), size - 1), 0)).rgb; }
float4 rcas(O i) : SV_Target {
    int2 size;
    img.GetDimensions(size.x, size.y);
    int2 sp = int2(floor(i.p.xy - c0.zw));
    float3 b = load(sp + int2(0, -1), size), d = load(sp + int2(-1, 0), size), e = load(sp, size);
    float3 f = load(sp + int2(1, 0), size), h = load(sp + int2(0, 1), size);
    float bL = b.b * 0.5 + (b.r * 0.5 + b.g), dL = d.b * 0.5 + (d.r * 0.5 + d.g), eL = e.b * 0.5 + (e.r * 0.5 + e.g);
    float fL = f.b * 0.5 + (f.r * 0.5 + f.g), hL = h.b * 0.5 + (h.r * 0.5 + h.g);
    // noise: a lone pixel unlike its ring is sharpened half as much
    float nz = 0.25 * (bL + dL + fL + hL) - eL;
    float range = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);
    nz = saturate(abs(nz) / max(range, 1.0 / 65536.0));
    nz = -0.5 * nz + 1;
    float3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
    float3 hitMin = min(mn4, e) / (4 * mx4 + 1.0 / 65536.0);
    float3 hitMax = (1 - max(mx4, e)) / min(4 * mn4 - 4, -1.0 / 65536.0);
    float3 lobeC = max(-hitMin, hitMax);
    float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeC.r, max(lobeC.g, lobeC.b)), 0)) * c0.x;
    lobe *= nz;
    float3 c = (lobe * (b + d + f + h) + e) / (4 * lobe + 1);
    return float4(grade(saturate(c)), 1);
}
)";

// Depth is reversed in a 32 bit float buffer: 1 at the near clip, 0 at the far one, where a float keeps its finest
// steps; a 24 bit buffer storing z / w lost the steps that told distant surfaces apart
constexpr DXGI_FORMAT kDepthTypeless = DXGI_FORMAT_R32G8X24_TYPELESS;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
constexpr DXGI_FORMAT kDepthRead = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
constexpr float kDepthFar = 0;

const char* kDepthHlsl = R"(
Texture2D<float> img : register(t0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth { return img.SampleLevel(ps, i.uv, 0); }
)";

// HDR10 output: inverse SDR tone mapping of the game frame, then a paper-white-only overlay, Rec. 709 to Rec. 2020 and PQ.
// h0: paper white, peak, highlight strength, linear knee. h1.x: a separate premultiplied sRGB overlay is present.
const char* kHdrHlsl = R"(
cbuffer H : register(b1) { float4 h0; float4 h1; };
Texture2D<float4> img : register(t0);
Texture2D<float4> overlay : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float LinearChannel(float c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 Linear(float3 c) { return float3(LinearChannel(c.r), LinearChannel(c.g), LinearChannel(c.b)); }
float3 Pq(float3 n) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 p = pow(saturate(n), m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}
float4 psmain(float4 pos : SV_Position) : SV_Target {
    float3 l = Linear(saturate(img.Load(int3(pos.xy, 0)).rgb));
    float m = max(l.r, max(l.g, l.b));
    float paper = h0.x, peak = max(h0.y, h0.x), knee = h0.w;
    // Keep SDR midtones at paper-white scaling; expand only the upper range.
    // At 0% a white pixel is paper white; at 100% it reaches the selected peak.
    float t = saturate((m - knee) / (1.0 - knee));
    float extra = (peak - paper) * h0.z * t * t * t;
    float3 nits = l * (paper + extra / max(m, 1e-6));
    if (h1.x > 0.5) {
        // ImGui blends into a transparent UNORM target: stored RGB is premultiplied.
        // Decode straight sRGB, composite in linear light, and never boost UI whites.
        float4 ui = overlay.Load(int3(pos.xy, 0));
        float alpha = saturate(ui.a);
        float3 uiNits = Linear(saturate(ui.rgb / max(alpha, 1e-6))) * paper;
        nits = lerp(nits, uiNits, alpha);
    }
    const float3x3 to2020 = {0.6274040, 0.3292820, 0.0433136,
                             0.0690970, 0.9195400, 0.0113612,
                             0.0163916, 0.0880132, 0.8955950};
    return float4(Pq(mul(to2020, nits) / 10000.0), 1);
}
)";

// the temporal upscalers' inputs (gpu/upscaler.h): the depth as R32_FLOAT, and the camera's motion: each pixel's place
// last frame from its depth, in render pixels (last frame's place minus this one's). m0 to m3 map this frame's clip
// space to last frame's (rows acting on column vectors); j.xy is the frame's jitter in clip units, j.zw the size
const char* kUpscaleHlsl = R"(
cbuffer U : register(b1) { float4 m0; float4 m1; float4 m2; float4 m3; float4 j; };
Texture2D<float> depth : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float psdepth(float4 pos : SV_Position) : SV_Target { return depth.Load(int3(pos.xy, 0)); }
float2 psmotion(float4 pos : SV_Position) : SV_Target {
    float d = depth.Load(int3(pos.xy, 0));
    // the pixel's centre, less the jitter the world was drawn with
    float2 ndc = float2(pos.x / j.z * 2 - 1, 1 - pos.y / j.w * 2) - j.xy;
    float4 c = float4(ndc, d, 1);  // to_prev maps reversed clip depth directly
    float4 q = float4(dot(m0, c), dot(m1, c), dot(m2, c), dot(m3, c));
    float2 prev = q.w > 1e-6 ? q.xy / q.w : ndc;
    float2 mv = prev - ndc;
    return float2(mv.x * 0.5 * j.z, -mv.y * 0.5 * j.w);
}
)";

// the game's effects as lights (FxApply): each pixel of the world lit by the frame's fire, explosions, tracers and
// flashes, from its depth: its place, and its facing from its neighbours. t0 the frame's colour, t1 its depth, t2 the
// lights (texel 2i: place, reach; 2i + 1: colour). m0 to m3 inverse(View x Projection), e.xyz the eye, e.w the count,
// z.xy 1 / size, z.z strength, z.w the halos' strength (light scattered by the air toward the eye: fog, night)
// RT defined: each light's ray to the surface is tested against the ray traced scene (t3), so a light behind a
// mountain, a rock or a plane does not reach through it. Without: no light on the side of a surface facing away
const char* kFxLightHlsl = R"(
cbuffer F : register(b1) { float4 m0; float4 m1; float4 m2; float4 m3; float4 e; float4 z; float4 mz; float4 clipRows[4]; };
Texture2D<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> lights : register(t2);
// the material maps' target (mz.x 1): the bumped normal (octahedral), roughness and metallic of each pixel a material
// mapped draw wrote, its depth to tell it from what was drawn over it later
Texture2D<uint4> mats : register(t4);
float3 unoct(uint q) {
    float2 o = float2(q & 0xFFFF, q >> 16) / 65535.0 * 2 - 1;
    float3 d = float3(o.x, 1 - abs(o.x) - abs(o.y), o.y);
    if (d.y < 0) d.xz = (1 - abs(d.zx)) * float2(d.x >= 0 ? 1 : -1, d.z >= 0 ? 1 : -1);
    return normalize(d);
}
#ifdef RT
RaytracingAccelerationStructure world : register(t3);
bool Hidden(float3 from, float3 to) {
    float3 d = to - from;
    float len = length(d);
    // (a broken place traced as a ray can run on until Windows removes the device)
    if (any(!isfinite(from)) || any(!isfinite(to)) || !(len < 1e5)) return false;
    // Leave a small gap at an embedded source without skipping a whole wall.
    float reach = len - clamp(len*.025,.12,1.25);
    if (reach <= .035) return false;
    RayDesc r;
    r.Origin = from;
    r.Direction = d / len;
    r.TMin = 0.0;
    r.TMax = reach;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_CULL_NON_OPAQUE> q;
    q.TraceRayInline(world, 0, 0x01, r);
    q.Proceed();
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}
#else
// Short screen-space contact shadows. Limit the depth gap so a distant
// foreground silhouette cannot shadow an unrelated part of the hangar.
float ContactVisibility(float3 surface, float3 light, float dist) {
    float4 end = float4(light,1);
    float3 projected = float3(dot(clipRows[0],end),dot(clipRows[1],end),dot(clipRows[3],end));
    float4 start = float4(surface,1);
    float3 origin = float3(dot(clipRows[0],start),dot(clipRows[1],start),dot(clipRows[3],start));
    float block = 0;
    [unroll] for (int j=1;j<=4;++j) {
        float3 a=lerp(origin,projected,j*.19);
        if (a.z<=.05) continue;
        float2 uv=a.xy/a.z*float2(.5,-.5)+.5;
        if (any(uv<=0) || any(uv>=1)) continue;
        int2 texel=int2(uv/z.xy);
        float depthSample=depth.Load(int3(texel,0));
        if (depthSample<=0) continue;
        float2 xy=(texel+.5)*z.xy*float2(2,-2)+float2(-1,1);
        float gap=a.z-rcp(max(1e-7,dot(m3,float4(xy,depthSample,1))));
        float bias=.035+a.z*max(z.x,z.y)*1.4;
        float thickness=clamp(dist*.22,.6,6)+bias*2;
        block=max(block,smoothstep(bias,bias*2,gap)*(1-smoothstep(thickness,thickness*2,gap)));
    }
    return 1-.88*block;
}
#endif
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float3 WorldAt(float2 px, float dd) {
    float2 ndc = float2(px.x * z.x * 2 - 1, 1 - px.y * z.y * 2);
    float4 h = float4(ndc, dd, 1);  // inverse of the jittered, reversed projection
    float4 q = float4(dot(m0, h), dot(m1, h), dot(m2, h), dot(m3, h));
    return q.xyz / max(q.w, 1e-8);
}
// The surface's facing from its own neighbours: on each axis the side whose depth
// continues this surface. ddx/ddy mixed the 2x2 quad across silhouettes, which lit
// rock, hangar and hull edges as bright rims and faceted curved ground.
float3 SideStep(float2 px, float2 o, float3 p, float d) {
    float a = depth.Load(int3(px - o, 0)), b = depth.Load(int3(px + o, 0));
    float da = a > 0 ? abs(a - d) : 1e9, db = b > 0 ? abs(b - d) : 1e9;
    if (min(da, db) >= 1e9) return 0;
    return da < db ? p - WorldAt(px - o, a) : WorldAt(px + o, b) - p;
}
float4 psmain(float4 pos : SV_Position) : SV_Target {
    float4 c = scene.Load(int3(pos.xy, 0));
    float d = depth.Load(int3(pos.xy, 0));
    float3 p = WorldAt(pos.xy, d);
    float3 v = normalize(e.xyz - p);
    float3 face = d > 0 ? cross(SideStep(pos.xy, float2(0, 1), p, d), SideStep(pos.xy, float2(1, 0), p, d)) : 0;
    float3 n = dot(face,face)>1e-18 ? normalize(face) : v;
    if (dot(n, v) < 0) n = -n;
    // a material mapped surface: its bumped normal for the light it takes, its roughness for the highlight's size,
    // metal tinting the highlight by its colour and taking less light of its own
    float3 nm = n;
    float rough = 0, metal = 0;
    bool has_mat = false;
    if (mz.x > 0 && d > 0) {
        uint4 m = mats.Load(int3(pos.xy, 0));
        if (m.w == 1 && abs(asfloat(m.z) - d) <= max(d * 2e-3, 1e-7)) {
            has_mat = true;
            nm = unoct(m.x);
            if (dot(nm, v) < 0) nm = normalize(nm - v * dot(nm, v) * 1.01);
            rough = clamp((m.y & 0xFFFF) / 65535.0, 0.05, 1.0);
            metal = (m.y >> 16) / 65535.0;
        }
    }
    uint count = uint(e.w);
    float dist_eye = length(e.xyz - p);
    // halos: each light's glow in the air between the eye and the surface (or out to 4000 units over the sky): the
    // light a thin haze scatters toward the eye along the view ray, for a point light the closed form
    // (atan((L - b) / h) - atan(-b / h)) / h, b the light's place along the ray and h its distance from it
    float3 halo = 0;
    if (z.w > 0) {
        float3 rd = -v;
        float L = d <= 0 ? 4000.0 : dist_eye;
        for (uint i = 0; i < count; i++) {
            float4 lp = lights.Load(int3(2 * i, 0, 0));
            float4 lh = lights.Load(int3(2 * i + 1, 0, 0));
            float3 lc = lh.rgb * lh.a;  // a its glow in the air (less for a tracer)
            float3 dl = lp.xyz - e.xyz;
            float b = dot(dl, rd);
            float h = sqrt(max(dot(dl, dl) - b * b, 0.25));
            float sc = (atan((L - b) / h) - atan(-b / h)) / h;
            // a glow close around the flame, not a haze across the screen: its size from the light's reach held to
            // what a fire lights near it (an explosion's reach of hundreds had bloomed over the whole sky and the
            // smoke around it), falling off fast away from the light
            float size = min(lp.w, 120.0);
            halo += lc * sc * size * 0.004 * exp(-h / max(size * 0.18, 3.0));
        }
        halo *= z.w;
        halo /= 1 + max(halo.r, max(halo.g, halo.b));  // softly held under white: no blown out discs
    }
    if (d <= 0) {  // the sky: the halos alone
        float3 sl = pow(saturate(c.rgb), 2.2) + halo;
        return float4(pow(saturate(sl), 1.0 / 2.2), c.a);
    }
    float3 add = 0, adds = 0;
    for (uint i = 0; i < count; i++) {
        float4 lp = lights.Load(int3(2 * i, 0, 0));
        float4 lc = lights.Load(int3(2 * i + 1, 0, 0));
        float3 l = lp.xyz - p;
        float dist = length(l);
        if (dist >= lp.w) continue;
        l /= max(dist, 1e-3);
        if (dot(n, l) <= 0) continue;  // the surface faces away: no light through it
        float ndl = saturate(dot(nm, l));
        float x = dist / lp.w;
        float win = saturate(1 - x*x*x*x);
        // Inverse square from a small source (radius 12% of the reach), windowed
        // to zero at the reach: a bright pool near the flash that falls away,
        // not the near-flat disc the old 1/(1+42x^2) spread over everything.
        float att = win*win/(1+69*x*x);
        float geometry = smoothstep(0,.18,dot(n,l));
        att *= geometry;
        if (att*ndl < .0005) continue;
        float3 origin=p+n*clamp(.018+dist_eye*.0003,.02,.28);
#ifdef RT
        if (Hidden(origin, lp.xyz)) continue;
#else
        if (att*ndl>.008) att *= lerp(1,ContactVisibility(origin,lp.xyz,dist),smoothstep(.008,.04,att*ndl));
#endif
        float ndh = saturate(dot(nm, normalize(l + v)));
        if (has_mat) {
            // GGX, its size by the map's roughness; a dielectric's highlight a few percent, metal's whole
            float a = max(rough * rough, 0.012), a2 = a * a, dd = ndh * ndh * (a2 - 1) + 1;
            float spec = min(a2 / (3.14159 * dd * dd) * 0.25, 40.0) * lerp(0.04, 1.0, metal) * ndl;
            add += lc.rgb * att * ndl * (1 - 0.6 * metal);
            adds += lc.rgb * att * spec * mz.y;
        } else {
            // Unknown materials default to a rough dielectric. Sand, rock
            // and painted walls should not all carry a bright polished lobe.
            add += lc.rgb * att * ndl;
            adds += lc.rgb * att * ndl * (.035*pow(ndh,8)) * mz.y;
        }
    }
    float3 lin = pow(saturate(c.rgb), 2.2);
    // The frame already holds sun and sky light, not the surface's colour. Using
    // it as reflectance made a flash blow out sunlit sand while a lamp barely
    // touched a shaded hangar wall. Keep its hue and compress its brightness
    // toward the reflectance of real ground, rock and paint (about 5% to 50%).
    float luma = dot(lin, float3(0.2126, 0.7152, 0.0722));
    float refl = 0.62 * luma / (luma + 0.15);
    float3 albedo = max(saturate(lin / max(luma, 1e-4) * refl), 0.008);
    // at most about twice the surface's colour added, eased toward it: a strong light pushed every channel past
    // white, and a lit surface lost its texture to one flat colour
    float3 a = add * z.z;
    a = a * 2.0 / (2.0 + a);
    // a material's highlight: white on a dielectric, its own colour on metal
    float3 hs = adds * z.z;
    hs = hs * 2.0 / (2.0 + hs);
    float3 tint = lerp(float3(1, 1, 1), saturate(lin * 2.0 / max(max(lin.r, max(lin.g, lin.b)), 0.05) * 0.5), metal);
    float3 lit = lin + albedo * a + hs * tint + halo;
    // what still passes white is rolled off by its brightest channel, keeping the texture's contrast and hue
    // (from the unlit surface's own brightest channel or 0.8, whichever is higher: what no light reaches is kept)
    float m = max(lit.r, max(lit.g, lit.b)), k = max(0.8, max(lin.r, max(lin.g, lin.b)));
    float room = max(1.0 - k, 0.02);
    if (m > k) lit *= (k + room * (1 - exp(-(m - k) / room))) / m;
    return float4(pow(lit, 1.0 / 2.2), c.a);
}
)";
const std::string kFxLightRtHlsl = std::string("#define RT 1\n") + kFxLightHlsl;

// Each native edge owns its half of the picture; animated side strips never overlap/double-blend.
const char* kCinematicHlsl = R"(
cbuffer B : register(b1) { float4 rect; float4 sides; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * rect.xy;
    float y = rect.w > 0.5 ? uv.y : 1.0 - uv.y;
    // Half-screen ownership: no darker corners or overlap when the bars are translucent.
    bool top = rect.w > 0.5;
    if ((top ? uv.y >= 0.5 : uv.y < 0.5) ||
        (y >= rect.z && uv.x >= sides.x && uv.x <= 1.0-sides.x)) discard;
    return float4(0,0,0,1);
}
)";

// A single pixel decides whether the final image has gone dark compared
// with the live scene. No CPU readback or wait on the presentation queue.
const char* kExitHlsl = R"(
cbuffer B : register(b1) { float4 box; float4 opts; };
Texture2D picture : register(t0);
Texture2D reference : register(t1);
Texture2D ramp : register(t2);
SamplerState ls : register(s0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    return float4(float2((id << 1) & 2, id & 2) * float2(2,-2) + float2(-1,1),0,1);
}
float4 measure(float4 pos : SV_Position) : SV_Target {
    float dark = 0, lit = 0;
    [loop] for (uint i=0; i<96; ++i) {
        float2 uv = 0.1 + 0.8 * (float2(i%12,i/12)+0.5) / float2(12,8);
        float3 a = picture.SampleLevel(ls,uv,0).rgb;
        if (opts.x > 0) {
            int3 index = int3(saturate(a)*255.0+0.5);
            a = float3(ramp.Load(int3(index.r,0,0)).r, ramp.Load(int3(index.g,0,0)).g,
                       ramp.Load(int3(index.b,0,0)).b);
        }
        float3 b = reference.SampleLevel(ls,uv,0).rgb;
        dark += max(a.r,max(a.g,a.b)) < 0.045 ? 1 : 0;
        lit += max(b.r,max(b.g,b.b)) > 0.085 ? 1 : 0;
    }
    // Separate tests: the final picture and its own pre-HUD world may
    // both be blank during the cinematic-to-gameplay handoff.
    return float4(dark >= 88 ? 1 : 0, lit >= 30 ? 1 : 0, 0, 1);
}
float4 remember(float4 pos : SV_Position) : SV_Target {
    // Preserve the last usable scene across a clear. Alpha marks valid history.
    if (reference.Load(int3(0,0,0)).g < 0.5) discard;
    return float4(picture.SampleLevel(ls,pos.xy*opts.zw,0).rgb,1);
}
float4 restore(float4 pos : SV_Position) : SV_Target {
    float2 flags = reference.Load(int3(0,0,0)).rg;
    if (flags.r < 0.5) discard;
    float2 uv = (pos.xy-box.xy)*box.zw;
    if (any(uv<0) || any(uv>1)) discard;
    if (flags.g < 0.5) {
        if (opts.y < 0.5) discard;
        // t2 is the previous scene in this pass, the LUT in measure.
        float4 prior = ramp.SampleLevel(ls,uv,0);
        if (prior.a < 0.5) discard;
        return prior;
    }
    return float4(picture.SampleLevel(ls,uv,0).rgb,1);
}
)";

const char* kClearHlsl = R"(
cbuffer B : register(b1) { float4 colour; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain() : SV_Target { return colour; }
)";

float Bits(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

void Color(uint32_t argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.0f;
    o[1] = ((argb >> 8) & 255) / 255.0f;
    o[2] = (argb & 255) / 255.0f;
    o[3] = (argb >> 24) / 255.0f;
}

// D3DBLEND, the console uses GL values
constexpr uint32_t kBlendDestColor = 0x306;  // D3DBLEND_DESTCOLOR

D3D12_BLEND Blend(uint32_t v, bool alpha) {
    switch (v) {
        case 0: return D3D12_BLEND_ZERO;
        case 1: return D3D12_BLEND_ONE;
        case 0x300: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case 0x301: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        case 0x302: return D3D12_BLEND_SRC_ALPHA;
        case 0x303: return D3D12_BLEND_INV_SRC_ALPHA;
        case 0x304: return D3D12_BLEND_DEST_ALPHA;
        case 0x305: return D3D12_BLEND_INV_DEST_ALPHA;
        case kBlendDestColor: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case 0x307: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case 0x308: return D3D12_BLEND_SRC_ALPHA_SAT;
        case 0x8001: case 0x8003: return D3D12_BLEND_BLEND_FACTOR;
        case 0x8002: case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
        default: return D3D12_BLEND_ONE;
    }
}

// D3DBLENDOP, GL values
D3D12_BLEND_OP BlendOp(uint32_t v) {
    switch (v) {
        case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
        case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
        case 0x8007: return D3D12_BLEND_OP_MIN;
        case 0x8008: return D3D12_BLEND_OP_MAX;
        default: return D3D12_BLEND_OP_ADD;
    }
}

// D3DCMP_NEVER 0x200 to D3DCMP_ALWAYS 0x207, D3D12's order from 1
D3D12_COMPARISON_FUNC Cmp(uint32_t v) {
    uint32_t n = v >= 0x200 && v <= 0x207 ? v - 0x200 : 7;
    return D3D12_COMPARISON_FUNC(n + 1);
}

// D3DSTENCILOP, GL values
D3D12_STENCIL_OP StencilOp(uint32_t v) {
    switch (v) {
        case 0: return D3D12_STENCIL_OP_ZERO;
        case 0x1E01: return D3D12_STENCIL_OP_REPLACE;
        case 0x1E02: return D3D12_STENCIL_OP_INCR_SAT;
        case 0x1E03: return D3D12_STENCIL_OP_DECR_SAT;
        case 0x150A: return D3D12_STENCIL_OP_INVERT;
        case 0x8507: return D3D12_STENCIL_OP_INCR;
        case 0x8508: return D3D12_STENCIL_OP_DECR;
        default: return D3D12_STENCIL_OP_KEEP;
    }
}

// D3DTADDRESS: 1 wrap, 2 mirror, 3 clamp, 4 border, 5 clamp to edge
D3D12_TEXTURE_ADDRESS_MODE Address(uint32_t v) {
    switch (v) {
        case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    }
}

DXGI_FORMAT HostFormat(Host h) {
    switch (h) {
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        case Host::R32F: return DXGI_FORMAT_R32_FLOAT;
        default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

constexpr uint32_t kFmtD16 = 0x2C;     // D3DFMT_D16
constexpr uint32_t kFmtLinD16 = 0x30;  // D3DFMT_LIN_D16

// TexInfo::shadow of a depth texture
uint8_t ShadowDepthKind(uint32_t format) { return format == kFmtD16 || format == kFmtLinD16 ? 2 : 1; }

// bytes per row of a 32 bit surface in guest memory, rounded to 64
uint32_t GuestPitch(uint32_t width) { return (width * 4 + 63) & ~63u; }

// rows of a texture upload start D3D12_TEXTURE_DATA_PITCH_ALIGNMENT apart
uint32_t UploadPitch(uint32_t row_bytes) { return (row_bytes + 255) & ~255u; }

D3D12_RESOURCE_DESC BufferDesc(uint64_t bytes) {
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return bd;
}

// one level, one sample: callers set Flags where they differ
D3D12_RESOURCE_DESC Texture2DDesc(DXGI_FORMAT fmt, uint64_t w, uint32_t h) {
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    return td;
}

// MemSig hashes a surface up to kSigWholeMax bytes whole, a bigger one as evenly spaced samples
constexpr uint32_t kSigWholeMax = 65536;
constexpr uint32_t kSigSamples = 64;
constexpr uint32_t kSigSampleBytes = 64;

uint64_t MemSig(uint32_t data, uint32_t total) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(data));
    uint64_t sig = Hash(&total, sizeof(total));
    g_perf.sigs++;
    g_perf.sig_bytes += total <= kSigWholeMax ? total : kSigSamples * kSigSampleBytes;
    if (total <= kSigWholeMax) return Hash(p, total, sig);
    for (uint32_t i = 0; i < kSigSamples; i++) {
        const uint8_t* sample = p + uint64_t(total - kSigSampleBytes) * i / (kSigSamples - 1);
        sig = Hash(sample, kSigSampleBytes, sig);
    }
    return sig;
}

// MemSig samples a big surface and misses small writes (XFONT text): after a Sync every byte is compared
bool Changed(const Target& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4;
    uint32_t pitch = GuestPitch(t.gw);
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    }
    return false;
}

// a lock alone proves nothing, reads lock too: only changed bytes mean the CPU wrote it
bool LatchCpuWrite(Target& t) {
    uint64_t e = DirtyEpoch(t.data);
    if (e <= t.epoch) return false;
    t.epoch = e;
    uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) return false;
    t.sig = sig;
    return true;
}

struct Tex {
    ComPtr<ID3D12Resource> res;
    TextureDesc d;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t levels = 1;
    uint64_t sig = 0;
    uint64_t frame = 0;
    uint64_t epoch = 0;  // the lock epoch at the last change check
    uint64_t diag_hash = 0;  // XBE_LOG: the whole bytes at the frame's last bind, to report a refill without a lock
    bool diag_told = false;
    uint64_t palette = 0;  // hash of the colours a P8 texture was decoded with
    uint8_t flags = 0;  // Extension::Decoded's
    int8_t cutout = -1;  // level 0 has texels an alpha test cuts (alpha below one half): 1, none: 0, unknown: -1
    std::shared_ptr<const CutoutMask> mask;  // with cutout 1: level 0's alpha, for the ray traced shadows
    bool has_mean = false;  // small textures: level 0's mean colour, display values (an effect's light)
    float mean[3] = {};
    // small textures: level 0's background, the brightness (largest channel) and alpha a few percent of its texels
    // stay under: a particle card's floor, taken out by the 3D particles (PixelKey::volume) so no rectangle shows
    float floor_rgb = 0, floor_a = 0;
    // its alpha a shape (nearly all texels clear or solid, as a HUD's glyphs, frames and symbols): the high quality
    // HUD redraws its outline sharp at the screen's resolution (hudSharp)
    bool hud_shape = false;
    // a particle's picture summed up for its 3D replacement (PixelKey::volume): the share of texels covered, their
    // mean alpha, the colour of its bright part, its brightness near the top, and a ring (a shockwave: more at its
    // rim than its middle)
    float pt_cover = 1, pt_alpha = 1, pt_col[3] = {1, 1, 1}, pt_peak = 1;
    bool pt_ring = false;
    // what the effect is, from the game's own texture (ParticleKind): 0 unknown (judged by its picture), else the 3D
    // particle mode + 1; its material (objects) and whether it burns
    uint8_t pt_kind = 0, pt_sub = 0, pt_warm = 0;
    uint8_t pt_family = 0;  // its effect family (particle_effects.h Family), 0 unknown
    uint64_t pt_key = 0;  // its texture pack key (dumps\...\WxH_key_format), for the 3D particles' log by texture
    float floor_raw = 0;  // the background's brightness uncapped (a light's or a light shaft's grey card)
    bool foliage = false;   // cut out and green: leaves of a tree or bush (the foliage sway)
    const Tex* swap = nullptr;  // the texture pack's image drawn in its place
    uint64_t pack_key = 0;      // its pack image is still loading
    uint64_t mat_key = 0;       // its material map (texturedumper::MaterialKey) is still loading
    const Tex* mat = nullptr;   // the texture pack's material map for its bytes (PixelKey::material)
    uint32_t pack_gen = 0;      // texturedumper::Generation the key was taken at, 0 after new bytes
    uint32_t uploads = 0;       // uploads so far
    uint32_t ui_seen = ~0u;     // uploads when the AI menu pack's gathering last keyed the bytes
    uint64_t ui_key = 0;        // their key then, and presents_ when that key was first seen
    uint64_t ui_since = 0;
    bool gathered = false;      // those bytes were handed to texturedumper::DumpScreen
    bool cliff = false;
    bool terrain_base = false;
    uint8_t terrain_logged = 0xFF;  // the terrain base source last logged for this texture
    bool grass_material = false;
    HudMarker marker = kNoMarker;
    uint8_t art = 0;            // the high quality HUD's drawing of it (kHudArts), 0 none
    uint32_t cloud = 0;
    unsigned lightning = 0;
    bool propwash = false;      // the game's propwash rings (ripples.tga), replaced by gpu/spray.h's spray
    bool prop_disc = false;     // a spinning propeller's see-through disc (prop.tga and the like): drawn without depth
    bool shore = false;         // the game's shore water (SH_Shore2, SH_waterRampNarrow[_drk]), replaced by the sea
    bool shore_foam = false;    // of those SH_Shore2, the surf's foam
};

struct PsoKey {
    uint64_t vs;
    uint64_t ps;
    uint32_t regs;
    uint32_t topo;
    uint32_t has_rt;
    uint32_t has_ds;
    uint32_t elements[16];  // per register: DXGI format, buffer << 8, offset << 16
    uint32_t blend;
    uint32_t src;
    uint32_t dst;
    uint32_t op;
    uint32_t wmask;
    uint32_t zen;
    uint32_t zwrite;
    uint32_t zfunc;
    uint32_t sten;
    uint32_t sfunc;
    uint32_t smask;
    uint32_t swmask;
    uint32_t sfail;
    uint32_t szfail;
    uint32_t spass;
    uint32_t cull;
    uint32_t ccw;
    uint32_t fill;
    int32_t zbias;
    float zslope;
    uint32_t rtfmt;
    uint32_t sprite;  // DrawShaders::sprite
    uint32_t env;     // PixelKey::env set: a second target, EnvReflect::kInfoFormat
    uint32_t layer;   // drawn into the propeller layer (PropLayer): its alpha the coverage, written whole
    uint32_t haze;    // coverage and depth of alpha-blended particles
    uint32_t mat;     // PixelKey::material with kMaterialOut: a second target, kMaterialFormat
    uint32_t grass;   // PixelKey::grass_out: the tall grass mask at target 1 or 2 (gpu/grass_blades.h)
};

// Include the fixed pipeline state version in both the warmup and live cache keys.
// Older libraries used different blend descriptors for the auxiliary targets.
static uint64_t DrawPipelineHash(const PsoKey& k) {
    return Hash(&k, sizeof(k), 0x914a78568fc97652ull);
}

// Blit's settings past the source and its rectangle
struct BlitOptions {
    bool gamma = false;       // through the gamma lookup
    bool alpha = false;       // the source's alpha, else 1
    uint32_t taps = 1;        // n x n box filter per pixel
    float mul = 1;            // colour scale
    DXGI_FORMAT rtv = kBgra;  // the target's format
    bool over = false;        // premultiplied over the target, which keeps its alpha
};

// Shrink's settings past the source and the size
struct ShrinkOptions {
    uint32_t taps = 1;
    // into: a copy from an earlier call to draw over again, in state into_state
    ID3D12Resource* into = nullptr;
    D3D12_RESOURCE_STATES into_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    float mul = 1;
};

// a draw's four texture stages: BindStageTexturesAndTargets fills them, the constants, views and samplers read them
struct DrawTextures {
    TexInfo info[4];
    D3D12_SHADER_RESOURCE_VIEW_DESC sv[4];
    ID3D12Resource* res[4];
    bool rt[4] = {};            // stage samples a render target
    float alpha_lod[4] = {};  // extra mip levels retained by Draw distance
    uint32_t text_stages = 0;
    int8_t cutout[4] = {-1, -1, -1, -1};  // Tex::cutout of the stage's texture
    const std::shared_ptr<const CutoutMask>* mask[4] = {};  // Tex::mask of the stage's texture
    float k[4] = {1, 1, 1, 1};  // Extension::Sample's k
    float wide[4] = {};         // host texels per console texel of a target read into a smaller one, 0 otherwise
    bool ground[4] = {};
    bool cliff[4] = {};
    bool terrain_base = false;
    bool cliff_surface = false;  // RSM terrain or the native Sea Haven cliff material
    unsigned lightning = 0;
    uint32_t cloud[4] = {};
    bool propwash[4] = {};      // Tex::propwash of the stage's texture
    bool prop_disc[4] = {};     // Tex::prop_disc of the stage's texture
    bool shore[4] = {};         // Tex::shore of the stage's texture
    bool shore_foam[4] = {};    // Tex::shore_foam of the stage's texture
    bool game_shadow[4] = {};   // the stage samples the game's shadow map, which the RT shadows replace
    bool movie[4] = {};         // the stage samples the playing movie's frame (gpu/movies.h)
    bool foliage[4] = {};       // Tex::foliage of the stage's texture
    unsigned foliage_profile = 0;  // leaf UV region of a verified vegetation mesh
    const Tex* mat[4] = {};     // Tex::mat of the stage's texture
};

// what the last draw set on the command list, so the next one sets only what differs; anything else that sets them
// clears it
struct DrawBinds {
    ID3D12PipelineState* pso = nullptr;
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool rasterizer = false;  // viewport and scissor hold
    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    bool output = false;  // blend and stencil hold
    float blend[4] = {};
    uint32_t stencil = 0;
    D3D12_GPU_VIRTUAL_ADDRESS vsc = 0;  // root constant buffers
    D3D12_GPU_VIRTUAL_ADDRESS dc = 0;
    uint32_t views = UINT32_MAX;  // root descriptor table slots
    uint32_t samplers = UINT32_MAX;
};

// the last targets EnsureTarget and FindTarget marked used, so target_used_ is written once a frame each
struct UsedTarget {
    uint32_t data = 0;
    uint64_t frame = UINT64_MAX;
};

// a draw's shaders: what they are made from, their cache keys, the hashes Compile returned and the compiled blobs
struct DrawShaders {
    bool prog = false;  // a vertex program, else the fixed function pipeline
    bool quad = false;
    bool fixed_transform = false;  // fixed function on untransformed vertices: the shader reads matrices and lights
    bool sprite = false;           // a program's points drawn as point sprites (SpriteHlsl)
    FixedKey fk;
    uint64_t vkey = 0;
    uint64_t vh = 0;
    uint64_t pkey = 0;
    uint64_t ph = 0;
    ID3DBlob* vs_code = nullptr;
    ID3DBlob* ps_code = nullptr;
};

// the render target's console size in pixels, or the depth buffer's without one
struct GuestExtent {
    uint32_t w;
    uint32_t h;
};

// diag::Census: one frame's draws by kind, for the scene a ray tracer would build. A world draw is fixed function
// (World, View, Projection in State::transforms) or a vertex program (positions only after the program has run)
struct Census {
    struct Kind {
        uint32_t draws = 0;
        uint64_t prims = 0;  // vertices or indices drawn
    };
    Kind pre2d, fixed, prog, points, offscreen, nodepth;
    uint32_t fixed_world_identity = 0;  // fixed function draws whose World is the identity: baked in world space
    std::unordered_map<uint64_t, Kind> programs;          // vertex programs by hash
    struct Extent {
        float lo[3] = {3e38f, 3e38f, 3e38f}, hi[3] = {-3e38f, -3e38f, -3e38f};
        uint32_t draws = 0;
    };
    std::unordered_map<uint64_t, Extent> extents;  // world space bounds of a sample of each program's vertices
    std::unordered_map<uint64_t, Kind> targets;           // by width << 32 | height (console size)
    std::unordered_set<uint32_t> textures;                // distinct stage 0 textures (guest objects)
    // the title's register layout for its programs: c0-c3 World x View x Projection, c14-c17 World, c18 the eye.
    // View x Projection = c0-c3 x inverse(c14-c17) must be one matrix for all draws to the main target
    float vp[16] = {};
    bool have_vp = false;
    uint32_t vp_same = 0, vp_differ = 0, eye_on = 0;
    std::unordered_map<uint64_t, uint32_t> vp_differ_programs;
    uint32_t rt_replaced = 0;                             // draws of g_rt_replaced_programs skipped
    std::vector<std::string> order;                       // the frame's first draws in order
    uint32_t rt_reject[9] = {};                           // RtCollect: why world-ish draws were left out
    std::unordered_map<uint64_t, uint32_t> clears;        // by target console size, as targets
    void Add(Kind& k, uint32_t n) { k.draws++; k.prims += n; }
};

bool Invert4(const float* m, float* out);  // a general 4x4 inverse, row major (below)

class D3D12Backend final : public Backend, public Context {
public:
    bool Init(uint32_t width, uint32_t height) override;
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override;
    bool PreviewShaders() const override {
        return dxc_ && opening_frames_ < kPreviewFrames && app::Get().async_shaders;
    }
    void PreviewDraw(const State& s, uint32_t prim, uint32_t count) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points,
              float src_kx, float src_ky) override;
    void Present(const Surface& front) override;
    void WaitGpuFrame(uint64_t n) override;
    void Sync(uint32_t data, uint32_t size) override;
    void SyncLate(uint32_t data) override;
    bool DeliverLate(uint32_t data) override;
    void RecordLate(uint32_t data) override;
    void Flush() override;
    void HudProjection(float x, float y) override;
    void GlowMark(uint32_t mode, const float* l) override {
        GlowFlush();  // a glow whose sprite was not drawn keeps the colour it was given
        if (mode == 2) {
            glow_drawing_ = false;
            return;
        }
        glow_drawing_ = mode == 1;
        glow_next_ = mode == 3;
        glow_size_ = l ? l[6] : 0.0f;
        if (l && l[7] >= 2.0f) {
            glow_pending_ = GlowLight{};
            for (int c = 0; c < 3; c++) glow_pending_.pos[c] = l[c], glow_pending_.col[c] = l[3 + c];
            glow_pending_.size = l[6];
            glow_pending_.kind = uint8_t(l[7] - 2.0f + 0.5f);
            glow_pending_have_ = true;
        }
    }
    void SetGamma(const uint8_t* ramp) override;
    void ClearReport() override { counted_.clear(); }
    // done once the list being recorded, the next fence value, has run
    void GetReport(uint32_t report) override { reports_.push_back({report, counted_, fence_value_ + 1}); }

    ID3D12Device* Device() override { return dev_.Get(); }
    ID3D12GraphicsCommandList* List() override { return cl_.Get(); }
    void Release(ComPtr<ID3D12Resource> r) override { CurrentFrame().garbage.push_back(std::move(r)); }
    D3D12_CPU_DESCRIPTOR_HANDLE View(const Target& t) override { return Cpu(rtv_heap_.Get(), t.view, rtv_inc_); }
    void Unbind() override { bound_rt_ = bound_ds_ = nullptr; }
    void Capture(Target& t, const char* tag, float mul) override;
    float Scale() const override { return scale_; }
    void GuestSize(uint32_t& w, uint32_t& h) const override {
        w = guest_w_;
        h = guest_h_;
    }
    uint64_t Presents() const override { return presents_; }
    const DeviceCaps& Caps() const override { return caps_; }

private:
    struct MeshUpload { D3D12_VERTEX_BUFFER_VIEW vb; D3D12_INDEX_BUFFER_VIEW ib; };
    static constexpr uint64_t kMeshPageBytes = 8ull << 20;
    // Grow on demand within the local memory budget. One page is 8 MiB.
    size_t MeshPageLimit() const {
        if (!stats_vram_budget_) return 16;
        return std::clamp<size_t>(stats_vram_budget_ / 32 / kMeshPageBytes, 16, 48);
    }
    // Only admit an immutable upload after seeing it on another frame.
    // Animated channels can otherwise fill a shared page with dead versions.
    struct MeshCandidate { uint64_t id = 0, present = 0; };
    std::array<MeshCandidate, 16384> mesh_candidates_{};
    struct MeshPage {
        ComPtr<ID3D12Resource> resource;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
        uint64_t used = 0, last = 0;
    };
    struct CachedMesh { MeshUpload views; size_t page; };
    std::vector<MeshPage> mesh_pages_;
    std::unordered_map<uint64_t, CachedMesh> gpu_meshes_;
    uint32_t mesh_gpu_hits_ = 0, mesh_gpu_misses_ = 0;
    bool PersistentMesh(const Assembled& a, MeshUpload& out);
    void SweepMeshes();
    struct Frame {
        std::unordered_map<uint64_t, MeshUpload> mesh_uploads;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12Resource> upload;
        uint8_t* map = nullptr;
        uint64_t used = 0;
        uint64_t fence = 0;
        std::vector<ComPtr<ID3D12Resource>> garbage;
        uint32_t srv = 0;
    };
    struct Alloc {
        ID3D12Resource* res;
        uint64_t off;
        uint8_t* cpu;
        D3D12_GPU_VIRTUAL_ADDRESS gpu;
    };

    Alloc Upload(uint64_t size, uint64_t align = 256);
    Frame& CurrentFrame() { return frames_[frame_ % kFrames]; }
    uint32_t AllocSrvSlots(uint32_t n);
    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(ID3D12DescriptorHeap* h, uint32_t i, uint32_t inc) {
        auto c = h->GetCPUDescriptorHandleForHeapStart();
        c.ptr += size_t(i) * inc;
        return c;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE Gpu(ID3D12DescriptorHeap* h, uint32_t i, uint32_t inc) {
        auto g = h->GetGPUDescriptorHandleForHeapStart();
        g.ptr += uint64_t(i) * inc;
        return g;
    }
    void Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) override;
    void Begin();
    void Submit(bool wait);
    void WaitFence(uint64_t value);
    uint64_t CompletedFence() {
        const auto done = fence_->GetCompletedValue();
        if (done == UINT64_MAX) fault::Stop(dev_.Get(), DXGI_ERROR_DEVICE_REMOVED, "fence completion");
        return done;
    }
    void SetFullViewport(uint32_t w, uint32_t h);
    void SetBlitTarget(D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h);
    void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha, uint32_t taps = 1,
              float mul = 1, DXGI_FORMAT rtv = kBgra) override {
        Blit(src, fmt, uvrect, BlitOptions{.gamma = gamma, .alpha = alpha, .taps = taps, .mul = mul, .rtv = rtv});
    }
    void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], const BlitOptions& o);
    uint32_t EnsureBlitSamplers();
    void DrawFullScreen(ID3D12PipelineState* pso, D3D12_GPU_VIRTUAL_ADDRESS cb, uint32_t srv_slot,
                        std::optional<uint32_t> sampler_slot = {});
    ID3D12Resource* Feedback(Target& t) override;
    void Resolve(Target& t) {
        if (t.range != 1 && ext_) ext_->Resolve(*this, t);
    }
    // Pass, then its step
    void Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w,
              uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3], const float p[8],
              float blend) override;
    bool PassN(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w,
               uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3], const float* p, uint32_t np,
               float blend, D3D12_GPU_VIRTUAL_ADDRESS tlas = 0);  // Pass with up to 64 constants; tlas: t3, SM 6.5
    ID3D12PipelineState* EnsurePassPipeline(const char* hlsl, const char* entry, DXGI_FORMAT rtv, float blend,
                                            const char* ps_model = "ps_5_0");
    // Draw, in call order, each callee right after its caller
    bool DepthCopy(const State& s);
    ID3D12PipelineState* EnsureDepthCopyPipeline();
    void DrawDepthCopy(Target& src, Target& dst, ID3D12PipelineState* pso);
    bool AssembleDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices,
                      Assembled& a);
    bool BindTargets(const State& s);
    void EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh, bool may_wait = false);
    bool BindStageTexturesAndTargets(const State& s, DrawTextures& stages);
    ID3D12Resource* BindTexture(const State& s, int stage, DrawTextures& stages);
    ID3D12Resource* BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, bool box,
                                      DrawTextures& stages);
    ID3D12Resource* BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                     DrawTextures& stages);
    bool CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key);
    void UploadTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p, const uint32_t* colours,
                       bool same);
    void UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px, uint32_t pitch);
    void LatchPackKey(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint32_t* colours);
    void LatchPackImage(Tex& tx, bool immediate);
    Tex* PackImage(uint64_t& key, bool immediate = false);
    void CreatePackTexture(Tex& r, const texturedumper::Image& img);
    const Tex* MovieFrame(const TextureDesc& d);
    void ReleasePackTextures();
    void EnsurePixelShader(const PixelKey& pk, DrawShaders& sh, bool may_wait = false);
    // a draw that may wait (an effect: blended over the frame, no depth written) gets its shader from the disk cache
    // or a worker: null until it is ready, and the draw is left out meanwhile (a puff of smoke a few frames late
    // rather than the whole game held while DXC compiles; that was the stutter when new effects first showed)
    ID3DBlob* CompileLater(uint64_t key, const std::string& src_or_empty, const std::function<std::string()>& make,
                           const char* profile, uint64_t& hash);
    // The library must outlive all async jobs that use it (reverse member destruction).
    PsoLibrary pso_lib_;  // pipelines from earlier runs (EnsurePipeline)
    using ShaderResult = std::shared_future<ComPtr<ID3DBlob>>;
    struct PendingShader {
        uint64_t hash = 0;
        ShaderResult job;
    };
    std::unordered_map<uint64_t, PendingShader> pending_shaders_;  // by the shader's key
    std::unordered_set<uint64_t> async_failed_;                    // keys whose worker compile failed: compiled here
    std::unordered_map<uint64_t, std::future<ComPtr<ID3D12PipelineState>>> pending_psos_;
    uint64_t async_shaders_ = 0, async_psos_ = 0;                  // this run, for the log
    // a frame's costs on the render thread, for the long frame log: shaders compiled here, pipelines made here,
    // texture pack bytes put on the GPU
    uint32_t frame_compiles_ = 0, frame_psos_ = 0;
    uint64_t frame_pack_bytes_ = 0;
    double frame_pack_ms_ = 0;  // this frame's time making the texture pack's images (LatchPackImage)
    double frame_setup_ms_ = 0;  // this frame's one-off set up (the upscaler made), for the hitch lines
    std::string frame_setup_what_;
    void NoteSetup(const char* what, double ms) {
        frame_setup_ms_ += ms;
        char b[96];
        std::snprintf(b, sizeof b, "%s%s %.0f ms", frame_setup_what_.empty() ? "" : ", ", what, ms);
        frame_setup_what_ += b;
    }
    // this frame's passes and their time on the render thread (inside "drawing" or the others), for the hitch lines:
    // which one a long frame went to (a pass inside another counts in both)
    struct FrameSpan {
        const char* name;
        double ms;
        uint32_t n;
    };
    std::vector<FrameSpan> frame_spans_;
    void NoteSpan(const char* name, double ms) {
        for (FrameSpan& s : frame_spans_)
            if (s.name == name) {
                s.ms += ms, s.n++;
                return;
            }
        frame_spans_.push_back({name, ms, 1});
    }
    struct TimerEnd {
        GpuTimer& timer;
        ID3D12GraphicsCommandList* cl;
        ~TimerEnd() { timer.End(cl); }
    };
    struct SpanScope {
        D3D12Backend* b;
        const char* name;
        // Diagnostics off: no clock reads or span bookkeeping (several spans run once per draw).
        bool on = logx::Enabled();
        PerfClock::time_point t = on ? PerfClock::now() : PerfClock::time_point{};
        SpanScope(D3D12Backend* backend, const char* pass) : b(backend), name(pass) {
            if (fault::markers && b->cl_) b->cl_->SetMarker(1, pass, UINT(std::strlen(pass) + 1));
        }
        ~SpanScope() { if (on) b->NoteSpan(name, PerfMs(t)); }
    };
    uint64_t frame_upload_bytes_ = 0;  // every texture upload, the game's own included
    double frame_compile_ms_ = 0;  // shaders compiled and pipelines made here (not on workers)
    double frame_swap_ms_ = 0;     // the swap chain's Present (VSync, the frame generator's queue)
    double frame_gpu_wait_ms_ = 0; // the render thread waiting for the GPU (a command list's memory, a read-back)
    double frame_sleep_ms_ = 0;    // Reflex's wait at the end of the frame before (counted in this one)
    uint32_t frame_fallbacks_ = 0; // draws shown without their material map or surface detail while it compiled
    std::chrono::steady_clock::time_point frame_start_{};
    double frame_avg_ms_ = 0;
    uint32_t long_frames_logged_ = 0;
    // frame pacing over a stretch of time, for its log line
    struct Pacing {
        std::vector<float> ms;  // every frame's time
        uint32_t hitches = 0;
        // the hitches' time by cause
        double game = 0, compile = 0, pack = 0, swap = 0, sleep = 0, gpu = 0, title_wait = 0, draw = 0;
        // All-frame averages, not just outliers. CPU partitions are measured on the render thread.
        double all_game = 0, all_compile = 0, all_pack = 0, all_swap = 0, all_sleep = 0,
               all_gpu = 0, all_draw = 0, all_setup = 0, all_title_wait = 0;
        double all_mesh = 0, all_rt = 0, all_camera = 0, all_craft = 0;
        // every pass's time over the stretch (its line: where the render thread's frame goes, not only in hitches)
        std::vector<FrameSpan> spans;
        uint32_t fallbacks = 0, harvested = 0;
        std::chrono::steady_clock::time_point since{};
    } pacing_;
    void HarvestWorkers();
    void LogFrameTime(double ms);
    // frame generation's frames per rendered one, for the fps cap (app::PacedFps; 0 off)
    void SetGenerated(uint32_t n);
    uint32_t generated_ = 0;  // as SetGenerated was last told
    // the frame's start: the low latency mode and who holds the fps cap (gpu/low_latency.h, or the generator's own)
    void ApplyLatency();
    bool LatencyOwned() const { return fg_ && fg_->LatencyName(); }
    void BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k);
    void KeyDepthStencil(const State& s, const Assembled& a, PsoKey& k);
    ID3D12PipelineState* EnsurePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps, bool may_wait = false);
    void FillPipelineDesc(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps, D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const;
    void ExpandPoints(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, bool sprite);
    float TargetScale() const;  // host pixels per console pixel of the bound target
    struct ProgramFacts {
        std::vector<uint32_t> program;
        bool viewport_offset = false, eye_position = false, has_uv = false, palette = false;
        TexcoordSource uv;
    };
    mutable std::unordered_map<uint64_t, ProgramFacts> program_facts_;
    const ProgramFacts& Facts(const State& s) const;
    std::unordered_map<uint64_t, bool> mesh_unit_uv_;
    float RenderTargetShift(const State& s, const DrawShaders& sh) const;
    void FillDepthConstants(const State& s, const DrawShaders& sh, const PsoKey& k, DrawConstants& c) const;
    float glow_pull_ = 0;  // this draw's glow radius (kSoftGlow), 0 for any other draw
    uint8_t* UploadVertexConstants(const State& s);
    void UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k, const DrawTextures& stages,
                         GuestExtent size, DrawConstants& c);
    void FillTextureConstants(const State& s, const DrawShaders& sh, const DrawTextures& stages, DrawConstants& c);
    void FillTexelConstants(int i, const TextureDesc& d, const DrawTextures& stages, DrawConstants& c);
    void CaptureDraw(const State& s, uint32_t prim, uint32_t count, const PsoKey& k, const DrawConstants& c,
                     const DrawTextures& stages);
    void CaptureTextures(const State& s, const DrawTextures& stages);
    void EndDrawCapture(const State& s, const Assembled& a, uint32_t count, const DrawConstants& c);
    void CaptureInputs(const State& s, const Assembled& a, const DrawConstants& c);
    void CaptureShaders(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk);
    void CaptureShader(const char* kind, uint64_t key, const std::string& src);
    void SetTextureViewsAndSamplers(const State& s, const Assembled& a, DrawTextures& stages);
    uint32_t EnsureViewSet(const DrawTextures& stages);
    uint32_t EnsureStageSamplers(const State& s, const DrawTextures& stages, bool clamp, bool fixed);
    void SetViewportScissor(const State& s, uint32_t gw);
    void SetBlendFactorStencilRef(const State& s);
    void UpdateTargetUsed(uint32_t data);
    void DrawGeometry(const Assembled& a);
    void UploadVertexBuffers(const Assembled& a);
    // visibility tests
    bool EnsureQueries();
    uint32_t BeginCountedDraw(const State& s);
    void EndCountedDraw(uint32_t query);
    float SamplesPerPixel() const;
    void DeliverReports();
    // shaders by source hash: Compile returns the bytecode and sets hash
    ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash,
                      bool force_fxc = false);
    // a pipeline's "vs" and ps_entry from one source, both from the same compiler
    void CompileVsPs(const char* hlsl, const char* ps_entry, ID3DBlob*& vs, ID3DBlob*& ps,
                     const char* ps_model = "ps_5_0");
    void ChooseShaderCompiler();
    void FallBackToFxc();
    void QueryCaps(IDXGIAdapter1* adapter);
    // Blit's pipeline
    ID3D12PipelineState* EnsureBlitPipeline(DXGI_FORMAT rtv, bool over = false);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC FullScreenPipelineDesc(ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rtv) const;
    // Init, in order, each callee right after its caller
    bool CreateDevice();
    bool CreateSwapChain(HWND hwnd);
    void CreateHeaps();
    uint32_t CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible, ComPtr<ID3D12DescriptorHeap>& out);
    void CreateBackBufferViews();
    bool CreateRootSignature();
    void CreateFrames();
    void CreateGammaLut();
    void LoadSettings();
    // Present, in call order, each callee right after its caller; DrawFrame runs the two after it
    void FinishCapture(const Surface& front);
    void StartCapture();
    void ResizeSwap();
    void UploadGammaRamp();
    void DrawFrame(Target* t, uint32_t bi);
    void BlitFrame(Target& t, D3D12_CPU_DESCRIPTOR_HANDLE bb);
    // BlitFrame's FSR 1 steps: post_[i] at w x h, kept between frames, its view at kRtvCount + kFrames + i
    ID3D12Resource* PostTarget(int i, uint32_t w, uint32_t h);
    void CopyScreenshot(ID3D12Resource* bb, D3D12_RESOURCE_STATES& bs);  // DrawFrame, before the overlays
    void CopyHdrScreenshot(ID3D12Resource* sdr);  // HDR output: the same frame as PQ, 16 bits (sdr_ readable)
    void SaveScreenshot();                                               // the next Present, before its frame
    void FsrPass(const char* entry, ID3D12Resource* src, DXGI_FORMAT fmt, const float c[20]);
    void RenderUi();
    void ReleaseOldTextures();
    void ResetFrame();
    void CountFps();
    RenderedEffects rendered_{};
    void PublishStats();
    void PublishRtStatus();  // the menu's ray tracing status (app::SetRtStatus)
    uint64_t stats_pack_bytes_ = 0, stats_game_bytes_ = 0;
    uint32_t stats_pack_count_ = 0, stats_game_count_ = 0;
    uint64_t stats_draws_ = 0;                       // g_perf.draws at the last present
    uint32_t stats_world_w_ = 0, stats_world_h_ = 0, stats_up_w_ = 0, stats_up_h_ = 0;
    uint64_t stats_up_present_ = UINT64_MAX;                  // the present the upscaler last ran before
    uint64_t stats_vram_used_ = 0, stats_vram_budget_ = 0;
    char stats_gpu_[128] = {};
    void CensusDraw(const State& s, const Assembled& a, const DrawShaders& sh, uint32_t count);
    void LogCensus();
    std::unique_ptr<Census> census_;  // the frame being counted
    // ray traced shadows (gpu/rt_shadows.h): the frame's world draws, then one pass before its 2D or its present
    std::unique_ptr<RtShadows> rts_;
    // CPU triangle cache only. No DXR device or acceleration structures needed for shore heights.
    std::unique_ptr<RtShadows> coast_geometry_;
    bool raster_active_ = false; // fixed for the lifetime of the device pipelines
    LightingDepth lighting_depth_;
    bool depth_failure_reported_=false;
    ID3D12Resource* LightingPyramid(Target* ds);
    std::unique_ptr<RtGi> rtgi_;  // ray traced ambient occlusion and global illumination, after the RT shadows
    bool RtGiOn() const { return rtgi_ && (app::Get().rt_ao || app::Get().rt_gi); }
    void RtGiApply(Target* rt, Target* ds);
    bool rts_on_ = false;
    // the modern sky (gpu/modern_sky.h): drawn in place of the first g_sky_programs draw of a frame
    std::unique_ptr<ModernSky> sky_;
    // the level's painted sky (the sky draw's panorama), for the sky dome and the clouds' colour: its pixels (BGRA,
    // or the guest's bytes to decode on the dome's thread), how its texture lies on the sky (from the sky draw's own
    // vertices: u = u0 + us * azimuth / 2 pi, v = v0 + vb * angle from overhead), the texture pack's copy if there
    // is one, and the colour of its painted clouds once worked out
    struct SkyPano {
        std::string name;
        TextureDesc desc;
        std::vector<uint8_t> bgra, guest;
        uint32_t w = 0, h = 0;
        float u0 = 0, us = 1, v0 = 0, vb = 0.63662f;
        std::filesystem::path pack;  // textures\replacement\'s image of it, if any
        std::atomic<bool> tinted{false};
        float tint[3] = {1, 1, 1};
    };
    std::shared_ptr<SkyPano> pano_;
    bool pano_mapped_ = false;
    bool pano_yaw_set_ = false, pano_yaw_told_ = false;  // the game's sky's yaw at the fit, watched for a turn
    float pano_yaw_ = 0;
    double pano_yaw_at_ = 0;
    void SkyPanoMap(const State& s, const Assembled& a);
    GpuTimer rt_timer_;  // the RT pass: scene build and shadow
    bool sky_on_ = false;
    bool sky_drawn_ = false;  // this frame
    std::chrono::steady_clock::time_point sky_start_ = std::chrono::steady_clock::now();
    // the modern sky's and water's clock: advanced once a present by the smoothed time between presents, so they move
    // by an even step each shown frame (a clock read while recording jumps with the CPU's bursts)
    double anim_seconds_ = 0, anim_dt_ = 1.0 / 60.0;
    std::chrono::steady_clock::time_point anim_last_ = std::chrono::steady_clock::now();
    void AdvanceAnimation() {
        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - anim_last_).count();
        anim_last_ = now;
        if (dt > 0.25) dt = anim_dt_;  // a load or a pause: no jump
        anim_dt_ += (std::clamp(dt, 0.001, 0.1) - anim_dt_) * 0.05;
        anim_seconds_ += anim_dt_;
    }
    // the effects' simulation step (the debris, the modern particles, Effekseer): the even step of each shown frame
    // (anim_dt_) while the game runs, 0 while it is paused. The game's clock, read here from another thread at some
    // point of its frame, stepped them unevenly (nothing one frame, two the next): smooth play, juddering explosions.
    // reset: the game's clock went back (a new level)
    double sim_game_ = -1;
    uint32_t sim_still_ = 0;
    uint64_t sim_frame_ = ~0ull;
    float sim_dt_ = 0;
    bool sim_reset_ = false;
    void SimTick() {
        if (sim_frame_ == presents_) return;
        sim_frame_ = presents_;
        const double g = g_game_clock ? g_game_clock() : anim_seconds_;
        sim_reset_ = sim_game_ >= 0 && g < sim_game_ - 0.5;
        if (sim_game_ < 0 || sim_reset_) {
            sim_dt_ = 0, sim_still_ = 0;
        } else {
            if (g > sim_game_) sim_still_ = 0;
            else if (sim_still_ < 1000) sim_still_++;
            // running while its clock moved within the last few frames (it misses a frame's tick now and then)
            sim_dt_ = sim_still_ < 4 ? float(std::min(anim_dt_, 0.1)) : 0.0f;
        }
        sim_game_ = g;
    }
    void SkyDraw(const State& s, const Assembled& a);
    CloudConstants SkyClouds() const;
    // the terrain mist's height field (gpu/terrain_mist.h): made on a thread every few seconds from the RT scene's
    // static draws around the camera, handed to the sky when done
    std::future<MistField> mist_job_;
    MistField mist_cpu_;              // the terrain mist's field kept here too: the wingtip vapour reads it per unit
    std::vector<float> smoke_pts_;    // smoke/dust proxies for air wake prioritization
    std::vector<float> vapour_smoke_pts_; // conservative, local smoke proxies for condensation
    float MistAt(const float p[3], const CloudConstants& c) const;
    double mist_next_ = 0;
    float mist_hmax_ = 0;
    uint32_t mist_fields_ = 0;
    std::future<ShoreField> shore_job_;  // the water's shore map, from the kept static draws
    double shore_next_ = 0;
    uint32_t shore_fields_ = 0;
    // made again only when the camera has moved far enough or the level's static draws around it changed (geometry
    // streaming in): each is a large CPU job and the shore map a 16 MB upload, and the same world gave the same map
    struct FieldAt {
        float x = 0, z = 0;
        size_t tris = 0;
        bool built = false;
        uint64_t fingerprint = 0;
        double check = 0;
    } mist_at_, shore_at_;
    // whether the field must be made again around (x, z) from tris triangles' floats; false: the one there is current
    static bool FieldStale(FieldAt& at, float x, float z, float move, double now, const std::vector<float>* tris,
                           bool checkContent = false) {
        float dx = x - at.x, dz = z - at.z;
        bool moved = !at.built || dx * dx + dz * dz > move * move;
        if (!tris) {  // before gathering: worth gathering at all (a check for streamed geometry every few seconds)
            if (moved || now >= at.check) {
                at.check = now + 4.0;
                return true;
            }
            return false;
        }
        uint64_t fingerprint = 0;
        if (checkContent) {
            // Order-independent across triangles; the geometry cache can reorder its entries.
            for (size_t i = 0; i + 8 < tris->size(); i += 9) {
                uint64_t h = 1469598103934665603ull;
                for (size_t j = 0; j < 9; ++j) {
                    uint32_t bits;
                    std::memcpy(&bits, &(*tris)[i+j], sizeof(bits));
                    h = (h ^ bits) * 1099511628211ull;
                }
                fingerprint += h;
            }
        }
        if (!moved && tris->size() == at.tris && fingerprint == at.fingerprint) return false;
        at.fingerprint = fingerprint;
        at.x = x;
        at.z = z;
        at.tris = tris->size();
        at.built = true;
        return true;
    }
    void MistUpdate();
    void ShoreUpdate();
    // the level's weather (gpu/weather.h), from the sky panorama the game draws: the target from the texture, eased
    // into over a few seconds when a level brings another one
    Weather weather_, weather_target_;
    uint32_t weather_tex_ = 0;
    uint64_t weather_sig_ = 0;
    bool weather_init_ = false;
    bool weather_storm_ = false, weather_auto_ = false;
    uint32_t weather_cover_ = 0, weather_wind_ = 0;
    float water_night_ = 0.0f, water_night_target_ = 0.0f;
    bool water_night_init_ = false;
    uint64_t water_weather_frame_ = ~uint64_t(0);
    void SkyWeather(const State& s);
    // the frame's sky: its targets and camera, for the overlay after the world
    struct SkyFrame {
        bool have = false, applied = false;
        Surface rt, zs;
        float vp[16];
    } sky_frame_;
    void SkyOverlay();
    // Propellers, cloud banks and particles test world depth without writing it.
    // Keep their colour separate until the sky overlay has fogged the opaque
    // background. Otherwise the far sea erases them exactly at the horizon.
    struct PropLayer {
        ComPtr<ID3D12Resource> res;
        uint32_t w = 0, h = 0;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        uint64_t frame = ~0ull;  // the frame it was cleared and drawn in
        bool applied = true;
        Surface rt;
    } prop_layer_;
    static constexpr uint32_t kPropLayerRtv = kRtvCount + kFrames + 7 + 15;  // after the camera effects' views
    bool PropLayerBegin(const State& s);  // false: draw it into the frame as before
    void PropLayerApply();
    // the modern water (gpu/modern_water.h): drawn in place of the first g_water_programs draw at sea level
    // The painted dome keeps mission vertex fog. The depth overlay still closes
    // the far edge and handles clouds, mist and the extended ocean.
    bool MissionDome() const { return sky_frame_.have && sky_ && sky_->MissionDome(); }
    uint32_t world_fog_ = 0;
    bool world_fog_valid_ = false, world_fog_seen_ = false;
    bool ModernFog() const { return sky_on_ && sky_ && sky_frame_.have && app::Get().modern_fog; }
    float fog_end_seen_ = 0, fog_end_ = 0;
    float ModernFogDistance() const {
        if (!ModernFog()) return 0.0f;
        float fog = app::Get().fog_distance ? float(app::Get().fog_distance)
                    : fog_end_ * float(app::Get().draw_distance) / 100.0f;
        if (!std::isfinite(fog) || fog <= 0) fog = 15000.0f;
        // Ocean radius is capped at 120000; leave space beyond the fully fogged region.
        return water_on_ && water_ ? std::min(fog, 90000.0f) : fog;
    }
    std::unique_ptr<ModernWater> water_;
    bool water_on_ = false;
    bool water_drawn_ = false;  // this frame
    // the last present the far sea plane (g_water_programs' first) was drawn at sea level, and in which level: the
    // near water's layer also draws land on the terrain's grid, so it stands for the sea only where the far sea is
    uint64_t far_sea_present_ = 0;
    int far_sea_region_ = -1;
    int drawn_sea_region_ = -1;
    int refused_sea_region_ = -1;  // the level whose land at sea level was last logged as not the sea
    bool WaterDraw(const State& s, const Assembled& a);  // true: the draw was the sea's, skip it
    // the frame's water, for its ray traced reflections after the world
    struct WaterFrame {
        float eye[3] = {};
        bool have = false, reflected = false;
        Surface rt, zs;
    } water_frame_;
    bool Reflections() const { return water_on_ && water_ && water_->Reflects() && rts_ && app::Get().rt_reflections && (!raster_active_ || app::Get().raster_sssr || app::Get().raster_planar); }
    void WaterReflect();
    bool drawing_2d_ = false;  // the stage textures being bound are a screen space draw's
    bool drawing_pre_ = false;  // and pretransformed (the HUD's and menus' own 2D)
    uint64_t hud_hq_[2] = {};   // stages drawn by the high quality HUD: pictures, shapes
    bool hud_hq_logged_ = false;
    // a loading screen shows for few presents (the title is busy loading); a movie frame changes every one
    static constexpr uint64_t kGatherFrames = 3;
    // ray traced reflections in place of the game's environment maps (gpu/env_reflect.h), with RT reflections on
    std::unique_ptr<EnvReflect> env_;
    struct EnvFrame {
        bool have = false, applied = false;  // an env draw wrote its info into the world's target this frame
    } env_frame_;
    bool EnvReflections() const { return env_ && rts_ && app::Get().rt_reflections; }
    // env map draws since the last report: met, taken, then left as they are because: not a program or the sky,
    // not the world's target, no depth test, another blend, mirrored World, no info target
    uint32_t env_stats_[9] = {};  // [8]: lighting cubes (by the normal), left as they are
    uint32_t env_blocked_ = 0;    // the game's env map draws blocked for the material maps (EnvBlock)
    std::map<uint64_t, uint32_t> env_blends_;  // the blends left to the game's env map: src | dst << 16 | op << 32
    uint32_t EnvStage(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk);
    uint32_t EnvBlock(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk);
    void EnvApply();
    // the ray traced scene is built for the shadows, the water's or the env maps' reflections, or the GI
    bool RtScene() const { return rts_on_ || Reflections() || EnvReflections() || RtGiOn(); }
    // after the world, before the frame's 2D or at its present: ray traced shadows, then the clouds' overlay
    void PostWorld() {
        CameraSpeedUpdate();
        if (grass_frame_.have && !grass_frame_.applied) GrassApply();
        if (rts_frame_.have && !rts_frame_.applied) RtApply();
        if (!fx_frame_.have && (!fx_shown_.empty() || ((!stream_glows_.empty() || glow_pending_have_) && fx_last_rt_.data)) && up_frame_.have &&
            !fx_frame_.applied) {
            // lights still fading out with no effect drawn this frame: on the last frame's targets
            fx_frame_.have = true;
            fx_frame_.rt = fx_last_rt_;
            fx_frame_.zs = fx_last_zs_;
        }
        if (fx_frame_.have && !fx_frame_.applied) FxApply();
        if (water_frame_.have && !water_frame_.reflected) WaterReflect();
        if (env_frame_.have && !env_frame_.applied) EnvApply();
        // the spray at the render size, before the upscale: a march through every plume for each pixel, at the
        // output's size it cost twice as much and more with an upscaler below native
        if (spray_frame_.have && !spray_frame_.applied) SprayApply();
        if (sky_frame_.have && !sky_frame_.applied) SkyOverlay();
        PropLayerApply();  // translucent effects over the fogged world
        // the modern particles' volumes, haze and fluid before the upscale (particle_upscale "before"): it accumulates
        // their noise over frames, and the reactive mask (ReactiveBegin, ReactiveEnd) keeps their history from smearing
        if (up_frame_.have && !up_frame_.applied && spray_frame_.have && !spray_frame_.debris && ParticlesBeforeUpscale())
            ModernParticlesApply(1);
        if (up_frame_.have && !up_frame_.applied) EffekseerApply();
        if (up_frame_.have && !up_frame_.applied) Upscale();
        // the debris: after the upscale, at the output's size: drawn before it, the upscaler's history (which moves each pixel by
        // the depth behind it, as they write none) smeared them behind as the camera moved
        if (spray_frame_.have && !spray_frame_.debris) {
            DebrisApply();
            // the modern particle system beside it (gpu_particles.h): its sharp light alone when its volumes were
            // drawn before the upscale, else all of it
            ModernParticlesApply(mp_pre_frame_ == presents_ ? 2 : 0);
        }
        if (post_frame_.have && !post_frame_.applied) PostFxApply();
        if (spray_frame_.have && !spray_frame_.lens) LensApply();
        // Match the final scene, including all post-upscale effects, before the first guest HUD draw.
        SaveExitScene();
        CaptureFrameGenWorld();
    }
    bool PostWorldDue(const Surface& rt) const {
        return (up_frame_.have && !up_frame_.applied && rt.data == up_frame_.rt.data) ||
               (grass_frame_.have && !grass_frame_.applied && rt.data == grass_frame_.rt.data) ||
               (fx_frame_.have && !fx_frame_.applied && rt.data == fx_frame_.rt.data) ||
               (rts_frame_.have && !rts_frame_.applied && rt.data == rts_frame_.rt.data) ||
               (water_frame_.have && !water_frame_.reflected && rt.data == water_frame_.rt.data) ||
               (env_frame_.have && !env_frame_.applied && rts_frame_.have && rt.data == rts_frame_.rt.data) ||
               (sky_frame_.have && !sky_frame_.applied && rt.data == sky_frame_.rt.data) ||
               (spray_frame_.have && !spray_frame_.lens && rt.data == spray_frame_.rt.data) ||
               (post_frame_.have && !post_frame_.applied && rt.data == post_frame_.rt.data);
    }
    // temporal upscaling (gpu/upscaler.h): the world is drawn at the render size with a jitter, then upscaled after
    // its post passes into up_out_, which stands in for the world target until the present, so the HUD and the
    // frame's 2D are drawn on it at the output size
    std::unique_ptr<Upscaler> up_;
    bool up_failed_ = false;           // none could run: render_percent as before, until the setting changes
    std::string up_key_;               // the settings up_ was made for
    uint32_t vendor_ = 0;
    ComPtr<IDXGIAdapter1> adapter_;
    bool UpscaleWanted() const { return app::Get().upscaler != "off" && !up_failed_; }
    bool UpscaleOn() const { return UpscaleWanted() && up_ratio_ > 0; }
    float up_ratio_ = 0;               // output over render size while upscaling, else 0
    uint32_t up_plan_ow_ = 0, up_plan_oh_ = 0, up_plan_rw_ = 0, up_plan_rh_ = 0;
    bool up_plan_dlss_ = false;
    uint32_t foliage_draws_ = 0;
    uint32_t UpWidth(uint32_t gw) const { return std::max(1u, uint32_t(std::lround(double(gw) * up_plan_ow_ / guest_w_))); }
    uint32_t UpHeight(uint32_t gh) const { return std::max(1u, uint32_t(std::lround(double(gh) * up_plan_oh_ / guest_h_))); }
    float jitter_[2] = {}, jitter_clip_[2] = {};
    uint32_t jitter_index_ = 0;
    struct UpFrame {
        bool have = false, applied = false, vp_ok = false;
        Surface rt, zs;
        float vp[16];
        float eye[3];
    } up_frame_;
    float prev_vp_[16] = {};
    bool have_prev_ = false;
    float prev_up_eye_[3] = {}, prev_up_fwd_[3] = {};  // the camera at the last upscale, to tell a cut
    uint32_t up_cuts_ = 0;
    cinematic::Transition cinema_;
    PerfClock::time_point bars_left_{};
    bool exit_reset_pending_ = false;
    cinematic::CameraHistory cinema_up_camera_, cinema_sky_camera_, cinema_gi_camera_;
    bool DrawCinematicEdge(const State& s, const Assembled& a);
    struct UpTex {
        ComPtr<ID3D12Resource> res;
        uint32_t w = 0, h = 0;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    } up_depth_, up_motion_, up_out_;
    UpTex exit_scene_, exit_mask_, exit_history_;
    uint64_t exit_history_frame_ = ~uint64_t(0);
    unsigned exit_bridge_ = 0;
    uint64_t exit_saved_ = ~uint64_t(0);
    bool exit_guard_ = false, last_bar_faded_ = false;
    void SaveExitScene();
    void RestoreExitScene(Target* t, D3D12_CPU_DESCRIPTOR_HANDLE output, bool hudless);
    // the world target while up_out_ stands in for it, and what to put back at the present
    Target* up_swapped_ = nullptr;
    struct {
        ComPtr<ID3D12Resource> res;
        uint32_t w, h;
        D3D12_RESOURCE_STATES state;
        DXGI_FORMAT fmt;
        ComPtr<ID3D12Resource> fb;
        D3D12_RESOURCE_STATES fb_state;
    } up_low_{};
    GpuTimer up_timer_;
    uint32_t up_fails_ = 0;
    bool EnsureUpTex(UpTex& t, DXGI_FORMAT fmt, uint32_t w, uint32_t h, D3D12_RESOURCE_FLAGS flags,
                     D3D12_RESOURCE_STATES initial);
    void UpscaleRecord(const State& s, const DrawShaders& sh);  // a world draw: the frame's targets and camera
    void Upscale();
    // makes the upscaler for a world of w x h upscaled to ow x oh; early: ahead of the first world frame
    bool MakeUp(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, bool early);
    // before the world is first drawn (menus, the level loading, while the render thread mostly waits on the game):
    // the upscaler made for the frame's target, so the first world frame doesn't pay for it (NGX's set up took
    // about 120 ms of a 383 ms frame as the world came up)
    void PrewarmUpscaler(Target& t);
    uint32_t up_made_[4] = {};  // what up_ was made for: output w, h, world w, h
    bool up_early_ = false;     // up_ was made ahead of the world
    bool up_used_ = false;      // up_ has upscaled a world frame (frame generation waits for it, as it did for up_)
    void UpscaleRestore();
    void AdvanceJitter();
    // frame generation (gpu/framegen.h: DLSS-G, FSR, XeSS-FG), made with the swap chain: the upscaled world before the HUD (fg_world_), drawn to the backbuffer's size and
    // colour space as the frame is (fg_sdr_ at kRtvCount + kFrames + 5, fg_hdr_ at + 6) for the frames made between
    UpTex fg_world_, fg_sdr_, fg_hdr_;
    bool fg_frame_ = false;               // this frame upscaled and kept its world without the HUD
    ID3D12Resource* fg_hudless_ = nullptr;  // DrawFrame's, for the present
    bool fg_on_ = false;
    bool fg_loading_ = false;  // one reset-only presentation before the first world
    // a layer across the whole screen drawn over the world after its HUD-less copy (the game's cinematic bars, a
    // fade to or from black, a flash) belongs to the picture, not the HUD: the frame generator made its frames between
    // from the world without it (lines along the bars' moving edges, the world flashing through a fade). Each one is
    // copied into the HUD-less picture as drawn, and a bar's area gets no motion, so the frames between have it still
    void FrameGenLayer(const Assembled& a, GuestExtent size);
    uint32_t fg_layers_ = 0;  // this frame's, for the report
    bool fg_hud_drawn_ = false;  // other 2D drawn on the output since the HUD-less copy: a whole screen layer now
                                 // would carry the HUD into it, so only a bar's rows (which it covers) are copied
    // frame generation's report (every 600 presents): frames with it on and off, how often it switched, and why off
    struct FgStats {
        uint32_t on = 0, off = 0, switches = 0, no_hudless = 0, no_inputs = 0, refused = 0, layers = 0;
        bool last = false;
        double game0 = 0;  // the game clock at the start
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    } fg_stats_;
    bool fg_note_ = false;
    std::unique_ptr<FrameGen> fg_;
    UpscaleInputs fg_cam_{};              // the frame's camera, as the upscaler had it
    void FgMarker(FrameMarker m) {
        if (LatencyOwned()) fg_->Marker(m, uint32_t(presents_));
        else low_latency::Marker(m, uint32_t(presents_));
    }
    bool FrameGenWanted() const {
        return app::Get().frame_generation != "off" && fg_ && up_ && up_used_ && !up_failed_;
    }
    void CaptureFrameGenWorld();
    void FrameGenHudless(Target& t);
    void FrameGenPresent();
    // the game's effects as lights (kFxLightHlsl): its additive draws in the world (fire, explosions, tracers,
    // muzzle flashes, lamps) gathered as point lights, then one pass after the world lights everything around them
    struct FxLight {
        float pos[3], reach, col[3], power;
        // a large additive effect: an explosion or flash is brief; one that stays (a lamp's beam or haze, the
        // Pandora's hangar has one) is not fire and fades out
        bool brief = false;
        bool lamp = false, streak = false;
        bool fire = false;  // alpha blended fire (a burning wreck): smoke rises from it (gpu/debris.h)
        uint32_t sid = 0;   // as drawn: its shown light's id (FxShown), to keep the same ones drawn frame to frame
        float halo = 1;     // as drawn: its glow in the air, less for a tracer in flight
    };
    std::vector<FxLight> fx_lights_;
    std::vector<FxLight> fx_sorted_;                    // FxApply's reordering, kept to avoid a per-frame allocation
    std::vector<std::pair<float, uint32_t>> fx_order_;  // its scores
    // the lights as drawn: kept from frame to frame, each eased toward this frame's light nearest it, faded in when
    // new and out when gone, so a flickering or merging effect does not step its light (fx_lights_ is the frame's)
    struct FxShown {
        FxLight l;
        float fade = 0, age = 0;
        bool met = false;
        uint32_t id = 0;              // for the debris: its smoke taken away if a flash stays (a lamp)
        bool burst = false, lingered = false;
        bool calm = false;  // a flash begun outside flight: a lamp over a menu's backdrop, never lit
        float gone = 0;     // seconds since it was last met: a frame or two without its effect is no new one
        float speed = 0;    // units a second, eased: a tracer or a muzzle flash on a moving plane
        float wspeed = 0;   // units a second in the world, eased: a shot's glow flies on, an explosion stays
        uint8_t seen = 0;   // frames it was met after its first
        int8_t wet = -1;    // a flash at the open sea's surface (a shot into the water): 1, else 0; -1 not known yet
    };
    std::vector<uint32_t> fx_drawn_;  // the ids of the shown lights drawn last frame (the strongest kFxLights)
    uint32_t fx_late_ = 0, fx_late_frames_ = 0, fx_rt_flips_ = 0, fx_frames_ = 0;  // for the log: the lights' steadiness
    bool fx_rt_last_ = false;
    float fx_eye_[3] = {0, 0, 0}, fx_eye_move_[3] = {0, 0, 0};  // the eye's place, its move since the last lights
    bool fx_eye_ok_ = false;
    uint64_t fx_late_seen_ = ~0ull;
    std::vector<FxShown> fx_shown_;
    // the explosions of the moment for the shockwaves (the post pass): place, seconds since it began, size
    struct Shock {
        float pos[3], age, size;
    };
    std::vector<Shock> shocks_;
    // sparks, embers and smoke of the explosions and fires (gpu/debris.h): what FxSmooth found this frame, moved and
    // drawn by DebrisApply after the fog
    struct DebrisSource {
        float pos[3], size, col[3];
        uint32_t id;
    };
    float wind_screen_[2] = {1, 0};  // the wind's direction on screen, x right, y up (WindTick)
    std::vector<DebrisSource> debris_bursts_, debris_fires_;
    std::vector<DebrisSource> water_hits_;  // flashes at the open sea's surface: splashes in place of sparks and fire
    // p at the open sea's surface or under it (a shot through shallow water hits the seabed): no land, rock or deck
    // there, so a hit there is in water. above: how far over the surface still counts
    bool OnSea(const float p[3], float above = 3.0f) const;
    // its answers by column (3 units across, 4 high), kept a second and a half: a sweep against the world's meshes each,
    // and a burst of dust or sparks asks for hundreds of points a frame (at most kSeaSweeps new ones a frame)
    struct SeaCell {
        uint64_t frame;
        bool wet;
    };
    static constexpr uint32_t kSeaSweeps = 24;
    mutable std::unordered_map<uint64_t, SeaCell> sea_cells_;
    mutable uint64_t sea_frame_ = ~0ull;
    mutable uint32_t sea_sweeps_ = 0;
    std::vector<uint32_t> debris_linger_;
    Debris debris_;
    struct Ripple { shards::Impact impact; double time; };
    std::vector<Ripple> ripples_;
    double debris_clock_ = -1;
    uint32_t fx_next_id_ = 1;
    void DebrisApply();
    ID3D12PipelineState* DebrisPipeline(DXGI_FORMAT fmt);
    // the modern particle system (particle_system "modern", gpu_particles.h): the game's particle draws of a replaced
    // family captured in Draw (ModernCapture) instead of drawn, its spawns and the explosions' and fires' sources as
    // GPU emitters, all drawn by ModernParticlesApply after the upscale; Effekseer's effects (effekseer_layer.h)
    // before it, at the render size with the depth
    struct MpBatch {
        ComPtr<ID3D12Resource> tex;
        D3D12_SHADER_RESOURCE_VIEW_DESC sv;
        uint32_t first, count;
        bool oit;  // blended over (the order independent targets), else additive onto the frame
    };
    std::vector<modern_particles::QuadVertex> mp_verts_;
    std::vector<MpBatch> mp_batches_;
    // the game's smoke, fire, dust and spray puffs after it deletes them (MpGhosts): the last quad of one gone from
    // its draws, drawn on fading out and spreading, instead of popping out at the end of its life
    struct MpPuff {
        ComPtr<ID3D12Resource> tex;
        D3D12_SHADER_RESOURCE_VIEW_DESC sv;
        bool oit;
        uint8_t family;
        float c[3], size, age, life;
        float vel[3];  // units a second, from its last two frames (a ghost drifts on, slowing)
        uint32_t first;  // its first vertex in mp_verts_ (this frame's)
        float seed;      // its noise's seed, kept from its first frame (from its place then)
        modern_particles::QuadVertex v[6];
    };
    std::vector<MpPuff> mp_prev_puffs_, mp_ghosts_;
    void MpGhosts(float dt, bool reset);
    // what throws off GPU particles this frame: the explosions and fires (DebrisApply), the captured fire and sparks
    struct MpSource {
        float pos[3], size, vel[3];
        uint32_t family;
        float count, heat;  // particles (before particle_quality's and the budget's scale), 0 to 1
    };
    std::vector<MpSource> mp_sources_;
    // explosions for the GPU particles: told by the game (an explosion texture's emitter loaded anew, its first
    // particles born: the hooks) or, for those the hooks miss, found from the effect lights (DebrisApply). One burst
    // of sparks, embers (and, found from a light, smoke) each: one within reach of another in the last second is it
    struct MpBurst {
        float pos[3], size;
        double at;
    };
    std::vector<MpBurst> mp_found_bursts_, mp_recent_bursts_;
    // smoke's shadow on the world (particle_shadows): the frame's thick smoke as spheres, x y z and radius, w their
    // density; the world under them darkened toward the sun before the particles are drawn (ModernSmokeShadows)
    struct MpCaster {
        float pos[3], radius, density;
    };
    std::vector<MpCaster> mp_casters_;
    ComPtr<ID3D12Resource> mp_shadow_copy_;
    D3D12_RESOURCE_STATES mp_shadow_copy_state_ = D3D12_RESOURCE_STATE_COMMON;
    uint32_t mp_shadow_w_ = 0, mp_shadow_h_ = 0;
    DXGI_FORMAT mp_shadow_fmt_ = DXGI_FORMAT_UNKNOWN;
    void ModernSmokeShadows(Target& rt, Target& ds, const float inv[16], const float eye[3]);
    // the fluid simulation (gpu/particle_volume.h; fluid_simulation selective, full): local smoke and fire grids
    struct FluidInst {
        bool live = false, explosion = false, cleared = false;
        float centre[3] = {}, size = 0, lo[3] = {}, box = 0;
        double born = 0, fed = 0;
        uint32_t n = 0, dcur = 0, pcur = 0;
        ComPtr<ID3D12Resource> vel[2], den[2], pres[2], div;
        D3D12_RESOURCE_STATES vel_s[2] = {}, den_s[2] = {}, pres_s[2] = {}, div_s = {};
    };
    std::array<FluidInst, fluid::kMaxInstances> fluid_{};
    ComPtr<ID3D12RootSignature> fluid_cs_root_, fluid_root_;
    ComPtr<ID3D12PipelineState> fluid_clear_, fluid_advect_, fluid_div_, fluid_pres_, fluid_proj_;
    std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> fluid_draw_;  // by the target's format
    bool fluid_failed_ = false;
    uint32_t fluid_live_ = 0;
    bool FluidInit();
    bool FluidResources(FluidInst& f, uint32_t n);
    void FluidApply(Target& rt, Target& ds, const float vp[16], const float inv[16], const float eye[3]);
    std::unordered_map<uint32_t, uint64_t> mp_seen_emitters_;  // an explosion emitter's load: the present first met
    // the captured draws that could be Effekseer's, this frame's and the last's: an effect file plays where it stands,
    // so a draw is given to Effekseer only once it is seen standing still (not a gun's flame on a plane in flight, a
    // rocket's flame, a fireball flying: those stay the game's own sprites, moving as the game moves them)
    struct MpStill {
        float pos[3];
        float size;
        uint8_t family;
        double at;
    };
    std::vector<MpStill> mp_still_now_, mp_still_prev_;
    uint64_t mp_still_frame_ = UINT64_MAX;
    bool MpStandsStill(uint8_t family, const float pos[3], float size) {
        if (mp_still_frame_ != presents_) {
            mp_still_frame_ = presents_;
            mp_still_prev_.swap(mp_still_now_);
            mp_still_now_.clear();
            std::erase_if(mp_still_prev_, [&](const MpStill& m) { return anim_seconds_ - m.at > 0.25; });
        }
        if (mp_still_now_.size() < 256) mp_still_now_.push_back({{pos[0], pos[1], pos[2]}, size, family, anim_seconds_});
        // the nearest of the family last frame within reach: still when it moved under 4 units a second
        const float reach = std::max(size * 2.0f, 30.0f);
        float best = reach * reach;
        const MpStill* closest = nullptr;
        for (const MpStill& m : mp_still_prev_) {
            if (m.family != family) continue;
            float d2 = 0;
            for (int c = 0; c < 3; c++) d2 += (m.pos[c] - pos[c]) * (m.pos[c] - pos[c]);
            if (d2 < best) best = d2, closest = &m;
        }
        if (!closest) return false;  // not seen before: the game's sprite this frame, Effekseer's once it is known still
        const double dt = anim_seconds_ - closest->at;
        return dt > 1e-4 && std::sqrt(best) / dt < 4.0;
    }
    std::vector<modern_particles::Emitter> mp_heat_;     // hot sources for the heat distortion, this frame
    // the effects' motion (EffectsMotion): what the particles drew before the upscale this frame, drawn again into
    // the upscaler's motion target: their constants, buffers and size
    struct MpMotion {
        uint64_t frame = ~0ull;
        std::vector<float> cb;
        D3D12_GPU_VIRTUAL_ADDRESS quads = 0, parts = 0, lists = 0;
        bool gpu = false;
        uint32_t w = 0, h = 0;
    } mp_motion_;
    bool mp_motion_failed_ = false;
    bool mp_motion_logged_ = false;
    void EffectsMotion(Target& ds, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, const float to_prev[16]);
    ComPtr<ID3D12Resource> mp_parts_, mp_lists_, mp_args_, mp_readback_;
    D3D12_RESOURCE_STATES mp_parts_state_ = D3D12_RESOURCE_STATE_COMMON, mp_lists_state_ = D3D12_RESOURCE_STATE_COMMON,
                          mp_args_state_ = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> mp_acc_, mp_rev_, mp_copy_;
    D3D12_RESOURCE_STATES mp_acc_state_ = D3D12_RESOURCE_STATE_COMMON, mp_rev_state_ = D3D12_RESOURCE_STATE_COMMON,
                          mp_copy_state_ = D3D12_RESOURCE_STATE_COMMON;
    uint32_t mp_oit_w_ = 0, mp_oit_h_ = 0, mp_copy_w_ = 0, mp_copy_h_ = 0;
    DXGI_FORMAT mp_copy_fmt_ = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12RootSignature> mp_cs_root_, mp_root_;
    ComPtr<ID3D12PipelineState> mp_emit_cs_, mp_sim_cs_;
    // the simulation with world collision against the ray traced scene (particle_collision world, hybrid): made the
    // first time it is wanted, with DXC (shader model 6.5); failed: depth collision stands in
    ComPtr<ID3D12PipelineState> mp_sim_world_cs_;
    // the particles' GPU time (their passes, and Effekseer's) and how far they have stepped down to keep within
    // modern_particles::kGpuBudgetMs (particle_budget adaptive)
    GpuTimer mp_timer_, efk_timer_, mp_post_timer_;  // mp_post_timer_: the stage after the upscale (ModernParticlesApply 2)
    bool mp_timed_ = false, efk_timed_ = false, mp_post_timed_ = false;
    // the modern particles in two stages (particle_upscale "before", with a temporal upscaler): the simulation, the
    // volumes (blended), the haze and the fluid before the upscale; the sharp light (sparks, tracers, flashes) after.
    // mp_pre_frame_: the present stage 1 ran in (stage 2 follows it, else stage 0 does it all after the upscale)
    uint64_t mp_pre_frame_ = UINT64_MAX;
    bool ParticlesBeforeUpscale() const {
        return app::ParticlesModern() && app::Get().particle_upscale == "before" && UpscaleOn() && !mp_failed_;
    }
    // the reactive mask (UpscaleInputs::reactive): the frame copied before the effects drawn ahead of the upscale
    // (ReactiveBegin, once a present), then each pixel's change marked (ReactiveEnd in Upscale), else cleared
    UpTex up_reactive_;
    ComPtr<ID3D12Resource> react_before_;
    D3D12_RESOURCE_STATES react_before_state_ = D3D12_RESOURCE_STATE_COMMON;
    DXGI_FORMAT react_before_fmt_ = DXGI_FORMAT_UNKNOWN;
    uint32_t react_before_w_ = 0, react_before_h_ = 0;
    ID3D12Resource* react_src_ = nullptr;
    uint64_t react_frame_ = UINT64_MAX;
    void ReactiveBegin(Target& rt);
    void ReactiveEnd(Target& rt, uint32_t w, uint32_t h);
    // the blended layer's temporal accumulation (particle_temporal, drawn after the upscale): this frame resolved
    // (mp_cur_), blended with the last frames' reprojected and clamped to its neighbours (mp_hist_, ping-ponged)
    ComPtr<ID3D12Resource> mp_cur_, mp_hist_[2];
    D3D12_RESOURCE_STATES mp_cur_state_ = D3D12_RESOURCE_STATE_COMMON, mp_hist_state_[2] = {};
    uint32_t mp_hist_w_ = 0, mp_hist_h_ = 0, mp_hist_i_ = 0;
    uint64_t mp_hist_frame_ = UINT64_MAX;  // the present the history was last written in
    float mp_prev_vp_[16] = {};
    uint32_t mp_degrade_ = 0;
    double mp_degrade_at_ = 0;
    bool mp_world_failed_ = false;
    ID3D12PipelineState* ModernWorldSim();
    ComPtr<ID3D12CommandSignature> mp_draw_sig_;
    std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> mp_psos_;
    uint32_t mp_capacity_ = 0, mp_head_ = 0, mp_alive_ = 0, mp_captured_ = 0;
    float mp_adapt_ = 1;          // particle_budget adaptive: emission eased down near the budget
    double mp_clock_ = -1, mp_told_ = 0;
    float mp_dt_ = 0;     // the last frame's game time step (the captured draws' emission)
    // the camera's last place and its velocity (the particles' camv: what rides on the game's motion blurs against it)
    float mp_eye_prev_[3] = {}, mp_camv_[3] = {};
    float wisp_speed_ = 0, wisp_env_ = 0;
    // the frame's tracers, their ends (ModernCapture): their smoke left along them (tracer_smoke)
    struct TracerTrail {
        float a[3], b[3];
    };
    std::vector<TracerTrail> tracer_trails_;  // the cloud wisps' rate: the plane's speed and boost, the air it is in (eased)
    bool mp_eye_have_ = false;
    bool mp_failed_ = false, mp_ready_ = false, mp_kill_ = false;
    std::unique_ptr<effekseer::Layer> efk_;
    // the Effekseer effects playing (their space), read once a present: a game sprite inside one stays hidden (its
    // effect stands in), so a fire or blast judged moving some frames (MpStandsStill) does not flick back to the
    // game's sprite between them
    std::vector<effekseer::Spot> efk_spots_;
    uint64_t efk_spots_frame_ = ~0ull;
    // an explosion now or a moment ago within reach of pos: a shock (an explosion's first 0.7 s), a blast still
    // remembered (4 s), an explosion sprite's hot source this frame or an Effekseer effect playing there
    bool NearExplosion(const float pos[3], float reach) {
        auto close_to = [&](const float* p, float r) {
            float d2 = 0;
            for (int c = 0; c < 3; c++) d2 += (p[c] - pos[c]) * (p[c] - pos[c]);
            return d2 < (r + reach) * (r + reach);
        };
        for (const Shock& sk : shocks_)
            if (close_to(sk.pos, sk.size * 3.0f + 10.0f)) return true;
        for (const GrassBlast& gb : grass_blasts_)
            if (anim_seconds_ - gb.birth < 3.0 && close_to(gb.pos, gb.size * 3.0f + 10.0f)) return true;
        for (const modern_particles::Emitter& h : mp_heat_)
            if (h.family == uint32_t(particles::Family::Explosion) && close_to(h.pos, h.size * 2.0f)) return true;
        return InEffekseerSpot(pos, reach);
    }
    // a draw's middle in the world and its half reach, from up to 16 of its vertices
    bool DrawMiddle(const State& s, const Assembled& a, bool prog, float mid[3], float& reach);
    bool InEffekseerSpot(const float pos[3], float size) {
        if (efk_spots_frame_ != presents_) {
            efk_spots_frame_ = presents_;
            efk_spots_.clear();
            if (efk_) efk_->Spots(efk_spots_);
        }
        for (const effekseer::Spot& e : efk_spots_) {
            float d2 = 0;
            for (int c = 0; c < 3; c++) d2 += (e.pos[c] - pos[c]) * (e.pos[c] - pos[c]);
            const float reach = e.radius + size * 0.5f;
            if (d2 < reach * reach) return true;
        }
        return false;
    }
    DXGI_FORMAT efk_fmt_ = DXGI_FORMAT_UNKNOWN;
    bool efk_failed_ = false;
    double efk_clock_ = -1;
    // the scene Effekseer reads (EffekseerScene): the frame copied (its distortion) and its depth as R32_FLOAT (its
    // soft particles); simultaneous access, so they are back in COMMON whenever a command list has run
    ComPtr<ID3D12Resource> efk_bg_, efk_depth_;
    // the frame as Effekseer left it, copied to be read back over it (EffekseerSanitize)
    ComPtr<ID3D12Resource> efk_fix_;
    uint32_t efk_fix_w_ = 0, efk_fix_h_ = 0;
    DXGI_FORMAT efk_fix_fmt_ = DXGI_FORMAT_UNKNOWN;
    void EffekseerSanitize(Target& rt);
    bool FixCopy(Target& rt);          // efk_fix_ made for rt and holding a copy of it (rt left a render target)
    void UpscaleSanitize(Target& rt);  // the upscaler's input held to 0 to 1 and made finite
    bool up_fmt_logged_ = false;
    uint32_t efk_scene_w_ = 0, efk_scene_h_ = 0;
    DXGI_FORMAT efk_bg_fmt_ = DXGI_FORMAT_UNKNOWN;
    uint64_t efk_scene_frame_ = ~uint64_t(0);
    uint64_t efk_drawn_frame_ = ~uint64_t(0);
    // the game's tracers as ModernCapture took them, logged every 10 s while any are drawn
    // a tracer drawn as the game builds it (its strip, turned to the camera by the game, seen fine from behind the
    // guns, as the vanilla particles show), only shaded as a burning round; rebuilt facing the camera in vsquad
    // instead, from its middle, axis and width, every tracer fired ahead was lost
    static constexpr bool kRebuildTracers = false;
    // the modern system's particle draws (the families it replaces) not drawn by it: dropped (none of the game's
    // shown: before the system was ready, after the upscale, the frame's quads full), or left to the game, with why
    struct VanillaDiag {
        uint32_t dropped = 0, left = 0;
        const char* why_dropped = "";
        const char* why_left = "";
        const char* family = "";  // the last skipped for quads it cannot read
    } van_;
    struct TracerDiag {
        uint32_t draws = 0, quads = 0, rebuilt = 0, widthless = 0, bad = 0, left = 0, added = 0, blended = 0;
        // how bright the game makes them (its vertex colour times alpha, the brightest channel) seen end on (within
        // about 25 degrees of the line of sight) and side on: a game that fades its strips edge on leaves none to see
        uint32_t end_n = 0, side_n = 0;
        float end_lum = 0, side_lum = 0;
        // how far off (under 50, 200, 800 units, beyond) and how long (half its length, summed; the longest)
        uint32_t span[4] = {};
        float half_sum = 0, half_max = 0, width_sum = 0, width_min = 1e9f;
        // the last one's texture stage 0 (colour op, args; alpha op, args), texture factor, programs, picture
        uint32_t cop = 0, ca1 = 0, ca2 = 0, aop = 0, aa1 = 0, aa2 = 0, tf = 0;
        bool vprog = false, pshader = false;
        float tex_col[3] = {}, tex_alpha = 0, tex_cover = 0;
        const char* why = "";
        uint64_t logged = 0;
    } trd_;
    bool TracerLeft(bool tracer, const char* why) {  // a tracer draw left to the game: counted, false
        if (tracer) trd_.left++, trd_.why = why;  // (the modern system's own count: skip, in ModernCapture)
        return false;
    }  // the present Effekseer last drew in (EffekseerApply: once a present)
    bool EffekseerScene(Target& rt, Target& ds);
    bool ModernCapture(const State& s, const Assembled& a, const DrawShaders& sh, const PsoKey& k,
                       const DrawTextures& stages, bool glow_sprite);
    bool ModernInit(uint32_t capacity);
    ID3D12PipelineState* ModernPipeline(uint32_t kind, DXGI_FORMAT fmt);
    // stage 0: all of it after the upscale; 1: before it (simulation, volumes, haze, fluid); 2: after it (the light)
    void ModernParticlesApply(int stage);
    void EffekseerApply();
    bool EffekseerMake(DXGI_FORMAT fmt);
    void EffekseerPreload(const Target& front);
    bool EnsureBloomTargets(uint32_t width, uint32_t height);
    Surface fx_last_rt_, fx_last_zs_;
    bool fx_occluded_ = false;
    void FxSmooth();
    uint32_t fx_fires_ = 0;
    std::unique_ptr<struct HudGroups> hud_groups_;  // the HUD's elements this frame and the last (HudFit)
    uint32_t world_draws_ = 0;  // this frame's 3D draws to a target of the frame's size (HudFit's pictures)  // of this frame's effects, alpha blended fire (the rest additive)
    struct FxFrame {
        bool have = false, applied = false;
        Surface rt, zs;
    } fx_frame_;
    // spray and lens water (gpu/spray.h): objects low over the sea from the world's draws, their plumes after the
    // world at the render size (SprayApply); the game's droplet draws skipped for the lens pass after the upscale
    uint32_t game_shadow_map_ = 0;    // the game's 256x256 shadow map (guest address), its casters skipped
    uint64_t game_shadow_frame_ = 0;  // presents_ when they last were
    Spray spray_;
    AircraftWaterWake aircraft_water_wake_;
    uint64_t aircraft_water_wake_frame_ = ~uint64_t(0);
    struct {
        bool have = false, applied = false, lens = false, debris = false;
        Surface rt, zs;
        float sun[3] = {0, 1, 0}, sun_col[3] = {1, 1, 1}, ambient[3] = {0.3f, 0.3f, 0.3f};
    } spray_frame_;
    ComPtr<ID3D12Resource> spray_tex_;  // Spray::kSegments x 3 RGBA32F texels
    D3D12_RESOURCE_STATES spray_tex_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    float lens_wet_ = 0, lens_fresh_ = 0, lens_game_ = 0, lens_game_last_ = 0, lens_speed_ = 0, lens_add_last_ = 0;
    float lens_eye_[3] = {};
    bool lens_have_eye_ = false;
    void SprayCollect(const State& s, const Assembled& a, const DrawShaders& sh);
    void SprayApply();
    void LensApply();
    // the camera's effects (gpu/post_fx.h): contrails, motion blur, bloom, god rays, lens flare, auto exposure, after
    // the upscale and before the lens water. The bloom's levels (post_lv_, half size down to 1/64), its way back up
    // (post_up_), the god rays (post_rays_) and the exposure (two 1 x 1, last frame's and this one's) have their
    // views at kRtvCount + kFrames + 7 onward
    struct PostFrame {
        bool have = false, applied = false;
        Surface rt, zs;
        float sun[3] = {0, 1, 0}, sun_col[3] = {1, 1, 1}, ambient[3] = {0.3f, 0.3f, 0.3f};
    } post_frame_;
    Contrails contrails_;
    ComPtr<ID3D12Resource> contrail_tex_;  // Contrails::kSegments x 3 RGBA32F texels
    D3D12_RESOURCE_STATES contrail_tex_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    UpTex post_lv_[6], post_up_[4], post_rays_, post_exp_[2], post_focus_[2];
    int post_exp_i_ = 0, post_focus_i_ = 0;
    double dof_flight_until_ = 0;  // no depth of field until then: the camera follows a plane in flight
    ComPtr<ID3D12Resource> haze_tex_;  // kHazes x 2 RGBA32F texels
    D3D12_RESOURCE_STATES haze_tex_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    static constexpr uint32_t kHazes = 16;
    float rain_amount_ = 0;
    RainMotion rain_motion_;
    Lightning lightning_;
    // for every draw (DrawConstants::sunfx, sunfx2): the sun on screen, the surface detail and smoke strengths, the
    // sun's colour and how much the camera faces it; from the last frame's camera
    float post_sunfx_[4] = {0, -1, 0, 0}, post_sunfx2_[4] = {1, 1, 1, 0};
    float post_prev_vp_[16] = {}, post_prev_eye_[3] = {}, post_prev_fwd_[3] = {};
    bool post_have_prev_ = false, post_logged_ = false;
    bool PostFxWanted() const;
    void PostCollect(const State& s, const DrawShaders& sh);
    void PostFxApply();
    // soft particles: a copy of the depth buffer the blended effects read (t4), made at the first such draw of a
    // frame and again when the world has written depth since, at most kSoftCopies times a frame
    static constexpr uint32_t kSoftCopies = 4;
    ComPtr<ID3D12Resource> soft_tex_;
    D3D12_RESOURCE_STATES soft_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    uint32_t soft_w_ = 0, soft_h_ = 0, soft_slot_ = 0, soft_copies_ = 0, soft_draws_ = 0;
    uint32_t soft_kinds_[2] = {}, soft_other_ = 0;  // for the log: blended effects made soft, not; a blend left
    uint64_t soft_frame_ = ~0ull, soft_writes_ = ~0ull, depth_writes_ = 0;
    const Target* soft_src_ = nullptr;
    bool soft_logged_ = false;
    void BindSoftDepth();
    // material maps (PixelKey::material): the material target the draws write for the effect lights, at the render
    // size (R32G32B32A32_UINT: the bumped normal, roughness and metallic, the depth), cleared at the frame's first
    static constexpr DXGI_FORMAT kMaterialFormat = DXGI_FORMAT_R32G32B32A32_UINT;
    static constexpr uint32_t kMaterialRtv = kRtvCount + kFrames + 7 + 16;  // after the propeller layer's
    ComPtr<ID3D12Resource> mat_tex_;
    D3D12_RESOURCE_STATES mat_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
    uint32_t mat_w_ = 0, mat_h_ = 0;
    uint64_t mat_frame_ = ~0ull;           // the frame it was cleared in
    float mat_cam_[6][4] = {};             // DrawConstants::matcam of the frame (the next frame's draws)
    // tall grass (gpu/grass_blades.h): the mask the ground cover's draws write at the render size, cleared at the
    // frame's first; after the world (GrassApply) the mask goes into the world field (grass_field_, kept from frame
    // to frame; grass_best_ the field's pass's scratch) and the mesh shaders draw the blades from the field
    ComPtr<ID3D12Resource> grass_tex_, grass_field_, grass_best_;
    D3D12_RESOURCE_STATES grass_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_STATES grass_field_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES grass_best_state_ = D3D12_RESOURCE_STATE_COMMON;
    // the surfaces (walls, cliffs, overhangs: grass_blades.h cssurf): the hash's slots, their tags, the nearest
    // pixels' keys
    ComPtr<ID3D12Resource> grass_surf_, grass_surf_tag_, grass_surf_best_;
    D3D12_RESOURCE_STATES grass_surf_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES grass_surf_tag_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES grass_surf_best_state_ = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12RootSignature> grass_cs_root_, grass_root_;
    ComPtr<ID3D12PipelineState> grass_clear_cs_, grass_field_cs_, grass_valid_cs_;
    ComPtr<ID3D12PipelineState> grass_sclear_cs_, grass_surf_cs_, grass_surfw_cs_, grass_svalid_cs_;
    std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> grass_psos_;  // by the target's format and the pass
    // the field emptied before its next pass (made, or the camera jumped: a new level or a cut)
    bool grass_field_reset_ = true;
    float grass_field_eye_[3] = {};
    // a mesh shader pipeline (AS, MS and the PS of d, its other states too); null when it cannot be made
    ComPtr<ID3D12PipelineState> MeshPipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, ID3DBlob* as, ID3DBlob* ms);
    // the blades' mesh draws for the kinds on (moss first, under the grass), on the bound targets: the ground's rings
    // by rings, the surfaces' slots by surfs
    void GrassDispatch(D3D12_GPU_VIRTUAL_ADDRESS cb, bool grass, bool moss, uint32_t grass_top, uint32_t moss_top,
                       ID3D12PipelineState* rings, ID3D12PipelineState* surfs);
    bool grass_failed_ = false;
    uint32_t grass_w_ = 0, grass_h_ = 0;
    // the blades' flag (at the mask's size): where a blade was drawn this frame (grass_flag_frame_) and the ground's
    // normal under it, for the RT shadows and the occlusion and bounce light, which take that normal for the blades and
    // the ground between them instead of rebuilding one from the depth (it turns with the view among blades a pixel
    // or two wide)
    ComPtr<ID3D12Resource> grass_flag_;
    D3D12_RESOURCE_STATES grass_flag_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
    uint64_t grass_flag_frame_ = ~0ull;
    ComPtr<ID3D12PipelineState> grass_debug_pso_;  // grass_debug's view of the field
    bool grass_debug_failed_ = false;
    static constexpr DXGI_FORMAT kGrassFlagFormat = DXGI_FORMAT_R8G8B8A8_UNORM;  // rgb the ground's normal, a coverage
    // the flag's view at cpu, a null one when no blade was drawn into this frame's w x h world (it reads 0); the
    // flag left in PIXEL_SHADER_RESOURCE
    void GrassFlagView(D3D12_CPU_DESCRIPTOR_HANDLE cpu, uint32_t w, uint32_t h);
    struct {
        bool have = false, applied = false;
        Surface rt, zs;
    } grass_frame_;
    // the wind the grass, the moss and the painted blades move in (gpu/wind.h), stepped once a frame, and the
    // explosions they rock in, kept for 4 s (shocks_ holds them for 0.7)
    WindModel wind_;
    LevelWind level_wind_;
    uint64_t wind_tick_ = ~0ull;
    uint32_t wind_seed_ = 0, wind_seed_next_ = 0, wind_seed_frames_ = 0;
    struct GrassBlast {
        float pos[3], size;
        double birth;
    };
    std::vector<GrassBlast> grass_blasts_;
    double wind_anim_ = -1, cloud_off_[2] = {0, 0};
    float cloud_dir_[2] = {0.8f, 0.6f};
    void WindTick();
    bool GrassBegin(const State& s);
    bool GrassInit();
    // the blades' DXIL, compiled (or read from the disk cache) on a worker: AS, MS, psmain, psedge, MS and PS of the
    // motion pass, then the surfaces' AS, MS and motion MS; false until it is in (or when it failed)
    static constexpr size_t kGrassBlobs = 9;
    std::future<std::array<ComPtr<ID3DBlob>, kGrassBlobs>> grass_job_;
    std::array<ComPtr<ID3DBlob>, kGrassBlobs> grass_blobs_;
    bool grass_blobs_ready_ = false;
    bool GrassBlobsReady();
    ID3D12PipelineState* GrassPipeline(DXGI_FORMAT fmt, bool edges, bool surfaces = false);
    void GrassApply();
    // the blades' own motion for the upscalers (grass_blades.h vsmotion): last frame's camera and time, and what this
    // frame's draw needs to be drawn again into the motion target
    float grass_prev_vp_[16] = {}, grass_prev_eye_[3] = {};
    double grass_prev_time_ = 0;
    uint64_t grass_prev_present_ = ~0ull;
    struct {
        uint64_t frame = ~0ull;
        D3D12_GPU_VIRTUAL_ADDRESS cb = 0;
        ID3D12Resource* depth = nullptr;
        bool grass = false, moss = false;
        uint32_t grass_top = 0, moss_top = 0;  // the kinds' top rings
        uint32_t srv = 0;  // the frame's mask (the blades' Grounded test drops the same blades)
    } grass_motion_;
    ComPtr<ID3D12PipelineState> grass_motion_pso_, grass_motion_surf_pso_;
    bool grass_motion_failed_ = false;
    void GrassMotion(Target& ds, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h);
    bool mat_cam_ok_ = false;
    // the planes' wakes (UpdateWakes): each one's path of the last seconds, as segments of stirred air, the
    // strongest of them (DrawConstants::wake) moving the next frame's blended effects
    struct WakePoint {
        float pos[3];
        float speed;
        double t;
    };
    struct WakeTrail {
        std::deque<WakePoint> pts;
        float last[3] = {}, vel[3] = {};
        float size = 0;
        bool have = false, seen = false;
    };
    std::unordered_map<uint64_t, WakeTrail> wakes_;
    // every unit's place and velocity, tracked by the particles once a frame from the aircraft snapshot (whatever the
    // wakes' settings and distance): what a particle born on one moves with
    struct MpCraft {
        float pos[3] = {}, vel[3] = {};
        float size = 0;
        uint64_t frame = 0;
        bool moving = false;  // its velocity measured
    };
    std::unordered_map<uint32_t, MpCraft> mp_crafts_;
    uint64_t mp_crafts_frame_ = ~0ull;
    void TrackCrafts() {
        if (mp_crafts_frame_ == presents_) return;
        mp_crafts_frame_ = presents_;
        const size_t n = CraftSnapshot();
        const float dt = float(std::clamp(anim_dt_, 1e-3, 0.1));
        for (size_t i = 0; i < n; i++) {
            const Craft& cr = craft_snapshot_[i];
            MpCraft& m = mp_crafts_[cr.id];
            const bool known = m.frame && m.frame + 1 == presents_;
            float v[3], v2 = 0;
            for (int c = 0; c < 3; c++) v[c] = (cr.pos[c] - m.pos[c]) / dt, v2 += v[c] * v[c];
            if (!known || v2 > 600.0f * 600.0f) {  // new, lost a frame, or a jump (a respawn)
                for (float& x : m.vel) x = 0;
                m.moving = false;
            } else {
                for (int c = 0; c < 3; c++) m.vel[c] = m.moving ? m.vel[c] + (v[c] - m.vel[c]) * 0.5f : v[c];
                m.moving = true;
            }
            for (int c = 0; c < 3; c++) m.pos[c] = cr.pos[c];
            m.size = cr.size;
            m.frame = presents_;
        }
        std::erase_if(mp_crafts_, [&](const auto& kv) { return kv.second.frame + 2 < presents_; });
    }
    // the velocity of the flying aircraft p is on (a gun's muzzle flash, an engine fire); null when it is on none, or
    // on one barely moving
    const float* CarrierVelocity(const float p[3]) {
        TrackCrafts();
        const float* best = nullptr;
        float score = 1;
        for (const auto& [id, m] : mp_crafts_) {
            if (!m.moving || m.frame != presents_) continue;
            const float r = std::clamp(m.size * 0.7f, 6.0f, 40.0f);
            float d2 = 0, v2 = 0;
            for (int c = 0; c < 3; c++) d2 += (p[c] - m.pos[c]) * (p[c] - m.pos[c]), v2 += m.vel[c] * m.vel[c];
            if (v2 < 9.0f) continue;
            if (d2 / (r * r) < score) score = d2 / (r * r), best = m.vel;
        }
        return best;
    }
    airflow::Assets air_assets_;
    uint64_t air_collect_frame_=UINT64_MAX;
    uint32_t air_collect_count_=0;
    void AirAssetCollect(const State& s,const Assembled& a);
    float wake_c_[kWakeRows][4] = {};
    airflow::Volume air_volume_{};
    float wake_camera_[6][4] = {};
    bool wake_camera_ok_ = false;
    uint64_t wake_updated_ = UINT64_MAX;
    double wake_time_ = -1;
    int wake_region_ = -1;
    void PrepareAirWake(const float vp[16], const float eye[3]);
    uint64_t wake_frame_ = 0;  // presents_ + 1 when wake_c_ was made, 0 never
    uint32_t wake_draws_ = 0, wake_segs_seen_ = 0;
    // The guest unit reader also updates its orientation-discovery history.
    // Sample once per real present, then give every effect the same snapshot.
    std::array<Craft, 512> craft_snapshot_{};
    uint64_t craft_snapshot_present_ = UINT64_MAX;
    size_t craft_snapshot_count_ = 0;
    size_t CraftSnapshot();
    void UpdateWakes(const float eye[3], float dt);
    uint32_t mat_draws_ = 0, mat_maps_seen_ = 0;
    bool mat_logged_ = false;
    bool MaterialBegin();                  // the target for bound_rt_'s size, cleared once a frame; false: none
    void BindMaterialMap(const Tex& m);    // t4
    // the game's boost shimmer quad, skipped: the modern heat haze and speed blur in its place (kBoostHlsl)
    void BoostApply(const State& s, const Assembled& a);
    uint64_t boost_blur_frame_ = ~0ull;  // the frame the speed blur was drawn in (once a frame)
    bool boost_logged_ = false;
    // the chase camera's speed (units a second), smoothed over about a quarter second, once a frame: the plane's own
    // speed, which differs from plane to plane, sets how strong the boost's speed blur is
    void CameraSpeedUpdate();
    float cam_speed_ = 0;
    float cam_eye_[3] = {};
    bool cam_have_ = false;
    uint64_t cam_frame_ = ~0ull;
    double boost_log_at_ = 0;  // the next boost speed line in the log
    // the player's boost, in step with the button: the game fades its shimmer out over about a second after the
    // boost ends, which kept the blur and haze going that long. Once the fade starts (the shimmer below its peak)
    // they go in about a tenth of a second; boost_env_ is that envelope, 0 to 1
    float boost_env_ = 0, boost_peak_ = 0;
    uint64_t boost_env_frame_ = ~0ull;
    void LensDroplets(const Assembled& a);
    bool WorldCamera(float vp[16], float inv[16], float eye[3]) const;
    bool UploadRow(ComPtr<ID3D12Resource>& tex, D3D12_RESOURCE_STATES& state, const float* data, uint32_t texels);
    static constexpr uint32_t kFxLights = 48;
    ComPtr<ID3D12Resource> fx_tex_;  // kFxLights x 2 RGBA32F texels
    D3D12_RESOURCE_STATES fx_tex_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    GpuTimer fx_timer_, post_timer_, env_timer_;
    // the frame's own GPU work (its command list, from its reset to its submit at the present) and the grass'; the
    // frame timer's period is the GPU's whole frame, so the difference is what runs between: the frame generator's
    // in-between frames and the present
    GpuTimer frame_timer_, grass_timer_;
    // the grass's load guard (GrassLoad): a step of kGrassLoads, cutting the blades' density and reach when their GPU
    // time runs long, so too much grass (high density, height and width together) slows the frame instead of
    // hanging the GPU until Windows removes the device
    uint32_t grass_step_ = 0, grass_seen_ = 0, grass_over_ = 0, grass_under_ = 0, grass_cuts_ = 0;
    float grass_worst_ms_ = 0;
    uint64_t grass_load_log_ = 0;
    bool frame_timed_ = false, grass_timed_ = false;
    bool post_timed_=false, env_timed_=false;
    void FxCollect(const State& s, const Assembled& a, const DrawShaders& sh, const PsoKey& k);
    bool FxAdd(const FxLight& l);
    // the game's glows, by their marks in order with the draws (GlowMark): the draws of a glow's sprite, its size, and
    // its light, taken when its sprite is drawn (its colour as drawn, GlowTint) or at the next mark
    bool glow_drawing_ = false, glow_next_ = false;
    float glow_size_ = 0;
    GlowLight glow_pending_{};
    bool glow_pending_have_ = false;
    std::vector<GlowLight> stream_glows_;
    uint32_t glow_tints_logged_ = 0;
    void GlowFlush() {
        if (glow_pending_have_ && stream_glows_.size() < 1024) stream_glows_.push_back(glow_pending_);
        glow_pending_have_ = false;
    }
    void GlowTint(const State& s, const Assembled& a);
    uint32_t volume_draws_ = 0;  // 3D particle draws since the last log
    // blended world effects left as drawn (not turned into volumes): how many, the first one's blend and why
    uint32_t volume_skipped_ = 0, volume_skip_blend_ = 0, volume_skip_why_ = 0, volume_next_log_ = 200;
    // of those skipped, the ones blended as effects are (additive or over) kept by: 0 a render target, 1 a movie,
    // 2 shore water, 3 propwash, 4 foliage, 5 a propeller disc, 6 a colour write mask, 7 not an add blend op
    uint32_t volume_fx_kept_ = 0, volume_fx_why_ = 0;
    uint32_t volume_kinds_[11] = {};  // of them by ParticleVolume's mode
    // the same by the sprite's texture: what each became (or why it stayed 2D), for the log
    struct VolumeTexStat {
        uint32_t w = 0, h = 0, draws = 0, flat = 0;
        uint8_t mode = 0, sub = 0, warm = 0, add = 0, table = 0, swap = 0;
        uint32_t why = 0;  // left 2D: the reasons' bits (as volume_skip_why_, and 16 a cloud puff left to the sky)
    };
    std::unordered_map<uint64_t, VolumeTexStat> volume_tex_;
    void VolumeTexNote(const State& s, bool made, float mode, float sub, float warm, bool add, uint32_t why);
    void VolumeTexLog();
    // a texture by its data address alone, a P8 texture's (keyed with its palette) too: the key found remembered, a
    // miss for 30 frames, instead of a walk through every texture for each effect drawn
    struct TexByDataEntry {
        uint64_t key = 0;
        uint64_t miss_at = 0;
    };
    std::unordered_map<uint32_t, TexByDataEntry> tex_by_data_;
    const Tex* TexByData(uint32_t data) {
        auto it = textures_.find(uint64_t(data));
        if (it != textures_.end()) return &it->second;
        if (tex_by_data_.size() > 8192) tex_by_data_.clear();
        TexByDataEntry& e = tex_by_data_[data];
        if (e.key) {
            auto f = textures_.find(e.key);
            if (f != textures_.end()) return &f->second;
        } else if (e.miss_at && presents_ - e.miss_at < 30) {
            return nullptr;
        }
        e = {};
        const Tex* found = nullptr;
        for (auto& [key, t] : textures_)
            if (uint32_t(key) == data) e.key = key, found = &t;
        if (!found) e.miss_at = presents_ + 1;
        return found;
    }
    // 3D particles (PixelKey::volume): the frame's camera, time, wind drift and light, once a frame
    uint64_t pvol_frame_ = ~0ull;
    bool pvol_ok_ = false;
    float pvol_[17][4] = {};
    double pvol_drift_[3] = {};
    double pvol_last_ = 0;
    // the frame's camera taken from its own draws (the menus' hangar has no sky or upscaler record of one)
    uint64_t pvcam_frame_ = ~0ull;
    float pvcam_inv_[16] = {}, pvcam_vp_[16] = {}, pvcam_eye_[3] = {};
    void PvolCamera(const State& s);
    bool PvolFrame() {
        if (pvol_frame_ == presents_) return pvol_ok_;
        pvol_frame_ = presents_;
        const app::Settings& st = app::Get();
        float vp[16], inv[16], eye[3];
        bool cam = false;
        if (pvcam_frame_ == presents_) {
            std::memcpy(inv, pvcam_inv_, sizeof(inv));
            std::memcpy(vp, pvcam_vp_, sizeof(vp));
            std::memcpy(eye, pvcam_eye_, sizeof(eye));
            cam = true;
        } else {
            cam = WorldCamera(vp, inv, eye);
        }
        pvol_ok_ = st.particles_3d && app::ParticlesEnhanced() && st.particles_3d_strength > 0 && g_reversed_depth && cam;
        if (!pvol_ok_) return false;
        // the camera as the sprites are drawn: jittered for the temporal upscaler (before it, at the render size).
        // Without it each pixel's place in the world was off by this frame's jitter, so every puff's middle, size and
        // shape moved a little each frame, and the upscaler, finding nothing settle, drew a mesh of dots and streaks
        if (up_ratio_ > 0 && !up_frame_.applied) {
            float jvp[16], jinv[16];
            depth_precision::JitterProjection(vp, jitter_clip_[0], jitter_clip_[1], jvp);
            if (Invert4(jvp, jinv)) {
                std::memcpy(vp, jvp, sizeof(jvp));
                std::memcpy(inv, jinv, sizeof(jinv));
            }
        }
        std::memcpy(pvol_[0], inv, sizeof(inv));
        // the wind carries the noise: its drift summed frame by frame, so a turn of the wind turns it smoothly
        WindTick();
        const double now = anim_seconds_;
        const double dt = std::clamp(now - pvol_last_, 0.0, 0.1);
        pvol_last_ = now;
        const float gusty = wind_.Speed() * (1.0f + wind_.GustNow(std::fmod(now, 6283.185307179586))) * 1.5f;
        pvol_drift_[0] = std::fmod(pvol_drift_[0] + wind_.Dir()[0] * gusty * dt, 20000.0);
        pvol_drift_[2] = std::fmod(pvol_drift_[2] + wind_.Dir()[1] * gusty * dt, 20000.0);
        pvol_[4][0] = eye[0], pvol_[4][1] = eye[1], pvol_[4][2] = eye[2];
        pvol_[4][3] = float(std::fmod(now, 1000.0));
        pvol_[5][0] = float(pvol_drift_[0]), pvol_[5][1] = 0, pvol_[5][2] = float(pvol_drift_[2]);
        std::memcpy(pvol_[12], vp, sizeof(vp));
        pvol_[16][0] = wind_.Dir()[0] * gusty, pvol_[16][1] = 0, pvol_[16][2] = wind_.Dir()[1] * gusty;
        pvol_[16][3] = 0;
        pvol_[5][3] = float(std::min(st.particles_3d_strength, 100u)) / 100.0f;
        float sun[3] = {0, 1, 0}, sc[3] = {0.55f, 0.53f, 0.48f}, amb[3] = {0.30f, 0.33f, 0.38f};
        bool sun_ok = false;
        if (rts_frame_.sun_valid) {
            const float* l = rts_frame_.p.sun;
            const float len = std::sqrt(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
            if (len > 1e-6f) {
                for (int i = 0; i < 3; i++) {
                    sun[i] = l[i] / len;
                    sc[i] = std::pow(std::clamp(rts_frame_.sun_col[i], 0.0f, 1.0f), 2.2f);
                    amb[i] = std::pow(std::clamp(rts_frame_.ambient[i], 0.0f, 1.0f), 2.2f);
                }
                sun_ok = true;
            }
        }
        for (int i = 0; i < 3; i++) pvol_[8][i] = sun[i], pvol_[9][i] = sc[i], pvol_[10][i] = amb[i];
        pvol_[8][3] = sun_ok ? 1.0f : 0.0f;
        return true;
    }
    void FxGlows();
    std::vector<GlowLight> fx_glows_;
    uint32_t fx_glow_count_ = 0;
    uint32_t fx_glow_kinds_[2] = {};  // this frame's lit glows: lamps tested for being hidden, other glows
    uint32_t fx_glow_seen_[2] = {};   // the game's glows drawn since the last log, of each kind
    void FxApply();
    struct RtFrame {
        bool have = false, applied = false, sun_valid = false;
        const char* failure = "world camera not collected";
        uint32_t late_draws = 0;
        Surface rt, zs;     // the world's colour and depth targets
        RtShadows::Params p{};
        float sun_col[3] = {1, 1, 1}, ambient[3] = {0.3f, 0.3f, 0.3f};  // c5 c6
    } rts_frame_;
    uint32_t rt_grace_peak_ = 0;
    uint32_t rt_drawn_frames_ = 0, rt_missing_frames_ = 0, rt_late_frames_ = 0, rt_failure_reports_ = 0;
    void RtCollect(const State& s, const Assembled& a, const Assembled& coast, const DrawShaders& sh, const PsoKey& k, const PixelKey& pk,
                   const DrawTextures& stages);
    void RtApply();
    void MenuLight();  // the front end's backdrops: shadows from a lamp past the screen's top right
    // a draw whose vertex program moves its vertices (a waving banner or flag): their model space positions as drawn,
    // for the ray traced scene; null for a program that only transforms them (nearly all)
    const std::vector<float>* MovedPositions(const State& s, const Assembled& a);
    struct MovedProgram {
        std::unique_ptr<ProgramPosition> eval;
        bool moves = false;
        uint64_t checked = 0;  // the present it was last tested at
    };
    std::unordered_map<uint64_t, MovedProgram> moved_programs_;
    std::vector<float> moved_;
    uint32_t moved_draws_ = 0;
    std::unordered_map<uint64_t, uint32_t> census_dumped_;  // vertex program to draws written to logs\census
    void CensusDump(const State& s, const Assembled& a, uint32_t count);
    void CensusCamera(const State& s, const Assembled& a);
    void ApplySettings();
    ComPtr<ID3D12Resource> Shrink(ID3D12Resource* src, D3D12_RESOURCE_STATES& st, DXGI_FORMAT fmt, uint32_t w,
                                  uint32_t h, const ShrinkOptions& o = {});
    bool ReadBack(ID3D12Resource* res, uint32_t w, uint32_t h, std::vector<uint8_t>& out);
    void CapStep(const Surface& rt);
    // a resource CapSave shrinks to w x h and writes, in state *state, colour times mul
    struct CapImage {
        ID3D12Resource* res;
        D3D12_RESOURCE_STATES* state;
        DXGI_FORMAT fmt;
        uint32_t w;
        uint32_t h;
        float mul = 1;
    };
    void CapSave(const CapImage& img, const char* name);
    void CapSave(Target& t, const char* name);
    // a surface's place in targets_: its key, console size and entry, end when it has none
    struct TargetSlot {
        uint32_t data;
        uint64_t key;
        uint32_t gw;
        uint32_t gh;
        std::unordered_map<uint64_t, Target>::iterator it;
        bool sized;  // the entry is there at the surface's size
    };
    Target* FindTarget(const Surface& s, bool depth);
    Target* EnsureTarget(const Surface& s, bool depth);
    // EnsureTarget's steps, in call order
    TargetSlot FindTargetSlot(const Surface& s, bool depth, uint64_t alt);
    uint64_t SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const;
    bool TargetStale(uint32_t data) const;
    void ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it);
    bool CreateTargetResource(Target& t, const Surface& s);
    bool CreateTargetView(Target& t);
    // UploadTarget, then its step
    void UploadTarget(Target& t, const Surface& s);
    ComPtr<ID3D12Resource> CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h);
    // Clear's arguments past the state
    struct ClearArgs {
        uint32_t count;
        const uint8_t* rects;
        uint32_t flags;
        uint32_t color;
        float z;
        uint32_t stencil;
    };
    void ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<D3D12_RECT>& rs);
    void ClearChannels(Target& t, const float col[4], uint8_t mask, const std::vector<D3D12_RECT>& rs);
    ID3D12PipelineState* EnsureClearPipeline(DXGI_FORMAT rtv, uint8_t mask);
    // Copy's guest lists: count src_rects, dst_points 0 or one per rect
    struct CopyList {
        uint32_t count;
        uint32_t src_rects;
        uint32_t dst_points;
        float kx = 1, ky = 1;  // Copy's src_kx, src_ky
    };
    void CopyByDraw(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state, Target& dst_t,
                    const CopyList& l);
    void CopyByRegion(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state, Target& dst_t,
                      const CopyList& l);
    // the target as a guest sized BGRA copy source, and the shrunk copy that holds it when it is not one already
    struct CopySource {
        ID3D12Resource* res;
        ComPtr<ID3D12Resource> down;
    };
    CopySource PrepareCopySource(Target& t, const ShrinkOptions& o);
    // RecordLate's steps, under late_lock_
    struct Late;
    void ResetLate(Late& l, const Target& t);
    ID3D12Resource* PrepareLateSource(Target& t, Late& l);
    void RecordLateCopy(Late& l, uint32_t slot, ID3D12Resource* src);

    ComPtr<IDXGIFactory4> factory_;
    ComPtr<ID3D12Device> dev_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swap_;
    ComPtr<ID3D12Resource> bb_[kFrames];
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_ = nullptr;
    uint64_t fence_value_ = 0;
    Frame frames_[kFrames];
    uint64_t frame_ = 0;
    // texture view sets made since the descriptor ring last started over, by a hash of their resources and views, to
    // their first slot; resources freed in that time go to the frame's garbage, so no other one takes their address
    std::unordered_map<uint64_t, uint32_t> view_sets_;
    uint64_t view_sets_frame_ = UINT64_MAX;
    // the constants last uploaded in this command list, reused while a draw's are the same; 0 after a submit
    decltype(State::vsc) last_vsc_{};
    D3D12_GPU_VIRTUAL_ADDRESS last_vsc_gpu_ = 0;
    DrawConstants last_dc_{};
    D3D12_GPU_VIRTUAL_ADDRESS last_dc_gpu_ = 0;
    ComPtr<ID3D12GraphicsCommandList> cl_;
    ComPtr<ID3D12DescriptorHeap> srv_heap_;
    ComPtr<ID3D12DescriptorHeap> smp_heap_;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    ComPtr<ID3D12DescriptorHeap> dsv_heap_;
    ComPtr<ID3D12DescriptorHeap> ui_heap_;  // ImGui's font, then the subtitles' atlas
    Subtitles subs_;
    ComPtr<ID3D12Resource> subs_tex_;
    bool subs_ready_ = false;
    uint32_t subs_tries_ = 0;
    uint32_t subs_slot_ = 0;          // the atlas' descriptor in the UI heap: 1 or 2
    uint64_t subs_rescaled_ = 0;      // the present the atlas was last drawn again at
    void SubtitlesSetup();
    void SubtitlesUpload();
    uint32_t srv_inc_ = 0;
    uint32_t smp_inc_ = 0;
    uint32_t rtv_inc_ = 0;
    uint32_t dsv_inc_ = 0;
    std::vector<uint32_t> free_rtv_;
    std::vector<uint32_t> free_dsv_;
    ComPtr<ID3D12RootSignature> root_;
    std::unordered_map<uint64_t, ComPtr<ID3DBlob>> blobs_;
    // a compiled shader into blobs_, never over one already there: draws keep raw pointers to the blobs, and two
    // workers (or a worker and the draw itself) can finish the same source; replacing the first freed it under
    // them (a crash building a pipeline from it). Only a failed compile's empty entry is taken over
    ID3DBlob* KeepBlob(uint64_t hash, const ComPtr<ID3DBlob>& code) {
        auto [it, added] = blobs_.try_emplace(hash, code);
        if (!added && !it->second) it->second = code;
        return it->second.Get();
    }
    uint64_t shaders_compiled_ = 0, shaders_from_disk_ = 0, shaders_logged_ = 0;  // this run, for the log
    // the full-screen passes' shaders compiled into the disk cache on a thread of its own at start, while the intro
    // and menus play, so the first mission does not compile them mid-frame
    static constexpr uint32_t kPreviewFrames = 900;
    uint32_t opening_frames_ = 0;
    uint32_t preview_jobs_ = 0, shader_joins_ = 0;
    double shader_wait_ms_ = 0, pipeline_wait_ms_ = 0;
    uint32_t preview_pipelines_ = 0, pipeline_joins_ = 0;
    void PreviewPipeline(const State&, const Assembled&, const DrawShaders&);
    bool JoinShader(uint64_t key);
    bool shader_warm_ = false;
    size_t loading_pass_ = 0;
    void WarmCameraPass();
    void WarmShaders();
    DeviceCaps caps_;
    bool dxc_ = false;           // DXC, Shader Model 6.0; FXC, Shader Model 5.0, otherwise
    uint32_t compiler_gen_ = 0;  // counts switches to FXC: shaders made before one are another compiler's
    std::unordered_map<uint64_t, uint64_t> shader_src_;  // vertex and pixel program keys to source hash
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> psos_;
    std::unordered_set<uint64_t> retried_psos_;
    std::unordered_map<uint64_t, uint32_t> samplers_;
    uint32_t smp_used_ = 0;
    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint32_t, uint64_t> target_used_;  // target address to the frame it was last used
    std::array<UsedTarget, 4> recent_used_{};
    uint32_t recent_used_next_ = 0;
    DrawBinds binds_;
    using TexturePool = std::unordered_multimap<uint64_t, ComPtr<ID3D12Resource>>;
    std::future<TexturePool> texture_job_;
    std::shared_ptr<const std::string> texture_bundle_;
    TexturePool texture_pool_;
    uint32_t texture_pool_age_ = 0, texture_pool_hits_ = 0;
    void WarmMissionTextures();
    void CollectMissionTextures();
    std::unordered_map<uint64_t, Tex> textures_;  // by data address, a P8 texture's with its palette's above
    std::unordered_map<uint64_t, Tex> pack_textures_;  // texture pack images by key, kept for the run
    Tex movie_tex_;              // the upscaled movie frame drawn in place of the playing movie's (gpu/movies.h)
    uint32_t movie_frame_ = 0;   // its frame number in the replacement file, 0 none
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> blit_psos_;
    Extension* ext_ = nullptr;
    // one frame capture: every draw in a text file, each target as the frame leaves it, the textures it read
    FILE* cap_ = nullptr;
    std::filesystem::path cap_dir_;
    uint32_t cap_i_ = 0;
    uint32_t cap_rt_ = 0;
    std::unordered_set<uint32_t> cap_seen_;
    std::unordered_set<uint64_t> cap_sh_;
    struct CapTex {
        ComPtr<ID3D12Resource> res;
        DXGI_FORMAT fmt;
        uint32_t data;
        uint32_t w;
        uint32_t h;
    };
    std::vector<CapTex> cap_tex_;
    ComPtr<ID3D12Resource> lut_;
    D3D12_RESOURCE_STATES lut_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    uint8_t ramp_[768] = {};
    bool ramp_dirty_ = false;
    bool gamma_ = false;
    Target* bound_rt_ = nullptr;
    Target* bound_ds_ = nullptr;
    Target* draw_rt_ = nullptr;  // the draw's targets, the bound ones go when a texture's copy is drawn
    Target* draw_ds_ = nullptr;
    uint32_t guest_w_ = 640;
    uint32_t guest_h_ = 480;
    uint32_t bb_w_ = 0;
    uint32_t bb_h_ = 0;
    struct Post {
        ComPtr<ID3D12Resource> res;
        uint32_t w = 0, h = 0;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    } post_[2];
    // HDR10 output. The game and the paper-white UI have separate BGRA intermediates.
    static constexpr uint64_t kHdrCheck = 120;
    static constexpr DXGI_FORMAT kHdrFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
    static constexpr uint32_t kHdrUiRtv = kMaterialRtv + 1;
    static constexpr uint32_t kFgWorldRtv = kHdrUiRtv + 1;
    static constexpr uint32_t kExitMaskRtv = kFgWorldRtv + 1;
    static constexpr uint32_t kExitHistoryRtv = kExitMaskRtv + 1;
    static constexpr uint32_t kHazeRtv = kExitHistoryRtv + 1;
    static constexpr uint32_t kGrassRtv = kHazeRtv + 1;  // the tall grass mask (GrassBegin)
    static constexpr uint32_t kGrassFlagRtv = kGrassRtv + 1;  // the blades' flag (GrassBegin)
    static constexpr uint32_t kMpAccRtv = kGrassFlagRtv + 1;  // the modern particles' order independent targets
    static constexpr uint32_t kMpRevRtv = kMpAccRtv + 1;
    static constexpr uint32_t kEfkDepthRtv = kMpRevRtv + 1;  // Effekseer's copy of the scene's depth (EffekseerScene)
    static constexpr uint32_t kReactiveRtv = kEfkDepthRtv + 1;  // the upscaler's reactive mask (ReactiveEnd)
    static constexpr uint32_t kMpCurRtv = kReactiveRtv + 1;     // the blended layer resolved (temporal)
    static constexpr uint32_t kMpHistRtv = kMpCurRtv + 1;       // and its two histories
    static constexpr uint32_t kShotRtv = kMpHistRtv + 2;        // the HDR screenshot (CopyHdrScreenshot)
    static constexpr uint32_t kEfkBgRtv = kShotRtv + 1;        // Effekseer's scene copy drawn (a format it cannot take)
    static constexpr uint32_t kRtvHeapSize = kEfkBgRtv + 1;
    static constexpr DXGI_FORMAT kHazeFormat = DXGI_FORMAT_R16G16_FLOAT;
    PropLayer haze_;
    bool BeginHaze(const State& s);
    bool hdr_ = false; // actual swap chain format, not merely the requested setting
    bool hdr_color_valid_ = true, hdr_wanted_ = false, hdr_failed_ = false;
    bool hdr_metadata_dirty_ = true, hdr_changed_ = false, hdr_fg_reset_pending_ = false;
    uint64_t hdr_retry_after_ = 0;
    HMONITOR hdr_monitor_ = nullptr;
    std::string hdr_mode_;
    float display_peak_ = 0.0f;
    HdrCalibration hdr_calibration_;
    Post sdr_, hdr_ui_;
    bool WantHdr();
    bool MakeHdrTarget(Post& target, uint32_t w, uint32_t h);
    bool SetOutputColorSpace(bool on);
    void UpdateHdrCalibration();
    D3D12_BOX frame_box_{};               // the frame's rectangle in the backbuffer, BlitFrame's last
    ComPtr<ID3D12Resource> shot_;         // the screenshot key: the frame copied out of the backbuffer, saved at the next present
    uint32_t shot_w_ = 0, shot_h_ = 0;
    ComPtr<ID3D12Resource> shot_hdr_;     // HDR output: the same frame as the screen's PQ, R16G16B16A16 (CopyHdrScreenshot)
    UpTex shot_pq_;                       // its whole backbuffer sized pass, released once read back
    float scale_ = 1.0f;    // host pixels per console pixel, down (the render scale)
    // and across: wider on a widescreen output, where the console's 4:3 frame is shown at the output's shape, so the
    // world is drawn at the output's own width rather than 4:3's and stretched (every target, the same two ratios)
    float scale_x_ = 1.0f;
    float aspect_want_ = 0;      // the width scale the window's shape last asked for
    uint64_t aspect_since_ = 0;  // and the present it first asked at
    float WideScaleX(float scale_y) const {
        if (!guest_w_ || !guest_h_) return scale_y;
        return scale_y * float(guest_h_) * app::PresentAspect() / float(guest_w_);
    }
    // surfaces locked without a wait: copies in flight, the newest finished one goes to guest memory
    struct Late {
        ComPtr<ID3D12Resource> rb[kFrames];
        ComPtr<ID3D12Resource> down;
        D3D12_RESOURCE_STATES down_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        uint64_t fence[kFrames] = {};
        uint64_t frame[kFrames] = {};
        uint64_t delivered = 0;
        uint32_t gw = 0;
        uint32_t gh = 0;
        uint32_t row_pitch = 0;
        uint32_t next = 0;
    };
    std::unordered_map<uint32_t, Late> late_;
    std::mutex late_lock_;                      // DeliverLate runs on the title's thread
    std::atomic<uint64_t> presents_seen_{0};    // presents_ for DeliverLate
    std::atomic<uint64_t> present_fence_[kFrames + 1] = {};  // by presents_, for WaitGpuFrame
    Assembled asm_;  // kept between draws for its buffers
    // visibility tests: an occlusion query per counted draw, summed into report memory once the GPU is done
    struct Query {
        uint32_t index;
        float samples_per_pixel;  // host samples one console pixel covers
    };
    struct Report {
        uint32_t va;
        std::vector<Query> queries;
        uint64_t fence;
    };
    ComPtr<ID3D12QueryHeap> query_heap_;
    ComPtr<ID3D12Resource> query_rb_;
    const uint64_t* query_counts_ = nullptr;
    uint32_t query_next_ = 0;
    std::vector<Query> counted_;  // since the last ClearReport
    std::deque<Report> reports_;
    bool tearing_ = false;
    // a waitable swap chain (DXGI's own, no proxy): the frame's start waits until DXGI takes another frame
    HANDLE latency_wait_ = nullptr;
    uint32_t frame_latency_ = 0;
    std::string latency_status_key_;
    uint64_t presents_ = 0;
    double fps_ = 0;
    std::chrono::steady_clock::time_point fps_t_ = std::chrono::steady_clock::now();
    uint64_t fps_n_ = 0;
};

// Under Proton/Wine (Steam Deck, Linux) the shader compiler is Wine's own d3dcompiler_47 unless Microsoft's sits
// beside the exe, and Wine's fails on these shaders (black screen). Log which one loaded; Wine's version or null.
static const char* WineVersion() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto get = ntdll ? reinterpret_cast<const char* (*)()>(GetProcAddress(ntdll, "wine_get_version")) : nullptr;
    return get ? get() : nullptr;
}

static void LogShaderCompiler() {
    wchar_t path[MAX_PATH] = L"?";
    if (HMODULE m = GetModuleHandleW(L"d3dcompiler_47.dll")) GetModuleFileNameW(m, path, MAX_PATH);
    std::u8string u = std::filesystem::path(path).u8string();
    const char* wine = WineVersion();
    LOGR("d3d12: shader compiler %s%s%s", reinterpret_cast<const char*>(u.c_str()), wine ? ", Wine " : "",
         wine ? wine : "");
}

// once, under Wine only: say how to get a shader compiler that works instead of leaving a black screen
static void WarnShaderCompilerUnderWine() {
    static std::atomic<bool> warned{false};
    if (!WineVersion() || warned.exchange(true)) return;
    // no owner window: the window's thread may be waiting on this one
    MessageBoxW(nullptr,
                L"Shaders could not be compiled, so the screen may stay black.\n\n"
                L"Under Proton or Wine (Steam Deck, Linux) the game needs Microsoft's d3dcompiler_47.dll beside "
                L"the game's exe (it comes in the release zip: re-extract it if it is missing), or install "
                L"d3dcompiler_47 into the game's prefix with Protontricks.",
                app::kGame.short_title, MB_ICONWARNING | MB_TOPMOST);
}

bool D3D12Backend::Init(uint32_t width, uint32_t height) {
    g_reversed_depth = true;
    guest_w_ = width;
    guest_h_ = height;
    HWND hwnd = static_cast<HWND>(app::Window());
    if (!CreateDevice()) return false;
    if (!CreateSwapChain(hwnd)) return false;
    CreateHeaps();
    CreateBackBufferViews();
    if (!CreateRootSignature()) return false;
    pso_lib_.Init(dev_.Get());
    g_pso_lib = &pso_lib_;
    CreateFrames();
    CreateGammaLut();
    ImGui_ImplDX12_Init(dev_.Get(), kFrames, DXGI_FORMAT_B8G8R8A8_UNORM, ui_heap_.Get(),
                        ui_heap_->GetCPUDescriptorHandleForHeapStart(), ui_heap_->GetGPUDescriptorHandleForHeapStart());
    LoadSettings();
    auto& lighting = app::Get();
    // QueryCaps ran on the final device, including any adapter fallback.
    raster_active_ = lighting.raster_lighting = !caps_.RayQuery() || lighting.lighting_mode == "raster";
    LogShaderCompiler();
    ChooseShaderCompiler();
    if (dxc::Available()) {
        auto initScene = [this] {
            rts_ = std::make_unique<RtShadows>();
            if (!rts_->Init(dev_.Get(), caps_, [this](ComPtr<ID3D12Resource> r) { Release(std::move(r)); }))
                rts_.reset();
        };
        initScene();
        if (!rts_ && !raster_active_) {
            LOGR("d3d12: DXR scene initialization failed, retrying with raster lighting");
            raster_active_ = lighting.raster_lighting = true;
            initScene();
        }
        if (rts_) rt_timer_.Init(dev_.Get(), queue_.Get());
    }
    LOGR("d3d12: lighting preference %s, ray query support %s, active lighting %s",
         lighting.lighting_mode.c_str(), caps_.RayQuery() ? "yes" : "no",
         !rts_ ? "unavailable" : raster_active_ ? "Raster" : "DXR");
    rts_on_ = rts_ && app::Get().rt_shadows;
    // A library hit can still take tens of milliseconds in the driver. Overlap
    // pipeline creation with the remaining renderer setup, before any draws.
    std::future<void> shadow_job;
    if (rts_on_) {
        bool soft = app::Get().rt_soft_shadows && app::Get().rt_shadow_sun_size > 0;
        shadow_job = std::async(std::launch::async, [this, soft] { rts_->WarmPipelines(kBgra, soft); });
    }
    if (rts_ && !raster_active_) {
        env_ = std::make_unique<EnvReflect>();
        if (!env_->Init(dev_.Get(), caps_, [this](ComPtr<ID3D12Resource> r) { Release(std::move(r)); })) env_.reset();
    }
    LOGR("d3d12: ray traced reflections of the environment maps %s",
         env_ ? (app::Get().rt_reflections ? "on" : "off") : "unavailable");
    if (rts_) {
        rtgi_ = std::make_unique<RtGi>();
        if (!rtgi_->Init(dev_.Get(), queue_.Get(), caps_, [this](ComPtr<ID3D12Resource> r) { Release(std::move(r)); }))
            rtgi_.reset();
    }
    LOGR("d3d12: %s ambient occlusion %s, global illumination %s", raster_active_ ? "raster" : "ray traced",
         rtgi_ ? (app::Get().rt_ao ? "on" : "off") : "unavailable", rtgi_ ? (app::Get().rt_gi ? "on" : "off") : "unavailable");
    LOGR("d3d12: %s shadows %s", raster_active_ ? "cascaded" : "ray traced", rts_on_ ? "on" : rts_ ? "off (F4 turns them on)" : "unavailable");
    PublishRtStatus();
    if (dxc::Available()) {
        sky_ = std::make_unique<ModernSky>();
        if (!sky_->Init(dev_.Get(), queue_.Get(), caps_, [this](ComPtr<ID3D12Resource> r) { Release(std::move(r)); })) sky_.reset();
    }
    sky_on_ = sky_ && app::Get().modern_sky;
    std::future<void> sky_job;
    if (sky_on_) sky_job = std::async(std::launch::async, [this] { sky_->WarmPipelines(kBgra); });
    LOGR("d3d12: modern sky %s", sky_on_ ? "on" : sky_ ? "off (F6 turns it on)" : "unavailable");
    if (dxc::Available()) {
        water_ = std::make_unique<ModernWater>();
        if (!water_->Init(dev_.Get(), queue_.Get(), caps_, [this](ComPtr<ID3D12Resource> r) { Release(std::move(r)); }))
            water_.reset();
    }
    water_on_ = water_ && app::Get().modern_water;
    LOGR("d3d12: modern water %s", water_on_ ? "on" : water_ ? "off (F11 turns it on)" : "unavailable");
    up_timer_.Init(dev_.Get(), queue_.Get());
    fx_timer_.Init(dev_.Get(), queue_.Get());
    post_timer_.Init(dev_.Get(), queue_.Get());
    mp_timer_.Init(dev_.Get(), queue_.Get());
    efk_timer_.Init(dev_.Get(), queue_.Get());
    mp_post_timer_.Init(dev_.Get(), queue_.Get());
    env_timer_.Init(dev_.Get(), queue_.Get());
    frame_timer_.Init(dev_.Get(), queue_.Get());
    grass_timer_.Init(dev_.Get(), queue_.Get());
    auto warm_start = PerfClock::now();
    if (RtGiOn()) rtgi_->WarmPipelines(kBgra);
    if (EnvReflections()) env_->WarmPipelines(kBgra);
    if (water_on_) water_->WarmPipelines(kBgra, Reflections(), raster_active_ && app::Get().raster_planar);
    if (raster_active_ && app::Get().raster_hiz && (RtGiOn() || Reflections()))
        lighting_depth_.Init(dev_.Get());
    if (shadow_job.valid()) shadow_job.get();
    if (sky_job.valid()) sky_job.get();
    LOGR("mission pipelines: completed before first frame, %.1f ms after water setup", PerfMs(warm_start));
    // Compile the actual cinematic blend pipelines before the first native bar draw.
    EnsurePassPipeline(kCinematicHlsl, "psmain", kBgra, 1.0f);
    EnsurePassPipeline(kCinematicHlsl, "psmain", DXGI_FORMAT_R8G8B8A8_UNORM, 1.0f);
    EnsurePassPipeline(kExitHlsl, "measure", kBgra, -1);
    EnsurePassPipeline(kExitHlsl, "restore", kBgra, -1);
    EnsurePassPipeline(kExitHlsl, "remember", kBgra, -1);
    // Opening explosions use a distinct premultiplied PSO and the lighting
    // pass may need the ray-query shader before the first visible frame.
    const auto& effects = app::Get();
    if (effects.effect_lights) {
        EnsurePassPipeline(kFxLightHlsl, "psmain", kBgra, -1);
        if (dxc_ && !raster_active_ && rts_ && RtScene())
            EnsurePassPipeline(kFxLightRtHlsl.c_str(), "psmain", kBgra, -1, "ps_6_5");
        if (effects.explosion_debris) {
            DebrisPipeline(kBgra);
            DebrisPipeline(DXGI_FORMAT_R8G8B8A8_UNORM);
        }
    }
    ApplySettings();  // the upscaler's render scale
    AdvanceJitter();
    if (UpscaleOn()) {
        EnsurePassPipeline(kUpscaleHlsl, "psdepth", DXGI_FORMAT_R32_FLOAT, -1);
        EnsurePassPipeline(kUpscaleHlsl, "psmotion", DXGI_FORMAT_R16G16_FLOAT, -1);
    }
    Begin();
    LOGI("d3d12: %ux%u guest, %ux%u window, render scale %.3f", width, height, bb_w_, bb_h_, scale_);
    return true;
}

bool D3D12Backend::CreateDevice() {
    fault::Configure();
    if (GetEnvironmentVariableW(L"XBE_D3D12_DEBUG", nullptr, 0)) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
    }
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_)))) return false;
    // dedicated GPU first on hybrid laptops
    ComPtr<IDXGIFactory6> f6;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(factory_.As(&f6))) {
        f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    }
    if (!adapter) factory_->EnumAdapters1(0, &adapter);
    if (adapter) {
        DXGI_ADAPTER_DESC1 pre{};
        adapter->GetDesc1(&pre);
        vendor_ = pre.VendorId;
    }
    // DLSS: Streamline is up before the device is made
    const app::Settings& set = app::Get();
    StreamlineBeforeDevice(vendor_, set.upscaler,
                           set.upscaler != "off" && set.frame_generation != "off" &&
                               (set.frame_generator == "auto" || set.frame_generator == "dlss"));
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_))) &&
        FAILED(D3D12CreateDevice((adapter = nullptr).Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_)))) {
        LOGE("d3d12: no device");
        return false;
    }
    DXGI_ADAPTER_DESC1 ad{};
    if (adapter) adapter->GetDesc1(&ad);
    LOGR("D3D12 adapter: %ls", adapter ? ad.Description : L"default");
    if (adapter) WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, stats_gpu_, int(sizeof stats_gpu_), nullptr, nullptr);
    adapter_ = adapter;
    if (!adapter) vendor_ = 0;
    StreamlineSetDevice(dev_.Get(), adapter.Get());
    low_latency::Init(dev_.Get(), vendor_);
    QueryCaps(adapter.Get());
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    // high_priority: the GPU's scheduler runs the game's work ahead of other programs' (read at start)
    if (app::Get().high_priority) qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    if (FAILED(dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_))) && qd.Priority) {
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_));
    }
    ComPtr<IDXGIFactory5> f5;
    BOOL tear = FALSE;
    if (SUCCEEDED(factory_.As(&f5))) f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear));
    tearing_ = tear;
    return true;
}

bool D3D12Backend::CreateSwapChain(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    bb_w_ = std::max<LONG>(rc.right - rc.left, 1);
    bb_h_ = std::max<LONG>(rc.bottom - rc.top, 1);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = bb_w_;
    sd.Height = bb_h_;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrames;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> sc1;
    // frame generation: the generator makes the swap chain (its own, or a proxy for it)
    if (app::Get().frame_generation != "off" && app::Get().upscaler != "off") {
        FrameGenDesc fd{dev_.Get(), queue_.Get(), factory_.Get(), hwnd, sd, vendor_, app::Get().frame_generator};
        fg_ = MakeFrameGen(fd, sc1);
    }
    if (sc1) {
        factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        sc1.As(&swap_);
        return swap_ != nullptr;
    }
    // DXGI's own swap chain (no Streamline or frame generation proxy in between): waitable, so the frame's start waits
    // for DXGI to take another frame and no more than max_frame_latency queue up (input lag)
    const bool waitable = !StreamlineActive();
    if (waitable) sd.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    // DLSS: through Streamline's proxy factory, so the swap chain is its proxy and it sees every present
    ComPtr<IDXGIFactory2> make = factory_;
    if (StreamlineActive()) {
        void* p = factory_.Get();
        factory_->AddRef();
        if (StreamlineUpgrade(&p)) {
            make.Attach(static_cast<IDXGIFactory2*>(p));
            LOGR("streamline: the swap chain is made through its proxy");
        } else {
            factory_->Release();
        }
    }
    if (FAILED(make->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sd, nullptr, nullptr, &sc1))) {
        LOGE("d3d12: no swap chain");
        return false;
    }
    factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    sc1.As(&swap_);
    if (waitable && swap_) {
        frame_latency_ = app::Get().max_frame_latency;
        swap_->SetMaximumFrameLatency(frame_latency_);
        latency_wait_ = swap_->GetFrameLatencyWaitableObject();
        LOGR("d3d12: waitable swap chain, %u frames queued at most", frame_latency_);
    }
    return true;
}

uint32_t D3D12Backend::CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible,
                                  ComPtr<ID3D12DescriptorHeap>& out) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = t;
    hd.NumDescriptors = n;
    hd.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out));
    return dev_->GetDescriptorHandleIncrementSize(t);
}

void D3D12Backend::CreateBackBufferViews() {
    for (int i = 0; i < kFrames; i++) {
        swap_->GetBuffer(i, IID_PPV_ARGS(&bb_[i]));
        dev_->CreateRenderTargetView(bb_[i].Get(), nullptr, Cpu(rtv_heap_.Get(), kRtvCount + i, rtv_inc_));
    }
}

void D3D12Backend::CreateHeaps() {
    srv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvCount, true, srv_heap_);
    smp_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerCount, true, smp_heap_);
    rtv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvHeapSize, false, rtv_heap_);  // includes HDR UI and the cinematic FG scene target

    dsv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvCount, false, dsv_heap_);
    CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, true, ui_heap_);
    for (uint32_t i = kRtvCount; i-- > 0;) free_rtv_.push_back(i);
    for (uint32_t i = kDsvCount; i-- > 0;) free_dsv_.push_back(i);
}

bool D3D12Backend::CreateRootSignature() {
    D3D12_DESCRIPTOR_RANGE ranges[3] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 4;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    ranges[1].NumDescriptors = 4;
    // t4: the soft particles' copy of the depth buffer (PixelKey::soft), set for their draws only
    ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[2].NumDescriptors = 1;
    ranges[2].BaseShaderRegister = 4;
    D3D12_ROOT_PARAMETER params[5] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 1;
    for (int i = 0; i < 3; i++) {
        params[2 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[2 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
        params[2 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 5;
    rsd.pParameters = params;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> rs;
    ComPtr<ID3DBlob> err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &err))) return false;
    dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&root_));
    return true;
}

void D3D12Backend::CreateFrames() {
    for (auto& f : frames_) {
        dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd = BufferDesc(kUploadSize);
        dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&f.upload));
        f.upload->Map(0, nullptr, reinterpret_cast<void**>(&f.map));
    }
    dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].alloc.Get(), nullptr, IID_PPV_ARGS(&cl_));
}

// gamma ramp as a 256 x 1 lookup
void D3D12Backend::CreateGammaLut() {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, 256, 1);
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&lut_));
}

void D3D12Backend::LoadSettings() {
    scale_ = app::RenderScale(guest_h_);
    scale_x_ = WideScaleX(scale_);
    texturedumper::Update();
    meshpack::Update();
    meshpack::PrewarmLooseTerrain();  // move bounded RSM decoding out of the first world/cinematic frame
    ext_ = g_extension.get();
    if (ext_) {
        ext_->Settings();
        ext_->Reset(*this);
    }
}

void D3D12Backend::Begin() {
    ID3D12DescriptorHeap* heaps[] = {srv_heap_.Get(), smp_heap_.Get()};
    cl_->SetDescriptorHeaps(2, heaps);
    cl_->SetGraphicsRootSignature(root_.Get());
    bound_rt_ = bound_ds_ = nullptr;
    binds_ = {};
}

void D3D12Backend::Submit(bool wait) {
    last_vsc_gpu_ = 0;
    last_dc_gpu_ = 0;
    fault::Check(dev_.Get(), cl_->Close(), "command list close");
    ID3D12CommandList* lists[] = {cl_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    fault::Check(dev_.Get(), queue_->Signal(fence_.Get(), ++fence_value_), "queue signal");
    Frame& f = CurrentFrame();
    f.fence = fence_value_;
    if (wait) {
        WaitFence(fence_value_);
        fault::Check(dev_.Get(), f.alloc->Reset(), "allocator reset");
        f.garbage.clear();
        f.used = 0;
        f.mesh_uploads.clear();
        f.srv = 0;
        soft_src_ = nullptr;
        view_sets_.clear();
        fault::Check(dev_.Get(), cl_->Reset(f.alloc.Get(), nullptr), "command list reset");
        Begin();
    }
}

// the GPU is idle after it: every report asked for so far is written, as a title waiting on one expects
void D3D12Backend::Flush() {
    Submit(true);
    DeliverReports();
}

void D3D12Backend::WaitFence(uint64_t value) {
    if (CompletedFence() >= value) return;
    MsScope gpu_ms{frame_gpu_wait_ms_};
    fault::Check(dev_.Get(), fence_->SetEventOnCompletion(value, event_), "fence event");
    if (WaitForSingleObject(event_, INFINITE) != WAIT_OBJECT_0 || CompletedFence() < value)
        fault::Stop(dev_.Get(), E_FAIL, "frame wait");
}

void D3D12Backend::SetFullViewport(uint32_t w, uint32_t h) {
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(w), LONG(h)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &scissor);
    binds_ = {};
}

// one w x h colour target for a Blit, the draw's bound targets forgotten
void D3D12Backend::SetBlitTarget(D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h) {
    cl_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    SetFullViewport(w, h);
}

D3D12Backend::Alloc D3D12Backend::Upload(uint64_t size, uint64_t align) {
    Frame& f = CurrentFrame();
    g_perf.upload += size;
    uint64_t o = (f.used + align - 1) & ~(align - 1);
    if (o + size <= kUploadSize) {
        f.used = o + size;
        return {f.upload.Get(), o, f.map + o, f.upload->GetGPUVirtualAddress() + o};
    }
    // too big for the ring: a buffer of its own, released with the frame
    g_perf.overflow++;
    ComPtr<ID3D12Resource> r;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    constexpr uint64_t kOwnAlign = 0x10000;  // a committed buffer's size granularity
    D3D12_RESOURCE_DESC bd = BufferDesc((size + kOwnAlign - 1) & ~(kOwnAlign - 1));
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                  IID_PPV_ARGS(&r));
    uint8_t* p = nullptr;
    r->Map(0, nullptr, reinterpret_cast<void**>(&p));
    f.garbage.push_back(r);
    return {r.Get(), 0, p, r->GetGPUVirtualAddress()};
}

uint32_t D3D12Backend::AllocSrvSlots(uint32_t n) {
    Frame& f = CurrentFrame();
    const uint32_t per = kSrvCount / kFrames;
    // Mid-pass submission would break existing root tables and upload references.
    if (n > per - f.srv) {
        LOGE("d3d12: SRV range exhausted (%u used, %u requested)", f.srv, n);
        fault::Stop(dev_.Get(), E_OUTOFMEMORY, "descriptor allocation");
    }
    uint32_t i = uint32_t(frame_ % kFrames) * per + f.srv;
    f.srv += n;
    return i;
}

void D3D12Backend::Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) {
    if (cur == want) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur;
    b.Transition.StateAfter = want;
    cl_->ResourceBarrier(1, &b);
    cur = want;
}

// a resized target gives back its view and its resources
void D3D12Backend::ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it) {
    if (bound_rt_ == &it->second || bound_ds_ == &it->second) bound_rt_ = bound_ds_ = nullptr;
    (it->second.depth ? free_dsv_ : free_rtv_).push_back(it->second.view);
    CurrentFrame().garbage.push_back(it->second.res);
    if (it->second.fb) CurrentFrame().garbage.push_back(it->second.fb);
    targets_.erase(it);
}

// the host texture of a new target, at render scale or the extension's
bool D3D12Backend::CreateTargetResource(Target& t, const Surface& s) {
    float sc = scale_;
    if (ext_) ext_->MakeTarget(s, t.depth, t.gw, t.gh, sc, t.fmt);
    const float sx = sc == scale_ ? scale_x_ : sc;  // an extension's own scale stays square
    t.w = std::max(1u, uint32_t(std::lround(t.gw * sx)));
    t.h = std::max(1u, uint32_t(std::lround(t.gh * sc)));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_UNKNOWN, t.w, t.h);
    D3D12_CLEAR_VALUE cv{};
    if (t.depth) {
        td.Format = kDepthTypeless;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        cv.Format = kDepthFormat;
        cv.DepthStencil.Depth = kDepthFar;
        t.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    } else {
        td.Format = t.fmt;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        cv.Format = td.Format;
        t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.state, &cv,
                                                   IID_PPV_ARGS(&t.res)));
}

// a view from the free pool, cleared; false when the pool is empty
bool D3D12Backend::CreateTargetView(Target& t) {
    auto& pool = t.depth ? free_dsv_ : free_rtv_;
    if (pool.empty()) return false;
    t.view = pool.back();
    pool.pop_back();
    if (t.depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = kDepthFormat;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev_->CreateDepthStencilView(t.res.Get(), &dv, Cpu(dsv_heap_.Get(), t.view, dsv_inc_));
        cl_->ClearDepthStencilView(Cpu(dsv_heap_.Get(), t.view, dsv_inc_),
                                   D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, kDepthFar, 0, 0, nullptr);
    } else {
        dev_->CreateRenderTargetView(t.res.Get(), nullptr, Cpu(rtv_heap_.Get(), t.view, rtv_inc_));
        float black[4] = {0, 0, 0, 0};
        cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), black, 0, nullptr);
    }
    return true;
}

// targets_ key of a surface's colour or depth target
uint64_t TargetMapKey(uint32_t data, bool depth) { return uint64_t(data) << 1 | (depth ? 1 : 0); }

// a smaller depth surface's console size, above the address bits
constexpr int kKeyWidthShift = 34;
constexpr int kKeyHeightShift = 48;

// a smaller depth surface laid on the depth buffer's memory is a target of its own
uint64_t D3D12Backend::SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const {
    uint64_t key = TargetMapKey(data, depth);
    bool small_depth = depth && (gw != guest_w_ || gh != guest_h_);
    if (!small_depth) return key;
    return key | uint64_t(gw) << kKeyWidthShift | uint64_t(gh) << kKeyHeightShift;
}

// alt: the extension's bits of the key
D3D12Backend::TargetSlot D3D12Backend::FindTargetSlot(const Surface& s, bool depth, uint64_t alt) {
    TargetSlot slot;
    slot.data = mem::VirtualFromPhysical(s.data);
    SurfaceSize(s, slot.gw, slot.gh);
    slot.key = SizedTargetKey(slot.data, depth, slot.gw, slot.gh) | alt;
    slot.it = targets_.find(slot.key);
    slot.sized = slot.it != targets_.end() && slot.it->second.gw == slot.gw && slot.it->second.gh == slot.gh;
    return slot;
}

// the surface's target at its size, null when there is none
Target* D3D12Backend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint64_t alt = 0;
    if (ext_ && !ext_->TargetKey(s, depth, alt)) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth, alt);
    if (!slot.sized) return nullptr;
    UpdateTargetUsed(slot.data);
    return &slot.it->second;
}

// the surface's target, made again at its size when that changed
Target* D3D12Backend::EnsureTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint64_t alt = 0;
    if (ext_ && !ext_->TargetKey(s, depth, alt)) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth, alt);
    UpdateTargetUsed(slot.data);
    if (slot.sized) return &slot.it->second;
    if (slot.it != targets_.end()) ReleaseTarget(slot.it);
    Target t;
    t.depth = depth;
    t.gw = slot.gw;
    t.gh = slot.gh;
    if (!CreateTargetResource(t, s)) return nullptr;
    g_perf.targets++;
    // an empty pool drops the new resource with t
    if (!CreateTargetView(t)) return nullptr;
    t.data = slot.data;
    t.bytes = GuestPitch(slot.gw) * slot.gh;
    if (depth) t.bytes = slot.gw * slot.gh * 4;
    t.epoch = DirtyEpoch(slot.data);
    t.sig = MemSig(slot.data, t.bytes);
    auto& ref = targets_[slot.key] = std::move(t);
    return &ref;
}

void D3D12Backend::UpdateTargetUsed(uint32_t data) {
    for (const UsedTarget& u : recent_used_) {
        if (u.data == data && u.frame == frame_) return;
    }
    target_used_[data] = frame_;
    recent_used_[recent_used_next_++ % recent_used_.size()] = {data, frame_};
}

bool D3D12Backend::BindTargets(const State& s) {
    Target* rt = EnsureTarget(s.rt, false);
    Target* ds = s.rs[kRsZEnable] || s.rs[kRsStencilEnable] ? EnsureTarget(s.zs, true) : nullptr;
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h)) ds = nullptr;
    if (!rt && !ds) return false;
    if (rt) {
        if (LatchCpuWrite(*rt)) UploadTarget(*rt, s.rt);
        Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rt->drawn = true;
    }
    if (ds) {
        Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        ds->drawn = true;
    }
    if (rt != bound_rt_ || ds != bound_ds_) {
        D3D12_CPU_DESCRIPTOR_HANDLE rh = rt ? Cpu(rtv_heap_.Get(), rt->view, rtv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{};
        D3D12_CPU_DESCRIPTOR_HANDLE dh = ds ? Cpu(dsv_heap_.Get(), ds->view, dsv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{};
        cl_->OMSetRenderTargets(rt ? 1 : 0, rt ? &rh : nullptr, FALSE, ds ? &dh : nullptr);
        bound_rt_ = rt;
        bound_ds_ = ds;
    }
    return true;
}

constexpr uint64_t kDepthCopyKey = ~0ull;  // DepthCopy's pipeline in blit_psos_

// DepthCopy's pipeline, kept in blit_psos_: writes depth only, always passing; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsureDepthCopyPipeline() {
    auto& pso = blit_psos_[kDepthCopyKey];
    if (pso) return pso.Get();
    ID3DBlob *vs, *ps;
    CompileVsPs(kDepthHlsl, "psmain", vs, ps);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature = root_.Get();
    p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    p.SampleMask = UINT_MAX;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.RasterizerState.DepthClipEnable = TRUE;
    p.DepthStencilState.DepthEnable = TRUE;
    p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.DSVFormat = kDepthFormat;
    p.SampleDesc.Count = 1;
    if (FAILED(CreatePipelineCached(dev_.Get(), p, &pso))) return nullptr;
    return pso.Get();
}

// src's depth drawn into dst's depth buffer
void D3D12Backend::DrawDepthCopy(Target& src, Target& dst, ID3D12PipelineState* pso) {
    if (cap_) fprintf(cap_, "%04u depth copy %08X to %08X\n", cap_i_++, src.data, dst.data);
    Transition(src.res.Get(), src.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), dst.view, dsv_inc_);
    cl_->OMSetRenderTargets(0, nullptr, FALSE, &dh);
    SetFullViewport(dst.w, dst.h);
    uint32_t slot = AllocSrvSlots(1);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = kDepthRead;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(src.res.Get(), &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    Alloc cb = Upload(256, 256);
    DrawFullScreen(pso, cb.gpu, slot);
    dst.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

// a depth buffer drawn as colour into another depth buffer's memory: copied as depth
bool D3D12Backend::DepthCopy(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube ||
        d.depth != 1) {
        return false;
    }
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(s.rt, gw, gh);
    auto di = targets_.find(SizedTargetKey(mem::VirtualFromPhysical(s.rt.data), true, gw, gh));
    auto si = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (di == targets_.end() || si == targets_.end() || di == si) return false;
    Target& dst = di->second;
    Target& src = si->second;
    ID3D12PipelineState* pso = EnsureDepthCopyPipeline();
    if (!pso) return false;
    DrawDepthCopy(src, dst, pso);
    return true;
}

// the pixels the CPU changed since the last Sync, opaque, the rest 0; t.read takes them
std::vector<uint8_t> LatchCpuChanges(Target& t) {
    std::vector<uint8_t> px(t.read.size(), 0);
    uint32_t guest_pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* c = guest + size_t(y) * guest_pitch + x * 4;
            size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(c, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], c, 4);
            std::memcpy(&px[i], c, 3);
            px[i + 3] = 255;
        }
    }
    return px;
}

// BGRA pixels into a new w x h texture, left as a shader resource
ComPtr<ID3D12Resource> D3D12Backend::CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w,
                                                        uint32_t h) {
    ComPtr<ID3D12Resource> tex;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, w, h);
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&tex));
    uint32_t row = UploadPitch(w * 4);
    Alloc a = Upload(uint64_t(row) * h, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    for (uint32_t y = 0; y < h; y++) std::memcpy(a.cpu + size_t(y) * row, &px[size_t(y) * pitch], w * 4);
    D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint.Offset = a.off;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, w, h, 1, row};
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(tex.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return tex;
}

// CPU pixels of a color surface into its host target, scaled
void D3D12Backend::UploadTarget(Target& t, const Surface& s) {
    g_perf.rtups++;
    TextureDesc d;
    if (!Describe(s.header, d) || Format(d.format).depth) return;
    std::vector<uint8_t> px;
    uint32_t pitch;
    // after a Sync only the pixels the CPU changed go over the picture, which stays at render scale
    bool over = !t.drawn && d.width == t.gw && d.height == t.gh && t.read.size() == size_t(t.gw) * t.gh * 4;
    if (over) {
        LOG_FIRST(4, "d3d12: CPU pixels drawn over target %08X", t.data);
        pitch = t.gw * 4;
        px = LatchCpuChanges(t);
    } else {
        DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, px, pitch);
    }
    ComPtr<ID3D12Resource> tex = CreatePixelTexture(px, pitch, d.width, d.height);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    SetBlitTarget(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), t.w, t.h);
    float uv[4] = {0, 0, 1, 1};
    float mul = 1 / t.range;
    Blit(tex.Get(), kBgra, uv, {.alpha = true, .mul = mul, .rtv = t.fmt, .over = over});
    CurrentFrame().garbage.push_back(tex);
    t.epoch = DirtyEpoch(t.data);
    t.sig = MemSig(t.data, t.bytes);
}

// samplers_ key of the full screen passes' samplers, apart from the stage samplers' hashed keys
constexpr uint64_t kBlitSamplerKey = 0xB117;

// four clamp samplers: linear at slot 0, point at slots 1 to 3
uint32_t D3D12Backend::EnsureBlitSamplers() {
    uint64_t key = kBlitSamplerKey;
    auto it = samplers_.find(key);
    uint32_t si;
    if (it == samplers_.end()) {
        if (smp_used_ + 4 > kSamplerCount) {
            samplers_.clear();
            smp_used_ = 0;
        }
        si = smp_used_;
        smp_used_ += 4;
        for (int i = 0; i < 4; i++) {
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            dev_->CreateSampler(&sd, Cpu(smp_heap_.Get(), si + i, smp_inc_));
        }
        samplers_[key] = si;
    } else {
        si = it->second;
    }
    return si;
}

// the full screen triangle: cb at b0 and b1, views at srv_slot; without a sampler slot EnsureBlitSamplers gives it
void D3D12Backend::DrawFullScreen(ID3D12PipelineState* pso, D3D12_GPU_VIRTUAL_ADDRESS cb, uint32_t srv_slot,
                                  std::optional<uint32_t> sampler_slot) {
    binds_ = {};
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(0, cb);
    cl_->SetGraphicsRootConstantBufferView(1, cb);
    cl_->SetGraphicsRootDescriptorTable(2, Gpu(srv_heap_.Get(), srv_slot, srv_inc_));
    // without a slot the passes take the blit samplers, looked up at this point as they always were
    uint32_t si = sampler_slot ? *sampler_slot : EnsureBlitSamplers();
    cl_->SetGraphicsRootDescriptorTable(3, Gpu(smp_heap_.Get(), si, smp_inc_));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl_->DrawInstanced(3, 1, 0, 0);
}

void D3D12Backend::Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], const BlitOptions& o) {
    uint32_t slot = AllocSrvSlots(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(src, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    sv.Format = kBgra;
    dev_->CreateShaderResourceView(lut_.Get(), &sv, Cpu(srv_heap_.Get(), slot + 1, srv_inc_));
    uint32_t si = EnsureBlitSamplers();
    Alloc cb = Upload(256, 256);
    D3D12_RESOURCE_DESC sd = src->GetDesc();
    float c[12] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3],
                   o.gamma ? 1.0f : 0.0f, o.alpha ? 1.0f : 0.0f, float(o.taps), o.mul,
                   0.0f, 1.0f / float(sd.Width), 1.0f / float(sd.Height), 0.0f};  // opts2: unused
    std::memcpy(cb.cpu, c, sizeof(c));
    DrawFullScreen(EnsureBlitPipeline(o.rtv, o.over), cb.gpu, slot, si);
}

ID3DBlob* D3D12Backend::Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash,
                                bool force_fxc) {
    const bool use_dxc = dxc_ && !force_fxc;
    // callers name Shader Model 5.0 ("ps_5_0"); with DXC the same stage at 6.0. A 6.x model (ray queries) is DXC's
    // alone and kept as it is
    char model[8] = {};
    std::snprintf(model, sizeof(model), "%.3s%s", profile, use_dxc ? (profile[3] == '6' ? profile + 3 : "6_0") : profile + 3);
    // one source can hold several entry points
    hash = shader_cache::CompileHash(src, entry, model);
    auto it = blobs_.find(hash);
    if (it != blobs_.end()) return it->second.Get();
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    PerfScope perf_compile{g_perf.compile};
    if (ID3DBlob* cached = shader_cache::Load(hash, use_dxc)) {
        code.Attach(cached);
        ID3DBlob* kept = KeepBlob(hash, code);
        shaders_from_disk_++;
        return kept;
    }
    g_perf.shaders++;
    frame_compiles_++;
    MsScope compile_ms{frame_compile_ms_};
    if (use_dxc) {
        std::string why;
        code.Attach(dxc::Compile(src, entry, model, why));
        if (!code) {
            // FXC compiles everything the console path writes; DXC should too (HLSL 2018). Should it not, FXC
            // from here on rather than a pipeline that mixes DXIL and DXBC
            LOGE("d3d12: DXC %s compile failed, FXC from here on: %s", model, why.c_str());
            LOGE("%s", src.c_str());
            FallBackToFxc();
            return Compile(src, entry, profile, hash);
        }
        ID3DBlob* kept = KeepBlob(hash, code);
        shader_cache::Save(hash, true, code.Get());
        shaders_compiled_++;
        return kept;
    }
    HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, entry, model,
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
    if (FAILED(hr)) {
        LOGE("d3d12: %s compile failed: %s", model, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        LOGE("%s", src.c_str());
        blobs_[hash] = nullptr;
        WarnShaderCompilerUnderWine();
        return nullptr;
    }
    ID3DBlob* kept = KeepBlob(hash, code);
    shader_cache::Save(hash, false, code.Get());
    shaders_compiled_++;
    return kept;
}

ID3DBlob* D3D12Backend::CompileLater(uint64_t key, const std::string&, const std::function<std::string()>& make,
                                     const char* profile, uint64_t& hash) {
    auto p = pending_shaders_.find(key);
    if (p == pending_shaders_.end()) {
        std::string src = make();
        char model[8] = {};
        std::snprintf(model, sizeof(model), "%.3s6_0", profile);  // as Compile names it with DXC
        hash = shader_cache::CompileHash(src, "main", model);
        auto it = blobs_.find(hash);
        if (it != blobs_.end()) return it->second.Get();
        if (ID3DBlob* cached = shader_cache::Load(hash, true)) {  // a file read: quick
            ComPtr<ID3DBlob> code;
            code.Attach(cached);
            ID3DBlob* kept = KeepBlob(hash, code);
            shaders_from_disk_++;
            return kept;
        }
        PendingShader& job = pending_shaders_[key];
        job.hash = hash;
        job.job = std::async(std::launch::async, [src = std::move(src), m = std::string(model), hash] {
            std::string why;
            ComPtr<ID3DBlob> code;
            code.Attach(dxc::Compile(src, "main", m.c_str(), why, true));
            if (code) shader_cache::Save(hash, true, code.Get());
            return code;
        });
        async_shaders_++;
        return nullptr;
    }
    if (p->second.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
    ComPtr<ID3DBlob> code = p->second.job.get();
    hash = p->second.hash;
    pending_shaders_.erase(p);
    if (!code) {  // the draw compiles it here next time, where a failure is handled (FXC from then on)
        async_failed_.insert(key);
        return nullptr;
    }
    ID3DBlob* kept = KeepBlob(hash, code);
    shaders_compiled_++;
    return kept;
}

void D3D12Backend::CompileVsPs(const char* hlsl, const char* ps_entry, ID3DBlob*& vs, ID3DBlob*& ps,
                               const char* ps_model) {
    uint64_t h;
    uint32_t gen = compiler_gen_;
    vs = Compile(hlsl, "vs", "vs_5_0", h);
    ps = Compile(hlsl, ps_entry, ps_model, h);
    if (gen != compiler_gen_) vs = Compile(hlsl, "vs", "vs_5_0", h);  // the pixel shader moved to FXC
}

// DXC when the setting allows it (XBE_SHADER_COMPILER=fxc or dxc overrides), the GPU takes Shader Model 6.0 and
// dxcompiler.dll and dxil.dll load
void D3D12Backend::ChooseShaderCompiler() {
    std::string want = app::Get().shader_compiler;
    wchar_t env[8] = {};
    if (GetEnvironmentVariableW(L"XBE_SHADER_COMPILER", env, 8)) want = env[0] == L'f' ? "fxc" : "auto";
    const char* why = "";
    if (want == "fxc") why = "shader_compiler = \"fxc\"";
    else if (caps_.shader_model < D3D_SHADER_MODEL_6_0) why = "the GPU takes Shader Model 5.1 at most";
    else if (!dxc::Available()) why = "dxcompiler.dll or dxil.dll missing";
    dxc_ = !*why;
    caps_.dxil = dxc_;
    if (dxc_) LOGR("d3d12: shaders compiled with DXC %s to Shader Model 6.0", dxc::Version().c_str());
    else LOGR("d3d12: shaders compiled with FXC to Shader Model 5.0 (%s)", why);
    if (dxc_) WarmShaders();
}

// WarmShaders puts bytecode on disk, but driver pipeline creation can still
// stall the first camera frame. Consume one ready pass per loading present.
void D3D12Backend::WarmCameraPass() {
    if (!dxc_ || world_draws_ || opening_frames_) return;
    constexpr auto hdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
    struct Job { const char* entry; DXGI_FORMAT format; };
    static const Job jobs[] = {
        {"pscomposite", kBgra}, {"psbright", hdr}, {"psdown", hdr}, {"psup", hdr},
        {"psrays", hdr}, {"psexpose", DXGI_FORMAT_R32_FLOAT}, {"pshaze", kBgra},
        {"pscontrail", kBgra}, {"psblur", kBgra}, {"psfocus", DXGI_FORMAT_R32_FLOAT},
        {"psdof", kBgra}, {"psrain", kBgra}, {"pslightning", kBgra}
    };
    if (loading_pass_ >= std::size(jobs)) return;
    const auto& job = jobs[loading_pass_];
    std::error_code ec;
    const auto hash = shader_cache::CompileHash(kPostHlsl, job.entry, "ps_6_0");
    if (!std::filesystem::exists(shader_cache::File(hash, true), ec)) return;
    EnsurePassPipeline(kPostHlsl, job.entry, job.format, -1);
    ++loading_pass_;
}

void D3D12Backend::WarmShaders() {
    if (shader_warm_) return;
    shader_warm_ = true;
    std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        struct Job {
            const char* src;
            const char* entry;
        };
        const Job jobs[] = {{kPostHlsl, "vs"},        {kPostHlsl, "pscontrail"}, {kPostHlsl, "pshaze"},
                            {kPostHlsl, "pslightning"}, {kPostHlsl, "psrain"},    {kPostHlsl, "psfocus"},    {kPostHlsl, "psdof"},
                            {kPostHlsl, "psblur"},    {kPostHlsl, "psbright"},   {kPostHlsl, "psdown"},
                            {kPostHlsl, "psup"},      {kPostHlsl, "psrays"},     {kPostHlsl, "psexpose"},
                            {kPostHlsl, "pscomposite"}, {kSprayHlsl, "vs"},      {kSprayHlsl, "psmain"},
                            {kLensHlsl, "vs"},        {kLensHlsl, "psmain"},     {kBoostHlsl, "vs"},
                            {kBoostHlsl, "psmain"},   {kFxLightHlsl, "vs"},      {kFxLightHlsl, "psmain"},
                            {kUpscaleHlsl, "vs"},     {kUpscaleHlsl, "psdepth"}, {kUpscaleHlsl, "psmotion"}};
        int made = 0, had = 0, failed = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (const Job& j : jobs) {
            const char* model = std::strcmp(j.entry, "vs") == 0 ? "vs_6_0" : "ps_6_0";
            std::string src = j.src;
            uint64_t hash = shader_cache::CompileHash(src, j.entry, model);
            std::error_code ec;
            if (std::filesystem::exists(shader_cache::File(hash, true), ec)) {
                had++;
                continue;
            }
            std::string why;
            if (ID3DBlob* b = dxc::Compile(src, j.entry, model, why, true)) {
                shader_cache::Save(hash, true, b);
                b->Release();
                made++;
            } else {
                failed++;
            }
        }
        LOGR("d3d12: shaders of the camera effects ready on disk: %d compiled now in %.1f s, %d already there, %d failed",
             made, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), had, failed);
    }).detach();
}

// shaders made so far stay cached under their DXC hashes; dropping the program keys makes the next draws compile
// with FXC, and their pipelines are new ones as PsoKey holds the shader hashes
void D3D12Backend::FallBackToFxc() {
    dxc_ = false;
    caps_.dxil = false;
    compiler_gen_++;
    shader_src_.clear();
}

void D3D12Backend::QueryCaps(IDXGIAdapter1*) {
    DeviceCaps& c = caps_;
    static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                                               D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D12_FEATURE_DATA_FEATURE_LEVELS fl{};
    fl.NumFeatureLevels = UINT(std::size(levels));
    fl.pFeatureLevelsRequested = levels;
    if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
        c.feature_level = fl.MaxSupportedFeatureLevel;
    // a runtime older than the model asked for answers E_INVALIDARG: ask again one lower
    // 0x69 is 6.9, a name older Windows SDKs lack
    for (int m = 0x69; m >= D3D_SHADER_MODEL_5_1; m = m == D3D_SHADER_MODEL_6_0 ? D3D_SHADER_MODEL_5_1 : m - 1) {
        D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL(m)};
        if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
            c.shader_model = sm.HighestShaderModel;
            break;
        }
        if (m == D3D_SHADER_MODEL_5_1) break;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
    if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))))
        c.binding = o.ResourceBindingTier;
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
    if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1))))
        c.wave_ops = o1.WaveOps;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
    if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5))))
        c.raytracing = o5.RaytracingTier;
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6{};
    if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6))))
        c.shading_rate = o6.VariableShadingRateTier;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7{};
    if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7))))
        c.mesh_shaders = o7.MeshShaderTier;
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
    if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12))))
        c.enhanced_barriers = o12.EnhancedBarriersSupported;
    // DXR tiers count 10 for 1.0, 11 for 1.1, 12 for 1.2
    int rt = c.raytracing >= D3D12_RAYTRACING_TIER_1_0 ? int(c.raytracing) - 10 : -1;
    LOGR("d3d12: feature level %x.%x, shader model %d.%d, DXR %s%d, mesh shaders tier %d, VRS tier %d, binding tier %d, "
         "wave ops %d, enhanced barriers %d",
         c.feature_level >> 12, (c.feature_level >> 8) & 0xF, c.shader_model >> 4, c.shader_model & 0xF,
         rt < 0 ? "none " : "1.", rt < 0 ? 0 : rt, int(c.mesh_shaders), int(c.shading_rate), int(c.binding), int(c.wave_ops),
         int(c.enhanced_barriers));
}

// a full screen pass's pipeline: solid, no culling, one target, writing all channels; callers set the blend
D3D12_GRAPHICS_PIPELINE_STATE_DESC D3D12Backend::FullScreenPipelineDesc(ID3DBlob* vs, ID3DBlob* ps,
                                                                        DXGI_FORMAT rtv) const {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtv;
    d.SampleDesc.Count = 1;
    return d;
}

ID3D12PipelineState* D3D12Backend::EnsureBlitPipeline(DXGI_FORMAT rtv, bool over) {
    auto& pso = blit_psos_[uint64_t(rtv) | uint64_t(over) << 32];
    if (pso) return pso.Get();
    ID3DBlob *vs, *ps;
    CompileVsPs(kBlitHlsl, "psmain", vs, ps);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv);
    if (over) {
        auto& blend = d.BlendState.RenderTarget[0];
        // premultiplied colour, the target keeps its alpha
        blend.BlendEnable = TRUE;
        blend.SrcBlend = D3D12_BLEND_ONE;
        blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
        blend.DestBlendAlpha = D3D12_BLEND_ONE;
        blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    CreatePipelineCached(dev_.Get(), d, &pso);
    return pso.Get();
}

// Pass's pipeline for the shader, kept in blit_psos_; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsurePassPipeline(const char* hlsl, const char* entry, DXGI_FORMAT rtv,
                                                      float blend, const char* ps_model) {
    uint64_t seed = uint64_t(rtv) << 1 | (blend >= 0 ? 1 : 0);
    uint64_t source_seed = Hash(hlsl, std::strlen(hlsl), seed);
    auto& pso = blit_psos_[Hash(entry, std::strlen(entry), source_seed)];
    if (pso) return pso.Get();
    ID3DBlob *vs, *ps;
    CompileVsPs(hlsl, entry, vs, ps, ps_model);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv);
    if (blend >= 0) {
        auto& b = d.BlendState.RenderTarget[0];
        b.BlendEnable = TRUE;
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_BLEND_FACTOR;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) return nullptr;
    return pso.Get();
}

void D3D12Backend::Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh,
                        uint32_t w, uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3],
                        const float p[8], float blend) {
    PassN(hlsl, entry, rtv, rh, w, h, src, fmt, p, 8, blend);
}

bool D3D12Backend::PassN(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh,
                         uint32_t w, uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3],
                         const float* p, uint32_t np, float blend, D3D12_GPU_VIRTUAL_ADDRESS tlas) {
    ID3D12PipelineState* pso = EnsurePassPipeline(hlsl, entry, rtv, blend, tlas ? "ps_6_5" : "ps_5_0");
    if (!pso) return false;
    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        if (i == 3 && tlas) {  // the ray traced scene in t3
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.RaytracingAccelerationStructure.Location = tlas;
            dev_->CreateShaderResourceView(nullptr, &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
            continue;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = i < 3 && src[i] ? fmt[i] : kBgra;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(i < 3 ? src[i] : nullptr, &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, p, std::min<uint32_t>(np, 64) * sizeof(float));
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    SetFullViewport(w, h);
    if (blend >= 0) {
        float f[4] = {blend, blend, blend, blend};
        cl_->OMSetBlendFactor(f);
        binds_ = {};
    }
    DrawFullScreen(pso, cb.gpu, slot);
    bound_rt_ = bound_ds_ = nullptr;
    return true;
}

// a copy of the target to read while drawing to it
ID3D12Resource* D3D12Backend::Feedback(Target& t) {
    if (!t.fb) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = t.res->GetDesc();
        td.Flags = D3D12_RESOURCE_FLAG_NONE;
        t.fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.fb_state, nullptr,
                                                 IID_PPV_ARGS(&t.fb)))) {
            return nullptr;
        }
    }
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(t.fb.Get(), t.fb_state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(t.fb.Get(), t.res.Get());
    Transition(t.fb.Get(), t.fb_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return t.fb.Get();
}

// the key's vertex attributes, ATTR0 to ATTR15 in register order; returns how many
uint32_t FillInputLayout(const PsoKey& k, D3D12_INPUT_ELEMENT_DESC el[16]) {
    uint32_t n = 0;
    for (uint32_t r = 0; r < 16; r++) {
        if (!((k.regs >> r) & 1)) continue;
        uint32_t e = k.elements[r];
        el[n++] = {"ATTR", r, DXGI_FORMAT(e & 0xFF), (e >> 8) & 0xFF, e >> 16,
                   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    }
    return n;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE TopologyType(uint32_t topo) {
    switch (topo) {
        case 0: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        case 1: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
}

constexpr uint32_t kFillWireframe = 0x1B01;  // D3DFILL_WIREFRAME
constexpr uint32_t kCullCw = 0x900;          // D3DCULL_CW

// a D3DCMP test on reversed depth: less and greater trade places
D3D12_COMPARISON_FUNC ReversedCmp(uint32_t v) {
    static const uint8_t mirror[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    return D3D12_COMPARISON_FUNC(mirror[Cmp(v) - 1] + 1);
}

void FillDepthStencilDesc(const PsoKey& k, D3D12_DEPTH_STENCIL_DESC& ds) {
    ds.DepthEnable = k.zen;
    ds.DepthWriteMask = k.zwrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    ds.DepthFunc = ReversedCmp(k.zfunc);
    ds.StencilEnable = k.sten;
    ds.StencilReadMask = UINT8(k.smask);
    ds.StencilWriteMask = UINT8(k.swmask);
    D3D12_DEPTH_STENCILOP_DESC so{StencilOp(k.sfail), StencilOp(k.szfail), StencilOp(k.spass), Cmp(k.sfunc)};
    ds.FrontFace = ds.BackFace = so;
}

// everything of the pipeline but its input layout
void D3D12Backend::FillPipelineDesc(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps,
                                    D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const {
    d.pRootSignature = root_.Get();
    if (vs) d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    if (ps) d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    auto& b = d.BlendState.RenderTarget[0];
    b.LogicOp = D3D12_LOGIC_OP_NOOP;
    b.BlendEnable = k.blend;
    b.SrcBlend = Blend(k.src, false);
    b.DestBlend = Blend(k.dst, false);
    b.BlendOp = BlendOp(k.op);
    b.SrcBlendAlpha = Blend(k.src, true);
    b.DestBlendAlpha = Blend(k.dst, true);
    b.BlendOpAlpha = BlendOp(k.op);
    b.RenderTargetWriteMask = UINT8(k.wmask);
    if (k.layer) {
        // the propeller layer: premultiplied colour over a clear layer, alpha the coverage so far, laid over the
        // frame later as colour + frame x (1 - alpha)
        // Additive sparks contribute light without occluding the background.
        b.SrcBlendAlpha = k.dst == 1 ? D3D12_BLEND_ZERO : D3D12_BLEND_ONE;
        b.DestBlendAlpha = k.dst == 1 ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
        b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = k.fill == kFillWireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = k.cull ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    d.RasterizerState.FrontCounterClockwise = k.ccw;
    d.RasterizerState.DepthBias = k.zbias;
    d.RasterizerState.SlopeScaledDepthBias = k.zslope;
    d.RasterizerState.DepthClipEnable = TRUE;
    FillDepthStencilDesc(k, d.DepthStencilState);
    d.PrimitiveTopologyType = TopologyType(k.topo);
    d.NumRenderTargets = k.has_rt ? 1 : 0;
    d.RTVFormats[0] = k.has_rt ? DXGI_FORMAT(k.rtfmt) : DXGI_FORMAT_UNKNOWN;
    if ((k.env || k.mat) && k.has_rt) {
        // Integer MRTs must not blend. Supply valid disabled-state enums on older D3D12 runtimes too.
        auto& aux = d.BlendState.RenderTarget[1];
        aux.SrcBlend = aux.SrcBlendAlpha = D3D12_BLEND_ONE;
        aux.DestBlend = aux.DestBlendAlpha = D3D12_BLEND_ZERO;
        aux.BlendOp = aux.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        aux.LogicOp = D3D12_LOGIC_OP_NOOP;
    }
    if (k.env && k.has_rt) {
        // the env reflection info: written whole, never blended
        d.BlendState.IndependentBlendEnable = TRUE;
        d.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.NumRenderTargets = 2;
        d.RTVFormats[1] = EnvReflect::kInfoFormat;
        if (k.mat) {
            d.NumRenderTargets = 3;
            d.RTVFormats[2] = kMaterialFormat;
            d.BlendState.RenderTarget[2] = d.BlendState.RenderTarget[1];
        }
    } else if (k.mat && k.has_rt) {
        // the material target: written whole, never blended
        d.BlendState.IndependentBlendEnable = TRUE;
        d.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.NumRenderTargets = 2;
        d.RTVFormats[1] = kMaterialFormat;
    } else if (k.haze && k.has_rt) {
        d.BlendState.IndependentBlendEnable = TRUE;
        d.NumRenderTargets = 2;
        d.RTVFormats[1] = kHazeFormat;
        auto& aux = d.BlendState.RenderTarget[1];
        aux = b;
        aux.BlendEnable = k.haze == 1;  // fog on a depth writer replaces coverage
        aux.SrcBlend = D3D12_BLEND_SRC_ALPHA;
        aux.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        aux.BlendOp = D3D12_BLEND_OP_ADD;
        aux.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN;
    }
    if (k.grass && k.has_rt && k.grass < 3 && !k.env) {
        // the tall grass mask (an integer target): written whole, never blended
        d.BlendState.IndependentBlendEnable = TRUE;
        auto& g = d.BlendState.RenderTarget[k.grass];
        g = {};
        g.SrcBlend = g.SrcBlendAlpha = D3D12_BLEND_ONE;
        g.DestBlend = g.DestBlendAlpha = D3D12_BLEND_ZERO;
        g.BlendOp = g.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        g.LogicOp = D3D12_LOGIC_OP_NOOP;
        g.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.NumRenderTargets = k.grass + 1;
        d.RTVFormats[k.grass] = grass::kMaskFormat;
    }
    d.DSVFormat = k.has_ds ? kDepthFormat : DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
}

// A point sprite is a square of the program's point size in console pixels (oPts, which SpriteSizeHlsl passes in
// tc3.x) with the sprite's coordinates across it, 0 to 1 from the top left, as the console makes them for stage 3.
std::string SpriteHlsl() {
    std::string s = PointHlsl();
    s.erase(s.find("[maxvertexcount"));
    return s + R"([maxvertexcount(4)]
void main(point VOut v[1], inout TriangleStream<VOut> strip) {
    float2 half_size = v[0].tc3.x * v[0].pos.w / surf.xy;  // in clip units, the target spans 2 across surf.xy pixels
    for (int i = 0; i < 4; i++) {
        VOut o = v[0];
        float2 corner = float2(i & 1, i >> 1);
        o.pos.x += (corner.x * 2 - 1) * half_size.x;
        o.pos.y -= (corner.y * 2 - 1) * half_size.y;
        o.tc0 = float4(corner, 0, 1);  // stage 3 drawn as stage 0 (SpriteStageZero)
        o.tc3 = o.tc0;
        strip.Append(o);
    }
}
)";
}

// a point is drawn as its whole console pixel, or a sprite as its square, by a geometry shader, solid, front facing
// and never culled
void D3D12Backend::ExpandPoints(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, bool sprite) {
    uint64_t hash;
    bool fxc = !dxc::IsDxil(d.VS.pShaderBytecode, d.VS.BytecodeLength);
    ID3DBlob* gs = Compile(sprite ? SpriteHlsl() : PointHlsl(), "main", "gs_5_0", hash, fxc);
    if (!gs) return;
    d.GS = {gs->GetBufferPointer(), gs->GetBufferSize()};
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.FrontCounterClockwise = FALSE;
}

float D3D12Backend::TargetScale() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gh) return 1;
    return float(t->h) / float(t->gh);  // down: a host pixel is square on screen, across is the output's stretch
}

// the XDK's screen space offset puts the console's positions half a pixel right and down of the host's, unless a
// program writes them without c-37; render target reads move back that far (TexUv)
const D3D12Backend::ProgramFacts& D3D12Backend::Facts(const State& s) const {
    const auto& program = s.vs->program;
    const uint64_t key = s.vs->hash ? s.vs->hash : (Hash(program.data(), program.size() * sizeof(uint32_t)) | 1);
    auto it = program_facts_.find(key);
    if (it != program_facts_.end() && it->second.program == program) return it->second;
    // Byte comparison protects against hash collisions or a guest shader being rewritten.
    if (program_facts_.size() >= 512) program_facts_.clear();
    ProgramFacts& f = program_facts_[key];
    f.program = program;
    f.viewport_offset = ReadsViewportOffset(program);
    f.eye_position = ReadsEyePosition(program);
    f.palette = ReadsRelativeConstants(program);
    f.has_uv = FindTexcoordSource(program, f.uv);
    return f;
}

float D3D12Backend::RenderTargetShift(const State& s, const DrawShaders& sh) const {
    bool offset = !sh.prog || Facts(s).viewport_offset;
    return offset ? -0.5f * TargetScale() : 0.0f;
}

// Called from either the render thread or a pipeline worker. Keep the driver's reason, especially
// when a device reset is the cause of a burst of otherwise unrelated pipeline failures.
ComPtr<ID3D12PipelineState> CreateDrawPipeline(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                                               uint64_t key, PsoLibrary& library) {
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = dev->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        LOGR("d3d12: draw pipeline %016llx rejected (hr %08lX, device %08lX, %s, topology %u, RT %u/%u, DS %u)",
             static_cast<unsigned long long>(key), hr, dev->GetDeviceRemovedReason(),
             dxc::IsDxil(desc.VS.pShaderBytecode, desc.VS.BytecodeLength) ? "DXC" : "FXC",
             unsigned(desc.PrimitiveTopologyType), unsigned(desc.RTVFormats[0]), unsigned(desc.RTVFormats[1]),
             unsigned(desc.DSVFormat));
        if (FAILED(dev->GetDeviceRemovedReason())) fault::Stop(dev, hr, "draw pipeline");
        return {};
    }
    library.Store(key, pso.Get());
    return pso;
}

ID3D12PipelineState* D3D12Backend::EnsurePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps, bool may_wait) {
    uint64_t h = DrawPipelineHash(k);
    auto it = psos_.find(h);
    if (it != psos_.end()) return it->second.Get();
    // A required draw can arrive while its exact pipeline is still in flight.
    // Join it once. Optional effects still poll and may defer to a later frame.
    auto pending = pending_psos_.find(h);
    if (pending != pending_psos_.end()) {
        const bool busy = pending->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
        if (may_wait && busy) return nullptr;
        if (busy) ++pipeline_joins_;
        MsScope time{frame_compile_ms_};
        MsScope wait{pipeline_wait_ms_};
        auto made = pending->second.get();
        pending_psos_.erase(pending);
        psos_[h] = made;
        return made.Get();
    }
    if (may_wait) {
        struct Job {
            D3D12_INPUT_ELEMENT_DESC el[16];
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            ComPtr<ID3DBlob> vs, ps;
        };
        auto job = std::make_shared<Job>();
        job->vs = vs;
        job->ps = ps;
        uint32_t n = FillInputLayout(k, job->el);
        job->d.InputLayout = {job->el, n};
        FillPipelineDesc(k, vs, ps, job->d);
        if (k.topo == uint32_t(Topology::Points)) ExpandPoints(job->d, k.sprite);  // its shader stays in blobs_
        if (ComPtr<ID3D12PipelineState> kept = pso_lib_.Load(h, job->d)) {  // an earlier run made it: no wait
            psos_[h] = kept;
            return kept.Get();
        }
        pending_psos_[h] = std::async(std::launch::async, [dev = dev_, root = root_, job, lib = &pso_lib_, h] {
            return CreateDrawPipeline(dev.Get(), job->d, h, *lib);
        });
        async_psos_++;
        return nullptr;
    }
    D3D12_INPUT_ELEMENT_DESC el[16];
    uint32_t n = FillInputLayout(k, el);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.InputLayout = {el, n};
    FillPipelineDesc(k, vs, ps, d);
    if (k.topo == uint32_t(Topology::Points)) ExpandPoints(d, k.sprite);
    ComPtr<ID3D12PipelineState> pso = pso_lib_.Load(h, d);
    if (!pso) {
        g_perf.psos++;
        frame_psos_++;
        MsScope pso_ms{frame_compile_ms_};
        pso = CreateDrawPipeline(dev_.Get(), d, h, pso_lib_);
    }
    psos_[h] = pso;
    return pso.Get();
}

TexKind TextureKind(const TextureDesc& d) {
    if (d.cube) return kTexCube;
    if (d.depth > 1) return kTex3D;
    return kTex2D;
}

constexpr float kUpscaledMin = 1.01f;  // host texels per console texel past rounding: the target is upscaled

// X1R5G5B5, R5G6B5, X8R8G8B8, swizzled and linear: colour formats with no alpha
bool NoAlphaFormat(uint32_t f) { return f == 0x03 || f == 0x05 || f == 0x07 || f == 0x11 || f == 0x1C || f == 0x1E; }

ID3D12Resource* D3D12Backend::BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, bool box,
                                                DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    D3D12_SHADER_RESOURCE_VIEW_DESC& sv = stages.sv[stage];
    if (&t == draw_ds_) return nullptr;
    bool feedback = &t == draw_rt_;
    stages.rt[stage] = true;
    stages.game_shadow[stage] = rts_on_ && game_shadow_map_ && t.data == game_shadow_map_ && !t.depth &&
                                presents_ - game_shadow_frame_ < 120;
    info.flags |= kTexTarget;
    if (!t.depth && LatchCpuWrite(t)) {
        Surface su;
        su.header = s.textures[size_t(stage)];
        UploadTarget(t, su);
    }
    info.kind = kTex2D;
    // a pass shrinking it averages each tap over a console texel, else upscaled taps skip texels and ghost
    Target* rt = FindTarget(s.rt, false);
    float k = float(t.w) / (t.gw * stages.k[stage]);
    if (!t.depth && box && k > kUpscaledMin && rt && rt != &t && (t.gw > rt->gw || t.gh > rt->gh)) {
        stages.wide[stage] = k;
        info.flags |= kTexWide;
    }
    if (ext_) ext_->Sampled(d, &t, 0, info);
    sv.Format = t.depth ? kDepthRead : t.fmt;
    // read through a format without alpha (X8R8G8B8, X1R5G5B5, R5G6B5) the console's alpha is 1, whatever the draws
    // left in the host target's alpha channel (Crimson Skies' boost blur took the back buffer's alpha as its blend
    // weight and kept part of the previous frames: a ghost image)
    if (!t.depth && NoAlphaFormat(d.format))
        sv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
    // the console reads the pixels it is about to overwrite: give the draw a copy
    if (feedback) return Feedback(t);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (t.depth) info.shadow = ShadowDepthKind(d.format);
    info.kind = kTex2D;
    return t.res.Get();
}

// the high quality HUD draws this sprite (Tex::art) itself: on, and no texture pack image set to override it
bool HudArtOn(const Tex& tx) {
    return app::Get().modern_target_markers && !(app::Get().hud_texture_override && tx.swap);
}

bool SameTexture(const Tex& tx, const TextureDesc& d) {
    return tx.res && tx.d.format == d.format && tx.d.width == d.width && tx.d.height == d.height &&
           tx.d.depth == d.depth && tx.d.levels == d.levels && tx.d.cube == d.cube && tx.d.pitch == d.pitch;
}

// Only uninitialized 2D resources are shared. Uploads, palette, cutout masks,
// replacement keys and dirty tracking still use the actual bytes at bind.
static uint64_t TexturePoolKey(const D3D12_RESOURCE_DESC& d) {
    return d.Width | (uint64_t(d.Height) << 16) | (uint64_t(d.MipLevels) << 32) | (uint64_t(d.Format) << 48);
}

void D3D12Backend::CollectMissionTextures() {
    if (!texture_job_.valid() || texture_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    texture_pool_ = texture_job_.get();
    texture_pool_age_ = texture_pool_hits_ = 0;
    LOGR("mission textures: %zu resources prepared for %s", texture_pool_.size(), texture_bundle_->c_str());
}

void D3D12Backend::WarmMissionTextures() {
    CollectMissionTextures();
    // Release unused predictions gradually, never hundreds in a gameplay frame.
    if (!texture_pool_.empty() && world_draws_ && ++texture_pool_age_ >= 120) {
        if (texture_pool_age_ == 120)
            LOGR("mission textures: %u reused, %zu unused", texture_pool_hits_, texture_pool_.size());
        for (int i = 0; i < 8 && !texture_pool_.empty(); ++i) texture_pool_.erase(texture_pool_.begin());
    }
    const auto bundle = kernel::g_level_bundle.load();
    if (!bundle || bundle == texture_bundle_ || texture_job_.valid() || !g_bundle_layouts) return;
    texture_bundle_ = bundle;
    if (stats_vram_budget_ && stats_vram_used_ > stats_vram_budget_ * 9 / 10) return;
    // A separate file handle and device-only allocations keep the render list
    // and the game's file cursor untouched. Never wait for this job on a bind.
    texture_job_ = std::async(std::launch::async, [device = dev_, bundle] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        TexturePool pool;
        std::vector<uint8_t> bytes;
        const std::string path = "D:\\" + *bundle;
        const auto host = kernel::ResolvePath(path, 0);
        if (!host.empty()) {
            std::ifstream f(host, std::ios::binary | std::ios::ate);
            const auto size = f.tellg();
            if (size <= 0 || size > 64 * 1024 * 1024) return pool;
            bytes.resize(size_t(size));
            if (!f.seekg(0).read(reinterpret_cast<char*>(bytes.data()), bytes.size())) return pool;
        } else if (!kernel::ReadGameFile(path, bytes)) return pool;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        uint64_t budget = 48ull << 20;
        for (const auto& layout : g_bundle_layouts(bytes)) {
            if (pool.size() >= 512 || kernel::g_level_bundle.load() != bundle) break;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = layout.width;
            td.Height = layout.height;
            td.DepthOrArraySize = 1;
            td.MipLevels = UINT16(layout.levels);
            td.Format = HostFormat(Format(layout.format).host);
            td.SampleDesc.Count = 1;
            const auto cost = device->GetResourceAllocationInfo(0, 1, &td).SizeInBytes;
            if (!cost || cost > budget) continue;
            ComPtr<ID3D12Resource> resource;
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resource)))) break;
            pool.emplace(TexturePoolKey(td), std::move(resource));
            budget -= cost;
        }
        return pool;
    });
}

// false when the texture could not be made, its entry dropped
bool D3D12Backend::CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key) {
    SpanScope span_{this, "textures made"};
    g_perf.newtex++;
    if (tx.res) CurrentFrame().garbage.push_back(tx.res);
    tx = Tex{};
    tx.d = d;
    tx.fmt = HostFormat(fi.host);
    bool bc = fi.compressed;
    uint32_t w = d.width;
    uint32_t h = d.height;
    tx.levels = d.levels;
    if (bc && ((w & 3) || (h & 3))) {
        w = (w + 3) & ~3u;
        h = (h + 3) & ~3u;
        tx.levels = 1;
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = d.depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = UINT16(d.cube ? 6 : d.depth);
    td.MipLevels = UINT16(tx.levels);
    td.Format = tx.fmt;
    td.SampleDesc.Count = 1;
    if (bc && !d.cube && d.depth == 1 && w <= 4096 && h <= 4096) {
        CollectMissionTextures();
        auto ready = texture_pool_.find(TexturePoolKey(td));
        if (ready != texture_pool_.end()) {
            tx.res = std::move(ready->second);
            texture_pool_.erase(ready);
            ++texture_pool_hits_;
            return true;
        }
    }
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&tx.res)))) {
        textures_.erase(key);
        return false;
    }
    return true;
}

void CopyLevelRows(uint8_t* out, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, UINT rows, UINT64 row_size,
                   const std::vector<uint8_t>& px, uint32_t pitch) {
    uint32_t slices = fp.Footprint.Depth;
    size_t src_rows = pitch ? px.size() / pitch / std::max(slices, 1u) : 0;
    for (uint32_t z = 0; z < slices; z++) {
        for (uint32_t y = 0; y < rows; y++) {
            uint8_t* dst = out + (size_t(z) * rows + y) * fp.Footprint.RowPitch;
            if (y < src_rows) {
                std::memcpy(dst, &px[(size_t(z) * src_rows + y) * pitch], std::min<size_t>(pitch, row_size));
            } else {
                std::memset(dst, 0, size_t(row_size));
            }
        }
    }
}

void D3D12Backend::UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px,
                                      uint32_t pitch) {
    frame_upload_bytes_ += px.size();
    D3D12_RESOURCE_DESC rd = tx.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    uint32_t sub = f * tx.levels + l;
    dev_->GetCopyableFootprints(&rd, sub, 1, 0, &fp, &rows, &row_size, &bytes);
    Alloc a = Upload(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    CopyLevelRows(a.cpu, fp, rows, row_size, px, pitch);
    fp.Offset = a.off;
    D3D12_TEXTURE_COPY_LOCATION dl{tx.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dl.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION sl{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    sl.PlacedFootprint = fp;
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
}

// whether decoded texels hold alpha below one half, which an alpha test or blend would cut: the BC alpha encodings
// read block by block
bool HasCutout(Host host, const std::vector<uint8_t>& px) {
    switch (host) {
        case Host::BGRA8:
            for (size_t i = 3; i < px.size(); i += 4)
                if (px[i] < 128) return true;
            return false;
        case Host::BC1:
            for (size_t b = 0; b + 8 <= px.size(); b += 8) {
                uint16_t c0 = uint16_t(px[b] | px[b + 1] << 8), c1 = uint16_t(px[b + 2] | px[b + 3] << 8);
                if (c0 > c1) continue;  // four colour block, opaque
                uint32_t idx = uint32_t(px[b + 4]) | uint32_t(px[b + 5]) << 8 | uint32_t(px[b + 6]) << 16 |
                               uint32_t(px[b + 7]) << 24;
                for (int t = 0; t < 16; t++)
                    if (((idx >> (2 * t)) & 3) == 3) return true;  // index 3 is transparent black
            }
            return false;
        case Host::BC2:
            for (size_t b = 0; b + 16 <= px.size(); b += 16)
                for (int t = 0; t < 8; t++)
                    if ((px[b + t] & 0x0F) < 8 || (px[b + t] >> 4) < 8) return true;
            return false;
        case Host::BC3:
            for (size_t b = 0; b + 16 <= px.size(); b += 16) {
                uint8_t a0 = px[b], a1 = px[b + 1];
                uint8_t pal[8] = {a0, a1};
                if (a0 > a1) {
                    for (int i = 1; i < 7; i++) pal[i + 1] = uint8_t(((7 - i) * a0 + i * a1) / 7);
                } else {
                    for (int i = 1; i < 5; i++) pal[i + 1] = uint8_t(((5 - i) * a0 + i * a1) / 5);
                    pal[6] = 0;
                    pal[7] = 255;
                }
                uint64_t idx = 0;
                for (int i = 0; i < 6; i++) idx |= uint64_t(px[b + 2 + i]) << (8 * i);
                for (int t = 0; t < 16; t++)
                    if (pal[(idx >> (3 * t)) & 7] < 128) return true;
            }
            return false;
        default:
            return false;
    }
}

// an alpha tested texture's level 0 (w x h, rows pitch bytes apart) reduced to a CutoutMask: each mask texel takes the
// alpha of the texel at its centre. Null for a format whose alpha is not read here
std::shared_ptr<const CutoutMask> MakeCutoutMask(Host host, const std::vector<uint8_t>& px, uint32_t w, uint32_t h,
                                                 uint32_t pitch) {
    if (!w || !h || !pitch) return nullptr;
    auto alpha = [&](uint32_t x, uint32_t y) -> int {
        switch (host) {
            case Host::BGRA8: {
                size_t at = size_t(y) * pitch + size_t(x) * 4 + 3;
                return at < px.size() ? px[at] : 255;
            }
            case Host::BC1:
            case Host::BC2:
            case Host::BC3: {
                size_t bsz = host == Host::BC1 ? 8 : 16;
                size_t b = size_t(y / 4) * pitch + size_t(x / 4) * bsz;
                if (b + bsz > px.size()) return 255;
                uint32_t t = (y & 3) * 4 + (x & 3);
                if (host == Host::BC1) {
                    uint16_t c0 = uint16_t(px[b] | px[b + 1] << 8), c1 = uint16_t(px[b + 2] | px[b + 3] << 8);
                    if (c0 > c1) return 255;
                    uint32_t idx = uint32_t(px[b + 4]) | uint32_t(px[b + 5]) << 8 | uint32_t(px[b + 6]) << 16 |
                                   uint32_t(px[b + 7]) << 24;
                    return ((idx >> (2 * t)) & 3) == 3 ? 0 : 255;
                }
                if (host == Host::BC2) {
                    uint8_t v = px[b + t / 2];
                    return ((t & 1) ? v >> 4 : v & 0x0F) * 17;
                }
                uint8_t a0 = px[b], a1 = px[b + 1];
                uint8_t pal[8] = {a0, a1};
                if (a0 > a1) {
                    for (int i = 1; i < 7; i++) pal[i + 1] = uint8_t(((7 - i) * a0 + i * a1) / 7);
                } else {
                    for (int i = 1; i < 5; i++) pal[i + 1] = uint8_t(((5 - i) * a0 + i * a1) / 5);
                    pal[6] = 0;
                    pal[7] = 255;
                }
                uint64_t idx = 0;
                for (int i = 0; i < 6; i++) idx |= uint64_t(px[b + 2 + i]) << (8 * i);
                return pal[(idx >> (3 * t)) & 7];
            }
            default:
                return -1;
        }
    };
    if (alpha(0, 0) < 0) return nullptr;
    auto m = std::make_shared<CutoutMask>();
    const uint32_t detail = std::clamp(app::Get().rt_cutout_detail, 32u, CutoutMask::kSize);
    m->w = std::min(w, detail);
    m->h = std::min(h, detail);
    m->alpha.resize(size_t(m->w) * m->h);
    for (uint32_t y = 0; y < m->h; y++)
        for (uint32_t x = 0; x < m->w; x++) {
            uint32_t sx = uint32_t((x + 0.5f) * w / m->w), sy = uint32_t((y + 0.5f) * h / m->h);
            m->alpha[size_t(y) * m->w + x] = alpha(std::min(sx, w - 1), std::min(sy, h - 1)) >= 128 ? 255 : 0;
        }
    return m;
}

// Classify the opaque part of the original texture, not transparent atlas padding or replacement art.
static bool FoliageTexture(Host host, const std::vector<uint8_t>& px, uint32_t w, uint32_t h,
                           uint32_t pitch, const CutoutMask& mask) {
    foliage::Samples samples;
    for (uint32_t y = 0; y < mask.h; ++y) for (uint32_t x = 0; x < mask.w; ++x) {
        const uint32_t sx = std::min(w - 1, uint32_t((x + 0.5f) * w / mask.w));
        const uint32_t sy = std::min(h - 1, uint32_t((y + 0.5f) * h / mask.h));
        bool opaque = mask.alpha[size_t(y) * mask.w + x] != 0;
        if (!opaque) { samples.Add(false, 0, 0, 0); continue; }
        if (host == Host::BGRA8) {
            size_t at = size_t(sy) * pitch + size_t(sx) * 4;
            if (at + 4 > px.size()) return false;
            samples.Add(true, px[at + 2] / 255.f, px[at + 1] / 255.f, px[at] / 255.f);
        } else if (host == Host::BC1 || host == Host::BC2 || host == Host::BC3) {
            const size_t bs = host == Host::BC1 ? 8 : 16;
            const size_t at = size_t(sy / 4) * pitch + size_t(sx / 4) * bs + (bs - 8);
            if (at + 8 > px.size()) return false;
            const auto* b = px.data() + at;
            const uint16_t c0 = uint16_t(b[0] | b[1] << 8), c1 = uint16_t(b[2] | b[3] << 8);
            const uint32_t i = (b[4 + (sy & 3)] >> ((sx & 3) * 2)) & 3;
            auto c = foliage::BcColor(c0, c1, i, host == Host::BC1);
            samples.Add(true, c.r, c.g, c.b);
        } else return false;
    }
    return samples.IsFoliage();
}

// a texture's floor (Tex::floor_rgb, floor_a): the 4th percentile of its texels' brightest channel and of their alpha.
// DXT blocks by their darker endpoint and lowest alpha, which can only underestimate it
static void TextureFloor(Host host, const std::vector<uint8_t>& px, uint32_t w, uint32_t h, uint32_t pitch,
                         float& floor_rgb, float& floor_a, bool& shape, float* raw = nullptr) {
    floor_rgb = floor_a = 0;
    if (raw) *raw = 0;
    shape = false;
    uint32_t hist_c[64] = {}, hist_a[64] = {}, n = 0;
    auto add = [&](float c, float a) {
        hist_c[std::min(63, int(c * 63.0f + 0.5f))]++;
        hist_a[std::min(63, int(a * 63.0f + 0.5f))]++;
        n++;
    };
    auto c565 = [](uint16_t v, float o[3]) {
        o[0] = float(v >> 11) / 31.0f, o[1] = float((v >> 5) & 63) / 63.0f, o[2] = float(v & 31) / 31.0f;
    };
    if (host == Host::BGRA8) {
        if (px.size() < size_t(pitch) * (h - 1) + size_t(w) * 4) return;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint8_t* q = &px[size_t(y) * pitch + size_t(x) * 4];
                add(std::max({q[0], q[1], q[2]}) / 255.0f, q[3] / 255.0f);
            }
    } else if (host == Host::BC1 || host == Host::BC2 || host == Host::BC3) {
        const size_t block = host == Host::BC1 ? 8 : 16, colour = host == Host::BC1 ? 0 : 8;
        const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
        if (px.size() < size_t(bw) * bh * block) return;
        for (uint32_t by = 0; by < bh; by++)
            for (uint32_t bx = 0; bx < bw; bx++) {
                const uint8_t* b = &px[(size_t(by) * bw + bx) * block];
                float c0[3], c1[3];
                c565(uint16_t(b[colour] | b[colour + 1] << 8), c0);
                c565(uint16_t(b[colour + 2] | b[colour + 3] << 8), c1);
                float lo = std::min(std::max({c0[0], c0[1], c0[2]}), std::max({c1[0], c1[1], c1[2]}));
                float a = 1;
                if (host == Host::BC2) {
                    a = 1;
                    for (int i = 0; i < 16; i++) a = std::min(a, float((b[i / 2] >> ((i & 1) * 4)) & 15) / 15.0f);
                } else if (host == Host::BC3) {
                    a = std::min(b[0], b[1]) / 255.0f;
                } else if (uint16_t(b[0] | b[1] << 8) <= uint16_t(b[2] | b[3] << 8)) {
                    a = 0;  // three colours and transparent black: some texels may be cut
                    lo = 0;
                }
                add(lo, a);
            }
    } else {
        return;
    }
    if (!n) return;
    auto percentile = [&](const uint32_t* hist, uint32_t want) {
        uint32_t sum = 0;
        for (int i = 0; i < 64; i++)
            if ((sum += hist[i]) >= want) return float(i) / 63.0f;
        return 1.0f;
    };
    // a flat texture (a plain white card the vertices colour) has no background to take out; a high floor is the
    // effect itself, kept
    auto pick = [&](const uint32_t* hist) {
        const float lo = percentile(hist, std::max(1u, n / 25)), hi = percentile(hist, std::max(1u, n - n / 25));
        return hi - lo < 0.3f ? 0.0f : std::min(lo, 0.4f);
    };
    floor_rgb = pick(hist_c);
    floor_a = pick(hist_a);
    if (raw) {
        const float lo = percentile(hist_c, std::max(1u, n / 25)), hi = percentile(hist_c, std::max(1u, n - n / 25));
        *raw = hi - lo < 0.3f ? 0.0f : std::min(lo, 0.8f);
    }
    // a shape: some clear and some solid texels, under 12% between (its edges' antialiasing)
    uint32_t clear = 0, solid = 0, mid = 0;
    for (int i = 0; i < 64; i++) (i < 8 ? clear : i > 55 ? solid : mid) += hist_a[i];
    shape = clear > n / 50 && solid > n / 50 && mid * 100 < n * 12;
}

// the high quality HUD's sprites drawn by hudArt (kHudArtHlsl): the original's key (texturedumper::KeyOf), its art
struct HudArt { uint64_t key; uint8_t art; };
constexpr HudArt kHudArts[] = {
    {0x0a2dbaf78d18cf05ull, 1},  // dial_frame
    {0x2ca33155374640eeull, 2},  // dial_frame_aa
    {0xf34c854d3f84317full, 3},  // dial_MP_frame
    {0xdf5584e6e8167ff2ull, 4},  // map_frame
    {0xf0000e3b1de1c8fbull, 5},  // dial_bkg
    {0x49cbc470024888c2ull, 6},  // dial_halfcircle
    {0x54c3c3669e9dee52ull, 7},  // dial_halfcircle2
    {0xdf85ef4545f44c5eull, 8},  // dial_halfcircle_mask
    {0x83b394d6ee3033d9ull, 9},  // dial_halfcircle2_mask
    {0x327163ed00cd959dull, 10},  // map_mask
    {0x42578ee07391f35cull, 11},  // meters_boss_frame
    {0x5d9821ce93fc01e4ull, 12},  // meters_boss_healthmask
    {0xc3d22759e83754caull, 13},  // HUD_topbar
    {0x831afaaf171ce29cull, 14},  // HUD_bottombar
    {0x77562eb29f267183ull, 15},  // HUD_White_0
    {0xc83c0fe2376e169dull, 16},  // HUD_White_1
    {0x0a6dbc3af1072445ull, 17},  // HUD_White_2
    {0x9a9f8308f5e31fb0ull, 18},  // HUD_White_3
    {0xf26d352d10aa6b4eull, 19},  // HUD_White_4
    {0x6d88dce4b45e41f9ull, 20},  // HUD_White_5
    {0x3a19c82b31d883efull, 21},  // HUD_White_6
    {0xc1282cb098150eccull, 22},  // HUD_White_7
    {0x6c0b4251c5c138b6ull, 23},  // HUD_White_8
    {0x0bba75b61014a4fdull, 24},  // HUD_White_9
    {0x36fc040cc7cae255ull, 25},  // score
    {0x374a8420c7c1773cull, 26},  // radar_friendbase
    {0x60a882ac5dbff232ull, 27},  // radar_neutralbase
    {0xaa40677115e3d3f6ull, 28},  // radar_enemybase
    {0x54bf9cdcf325ea85ull, 29},  // map_repair
    {0x684853f1d7272e7aull, 30},  // map_pandora
    {0x6cee0fd742858f48ull, 31},  // map_plane
    {0x6fae499661552d8aull, 32},  // map_AAgun
    {0x8108658866b62879ull, 33},  // map_rob
    {0xf9c607ae761caa7cull, 34},  // map_race
    {0x557bafee949141bcull, 35},  // map_objective
    {0x60d7d66cd294bc02ull, 36},  // map_enemy
    {0x7affb59f00120553ull, 37},  // map_activity
    {0xb83dc2817c5b8306ull, 38},  // map_blip
    {0xb55d065f0b9e208cull, 39},  // map_Obj_blip
    {0x0423a7bab062dd89ull, 40},  // icon_plane
    {0x75bf59a20161dad1ull, 41},  // icon_race
    {0x825994a486acca68ull, 42},  // icon_aagun
    {0x9d48c16f226e774aull, 43},  // icon_repair
    {0xd47429773eded1f1ull, 44},  // icon_rob
    {0xeecf93cdc7d4f21bull, 45},  // icon_base
    {0x40c03e5c9ae700beull, 46},  // icon_circle
    {0x505a45eab1cc57b7ull, 47},  // icon_crate
    {0xec67f431ad0edbf4ull, 48},  // icon_info
    {0xf6a1391384594d14ull, 49},  // icon_sheriff
    {0x0d079201aa16d87eull, 50},  // ammo_shotgun
    {0x1875d7273a17bdbcull, 51},  // ammo_none
    {0x1c391ee6bc67e847ull, 52},  // ammo_rocket
    {0x354f168c2b436ecbull, 53},  // ammo_chainrocket
    {0x7334f5a8ea9f23bfull, 54},  // ammo_rocketcluster
    {0x73a23f59d50f4e2cull, 55},  // ammo_cannon
    {0x87f54c99b470c816ull, 56},  // ammo_armorpierce
    {0x8b52cb61069f4bb0ull, 57},  // ammo_tesla
    {0x8ba4dfb338367f0aull, 58},  // ammo_airtorpedo
    {0x8c1bbebc10eaec4aull, 59},  // ammo_detonator
    {0x9c4ef769d2a55791ull, 60},  // ammo_concussion
    {0x9f9d24a8923d53a5ull, 61},  // ammo_machinegun
    {0xe5c0261c849b1486ull, 62},  // ammo_gatling
    {0x6175d92eed39ad7dull, 63},  // separator
    {0x2d2556b67c905a74ull, 64},  // pausemenu_frame
    {0xdc69ed9ecec51c6aull, 65},  // threat_indicator
    {0xc9042a8ff9422a64ull, 66},  // zoom_overlay
};
uint8_t FindHudArt(uint64_t key) {
    for (const HudArt& a : kHudArts)
        if (a.key == key) return a.art;
    return 0;
}


// Tex::pt_*: what a particle's picture looks like, so a 3D object can be drawn in its place
static void ParticleStats(Host host, const std::vector<uint8_t>& px, uint32_t w, uint32_t h, uint32_t pitch, Tex& tx) {
    double cov = 0, asum = 0, n = 0, csum[3] = {}, wsum = 0, mid[2] = {}, rim[2] = {}, midn = 0, rimn = 0;
    uint32_t hist[64] = {};
    auto add = [&](float x, float y, float r, float g, float b, float a) {
        const float m = std::max({r, g, b});
        n++;
        if (a > 0.1f) cov++, asum += a;
        const float wgt = a * m;
        csum[0] += r * wgt, csum[1] += g * wgt, csum[2] += b * wgt, wsum += wgt;
        hist[std::min(63, int(m * a * 63.0f + 0.5f))]++;
        const float dx = x / float(w) - 0.5f, dy = y / float(h) - 0.5f, rr = std::sqrt(dx * dx + dy * dy);
        if (rr < 0.15f) mid[0] += a, mid[1] += m * a, midn++;
        else if (rr > 0.3f && rr < 0.48f) rim[0] += a, rim[1] += m * a, rimn++;
    };
    auto c565 = [](uint16_t v, float o[3]) {
        o[0] = float(v >> 11) / 31.0f, o[1] = float((v >> 5) & 63) / 63.0f, o[2] = float(v & 31) / 31.0f;
    };
    if (host == Host::BGRA8) {
        if (px.size() < size_t(pitch) * (h - 1) + size_t(w) * 4) return;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint8_t* q = &px[size_t(y) * pitch + size_t(x) * 4];
                add(x + 0.5f, y + 0.5f, q[2] / 255.0f, q[1] / 255.0f, q[0] / 255.0f, q[3] / 255.0f);
            }
    } else if (host == Host::BC1 || host == Host::BC2 || host == Host::BC3) {
        const size_t block = host == Host::BC1 ? 8 : 16, colour = host == Host::BC1 ? 0 : 8;
        const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
        if (px.size() < size_t(bw) * bh * block) return;
        for (uint32_t by = 0; by < bh; by++)
            for (uint32_t bx = 0; bx < bw; bx++) {
                const uint8_t* b = &px[(size_t(by) * bw + bx) * block];
                float c0[3], c1[3];
                c565(uint16_t(b[colour] | b[colour + 1] << 8), c0);
                c565(uint16_t(b[colour + 2] | b[colour + 3] << 8), c1);
                float a = 1;
                if (host == Host::BC2) {
                    a = 0;
                    for (int i = 0; i < 16; i++) a += float((b[i / 2] >> ((i & 1) * 4)) & 15) / 15.0f / 16.0f;
                } else if (host == Host::BC3) {
                    a = (b[0] + b[1]) / 510.0f;
                } else if (uint16_t(b[0] | b[1] << 8) <= uint16_t(b[2] | b[3] << 8)) {
                    a = 0.5f;
                }
                add(bx * 4 + 2.0f, by * 4 + 2.0f, 0.5f * (c0[0] + c1[0]), 0.5f * (c0[1] + c1[1]),
                    0.5f * (c0[2] + c1[2]), a);
            }
    } else {
        return;
    }
    if (!n) return;
    tx.pt_cover = float(cov / n);
    tx.pt_alpha = cov > 0 ? float(asum / cov) : 0.0f;
    if (wsum > 1e-6) {
        for (int c = 0; c < 3; c++) tx.pt_col[c] = float(csum[c] / wsum);
    }
    uint32_t want = uint32_t(n - n / 20), sum = 0;
    tx.pt_peak = 1;
    for (int i = 0; i < 64; i++)
        if ((sum += hist[i]) >= want) {
            tx.pt_peak = std::max(float(i) / 63.0f, 0.05f);
            break;
        }
    // a ring: its rim at least twice as dense as its middle, by alpha or by brightness
    if (midn > 0 && rimn > 0) {
        for (int k = 0; k < 2; k++) {
            const double cm = mid[k] / midn, cr = rim[k] / rimn;
            if (cr > 0.12 && cr > 2.2 * cm) tx.pt_ring = true;
        }
    }
}

void D3D12Backend::UploadTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p,
                                 const uint32_t* colours, bool same) {
    D3D12_RESOURCE_STATES st = same ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(tx.res.Get(), st, D3D12_RESOURCE_STATE_COPY_DEST);
    uint32_t faces = d.cube ? 6 : 1;
    std::vector<uint8_t> px;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < tx.levels; l++) {
            uint32_t pitch;
            DecodeLevel(d, l, f, p, colours, px, pitch);
            if (f == 0 && l == 0) {
                tx.cutout = !NoAlphaFormat(d.format) && HasCutout(fi.host, px) ? 1 : 0;
                tx.mask = tx.cutout == 1 && !d.cube ? MakeCutoutMask(fi.host, px, d.width, d.height, pitch) : nullptr;
                tx.foliage = tx.mask && !d.cube && d.depth <= 1 &&
                             FoliageTexture(fi.host, px, d.width, d.height, pitch, *tx.mask);
                tx.has_mean = false;
                if (uint64_t(d.width) * d.height <= 256 * 256) {
                    SkyStats st = ComputeSkyStats(fi.host, px, std::max(d.width, 1u), std::max(d.height, 1u));
                    tx.has_mean = st.ok;
                    std::memcpy(tx.mean, st.mean, sizeof(tx.mean));
                }
                if (uint64_t(d.width) * d.height <= 1024 * 1024 && !d.cube && d.depth <= 1)
                    TextureFloor(fi.host, px, std::max(d.width, 1u), std::max(d.height, 1u), pitch, tx.floor_rgb,
                                 tx.floor_a, tx.hud_shape, &tx.floor_raw);
                if (uint64_t(d.width) * d.height <= 512 * 512 && !d.cube && d.depth <= 1)
                    ParticleStats(fi.host, px, std::max(d.width, 1u), std::max(d.height, 1u), pitch, tx);
            }
            if (ext_) ext_->Decoded(d, fi, f, l, px, pitch, tx.flags);
            UploadTextureLevel(tx, f, l, px, pitch);
        }
    }
    Transition(tx.res.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

void FillTextureView(const Tex& tx, const TextureDesc& d, D3D12_SHADER_RESOURCE_VIEW_DESC& sv) {
    sv.Format = tx.fmt;
    if (d.cube) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sv.TextureCube.MipLevels = tx.levels;
    } else if (d.depth > 1) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sv.Texture3D.MipLevels = tx.levels;
    } else {
        sv.Texture2D.MipLevels = tx.levels;
    }
}

// a P8 texture's palette: its colours, their address (part of the texture's key) and their hash, all 0 without one
struct StagePalette {
    uint32_t colours[256] = {};
    uint32_t va = 0;
    uint64_t hash = 0;
};

// a P8 texture is decoded with the stage's palette: 256 colours, fewer by the size code in the top two bits
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette) {
    constexpr uint32_t kFmtP8 = 0x0B;          // D3DFMT_P8
    constexpr uint32_t kPaletteCommon = 0;     // D3DPalette: Common, its top two bits the size code
    constexpr uint32_t kPaletteData = 4;       // D3DPalette: Data, physical address of the colours
    constexpr uint32_t kPaletteSizeShift = 30;
    if (d.format != kFmtP8 || !s.palettes[size_t(stage)]) return;
    uint32_t header = s.palettes[size_t(stage)];
    palette.va = mem::VirtualFromPhysical(kernel::R32(header + kPaletteData));
    uint32_t size_code = kernel::R32(header + kPaletteCommon) >> kPaletteSizeShift;
    size_t bytes = (std::size(palette.colours) >> size_code) * sizeof(uint32_t);
    std::memcpy(palette.colours, kernel::HostPtr(palette.va), bytes);
    palette.hash = Hash(palette.colours, sizeof(palette.colours));
}

// a texture in guest memory: made again when its layout changed, uploaded again when its bytes did
ID3D12Resource* D3D12Backend::BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                               DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint64_t key = uint64_t(palette.va) << 32 | d.data;
    const uint32_t* colours = palette.va ? palette.colours : nullptr;
    Tex& tx = textures_[key];
    uint32_t total = TotalSize(d);
    bool same = SameTexture(tx, d);
    if (!same && !CreateTexture(tx, d, fi, key)) return nullptr;
    // cheap change check once per frame, and again after a lock: a title that refills one texture between draws
    // (Crimson Skies draws each line of menu text through the same one) locks it each time
    uint64_t epoch = DirtyEpoch(d.data);
    // XBE_TEXTURE_DIAG (with XBE_LOG): hashes every texture whole at every bind, so it is off unless asked for
    static const bool texture_diag = logx::kVerbose && std::getenv("XBE_TEXTURE_DIAG");
    if (texture_diag && same) {
        // diagnostic: a texture bound again in the same frame whose bytes changed, with or without a lock between
        uint64_t whole = Hash(kernel::HostPtr(d.data), total);
        if (tx.frame == presents_ + 1 && whole != tx.diag_hash && !tx.diag_told) {
            tx.diag_told = true;
            LOG_FIRST(64, "gpu: texture %08X (%ux%u format %02X, %u bytes) changed between two draws of one frame, %s",
                      d.data, d.width, d.height, d.format, total,
                      tx.epoch != epoch ? "locked between them" : "NOT locked between them");
        }
        tx.diag_hash = whole;
    }
    if (tx.frame != presents_ + 1 || !same || tx.palette != palette.hash || tx.epoch != epoch) {
        tx.frame = presents_ + 1;
        tx.epoch = epoch;
        tx.palette = palette.hash;
        const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        auto perf_t = PerfClock::now();
        uint64_t sig = MemSig(d.data, total) ^ DirtyEpoch(d.data) ^ palette.hash;
        g_perf.sig += PerfMs(perf_t);
        if (sig != tx.sig || !same) {
            PerfScope perf_up{g_perf.texup};
            g_perf.texups++;
            g_perf.texup_bytes += total;
            tx.sig = sig;
            UploadTexture(tx, d, fi, p, colours, same);
            tx.pack_gen = 0;
            tx.uploads++;
            // textures the modern effects replace, keyed as the texture packs key them; only a texture of one of
            // their shapes is hashed: the propwash's rings, ripples.tga (128x128 DXT5); the shore's foam, SH_Shore2
            // (256x256 DXT5), and its colour ramps, SH_waterRampNarrow and _drk (32x512 DXT5)
            constexpr uint64_t kRipplesKey = 0x3a67c96143db8b90ull, kShoreKey = 0x27e108b0de47f96full,
                               kRampKey = 0x3337d876fb3a9eb0ull, kRampDarkKey = 0xff192bc1f50dd810ull;
            // the spinning propellers' discs: prop.tga, prop_yellow.tga, Prop_devastator.tga (128x128 DXT5) and
            // ss_boss_prop.tga (256x256 DXT5)
            constexpr uint64_t kPropKeys[] = {0x9355b7dea59a4e9eull, 0xa6d00fb09ad9163dull, 0x49330834686d838full,
                                              0xd67373d4fe6232ceull};
            tx.cliff = false;
            tx.terrain_base = false;
            tx.cloud = 0;
            tx.lightning = 0;
            // Use the original sprite identity even when a replacement is loaded.
            // Cache it on upload so toggling the option never needs a texture reload.
            tx.grass_material = d.width == 128 && d.height == 128 && !d.cube &&
                d.depth <= 1 && d.format == 0x0C && texturedumper::KeyOf(d,p,nullptr) == 0xa382d449fc42c7c6ull;
            tx.marker = kNoMarker;
            if (!d.cube && d.depth <= 1 && !fi.depth && d.width == d.height &&
                (d.width == 32 || d.width == 64) && !colours) {
                switch (texturedumper::KeyOf(d, p, nullptr)) {
                    case 0x0c6b1f990f506fb7ull: tx.marker = kCornerBracket; break;
                    case 0x01b0af47353275a4ull: tx.marker = kFriendlyBracket; break;
                    case 0xc206a2bbeda8e65cull: tx.marker = kTrackingCross; break;
                    case 0x134d099bb5ae2fceull: tx.marker = kPointerSolid; break;
                    case 0xb3c13654027d741eull: tx.marker = kPointerOutline; break;
                    case 0x12483b4b5999d1feull: tx.marker = kGunsight; break;
                    case 0xd6b57e00aa6b01b7ull: tx.marker = kFriendlyGunsight; break;
                }
            }
            tx.art = 0;
            if (!d.cube && d.depth <= 1 && !fi.depth && !colours &&
                ((d.width == d.height && (d.width == 4 || d.width == 16 || d.width == 32 || d.width == 128 ||
                                          d.width == 256 || d.width == 512)) ||
                 (d.width == 128 && d.height == 32) || (d.width == 16 && d.height == 128) ||
                 (d.width == 512 && d.height == 128) || (d.width == 64 && d.height == 256)))
                tx.art = FindHudArt(texturedumper::KeyOf(d, p, nullptr));
            if (d.format == 0x0C && !d.cube && d.depth <= 1 && d.width == d.height &&
                (d.width == 128 || d.width == 256 || d.width == 512 || d.width == 1024)) {
                const auto key = texturedumper::KeyOf(d, p, nullptr);
                tx.cliff = tx.terrain_base = terrain::SolidTerrain(key);
                if (key == 0x4e9ee166e6bc762aull) tx.lightning = 1; // LightningFlash
                if (key == 0xf10ea38bee496298ull) tx.lightning = 2; // LightningBolt
            }
            tx.propwash = tx.shore = tx.shore_foam = tx.prop_disc = false;
            // the particle textures' kinds: the sizes they come in (16x64 tracers to 256x512 tornado)
            tx.pt_kind = tx.pt_sub = tx.pt_warm = tx.pt_family = 0;
            tx.pt_key = 0;
            if (!d.cube && d.depth <= 1 && !colours && d.width <= 256 && d.height <= 512 &&
                ((d.width == d.height && d.width >= 32) || (d.width == 16 && d.height == 64) ||
                 (d.width == 256 && d.height == 512))) {
                tx.pt_key = texturedumper::KeyOf(d, p, nullptr);
                if (const particles::ParticleKind* pkd = particles::FindParticleKind(tx.pt_key)) {
                    tx.pt_kind = uint8_t(pkd->mode + 1);
                    tx.pt_family = uint8_t(pkd->family);
                    tx.pt_sub = pkd->sub;
                    tx.pt_warm = pkd->warm;
                }
            }
            if (d.format == 0x0F && !d.cube && d.depth <= 1 &&
                ((d.width == 128 && d.height == 128) || (d.width == 256 && d.height == 256) ||
                 (d.width == 32 && d.height == 512) || (d.width == 512 && d.height == 1024) ||
                 (d.width == d.height && (d.width == 64 || d.width == 512 || d.width == 1024)))) {
                uint64_t k = texturedumper::KeyOf(d, p, nullptr);
                tx.cliff = tx.terrain_base = terrain::SolidTerrain(k);
                // Original DXT5 identities survive texture pack replacement.
                constexpr uint64_t clouds[] = {0x0a37c355776f9105ull, 0x98556debbe2f6f5full,
                                                0xff59058777123ad7ull, 0x801cebc556fbf879ull};
                for (unsigned i = 0; i < 4; ++i) if (k == clouds[i]) tx.cloud = i + 1;
                tx.propwash = k == kRipplesKey;
                tx.shore = k == kShoreKey || k == kRampKey || k == kRampDarkKey;
                tx.shore_foam = k == kShoreKey;
                for (uint64_t pk : kPropKeys) tx.prop_disc = tx.prop_disc || k == pk;
            }
        }
    }
    // a large linear 32 bit image magnified on screen is a video frame or a still: the shader upscales it
    if (app::Get().upscale_videos && scale_ > 1.2f && (d.format == 0x1E || d.format == 0x12) && d.width >= 320 &&
        d.height >= 240)
        info.flags |= kTexUpscale;
    if (tx.pack_gen != texturedumper::Generation()) LatchPackKey(tx, d, fi, colours);
    if (tx.pack_key) LatchPackImage(tx, ImmediatePicture(tx.pack_key, drawing_2d_, d.width, d.height, d.linear));
    if (tx.mat_key) {
        if (Tex* m = PackImage(tx.mat_key); m && m->res) {
            tx.mat = m;
            mat_maps_seen_++;
        }
    }
    const Tex* movie = MovieFrame(d);
    if (movie) info.flags &= ~kTexUpscale;  // already upscaled and deinterlaced: no comb blend
    if (tx.swap) info.flags &= ~kTexUpscale;  // a pack image: upscale() reads texels at the console's size
    // dumping: a linear texture the screen's 2D draws read (a font or menu picture the game loaded itself) whose
    // contents stayed the same (not a movie frame or a picture the game keeps redrawing; kGatherFrames presents). Its
    // bytes are keyed again after each upload: the title writes beside some textures every frame, which uploads them
    // again unchanged
    if (drawing_2d_ && d.linear && !tx.swap && !movie && texturedumper::DumpingScreen() && !d.cube && d.depth <= 1) {
        if (tx.ui_seen != tx.uploads) {
            tx.ui_seen = tx.uploads;
            uint64_t k = texturedumper::KeyOf(d, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), colours);
            if (k != tx.ui_key) {
                tx.ui_key = k;
                tx.ui_since = presents_;
                tx.gathered = false;
            }
        }
        if (!tx.gathered && presents_ - tx.ui_since >= kGatherFrames) {
            tx.gathered = true;
            texturedumper::DumpScreen(d, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), colours);
        }
    }
    const Tex& drawn = movie ? *movie : tx.swap ? *tx.swap : tx;
    // Live XFONT surfaces change every time a string changes. Never replace a score by a snapshot.
    if (drawing_2d_ && d.format == 0x1D && d.linear && d.height <= 128 && !tx.swap &&
        app::Get().custom_textures && !app::Get().modern_target_markers && !d.cube && d.depth <= 1)
        stages.text_stages |= 1u << stage;
    // the high quality HUD: every other HUD and menu picture (radar, maps, panels, gauges, fonts, icons) drawn by
    // hudSharp, a premultiplied bicubic of its texels at the screen's resolution, its alpha shapes' outlines sharp;
    // in flight a HUD piece drawn in 3D without a depth test too, if small (not the sky)
    else if (drawing_2d_ && app::Get().modern_target_markers && !tx.marker && !(tx.art && HudArtOn(tx)) && !movie && !fi.depth && !d.cube && d.depth <= 1 &&
             d.width <= 1024 && d.height <= 1024 &&
             (drawing_pre_ || (g_hud_scaling.load(std::memory_order_relaxed) && d.width * d.height <= 256 * 256))) {
        stages.text_stages |= 1u << (4 + stage);
        // the original's alpha decides: a texture pack's image of it has the same shape
        if (tx.hud_shape) stages.text_stages |= 1u << (8 + stage);
        hud_hq_[tx.hud_shape ? 1 : 0]++;
        if (!hud_hq_logged_ && hud_hq_[0] + hud_hq_[1] >= 2000) {
            hud_hq_logged_ = true;
            LOGR("high quality HUD: %llu HUD textures drawn so far, %llu of them shapes (edges at screen resolution), "
                 "%llu pictures (bicubic)", (unsigned long long)(hud_hq_[0] + hud_hq_[1]),
                 (unsigned long long)hud_hq_[1], (unsigned long long)hud_hq_[0]);
        }
    }
    stages.cutout[stage] = tx.cutout;
    stages.foliage[stage] = tx.foliage && !tx.cliff;
    stages.mat[stage] = tx.mat;
    stages.mask[stage] = &tx.mask;
    stages.cliff[stage] = tx.cliff;
    stages.ground[stage] = tx.terrain_base || tx.grass_material;
    if (tx.terrain_base) {
        stages.terrain_base = true;
        // per texture: a level mixes replaced and native terrain, and one global source logged at every switch
        const uint8_t source = tx.swap ? 2 : (texturedumper::Replacing() ? 1 : 0);
        if (source != tx.terrain_logged) {
            static uint32_t logged = 0;
            if (logged < 16 || tx.terrain_logged != 0xFF)
                LOGR("terrain: base %s, %u mips, texture replacements %s, mesh replacements %s",
                     tx.swap ? "replacement" : "native", drawn.levels, texturedumper::Replacing() ? "on" : "off",
                     app::Get().custom_meshes ? "on" : "off");
            ++logged;
            tx.terrain_logged = source;
        }
    }
    stages.cloud[stage] = tx.cloud;
    if (tx.lightning) stages.lightning = tx.lightning;
    stages.propwash[stage] = tx.propwash;
    stages.prop_disc[stage] = tx.prop_disc;
    stages.movie[stage] = (d.format == 0x1E || d.format == 0x12) && movies::IsMovie(d.width, d.height);
    stages.shore[stage] = tx.shore;
    stages.shore_foam[stage] = tx.shore_foam;
    FillTextureView(drawn, d, stages.sv[stage]);
    if (fi.depth) info.shadow = ShadowDepthKind(d.format);
    if (ext_) ext_->Sampled(d, nullptr, tx.flags, info);
    // the shader's drawing, unless the texture pack's image is to override it (hud_texture_override)
    if (drawing_2d_ && tx.marker && app::Get().modern_target_markers && !(app::Get().hud_texture_override && tx.swap))
        info.flags |= uint8_t(tx.marker << kMarkerShift);
    if (drawing_2d_ && tx.art && HudArtOn(tx)) info.art = tx.art;
    return drawn.res.Get();
}

// the playing movie's frame as its upscaled file has it, when that is decoded; null: draw the game's own
const Tex* D3D12Backend::MovieFrame(const TextureDesc& d) {
    constexpr uint32_t kLinA8R8G8B8 = 0x12, kLinX8R8G8B8 = 0x1E;
    if ((d.format != kLinX8R8G8B8 && d.format != kLinA8R8G8B8) || !movies::IsMovie(d.width, d.height)) {
        movie_frame_ = 0;
        return nullptr;
    }
    movies::Frame f;
    if (movies::Take(movie_frame_, f)) {
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (!movie_tex_.res || movie_tex_.res->GetDesc().Width != f.width || movie_tex_.res->GetDesc().Height != f.height) {
            if (movie_tex_.res) CurrentFrame().garbage.push_back(movie_tex_.res);
            movie_tex_ = Tex{};
            movie_tex_.fmt = DXGI_FORMAT_B8G8R8X8_UNORM;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td = Texture2DDesc(movie_tex_.fmt, f.width, f.height);
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&movie_tex_.res)))) {
                LOGE("movies: a %ux%u frame texture could not be made", f.width, f.height);
                movie_tex_ = Tex{};
                return nullptr;
            }
            st = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        Transition(movie_tex_.res.Get(), st, D3D12_RESOURCE_STATE_COPY_DEST);
        UploadTextureLevel(movie_tex_, 0, 0, f.bgrx, f.width * 4);
        Transition(movie_tex_.res.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        movie_frame_ = f.number;
    }
    // the decoder fell behind or the movie jumped: the game's own frame until it catches up
    if (!movie_tex_.res || !movies::Current(movie_frame_)) return nullptr;
    return &movie_tex_;
}

// after new bytes or a texture setting change: the name the pack and the dumps know the bytes by
void D3D12Backend::LatchPackKey(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint32_t* colours) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
    tx.pack_gen = texturedumper::Generation();
    tx.swap = nullptr;
    uint64_t key = texturedumper::Key(d, fi, p, colours);
    texturedumper::Dump(key, d, p, colours);
    // dumping alone keys the bytes too: the pack image is not drawn then
    tx.pack_key = texturedumper::Replacing() ? key : 0;
    tx.mat = nullptr;
    tx.mat_key = texturedumper::MaterialKey(key);
}

// the pack image for tx's bytes once it has loaded; textures with the same bytes share its GPU copy
void D3D12Backend::LatchPackImage(Tex& tx, bool immediate) {
    if (Tex* t = PackImage(tx.pack_key, immediate); t && t->res) tx.swap = t;
}

// the pack image for key once it has loaded (made now if this frame's budget allows); key 0 once settled: made, or
// none for it. Null while it still loads or waits for a frame with room
Tex* D3D12Backend::PackImage(uint64_t& key, bool immediate) {
    auto it = pack_textures_.find(key);
    if (it == pack_textures_.end()) {
        // at most so much a frame onto the GPU: a scene that needs many large images at once (a level's first
        // frames, a new area) takes them over a few frames, the game's own copy drawn meanwhile, not one long frame
        // (48 MB a frame made 40 to 50 ms frames for a second at each level's start: 16 MB and 3 ms of making them
        // keep a frame within a few ms of its usual, the whole level's set in place within a second or two)
        constexpr uint64_t kPackFrameBytes = 16ull << 20;
        constexpr double kPackFrameMs = 3.0;
        if (!immediate && (frame_pack_bytes_ >= kPackFrameBytes || frame_pack_ms_ >= kPackFrameMs)) return nullptr;
        const auto t0 = std::chrono::steady_clock::now();
        struct Timed {
            double& ms;
            std::chrono::steady_clock::time_point t0;
            ~Timed() { ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); }
        } timed{frame_pack_ms_, t0};
        texturedumper::Image img;
        texturedumper::Lookup got = texturedumper::Take(key, img, immediate);
        if (got == texturedumper::Lookup::Loading) return nullptr;
        if (got == texturedumper::Lookup::None) {
            if (LoadingPicture(key))
                LOG_FIRST(16, "texture pack: no usable loading image for %016llx (original retained)",
                          static_cast<unsigned long long>(key));
            key = 0;
            return nullptr;
        }
        it = pack_textures_.emplace(key, Tex{}).first;
        CreatePackTexture(it->second, img);
        if (immediate && it->second.res)
            LOGR("texture pack: screen image %016llx ready before draw (%ux%u)",
                 static_cast<unsigned long long>(key), img.width, img.height);
    }
    key = 0;
    return &it->second;
}

void D3D12Backend::CreatePackTexture(Tex& r, const texturedumper::Image& img) {
    r.fmt = img.format;
    r.levels = uint32_t(img.levels.size());
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(r.fmt, img.width, img.height);
    td.MipLevels = UINT16(r.levels);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&r.res)))) {
        LOGE("texture pack: a %ux%u image could not be made", img.width, img.height);
        return;
    }
    for (uint32_t l = 0; l < r.levels; l++) {
        UploadTextureLevel(r, 0, l, img.levels[l].px, img.levels[l].pitch);
        frame_pack_bytes_ += img.levels[l].px.size();
    }
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(r.res.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

// the pack's files changed: each image is made again when next drawn; Generation moved on, so every texture lets
// go of its old copy before it draws
void D3D12Backend::ReleasePackTextures() {
    for (auto& entry : pack_textures_) CurrentFrame().garbage.push_back(entry.second.res);
    pack_textures_.clear();
}

ID3D12Resource* D3D12Backend::BindTexture(const State& s, int stage, DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    D3D12_SHADER_RESOURCE_VIEW_DESC& sv = stages.sv[stage];
    info = {};
    sv = {};
    stages.rt[stage] = false;
    stages.k[stage] = 1;
    stages.wide[stage] = 0;
    stages.mat[stage] = nullptr;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sv.Texture2D.MipLevels = 1;
    TextureDesc d;
    if (!s.textures[size_t(stage)] || !Describe(s.textures[size_t(stage)], d)) return nullptr;
    const FormatInfo& fi = Format(d.format);
    info.kind = TextureKind(d);
    info.rect = d.linear;

    // rendered by the GPU: sample the target itself; DXT data loaded over a target's memory is not it
    uint64_t alt = 0;
    bool box = true;
    if (ext_) ext_->Sample(d.data, fi.depth, stage, alt, stages.k[stage], box);
    auto tit = targets_.find(SizedTargetKey(d.data, fi.depth, d.width, d.height) | alt);
    if (tit != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed) {
        return BindTargetTexture(s, stage, d, tit->second, box, stages);
    }
    return BindGuestTexture(s, stage, d, fi, stages);
}

// D3DTEXF: 1 point, 2 linear, 3 anisotropic
constexpr uint32_t kTexfLinear = 2;
constexpr uint32_t kTexfAnisotropic = 3;
// D3DTADDRESS values the samplers test
constexpr uint32_t kTaddressWrap = 1;
constexpr uint32_t kTaddressClamp = 3;

D3D12_SAMPLER_DESC StageSampler(const State& s, int i, const DrawTextures& stages, bool clamp, bool fixed,
                                uint32_t aniso) {
    D3D12_SAMPLER_DESC sd = {};
    const auto& t = s.tss[size_t(i)];
    uint32_t mag = t[kTssMagFilter];
    uint32_t min = t[kTssMinFilter];
    uint32_t mip = t[kTssMipFilter];
    // The original cliff material and its repeating detail layers must not jump between
    // mip levels or sharpen a subpixel texture footprint. Leave nonrepeating
    // auxiliary textures, HUD, shadow maps and render targets on their original samplers.
    const bool terrain_mips = stages.cliff_surface && !stages.rt[i] && !stages.info[i].shadow &&
                              stages.sv[i].ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
                              stages.sv[i].Texture2D.MipLevels > 1 &&
                              (stages.cliff[i] || (mip && min >= kTexfLinear &&
                               (t[kTssAddressU] == kTaddressWrap || t[kTssAddressV] == kTaddressWrap)));
    if (terrain_mips) {
        min = std::max(min, kTexfLinear);
        mip = kTexfLinear;
    }
    auto lin = [](uint32_t f) { return f >= kTexfLinear; };
    D3D12_FILTER_TYPE fmin = lin(min) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmag = lin(mag) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmip = mip == kTexfLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    sd.Filter = D3D12_FILTER(fmin << 4 | fmag << 2 | fmip);
    bool anisotropic = min == kTexfAnisotropic || mag == kTexfAnisotropic;
    uint32_t an = anisotropic ? std::max<uint32_t>(t[kTssMaxAnisotropy], 1) : 1;
    // forced only where the title filters across mip levels and the texture has them
    if (aniso && lin(min) && mip && stages.sv[i].Texture2D.MipLevels > 1 && !stages.info[i].shadow) an = aniso;
    if (an > 1) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = std::min<uint32_t>(an, 16);
    }
    // clamp: the draw's coordinates all lie in 0..1 (UnitTexcoords), so wrap is read as clamp, unless the fixed
    // function moves this stage's out of that range with a texture matrix or generates them
    if (fixed && ((t[kTssTexCoordIndex] >> 16 & 7) || (t[kTssTextureTransformFlags] & 7))) clamp = false;
    sd.AddressU = Address(clamp && t[kTssAddressU] == kTaddressWrap ? kTaddressClamp : t[kTssAddressU]);
    sd.AddressV = Address(clamp && t[kTssAddressV] == kTaddressWrap ? kTaddressClamp : t[kTssAddressV]);
    sd.AddressW = Address(t[kTssAddressW]);
    // the title can ask past the range the hardware takes
    sd.MipLODBias = std::clamp(Bits(t[kTssMipLodBias]), D3D12_MIP_LOD_BIAS_MIN, D3D12_MIP_LOD_BIAS_MAX);
    if (terrain_mips) sd.MipLODBias = std::max(0.0f, sd.MipLODBias);
    if (!terrain_mips && mip && stages.alpha_lod[i] > 0)
        sd.MipLODBias = std::max(float(D3D12_MIP_LOD_BIAS_MIN), sd.MipLODBias - stages.alpha_lod[i]);
    sd.MinLOD = float(t[kTssMaxMipLevel]);
    if (!terrain_mips && mip && stages.alpha_lod[i] > 0)
        sd.MinLOD = std::max(0.0f, sd.MinLOD - stages.alpha_lod[i]);
    sd.MaxLOD = mip ? D3D12_FLOAT32_MAX : sd.MinLOD;
    Color(t[kTssBorderColor], sd.BorderColor);
    if (stages.info[i].shadow) {
        // the console tests texel OP r, D3D12 tests r OP texel; with both reversed (g_reversed_depth) it is the same OP
        sd.Filter = lin(min) || lin(mag) ? D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT
                                         : D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        sd.ComparisonFunc = Cmp(s.rs[kRsShadowFunc]);
        sd.MaxAnisotropy = 0;
        // the border is a depth the sampler compares as it stands: in reversed depth it reverses too, or a white
        // border (the far plane, as titles set it so nothing outside the map is shadowed) tests as the near plane and
        // shadows everything around the map (Crimson Skies' plane shadow over water drew a black frame around it)
        if (g_reversed_depth)
            for (float& c : sd.BorderColor) c = 1.0f - c;
    }
    return sd;
}

uint32_t D3D12Backend::EnsureStageSamplers(const State& s, const DrawTextures& stages, bool clamp, bool fixed) {
    D3D12_SAMPLER_DESC sd[4];
    uint32_t aniso = app::Get().aniso;
    for (int i = 0; i < 4; i++) sd[i] = StageSampler(s, i, stages, clamp, fixed, aniso);
    uint64_t key = Hash(sd, sizeof(sd));
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    if (smp_used_ + 4 > kSamplerCount) {
        samplers_.clear();
        smp_used_ = 0;
    }
    uint32_t base = smp_used_;
    smp_used_ += 4;
    for (int i = 0; i < 4; i++) dev_->CreateSampler(&sd[i], Cpu(smp_heap_.Get(), base + i, smp_inc_));
    samplers_[key] = base;
    return base;
}

uint32_t SimpleState(const State& s, uint32_t method) {
    return s.simple[method >> 2];
}

constexpr uint32_t kQuadVertices = 6;  // a quad drawn as two triangles

DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count) {
    DrawShaders sh;
    // a shader made from a declaration alone (no program) is the fixed function pipeline on those inputs
    sh.prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // up to a quad with no depth test: it may be a pass over the whole target, see QuadHlsl; points never are
    bool points = a.topology == Topology::Points;
    sh.quad = count <= kQuadVertices && !s.rs[kRsZEnable] && !points;
    sh.fixed_transform = !sh.prog && !a.pretransformed;
    sh.sprite = points && sh.prog && s.rs[kRsPointSpriteEnable];
    if (!sh.prog) sh.fk = MakeFixedKey(s);
    return sh;
}

// the program's hash is cached in the guest shader object
void EnsureProgramHash(const State& s) {
    if (!s.vs->hash) s.vs->hash = Hash(s.vs->program.data(), s.vs->program.size() * 4) | 1;
}

// vertex shader cache key salts
constexpr uint64_t kDeclarationSalt = 0x10000;    // fixed function seed, above the 16 bit register mask
constexpr uint64_t kPretransformedSalt = 0x5A5A;  // screen space fixed function vertices, apart from untransformed
constexpr uint64_t kQuadSalt = 0xC3C30000;        // the QuadHlsl variant, apart from the plain shader
constexpr uint64_t kSpriteSalt = 0x3C3C0000;      // the SpriteSizeHlsl variant

uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh) {
    uint64_t seed = sh.prog ? s.vs->hash ^ a.regs : Hash(&s.vs_handle, 4, a.regs | kDeclarationSalt);
    uint64_t vkey = Hash(&a.decode, 8, seed);
    if (!sh.prog && a.pretransformed) vkey ^= kPretransformedSalt;
    if (sh.quad) vkey ^= kQuadSalt;
    if (sh.sprite) vkey ^= kSpriteSalt;
    if (!sh.prog) vkey = Hash(&sh.fk, sizeof(sh.fk), vkey);
    return vkey;
}

// a point sprite's program hands its point size to SpriteHlsl in tc3, whose coordinates the sprite makes
std::string SpriteSizeHlsl(std::string s) {
    const char* tc3 = "    o.tc3 = oT3;\n";
    size_t at = s.find(tc3);
    if (at == std::string::npos) {
        LOGE("d3d12: a vertex shader no longer fits SpriteSizeHlsl");
        return s;
    }
    s.replace(at, std::strlen(tc3), "    o.tc3 = oPts;\n");
    return s;
}

std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh) {
    if (sh.prog) {
        std::string src = VertexProgramHlsl(s.vs->program, a.regs, a.decode);
        return sh.sprite ? SpriteSizeHlsl(std::move(src)) : src;
    }
    return FixedVertexHlsl(a.regs, a.pretransformed, a.decode, sh.fk);
}

// sets sh.vh and sh.vs_code, compiling the shader on a cache miss
void D3D12Backend::EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh, bool may_wait) {
    auto vit = shader_src_.find(sh.vkey);
    if (vit != shader_src_.end()) {
        sh.vs_code = blobs_[vit->second].Get();
        sh.vh = vit->second;
        return;
    }
    if (!may_wait && dxc_ && JoinShader(sh.vkey)) {
        sh.vh = shader_src_.at(sh.vkey);
        sh.vs_code = blobs_[sh.vh].Get();
        return;
    }
    if (may_wait && dxc_ && !async_failed_.count(sh.vkey)) {
        sh.vs_code = CompileLater(sh.vkey, {}, [&] {
            std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
            return sh.quad ? QuadHlsl(std::move(src)) : src;
        }, "vs_5_0", sh.vh);
        if (sh.vs_code) shader_src_[sh.vkey] = sh.vh;
        return;
    }
    std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
    sh.vs_code = Compile(sh.quad ? QuadHlsl(std::move(src)) : src, "main", "vs_5_0", sh.vh);
    shader_src_[sh.vkey] = sh.vh;
}

bool D3D12Backend::BindStageTexturesAndTargets(const State& s, DrawTextures& stages) {
    SpanScope span_{this, "texture binding incl. creation"};
    draw_rt_ = bound_rt_;
    draw_ds_ = bound_ds_;
    {
        PerfScope perf_bind{g_perf.bind};
        for (int i = 0; i < 4; i++) stages.res[i] = BindTexture(s, i, stages);
    }
    // textures may have recorded copies that unbound the targets or moved them out of their target states
    if (bound_rt_ != draw_rt_ || bound_ds_ != draw_ds_) return BindTargets(s);
    if (bound_rt_) Transition(bound_rt_->res.Get(), bound_rt_->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (bound_ds_) Transition(bound_ds_->res.Get(), bound_ds_->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    return true;
}

constexpr uint64_t kPixelKeySalt = 0x9E3779B97F4A7C15ull;

// sets sh.ph and sh.ps_code, compiling the shader on a cache miss
void D3D12Backend::EnsurePixelShader(const PixelKey& pk, DrawShaders& sh, bool may_wait) {
    // pixel shaders share the map with vertex shaders, the salt keeps their keys apart
    auto pit = shader_src_.find(sh.pkey ^ kPixelKeySalt);
    if (pit != shader_src_.end()) {
        sh.ps_code = blobs_[pit->second].Get();
        sh.ph = pit->second;
        return;
    }
    const uint64_t key = sh.pkey ^ kPixelKeySalt;
    if (!may_wait && dxc_ && JoinShader(key)) {
        sh.ph = shader_src_.at(key);
        sh.ps_code = blobs_[sh.ph].Get();
        return;
    }
    if (may_wait && dxc_ && !async_failed_.count(key)) {
        sh.ps_code = CompileLater(key, {}, [&] { return PixelHlsl(pk); }, "ps_5_0", sh.ph);
        if (sh.ps_code) shader_src_[key] = sh.ph;
        return;
    }
    sh.ps_code = Compile(PixelHlsl(pk), "main", "ps_5_0", sh.ph);
    shader_src_[sh.pkey ^ kPixelKeySalt] = sh.ph;
}

// Required draws wait only for their own unfinished job. A failed worker
// leaves the normal synchronous compile and FXC recovery path in charge.
bool D3D12Backend::JoinShader(uint64_t key) {
    auto it = pending_shaders_.find(key);
    if (it == pending_shaders_.end()) return false;
    MsScope time{frame_compile_ms_};
    MsScope wait{shader_wait_ms_};
    ++shader_joins_;
    auto code = it->second.job.get();
    if (code) {
        uint64_t hash = it->second.hash;
        KeepBlob(hash, code);
        shader_src_[key] = hash;
        ++shaders_compiled_;
    } else {
        async_failed_.insert(key);
    }
    pending_shaders_.erase(it);
    return code.Get() != nullptr;
}

// Decode only the queued declaration and render state. No vertex, index or
// texture memory is read. The live draw still selects its exact shader keys.
void D3D12Backend::PreviewDraw(const State& s, uint32_t prim, uint32_t count) {
    constexpr size_t limit = 16;
    if (!count || prim < 5 || !s.rs[kRsZEnable] || !SimpleState(s, kMZWriteEnable)) return;
    if (pending_shaders_.size() >= limit) {
        HarvestWorkers();
        if (pending_shaders_.size() >= limit) return;
    }
    Assembled a{};
    if (!PreviewVertexLayout(s, a)) return;
    a.topology = Topology::Triangles;
    DrawShaders sh = ClassifyShaders(s, a, count);
    if (sh.prog) EnsureProgramHash(s);
    sh.vkey = VertexKey(s, a, sh);
    auto before = async_shaders_;
    if (!async_failed_.contains(sh.vkey)) EnsureVertexShader(s, a, sh, true);
    // Only predict ordinary 2D materials. The live draw still computes its
    // full key, including any replacement geometry or auxiliary targets.
    if (pending_shaders_.size() < limit) {
        TexInfo tex[4]{};
        for (int i = 0; i < 4; ++i) if (s.textures[i]) tex[i].kind = kTex2D;
        PixelKey pk = MakePixelKey(s, tex);
        sh.pkey = Hash(&pk, sizeof(pk));
        if (!async_failed_.contains(sh.pkey ^ kPixelKeySalt)) EnsurePixelShader(pk, sh, true);
        if (pending_psos_.size() < 10 && !SimpleState(s, kMSolidOffsetEnable))
            PreviewPipeline(s, a, sh);
    }
    preview_jobs_ += uint32_t(async_shaders_ - before);
}

void KeyBlend(const State& s, PsoKey& k) {
    k.blend = SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) {
        k.src = SimpleState(s, kMSrcBlend);
        k.dst = SimpleState(s, kMDestBlend);
        k.op = SimpleState(s, kMBlendOp);
    }
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    // console ARGB bytes to D3D12 RGBA bits
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
}

constexpr uint32_t kZUseW = 2;  // D3DZB_USEW

bool OffsetsPolygons(const State& s, Topology topology) {
    return topology == Topology::Triangles && SimpleState(s, kMSolidOffsetEnable);
}

// polygon offset slopes are per console pixel, an upscaled target's pixels are smaller
float HostSlopeScale(const State& s, const Target* ds) {
    return Bits(SimpleState(s, kMSlopeScale)) * (ds ? float(ds->h) / ds->gh : 1.0f);
}

void D3D12Backend::KeyDepthStencil(const State& s, const Assembled& a, PsoKey& k) {
    k.zen = s.rs[kRsZEnable] != 0;
    if (k.zen) {
        k.zwrite = SimpleState(s, kMZWriteEnable) != 0;
        k.zfunc = SimpleState(s, kMZFunc);
    }
    k.sten = s.rs[kRsStencilEnable] != 0;
    if (k.sten) {
        k.sfunc = SimpleState(s, kMStencilFunc);
        k.smask = SimpleState(s, kMStencilMask) & 0xFF;
        k.swmask = SimpleState(s, kMStencilWriteMask) & 0xFF;
        k.sfail = s.rs[kRsStencilFail];
        k.szfail = SimpleState(s, kMStencilZFail);
        k.spass = SimpleState(s, kMStencilPass);
    }
    // polygon offset: the slope here, toward the camera is up on reversed depth; the units are in ReversedDepthHlsl
    if (OffsetsPolygons(s, a.topology)) k.zslope = -HostSlopeScale(s, bound_ds_);
}

void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k) {
    uint32_t cull = s.rs[kRsCullMode];
    k.cull = cull != 0 && a.topology == Topology::Triangles;
    k.ccw = cull == kCullCw;  // culling clockwise leaves counter clockwise as the front
    k.fill = s.rs[kRsFillMode];
}

void D3D12Backend::BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k) {
    std::memset(&k, 0, sizeof(k));
    k.vs = vh;
    k.ps = ph;
    k.regs = a.regs;
    for (int r = 0; r < 16; r++) {
        if ((a.regs >> r) & 1) {
            const VertexElement& e = a.elements[size_t(r)];
            k.elements[r] = e.format | uint32_t(e.buffer) << 8 | uint32_t(e.offset) << 16;
        }
    }
    k.topo = uint32_t(a.topology);
    k.has_rt = bound_rt_ != nullptr;
    k.has_ds = bound_ds_ != nullptr;
    k.rtfmt = bound_rt_ ? bound_rt_->fmt : 0;
    KeyBlend(s, k);
    if (k.has_ds) KeyDepthStencil(s, a, k);
    KeyRasterizer(s, a, k);
}

// Start the driver pipeline as soon as both compiler jobs finish. Workers
// own their shader references and never touch the mutable draw state or maps.
void D3D12Backend::PreviewPipeline(const State& s, const Assembled& a, const DrawShaders& sh) {
    const auto v = pending_shaders_.find(sh.vkey);
    const auto p = pending_shaders_.find(sh.pkey ^ kPixelKeySalt);
    if ((!sh.vs_code && v == pending_shaders_.end()) || (!sh.ps_code && p == pending_shaders_.end())) return;
    PsoKey k;
    BuildPipelineKey(s, a, sh.vs_code ? sh.vh : v->second.hash, sh.ps_code ? sh.ph : p->second.hash, k);
    // Most world geometry uses the standard colour and depth targets.
    // Never use the preceding batch's bound targets for this prediction.
    k.has_rt = k.has_ds = 1;
    k.rtfmt = kBgra;
    KeyDepthStencil(s, a, k);
    const uint64_t h = DrawPipelineHash(k);
    if (psos_.contains(h) || pending_psos_.contains(h)) return;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    FillPipelineDesc(k, nullptr, nullptr, desc);
    ShaderResult vsJob = sh.vs_code ? ShaderResult{} : v->second.job;
    ShaderResult psJob = sh.ps_code ? ShaderResult{} : p->second.job;
    pending_psos_[h] = std::async(std::launch::async,
        [dev = dev_, root = root_, lib = &pso_lib_, h, k, desc, vsJob, psJob,
         vs = ComPtr<ID3DBlob>(sh.vs_code), ps = ComPtr<ID3DBlob>(sh.ps_code)]() mutable {
            if (!vs) vs = vsJob.get();
            if (!ps) ps = psJob.get();
            if (!vs || !ps) return ComPtr<ID3D12PipelineState>{};
            D3D12_INPUT_ELEMENT_DESC elements[16];
            desc.InputLayout = {elements, FillInputLayout(k, elements)};
            desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
            desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
            if (auto prior = lib->Load(h, desc)) return prior;
            return CreateDrawPipeline(dev.Get(), desc, h, *lib);
        });
    ++preview_pipelines_;
}

// alpha test off: compare always, in Cmp() minus 1 terms like the enabled test
constexpr float kAlphaTestAlways = float(D3D12_COMPARISON_FUNC_ALWAYS - 1);

// D3DRS_FOGTABLEMODE values
constexpr uint32_t kFogTableNone = 0;
constexpr float kFogTableLinear = 3.0f;

// table mode none under a vertex program: oFog is the blend factor, passed on as linear fog from 1 to 0
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c) {
    if (!s.rs[kRsFogEnable]) return;
    if (vertex_program && s.rs[kRsFogTableMode] == kFogTableNone) {
        c.fog[0] = 1.0f;
        c.fog[1] = 0.0f;
        c.fog[2] = 0.0f;
        c.fog[3] = kFogTableLinear;
        return;
    }
    // the game's own fog reaches as far as the draw distance setting takes its far value (draw_distance.cpp)
    const float reach = float(app::Get().draw_distance) / 100.0f;
    c.fog[0] = Bits(s.rs[kRsFogStart]) * reach;
    c.fog[1] = Bits(s.rs[kRsFogEnd]) * reach;
    c.fog[2] = Bits(s.rs[kRsFogDensity]) / reach;
    c.fog[3] = float(s.rs[kRsFogTableMode]);
}

void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c) {
    c.surf[0] = float(size.w);
    c.surf[1] = float(size.h);
    c.surf[2] = 1.0f / s.zscale;
    Color(s.rs[kRsFogColor], c.fog_color);
    c.misc[0] = float(SimpleState(s, kMAlphaRef) & 0xFF);
    c.misc[1] = SimpleState(s, kMAlphaTestEnable) ? float(Cmp(SimpleState(s, kMAlphaFunc)) - 1) : kAlphaTestAlways;
    c.misc[2] = float(Cmp(s.rs[kRsShadowFunc]) - 1);
    c.misc[3] = s.rs[kRsSpecularEnable] ? 1.0f : 0.0f;
}

void FillCombinerConstants(const State& s, DrawConstants& c) {
    for (int i = 0; i < 8; i++) {
        Color(SimpleState(s, kMPsConstant0 + i * 4), c.pc[i * 2]);
        Color(SimpleState(s, kMPsConstant1 + i * 4), c.pc[i * 2 + 1]);
    }
    Color(SimpleState(s, kMPsFinalConstant0), c.pc[16]);
    Color(SimpleState(s, kMPsFinalConstant1), c.pc[17]);
    Color(s.rs[kRsTextureFactor], c.tfactor);
}

constexpr float kGlowBoxTexels = 3.0f;  // console texels across the box each wide tap averages

void D3D12Backend::FillTexelConstants(int i, const TextureDesc& d, const DrawTextures& stages, DrawConstants& c) {
    c.texsize[i][0] = float(d.width);
    c.texsize[i][1] = float(d.height);
    if (!stages.rt[i]) return;
    float k = stages.k[i];
    // a 3 console texel box per tap keeps the console chain's glow width and brightness
    if (stages.wide[i] > 0) {
        float n = std::ceil(kGlowBoxTexels * stages.wide[i] * 0.5f);
        c.spread[i][0] = kGlowBoxTexels / (n * float(d.width) * k);
        c.spread[i][1] = kGlowBoxTexels / (n * float(d.height) * k);
        c.spread[i][2] = n;
    }
}

void D3D12Backend::FillTextureConstants(const State& s, const DrawShaders& sh, const DrawTextures& stages,
                                        DrawConstants& c) {
    for (int i = 0; i < 4; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d)) FillTexelConstants(i, d, stages, c);
        if (stages.rt[i]) c.rtshift[i] = RenderTargetShift(s, sh);
        const auto& t = s.tss[size_t(i)];
        c.bump[i][0] = Bits(t[kTssBumpEnvMat00]);
        c.bump[i][1] = Bits(t[kTssBumpEnvMat01]);
        c.bump[i][2] = Bits(t[kTssBumpEnvMat10]);
        c.bump[i][3] = Bits(t[kTssBumpEnvMat11]);
        c.bumpl[i][0] = Bits(t[kTssBumpEnvLScale]);
        c.bumpl[i][1] = Bits(t[kTssBumpEnvLOffset]);
    }
}

void MatMul(const float* x, const float* y, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            o[r * 4 + col] = x[r * 4] * y[col] + x[r * 4 + 1] * y[4 + col] + x[r * 4 + 2] * y[8 + col] +
                             x[r * 4 + 3] * y[12 + col];
        }
    }
}

// HLSL mul(row vector, matrix) with column major packing wants the transpose
void Transpose(const float* m, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) o[col * 4 + r] = m[r * 4 + col];
    }
}

void InverseTranspose3x3(const float* wv, float* n) {
    float det = wv[0] * (wv[5] * wv[10] - wv[6] * wv[9]) - wv[1] * (wv[4] * wv[10] - wv[6] * wv[8]) +
                wv[2] * (wv[4] * wv[9] - wv[5] * wv[8]);
    float id = det != 0 ? 1.0f / det : 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
            int r1 = (r + 1) % 3;
            int r2 = (r + 2) % 3;
            int c1 = (col + 1) % 3;
            int c2 = (col + 2) % 3;
            n[r * 4 + col] = (wv[r1 * 4 + c1] * wv[r2 * 4 + c2] - wv[r1 * 4 + c2] * wv[r2 * 4 + c1]) * id;
        }
    }
}

// D3DTRANSFORMSTATETYPE indices into s.transforms
constexpr size_t kTsView = 2;
constexpr size_t kTsProjection = 3;
constexpr size_t kTsTexture0 = 16;
constexpr size_t kTsWorld = 256;

void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c) {
    uint32_t gw = size.w;
    uint32_t gh = size.h;
    // world, view, projection, then the viewport inside the target
    float wv[16];
    float wvp[16];
    MatMul(s.transforms[kTsWorld].data(), s.transforms[kTsView].data(), wv);
    MatMul(wv, s.transforms[kTsProjection].data(), wvp);
    const auto& v = s.viewport;
    float sx = float(v.w) / gw;
    float sy = float(v.h) / gh;
    float ox = (2.0f * v.x + v.w) / gw - 1;
    float oy = 1 - (2.0f * v.y + v.h) / gh;
    float vpm[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, v.max_z - v.min_z, 0, ox, oy, v.min_z, 1};
    float full[16];
    MatMul(wvp, vpm, full);
    Transpose(full, c.wvp);
    Transpose(wv, c.wv);
    // normals take the inverse transpose of the upper 3x3
    float n[16] = {};
    InverseTranspose3x3(wv, n);
    Transpose(n, c.wvn);
    for (int t = 0; t < 4; t++) Transpose(s.transforms[kTsTexture0 + size_t(t)].data(), c.tm[t]);
}

// D3DLIGHT8 as floats: Type, Diffuse[4], Specular[4], Ambient[4], Position[3], Direction[3], Range, Falloff,
// Attenuation0 to 2, Theta, Phi
constexpr int kLightFloats = 26;
constexpr int kLightDiffuse = 1;
constexpr int kLightSpecular = 5;
constexpr int kLightAmbient = 9;
constexpr int kLightPosition = 13;
constexpr int kLightDirection = 16;
constexpr int kLightRange = 19;
constexpr int kLightFalloff = 20;
constexpr int kLightAttenuation0 = 21;
constexpr int kLightAttenuation1 = 22;
constexpr int kLightAttenuation2 = 23;
constexpr int kLightTheta = 24;
constexpr int kLightPhi = 25;

void LightToView(const std::array<uint32_t, kLightFloats>& l, const float* vm, float (&o)[7][4]) {
    float f[kLightFloats];
    std::memcpy(f, l.data(), sizeof(f));
    for (int j = 0; j < 4; j++) {
        o[0][j] = f[kLightDiffuse + j];
        o[1][j] = f[kLightSpecular + j];
        o[2][j] = f[kLightAmbient + j];
    }
    const float* pos = f + kLightPosition;
    const float* dir = f + kLightDirection;
    for (int j = 0; j < 3; j++) {
        o[3][j] = pos[0] * vm[j] + pos[1] * vm[4 + j] + pos[2] * vm[8 + j] + vm[12 + j];
        o[4][j] = dir[0] * vm[j] + dir[1] * vm[4 + j] + dir[2] * vm[8 + j];
    }
    o[3][3] = f[kLightRange];
    o[4][3] = f[kLightFalloff];
    o[5][0] = f[kLightAttenuation0];
    o[5][1] = f[kLightAttenuation1];
    o[5][2] = f[kLightAttenuation2];
    o[6][0] = std::cos(f[kLightTheta] * 0.5f);
    o[6][1] = std::cos(f[kLightPhi] * 0.5f);
}

void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c) {
    std::memcpy(c.mat, s.material.data(), sizeof(float) * 16);
    c.mat[4][0] = s.material[16];
    Color(s.rs[kRsAmbient], c.amb);
    // lights to view space
    const float* vm = s.transforms[kTsView].data();
    for (int i = 0; i < 8; i++) {
        if (!((fk.types >> (i * 2)) & 3)) continue;
        LightToView(s.lights[size_t(i)], vm, c.lt[i]);
    }
}

// a w buffer's clip range in the units of a draw's clip w
struct WRange {
    float near_w;
    float far_w;
};

// the projection's near and far clip w as D3DDevice_SetTransform finds them
WRange ProjectionWRange(const float* m) {
    float m33 = m[10];
    float m34 = m[11];
    float m43 = m[14];
    float m44 = m[15];
    if (m33 == m34 || m33 == 0) return {0, 1};
    return {m44 - m43 / m33 * m34, (m44 - m43) / (m33 - m34) * m34 + m44};
}

// NV097_SET_CLIP_MIN and MAX in buffer units, sent by D3DDevice_SetDepthClipPlanes
constexpr uint32_t kMClipMin = 0x394;
constexpr uint32_t kMClipMax = 0x398;
constexpr float kFallbackNear = 1.0f / 65536;  // of the far w, when no range is known

// Fixed function clip w is the host's view depth over the projection's range; a program's is in buffer units up to
// zscale, its near end the clip minimum the title sent
WRange DrawWRange(const State& s, bool program) {
    WRange r{0, s.zscale};
    if (!program) {
        r = ProjectionWRange(s.transforms[kTsProjection].data());
    } else if (SimpleState(s, kMClipMax)) {
        r.near_w = Bits(SimpleState(s, kMClipMin));
    }
    if (r.near_w <= 0 || r.near_w >= r.far_w) r.near_w = r.far_w * kFallbackNear;
    return r;
}

// ReversedDepthHlsl's zparams: x the w buffer's scale (0 for a z buffer), y its far w, z the polygon offset in units of
// the clip w for a w buffer, of depth for a z buffer
void D3D12Backend::FillDepthConstants(const State& s, const DrawShaders& sh, const PsoKey& k, DrawConstants& c) const {
    bool offset = OffsetsPolygons(s, Topology(k.topo));
    float units = offset ? Bits(SimpleState(s, kMDepthOffset)) : 0;
    c.zparams[3] = float(app::Get().soft_particle_depth) / 100.0f;  // the soft particles' depth (PixelHlsl)
    if (glow_pull_ > 0) c.zparams[3] = -glow_pull_;  // a glow's radius (kSoftGlow)
    if (s.rs[kRsZEnable] != kZUseW) {
        c.zparams[2] = units / s.zscale;
        return;
    }
    WRange r = DrawWRange(s, sh.prog);
    c.zparams[0] = r.near_w / (r.far_w - r.near_w);
    c.zparams[1] = r.far_w;
    c.zparams[2] = sh.prog ? units : units * r.far_w / s.zscale;
}

// a fresh copy of the draw's vertex constants, kept as the last upload
uint8_t* D3D12Backend::UploadVertexConstants(const State& s) {
    Alloc vc = Upload(sizeof(s.vsc), 256);
    std::memcpy(vc.cpu, s.vsc.data(), sizeof(s.vsc));
    std::memcpy(last_vsc_.data(), s.vsc.data(), sizeof(s.vsc));
    last_vsc_gpu_ = vc.gpu;
    return vc.cpu;
}

void D3D12Backend::UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k, const DrawTextures& stages,
                                   GuestExtent size, DrawConstants& c) {
    // the extension edits the uploaded copy, so its draws always get their own
    bool same = !ext_ && last_vsc_gpu_ && !std::memcmp(last_vsc_.data(), s.vsc.data(), sizeof(s.vsc));
    uint8_t* vsc = same ? nullptr : UploadVertexConstants(s);
    FillSurfaceConstants(s, size, c);
    // points: host pixels per console pixel, also keeps them off the far edge pull out of screen passes
    if (k.topo == uint32_t(Topology::Points)) c.surf[3] = TargetScale();
    // render state fog distances; this title fogs in its vertex programs and leaves 0 to 1 here, which is ignored
    if (s.rs[kRsFogEnable] && Bits(s.rs[kRsFogEnd]) > std::max(Bits(s.rs[kRsFogStart]), 100.0f))
        fog_end_seen_ = std::max(fog_end_seen_, Bits(s.rs[kRsFogEnd]));
    if (!ModernFog() || MissionDome()) FillFogConstants(s, sh.prog, c);
    // The sky draws before the world sets its fog colour. Retain the first
    // fogged depth writer on this camera for the next frame of the same sky.
    if (!world_fog_seen_ && sky_frame_.have && s.rt.data == sky_frame_.rt.data &&
        s.zs.data == sky_frame_.zs.data && sh.prog && k.zwrite && s.rs[kRsFogEnable]) {
        world_fog_ = s.rs[kRsFogColor];
        world_fog_seen_ = world_fog_valid_ = true;
    }
    FillCombinerConstants(s, c);
    if (ext_) ext_->Constants(reinterpret_cast<float(*)[4]>(vsc), c.ext, bound_rt_, k.blend ? k.src : 1);
    FillDepthConstants(s, sh, k, c);
    if (sh.prog && k.has_ds && s.rs[kRsZEnable] == 1 && rts_frame_.have &&
        s.rt.data == rts_frame_.rt.data && s.zs.data == rts_frame_.zs.data &&
        depth_precision::MeshDepthRow(rts_frame_.p.vp, s.vsc.data() + 110, s.vsc.data() + 96, c.mesh_depth)) {
        c.jitter[2] = 1;
        if (stages.cliff_surface) {
            static bool reported = false;
            if (!reported) LOGR("terrain stability: mesh depth matched RT camera");
            reported = true;
        }
    }
    FillTextureConstants(s, sh, stages, c);
    if ((k.zwrite || (k.blend && k.dst == 0x303)) && (c.misc[1] == 4 || c.misc[1] == 6) && c.misc[0] > 1) {
        for (int i=0; i<4; ++i) {
            if (stages.alpha_lod[i] <= 0 || stages.cutout[i] == 0) continue;
            c.alpha_distance[0] = float(i);
            c.alpha_distance[1] = std::min(1.0f, stages.alpha_lod[i]);
            const bool over = k.blend && k.dst == 0x303;
            // Straight-alpha cutouts write depth even for nearly transparent texels.
            // Let coverage choose the visible samples and blend those only once.
            const bool coverage_depth = over && k.zwrite && k.src == 0x302 && BlendOp(k.op) == D3D12_BLEND_OP_ADD;
            c.alpha_distance[2] = over && !coverage_depth ? 1.0f : 0.0f;
            c.alpha_distance[3] = coverage_depth ? 1.0f : 0.0f;
            break;
        }
    }
    // Use only alpha-tested, depth-writing 3D vegetation. Reject the known terrain and effect identities
    // even when another stage happens to contain green cutout texels.
    c.sway[0] = c.sway[1] = c.sway[2] = c.sway[3] = 0.0f;
    // the wind for the trees' sway and the painted blades (DrawConstants::wind)
    WindTick();
    {
        const float gust_now = wind_.GustNow(std::fmod(anim_seconds_, 6283.185307179586));
        c.wind[0][0] = wind_.Dir()[0], c.wind[0][1] = wind_.Dir()[1];
        c.wind[0][2] = wind_.Speed() * (1.0f + gust_now), c.wind[0][3] = wind_.Variation();
        c.wind[1][0] = gust_now, c.wind[1][1] = float(std::fmod(anim_seconds_, 6283.185307179586));
        c.wind[1][2] = wind_screen_[0], c.wind[1][3] = wind_screen_[1];
    }
    bool effect = stages.cliff_surface || stages.rt[0];
    for (unsigned i = 0; i < 4; ++i) {
        effect |= stages.cliff[i] || stages.cloud[i] || stages.propwash[i] || stages.prop_disc[i] || stages.shore[i];
    }
    if (stages.foliage_profile && !effect && !sh.quad && !sh.sprite &&
        (sh.prog || sh.fixed_transform) && k.topo == uint32_t(Topology::Triangles) && k.zwrite &&
        SimpleState(s, kMAlphaTestEnable) && bound_rt_ && bound_rt_->gw == guest_w_ &&
        bound_rt_->gh == guest_h_ && s.rs[kRsZEnable] == 1) {
        float wind = weather_init_ ? weather_.wind : float(app::Get().water_wind);
        c.sway[0] = foliage::Amplitude(app::Get().foliage_sway, wind * float(app::Get().wind_strength) * 0.01f);
        c.sway[1] = float(std::fmod(anim_seconds_, 6283.185307179586));
        c.sway[2] = float(stages.foliage_profile);
        // A transparent leaf edge writing depth over sky blocks later
        // scenery. Resolve coverage once, even when sway is turned off.
        if (k.blend && k.src == 0x302 && k.dst == 0x303 && BlendOp(k.op) == D3D12_BLEND_OP_ADD &&
            (c.misc[1] == 4 || c.misc[1] == 6)) {
            c.misc[0] = std::max(c.misc[0], c.misc[1] == 4 ? 127.0f : 128.0f);
            c.alpha_distance[3] = 2.0f;
        }
        // Object-specific phase: translation of the title's world rows, not screen position.
        if (sh.prog) {
            float phase = s.vsc[110][3] * 0.071f + s.vsc[111][3] * 0.047f + s.vsc[112][3] * 0.091f;
            if (std::isfinite(phase)) c.sway[3] = std::fmod(phase, 6.2831853f);
        }
        if (c.sway[0] > 0) ++foliage_draws_;
    }
    if (sh.fixed_transform) {
        FillTransformConstants(s, size, c);
        FillLightConstants(s, sh.fk, c);
    }
    if (!last_dc_gpu_ || std::memcmp(&last_dc_, &c, sizeof(c))) {
        Alloc dc = Upload(sizeof(DrawConstants), 256);
        std::memcpy(dc.cpu, &c, sizeof(c));
        last_dc_ = c;
        last_dc_gpu_ = dc.gpu;
    }
    if (last_vsc_gpu_ != binds_.vsc) cl_->SetGraphicsRootConstantBufferView(0, last_vsc_gpu_);
    if (last_dc_gpu_ != binds_.dc) cl_->SetGraphicsRootConstantBufferView(1, last_dc_gpu_);
    binds_.vsc = last_vsc_gpu_;
    binds_.dc = last_dc_gpu_;
}

void D3D12Backend::CaptureTextures(const State& s, const DrawTextures& stages) {
    for (int i = 0; i < 4; i++) {
        ID3D12Resource* res = stages.res[i];
        TextureDesc d;
        if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], d)) continue;
        bool tg = targets_.count(SizedTargetKey(d.data, Format(d.format).depth, d.width, d.height));
        fprintf(cap_, " | t%d %08X fmt %X %ux%u%s%s addr %u/%u border %08X", i, d.data, d.format, d.width, d.height,
                tg ? " target" : "", res ? "" : " unbound", s.tss[size_t(i)][kTssAddressU], s.tss[size_t(i)][kTssAddressV],
                s.tss[size_t(i)][kTssBorderColor]);
        if (res && !tg && stages.info[i].kind == kTex2D && cap_seen_.insert(d.data).second) {
            cap_tex_.push_back({res, stages.sv[i].Format, d.data, d.width, d.height});
        }
    }
}

// s.vsc holds the 192 vertex shader constants in hardware order: D3D register + 96
constexpr int kVsConstants = 192;
constexpr int kVsConstantBias = 96;

void D3D12Backend::CaptureInputs(const State& s, const Assembled& a, const DrawConstants& c) {
    fprintf(cap_, "\n     verts");
    uint32_t n = 0;
    for (int r = 0; r < 16; r++) n += (a.regs >> r) & 1;
    for (size_t v = 0; v < std::min<size_t>(4, n ? a.vertices.size() / (n * 4) : 0); v++) {
        fprintf(cap_, " [");
        for (uint32_t k = 0; k < n * 4; k++) fprintf(cap_, " %g", a.vertices[v * n * 4 + k]);
        fprintf(cap_, " ]");
    }
    for (int r = 0; r < kVsConstants; r++) {
        const auto& v = s.vsc[r];
        if (v[0] || v[1] || v[2] || v[3]) {
            fprintf(cap_, "\n     c%d %g %g %g %g", r - kVsConstantBias, v[0], v[1], v[2], v[3]);
        }
    }
    fprintf(cap_, "\n     pc");
    for (size_t r = 0; r < std::size(c.pc); r++) {
        fprintf(cap_, " (%.3f %.3f %.3f %.3f)", c.pc[r][0], c.pc[r][1], c.pc[r][2], c.pc[r][3]);
    }
}

// the draw's line: its state, then its textures
void D3D12Backend::CaptureDraw(const State& s, uint32_t prim, uint32_t count, const PsoKey& k, const DrawConstants& c,
                               const DrawTextures& stages) {
    fprintf(cap_,
            "%04u draw rt %08X ds %08X prim %u count %u vs %08X ps %08X blend %u %X %X zen %u %X zwrite %u "
            "zbias %d %.2f cull %u cw %X c0 %.3f %.3f %.3f %.3f",
            cap_i_++, s.rt.data, bound_ds_ ? s.zs.data : 0, prim, count, s.vs_handle, s.ps ? s.ps->handle : 0, k.blend,
            k.src, k.dst, k.zen, k.zfunc, k.zwrite, k.zbias, k.zslope, k.cull, k.wmask, c.pc[0][0], c.pc[0][1],
            c.pc[0][2], c.pc[0][3]);
    CaptureTextures(s, stages);
}

// small draws: their inputs and constants; then ends the draw's line
void D3D12Backend::EndDrawCapture(const State& s, const Assembled& a, uint32_t count, const DrawConstants& c) {
    if (count <= kQuadVertices) CaptureInputs(s, a, c);
    fputc('\n', cap_);
}

// each shader once, as translated
void D3D12Backend::CaptureShader(const char* kind, uint64_t key, const std::string& src) {
    if (!cap_sh_.insert(key).second) return;
    char name[48];
    snprintf(name, sizeof(name), "%s_%016llX.hlsl", kind, (unsigned long long)key);
    if (FILE* f = _wfopen((cap_dir_ / name).c_str(), L"w")) {
        fwrite(src.data(), 1, src.size(), f);
        fclose(f);
    }
    fprintf(cap_, "     %s\n", name);
}

void D3D12Backend::CaptureShaders(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk) {
    std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
    CaptureShader("vs", sh.vkey, sh.quad ? QuadHlsl(std::move(src)) : src);
    CaptureShader("ps", sh.pkey, PixelHlsl(pk));
}

D3D12_SRV_DIMENSION NullViewDimension(uint8_t kind) {
    if (kind == kTexCube) return D3D12_SRV_DIMENSION_TEXTURECUBE;
    if (kind == kTex3D) return D3D12_SRV_DIMENSION_TEXTURE3D;
    return D3D12_SRV_DIMENSION_TEXTURE2D;
}

// A small draw whose every float2 input lies in 0..1: sprites, HUD pieces, text, full screen passes. The console's
// pixel centres sample such a quad from its first texel to half a texel short of its far edge; upscaled, the far
// edge's last half texel is drawn too, and wrapped it blends in the opposite edge (thin dark lines on HUD sprites).
// Clamped, it takes the edge texel instead, which a wrapped texture used once over 0..1 has there anyway.
bool UnitTexcoords(const Assembled& a) {
    constexpr float kLo = -1e-4f;
    constexpr float kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;  // most vertices a small draw has
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    bool any = false;
    constexpr int kPositionRegister = 0;  // D3DVSDE_POSITION; 2D sprites send x, y in pixels as FLOAT2
    for (int r = kPositionRegister + 1; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            if (!(uv[0] >= kLo && uv[0] <= kHi && uv[1] >= kLo && uv[1] <= kHi)) return false;
        }
        any = true;
    }
    return any;
}

// UnitTexcoords only changes stages that wrap
bool AnyStageWraps(const State& s) {
    for (const auto& t : s.tss) {
        if (t[kTssAddressU] == kTaddressWrap || t[kTssAddressV] == kTaddressWrap) return true;
    }
    return false;
}

// the first slot of the stages' four views, made only when this frame has not made the same set yet
uint32_t D3D12Backend::EnsureViewSet(const DrawTextures& stages) {
    if (view_sets_frame_ != frame_) {
        view_sets_.clear();
        view_sets_frame_ = frame_;
    }
    uint64_t key = Hash(stages.sv, sizeof(stages.sv), Hash(stages.res, sizeof(stages.res)));
    auto it = view_sets_.find(key);
    if (it != view_sets_.end()) return it->second;
    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        dev_->CreateShaderResourceView(stages.res[i], &stages.sv[i], Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    view_sets_[key] = slot;
    return slot;
}

// a stage without a texture gets a null view of its kind; the samplers read the views after
void D3D12Backend::SetTextureViewsAndSamplers(const State& s, const Assembled& a, DrawTextures& stages) {
    for (int i = 0; i < 4; i++) {
        if (stages.res[i]) continue;
        stages.sv[i].ViewDimension = NullViewDimension(stages.info[i].kind);
        stages.sv[i].Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    }
    uint32_t views = EnsureViewSet(stages);
    if (views != binds_.views) cl_->SetGraphicsRootDescriptorTable(2, Gpu(srv_heap_.Get(), views, srv_inc_));
    binds_.views = views;
    bool fixed = !a.pretransformed && !((s.vs_handle & 1) && s.vs && !s.vs->program.empty());
    bool unit_uv = false;
    if (AnyStageWraps(s)) {
        if (a.mesh_upload_id) {
            auto it = mesh_unit_uv_.find(a.mesh_upload_id);
            if (it != mesh_unit_uv_.end()) unit_uv = it->second;
            else {
                unit_uv = UnitTexcoords(a);
                if (mesh_unit_uv_.size() >= 4096) mesh_unit_uv_.clear();
                mesh_unit_uv_.emplace(a.mesh_upload_id, unit_uv);
            }
        } else unit_uv = UnitTexcoords(a);
    }
    uint32_t samplers = EnsureStageSamplers(s, stages, unit_uv, fixed);
    if (samplers != binds_.samplers) cl_->SetGraphicsRootDescriptorTable(3, Gpu(smp_heap_.Get(), samplers, smp_inc_));
    binds_.samplers = samplers;
}

// viewport covers the target, the guest viewport is in the shader; scissor clips to it
void D3D12Backend::SetViewportScissor(const State& s, uint32_t gw) {
    float W = float(bound_rt_ ? bound_rt_->w : bound_ds_->w);
    float H = float(bound_rt_ ? bound_rt_->h : bound_ds_->h);
    D3D12_VIEWPORT vp{0, 0, W, H, 0, 1};
    const Target* bt = bound_rt_ ? bound_rt_ : bound_ds_;
    float sc = W / gw;                                       // across
    float sy = bt && bt->gh ? H / float(bt->gh) : sc;        // down
    LONG x0 = LONG(s.viewport.x * sc);
    LONG y0 = LONG(s.viewport.y * sy);
    LONG x1 = LONG((s.viewport.x + s.viewport.w) * sc);
    LONG y1 = LONG((s.viewport.y + s.viewport.h) * sy);
    if (s.scissor_count) {
        x0 = std::max(x0, LONG(s.scissors[0] * sc));
        y0 = std::max(y0, LONG(s.scissors[1] * sy));
        x1 = std::min(x1, LONG(s.scissors[2] * sc));
        y1 = std::min(y1, LONG(s.scissors[3] * sy));
    }
    D3D12_RECT rect{std::clamp<LONG>(x0, 0, LONG(W)), std::clamp<LONG>(y0, 0, LONG(H)),
                    std::clamp<LONG>(x1, 0, LONG(W)), std::clamp<LONG>(y1, 0, LONG(H))};
    bool same = binds_.rasterizer && !std::memcmp(&vp, &binds_.viewport, sizeof(vp)) &&
                !std::memcmp(&rect, &binds_.scissor, sizeof(rect));
    if (same) return;
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &rect);
    binds_.rasterizer = true;
    binds_.viewport = vp;
    binds_.scissor = rect;
}

void D3D12Backend::SetBlendFactorStencilRef(const State& s) {
    float bf[4];
    Color(SimpleState(s, kMBlendColor), bf);
    uint32_t ref = SimpleState(s, kMStencilRef) & 0xFF;
    if (binds_.output && !std::memcmp(bf, binds_.blend, sizeof(bf)) && ref == binds_.stencil) return;
    cl_->OMSetBlendFactor(bf);
    cl_->OMSetStencilRef(ref);
    binds_.output = true;
    std::memcpy(binds_.blend, bf, sizeof(bf));
    binds_.stencil = ref;
}

D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a) {
    if (a.topology == Topology::Points) return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    if (a.topology == Topology::Lines) {
        return a.strip ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP : D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    }
    return a.strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

void D3D12Backend::UploadVertexBuffers(const Assembled& a) {
    D3D12_VERTEX_BUFFER_VIEW vbv[16];
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        Alloc vb = Upload(b.bytes, 16);
        std::memcpy(vb.cpu, b.src, b.bytes);
        vbv[i] = {vb.gpu, b.bytes, b.stride};
    }
    cl_->IASetVertexBuffers(0, a.buffer_count, vbv);
}

// Upload immutable generated buffers once, into append-only default-heap pages.
// A mesh_upload_id changes whenever live vertex channels or replacement data change.
bool D3D12Backend::PersistentMesh(const Assembled& a, MeshUpload& out) {
    if (!app::Get().mesh_gpu_cache || !a.mesh_upload_id) return false;
    auto it = gpu_meshes_.find(a.mesh_upload_id);
    if (it != gpu_meshes_.end()) {
        mesh_pages_[it->second.page].last = presents_;
        out = it->second.views;
        ++mesh_gpu_hits_;
        return true;
    }
    ++mesh_gpu_misses_;
    auto& candidate = mesh_candidates_[a.mesh_upload_id % mesh_candidates_.size()];
    if (candidate.id != a.mesh_upload_id) {
        candidate = {a.mesh_upload_id, presents_};
        return false;  // DrawGeometry uses the allocator's frame-local upload
    }
    if (candidate.present == presents_) return false;
    const auto& b = a.buffers[0];
    const uint64_t iboff = (uint64_t(b.bytes) + 15) & ~15ull;
    const uint64_t ibytes = uint64_t(a.index_count) * 2;
    const uint64_t total = (iboff + ibytes + 15) & ~15ull;
    if (!total || total > kMeshPageBytes) return false;
    size_t pi = 0;
    const size_t limit = MeshPageLimit();
    for (; pi < mesh_pages_.size() && pi < limit; ++pi)
        if (!mesh_pages_[pi].resource || mesh_pages_[pi].used + total <= kMeshPageBytes) break;
    if (pi >= limit) return false;
    if (pi == mesh_pages_.size()) mesh_pages_.emplace_back();
    auto& page = mesh_pages_[pi];
    if (!page.resource) {
        if (stats_vram_budget_ && stats_vram_used_ > stats_vram_budget_ * 9 / 10) return false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        auto desc = BufferDesc(kMeshPageBytes);
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&page.resource)))) return false;
        page.state = D3D12_RESOURCE_STATE_COPY_DEST;
        page.used = 0;
    }
    auto upload = Upload(total, 16);
    std::memcpy(upload.cpu, b.src, b.bytes);
    std::memcpy(upload.cpu + iboff, a.index_src, size_t(ibytes));
    const uint64_t off = page.used;
    Transition(page.resource.Get(), page.state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyBufferRegion(page.resource.Get(), off, upload.res, upload.off, total);
    Transition(page.resource.Get(), page.state, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
    const auto gpu = page.resource->GetGPUVirtualAddress() + off;
    out = {{gpu, b.bytes, b.stride}, {gpu + iboff, uint32_t(ibytes), DXGI_FORMAT_R16_UINT}};
    page.used += total;
    page.last = presents_;
    gpu_meshes_.emplace(a.mesh_upload_id, CachedMesh{out, pi});
    return true;
}

void D3D12Backend::SweepMeshes() {
    const bool enabled = app::Get().mesh_gpu_cache;
    if (enabled && presents_ % 120 != 0) return;
    const bool pressure = stats_vram_budget_ && stats_vram_used_ > stats_vram_budget_ * 9 / 10;
    const size_t limit = pressure ? 16 : MeshPageLimit();
    for (size_t i = 0; i < mesh_pages_.size(); ++i) {
        auto& p = mesh_pages_[i];
        if (!p.resource || (enabled && i < limit && presents_ - p.last < (pressure ? 60 : 240))) continue;
        for (auto it = gpu_meshes_.begin(); it != gpu_meshes_.end();)
            if (it->second.page == i) it = gpu_meshes_.erase(it); else ++it;
        Release(std::move(p.resource)); // deferred until the current allocator fence, after older draws
        p.used = 0;
    }
}

void D3D12Backend::DrawGeometry(const Assembled& a) {
    // Generated RSM buffers are immutable for a unique mesh_upload_id (including live guest channels).
    // Reuse only within this allocator epoch; ResetFrame and synchronous Submit clear the views.
    if (a.mesh_upload_id && a.buffer_count == 1 && a.index_count && a.index16) {
        MeshUpload persistent{};
        if (PersistentMesh(a, persistent)) {
            cl_->IASetVertexBuffers(0, 1, &persistent.vb);
            const auto topology = PrimitiveTopology(a);
            if (topology != binds_.topology) cl_->IASetPrimitiveTopology(topology);
            binds_.topology = topology;
            cl_->IASetIndexBuffer(&persistent.ib);
            cl_->DrawIndexedInstanced(a.index_count, 1, 0, a.base_vertex, 0);
            return;
        }
        auto& cache = CurrentFrame().mesh_uploads;
        auto it = cache.find(a.mesh_upload_id);
        if (it == cache.end()) {
            const auto& b = a.buffers[0];
            auto vb = Upload(b.bytes,16);
            std::memcpy(vb.cpu,b.src,b.bytes);
            uint32_t ibytes = a.index_count*2;
            auto ib = Upload(ibytes,4);
            std::memcpy(ib.cpu,a.index_src,ibytes);
            it = cache.emplace(a.mesh_upload_id, MeshUpload{{vb.gpu,b.bytes,b.stride},{ib.gpu,ibytes,DXGI_FORMAT_R16_UINT}}).first;
        }
        const auto& u = it->second;
        cl_->IASetVertexBuffers(0,1,&u.vb);
        const auto topology = PrimitiveTopology(a);
        if (topology != binds_.topology) cl_->IASetPrimitiveTopology(topology);
        binds_.topology = topology;
        cl_->IASetIndexBuffer(&u.ib);
        cl_->DrawIndexedInstanced(a.index_count,1,0,a.base_vertex,0);
        return;
    }
    UploadVertexBuffers(a);
    D3D_PRIMITIVE_TOPOLOGY topology = PrimitiveTopology(a);
    if (topology != binds_.topology) cl_->IASetPrimitiveTopology(topology);
    binds_.topology = topology;
    if (a.index_count) {
        uint32_t ibytes = a.index_count * (a.index16 ? 2 : 4);
        Alloc ib = Upload(ibytes, 4);
        std::memcpy(ib.cpu, a.index_src, ibytes);
        D3D12_INDEX_BUFFER_VIEW ibv{ib.gpu, ibytes, a.index16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
        cl_->IASetIndexBuffer(&ibv);
        cl_->DrawIndexedInstanced(a.index_count, 1, 0, a.base_vertex, 0);
    } else {
        cl_->DrawInstanced(a.draw_count, 1, 0, 0);
    }
}

// calls the extension's EndDraw on every return from Draw once made
struct DrawEnd {
    Extension* e;
    ~DrawEnd() {
        if (e) e->EndDraw();
    }
};

// Assemble, timed and counted
bool D3D12Backend::AssembleDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count,
                                const uint8_t* indices, Assembled& a) {
    bool assembled;
    {
        PerfScope perf_assemble{g_perf.assemble};
        assembled = Assemble(s, prim, start, count, indices, a);
    }
    g_perf.verts += a.vertex_count;
    g_perf.raw += a.vertices.empty();
    return assembled;
}

bool D3D12Backend::EnsureQueries() {
    if (query_counts_) return true;
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_OCCLUSION, kQueries, 0};
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(uint64_t(kQueries) * sizeof(uint64_t));
    void* p = nullptr;
    bool made = SUCCEEDED(dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&query_heap_))) &&
                SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                        nullptr, IID_PPV_ARGS(&query_rb_))) &&
                SUCCEEDED(query_rb_->Map(0, nullptr, &p));
    if (!made) {
        LOG_FIRST(1, "d3d12: no occlusion queries, visibility tests stay pending");
        return false;
    }
    query_counts_ = static_cast<const uint64_t*>(p);
    return true;
}

// a draw while the title counts visible pixels gets an occlusion query of its own, kNoQuery otherwise
uint32_t D3D12Backend::BeginCountedDraw(const State& s) {
    if (!s.simple[kMCountEnable >> 2] || !EnsureQueries()) return kNoQuery;
    uint32_t query = query_next_++ % kQueries;
    cl_->BeginQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query);
    return query;
}

void D3D12Backend::EndCountedDraw(uint32_t query) {
    if (query == kNoQuery) return;
    cl_->EndQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query);
    uint64_t at = uint64_t(query) * sizeof(uint64_t);
    cl_->ResolveQueryData(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query, 1, query_rb_.Get(), at);
    counted_.push_back({query, SamplesPerPixel()});
}

// the console counts its own pixels: the bound target's scale and multisampling come out
float D3D12Backend::SamplesPerPixel() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw || !t->gh) return 1;
    float area = float(t->w) * float(t->h) / (float(t->gw) * float(t->gh));
    return area * float(t->res->GetDesc().SampleDesc.Count);
}

// reports whose draws the GPU has finished, written as the console's GPU writes them: time, count, then 0 for done
void D3D12Backend::DeliverReports() {
    constexpr uint32_t kTime = 0;
    constexpr uint32_t kTimeHigh = 4;
    constexpr uint32_t kCount = 8;
    constexpr uint32_t kStatus = 12;
    uint64_t done = CompletedFence();
    while (!reports_.empty() && reports_.front().fence <= done) {
        const Report& r = reports_.front();
        double pixels = 0;
        for (const Query& q : r.queries) pixels += double(query_counts_[q.index]) / q.samples_per_pixel;
        kernel::W32(r.va + kTime, uint32_t(presents_));
        kernel::W32(r.va + kTimeHigh, 0);
        kernel::W32(r.va + kCount, uint32_t(std::lround(pixels)));
        std::atomic_thread_fence(std::memory_order_release);
        kernel::W32(r.va + kStatus, 0);
        reports_.pop_front();
    }
}

constexpr uint32_t kPointList = 1;   // D3DPT_POINTLIST
constexpr uint32_t kTopDisable = 1;  // the XDK's D3DTOP_DISABLE
constexpr int kSpriteStage = 3;

// a program's point sprites under the fixed function stages: the XDK builds their combiners from stage 3 alone,
// the stage with the sprite's coordinates; a pixel shader reads t3 itself. SpriteStageZero disables stage 3.
bool SpriteOnStage3(const State& s, uint32_t prim) {
    bool prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    bool stage3 = s.tss[kSpriteStage][kTssColorOp] != kTopDisable;
    return prim == kPointList && prog && !s.ps && s.rs[kRsPointSpriteEnable] && stage3;
}

// stage 3 drawn as stage 0, the only stage
State SpriteStageZero(const State& s) {
    State moved = s;
    moved.tss[0] = s.tss[kSpriteStage];
    moved.textures[0] = s.textures[kSpriteStage];
    moved.palettes[0] = s.palettes[kSpriteStage];
    for (int i = 1; i < 4; i++) {
        moved.tss[i][kTssColorOp] = kTopDisable;
        moved.tss[i][kTssAlphaOp] = kTopDisable;
        moved.textures[i] = 0;
    }
    return moved;
}

// fit_hud: the present stretches the 4:3 frame to a wider output's shape, and with it the 2D the title draws over
// the frame (HUD, text, menus). Each 2D draw is narrowed back to its own shape about the screen's center, so the 2D
// keeps its 4:3 layout in the middle. Pinning draws to the edges split boxes made of several draws (a panel, its
// brackets and its text) apart. Draws across most of the width (backgrounds, fades, copies of the frame) and
// targets of other shapes (render to texture) are left as they were. So is a draw that reads a rendered image: it
// is an effect laid over the place in the scene the image was taken from (Crimson Skies' boost lens copies the
// frame around the plane and draws it back there; narrowed, it slid off the plane toward the center: a double image)
//
// A picture across the width before any of the frame's 3D (a loading screen, a menu's backdrop, a movie) is narrowed
// too, so it keeps its shape; fades and untextured fills still cover the whole width.
//
// Narrower than 4:3 (5:4, square, a portrait screen) the same holds down instead of across: the 2D is drawn shorter
// about the middle. A picture across the whole width before the 3D is fitted the same way: whole, in its shape,
// with bars beside it (or above and below on a narrow screen); never cropped, never stretched.
// hud: x' = x * hud.x + hud.y, y' = y * (1 + hud.z) + hud.w (zero z and w: as drawn)
// The game's cinematic bars (a strip across the whole width at the top or the bottom, drawn over the world) stop a
// fraction of a pixel short of the screen's sides and of the picture they frame, which at the output's scale left a
// line of the world's ragged edge (where its post passes and the upscaler's history run out) along each bar and a
// sliver at the right edge. Such a bar is drawn a little wider than the screen and one console pixel further in.
bool CinematicBar(const Assembled& a, GuestExtent size, bool before_3d, float hud[4]) {
    const float w = float(size.w), h = float(size.h);
    if (before_3d || a.x_max - a.x_min < 0.98f * w || a.y_max - a.y_min > 0.45f * h || a.y_max - a.y_min < 1) return false;
    const bool top = a.y_min <= 1.0f, bottom = a.y_max >= h - 1.0f;
    if (top == bottom) return false;
    constexpr float kIn = 1.5f;   // console pixels further into the picture
    constexpr float kOut = 3.0f;  // and past the screen's edge: a bar ending up to a pixel short of the bottom (or
                                  // top) left the picture's last row showing under it, at any output size
    const float bh = a.y_max - a.y_min;
    // y' = y * gy + off: the outer edge to past the screen's, the inner one kIn further in
    const float y0 = top ? -kOut : a.y_min - kIn, y1 = top ? a.y_max + kIn : h + kOut;
    const float gy = (y1 - y0) / bh;
    const float gx = 1.02f;       // past both sides
    hud[0] = gx;
    hud[1] = w / 2 * (1 - gx);
    hud[2] = gy - 1;
    hud[3] = y0 - a.y_min * gy;
    return true;
}

// hud_scale: the HUD made bigger or smaller with each element in its own shape. An element is the draws that overlap
// (a radar's disc, its brass ring, its view cone and blips; a box and its text), and all of its draws grow about one
// anchor that its whole outline gives: an element at the screen's edge (within an eighth of it, wholly on its side of
// the middle: the gauges, the radar, the score) grows from that edge or corner and stays on screen; one elsewhere or
// across the middle (target brackets, the aim, a message, the title logo) grows about its own centre. The elements are
// found each frame and used the next (the HUD barely moves between frames), so the first draw of one already has the
// anchor of all of it. Everything in screen space over the 3D is sized; pictures across the screen, the bars, movies,
// render to texture and the 2D before any 3D keep their size.
struct HudBox {
    float x0, y0, x1, y1, ax, ay;
};
// the HUD's elements: the draws that overlap merged into one box each frame (a radar's disc, ring, cone and blips),
// and last frame's boxes with the anchor each one's whole outline gives
struct HudGroups {
    std::vector<HudBox> cur, last;
    struct Point { float x, y; };
    std::vector<Point> projected;
};

void D3D12Backend::HudProjection(float x, float y) {
    if (!hud_groups_) hud_groups_ = std::make_unique<HudGroups>();
    hud_groups_->projected.push_back({x, y});
}

// where an element of this outline grows from: the edge or corner it sits at (within an eighth of it and wholly on
// its side of the middle), else its own centre

void HudAnchor(HudBox& b, float w, float h) {
    const float ex = w / 8, ey = h / 8, cx = w / 2, cy = h / 2;
    // the game draws text and logos on wide images with the content at one side (the title's logo on 160-672,
    // PRESS START on 276-788): the box's centre is not the content's. So an element across the middle grows about the
    // middle (it is centred); one wholly on screen near an edge is pinned to it; the rest grow about their centre.
    // Boxes are what is on screen (clipped to it)
    b.ax = b.x0 < cx && b.x1 > cx ? cx : b.x0 < ex ? 0.0f : b.x1 > w - ex ? w : (b.x0 + b.x1) / 2;
    b.ay = b.y0 < ey && b.y1 < cy ? 0.0f : b.y1 > h - ey && b.y0 > cy ? h : (b.y0 + b.y1) / 2;
}

float Overlap(const HudBox& a, float x0, float y0, float x1, float y1) {
    float ix = std::min(a.x1, x1) - std::max(a.x0, x0), iy = std::min(a.y1, y1) - std::max(a.y0, y0);
    return ix > 0 && iy > 0 ? ix * iy : 0.0f;
}

void HudFit(const Assembled& a, GuestExtent size, const DrawTextures& stages, bool before_3d, float hud[4],
            HudGroups& groups) {
    hud[0] = 1;
    hud[1] = 0;
    hud[2] = 0;
    hud[3] = 0;
    if (!a.pretransformed || size.w * 3 != size.h * 4) return;
    if (CinematicBar(a, size, before_3d, hud)) return;
    for (int i = 0; i < 4; i++)
        if (stages.rt[i] && !stages.info[i].shadow) return;
    const float w = float(size.w), h = float(size.h), cx = w / 2, cy = h / 2;
    bool movie = false;
    for (int i = 0; i < 4; i++) movie |= stages.movie[i];
    const bool across = a.x_max - a.x_min >= 0.9f * w;
    // the fit: the 2D's shape kept, narrowed across or down about the middle (1: as drawn)
    float kx = 1, ky = 1;
    const float k = (4.0f / 3.0f) / app::PresentAspect();
    if (app::Get().fit_hud && std::fabs(k - 1.0f) >= 1e-3f) {
        bool fit = true;
        if (across && !movie) {  // a movie's frame is always fitted, over 3D or not
            fit = before_3d && stages.res[0];  // fades, fills and copies of the frame cover the screen as drawn
            static uint32_t logged = 0;
            if (fit && logged++ % 2000 == 0)
                LOGR("fit_hud: a picture across the width before the 3D fitted in its shape (%u so far)", logged);
        }
        if (fit) kx = std::min(k, 1.0f), ky = std::min(1.0f / k, 1.0f);
    }
    // the HUD scale, about the element's anchor (ax, ay)
    float sc = 1, ax = cx, ay = cy;
    const float user = float(app::Get().hud_scale) / 100.0f;
    if (std::fabs(user - 1.0f) > 1e-3f && g_hud_scaling.load(std::memory_order_relaxed) && !before_3d && !movie &&
        !across && a.y_max - a.y_min < 0.9f * h &&
        a.x_max > a.x_min) {
        sc = user;
        // Compare the unclipped centre, including the widescreen side bands.
        // Integer rounding, odd sprite sizes and the half-pixel offset can
        // each shift it by half a guest pixel. Never merge a moving marker
        // into the radar or borrow a previous frame's anchor during a roll.
        const float mx = (a.x_min + a.x_max) * 0.5f, my = (a.y_min + a.y_max) * 0.5f;
        for (const auto& p : groups.projected) {
            if (std::fabs(mx - p.x) > 1.5f || std::fabs(my - p.y) > 1.5f) continue;
            hud[0] = kx * sc;
            hud[1] = kx * mx * (1 - sc) + cx * (1 - kx);
            hud[2] = ky * sc - 1;
            hud[3] = ky * my * (1 - sc) + cy * (1 - ky);
            return;
        }
        // what is on screen of it: a picture running past the edge (the radar's disc, a padded text line) counts
        // by its visible part
        const float x0 = std::max(a.x_min, 0.0f), y0 = std::max(a.y_min, 0.0f);
        const float x1 = std::max(std::min(a.x_max, w), x0 + 1), y1 = std::max(std::min(a.y_max, h), y0 + 1);
        const float area = std::max((x1 - x0) * (y1 - y0), 1.0f);
        // the anchor: last frame's element this draw lies mostly in (its whole outline's), else its own
        const HudBox* best = nullptr;
        float best_o = 0.5f * area;
        for (const HudBox& g : groups.last)
            if (float o = Overlap(g, x0, y0, x1, y1); o >= best_o) best_o = o, best = &g;
        // or a roughly square picture centred in an element, larger than it (the radar's disc: 369-727 by -97-261
        // around its ring at 484-612 by 18-146): a backdrop or halo of that element. Not a text line (8 to 1)
        // whose centre happens to fall on one (the score's "$2000" over the radar)
        if (!best) {
            const float dw = a.x_max - a.x_min, dh = a.y_max - a.y_min;
            if (dh > 0 && dw < 2 * dh && dh < 2 * dw)
                for (const HudBox& g : groups.last)
                    if (mx >= g.x0 && mx <= g.x1 && my >= g.y0 && my <= g.y1 &&
                        (!best || (g.x1 - g.x0) * (g.y1 - g.y0) < (best->x1 - best->x0) * (best->y1 - best->y0)))
                        best = &g;  // the smallest such element: the one it belongs to
        }
        if (best) {
            ax = best->ax, ay = best->ay;
        } else {
            HudBox own{x0, y0, x1, y1, 0, 0};
            HudAnchor(own, w, h);
            ax = own.ax, ay = own.ay;
            // alone and running past an edge, not across the middle: padded, its content at the other side
            if (ax != cx) {
                if (a.x_max > w + 1) ax = x0;
                else if (a.x_min < -1) ax = x1;
            }
            if (a.y_max > h + 1) ay = y0;
            else if (a.y_min < -1) ay = y1;
        }
        // this frame's elements: the draws that overlap or touch (within 2 console pixels: a frame made of tiles,
        // a radar's disc and ring) joined into one, and elements a draw links merged; each up to most of the screen
        constexpr float kTouch = 2.0f;
        const float max_w = 0.9f * w, max_h = 0.75f * h;
        auto touches = [&](const HudBox& g, float bx0, float by0, float bx1, float by1) {
            return g.x0 <= bx1 + kTouch && bx0 <= g.x1 + kTouch && g.y0 <= by1 + kTouch && by0 <= g.y1 + kTouch;
        };
        // a wide picture (half the screen or more of it on screen) is a padded text line or logo, mostly empty (the score's "$2000", PRESS START): it never joins others, or the radar beside it would
        // be pulled to the middle and the title's lines into one another
        const bool padded = x1 - x0 >= 0.5f * w || y1 - y0 >= 0.5f * h;
        if (!padded) {
            HudBox u{x0, y0, x1, y1, 0, 0};
            for (size_t i = 0; i < groups.cur.size();) {
                const HudBox& g = groups.cur[i];
                float ux0 = std::min(u.x0, g.x0), uy0 = std::min(u.y0, g.y0);
                float ux1 = std::max(u.x1, g.x1), uy1 = std::max(u.y1, g.y1);
                if (touches(g, u.x0, u.y0, u.x1, u.y1) && ux1 - ux0 < max_w && uy1 - uy0 < max_h) {
                    u = {ux0, uy0, ux1, uy1, 0, 0};
                    groups.cur.erase(groups.cur.begin() + std::ptrdiff_t(i));
                    i = 0;  // the grown box may touch one passed before
                } else {
                    i++;
                }
            }
            if (groups.cur.size() < 256) groups.cur.push_back(u);
        }
    }
    if (kx == 1 && ky == 1 && sc == 1) return;
    // x' = cx + (ax + (x - ax) * sc - cx) * kx, and y the same
    hud[0] = kx * sc;
    hud[1] = kx * ax * (1 - sc) + cx * (1 - kx);
    hud[2] = ky * sc - 1;
    hud[3] = ky * ay * (1 - sc) + cy * (1 - ky);
}

void D3D12Backend::CensusDraw(const State& s, const Assembled& a, const DrawShaders& sh, uint32_t count) {
    Census& c = *census_;
    if (c.order.size() < 48) {
        char line[200];
        const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
        std::snprintf(line, sizeof(line), "%016llX %s n %u zen %u zwrite %u blend %u alphatest %u target %ux%u",
                      sh.prog ? (unsigned long long)s.vs->hash : 0ull, a.pretransformed ? "2D" : "3D", count,
                      s.rs[kRsZEnable], SimpleState(s, kMZWriteEnable), SimpleState(s, kMBlendEnable),
                      SimpleState(s, kMAlphaTestEnable), t ? t->gw : 0, t ? t->gh : 0);
        c.order.push_back(line);
    }
    if (a.pretransformed) c.Add(c.pre2d, count);
    else if (sh.prog) {
        c.Add(c.prog, count);
        c.Add(c.programs[s.vs->hash], count);
        CensusDump(s, a, count);
        CensusCamera(s, a);
        // up to 16 vertices through World (c14-c16): where in the world the program draws
        Census::Extent& e = c.extents[s.vs->hash];
        e.draws++;
        uint32_t n = a.index_count ? a.index_count : a.draw_count;
        for (uint32_t k = 0, step = std::max(n / 16, 1u); k < n; k += step) {
            int64_t v = k;
            if (a.index_count)
                v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[k]
                                      : static_cast<const uint32_t*>(a.index_src)[k]) + a.base_vertex;
            float o[3];
            if (v < 0 || !ReadVertexPosition(a, uint32_t(v), o)) break;
            for (int r = 0; r < 3; r++) {
                const auto& row = s.vsc[size_t(96 + 14 + r)];
                float w = row[0] * o[0] + row[1] * o[1] + row[2] * o[2] + row[3];
                e.lo[r] = std::min(e.lo[r], w);
                e.hi[r] = std::max(e.hi[r], w);
            }
        }
    } else {
        c.Add(c.fixed, count);
        static const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        if (!std::memcmp(s.transforms[256].data(), id, sizeof(id))) c.fixed_world_identity++;  // D3DTS_WORLD
    }
    if (a.topology == Topology::Points) c.Add(c.points, count);
    if (!s.rs[kRsZEnable]) c.Add(c.nodepth, count);
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (t) {
        if (t->gw != guest_w_ || t->gh != guest_h_) c.Add(c.offscreen, count);
        c.Add(c.targets[uint64_t(t->gw) << 32 | t->gh], count);
    }
    if (s.textures[0]) c.textures.insert(s.textures[0]);
}

// logs\census\<program>.txt: the program as HLSL, then for up to 4 draws its constants (as D3D registers, -96 to
// 95) and first vertices, to find where the title keeps its matrices
void D3D12Backend::CensusDump(const State& s, const Assembled& a, uint32_t count) {
    uint32_t& n = census_dumped_[s.vs->hash];
    if (n >= 4) return;
    std::filesystem::path dir = app::ExeDir() / "logs" / "census";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char name[32];
    std::snprintf(name, sizeof(name), "%016llX.txt", (unsigned long long)s.vs->hash);
    FILE* f = _wfopen((dir / name).c_str(), n ? L"ab" : L"wb");
    if (!f) return;
    if (!n) {
        fprintf(f, "// vertex program %016llX, %zu instructions, inputs %04X\n", (unsigned long long)s.vs->hash,
                s.vs->program.size() / 4, a.regs);
        std::string src = VertexProgramHlsl(s.vs->program, a.regs, a.decode);
        fwrite(src.data(), 1, src.size(), f);
    }
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    fprintf(f, "\n==== draw %u: frame %llu, %u vertices, target %ux%u, zen %u, stage 0 texture %08X\n", n,
            (unsigned long long)presents_, count, t ? t->gw : 0, t ? t->gh : 0, s.rs[kRsZEnable], s.textures[0]);
    for (int i = 0; i < 192; i++) {
        const auto& v = s.vsc[size_t(i)];
        if (v[0] == 0 && v[1] == 0 && v[2] == 0 && v[3] == 0) continue;
        fprintf(f, "c%-4d %14.6g %14.6g %14.6g %14.6g\n", i - 96, v[0], v[1], v[2], v[3]);
    }
    // the first vertices of the converted path, in register order
    uint32_t regs = 0;
    for (int r = 0; r < 16; r++) regs += (a.regs >> r) & 1;
    for (uint32_t i = 0; i < 3 && regs && (i + 1) * regs * 4 <= a.vertices.size(); i++) {
        const float* v = &a.vertices[i * regs * 4];
        fprintf(f, "vertex %u v0 %g %g %g %g\n", i, v[0], v[1], v[2], v[3]);
    }
    fclose(f);
    n++;
}

// a general 4x4 inverse, row major; false when singular
bool Invert4(const float* m, float* out);

// the camera of the frame from a programmable world draw: View x Projection = c0-c3 x inverse(World c14-c17), its
// inverse, and the eye (where clip x, y and w are 0)
void D3D12Backend::PvolCamera(const State& s) {
    float wvp[16], world[16], inv_world[16], vp[16], inv[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            wvp[r * 4 + c] = s.vsc[size_t(96 + r)][size_t(c)];
            world[r * 4 + c] = s.vsc[size_t(96 + 14 + r)][size_t(c)];
        }
    if (!Invert4(world, inv_world)) return;
    MatMul(wvp, inv_world, vp);
    if (!Invert4(vp, inv) || !(std::fabs(inv[14]) > 1e-12f)) return;
    for (float v : inv)
        if (!std::isfinite(v)) return;
    std::memcpy(pvcam_inv_, inv, sizeof(inv));
    std::memcpy(pvcam_vp_, vp, sizeof(vp));
    for (int r = 0; r < 3; r++) pvcam_eye_[r] = inv[r * 4 + 2] / inv[14];
    pvcam_frame_ = presents_;
}

bool Invert4(const float* m, float* out) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 8; c++) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r);
    for (int c = 0; c < 4; c++) {
        int piv = c;
        for (int r = c + 1; r < 4; r++)
            if (std::abs(a[r][c]) > std::abs(a[piv][c])) piv = r;
        if (std::abs(a[piv][c]) < 1e-12) return false;
        std::swap(a[c], a[piv]);
        double d = a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] /= d;
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            double f = a[r][c];
            for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[r * 4 + c] = float(a[r][c + 4]);
    return true;
}

void D3D12Backend::CensusCamera(const State& s, const Assembled& a) {
    Census& c = *census_;
    const Target* t = bound_rt_;
    if (!t || t->gw != guest_w_ || t->gh != guest_h_ || !s.rs[kRsZEnable] || a.pretransformed) return;
    float wvp[16], world[16], inv[16], vp[16];
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) {
            wvp[r * 4 + k] = s.vsc[size_t(96 + r)][size_t(k)];
            world[r * 4 + k] = s.vsc[size_t(96 + 14 + r)][size_t(k)];
        }
    if (!Invert4(world, inv)) return;
    MatMul(wvp, inv, vp);  // the registers are rows acting on column vectors: WVP = VP x World
    // the eye at c18 is where the clip w row is zero
    const auto& e = s.vsc[96 + 18];
    float w = vp[12] * e[0] + vp[13] * e[1] + vp[14] * e[2] + vp[15];
    float wscale = std::abs(vp[12]) + std::abs(vp[13]) + std::abs(vp[14]);
    if (std::abs(w) <= 1e-3f * std::max(1.0f, wscale * (std::abs(e[0]) + std::abs(e[1]) + std::abs(e[2])))) c.eye_on++;
    if (!c.have_vp) {
        std::memcpy(c.vp, vp, sizeof(vp));
        c.have_vp = true;
    }
    float err = 0, mag = 0;
    for (int i = 0; i < 16; i++) {
        err = std::max(err, std::abs(vp[i] - c.vp[i]));
        mag = std::max(mag, std::abs(c.vp[i]));
    }
    if (err <= 1e-3f * std::max(1.0f, mag)) c.vp_same++;
    else {
        c.vp_differ++;
        c.vp_differ_programs[s.vs->hash]++;
    }
}

void D3D12Backend::LogCensus() {
    Census& c = *census_;
    auto k = [](const Census::Kind& x) { return std::to_string(x.draws) + " (" + std::to_string(x.prims) + ")"; };
    LOGR("census frame %llu: draws (vertices) 2D %s, fixed function %s [World identity %u], vertex program %s in %zu "
         "programs, points %s, no depth test %s, off-screen targets %s, %zu stage 0 textures",
         (unsigned long long)presents_, k(c.pre2d).c_str(), k(c.fixed).c_str(), c.fixed_world_identity,
         k(c.prog).c_str(), c.programs.size(), k(c.points).c_str(), k(c.nodepth).c_str(), k(c.offscreen).c_str(),
         c.textures.size());
    std::vector<std::pair<uint64_t, Census::Kind>> v(c.programs.begin(), c.programs.end());
    std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second.prims > y.second.prims; });
    for (size_t i = 0; i < v.size() && i < 8; i++)
        LOGR("census   program %016llX: %s", (unsigned long long)v[i].first, k(v[i].second).c_str());
    for (auto& [wh, n] : c.targets) LOGR("census   target %llux%llu: %s", wh >> 32, wh & 0xFFFFFFFF, k(n).c_str());
    for (auto& [wh, n] : c.clears) LOGR("census   clears of %llux%llu: %u", wh >> 32, wh & 0xFFFFFFFF, n);
    static const char* kReject[9] = {"not a program", "2D", "not triangles", "no targets", "other target",
                                      "w buffer or no z", "no z write", "cut out texture (blended or alpha tested)",
                                      "mirrored World (water reflection)"};
    for (int i = 0; i < 9; i++)
        if (c.rt_reject[i]) LOGR("census   rt left out (%s): %u", kReject[i], c.rt_reject[i]);
    for (size_t i = 0; i < c.order.size(); i++) LOGR("census   order %02zu %s", i, c.order[i].c_str());
    for (auto& [h, e] : c.extents)
        if (e.lo[0] <= e.hi[0])
            LOGR("census   extent %016llX: y %.1f to %.1f, x %.0f to %.0f, z %.0f to %.0f, %u draws",
                 (unsigned long long)h, e.lo[1], e.hi[1], e.lo[0], e.hi[0], e.lo[2], e.hi[2], e.draws);
    if (c.rt_replaced) LOGR("census   %u draws of the game's shadows skipped for ray traced ones", c.rt_replaced);
    LOGR("census   camera: %u main target draws share one View x Projection from c0-c3 x inverse(c14-c17), %u do "
         "not; eye at c18 for %u", c.vp_same, c.vp_differ, c.eye_on);
    for (auto& [h, n] : c.vp_differ_programs)
        LOGR("census     differs: program %016llX, %u draws", (unsigned long long)h, n);
    census_.reset();
}

// an opaque world draw: a program on the title's register layout (Phase 2a in docs/MODERN_RENDERER.md) drawn to the
// main target with a z buffer, writing depth, not blended or alpha tested
void D3D12Backend::RtCollect(const State& s, const Assembled& a, const Assembled& coast, const DrawShaders& sh, const PsoKey& k,
                             const PixelKey& pk, const DrawTextures& stages) {
    SpanScope span_{this, "ray traced scene: gathering"};
    auto reject = [&](int why) {
        if (census_) census_->rt_reject[why]++;
    };
    if (!sh.prog) return reject(0);
    if (a.pretransformed) return reject(1);
    if (a.topology != Topology::Triangles) return reject(2);
    if (!bound_rt_ || !bound_ds_) return reject(3);
    if (bound_rt_->gw != guest_w_ || bound_rt_->gh != guest_h_) return reject(4);
    if (s.rs[kRsZEnable] != 1) return reject(5);
    if (!k.zwrite) return reject(6);
    // most of this title's world is drawn blended and alpha tested: solid unless its texture has cut out texels. An
    // alpha tested draw with cut out texels (trees, foliage, fences) goes in with its texture's mask; blended
    // without an alpha test (smoke, glass, effects) it stays out
    std::shared_ptr<const CutoutMask> mask;
    // Terrain alpha mixes surface layers. Using it as a foliage mask
    // punches holes in the shadow caster even on solid, depth-writing rock.
    // Ground layers too: their alpha is the blend between layers, not cut out holes, and as a mask it cut patches
    // out of the shadows the ground and what stands on it casts
    const bool rock = stages.cliff_surface || stages.terrain_base || stages.ground[0];
    if (!rock && (k.blend || pk.alphatest) && stages.cutout[0] != 0) {
        if (!pk.alphatest || !stages.mask[0] || !*stages.mask[0]) return reject(7);
        mask = *stages.mask[0];
    }
    if (rts_frame_.have && s.rt.data != rts_frame_.rt.data) return;
    const bool want_coast = water_on_ && !mask && presents_ % std::max(1u, app::Get().coast_collect_interval) == 0 &&
                            (!water_frame_.have || s.rt.data == water_frame_.rt.data);
    const bool want_rt = RtScene() && !rts_frame_.applied && (!mask || (!raster_active_ && app::Get().rt_cutout_geometry));
    if (!want_coast && !want_rt) return;
    auto reg = [&](int d3d) -> const std::array<float, 4>& { return s.vsc[size_t(96 + d3d)]; };
    float world[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) world[r * 4 + c] = reg(14 + r)[size_t(c)];
    // the water's reflection is the scene again under a mirrored World: it would cast a second shadow
    const float det = world[0] * (world[5] * world[10] - world[6] * world[9]) -
                      world[1] * (world[4] * world[10] - world[6] * world[8]) +
                      world[2] * (world[4] * world[9] - world[5] * world[8]);
    if (det < 0) return reject(8);
    // Keep a dedicated, unpruned coastal cache, even when RT lighting has already run.
    // Cutout foliage is not solid land. Do not change the RT cache or its camera.
    if (want_coast) {
        if (!coast_geometry_) coast_geometry_ = std::make_unique<RtShadows>();
        coast_geometry_->AddDraw(coast, world, nullptr, nullptr, true);
    }
    if (!want_rt) return;
    if (!rts_frame_.have) {
        // the frame's camera: View x Projection = c0-c3 x inverse(World), then its inverse
        float wvp[16], inv_world[16], vp[16];
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) wvp[r * 4 + c] = reg(r)[size_t(c)];
        if (!Invert4(world, inv_world)) return;
        MatMul(wvp, inv_world, vp);
        if (!Invert4(vp, rts_frame_.p.inv_vp)) return;
        const bool jittered = up_ratio_ > 0 && bound_rt_ != up_swapped_ && !up_frame_.applied;
        const float jx = jittered ? jitter_clip_[0] : 0.0f;
        const float jy = jittered ? jitter_clip_[1] : 0.0f;
        if (!depth_precision::InvertReversedProjection(vp, jx, jy, rts_frame_.p.inv_depth_vp)) return;
        depth_precision::JitterProjection(vp, jx, jy, rts_frame_.p.depth_vp);
        std::memcpy(rts_frame_.p.vp, vp, sizeof(vp));
        for (int c = 0; c < 3; c++) {
            rts_frame_.p.sun[c] = reg(4)[size_t(c)];
            rts_frame_.p.eye[c] = reg(18)[size_t(c)];
            rts_frame_.sun_col[c] = reg(5)[size_t(c)];
            rts_frame_.ambient[c] = reg(6)[size_t(c)];
        }
        if (!depth_precision::InvertRelativeReversedProjection(vp, jx, jy, rts_frame_.p.eye,
                                                               rts_frame_.p.inv_shadow_vp)) return;
        rts_frame_.p.sun[3] = 1.0f - float(app::Get().rt_shadow_strength) / 100.0f;
        // soft shadows: 4 rays a pixel across the sun's disc (its angular radius, 0.2665 degrees for the real one).
        // Fixed sun-disc directions: no frame-dependent shadow noise without a dedicated denoiser.
        rts_frame_.p.soft[0] = app::Get().rt_soft_shadows ? 0.0046513f * float(app::Get().rt_shadow_sun_size) / 100.0f : 0.0f;
        rts_frame_.p.soft[1] = float(effects_budget::ShadowRays(std::clamp(app::Get().rt_shadow_samples, 1u, 4u)));
        rts_frame_.p.soft[2] = 0.0f;
        rts_frame_.p.soft[3] = app::Get().rt_soft_shadows ? 1.0f : 0.0f;
        rts_frame_.p.eye[3] = diag::RtDebug() ? 1.0f : 0.0f;
        rts_frame_.rt = s.rt;
        rts_frame_.zs = s.zs;
        rts_frame_.have = true;
    }
    if (!rts_frame_.sun_valid && s.zs.data == rts_frame_.zs.data) {
        const auto& dir = reg(4);
        const float len2 = dir[0]*dir[0] + dir[1]*dir[1] + dir[2]*dir[2];
        if (std::isfinite(len2) && len2 > 1e-12f) {
            for (int c = 0; c < 3; ++c) {
                rts_frame_.p.sun[c] = dir[size_t(c)];
                rts_frame_.sun_col[c] = reg(5)[size_t(c)];
                rts_frame_.ambient[c] = reg(6)[size_t(c)];
            }
            rts_frame_.sun_valid = true;
        }
    }
    // an alpha tested draw's texture coordinate: what its vertex program writes to oT0
    UvMap uv;
    const ProgramFacts* facts = mask && s.vs ? &Facts(s) : nullptr;
    if (facts && facts->has_uv) {
        const TexcoordSource& ts = facts->uv;
        uv.reg = ts.reg;
        for (int l = 0; l < 2; l++) {
            uv.lane[l] = ts.a_lane[l];
            const auto& c = s.vsc[size_t(std::clamp(ts.c, 0, 191))];
            float b = ts.has_b ? c[size_t(ts.b_lane[l])] * (ts.b_neg ? -1.0f : 1.0f) : 1.0f;
            float add = ts.has_c ? c[size_t(ts.c_lane[l])] * (ts.c_neg ? -1.0f : 1.0f) : 0.0f;
            uv.scale[l] = (ts.a_neg ? -1.0f : 1.0f) * b;
            uv.offset[l] = add;
            if (!std::isfinite(uv.scale[l]) || !std::isfinite(uv.offset[l])) uv.reg = -1;
        }
    }
    rts_->AddDraw(a, world, std::move(mask), &uv, false, MovedPositions(s, a));
}

namespace {
// a vertex register as the input assembler gives it to the program: the decodes VsInputs applies
bool ProgramInput(const Assembled& a, int reg, uint32_t v, float out[4]) {
    const uint32_t d = uint32_t(a.decode >> (reg * 4)) & 15;
    if (d == kDecodePacked) {
        const VertexElement& e = a.elements[size_t(reg)];
        if (e.buffer >= a.buffer_count) return false;
        const VertexBuffer& b = a.buffers[e.buffer];
        const uint64_t at = uint64_t(v) * b.stride + e.offset;
        if (!b.src || at + 4 > b.bytes) return false;
        uint32_t u;
        std::memcpy(&u, b.src + at, 4);
        const int x = int32_t(u << 21) >> 21, y = int32_t(u << 10) >> 21, z = int32_t(u) >> 22;
        out[0] = std::max(float(x) / 1023.0f, -1.0f);
        out[1] = std::max(float(y) / 1023.0f, -1.0f);
        out[2] = std::max(float(z) / 511.0f, -1.0f);
        out[3] = 1;
        return true;
    }
    if (!ReadVertexElement(a, reg, v, out)) return false;
    if (d == kDecodeW1 || d == kDecodeIntW1) out[3] = 1;
    if (d == kDecodeFloat2H) out[3] = out[2], out[2] = 0;
    return true;
}
}  // namespace

const std::vector<float>* D3D12Backend::MovedPositions(const State& s, const Assembled& a) {
    if (!s.vs || s.vs->program.empty() || !a.vertex_count || a.vertex_count > 131072 || a.pretransformed) return nullptr;
    MovedProgram& m = moved_programs_[s.vs->hash ^ (uint64_t(a.regs) << 48) ^ (a.decode * 0x9E3779B97F4A7C15ull)];
    if (!m.eval) m.eval = std::make_unique<ProgramPosition>(s.vs->program, a.regs);
    if (!m.eval->ok) return nullptr;
    auto eval = [&](uint32_t v, float out[3]) {
        float in[16][4] = {};
        for (int r = 0; r < 16; r++) {
            in[r][3] = 1;
            if (((a.regs >> r) & 1) && !ProgramInput(a, r, v, in[r])) return false;
        }
        return m.eval->Eval(in, s.vsc, out);
    };
    // whether it moves them: a few vertices against their stored positions, again every few seconds (a wave's
    // strength can come and go)
    if (!m.checked || presents_ - m.checked >= 240) {
        m.checked = presents_;
        m.moves = false;
        for (uint32_t k = 0, step = std::max(a.vertex_count / 8, 1u); k < a.vertex_count && !m.moves; k += step) {
            float p[3], q[3];
            if (!ReadVertexPosition(a, k, p) || !eval(k, q)) return nullptr;
            for (int c = 0; c < 3; c++)
                if (std::fabs(q[c] - p[c]) > 1e-4f * (1.0f + std::fabs(p[c]))) m.moves = true;
        }
        static uint32_t told = 0;
        if (m.moves && told++ < 8)
            LOGR("rt scene: vertex program %016llX moves its %u vertices: the scene follows them",
                 (unsigned long long)s.vs->hash, a.vertex_count);
    }
    if (!m.moves) return nullptr;
    moved_.resize(size_t(a.vertex_count) * 3);
    std::atomic<bool> failed{false};
    auto run = [&](uint32_t from, uint32_t to) {
        for (uint32_t v = from; v < to && !failed.load(std::memory_order_relaxed); v++)
            if (!eval(v, &moved_[size_t(v) * 3]) && !ReadVertexPosition(a, v, &moved_[size_t(v) * 3])) failed = true;
    };
    // a refined banner has some 40 000 vertices: across the CPU's cores
    const uint32_t chunk = 4096;
    if (a.vertex_count <= chunk) {
        run(0, a.vertex_count);
    } else {
        std::vector<std::thread> workers;
        const uint32_t threads = std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
        const uint32_t per = std::max(chunk, (a.vertex_count + threads - 1) / threads);
        for (uint32_t from = per; from < a.vertex_count; from += per)
            workers.emplace_back(run, from, std::min(a.vertex_count, from + per));
        run(0, std::min(a.vertex_count, per));
        for (auto& w : workers) w.join();
    }
    if (failed) return nullptr;
    moved_draws_++;
    return &moved_;
}

CloudConstants D3D12Backend::SkyClouds() const {
    double t = anim_seconds_;
    Weather w = weather_init_ ? weather_ : WeatherFromSky(SkyStats{});
    CloudConstants c = ModernSky::Constants(t, w);
    // the wind aloft (WindTick): the clouds' drift, their tops' lean, the mist with them
    c.wind_x = float(cloud_off_[0]), c.wind_z = float(cloud_off_[1]);
    c.shear_x = cloud_dir_[0], c.shear_z = cloud_dir_[1];
    c.level_horizon[3] = std::max(c.level_horizon[3], water_night_);
    if (!sky_on_ || !sky_ || !sky_->Ready()) c.on = 0;
    // the terrain mist, by the level's weather: some on the high ground in any weather, much more when it is grey,
    // cloudy or dark; fog in the valleys at night and in grey weather
    const app::Settings& st = app::Get();
    if (st.terrain_mist && sky_ && sky_->MistReady()) {
        float k = float(st.terrain_mist_strength) / 100.0f;
        c.mist[3] = std::clamp((0.07f + 0.35f * w.overcast + 0.25f * w.coverage + 0.20f * w.night) * k, 0.0f, 1.5f);
        c.mist[4] = mist_hmax_;
        c.mist[5] = 25.0f + 45.0f * w.overcast + 15.0f * w.night;
        c.mist[7] = std::clamp((0.30f * w.night + 0.25f * w.overcast) * k, 0.0f, 1.0f);
    }
    // Keep display RGB and brightness together. The dome fade/slider is applied once in the shader.
    if (st.sky_dome && pano_ && pano_->tinted) {
        std::copy_n(pano_->tint, 3, c.paint);
        c.paint[3] = 1.0f;
    }
    return c;
}

// the terrain mist's density at a place, roughly as the sky's overlay marches it (0 none to 1 thick): a layer over
// the ground, thicker on the high ground that stands out, and in the valleys at night and in grey weather
float D3D12Backend::MistAt(const float p[3], const CloudConstants& c) const {
    if (!sky_on_ || !sky_ || !sky_->MistReady() || mist_cpu_.rg.empty() ||
        (c.mist[3] <= 0 && c.mist[7] <= 0)) return 0;
    const MistField& f = mist_cpu_;
    if (f.cell <= 0) return 0;
    const float u = (p[0]-f.x0)/(f.cell*MistField::kN), v = (p[2]-f.z0)/(f.cell*MistField::kN);
    if (!(u >= 0.01f && u <= 0.99f && v >= 0.01f && v <= 0.99f)) return 0;
    const float x = u*MistField::kN-0.5f, z = v*MistField::kN-0.5f;
    const int x0 = int(std::floor(x)), z0 = int(std::floor(z));
    const float fx = x-x0, fz = z-z0;
    float field[2] = {};
    for (int dz=0; dz<2; ++dz) for (int dx=0; dx<2; ++dx) {
        const size_t at = (size_t(std::clamp(z0+dz,0,MistField::kN-1))*MistField::kN +
                           size_t(std::clamp(x0+dx,0,MistField::kN-1)))*2;
        const float w = (dx?fx:1-fx)*(dz?fz:1-fz);
        for (int k=0;k<2;++k) field[k] += f.rg[at+k]*w;
    }
    const float edge = std::clamp(std::min({u,v,1-u,1-v})*12.0f,0.0f,1.0f);
    return sky_->MistDensityAt(p,c,field[0],field[1],edge);
}

void D3D12Backend::MistUpdate() {
    SpanScope span_{this, "mist"};
    if (!sky_ || !sky_on_ || !app::Get().terrain_mist || !rts_ || !RtScene()) return;
    if (mist_job_.valid()) {
        if (mist_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        MistField f = mist_job_.get();
        if (mist_fields_++ < 3)
            LOGR("terrain mist: a %ux%u field of %.0f units over %u triangles, the highest ground %.0f", MistField::kN,
                 MistField::kN, f.cell * MistField::kN, f.triangles, f.hmax);
        mist_hmax_ = f.hmax;
        mist_cpu_ = f;
        sky_->Mist(std::move(f));
        return;
    }
    if (anim_seconds_ < mist_next_) return;
    mist_next_ = anim_seconds_ + 3.0;
    float vp[16], inv[16], eye[3];
    if (!WorldCamera(vp, inv, eye)) return;
    // the field spans 6144 units: a tenth of it moved before it is made again around the camera
    if (!FieldStale(mist_at_, eye[0], eye[2], 600.0f, anim_seconds_, nullptr)) return;
    auto snapshot = rts_->SnapshotMist(eye[0], eye[2], MistField::kN * 24.0f * 0.72f);
    if (!snapshot.floats) return;
    const float x = eye[0], z = eye[2], dx = x - mist_at_.x, dz = z - mist_at_.z;
    if (mist_at_.built && dx*dx + dz*dz <= 600.0f*600.0f && snapshot.floats == mist_at_.tris) return;
    mist_at_ = {x, z, snapshot.floats, true, 0, mist_at_.check};
    mist_job_ = std::async(std::launch::async, [snapshot = std::move(snapshot), x, z] {
        return BuildMistField(snapshot.Expand(), x, z);
    });
}

// the modern water's shore map, every second around the camera: the surf's depth and the land near it, fixed to
// the world rather than read from the screen
void D3D12Backend::ShoreUpdate() {
    SpanScope span_{this, "shore update"};
    auto* geometry = coast_geometry_.get();
    if (!water_ || !water_on_ || !geometry || !water_frame_.have) return;
    if (shore_job_.valid()) {
        if (shore_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        ShoreField f = shore_job_.get();
        if (shore_fields_++ < 12)
            LOGR("modern water: a %dx%d shore map of %.0f units over %u triangles: %u cells of land, %u of seabed, %u "
                 "with nothing drawn", ShoreField::kN, ShoreField::kN, f.cell * ShoreField::kN, f.triangles, f.land,
                 f.seabed, f.empty);
        water_->SetShore(std::move(f.rg), f.x0, f.z0, f.cell);
        return;
    }
    if (anim_seconds_ < shore_next_) return;
    shore_next_ = anim_seconds_ + 1.0;
    float vp[16], inv[16], eye[3];
    if (!WorldCamera(vp, inv, eye)) std::memcpy(eye, water_frame_.eye, sizeof(eye));
    static_assert(ShoreField::kN == int(ModernWater::kShoreN), "the shore map and its texture differ in size");
    constexpr float kCell = 3.0f;
    if (!FieldStale(shore_at_, eye[0], eye[2], 400.0f, anim_seconds_, nullptr)) return;
    auto tris = std::make_shared<std::vector<float>>();
    geometry->StaticTriangles(eye[0], eye[2], ShoreField::kN * kCell * 0.72f, *tris, true);
    if (!FieldStale(shore_at_, eye[0], eye[2], 400.0f, anim_seconds_, tris.get(), true)) return;
    float x = eye[0], z = eye[2];
    shore_job_ = std::async(std::launch::async, [tris, x, z] { return BuildShoreField(*tris, x, z, 0.0f, kCell); });
}

// the sky dome's first draw of the frame: the modern sky over the whole target, from the dome's camera
// the sky draw's texture (stage 0, the level's panorama) read once for its colours
void D3D12Backend::SkyWeather(const State& s) {
    SpanScope span_{this, "sky weather"};
    if (!weather_init_ && !weather_tex_) weather_target_ = WeatherFromSky(SkyStats{});  // the settings until one is read
    TextureDesc d;
    if (s.textures[0] && Describe(s.textures[0], d) && !d.cube && d.depth == 1) {
        const FormatInfo& fi = Format(d.format);
        uint64_t sig = MemSig(d.data, TotalSize(d));
        const auto& settings = app::Get();
        const bool automatic = settings.weather == "auto";
        const bool storm = automatic && kernel::g_level_thunderstorm.load();
        if (d.data != weather_tex_ || sig != weather_sig_ || storm != weather_storm_ ||
            automatic != weather_auto_ || weather_cover_ != settings.cloud_coverage || weather_wind_ != settings.water_wind) {
            weather_storm_ = storm;
            weather_auto_ = automatic;
            weather_cover_ = settings.cloud_coverage;
            weather_wind_ = settings.water_wind;
            if (weather_tex_ != d.data || weather_sig_ != sig) world_fog_valid_ = false;
            weather_tex_ = d.data;
            weather_sig_ = sig;
            StagePalette palette;
            ReadStagePalette(s, 0, d, palette);
            std::vector<uint8_t> px;
            uint32_t pitch;
            DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), palette.va ? palette.colours : nullptr,
                        px, pitch);
            SkyStats st = ComputeSkyStats(fi.host, px, std::max(d.width, 1u), std::max(d.height, 1u));
            // Retain the level's darkness even when cloud/wind weather is set manually.
            if (st.ok) {
                const float zenith = 0.5f * (0.2126f * (st.band[0][0]+st.band[1][0])
                    + 0.7152f * (st.band[0][1]+st.band[1][1]) + 0.0722f * (st.band[0][2]+st.band[1][2]));
                const float dark = std::clamp((0.28f-std::max(zenith,st.lum))/0.20f,0.0f,1.0f);
                water_night_target_ = dark*dark*(3.0f-2.0f*dark);
            } else {
                water_night_target_ = 0.0f;
            }
            // the panorama itself, for the sky dome: BGRA as decoded, or the guest's bytes for the dome's thread
            auto pano = std::make_shared<SkyPano>();
            const uint8_t* g = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
            const uint32_t* pal = palette.va ? palette.colours : nullptr;
            char nm[48];
            std::snprintf(nm, sizeof(nm), "level sky %016llx", static_cast<unsigned long long>(sig));
            pano->name = nm;
            pano->desc = d;
            pano->w = d.width, pano->h = d.height;
            if (fi.host == Host::BGRA8 && pitch >= d.width * 4 && px.size() >= size_t(pitch) * d.height) {
                pano->bgra.resize(size_t(d.width) * d.height * 4);
                for (uint32_t y = 0; y < d.height; y++)
                    std::memcpy(&pano->bgra[size_t(y) * d.width * 4], &px[size_t(y) * pitch], d.width * 4);
            } else {
                pano->guest.assign(g, g + TotalSize(d));
            }
            // the texture pack's copy (textures\replacement\ under the dump's name), when the pack is on
            if (app::Get().custom_textures)
                pano->pack = app::ExeDir() / "textures" / "replacement" /
                             texturedumper::NameOf(texturedumper::KeyOf(d, g, pal), d);
            pano_ = std::move(pano);
            pano_mapped_ = pano_yaw_set_ = false;
            weather_target_ = WeatherFromSky(st);
            if (storm && weather_target_.have && weather_target_.night > 0.5f) {
                auto& wx = weather_target_;
                wx.overcast = 1.0f;
                wx.coverage = std::max(wx.coverage, 0.98f);
                wx.wind = std::clamp(float(settings.water_wind) * 1.5f, 12.0f, 30.0f);
                LOGR("weather: Sea Haven night thunderstorm, dense low clouds");
            }
            const Weather& w = weather_target_;
            if (st.ok)
                LOGR("weather: level sky %08X %ux%u, overhead %.2f %.2f %.2f, horizon %.2f %.2f %.2f, spread %.3f: "
                     "%s, matched %.0f%%, dark %.0f%%, overcast %.0f%%, cloud cover %.0f%%, wind %.1f m/s",
                     d.data, d.width, d.height, w.zenith[0], w.zenith[1], w.zenith[2], w.horizon[0], w.horizon[1],
                     w.horizon[2], st.lum_sd, app::Get().weather.c_str(), w.match * 100, w.night * 100,
                     w.overcast * 100, w.coverage * 100, w.wind);
        }
    }
    if (!weather_init_) {
        weather_ = weather_target_;
        weather_init_ = true;
    } else {
        BlendWeather(weather_, weather_target_, float(std::min(1.0, anim_dt_ * 0.5)));
    }
    if (!water_night_init_) {
        water_night_ = water_night_target_;
        water_night_init_ = true;
    } else {
        water_night_ += (water_night_target_-water_night_)*float(std::clamp(anim_dt_*0.5,0.0,1.0));
    }
    if (water_) {
        water_->SetWind(weather_.have ? weather_.wind * float(app::Get().wind_strength) * 0.01f : 0.0f);
        water_->SetWindDir(wind_.BaseAngle(), wind_.Dir()[0], wind_.Dir()[1]);
    }
}

namespace {
float HalfToFloat(uint16_t h) {
    uint32_t sign = uint32_t(h & 0x8000) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF, f;
    if (e == 0) {
        float v = std::ldexp(float(m), -24);
        return sign ? -v : v;
    }
    if (e == 31) f = sign | 0x7F800000 | (m << 13);
    else f = sign | ((e + 112) << 23) | (m << 13);
    float v;
    std::memcpy(&v, &f, 4);
    return v;
}

// input register reg's first two components of vertex i, as the vertex shader gets them
bool ReadVertex2(const Assembled& a, int reg, uint32_t i, float out[2]) {
    if (!(a.regs & (1u << reg))) return false;
    const VertexElement& e = a.elements[size_t(reg)];
    const VertexBuffer& b = a.buffers[e.buffer];
    if (!b.src) return false;
    uint64_t at = uint64_t(i) * b.stride + e.offset;
    const uint8_t* p = b.src + at;
    switch (DXGI_FORMAT(e.format)) {
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            if (at + 8 > b.bytes) return false;
            std::memcpy(out, p, 8);
            return true;
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: {
            if (at + 4 > b.bytes) return false;
            uint16_t v[2];
            std::memcpy(v, p, 4);
            out[0] = HalfToFloat(v[0]), out[1] = HalfToFloat(v[1]);
            return true;
        }
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SNORM: {
            if (at + 4 > b.bytes) return false;
            int16_t v[2];
            std::memcpy(v, p, 4);
            out[0] = std::max(float(v[0]) / 32767.0f, -1.0f), out[1] = std::max(float(v[1]) / 32767.0f, -1.0f);
            return true;
        }
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R16G16B16A16_SINT: {
            if (at + 4 > b.bytes) return false;
            int16_t v[2];
            std::memcpy(v, p, 4);
            out[0] = float(v[0]), out[1] = float(v[1]);
            return true;
        }
        default:
            return false;
    }
}

// Weighted mean of the bright cloud pixels in linear light. Preserve the original
// brightness, including on dark skies where there may be no distinct bright layer.
bool PaintedCloudTint(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, float tint[3]) {
    if (w < 4 || h < 4 || bgra.size() < size_t(w) * h * 4) return false;
    auto lin = [](uint8_t v) { return std::pow(v / 255.0f, 2.2f); };
    double acc[3] = {}, wsum = 0, average[3] = {};
    std::vector<float> lum(w), sorted(w);
    for (uint32_t y = 0; y < h * 85 / 100; y++) {
        const uint8_t* row = &bgra[size_t(y) * w * 4];
        for (uint32_t x = 0; x < w; x++)
            lum[x] = (0.2126f * row[x * 4 + 2] + 0.7152f * row[x * 4 + 1] + 0.0722f * row[x * 4]) / 255.0f;
        sorted = lum;
        std::nth_element(sorted.begin(), sorted.begin() + w * 3 / 10, sorted.end());
        float clear = sorted[w * 3 / 10];
        for (uint32_t x = 0; x < w; x++) {
            float k = lum[x] - clear - 0.08f;
            for (int ch = 0; ch < 3; ++ch) {
                float value = lin(row[x * 4 + 2 - ch]);
                average[ch] += value;
                acc[ch] += std::max(k, 0.0f) * value;
            }
            wsum += std::max(k, 0.0f);
        }
    }
    const double pixels = double(w) * (h * 85 / 100);
    // Blend toward the sky average for sparse highlights (stars and the moon).
    double confidence = std::min(1.0, wsum / (0.005 * pixels));
    for (int ch = 0; ch < 3; ++ch) {
        double mean = average[ch] / pixels;
        double bright = acc[ch] / std::max(wsum, 1e-8);
        tint[ch] = float(std::pow(mean + confidence * (bright - mean), 1.0 / 2.2));
    }
    return true;
}

// a box blur of a w x h field, wrapping across and clamped down: rx, ry its half widths
void BoxBlur(std::vector<float>& f, uint32_t w, uint32_t h, int rx, int ry) {
    std::vector<float> t(f.size());
    for (uint32_t y = 0; y < h; y++) {
        double sum = 0;
        for (int i = -rx; i <= rx; i++) sum += f[size_t(y) * w + size_t((int(w) + i) % int(w))];
        for (uint32_t x = 0; x < w; x++) {
            t[size_t(y) * w + x] = float(sum / (2 * rx + 1));
            sum += f[size_t(y) * w + size_t((int(x) + rx + 1) % int(w))] - f[size_t(y) * w + size_t((int(x) - rx + int(w)) % int(w))];
        }
    }
    for (uint32_t x = 0; x < w; x++)
        for (uint32_t y = 0; y < h; y++) {
            double sum = 0;
            int n = 0;
            for (int j = std::max(0, int(y) - ry); j <= std::min(int(h) - 1, int(y) + ry); j++, n++) sum += t[size_t(j) * w + x];
            f[size_t(y) * w + x] = float(sum / std::max(n, 1));
        }
}

// how much of the sun the painting lets through at each texel, 0 to 255: its painted clouds stand out from the sky
// around them (brighter, or dark against a glow), so where its brightness strays from the local mean is cloud,
// spread a little to fill the clouds' smooth middles; at most 85% held back
std::vector<uint8_t> PaintedSunThrough(const std::vector<uint8_t>& src, uint32_t sw, uint32_t sh) {
    std::vector<float> lum(size_t(sw) * sh), mean;
    for (size_t i = 0; i < lum.size(); i++)
        lum[i] = (0.2126f * src[i * 4 + 2] + 0.7152f * src[i * 4 + 1] + 0.0722f * src[i * 4]) / 255.0f;
    mean = lum;
    BoxBlur(mean, sw, sh, std::max(4, int(sw / 48)), std::max(2, int(sh / 24)));
    std::vector<float> cover(lum.size());
    for (size_t i = 0; i < lum.size(); i++) {
        float d = std::fabs(lum[i] - mean[i]);
        float t = std::clamp((d - 0.015f) / 0.08f, 0.0f, 1.0f);
        cover[i] = t * t * (3 - 2 * t);
    }
    BoxBlur(cover, sw, sh, std::max(2, int(sw / 256)), std::max(1, int(sh / 128)));
    std::vector<uint8_t> out(lum.size());
    for (size_t i = 0; i < out.size(); i++)
        out[i] = uint8_t(std::clamp(255.0f * (1.0f - 0.85f * std::min(cover[i] * 1.6f, 1.0f)) + 0.5f, 0.0f, 255.0f));
    return out;
}

// the panorama (BGRA) as the sky dome's fisheye (RGBA: overhead in the middle, the horizon at radius 0.49, as the
// sky shader's DomeUV reads it), laid on the sky as the game lays it; alpha how much of the sun shows through it
// (PaintedSunThrough). Bilinear, wrapping across, clamped at its top and bottom rows
void PanoToFisheye(const std::vector<uint8_t>& src, uint32_t sw, uint32_t sh, float u0, float us, float v0, float vb,
                   uint32_t n, std::vector<uint8_t>& out) {
    constexpr float kPi = 3.14159265f;
    out.resize(size_t(n) * n * 4);
    std::vector<uint8_t> through = PaintedSunThrough(src, sw, sh);
    for (uint32_t y = 0; y < n; y++)
        for (uint32_t x = 0; x < n; x++) {
            float dx = (x + 0.5f) / n - 0.5f, dz = (y + 0.5f) / n - 0.5f;
            float r = std::sqrt(dx * dx + dz * dz);
            float theta = std::min(r / 0.49f, 1.0f) * kPi * 0.5f;
            float phi = std::atan2(dz, dx);
            float u = u0 + us * phi / (2.0f * kPi), v = v0 + vb * theta;
            // across, wrapping as the game's sampler does; down, the painting placed as the horizon finds it (the
            // first level's fit runs from -1.06 overhead to -0.12 at the horizon: rows 0 to 0.88 once moved by a
            // whole texture), clamped above its top row: the few degrees overhead it would wrap into are its top
            u -= std::floor(u);
            v += -std::floor(v0 + vb * kPi * 0.5f);
            v = std::clamp(v, 0.0f, 1.0f);
            float fx = u * sw - 0.5f, fy = std::clamp(v * sh - 0.5f, 0.0f, float(sh - 1));
            if (fx < 0) fx += float(sw);
            int x0 = std::min(int(fx), int(sw) - 1), y0 = int(fy);
            int x1 = (x0 + 1) % int(sw), y1 = std::min(y0 + 1, int(sh) - 1);
            float ax = fx - float(x0), ay = fy - float(y0);
            uint8_t* o = &out[(size_t(y) * n + x) * 4];
            for (int k = 0; k < 3; k++) {
                auto at = [&](int xx, int yy) { return float(src[(size_t(yy) * sw + size_t(xx)) * 4 + size_t(k)]); };
                float c = (at(x0, y0) * (1 - ax) + at(x1, y0) * ax) * (1 - ay) +
                          (at(x0, y1) * (1 - ax) + at(x1, y1) * ax) * ay;
                o[2 - k] = uint8_t(std::clamp(c + 0.5f, 0.0f, 255.0f));  // BGRA in, RGBA out
            }
            auto th = [&](int xx, int yy) { return float(through[size_t(yy) * sw + size_t(xx)]); };
            float a = (th(x0, y0) * (1 - ax) + th(x1, y0) * ax) * (1 - ay) + (th(x0, y1) * (1 - ax) + th(x1, y1) * ax) * ay;
            o[3] = uint8_t(std::clamp(a + 0.5f, 0.0f, 255.0f));
        }
}
}  // namespace

// how the game lays its panorama on the sky, from the sky draw's own vertices: each one's direction from the eye
// (World, c14 to c17; the eye, c18) against its texture coordinate (v2 x c20.x, as program 162F75947F17F05F has it).
// Across: the turns of u a turn of the sky (+-1 or +-2) and its offset, the best circular fit; down: v by the angle
// from overhead, least squares. Left at the default (u = azimuth / 2 pi, v = the angle / 90 degrees) when the
// vertices do not read or do not fit
void D3D12Backend::SkyPanoMap(const State& s, const Assembled& a) {
    SpanScope span_{this, "sky panorama"};
    pano_mapped_ = true;
    SkyPano& pn = *pano_;
    auto reg = [&](int d3d) -> const std::array<float, 4>& { return s.vsc[size_t(96 + d3d)]; };
    const float scale = reg(20)[0] != 0 ? reg(20)[0] : 1.0f;
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    struct Sample {
        float theta, phi, u, v;
    };
    std::vector<Sample> got;
    for (uint32_t k = 0, step = std::max(n / 512, 1u); k < n; k += step) {
        int64_t vi = k;
        if (a.index_count)
            vi = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[k]
                                   : static_cast<const uint32_t*>(a.index_src)[k]) +
                 a.base_vertex;
        float o[3], t[2];
        if (vi < 0 || !ReadVertexPosition(a, uint32_t(vi), o) || !ReadVertex2(a, 2, uint32_t(vi), t)) continue;
        float w[3];
        for (int r = 0; r < 3; r++)
            w[r] = reg(14 + r)[0] * o[0] + reg(14 + r)[1] * o[1] + reg(14 + r)[2] * o[2] + reg(14 + r)[3] -
                   reg(18)[size_t(r)];
        float l = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
        if (l < 1e-3f) continue;
        got.push_back({std::acos(std::clamp(w[1] / l, -1.0f, 1.0f)), std::atan2(w[2], w[0]), t[0] * scale, t[1] * scale});
    }
    constexpr double kPi = 3.14159265358979;
    if (got.size() < 16) {
        LOGR("sky dome: the sky's vertices did not read (%zu); the panorama laid on as azimuth by angle", got.size());
        return;
    }
    // down: v against the angle from overhead
    double sx = 0, sy = 0, sxx = 0, sxy = 0, m = 0;
    for (const Sample& g : got) {
        sx += g.theta, sy += g.v, sxx += double(g.theta) * g.theta, sxy += double(g.theta) * g.v;
        m += 1;
    }
    double den = m * sxx - sx * sx;
    // across: away from the poles, where the azimuth means something
    float best_r = 0, best_s = 1, best_off = 0;
    for (float turns : {1.0f, -1.0f, 2.0f, -2.0f}) {
        double c = 0, sn = 0, q = 0;
        for (const Sample& g : got) {
            if (std::sin(g.theta) < 0.15f) continue;
            double ang = 2.0 * kPi * (double(g.u) - double(turns) * g.phi / (2.0 * kPi));
            c += std::cos(ang), sn += std::sin(ang), q += 1;
        }
        if (q < 8) continue;
        float r = float(std::sqrt(c * c + sn * sn) / q);
        if (r > best_r) best_r = r, best_s = turns, best_off = float(std::atan2(sn, c) / (2.0 * kPi));
    }
    if (std::fabs(den) < 1e-9 || best_r < 0.85f) {
        LOGR("sky dome: the sky's vertices did not fit a panorama (%.2f); laid on as azimuth by angle", best_r);
        return;
    }
    pn.vb = float((m * sxy - sx * sy) / den);
    pn.v0 = float((sy - pn.vb * sx) / m);
    pn.us = best_s;
    pn.u0 = best_off;
    LOGR("sky dome: the game's sky lies as u = %.3f %+.0f turns, v = %.3f + %.3f x the angle from overhead (fit %.2f, "
         "%zu vertices)",
         pn.u0, pn.us, pn.v0, pn.vb, best_r, got.size());
}

void D3D12Backend::SkyDraw(const State& s, const Assembled& a) {
    SpanScope span_{this, "modern sky"};
    sky_drawn_ = true;
    SkyWeather(s);
    if (pano_ && !pano_mapped_) SkyPanoMap(s, a);
    // the dome is laid on once and stays fixed to the world; whether the game's own sky turns (its World's yaw moving
    // after the fit) is logged, once a level
    if (pano_) {
        const auto& r0 = s.vsc[size_t(96 + 14)];
        const auto& r2 = s.vsc[size_t(96 + 16)];
        float yaw = std::atan2(r2[0], r0[0]);
        if (!pano_yaw_set_) {
            pano_yaw_set_ = true, pano_yaw_ = yaw, pano_yaw_at_ = anim_seconds_, pano_yaw_told_ = false;
        } else if (!pano_yaw_told_) {
            float d = std::remainder(yaw - pano_yaw_, 6.283185307f);
            if (std::fabs(d) > 0.002f) {
                pano_yaw_told_ = true;
                LOGR("sky dome: the game turns its own sky: %.4f rad in %.1f s", d, anim_seconds_ - pano_yaw_at_);
            } else if (anim_seconds_ - pano_yaw_at_ > 60.0) {
                pano_yaw_told_ = true;
                LOGR("sky dome: the game's own sky did not turn in 60 s (its yaw %.4f rad)", yaw);
            }
        }
    }
    Target* rt = FindTarget(s.rt, false);
    if (!rt || !rt->res) return;
    auto reg = [&](int d3d) -> const std::array<float, 4>& { return s.vsc[size_t(96 + d3d)]; };
    float wvp[16], world[16], inv_world[16], vp[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            wvp[r * 4 + c] = reg(r)[size_t(c)];
            world[r * 4 + c] = reg(14 + r)[size_t(c)];
        }
    ModernSky::Params p{};
    p.storm = weather_.night * weather_.overcast;
    p.strikeX = lightning_.x;
    p.strikeZ = lightning_.z;
    p.strikePower = lightning_.energy;
    if (!Invert4(world, inv_world)) return;
    MatMul(wvp, inv_world, vp);
    if (!Invert4(vp, p.inv_vp)) return;
    std::memcpy(p.vp, vp, sizeof(vp));
    for (int c = 0; c < 3; c++) {
        p.eye[c] = reg(18)[size_t(c)];
        p.sun[c] = reg(4)[size_t(c)];
        p.sun_col[c] = reg(5)[size_t(c)];
        p.ambient[c] = reg(6)[size_t(c)];
    }
    float fog[4];
    Color(world_fog_valid_ && weather_auto_ && app::Get().sky_dome && app::Get().sky_dome_strength == 100
              ? world_fog_ : s.rs[kRsFogColor], fog);
    std::memcpy(p.fog, fog, sizeof(p.fog));
    uint32_t slot = AllocSrvSlots(2 + ModernSky::kViews);  // the noise's UAVs on the first frame, then the views
    if (!sky_->Ready())
        sky_->MakeNoise(cl_.Get(), Cpu(srv_heap_.Get(), slot, srv_inc_), Gpu(srv_heap_.Get(), slot, srv_inc_), srv_inc_);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ModernSky::Views views{Cpu(srv_heap_.Get(), slot + 2, srv_inc_), Gpu(srv_heap_.Get(), slot + 2, srv_inc_), srv_inc_};
    {
        // the sky dome: the level's own painted sky, laid on as the game lays it, the texture pack's copy when
        // there is one; its painted clouds' colour worked out on the way
        const app::Settings& st = app::Get();
        float strength = st.sky_dome && pano_ ? float(st.sky_dome_strength) / 100.0f : 0.0f;
        ModernSky::DomeMaker make;
        if (pano_) {
            make = [pn = pano_](std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h) {
                HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                std::vector<uint8_t> src = pn->bgra;
                uint32_t sw = pn->w, sh = pn->h;
                if (src.empty() && !texturedumper::DecodeBgra(pn->desc, pn->guest.data(), src)) src.clear();
                // its painted clouds' colour, from the game's own pixels
                float tint[3];
                if (!pn->tinted && !src.empty() && PaintedCloudTint(src, sw, sh, tint)) {
                    std::memcpy(pn->tint, tint, sizeof(tint));
                    pn->tinted = true;
                    LOGR("sky dome: %s, painted cloud RGB (display) %.3f %.3f %.3f", pn->name.c_str(), tint[0], tint[1],
                         tint[2]);
                }
                std::vector<uint8_t> big;
                uint32_t bw = 0, bh = 0;
                std::error_code ec;
                if (!pn->pack.empty() && std::filesystem::exists(pn->pack, ec) &&
                    texturedumper::ReadBgra(pn->pack, big, bw, bh) && uint64_t(bw) * sh == uint64_t(bh) * sw &&
                    bw >= sw) {
                    LOGR("sky dome: %s from the texture pack's %ux%u copy", pn->name.c_str(), bw, bh);
                    src = std::move(big), sw = bw, sh = bh;
                }
                if (SUCCEEDED(co)) CoUninitialize();
                if (src.empty()) return false;
                w = h = sw >= 8192 ? 4096u : sw >= 2048 ? 2048u : 1024u;  // the horizon's circle about 3 x w
                PanoToFisheye(src, sw, sh, pn->u0, pn->us, pn->v0, pn->vb, w, rgba);
                return true;
            };
        }
        sky_->Dome(pano_ ? pano_->name : std::string(), std::move(make), strength, float(anim_dt_));
    }
    PrepareAirWake(vp, p.eye);
    if (wake_updated_==presents_ && app::Get().effect_wake) p.air = air_volume_;
    if (cinema_sky_camera_.Observe(presents_, p.vp, p.eye)) sky_->ResetHistory();
    const auto clouds = SkyClouds();
    sky_->Draw(cl_.Get(), uint32_t(frame_), View(*rt), rt->fmt, views, rt->w, rt->h, p, clouds);
    rendered_.sky = true;
    rendered_.clouds = clouds.on != 0;
    rendered_.mist = clouds.mist[3] > 0 || clouds.mist[7] > 0;
    sky_frame_.have = true;
    sky_frame_.rt = s.rt;
    sky_frame_.zs = s.zs;
    std::memcpy(sky_frame_.vp, vp, sizeof(vp));
    // the console path binds everything again
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// a draw of the sea's programs: the sea itself when its vertices lie at sea level in the world; the first of them in a
// frame draws the simulated ocean over the world drawn so far, the rest are skipped
bool D3D12Backend::WaterDraw(const State& s, const Assembled& a) {
    SpanScope span_{this, "modern water"};
    constexpr float kSeaLevel = 0.0f, kTolerance = 3.0f;
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    if (!n) return false;
    for (uint32_t k = 0, step = std::max(n / 16, 1u); k < n; k += step) {
        int64_t v = k;
        if (a.index_count)
            v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[k]
                                  : static_cast<const uint32_t*>(a.index_src)[k]) + a.base_vertex;
        float o[3];
        if (v < 0 || !ReadVertexPosition(a, uint32_t(v), o)) return false;
        const auto& row = s.vsc[size_t(96 + 15)];  // World's y row
        float y = row[0] * o[0] + row[1] * o[1] + row[2] * o[2] + row[3];
        if (std::fabs(y - kSeaLevel) > kTolerance) return false;  // land drawn by the same program
    }
    // A confirmed ocean can start on a near tile. Else require the far plane:
    // the same vertex program also draws Arixo's flat desert floor.
    constexpr uint64_t kFarSeaWindow = 600;  // presents: a few seconds with the far sea out of view
    const int region = kernel::g_level_region.load();
    if (!g_water_programs.empty() && s.vs->hash == g_water_programs.front()) {
        far_sea_present_ = presents_;
        far_sea_region_ = region;
    } else if (!kernel::g_level_sea.load() &&
               (far_sea_region_ != region || presents_ - far_sea_present_ > kFarSeaWindow)) {
        if (refused_sea_region_ != region) {
            refused_sea_region_ = region;
            LOGR("modern water: the near water's layer drawn at sea level with no far sea in view: left as land");
        }
        return false;
    }
    if (water_drawn_) return s.rt.data == water_frame_.rt.data && s.zs.data == water_frame_.zs.data;
    Target* rt = FindTarget(s.rt, false);
    Target* ds = FindTarget(s.zs, true);
    // only the world's own target: not a reflection or another off screen pass
    if (!rt || !ds || !rt->res || !ds->res || rt->w != ds->w || rt->h != ds->h || rt->gw != guest_w_ ||
        rt->gh != guest_h_)
        return false;
    auto reg = [&](int d3d) -> const std::array<float, 4>& { return s.vsc[size_t(96 + d3d)]; };
    float wvp[16], world[16], inv_world[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            wvp[r * 4 + c] = reg(r)[size_t(c)];
            world[r * 4 + c] = reg(14 + r)[size_t(c)];
        }
    ModernWater::Params p{};
    if (!Invert4(world, inv_world)) return false;
    MatMul(wvp, inv_world, p.vp);
    if (!Invert4(p.vp, p.inv_vp)) return false;
    for (int c = 0; c < 3; c++) {
        p.eye[c] = reg(18)[size_t(c)];
        p.sun[c] = reg(4)[size_t(c)];
        p.sun_col[c] = reg(5)[size_t(c)];
        p.ambient[c] = reg(6)[size_t(c)];
    }
    p.sea_level = kSeaLevel;
    // The title often keeps its directional-light vector above the horizon in night levels.
    // Use the same panorama-derived weather as the modern sky, even when the guest light looks like daylight.
    p.sky_night = water_night_;
    if (weather_init_ && weather_.have) {
        p.sky_night = std::max(p.sky_night,weather_.night);
        p.overcast = weather_.overcast;
        p.cloud_coverage = weather_.coverage;
    }
    float fog[4];
    Color(MissionDome() && world_fog_valid_ ? world_fog_ : s.rs[kRsFogColor], fog);
    std::memcpy(p.fog, fog, sizeof(p.fog));
    p.horizon_fog_distance = ModernFogDistance();
    // The simulated sea has no guest oFog. Vertex fog uses a normalized
    // register range (0..1), which is not a world-space distance.
    if (MissionDome() || (!ModernFog() && s.rs[kRsFogEnable] && s.rs[kRsFogTableMode] == kFogTableNone)) {
        p.fog_end = ModernFogDistance();
        if (p.fog_end <= 0) p.fog_end = app::Get().fog_distance ? float(app::Get().fog_distance) : 15000.0f;
    } else if (s.rs[kRsFogEnable] && !ModernFog()) {
        p.fog_start = Bits(s.rs[kRsFogStart]) * float(app::Get().draw_distance) / 100.0f;
        p.fog_end = Bits(s.rs[kRsFogEnd]) * float(app::Get().draw_distance) / 100.0f;
    }
    p.seconds = anim_seconds_;
    float wakes[Spray::kWakes * 8] = {};
    const auto& settings = app::Get();
    const uint32_t budget = std::min(Spray::kWakes, settings.effects_segments);
    float legacy[Spray::kWakes * 8] = {};
    const uint32_t nlegacy = settings.water_spray ? spray_.Wakes(legacy) : 0;
    const uint32_t reserve = std::min({nlegacy,2u,budget});
    uint32_t flyby_count = 0;
    if (settings.aircraft_water_wake && g_craft_source) {
        if (aircraft_water_wake_frame_ != presents_) {
            aircraft_water_wake_frame_ = presents_;
            const size_t count = CraftSnapshot();
            aircraft_water_wake_.Update(craft_snapshot_.data(), count, anim_seconds_, p.sea_level, p.eye,
                float(settings.aircraft_wake_height), float(settings.aircraft_water_wake)*0.01f,
                float(settings.effects_distance));
        }
        flyby_count = aircraft_water_wake_.Pack(wakes, std::min(settings.aircraft_wake_budget,budget-reserve), p.eye);
    } else aircraft_water_wake_.Clear();
    p.wake_count = flyby_count;
    if (nlegacy && flyby_count < budget) {
        for (uint32_t j=0; j<nlegacy && p.wake_count<budget; ++j) {
            const float* b = legacy+j*8;
            bool duplicate = false;
            for (uint32_t k=0;k<flyby_count;++k) {
                const float* f=wakes+k*8;
                const float dx=(b[0]+b[2]-f[0]-f[2])*0.5f, dz=(b[1]+b[3]-f[1]-f[3])*0.5f;
                if (dx*dx+dz*dz < 100.0f && std::abs(b[5]-f[5])<0.25f) { duplicate=true; break; }
            }
            if (!duplicate) { std::memcpy(wakes+p.wake_count*8,b,8*sizeof(float)); ++p.wake_count; }
        }
    }
    // Reuse the existing bounded ocean wake pass for impact rings.
    if (settings.water_spray && settings.debris_physics) {
        for (auto it=ripples_.rbegin();it!=ripples_.rend() && p.wake_count<budget;++it) {
            const auto& hit=it->impact;
            float age=float(anim_seconds_-it->time);
            if (age<0 || age>1.8f) continue;
            float* row=wakes+8*p.wake_count++;
            row[0]=row[2]=hit.pos.x; row[1]=row[3]=hit.pos.z;
            row[4]=row[5]=age; row[6]=hit.strength*(1-age/1.8f); row[7]=.3f+hit.strength;
        }
    }
    p.wakes = wakes;
    if (presents_ % 600 == 0 && settings.aircraft_water_wake && p.wake_count)
        LOGR("aircraft water wakes: %u flyby segments, %u other wake segments (budget %u)",
             flyby_count,p.wake_count-flyby_count,budget);
    if (presents_ % 600 == 0)
        LOGR("modern water: eye %.1f %.1f %.1f, fog %s %.1f-%.1f table %u colour %.2f %.2f %.2f, sun %.2f %.2f %.2f "
             "colour %.2f %.2f %.2f, ambient %.2f %.2f %.2f, env %s, target %ux%u",
             p.eye[0], p.eye[1], p.eye[2], s.rs[kRsFogEnable] ? "on" : "off", Bits(s.rs[kRsFogStart]),
             Bits(s.rs[kRsFogEnd]), s.rs[kRsFogTableMode], p.fog[0], p.fog[1], p.fog[2], p.sun[0], p.sun[1], p.sun[2],
             p.sun_col[0], p.sun_col[1], p.sun_col[2], p.ambient[0], p.ambient[1], p.ambient[2],
             sky_on_ && sky_ && sky_->Env(uint32_t(frame_)) ? "yes" : "no", rt->w, rt->h);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    water_->CopyDepth(cl_.Get(), ds->res.Get());
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    uint32_t slot = AllocSrvSlots(ModernWater::kViews);
    ModernWater::Views views{Cpu(srv_heap_.Get(), slot, srv_inc_), Gpu(srv_heap_.Get(), slot, srv_inc_), srv_inc_};
    ID3D12Resource* env = sky_on_ && sky_ ? sky_->Env(uint32_t(frame_)) : nullptr;
    if (!water_->Draw(cl_.Get(), uint32_t(frame_), views, View(*rt), rt->fmt, Cpu(dsv_heap_.Get(), ds->view, dsv_inc_),
                      rt->w, rt->h, env, p)) {
        water_drawn_ = false;
        return false;  // original water remains available if a modern target/PSO cannot be allocated
    }
    if (drawn_sea_region_ != region) {
        LOGR("modern water: simulated sea drawn on %s layer, region %d",
             s.vs->hash == g_water_programs.front() ? "far" : "near", region);
        drawn_sea_region_ = region;
    }
    water_drawn_ = true;
    rendered_.water = true;
    rendered_.water_wakes = p.wake_count;
    std::memcpy(water_frame_.eye, p.eye, sizeof(p.eye));
    water_frame_.have = true;
    water_frame_.rt = s.rt;
    water_frame_.zs = s.zs;
    // the console path binds everything again
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
    return true;
}

// the water's ray traced reflections, into the scene the RT pass just built
ID3D12Resource* D3D12Backend::LightingPyramid(Target* ds) {
    if (!raster_active_ || !app::Get().raster_hiz || ds->w<16 || ds->h<16) return nullptr;
    auto& z = lighting_depth_;
    if (z.frame==frame_ && z.source==ds->res.Get()) return z.map.Get();
    if (!z.pipeline && !z.Init(dev_.Get())) {
        if (!depth_failure_reported_) LOGE("raster Hi-Z: pipeline creation failed, using original depth");
        depth_failure_reported_=true;
        return nullptr;
    }
    if (z.map && (z.map->GetDesc().Width!=ds->w || z.map->GetDesc().Height!=ds->h))
        Release(std::move(z.map));
    if (!z.map) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width=ds->w; d.Height=ds->h; d.DepthOrArraySize=1; d.MipLevels=5;
        d.Format=DXGI_FORMAT_R32_FLOAT;
        d.SampleDesc.Count=1;
        d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(dev_->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,nullptr,IID_PPV_ARGS(&z.map)))) {
            if (!depth_failure_reported_) LOGE("raster Hi-Z: allocation failed, using original depth");
            depth_failure_reported_=true;
            return nullptr;
        }
    }
    uint32_t slot=AllocSrvSlots(6);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Format=DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    v.Texture2D.MipLevels=1;
    dev_->CreateShaderResourceView(ds->res.Get(),&v,Cpu(srv_heap_.Get(),slot,srv_inc_));
    for (UINT k=0;k<5;++k) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        u.Format=DXGI_FORMAT_R32_FLOAT;
        u.Texture2D.MipSlice=k;
        dev_->CreateUnorderedAccessView(z.map.Get(),nullptr,&u,Cpu(srv_heap_.Get(),slot+1+k,srv_inc_));
    }
    Transition(ds->res.Get(),ds->state,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    D3D12_RESOURCE_STATES state=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Transition(z.map.Get(),state,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl_->SetComputeRootSignature(z.root.Get());
    cl_->SetPipelineState(z.pipeline.Get());
    cl_->SetComputeRootDescriptorTable(0,Gpu(srv_heap_.Get(),slot,srv_inc_));
    cl_->Dispatch((ds->w+15)/16,(ds->h+15)/16,1);
    Transition(z.map.Get(),state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(ds->res.Get(),ds->state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    z.frame=frame_;
    z.source=ds->res.Get();
    return z.map.Get();
}

void D3D12Backend::WaterReflect() {
    SpanScope span_{this, "water reflections"};
    water_frame_.reflected = true;
    RtShadows::Scene scene{};
    if (!Reflections() || (!raster_active_ && !rts_->Built(scene))) return;
    Target* rt = FindTarget(water_frame_.rt, false);
    Target* ds = FindTarget(water_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res || rt->w != ds->w || rt->h != ds->h) return;
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    water_->CopyColor(cl_.Get(), rt->res.Get());
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    auto* pyramid = LightingPyramid(ds);
    uint32_t slot = AllocSrvSlots(ModernWater::kReflectViews);
    ModernWater::Views views{Cpu(srv_heap_.Get(), slot, srv_inc_), Gpu(srv_heap_.Get(), slot, srv_inc_), srv_inc_};
    const UINT mirrorCount = raster_active_ && app::Get().raster_planar ? rts_->MirrorGeometry(scene) : 0;
    rendered_.reflections = true;
    rendered_.hiz |= pyramid != nullptr;
    water_->Reflect(cl_.Get(), uint32_t(frame_), views, View(*rt), rt->fmt, pyramid ? pyramid : ds->res.Get(), rt->w, rt->h, scene.tlas,
                    scene.positions, scene.indices, mirrorCount, rtgi_ && app::Get().raster_probes && app::Get().rt_gi ? rtgi_->Probes(presents_) : nullptr);
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// the stage + 1 of the environment map whose shine the ray traced reflections take over in this draw (with
// kEnvAlphaBlend when it blends by its alpha), 0 for none. The title's env programs (env.h, texm3x3vspec) give the
// cube a world space reflection vector, the space of the ray traced scene. Its shine is often a pass of its own over
// the base (the _add and _p2 shaders): additive or alpha blended without depth writes, at the same depth; those are
// taken too. Left as the game draws them: other blends, the mirrored World of the water's planar reflection, and
// what is not drawn into the world's target
uint32_t D3D12Backend::EnvStage(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk) {
    if (!EnvReflections() || pk.quad) return 0;
    // the cube that is a reflection. A cube looked up by the normal is the title's lighting (diffuse.h's cubes,
    // texm3x3tex / texm3x3diff: the irradiance of the place) and stays as it is. A reflection is texm3x3vspec or
    // texm3x3spec through a bump map, or a plain cube lookup from a vertex program that reflects the eye ray (env.h
    // reads the eye's position, c18)
    constexpr uint32_t kCubemap = 3, kReflectDiffuse = 0xB, kReflectSpec = 0xC, kStrCube = 0xE, kReflectSpecConst = 0x12;
    int cube = -1;
    bool lighting = false;
    for (int i = 0; i < 4; i++) {
        uint32_t mode = (pk.tex_modes >> (i * 5)) & 0x1F;
        if (pk.programmable ? mode == 0 : pk.ff[i][0] <= 1) {
            if (pk.programmable) continue;
            break;  // fixed function: the stages end at the first disabled one
        }
        if (pk.tex[size_t(i)].kind != kTexCube || pk.tex[size_t(i)].shadow) continue;
        bool reflects;
        if (pk.programmable && (mode == kReflectSpec || mode == kReflectSpecConst)) reflects = true;
        else if (pk.programmable && (mode == kStrCube || mode == kReflectDiffuse)) reflects = false;
        else if (!pk.programmable || mode == kCubemap) reflects = sh.prog && Facts(s).eye_position;
        else reflects = false;
        if (reflects) cube = i;
        else lighting = true;
    }
    auto why = [&](int n) {
        env_stats_[n]++;
        return 0u;
    };
    if (cube < 0) {
        if (lighting) env_stats_[8]++;
        return 0;
    }
    env_stats_[0]++;
    if (!sh.prog || (std::find(g_sky_programs.begin(), g_sky_programs.end(), s.vs->hash) != g_sky_programs.end()))
        return why(2);
    if (a.pretransformed || a.topology != Topology::Triangles || !bound_rt_ || !bound_ds_ ||
        bound_rt_->gw != guest_w_ || bound_rt_->gh != guest_h_ || (rts_frame_.have && s.rt.data != rts_frame_.rt.data))
        return why(3);
    if (s.rs[kRsZEnable] != 1) return why(4);
    uint32_t flags = 0;
    if (SimpleState(s, kMBlendEnable)) {
        // the share of the draw's colour (and so of its shine) in the target: src x S (+ or -) dst x D. The shine is
        // in src; S says how much of it lands. A D that depends on src's colour is left as it is (a near enough guess)
        constexpr uint32_t kZero = 0, kSrcColor = 0x300, kInvSrcColor = 0x301, kSrcAlpha = 0x302,
                           kInvSrcAlpha = 0x303, kDestColor = 0x306;
        uint32_t src = SimpleState(s, kMSrcBlend), dst = SimpleState(s, kMDestBlend), op = SimpleState(s, kMBlendOp);
        D3D12_BLEND_OP bop = BlendOp(op);
        bool adds = bop == D3D12_BLEND_OP_ADD || bop == D3D12_BLEND_OP_SUBTRACT || op == 0x8006 || op == 0x800A;
        auto left = [&] {
            uint64_t k = uint64_t(src) | uint64_t(dst) << 16 | uint64_t(op) << 32;
            if (env_blends_.size() < 64 || env_blends_.count(k)) env_blends_[k]++;
            return why(5);
        };
        if (!adds) return left();  // min, max, reverse subtract: the shine does not simply add
        // a modulating pass (the target times the draw's colour, twice it for DESTCOLOR/SRCCOLOR): drawn with the
        // cube at its neutral, the reflection multiplies the target in the pass
        if (src == kDestColor && dst == kSrcColor) flags = kEnvModulate | kEnvModulate2x;
        else if ((src == kDestColor && dst == kZero) || (src == kZero && dst == kSrcColor)) flags = kEnvModulate;
        else if (src == kDestColor || (src == kZero && dst == kInvSrcColor)) return left();
        else if (src == kZero) return 0;  // the colour never lands: neither does its shine
        else if (src == kSrcAlpha) flags = kEnvAlphaBlend;
        else if (src == kInvSrcAlpha) flags = kEnvInvAlphaBlend;
        // ONE, the colour and constant factors and the target's alpha: the shine lands about whole
    }
    auto reg = [&](int d3d) -> const std::array<float, 4>& { return s.vsc[size_t(96 + d3d)]; };
    const auto &r0 = reg(14), &r1 = reg(15), &r2 = reg(16);
    float det = r0[0] * (r1[1] * r2[2] - r1[2] * r2[1]) - r0[1] * (r1[0] * r2[2] - r1[2] * r2[0]) +
                r0[2] * (r1[0] * r2[1] - r1[1] * r2[0]);
    if (det <= 0) return why(6);
    if (!env_->Begin(cl_.Get(), frame_, bound_rt_->w, bound_rt_->h)) return why(7);
    env_stats_[1]++;
    return (uint32_t(cube) + 1) | flags;
}

// PixelKey::env_block: with the material maps (PBR) on, the title's environment maps (env.h's reflections, the
// texm3x3 lookups through its normal maps and diffuse.h's lighting cubes; the model_*env* and skin_env shaders) are
// blocked so the material maps light the world alone. The stage + 1 of the cube with the pass's flags, 0 to leave the
// draw as the game draws it: the sky's and the water's programs, what is not drawn into the world's target, and
// blends whose neutral is not black (min, max, reverse subtract)
uint32_t D3D12Backend::EnvBlock(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk) {
    const app::Settings& fx = app::Get();
    if (!fx.material_maps || fx.normal_only || pk.quad || !sh.prog || a.pretransformed) return 0;
    if (std::find(g_sky_programs.begin(), g_sky_programs.end(), s.vs->hash) != g_sky_programs.end() ||
        std::find(g_water_programs.begin(), g_water_programs.end(), s.vs->hash) != g_water_programs.end())
        return 0;
    if (!bound_rt_ || bound_rt_->gw != guest_w_ || bound_rt_->gh != guest_h_) return 0;
    int cube = -1;
    for (int i = 0; i < 4; i++) {
        uint32_t mode = (pk.tex_modes >> (i * 5)) & 0x1F;
        if (pk.programmable ? mode == 0 : pk.ff[i][0] <= 1) {
            if (pk.programmable) continue;
            break;
        }
        if (pk.tex[size_t(i)].kind == kTexCube && !pk.tex[size_t(i)].shadow) {
            cube = i;
            break;
        }
    }
    if (cube < 0) return 0;
    uint32_t flags = 0;
    const bool zwrite = s.rs[kRsZEnable] && SimpleState(s, kMZWriteEnable);
    if (!SimpleState(s, kMBlendEnable) || zwrite) {
        flags = kEnvOpaque;
    } else {
        constexpr uint32_t kZero = 0, kSrcColor = 0x300, kInvSrcColor = 0x301, kSrcAlpha = 0x302,
                           kInvSrcAlpha = 0x303, kDestColor = 0x306;
        uint32_t src = SimpleState(s, kMSrcBlend), dst = SimpleState(s, kMDestBlend), op = SimpleState(s, kMBlendOp);
        D3D12_BLEND_OP bop = BlendOp(op);
        bool adds = bop == D3D12_BLEND_OP_ADD || bop == D3D12_BLEND_OP_SUBTRACT || op == 0x8006 || op == 0x800A;
        if (!adds) return 0;
        if (src == kDestColor && dst == kSrcColor) flags = kEnvModulate | kEnvModulate2x;
        else if ((src == kDestColor && dst == kZero) || (src == kZero && dst == kSrcColor)) flags = kEnvModulate;
        else if (src == kDestColor || (src == kZero && dst == kInvSrcColor)) return 0;
        else if (src == kZero) return 0;
        else if (src == kSrcAlpha) flags = kEnvAlphaBlend;
        else if (src == kInvSrcAlpha) flags = kEnvInvAlphaBlend;
    }
    env_blocked_++;
    return (uint32_t(cube) + 1) | flags;
}

// the env maps' ray traced reflections, into the scene the RT pass just built
void D3D12Backend::EnvApply() {
    SpanScope span_{this, "reflections"};
    env_frame_.applied = true;
    RtShadows::Scene scene{};
    if (!EnvReflections() || !rts_frame_.have || !env_->Drawn(frame_) || !rts_->Built(scene)) return;
    Target* rt = FindTarget(rts_frame_.rt, false);
    Target* ds = FindTarget(rts_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res || rt->w != ds->w || rt->h != ds->h) return;
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    env_timer_.Begin(cl_.Get(),uint32_t(frame_));
    env_timed_=true; TimerEnd time_env{env_timer_,cl_.Get()};
    EnvReflect::Params p{};
    std::memcpy(p.vp, rts_frame_.p.vp, sizeof(p.vp));
    std::memcpy(p.inv_vp, rts_frame_.p.inv_vp, sizeof(p.inv_vp));
    const float* sun = rts_frame_.p.sun;
    float len = std::sqrt(sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2]);
    for (int c = 0; c < 3; c++) {
        p.eye[c] = rts_frame_.p.eye[c];
        p.sun[c] = len > 0 ? sun[c] / len : (c == 1 ? 1.0f : 0.0f);
        p.sun_col[c] = rts_frame_.sun_col[c];
        p.ambient[c] = rts_frame_.ambient[c];
    }
    p.size[0] = float(rt->w);
    p.size[1] = float(rt->h);
    p.size[2] = 1.0f / float(rt->w);
    p.size[3] = 1.0f / float(rt->h);
    ID3D12Resource* sky = sky_on_ && sky_ ? sky_->Env(uint32_t(frame_)) : nullptr;
    p.misc[0] = sky ? 1.0f : 0.0f;
    p.misc[1] = ModernSky::kExposure;
    p.misc[2] = app::Get().glossy_planes ? 1.0f : 0.0f;
    p.misc[3] = float(effects_budget::Reflections(app::Get().reflection_quality));
    uint32_t slot = AllocSrvSlots(EnvReflect::kViews);
    EnvReflect::Views views{Cpu(srv_heap_.Get(), slot, srv_inc_), Gpu(srv_heap_.Get(), slot, srv_inc_), srv_inc_};
    env_->Apply(cl_.Get(), views, rt->res.Get(), rt->state, View(*rt), rt->fmt, ds->res.Get(), sky, p, scene.tlas,
                scene.positions, scene.indices);
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// Particles are interleaved with depth writers. Accumulate their final
// opacity alongside the guest colour without ending shadow collection early.
bool D3D12Backend::BeginHaze(const State& s) {
    auto& l = haze_;
    if (!bound_rt_ || !bound_ds_ || bound_rt_ == up_swapped_ ||
        bound_rt_->gw != guest_w_ || bound_rt_->gh != guest_h_) return false;
    const auto w = bound_rt_->w, h = bound_rt_->h;
    if (l.frame == frame_) return l.rt.data == s.rt.data && l.w == w && l.h == h;
    auto view = Cpu(rtv_heap_.Get(), kHazeRtv, rtv_inc_);
    if (!l.res || l.w != w || l.h != h) {
        if (l.res) Release(std::move(l.res));
        l.res.Reset();
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        auto td = Texture2DDesc(kHazeFormat,w,h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{kHazeFormat,{0,0,0,0}};
        l.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&td,l.state,&clear,
                                                IID_PPV_ARGS(&l.res)))) return false;
        dev_->CreateRenderTargetView(l.res.Get(),nullptr,view);
        l.w = w;
        l.h = h;
        LOGR("sun shadows: translucent coverage %ux%u",w,h);
    }
    Transition(l.res.Get(),l.state,D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float zero[4] = {};
    cl_->ClearRenderTargetView(view,zero,0,nullptr);
    l.frame = frame_;
    l.rt = s.rt;
    return true;
}

bool D3D12Backend::PropLayerBegin(const State& s) {
    if (!sky_ || !sky_on_ || !sky_frame_.have || sky_frame_.applied || s.rt.data != sky_frame_.rt.data) return false;
    const Target* rt = bound_rt_;
    if (!rt || !rt->res || !bound_ds_ || bound_rt_ == up_swapped_) return false;
    PropLayer& l = prop_layer_;
    if (l.frame == frame_)
        return !l.applied && l.rt.data == s.rt.data && l.w == rt->w && l.h == rt->h && l.fmt == rt->fmt;
    if (!l.res || l.w != rt->w || l.h != rt->h || l.fmt != rt->fmt) {
        if (l.res) Release(std::move(l.res));
        l.res = nullptr;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(rt->fmt, rt->w, rt->h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = rt->fmt;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                 &cv, IID_PPV_ARGS(&l.res)))) {
            l.res = nullptr;
            l.w = l.h = 0;
            return false;
        }
        l.w = rt->w;
        l.h = rt->h;
        l.fmt = rt->fmt;
        l.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        dev_->CreateRenderTargetView(l.res.Get(), nullptr, Cpu(rtv_heap_.Get(), kPropLayerRtv, rtv_inc_));
        LOGR("propeller layer: %ux%u, the propellers drawn over the sky's overlay", l.w, l.h);
    }
    Transition(l.res.Get(), l.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float zero[4] = {};
    cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), kPropLayerRtv, rtv_inc_), zero, 0, nullptr);
    l.frame = frame_;
    l.applied = false;
    l.rt = s.rt;
    return true;
}

void D3D12Backend::PropLayerApply() {
    SpanScope span_{this, "propeller layer"};
    PropLayer& l = prop_layer_;
    if (l.applied || l.frame != frame_ || !l.res) return;
    l.applied = true;
    Target* rt = FindTarget(l.rt, false);
    if (!rt || !rt->res || rt->w != l.w || rt->h != l.h || rt->fmt != l.fmt) return;
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(l.res.Get(), l.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    SetBlitTarget(Cpu(rtv_heap_.Get(), rt->view, rtv_inc_), rt->w, rt->h);
    const float uv[4] = {0, 0, 1, 1};
    Blit(l.res.Get(), l.fmt, uv, {.alpha = true, .rtv = rt->fmt, .over = true});
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

void D3D12Backend::SkyOverlay() {
    SpanScope span_{this, "sky overlay"};
    sky_frame_.applied = true;
    if (!sky_ || !sky_on_) return;
    Target* rt = FindTarget(sky_frame_.rt, false);
    Target* ds = FindTarget(sky_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res || rt->w != ds->w || rt->h != ds->h) return;
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    uint32_t slot = AllocSrvSlots(ModernSky::kOverlayViews);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(ds->res.Get(), &sv, Cpu(srv_heap_.Get(), slot + 3, srv_inc_));
    ModernSky::Views views{Cpu(srv_heap_.Get(), slot, srv_inc_), Gpu(srv_heap_.Get(), slot, srv_inc_), srv_inc_};
    const float fog = ModernFogDistance();
    const bool shared = rts_frame_.have && sky_frame_.rt.data == rts_frame_.rt.data &&
                        sky_frame_.zs.data == rts_frame_.zs.data;
    float inv[16];
    if (!shared && !depth_precision::InvertReversedProjection(sky_frame_.vp, jitter_clip_[0], jitter_clip_[1], inv))
        return;
    sky_->Overlay(cl_.Get(), uint32_t(frame_), View(*rt), rt->fmt, views, rt->w, rt->h, sky_frame_.vp,
                  shared ? rts_frame_.p.inv_depth_vp : inv, fog);
    rendered_.fog = fog > 0;
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// The front end's 3D backdrops (the title screen's wall of cards, the menus' scenes) have no sun of their own: the
// game's light there sits low and grazes the backdrop, and its shadows came out as stripes of self-shadowing across
// it. Their shadows come from a lamp instead, past the screen's top right corner and a little toward the viewer, as a
// key light over a painted set would be: the relief of the cards, the logo and the wall casts soft shadows down
// and to the left. Built from the frame's own camera, so a backdrop's camera move keeps the lamp where it is on screen
void D3D12Backend::MenuLight() {
    const float* inv = rts_frame_.p.inv_vp;
    auto unproject = [&](float x, float y, float out[3]) {
        const float h[4] = {x, y, 0.5f, 1};
        float q[4];
        for (int r = 0; r < 4; r++) q[r] = inv[r * 4] * h[0] + inv[r * 4 + 1] * h[1] + inv[r * 4 + 2] * h[2] + inv[r * 4 + 3];
        for (int r = 0; r < 3; r++) out[r] = std::fabs(q[3]) > 1e-12f ? q[r] / q[3] : 0.0f;
    };
    auto norm = [](float v[3]) {
        const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l <= 1e-9f || !std::isfinite(l)) return false;
        v[0] /= l, v[1] /= l, v[2] /= l;
        return true;
    };
    float c0[3], cx[3], cy[3], right[3], up[3], fwd[3];
    unproject(0, 0, c0), unproject(0.01f, 0, cx), unproject(0, 0.01f, cy);
    for (int c = 0; c < 3; c++)
        right[c] = cx[c] - c0[c], up[c] = cy[c] - c0[c], fwd[c] = c0[c] - rts_frame_.p.eye[c];
    if (!norm(right) || !norm(up) || !norm(fwd)) return;  // no usable camera: the game's own light stays
    // toward the lamp: right 0.4, up 0.5, back toward the viewer 0.77 (about 40 degrees off the view axis): the
    // backdrop's face is lit evenly and what stands off it (the logo, the cards, a model) drops a shadow down and left
    float to[3];
    for (int c = 0; c < 3; c++) to[c] = right[c] * 0.4f + up[c] * 0.5f - fwd[c] * 0.77f;
    if (!norm(to)) return;
    for (int c = 0; c < 3; c++) rts_frame_.p.sun[c] = to[c];
    // a lamp is larger in the sky than the sun: wider, softer edges
    if (rts_frame_.p.soft[3] > 0) rts_frame_.p.soft[0] = std::max(rts_frame_.p.soft[0], 0.02f);
    rts_frame_.p.soft[2] = 1.0f;  // the shader's shadows from the depth buffer (ScreenShadow)
    static bool told = false;
    if (!told) {
        told = true;
        LOGR("menu light: backdrop shadows from a lamp past the screen's top right (toward it %.2f %.2f %.2f)", to[0],
             to[1], to[2]);
    }
}

void D3D12Backend::RtApply() {
    SpanScope span_{this, "ray traced shadows"};
    rts_frame_.applied = true;
    rts_frame_.failure = "RT renderer unavailable";
    if (!rts_) return;
    // Gather retained casters too, even if every eligible current draw was missed.
    rts_frame_.failure = "world colour/depth target missing or mismatched";
    Target* rt = FindTarget(rts_frame_.rt, false);
    Target* ds = FindTarget(rts_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res || rt->w != ds->w || rt->h != ds->h) return;
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    uint32_t slot = AllocSrvSlots(7);  // depth, noise pair, shadow mask, atlas, translucent coverage, blade flag
    GrassFlagView(Cpu(srv_heap_.Get(), slot + 6, srv_inc_), rt->w, rt->h);
    auto& l = haze_;
    const bool have_haze = l.res && l.frame == frame_ && l.rt.data == rts_frame_.rt.data &&
                           l.w == rt->w && l.h == rt->h;
    if (have_haze) Transition(l.res.Get(),l.state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_SHADER_RESOURCE_VIEW_DESC hv{};
    hv.Format = kHazeFormat;
    hv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    hv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    hv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(have_haze ? l.res.Get() : nullptr,&hv,Cpu(srv_heap_.Get(),slot+5,srv_inc_));
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(ds->res.Get(), &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    CloudConstants clouds = SkyClouds();
    if (sky_) {
        sky_->WriteNoiseViews(Cpu(srv_heap_.Get(), slot + 1, srv_inc_), srv_inc_);
    } else {
        // null views: the shader does not read them while clouds.on is 0
        D3D12_SHADER_RESOURCE_VIEW_DESC nv{};
        nv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nv.Texture3D.MipLevels = 1;
        for (uint32_t k = 1; k < 3; k++) dev_->CreateShaderResourceView(nullptr, &nv, Cpu(srv_heap_.Get(), slot + k, srv_inc_));
    }
    if (!g_mission.load(std::memory_order_relaxed)) MenuLight();
    rt_timer_.Begin(cl_.Get(), uint32_t(frame_));
    {
        // the 4th view: a null one unless the soft shadows put their trace there
        D3D12_SHADER_RESOURCE_VIEW_DESC nv{};
        nv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(nullptr, &nv, Cpu(srv_heap_.Get(), slot + 3, srv_inc_));
    }
    rts_->Apply(cl_.Get(), uint32_t(frame_ % kFrames), View(*rt), rt->fmt, Gpu(srv_heap_.Get(), slot, srv_inc_),
                Cpu(srv_heap_.Get(), slot + 3, srv_inc_), rt->w, rt->h, rts_frame_.p, clouds, rts_on_);
    rt_timer_.End(cl_.Get());
    rts_frame_.failure = rts_->Failure();
    // occlusion and bounce light in the menus too: their backdrops are in the scene where they are drawn
    // (MovedPositions follows a program that waves its vertices)
    if (RtGiOn()) RtGiApply(rt, ds);
    // the console path binds everything again
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// ambient occlusion and bounce light, into the scene RtApply just built (rt in RENDER_TARGET, ds a shader resource)
void D3D12Backend::RtGiApply(Target* rt, Target* ds) {
    SpanScope span_{this, "ray traced light"};
    RtShadows::Scene scene{};
    if (!raster_active_ && !rts_->Built(scene)) return;
    const auto& set = app::Get();
    RtGi::Params gp;
    if (raster_active_ && set.raster_sky_ibl && sky_on_ && sky_) gp.sky = sky_->Env(uint32_t(frame_));
    std::memcpy(gp.inv_vp, rts_frame_.p.inv_depth_vp, sizeof(gp.inv_vp));
    std::memcpy(gp.vp, rts_frame_.p.depth_vp, sizeof(gp.vp));
    for (int c = 0; c < 3; c++) {
        gp.eye[c] = rts_frame_.p.eye[c];
        gp.sun[c] = rts_frame_.p.sun[c];
        gp.sun_col[c] = rts_frame_.sun_col[c];
        gp.ambient[c] = rts_frame_.ambient[c];
    }
    if (cinema_gi_camera_.Observe(presents_, gp.vp, gp.eye)) rtgi_->Reset();
    gp.shadow = rts_on_ ? rts_frame_.p.sun[3] : 1.0f;
    gp.ao = set.rt_ao ? float(set.rt_ao_strength) / 100.0f : 0.0f;
    gp.gi = set.rt_gi ? float(set.rt_gi_strength) / 100.0f : 0.0f;
    if (gp.ao <= 0 && gp.gi <= 0) return;
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    rtgi_->CopyColor(cl_.Get(), rt->res.Get());
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    auto* pyramid = LightingPyramid(ds);
    // the blades' flag: the ground's normal for them and the ground between them (rt_gi.cpp SurfaceNormal)
    if (grass_flag_ && grass_flag_frame_ == frame_ && grass_w_ == rt->w && grass_h_ == rt->h) {
        Transition(grass_flag_.Get(), grass_flag_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        gp.grass = grass_flag_.Get();
    }
    uint32_t slot = AllocSrvSlots(RtGi::kViews);
    RtGi::Views views{Cpu(srv_heap_.Get(), slot, srv_inc_), Gpu(srv_heap_.Get(), slot, srv_inc_), srv_inc_};
    rendered_.hiz |= pyramid != nullptr;
    rendered_.ao = gp.ao > 0;
    rendered_.gi = gp.gi > 0;
    rtgi_->Apply(cl_.Get(), presents_, views, View(*rt), rt->fmt, pyramid ? pyramid : ds->res.Get(), rt->w, rt->h, scene.tlas,
                 scene.positions, scene.indices, gp);
}

// the subtitles: the game's fonts into one texture, its view in the UI heap after ImGui's font. Each new atlas (drawn
// again for a new text size) goes to the other of two descriptors, so a frame still in flight keeps reading the old
// one; the old texture is freed once those frames are done.
void D3D12Backend::SubtitlesSetup() {
    subs_tries_++;
    if (!subs_.LoadFonts()) return;
    SubtitlesUpload();
}

void D3D12Backend::SubtitlesUpload() {
    if (subs_tex_) Release(std::move(subs_tex_));
    subs_ready_ = false;
    subs_slot_ = subs_slot_ == 1 ? 2 : 1;
    const uint32_t w = subs_.AtlasWidth(), h = subs_.AtlasHeight();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_R8G8B8A8_UNORM, w, h);
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, state, nullptr, IID_PPV_ARGS(&subs_tex_))))
        return;
    const uint32_t pitch = (w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    Alloc up = Upload(uint64_t(pitch) * h, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    const std::vector<uint8_t>& px = subs_.AtlasPixels();
    for (uint32_t y = 0; y < h; y++) std::memcpy(up.cpu + size_t(y) * pitch, px.data() + size_t(y) * w * 4, size_t(w) * 4);
    D3D12_TEXTURE_COPY_LOCATION dst{subs_tex_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src{up.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint.Offset = up.off;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch};
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Transition(subs_tex_.Get(), state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(subs_tex_.Get(), &sv, Cpu(ui_heap_.Get(), subs_slot_, srv_inc_));
    subs_ready_ = true;
}

// an effect's vertex colour (register 3, D3DCOLOR) as r g b a 0 to 1; false without one
bool ReadVertexColour(const Assembled& a, uint32_t i, float out[4]) {
    if (!((a.regs >> 3) & 1)) return false;
    const VertexElement& e = a.elements[3];
    const VertexBuffer& b = a.buffers[e.buffer];
    uint64_t at = uint64_t(i) * b.stride + e.offset;
    if (!b.src || at + 4 > b.bytes) return false;
    const uint8_t* p = b.src + at;
    switch (DXGI_FORMAT(e.format)) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            out[0] = p[2] / 255.0f, out[1] = p[1] / 255.0f, out[2] = p[0] / 255.0f, out[3] = p[3] / 255.0f;
            return true;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            out[0] = p[0] / 255.0f, out[1] = p[1] / 255.0f, out[2] = p[2] / 255.0f, out[3] = p[3] / 255.0f;
            return true;
        default:
            return false;
    }
}

// an additive draw in the world (k: blending onto the target, no depth written): a light where its vertices are, the
// colour of its texture times its vertices', as bright and as far reaching as it is large
void D3D12Backend::FxCollect(const State& s, const Assembled& a, const DrawShaders& sh, const PsoKey& k) {
    const Target* rt = bound_rt_;
    if (!rt || !bound_ds_ || rt == up_swapped_ || rt->gw != guest_w_ || rt->gh != guest_h_) return;
    if (glow_drawing_) {  // a light glow: the game gave its light already (GlowMark); its target is the world's
        if (!app::Get().effect_lights || fx_frame_.applied) return;
        if (!fx_frame_.have) fx_frame_.have = true, fx_frame_.rt = s.rt, fx_frame_.zs = s.zs;
        return;
    }
    if (!s.rs[kRsZEnable]) return;
    // the texture's colour: an effect without one (a flat additive quad) is skipped
    TextureDesc d;
    if (!s.textures[0] || !Describe(s.textures[0], d)) return;
    const Tex* tx = TexByData(d.data);  // a P8 texture: keyed by its palette too
    if (!tx || !tx->has_mean) return;
    // the world matrix: the program's c14-c16 (rows on column vectors), else the fixed function World (row vectors)
    float w[12];
    if (sh.prog) {
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) w[r * 4 + c] = s.vsc[size_t(96 + 14 + r)][size_t(c)];
    } else {
        const float* m = s.transforms[kTsWorld].data();
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) w[r * 4 + c] = m[c * 4 + r];
    }
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    if (!n) return;
    double sum[3] = {}, vc[4] = {};
    shards::Vec sampled[48];
    float lo[3] = {3e38f, 3e38f, 3e38f}, hi[3] = {-3e38f, -3e38f, -3e38f};
    uint32_t got = 0, coloured = 0;
    for (uint32_t i = 0, step = std::max(n / 24, 1u); i < n; i += step) {
        int64_t v = i;
        if (a.index_count)
            v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                  : static_cast<const uint32_t*>(a.index_src)[i]) + a.base_vertex;
        float o[3];
        if (v < 0 || !ReadVertexPosition(a, uint32_t(v), o)) return;
        float p[3];
        for (int r = 0; r < 3; r++) {
            p[r] = w[r * 4] * o[0] + w[r * 4 + 1] * o[1] + w[r * 4 + 2] * o[2] + w[r * 4 + 3];
            sum[r] += p[r];
            lo[r] = std::min(lo[r], p[r]);
            hi[r] = std::max(hi[r], p[r]);
        }
        float col[4];
        if (ReadVertexColour(a, uint32_t(v), col)) {
            for (int c = 0; c < 4; c++) vc[c] += col[c];
            coloured++;
        }
        if (got<48) sampled[got]=shards::Read(p);
        got++;
    }
    if (!got) return;
    float tint[4] = {1, 1, 1, 1};
    if (coloured)
        for (int c = 0; c < 4; c++) tint[c] = float(vc[c] / coloured);
    if (k.src != 0x302 && k.src != 0x303) tint[3] = 1;  // the alpha weighs the colour only when the blend reads it
    // light adds to what is behind it: additive, or a screen blend (a lamp's halo, a glow)
    const bool adds = k.dst == 1 || (k.dst == 0x301 && k.src == 1);
    if (!adds) {
        // alpha blended: only fire gives light, bright and warm (not smoke, dust, clouds or spray)
        float r = tx->mean[0] * tint[0], g = tx->mean[1] * tint[1], b = tx->mean[2] * tint[2];
        if (!(r > 0.4f && r > b * 1.6f && g > b * 1.1f)) {
            // smoke, dust or a cloud puff: kept for the wingtip vapour (a plane flying through it trails vapour)
            float size = 0;
            for (int c = 0; c < 3; c++) size = std::max(size, hi[c] - lo[c]);
            // Preserve the original broad smoke proxies for the existing air wake priority system.
            if (!fx_frame_.applied && app::Get().effect_lights && k.src == 0x302 && size > 0.5f && size < 300.0f &&
                smoke_pts_.size() < 4 * 512)
                smoke_pts_.insert(smoke_pts_.end(), {float(sum[0] / got), float(sum[1] / got), float(sum[2] / got),
                                                     std::max(size * 0.5f, 3.0f)});
            // Don't count broad shadow decals, propwash, propeller discs, vegetation or invisible sprites as smoke.
            // This remains a conservative material/geometry proxy, not a guest particle-system identity.
            const float chroma = std::max({r,g,b}) - std::min({r,g,b});
            if (!post_frame_.applied && app::Get().contrails && app::Get().vapour_trails && k.src == 0x302 && tx->mask &&
                !tx->propwash && !tx->prop_disc && !tx->shore && !tx->foliage && !tx->cliff &&
                tint[3] > 0.12f && chroma < 0.28f && size > 1.0f && size < 100.0f &&
                vapour_smoke_pts_.size() < 4 * 512)
                vapour_smoke_pts_.insert(vapour_smoke_pts_.end(), {float(sum[0] / got), float(sum[1] / got), float(sum[2] / got),
                                                     std::min(size * 0.5f, 32.0f)});
            return;
        }
        fx_fires_++;
    }
    if (!app::Get().effect_lights || fx_frame_.applied) return;
    FxLight l{};
    float size = 0;
    for (int r = 0; r < 3; r++) {
        l.pos[r] = float(sum[r] / got);
        size = std::max(size, hi[r] - lo[r]);
    }
    float bright = 0;
    for (int c = 0; c < 3; c++) {
        // display values to linear light
        l.col[c] = std::pow(std::clamp(tx->mean[c] * tint[c], 0.0f, 1.0f), 2.2f) * tint[3];
        bright = std::max(bright, l.col[c]);
    }
    if (bright < 0.004f || !(size < 1e5f)) return;
    // not a flame: a warm haze, a lamp's beam or a backdrop across a room (the Pandora's hangar has one about 97
    // units across, which as a light reaching 485 washed the whole hangar out flat tan, its textures lost). The
    // game's fire is many small sprites (5 to 10 units), a burning zeppelin's too; a flash or explosion (additive)
    // can be larger
    if (size > (!adds ? 40.0f : 400.0f)) {
        static uint32_t told = 0;
        if (told++ < 8)
            LOGR("effect lights: a %s effect %.0f units across at %.0f %.0f %.0f left unlit (too large for a flame)",
                 !adds ? "blended" : "additive", size, l.pos[0], l.pos[1], l.pos[2]);
        return;
    }
    // Estimate the actual transverse width of a streak in world space.
    // The length of a diagonal tracer is not the diameter of a fireball.
    if (adds && got>=3 && got<=48 && size>3) {
        using namespace shards;
        Vec center=Read(l.pos), axis{};
        float span=0,width=0;
        for (uint32_t j=0;j<got;++j) {
            Vec r=sampled[j]-center;
            if (Dot(r,r)>span) { span=Dot(r,r); axis=r; }
        }
        for (uint32_t j=0;j<got;++j) {
            Vec r=sampled[j]-center;
            float along=Dot(r,axis);
            width=std::max(width,Dot(r,r)-along*along/std::max(span,1e-6f));
        }
        l.streak=width<.04f*span;
        if (l.streak) size=std::clamp(2*std::sqrt(width),1.f,6.f);
    }
    // reach: a few times the effect's size, within sense for a muzzle flash and for a burning zeppelin
    l.reach = std::clamp(size * 5.0f, 12.0f, 900.0f);
    float gain = std::clamp(std::sqrt(size / 10.0f), 0.4f, 3.0f) * 3.0f;
    if (l.streak) gain *= .42f;
    for (int c = 0; c < 3; c++) l.col[c] *= gain;
    l.power = bright * gain * l.reach;
    l.brief = adds && size > 60.0f;
    l.fire = !adds;
    if (FxAdd(l) && !fx_frame_.have) {
        fx_frame_.have = true;
        fx_frame_.rt = s.rt;
        fx_frame_.zs = s.zs;
    }
}

// a glow's sprite as drawn: its light takes the sprite's colour (the texture's mean times its vertices' colour) with
// the colour the game gave it. A running light's colour is often in its texture or vertices, the game's own white,
// which had lit green and red lights white
void D3D12Backend::GlowTint(const State& s, const Assembled& a) {
    float rgb[3] = {1, 1, 1};
    bool known = false;
    TextureDesc d;
    if (s.textures[0] && Describe(s.textures[0], d)) {
        const Tex* tx = TexByData(d.data);
        if (tx && tx->has_mean) {
            for (int c = 0; c < 3; c++) rgb[c] = tx->mean[c];
            known = true;
        }
    }
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    double vc[3] = {};
    uint32_t got = 0;
    for (uint32_t i = 0; i < n && i < 8; i++) {
        int64_t v = i;
        if (a.index_count)
            v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                  : static_cast<const uint32_t*>(a.index_src)[i]) + a.base_vertex;
        float col[4];
        if (v >= 0 && ReadVertexColour(a, uint32_t(v), col)) {
            for (int c = 0; c < 3; c++) vc[c] += col[c];
            got++;
        }
    }
    if (got) {
        for (int c = 0; c < 3; c++) rgb[c] *= float(vc[c] / got);
        known = true;
    }
    GlowLight& g = glow_pending_;
    float drawn[3], given[3];
    float dm = 0, gm = 0, b = 0;
    for (int c = 0; c < 3; c++) {
        drawn[c] = std::pow(std::clamp(rgb[c], 0.0f, 1.0f), 2.2f);
        dm = std::max(dm, drawn[c]);
        gm = std::max(gm, g.col[c]);
    }
    b = gm;
    if (known && dm > 1e-3f && gm > 1e-6f) {
        // the hue of both: white in either takes the other's colour
        float h[3], hm = 0;
        for (int c = 0; c < 3; c++) {
            given[c] = g.col[c] / gm;
            h[c] = given[c] * drawn[c] / dm;
            hm = std::max(hm, h[c]);
        }
        if (hm > 1e-4f)
            for (int c = 0; c < 3; c++) g.col[c] = h[c] / hm * b;
        if (glow_tints_logged_ < 8) {
            glow_tints_logged_++;
            LOGR("glow lights: a %s's colour %.2f %.2f %.2f (given %.2f %.2f %.2f, as drawn %.2f %.2f %.2f)",
                 g.kind & 1 ? "running light" : "lamp", g.col[0] / b, g.col[1] / b, g.col[2] / b, given[0], given[1],
                 given[2], drawn[0] / dm, drawn[1] / dm, drawn[2] / dm);
        }
    }
    GlowFlush();
}

// one with a light near enough, as one light; false when there are too many
bool D3D12Backend::FxAdd(const FxLight& l) {
    for (FxLight& o : fx_lights_) {
        if (o.lamp!=l.lamp || o.fire!=l.fire || o.brief!=l.brief || o.streak!=l.streak) continue;
        float dx = o.pos[0] - l.pos[0], dy = o.pos[1] - l.pos[1], dz = o.pos[2] - l.pos[2];
        float close = (l.lamp ? .055f : .18f) * std::min(o.reach, l.reach);
        if (dx * dx + dy * dy + dz * dz > close * close) continue;
        float wo = o.power, wl = l.power, t = wl / std::max(wo + wl, 1e-6f);
        for (int r = 0; r < 3; r++) {
            o.pos[r] += (l.pos[r] - o.pos[r]) * t;
            o.col[r] += l.col[r];
        }
        o.reach = std::max(o.reach, l.reach);
        o.power += l.power;
        o.brief = o.brief || l.brief;
        o.fire = o.fire || l.fire;
        return true;
    }
    if (fx_lights_.size() >= 512) return false;
    fx_lights_.push_back(l);
    return true;
}

// the game's light glows of this frame (AddGlowLight) as lights: a lamp lights a few times its corona's size around it
void D3D12Backend::FxGlows() {
    SpanScope span_{this, "glows as lights"};
    GlowFlush();
    fx_glows_.swap(stream_glows_);
    stream_glows_.clear();
    fx_glow_count_ = 0;
    fx_glow_kinds_[0] = fx_glow_kinds_[1] = 0;
    if (!app::Get().effect_lights) return;
    for (const GlowLight& g : fx_glows_) {
        FxLight l{};
        float bright = 0;
        for (int c = 0; c < 3; c++) {
            l.pos[c] = g.pos[c];
            l.col[c] = std::max(g.col[c], 0.0f);
            bright = std::max(bright, l.col[c]);
        }
        if (bright < 0.004f || !(g.size > 0 && g.size < 1e5f)) continue;
        // a lamp lights the street around it; a plane's running or blinking light only the plane near it, not its
        // neighbours in formation
        l.lamp = true;
        bool runner = g.kind & 1;
        l.reach = runner ? std::clamp(g.size * 1.5f, 4.0f, 25.0f) : std::clamp(g.size * 2.8f, 8.0f, 110.0f);
        float gain = std::clamp(std::sqrt(g.size / 10.0f), 0.4f, 3.0f) * (runner ? .85f : 1.3f);
        for (float& c : l.col) c *= gain;
        l.power = bright * gain * l.reach;
        if (FxAdd(l)) fx_glow_count_++, fx_glow_kinds_[g.kind & 1]++;
    }
}

// how small a light is, 1 to 0 over reaches 40 to 160 (gunfire is small, a fire or an explosion large)
static float small_of(float reach) { return 1.0f - std::clamp((reach - 40.0f) / 120.0f, 0.0f, 1.0f); }

// after the world: the gathered lights (the strongest kFxLights) over the world's colour, by its depth
// this frame's gathered lights into the shown ones: matched by nearness, eased, faded
// smooth 1D value noise, 0 to 1: a flame light's flicker
static float FlameNoise(double x) {
    const double i = std::floor(x);
    const float f = float(x - i), s = f * f * (3 - 2 * f);
    auto hash = [](double v) {
        uint32_t h = uint32_t(int64_t(v)) * 0x9E3779B1u;
        h ^= h >> 15, h *= 0x85EBCA77u, h ^= h >> 13;
        return float(h & 0xFFFF) / 65535.0f;
    };
    return hash(i) + (hash(i + 1) - hash(i)) * s;
}

void D3D12Backend::FxSmooth() {
    SpanScope span_{this, "effect lights: smoothing"};
    float dt = std::clamp(float(anim_dt_), 0.0f, 0.1f);
    float k = 1.0f - std::exp(-dt / 0.07f);    // about 70 ms to follow a moving or changing effect
    float in = dt / 0.06f, out = dt / 0.25f;  // a new light in 60 ms, a gone one out in 250 ms
    std::sort(fx_lights_.begin(), fx_lights_.end(), [](const FxLight& x, const FxLight& y) { return x.power > y.power; });
    for (FxShown& o : fx_shown_) o.met = false;
    // the eye's move this frame: a light's speed is against it (a muzzle flash rides along with the plane flown)
    fx_eye_move_[0] = fx_eye_move_[1] = fx_eye_move_[2] = 0;
    if (up_frame_.vp_ok) {
        if (fx_eye_ok_)
            for (int c = 0; c < 3; c++) fx_eye_move_[c] = up_frame_.eye[c] - fx_eye_[c];
        float jump = std::sqrt(fx_eye_move_[0] * fx_eye_move_[0] + fx_eye_move_[1] * fx_eye_move_[1] +
                               fx_eye_move_[2] * fx_eye_move_[2]);
        if (jump > 200.0f) fx_eye_move_[0] = fx_eye_move_[1] = fx_eye_move_[2] = 0;  // a cut
        std::memcpy(fx_eye_, up_frame_.eye, sizeof(fx_eye_));
        fx_eye_ok_ = true;
    }
    for (size_t i = 0; i < fx_lights_.size() && i < size_t(kFxLights) * 2; i++) {
        const FxLight& n = fx_lights_[i];
        FxShown* best = nullptr;
        float best_d = 3e38f;
        for (FxShown& o : fx_shown_) {
            if (o.met || o.l.lamp!=n.lamp || o.l.fire!=n.fire || o.l.brief!=n.brief || o.l.streak!=n.streak) continue;
            float dx = o.l.pos[0] - n.pos[0], dy = o.l.pos[1] - n.pos[1], dz = o.l.pos[2] - n.pos[2];
            float d = dx * dx + dy * dy + dz * dz, close = (n.lamp ? .12f : .6f) * std::max(o.l.reach, n.reach);
            if (d < close * close && d < best_d) best_d = d, best = &o;
        }
        if (!best) {
            fx_shown_.push_back({n, 0.0f, 0.0f, true, fx_next_id_++});
            continue;
        }
        best->met = true;
        best->l.brief = n.brief;
        best->l.fire = n.fire;
        // its place: followed at once when it moved more than a little against its reach (a tracer, a muzzle flash
        // on a plane in flight, gunfire's light eased behind lagged far behind the bullets and lit the sea where they
        // had been), eased only for a small step (a fire's flicker, merged sprites shifting its centre)
        float mx = n.pos[0] - best->l.pos[0], my = n.pos[1] - best->l.pos[1], mz = n.pos[2] - best->l.pos[2];
        float moved = std::sqrt(mx * mx + my * my + mz * mz);
        if (dt > 0) {
            const float ws = moved / dt;
            best->wspeed = best->seen == 0 ? ws : best->wspeed + (ws - best->wspeed) * 0.5f;
        }
        if (best->seen < 255) best->seen++;
        float kp = n.streak || (!n.lamp && !n.fire && !n.brief) || moved > .15f * std::max(n.reach,1.f) ? 1.f : k;
        if (dt > 0) {
            float rx = mx - fx_eye_move_[0], ry = my - fx_eye_move_[1], rz = mz - fx_eye_move_[2];
            best->speed += (std::sqrt(rx * rx + ry * ry + rz * rz) / dt - best->speed) * 0.3f;
        }
        for (int c = 0; c < 3; c++) {
            best->l.pos[c] += (n.pos[c] - best->l.pos[c]) * kp;
            best->l.col[c] += (n.col[c] - best->l.col[c]) * k;
        }
        best->l.reach += (n.reach - best->l.reach) * k;
        best->l.power += (n.power - best->l.power) * k;
    }
    // a large additive effect still there after 2.5 s is no explosion: it stays tracked (so it is not taken as new)
    // but unlit
    shocks_.clear();
    // outside flight (the menus, their 3D backdrops, the mission review's hangar, a pause) a flash is no explosion:
    // a lamp's glow there began as one, lit the scene as an orb and burst into debris. Such a flash stays unlit
    const bool flight = g_flight.load(std::memory_order_relaxed);
    static int calm_told = 0;
    for (FxShown& o : fx_shown_) {
        // its age goes on through a frame or two without its effect (drawn after the lights were applied, or
        // flickering off): reset, a flash restarted (its light peaked again, its shockwave began over) and stuttered
        o.gone = o.met ? 0.0f : o.gone + dt;
        o.age = o.gone > 0.3f ? 0.0f : o.age + dt;
        if (!flight && o.met && o.l.brief && !o.calm && !o.burst && o.age < 0.7f) {
            o.calm = true;  // taken as a lamp for good, even once the flight goes on
            if (calm_told < 4) {
                ++calm_told;
                LOGR("effect lights: a flash %.0f units across at %.0f %.0f %.0f outside flight (a menu or "
                           "pause): left unlit, without debris or shockwave",
                           o.l.reach / 5.0f, o.l.pos[0], o.l.pos[1], o.l.pos[2]);
            }
        }
        const bool calm = o.l.brief && o.calm;
        // a flash is an explosion once it was seen twice, about in place: a shot's glow flying on (a cannon shell, a
        // rocket: tens of its own sizes a second) is none, and made a smoke ball and a shockwave every few frames along
        // its path. An explosion's centre shifts as its sprites come and go, but by little against its size
        const bool still = o.seen >= 1 && o.wspeed < 8.0f * std::max(o.l.reach, 10.0f);
        // one at the open sea's surface is a shot or a shell into the water: a splash, not a fireball and sparks
        if (o.met && o.l.brief && still && o.wet < 0) o.wet = OnSea(o.l.pos) ? 1 : 0;
        const bool wet = o.wet > 0;
        // a large additive flash just begun: an explosion (a lamp's glow starts one too, once, which is harmless)
        if (o.met && o.l.brief && !calm && still && !wet && o.age < 0.7f && shocks_.size() < 4)
            shocks_.push_back({{o.l.pos[0], o.l.pos[1], o.l.pos[2]}, o.age, o.l.reach / 5.0f});
        bool lit = o.met && !calm && !(o.l.brief && o.age > 2.5f) && !(o.l.brief && wet);
        // the debris: a burst when a flash begins, smoke from a fire that burns on; a flash that stays was a lamp
        if (app::Get().explosion_debris && flight) {
            if (o.met && o.l.brief && !o.burst && still && o.age < 0.3f) {
                std::vector<DebrisSource>& to = wet ? water_hits_ : debris_bursts_;
                if (to.size() < (wet ? 16u : 8u)) {
                    o.burst = true;
                    to.push_back({{o.l.pos[0], o.l.pos[1], o.l.pos[2]}, o.l.reach / 5.0f,
                                  {o.l.col[0], o.l.col[1], o.l.col[2]}, o.id});
                }
            }
            if (o.burst && !o.lingered && o.met && o.age > 2.5f) {
                o.lingered = true;
                debris_linger_.push_back(o.id);
            }
            if (o.met && o.l.fire && !o.l.brief && debris_fires_.size() < 24)
                debris_fires_.push_back({{o.l.pos[0], o.l.pos[1], o.l.pos[2]}, o.l.reach / 5.0f,
                                         {o.l.col[0], o.l.col[1], o.l.col[2]}, o.id});
        }
        // a small light (gunfire: a muzzle flash, a tracer) on and off with its effect, about at once: faded over a
        // quarter second it glowed on steadily between shots, out of step with the game's flashes. A large one (a
        // fire, an explosion) as before
        const float gunfire = small_of(o.l.reach);
        const float fin = dt / (0.06f - 0.045f * gunfire), fout = dt / (0.25f - 0.21f * gunfire);
        o.fade = lit ? std::min(1.0f, o.fade + fin) : o.met ? std::max(0.0f, o.fade - fout) : o.fade - fout;
    }
    std::erase_if(fx_shown_, [](const FxShown& o) { return o.fade <= 0 && !o.met; });
    // what is drawn: the shown lights, faded, the strongest first
    fx_lights_.clear();
    const bool st3d = app::Get().particles_3d && app::ParticlesEnhanced() && app::Get().particles_3d_strength > 0;
    const float k3d = float(std::min(app::Get().particles_3d_strength, 100u)) / 100.0f;
    for (const FxShown& o : fx_shown_) {
        if (o.fade <= 0) continue;
        FxLight l = o.l;
        float f = o.fade * o.fade * (3 - 2 * o.fade);
        if (l.brief) {
            // a flash (an explosion, a lamp's spark) as real light: a peak in a few hundredths of a second, then
            // dying away fast, flickering, its reach drawing in, a dim remnant gone by 2.5 s. The sprite itself stays
            // on screen for seconds, and lit steady at full reach it washed a whole room (the Mission Review's
            // hangar) for that long
            const float a = o.age;
            float env = a < 0.05f ? 0.3f + 0.7f * a / 0.05f : 0.12f + 0.88f * std::exp(-(a - 0.05f) / 0.22f);
            env *= std::clamp((2.5f - a) / 1.5f, 0.0f, 1.0f);
            const float ph = float(o.id % 97) * 1.7f;
            const float flick = 0.78f + 0.22f * std::sin(a * 41.0f + ph) * std::sin(a * 23.0f + ph * 0.6f);
            f *= env * (a < 0.05f ? 1.0f : flick);
            l.reach *= 0.45f + 0.55f * std::sqrt(env);
        }
        // 3D particles: a flame's light lives as its flames do, flickering with them (slow swells, quick licks),
        // its colour the flames' own (deep orange, yellower as it flares), its reach breathing a little
        if (st3d && !l.brief && !l.lamp) {
            const float r = l.col[0], g = l.col[1], b = l.col[2];
            if (l.fire || (r > b * 1.6f && r >= g)) {
                const float ph = float(o.id % 97) * 3.1f;
                const double t = std::fmod(anim_seconds_, 1000.0);
                const float n = 0.55f * FlameNoise(t * 5.0 + ph) + 0.30f * FlameNoise(t * 11.0 + ph * 1.7) +
                                0.15f * FlameNoise(t * 23.0 + ph * 0.3);
                const float lum = std::max({r, g, b});
                const float heat = 0.5f + 0.45f * n;
                const float flame[3] = {1.0f, 0.28f + 0.42f * heat, 0.04f + 0.22f * heat * heat};
                const float flick = 1.0f + k3d * 0.65f * (n - 0.5f);
                for (int c = 0; c < 3; c++) l.col[c] = (l.col[c] + (flame[c] * lum - l.col[c]) * 0.6f * k3d) * flick;
                l.power *= flick;
                l.reach *= 1.0f + k3d * 0.12f * (n - 0.5f);
            }
        }
        for (float& c : l.col) c *= f;
        l.power *= f;
        l.sid = o.id;
        // a tracer in flight (small and fast): a bright streak to the eye but little light around, and little glow in
        // the air: lit full, the guns' stream threw an orange orb over the sea before the plane
        if (!l.brief && !l.fire && !l.lamp) {
            const float fast = std::clamp((o.speed - 150.0f) / 350.0f, 0.0f, 1.0f) * small_of(l.reach);
            for (float& c : l.col) c *= 1.0f - 0.65f * fast;
            l.power *= 1.0f - 0.65f * fast;
            l.halo = l.streak ? .08f : 1.0f - 0.85f * fast;
        }
        fx_lights_.push_back(l);
    }
}

void D3D12Backend::FxApply() {
    SpanScope span_{this, "effect lights"};
    fx_frame_.applied = true;
    FxGlows();
    FxSmooth();
    if (fx_lights_.empty()) return;
    fx_last_rt_ = fx_frame_.rt;
    fx_last_zs_ = fx_frame_.zs;
    Target* rt = FindTarget(fx_frame_.rt, false);
    Target* ds = FindTarget(fx_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res || rt->w != ds->w || rt->h != ds->h || rt == up_swapped_) return;
    // the camera: the sky's, else the upscaler's record of the world's
    const float* vp = sky_frame_.have ? sky_frame_.vp : up_frame_.vp_ok ? up_frame_.vp : nullptr;
    const float* eye = up_frame_.vp_ok ? up_frame_.eye : nullptr;
    float inv[16];
    if (!vp || !depth_precision::InvertReversedProjection(vp,jitter_clip_[0],jitter_clip_[1],inv)) return;
    float e[3] = {0, 0, 0};
    if (eye) {
        std::memcpy(e, eye, sizeof(e));
    } else if (inv[14] != 0) {  // the eye: the one place clip x, y and w are all 0, inverse(View x Projection) x (0 0 1 0)
        for (int r = 0; r < 3; r++) e[r] = inv[r * 4 + 2] / inv[14];
    }
    // the strongest kFxLights drawn, those drawn last frame kept ahead of a newcomer about as strong: two lights near
    // the cut swapping places each frame both blinked on and off
    const uint32_t light_budget=effects_budget::Lights(std::clamp(app::Get().effect_light_budget,8u,kFxLights));
    if (fx_lights_.size() > light_budget) {
        // Score each light once; looking up last frame's set inside the
        // comparator searched it O(n log n) times a frame.
        std::sort(fx_drawn_.begin(), fx_drawn_.end());
        fx_order_.clear();
        for (uint32_t i = 0; i < fx_lights_.size(); i++) {
            const FxLight& l = fx_lights_[i];
            const bool was = std::binary_search(fx_drawn_.begin(), fx_drawn_.end(), l.sid);
            fx_order_.push_back({l.power * (was ? 1.5f : 1.0f), i});
        }
        const size_t top = std::min<size_t>(light_budget, fx_order_.size());
        std::partial_sort(fx_order_.begin(), fx_order_.begin() + top, fx_order_.end(),
                          [](const auto& x, const auto& y) { return x.first > y.first; });
        fx_sorted_.clear();
        for (const auto& [score, i] : fx_order_) fx_sorted_.push_back(fx_lights_[i]);
        fx_lights_.swap(fx_sorted_);
    } else {
        std::sort(fx_lights_.begin(), fx_lights_.end(), [](const FxLight& x, const FxLight& y) { return x.power > y.power; });
    }
    uint32_t count = uint32_t(std::min<size_t>(fx_lights_.size(), light_budget));
    fx_drawn_.clear();
    for (uint32_t i = 0; i < count; i++) fx_drawn_.push_back(fx_lights_[i].sid);
    if (!fx_tex_) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_R32G32B32A32_FLOAT, kFxLights * 2, 1);
        fx_tex_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, fx_tex_state_, nullptr,
                                                 IID_PPV_ARGS(&fx_tex_))))
            return;
    }
    constexpr uint32_t kRow = kFxLights * 2 * 16;
    Alloc up = Upload(kRow, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    std::memset(up.cpu, 0, kRow);
    float* f = reinterpret_cast<float*>(up.cpu);
    for (uint32_t i = 0; i < count; i++) {
        const FxLight& l = fx_lights_[i];
        f[i * 8 + 0] = l.pos[0], f[i * 8 + 1] = l.pos[1], f[i * 8 + 2] = l.pos[2], f[i * 8 + 3] = l.reach;
        f[i * 8 + 4] = l.col[0], f[i * 8 + 5] = l.col[1], f[i * 8 + 6] = l.col[2], f[i * 8 + 7] = l.halo;
    }
    Transition(fx_tex_.Get(), fx_tex_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{fx_tex_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src{up.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint.Offset = up.off;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, kFxLights * 2, 1, 1, kRow};
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Transition(fx_tex_.Get(), fx_tex_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    fx_timer_.Begin(cl_.Get(), uint32_t(frame_));
    Resolve(*rt);
    ID3D12Resource* colour = Feedback(*rt);
    if (!colour) return;
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    float p[44] = {};
    std::memcpy(p+28,vp,16*sizeof(float));
    for (int i=0;i<4;++i) {
        p[28+i]+=jitter_clip_[0]*vp[12+i];
        p[32+i]+=jitter_clip_[1]*vp[12+i];
    }
    std::memcpy(p, inv, sizeof(inv));
    p[16] = e[0], p[17] = e[1], p[18] = e[2], p[19] = float(count);
    p[20] = 1.0f / float(rt->w), p[21] = 1.0f / float(rt->h);
    p[22] = float(app::Get().effect_light_strength) / 100.0f;
    // the material target, written by this frame's material mapped draws at this size (PixelKey::material): read at t4
    const bool mats = mat_tex_ && mat_frame_ == frame_ && mat_w_ == rt->w && mat_h_ == rt->h;
    p[24] = mats ? 1.0f : 0.0f;
    p[25] = float(app::Get().material_shine) / 100.0f;
    {
        // the halos: some in any air, much more at night (lamps against the dark) and in grey, misty weather
        Weather wx = weather_init_ ? weather_ : Weather{};
        p[23] = float(app::Get().light_halos) / 100.0f *
                (0.08f + 0.7f * std::clamp(wx.night, 0.0f, 1.0f) + 0.3f * std::clamp(wx.overcast, 0.0f, 1.0f));
    }
    ID3D12Resource* srcs[3] = {colour, ds->res.Get(), fx_tex_.Get()};
    DXGI_FORMAT fmts[3] = {rt->fmt, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R32G32B32A32_FLOAT};
    // with the ray traced scene of this frame (built for the shadows, reflections or GI): lights are occluded
    RtShadows::Scene scene{};
    bool rt_ok = dxc_ && rts_ && RtScene() && rts_frame_.applied && rts_->Built(scene) && scene.tlas;
    {
        uint32_t slot = AllocSrvSlots(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = kMaterialFormat;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        if (mats) Transition(mat_tex_.Get(), mat_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        dev_->CreateShaderResourceView(mats ? mat_tex_.Get() : nullptr, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
        cl_->SetGraphicsRootDescriptorTable(4, Gpu(srv_heap_.Get(), slot, srv_inc_));
    }
    if (PassN(rt_ok ? kFxLightRtHlsl.c_str() : kFxLightHlsl, "psmain", rt->fmt, View(*rt),
              rt->w, rt->h, srcs, fmts, p, 44, -1, rt_ok ? scene.tlas : 0))
        rendered_.lights = count;
    fx_occluded_ = rt_ok;
    fx_frames_++;
    if (fx_frames_ > 1 && rt_ok != fx_rt_last_) fx_rt_flips_++;
    fx_rt_last_ = rt_ok;
    fx_timer_.End(cl_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
    static uint32_t logged = 0;
    if (presents_ % 600 == 0 || logged < 3) {
        logged++;
        LOGR("effect lights: %zu shown (%u alpha blended fire, %u light glows) as %u lights, the brightest reaching %.0f "
             "units at %.0f %.0f %.0f, %s, %.2f ms",
             fx_lights_.size(), fx_fires_, fx_glow_count_, count, fx_lights_[0].reach, fx_lights_[0].pos[0], fx_lights_[0].pos[1],
             fx_lights_[0].pos[2], fx_occluded_ ? "occluded by the ray traced scene" : "not occluded (no ray traced scene)",
             fx_timer_.Measured() ? fx_timer_.Ms() : 0.0f);
        // whether the lights hold steady: effects drawn after the lights were applied (missed that frame), and the
        // ray traced occlusion coming and going between frames
        LOGR("effect lights: over %u frames, %u with effects drawn too late to light (%u effects), the occlusion "
             "switched on or off %u times",
             fx_frames_, fx_late_frames_, fx_late_, fx_rt_flips_);
        // the game's glows (coronas) as lights: drawn since the last line, and lighting this frame, by kind
        TakeGlowSeen(fx_glow_seen_);
        LOGR("effect lights: the game's glows: %u lamps tested for being hidden and %u other glows (running and "
             "blinking lights, beacons) drawn; this frame %u and %u of them lighting", fx_glow_seen_[0],
             fx_glow_seen_[1], fx_glow_kinds_[0], fx_glow_kinds_[1]);
        fx_frames_ = fx_late_frames_ = fx_late_ = fx_rt_flips_ = 0;
    }
}

// the frame's camera: the modern sky's, else the upscaler's record of the world's; the eye from the record, else where
// clip x, y and w are all 0
bool D3D12Backend::WorldCamera(float vp[16], float inv[16], float eye[3]) const {
    const float* m = sky_frame_.have ? sky_frame_.vp : up_frame_.vp_ok ? up_frame_.vp : nullptr;
    if (!m) return false;
    std::memcpy(vp, m, 16 * sizeof(float));
    if (!Invert4(vp, inv)) return false;
    if (up_frame_.vp_ok) {
        std::memcpy(eye, up_frame_.eye, 3 * sizeof(float));
    } else if (inv[14] != 0) {
        for (int r = 0; r < 3; r++) eye[r] = inv[r * 4 + 2] / inv[14];
    } else {
        return false;
    }
    return true;
}

// a row of RGBA32F texels from data, through the frame's upload ring; tex made at first
bool D3D12Backend::UploadRow(ComPtr<ID3D12Resource>& tex, D3D12_RESOURCE_STATES& state, const float* data,
                             uint32_t texels) {
    if (!tex) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_R32G32B32A32_FLOAT, texels, 1);
        state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, state, nullptr, IID_PPV_ARGS(&tex))))
            return false;
    }
    uint32_t row = texels * 16;
    Alloc up = Upload(row, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    std::memcpy(up.cpu, data, row);
    Transition(tex.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src{up.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint.Offset = up.off;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, texels, 1, 1, row};
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Transition(tex.Get(), state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return true;
}

// an opaque world draw: the frame's targets and lights for the spray and the lens, and (water_spray) its box for the
// objects over the sea
void D3D12Backend::SprayCollect(const State& s, const Assembled& a, const DrawShaders& sh) {
    const app::Settings& st = app::Get();
    // the modern particles draw beside the debris on this frame's targets too
    if (!st.water_spray && !st.lens_water && !app::ParticlesModern()) return;
    const Target* rt = bound_rt_;
    if (!rt || !bound_ds_ || rt == up_swapped_ || rt->gw != guest_w_ || rt->gh != guest_h_ || !s.rs[kRsZEnable]) return;
    if (!spray_frame_.have) {
        spray_frame_.have = true;
        spray_frame_.rt = s.rt;
        spray_frame_.zs = s.zs;
    }
    if (sh.prog) {  // the title keeps the sun, its colour and the ambient in c4 to c6
        for (int c = 0; c < 3; c++) {
            spray_frame_.sun[c] = s.vsc[size_t(96 + 4)][size_t(c)];
            spray_frame_.sun_col[c] = s.vsc[size_t(96 + 5)][size_t(c)];
            spray_frame_.ambient[c] = s.vsc[size_t(96 + 6)][size_t(c)];
        }
    }
    if (!st.water_spray || !st.spray_strength) return;
    float w[12];
    if (sh.prog) {
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) w[r * 4 + c] = s.vsc[size_t(96 + 14 + r)][size_t(c)];
    } else {
        const float* m = s.transforms[kTsWorld].data();
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) w[r * 4 + c] = m[c * 4 + r];
    }
    if (w[7] > 200.0f) return;  // its origin far above the sea
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    if (!n) return;
    float lo[3] = {3e38f, 3e38f, 3e38f}, hi[3] = {-3e38f, -3e38f, -3e38f};
    uint32_t got = 0;
    for (uint32_t i = 0, step = std::max(n / 12, 1u); i < n; i += step) {
        int64_t v = i;
        if (a.index_count)
            v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                  : static_cast<const uint32_t*>(a.index_src)[i]) + a.base_vertex;
        float o[3];
        if (v < 0 || !ReadVertexPosition(a, uint32_t(v), o)) return;
        for (int r = 0; r < 3; r++) {
            float p = w[r * 4] * o[0] + w[r * 4 + 1] * o[1] + w[r * 4 + 2] * o[2] + w[r * 4 + 3];
            lo[r] = std::min(lo[r], p);
            hi[r] = std::max(hi[r], p);
        }
        got++;
    }
    if (got >= 3) spray_.AddDraw(lo, hi);
}

// after the world, before the fog and clouds: the plumes over the world's colour, cut by its depth
void D3D12Backend::SprayApply() {
    SpanScope span_{this, "spray"};
    spray_frame_.applied = true;
    if (!app::Get().water_spray) return;
    float seg[Spray::kSegments * 12] = {};
    uint32_t n = std::min(spray_.Segments(seg), app::Get().effects_segments);
    if (!n) return;
    // the frame as the camera effects get it (after the upscale: the output, the depth at the render size)
    const bool post = post_frame_.have;
    Target* rt = FindTarget(post ? post_frame_.rt : spray_frame_.rt, false);
    Target* ds = FindTarget(post ? post_frame_.zs : spray_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res) return;
    if (rt != up_swapped_ && (rt->w != ds->w || rt->h != ds->h)) return;
    float vp[16], inv[16], eye[3];
    if (!WorldCamera(vp, inv, eye)) return;
    if (!UploadRow(spray_tex_, spray_tex_state_, seg, Spray::kSegments * 3)) return;
    Resolve(*rt);
    ID3D12Resource* colour = Feedback(*rt);
    if (!colour) return;
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    float p[36] = {};
    std::memcpy(p, inv, sizeof(inv));
    p[16] = eye[0], p[17] = eye[1], p[18] = eye[2], p[19] = float(n);
    const float* sd = spray_frame_.sun;
    float len = std::sqrt(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
    if (len <= 1e-6f) len = 1, p[21] = 1;
    for (int c = 0; c < 3; c++) {
        p[20 + c] = sd[c] / len;
        p[24 + c] = std::pow(std::clamp(spray_frame_.sun_col[c], 0.0f, 1.0f), 2.2f);
        p[28 + c] = std::pow(std::clamp(spray_frame_.ambient[c], 0.0f, 1.0f), 2.2f);
    }
    p[23] = float(std::fmod(anim_seconds_, 1000.0));
    p[27] = std::min(float(app::Get().spray_strength) / 100.0f, 1.0f);
    p[31] = 0.0f;  // sea level
    p[32] = 1.0f / float(rt->w), p[33] = 1.0f / float(rt->h);
    p[34] = float(ds->w) / float(rt->w), p[35] = float(ds->h) / float(rt->h);
    ID3D12Resource* srcs[3] = {colour, ds->res.Get(), spray_tex_.Get()};
    DXGI_FORMAT fmts[3] = {rt->fmt, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R32G32B32A32_FLOAT};
    PassN(kSprayHlsl, "psmain", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 36, -1);
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

bool D3D12Backend::EnsureBloomTargets(uint32_t width, uint32_t height) {
    constexpr DXGI_FORMAT kF16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr auto kRt = D3D12_RESOURCE_STATE_RENDER_TARGET;
    const uint32_t divisor=effects_budget::Divisor(app::Get().post_divisor);
    uint32_t w = std::max(1u, width / divisor), h = std::max(1u, height / divisor);
    bool ok = true;
    for (int i = 0; i < 6; i++) {
        ok = ok && EnsureUpTex(post_lv_[i], kF16, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRt);
        if (i >= 1 && i <= 4) ok = ok && EnsureUpTex(post_up_[i - 1], kF16, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRt);
        if (i == 1) ok = ok && EnsureUpTex(post_rays_, kF16, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRt);
        w = std::max(1u, w / 2), h = std::max(1u, h / 2);
    }
    return ok;
}

ID3D12PipelineState* D3D12Backend::DebrisPipeline(DXGI_FORMAT fmt) {
    uint64_t key = Hash(kDebrisHlsl, std::strlen(kDebrisHlsl), uint64_t(fmt) << 3 | 5);
    auto& slot = blit_psos_[key];
    if (!slot) {
        ID3DBlob *vs, *ps;
        ComPtr<ID3DBlob> embeddedVs, embeddedPs;
        if (dxc_) {
            embeddedVs.Attach(RasterBlob(debris_vs));
            embeddedPs.Attach(RasterBlob(debris_psmain));
            vs = embeddedVs.Get();
            ps = embeddedPs.Get();
        } else {
            CompileVsPs(kDebrisHlsl, "psmain", vs, ps);
        }
        if (!vs || !ps) return nullptr;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, fmt);
        auto& b = d.BlendState.RenderTarget[0];
        b.BlendEnable = TRUE;  // premultiplied: glowing ones add (alpha 0), smoke covers; the target keeps its alpha
        b.SrcBlend = D3D12_BLEND_ONE;
        b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        b.SrcBlendAlpha = D3D12_BLEND_ZERO;
        b.DestBlendAlpha = D3D12_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        if (FAILED(CreatePipelineCached(dev_.Get(), d, &slot))) {
            LOG_FIRST(2, "debris: pipeline creation failed");
            return nullptr;
        }
    }
    return slot.Get();
}

// the explosions' and fires' sparks, embers and smoke (gpu/debris.h): moved on by the game's time (still while it is
// paused), then drawn as camera facing quads over the fogged world, soft against its depth
bool D3D12Backend::OnSea(const float p[3], float above) const {
    if (!(water_drawn_ || kernel::g_level_sea.load()) || !std::isfinite(p[1]) || p[1] > above || p[1] < -40.0f) return false;
    if (!std::isfinite(p[0]) || !std::isfinite(p[2]) || std::abs(p[0]) > 1e6f || std::abs(p[2]) > 1e6f) return false;
    const auto cell = [](float v, float s) { return uint64_t(int64_t(std::floor(v / s))) & 0x1FFFFFull; };
    const uint64_t key = cell(p[0], 3.0f) << 42 | cell(p[2], 3.0f) << 21 | cell(p[1], 4.0f);
    if (sea_frame_ != presents_) sea_frame_ = presents_, sea_sweeps_ = 0;
    auto it = sea_cells_.find(key);
    if (it != sea_cells_.end() && presents_ - it->second.frame < 90) return it->second.wet;
    // over this frame's sweeps: the column's older answer, else not the sea (asked again next frame)
    if (sea_sweeps_ >= kSeaSweeps) return it != sea_cells_.end() && it->second.wet;
    sea_sweeps_++;
    if (sea_cells_.size() > 4096) sea_cells_.clear();
    const bool wet = shards::OpenWater({p[0], p[1], p[2]});
    sea_cells_[key] = {presents_, wet};
    return wet;
}

void D3D12Backend::DebrisApply() {
    SpanScope span_{this, "debris"};
    spray_frame_.debris = true;
    const app::Settings& st = app::Get();
    if (!st.explosion_debris || !st.effect_lights || app::ParticlesVanilla()) {
        debris_.ClearFire();
        debris_bursts_.clear(), debris_fires_.clear(), debris_linger_.clear(), water_hits_.clear();
    }
    SimTick();
    if (sim_reset_) debris_.Clear(), ripples_.clear();  // a new level: its clock began again
    const float dt = debris_clock_ >= 0 ? sim_dt_ : 0.0f;
    debris_clock_ = 0;
    auto impacts=shards::TakeImpacts();
    if (st.debris_physics && st.water_spray && (water_drawn_ || kernel::g_level_sea.load())) {
        for (const auto& hit:impacts) {
            if (ripples_.size()>=12) ripples_.erase(ripples_.begin());
            ripples_.push_back({hit,anim_seconds_});
            debris_.Splash(hit.pos.x,hit.pos.z,hit.strength);
        }
    } else ripples_.clear();
    const float amount = float(std::min(st.debris_amount, 200u)) / 100.0f;
    float vp[16], inv[16], eye[3];
    const bool cam = WorldCamera(vp, inv, eye);
    // shots and shells into the sea: rings on the water and its spray (the debris' splash, the GPU droplets and mist
    // when modern), no sparks, embers or fire
    for (const DebrisSource& w : water_hits_) {
        const float strength = std::clamp(w.size / 10.0f, 0.15f, 1.0f);
        if (st.water_spray && st.debris_physics) {
            if (ripples_.size() >= 12) ripples_.erase(ripples_.begin());
            ripples_.push_back({{{w.pos[0], 0.0f, w.pos[2]}, strength}, anim_seconds_});
            if (!app::ParticlesModern()) debris_.Splash(w.pos[0], w.pos[2], strength);
        }
        if (app::ParticlesModern()) {
            const float at[3] = {w.pos[0], 0.0f, w.pos[2]};
            const float s = std::clamp(w.size * 0.5f, 0.5f, 12.0f);
            mp_sources_.push_back({{at[0], at[1], at[2]}, s, {0, 0, 0}, uint32_t(particles::Family::Water),
                                   std::clamp(w.size * 14.0f, 14.0f, 420.0f), 0.0f});
            mp_sources_.push_back({{at[0], at[1] + s * 0.5f, at[2]}, s, {0, 0, 0}, uint32_t(particles::Family::Mist),
                                   std::clamp(w.size * 2.0f, 3.0f, 40.0f), 0.0f});
        }
    }
    water_hits_.clear();
    // modern: the explosions (smoke, sparks and embers flying out and bouncing off the world: particle_collision) and
    // the fires' smoke are GPU particles (ModernParticlesApply, where an explosion the game told of is preferred);
    // without the GPU particles the explosions' sparks and embers stay the debris'
    const bool modern = app::ParticlesModern();
    const bool modern_gpu = modern && st.gpu_particles;
    if (modern) {
        for (const DebrisSource& b : debris_bursts_)
            mp_found_bursts_.push_back({{b.pos[0], b.pos[1], b.pos[2]}, std::max(b.size, 0.5f), anim_seconds_});
        for (const DebrisSource& f : debris_fires_)
            mp_sources_.push_back({{f.pos[0], f.pos[1], f.pos[2]}, std::max(f.size, 0.5f), {0, 0, 0},
                                   uint32_t(particles::Family::Fire), 40.0f * std::sqrt(std::max(f.size, 0.5f)) * dt, 1.0f});
        debris_fires_.clear();
    }
    for (uint32_t id : debris_linger_) debris_.Linger(id);
    if (!modern_gpu)
        for (const DebrisSource& b : debris_bursts_) debris_.Burst(b.pos, b.size, b.col, b.id, amount, !modern);
    for (const DebrisSource& f : debris_fires_) {
        // fires far away give no smoke that would be seen
        float d2 = 0;
        for (int c = 0; c < 3 && cam; c++) d2 += (f.pos[c] - eye[c]) * (f.pos[c] - eye[c]);
        if (d2 < 4000.0f * 4000.0f) debris_.Fire(f.pos, f.size, f.col, dt, amount);
    }
    static uint32_t told = 0;
    if (!debris_bursts_.empty() && told < 6) {
        told++;
        LOGR("debris: an explosion %.0f units across at %.0f %.0f %.0f: sparks, embers and smoke (%zu particles)",
             debris_bursts_[0].size, debris_bursts_[0].pos[0], debris_bursts_[0].pos[1], debris_bursts_[0].pos[2],
             debris_.Count());
    }
    debris_bursts_.clear(), debris_fires_.clear(), debris_linger_.clear();
    // the level's wind with its gusts (gpu/wind.h), the planes' wakes and the explosions' blasts
    WindTick();
    const float gusty = wind_.Speed() * (1.0f + wind_.GustNow(std::fmod(anim_seconds_, 6283.185307179586))) * 1.5f;
    float wind[3] = {wind_.Dir()[0] * gusty, 0.0f, wind_.Dir()[1] * gusty};
    std::vector<Debris::Blast> blasts;
    for (const GrassBlast& gb : grass_blasts_)
        blasts.push_back({{gb.pos[0], gb.pos[1], gb.pos[2]}, gb.size, float(anim_seconds_ - gb.birth)});
    const bool wakes = wake_updated_ == presents_ && st.effect_wake && air_volume_.Count();
    debris_.Update(dt, wind, wakes ? &air_volume_ : nullptr, &blasts);
    if (!debris_.Count() || !cam) return;
    // the frame as the camera effects get it: upscaled, the output with the depth at the render size (read scaled)
    const bool post = post_frame_.have;
    Target* rt = FindTarget(post ? post_frame_.rt : spray_frame_.rt, false);
    Target* ds = FindTarget(post ? post_frame_.zs : spray_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res) return;
    if (rt != up_swapped_ && (rt->w != ds->w || rt->h != ds->h)) return;
    auto* pso = DebrisPipeline(rt->fmt);
    if (!pso) return;
    constexpr uint32_t kFloats = (Debris::kHeader + Debris::kMax * 4) * 4;
    Alloc cb = Upload(kFloats * sizeof(float), 256);
    float* p = reinterpret_cast<float*>(cb.cpu);
    std::memset(p, 0, Debris::kHeader * 16);
    uint32_t n = debris_.Pack(p + Debris::kHeader * 4, eye);
    if (!n) return;
    std::memcpy(p, vp, sizeof(vp));
    std::memcpy(p + 16, inv, sizeof(inv));
    p[32] = eye[0], p[33] = eye[1], p[34] = eye[2], p[35] = float(n);
    const float* sd = spray_frame_.sun;
    float len = std::sqrt(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
    for (int c = 0; c < 3; c++) {
        p[36 + c] = len > 1e-6f ? sd[c] / len : (c == 1 ? 1.0f : 0.0f);
        p[40 + c] = std::pow(std::clamp(spray_frame_.sun_col[c], 0.0f, 1.0f), 2.2f);
        p[44 + c] = std::pow(std::clamp(spray_frame_.ambient[c], 0.0f, 1.0f), 2.2f);
    }
    p[39] = float(std::fmod(anim_seconds_, 1000.0));
    p[43] = 1.0f;
    p[47] = fog_end_ > 0 ? fog_end_ * float(st.draw_distance) / 100.0f : 0.0f;
    p[48] = 1.0f / float(rt->w), p[49] = 1.0f / float(rt->h);
    p[50] = float(ds->w) / float(rt->w), p[51] = float(ds->h) / float(rt->h);  // a pixel to its depth texel
    // the camera's right and up: the inverse's view directions at the screen's middle
    auto unproject = [&](float x, float y, float out[3]) {
        float h[4] = {x, y, 0.5f, 1};
        float q[4];
        for (int r = 0; r < 4; r++) q[r] = inv[r * 4] * h[0] + inv[r * 4 + 1] * h[1] + inv[r * 4 + 2] * h[2] + inv[r * 4 + 3];
        for (int r = 0; r < 3; r++) out[r] = q[r] / q[3];
    };
    float c0[3], cx[3], cy[3];
    unproject(0, 0, c0), unproject(0.01f, 0, cx), unproject(0, 0.01f, cy);
    float right[3], up[3], fwd[3];
    for (int c = 0; c < 3; c++) right[c] = cx[c] - c0[c], up[c] = cy[c] - c0[c], fwd[c] = c0[c] - eye[c];
    auto norm = [](float v[3]) {
        float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l > 1e-9f) v[0] /= l, v[1] /= l, v[2] /= l;
    };
    norm(right), norm(fwd);
    // up from right and forward, so the quads face the camera exactly
    up[0] = fwd[1] * right[2] - fwd[2] * right[1];
    up[1] = fwd[2] * right[0] - fwd[0] * right[2];
    up[2] = fwd[0] * right[1] - fwd[1] * right[0];
    norm(up);
    float upy = cy[1] - c0[1];
    if ((up[0] * (cy[0] - c0[0]) + up[1] * upy + up[2] * (cy[2] - c0[2])) < 0) up[0] = -up[0], up[1] = -up[1], up[2] = -up[2];
    for (int c = 0; c < 3; c++) p[52 + c] = right[c], p[56 + c] = up[c];

    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = i == 1 ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : kBgra;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(i == 1 ? ds->res.Get() : nullptr, &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = View(*rt);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    SetFullViewport(rt->w, rt->h);
    binds_ = {};
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(0, cb.gpu);
    cl_->SetGraphicsRootConstantBufferView(1, cb.gpu);
    cl_->SetGraphicsRootDescriptorTable(2, Gpu(srv_heap_.Get(), slot, srv_inc_));
    cl_->SetGraphicsRootDescriptorTable(3, Gpu(smp_heap_.Get(), EnsureBlitSamplers(), smp_inc_));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl_->DrawInstanced(6, n, 0, 0);
    rendered_.debris = n;
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// ------------------------------------------------------------ the modern particle system (gpu_particles.h)

namespace {
// the modern particles' HLSL: defines (OIT for the order independent pass), the head, then the part
std::string ModernSource(const char* defines, const char* part) {
    char head[48];
    std::snprintf(head, sizeof head, "#define WAKE_ROWS %u\n", kWakeRows);
    return std::string(head) + defines + modern_particles::kHead + airflow::kKernelHlsl + modern_particles::kBody + part;
}
// particle_quality: 0 low to 4 cinematic
uint32_t ParticleQuality() {
    const std::string& q = app::Get().particle_quality;
    return q == "low" ? 0u : q == "medium" ? 1u : q == "ultra" ? 3u : q == "cinematic" ? 4u : 2u;
}
float Rand01(uint32_t v) {
    v ^= v >> 16, v *= 0x7feb352du, v ^= v >> 15, v *= 0x846ca68bu, v ^= v >> 16;
    return float(v >> 8) * (1.0f / 16777216.0f);
}
// the register of a draw's texture coordinates: a two component one, the fixed function's first (9) before the rest;
// -1 without
int UvRegister(const Assembled& a) {
    auto two = [&](int r) {
        if (!(a.regs & (1u << r))) return false;
        switch (DXGI_FORMAT(a.elements[size_t(r)].format)) {
            case DXGI_FORMAT_R32G32_FLOAT:
            case DXGI_FORMAT_R16G16_FLOAT:
            case DXGI_FORMAT_R16G16_SNORM:
                return true;
            default:
                return false;
        }
    };
    if (two(9)) return 9;
    for (int r = 1; r < 16; r++)
        if (r != 3 && two(r)) return r;
    return -1;
}
// the camera's right, up and forward from the inverse of its view and projection: up made from the other two, so
// quads face it exactly
void CameraBasis(const float inv[16], const float eye[3], float right[3], float up[3], float fwd[3]) {
    auto unproject = [&](float x, float y, float out[3]) {
        float h[4] = {x, y, 0.5f, 1};
        float q[4];
        for (int r = 0; r < 4; r++) q[r] = inv[r * 4] * h[0] + inv[r * 4 + 1] * h[1] + inv[r * 4 + 2] * h[2] + inv[r * 4 + 3];
        for (int r = 0; r < 3; r++) out[r] = q[r] / q[3];
    };
    float c0[3], cx[3], cy[3];
    unproject(0, 0, c0), unproject(0.01f, 0, cx), unproject(0, 0.01f, cy);
    for (int c = 0; c < 3; c++) right[c] = cx[c] - c0[c], fwd[c] = c0[c] - eye[c];
    auto norm = [](float v[3]) {
        float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l > 1e-9f) v[0] /= l, v[1] /= l, v[2] /= l;
    };
    norm(right), norm(fwd);
    up[0] = fwd[1] * right[2] - fwd[2] * right[1];
    up[1] = fwd[2] * right[0] - fwd[0] * right[2];
    up[2] = fwd[0] * right[1] - fwd[1] * right[0];
    norm(up);
    if (up[0] * (cy[0] - c0[0]) + up[1] * (cy[1] - c0[1]) + up[2] * (cy[2] - c0[2]) < 0) up[0] = -up[0], up[1] = -up[1], up[2] = -up[2];
}
}  // namespace

// a blended world draw of a particle texture the modern system replaces (particle_effects.h Replaced): its quads,
// colours and texture kept for ModernParticlesApply, and true so the draw is skipped. Anything it cannot read whole
// (no texture coordinates, quads made in the vertex shader) stays the game's own draw
bool D3D12Backend::ModernCapture(const State& s, const Assembled& a, const DrawShaders& sh, const PsoKey& k,
                                 const DrawTextures& stages, bool glow_sprite) {
    if (!app::ParticlesModern() || mp_failed_) return false;  // (failed: the game's particles stand in, logged)
    // a draw of one of the families the modern system replaces (its texture's family), looked up once
    int replaced = -1;
    auto is_replaced = [&]() {
        if (replaced < 0) {
            replaced = 0;
            TextureDesc d0;
            if (s.textures[0] && Describe(s.textures[0], d0))
                if (const Tex* t0 = TexByData(d0.data); t0 && particles::Replaced(particles::Family(t0->pt_family)))
                    replaced = 1;
        }
        return replaced == 1;
    };
    // the game's particles never shown with the modern system on: a draw it cannot take this frame is skipped (true:
    // drawn by nobody), not handed to the game, which had them flick between the two looks as the frame's order
    // changed (a few drawn after the upscale some frames, the first frames before the system was ready)
    auto drop = [&](const char* why) {
        if (!k.blend || glow_sprite || !is_replaced()) return false;
        van_.dropped++, van_.why_dropped = why;
        return true;
    };
    if (!mp_ready_) return drop("before the modern system was ready");
    if (presents_ - trd_.logged >= 600) {
        if (van_.dropped || van_.left)
            LOGR("modern particles: last 10 s: %u of the game's particle draws skipped (the last: %s%s%s), %u left to "
                 "the game (the last: %s)",
                 van_.dropped, van_.dropped ? van_.why_dropped : "none", *van_.family ? "; family " : "", van_.family,
                 van_.left, van_.left ? van_.why_left : "none");
        van_ = {};
        if (trd_.draws || trd_.left)
            LOGR("tracers: last 10 s: %u draws taken (%u blended additively, %u over: all drawn as light after the "
                 "upscale), %u quads: %u measured, drawn as the game's own (%u came without width), %u unreadable dropped; "
                 "brightness end on %.3f (%u), side on %.3f (%u); %u/%u/%u/%u under 50/200/800 units off and beyond "
                 "(fog's end %.0f), half length %.1f on average, %.1f the longest, half width %.3f on average, %.4f the least; the last: stage 0 colour op %u "
                 "(args %u, %u), alpha op %u (args %u, %u), texture factor %08X, %s, %s, its texture's colour %.2f "
                 "%.2f %.2f, alpha %.2f over %.0f%% of it; %u draws left to the game%s%s",
                 trd_.draws, trd_.added, trd_.blended, trd_.quads, trd_.rebuilt, trd_.widthless, trd_.bad,
                 trd_.end_n ? trd_.end_lum / float(trd_.end_n) : 0.0f, trd_.end_n,
                 trd_.side_n ? trd_.side_lum / float(trd_.side_n) : 0.0f, trd_.side_n, trd_.span[0], trd_.span[1],
                 trd_.span[2], trd_.span[3], fog_end_ > 0 ? fog_end_ * float(app::Get().draw_distance) / 100.0f : 0.0f,
                 trd_.rebuilt ? trd_.half_sum / float(trd_.rebuilt) : 0.0f, trd_.half_max,
                 trd_.rebuilt ? trd_.width_sum / float(trd_.rebuilt) : 0.0f, trd_.rebuilt ? trd_.width_min : 0.0f, trd_.cop, trd_.ca1, trd_.ca2,
                 trd_.aop, trd_.aa1, trd_.aa2, trd_.tf, trd_.vprog ? "a vertex program" : "fixed function vertices",
                 trd_.pshader ? "a pixel shader" : "the texture stages", trd_.tex_col[0], trd_.tex_col[1],
                 trd_.tex_col[2], trd_.tex_alpha, trd_.tex_cover * 100.0f, trd_.left,
                 trd_.left ? ", the last: " : "", trd_.left ? trd_.why : "");
        const uint64_t now = presents_;
        trd_ = {};
        trd_.logged = now;
    }
    // (for the tracers' log: a draw of a tracer texture left to the game before its family is looked up below)
    auto left = [&](const char* why) {
        if (is_replaced()) van_.left++, van_.why_left = why;
        TextureDesc d0;
        if (s.textures[0] && Describe(s.textures[0], d0))
            if (const Tex* t0 = TexByData(d0.data); t0 && particles::Family(t0->pt_family) == particles::Family::Tracer)
                trd_.left++, trd_.why = why;
        return false;
    };
    if (!k.blend) return false;  // (opaque: never a tracer, not looked up)
    if (glow_sprite) return left("a glow sprite");
    // (the families it replaces never left to the game with the modern system on: skipped, counted with why)
    auto skip = [&](const char* why) { return is_replaced() ? drop(why) : left(why); };
    if (k.zwrite) return skip("writing depth");
    if (a.pretransformed || sh.quad) return skip("made in screen space or the vertex shader");
    if (a.topology != Topology::Triangles) return skip("not triangles (lines or points)");
    if (!s.rs[kRsZEnable]) return skip("not depth tested");
    if (up_frame_.applied) return drop("drawn after the upscale");
    const Target* rt = bound_rt_;
    // (another target: the game's particles of a replaced family are not drawn there either, never its pictures)
    if (!rt || !bound_ds_ || rt == up_swapped_ || rt->gw != guest_w_ || rt->gh != guest_h_) return skip("another target");
    const bool add = k.dst == 1, over = k.dst == 0x303;
    if (!(add || over) || (k.src != 0x302 && k.src != 1) || BlendOp(k.op) != D3D12_BLEND_OP_ADD) return skip("another blend");
    if (!stages.res[0] || stages.rt[0] || stages.movie[0] || stages.cloud[0] || stages.shore[0] || stages.shore_foam[0] ||
        stages.prop_disc[0] || stages.propwash[0])
        return false;
    TextureDesc d;
    if (!s.textures[0] || !Describe(s.textures[0], d)) return false;
    const Tex* tx = TexByData(d.data);
    if (!tx) return false;
    const particles::Family family = particles::Family(tx->pt_family);
    // a trail ribbon (a rocket's, a burning wreck's smoke and flame stretched along its path): redrawn modern as the
    // ribbon it is, lit and soft, not cut into round puffs (each segment had come out a billowing brown puff, the
    // flame's as hard white triangles), with nothing thrown off it and no Effekseer effect in its place
    const bool ribbon = particles::Ribbon(tx->pt_key);
    const bool rocket = particles::RocketExhaust(tx->pt_key);
    // (a shock ring of the game's: ours plays in its place, never the game's, when its effect file is there)
    const bool shock = family == particles::Family::Shockwave && efk_ && app::Get().effekseer_effects &&
                       efk_->Has(uint8_t(family));
    // (a tracer with tracer_smoke: its ends read for the smoke it leaves, the game drawing it still)
    const bool trail = family == particles::Family::Tracer && app::Get().tracer_smoke && app::Get().gpu_particles &&
                       app::ParticlesModern();
    if (!particles::Replaced(family) && !rocket && !shock && !trail) return false;
    const bool tracer = family == particles::Family::Tracer;
    if (tracer) trd_.draws++, (k.dst == 1 ? trd_.added : trd_.blended)++;
    // a triangle strip read as the list of its triangles (strip vertex t, t+1, t+2 each: no culling, so their
    // alternating winding is no matter): read as a list, a 4 vertex strip's quad had been left to the game (the
    // vanilla look flicking in among the modern), longer strips cut into the wrong triangles
    const uint32_t m = a.index_count ? a.index_count : a.draw_count;
    const uint32_t n = a.strip ? (m >= 3 ? (m - 2) * 3 : 0) : m;
    if (n < 3 || n % 3) return TracerLeft(tracer, "not triangles"), skip("not triangles");
    const int uvr = UvRegister(a);
    if (uvr < 0) return TracerLeft(tracer, "no texture coordinates"), skip("no texture coordinates");
    const app::Settings& st = app::Get();
    const bool efk = efk_ && st.effekseer_effects && efk_->Has(uint8_t(family)) && !ribbon;
    const size_t base = mp_verts_.size();
    if (!trail && base + n > modern_particles::kMaxQuadVerts) {
        TracerLeft(tracer, "the frame's quads full");
        van_.dropped++, van_.why_dropped = "the frame's quads full";
        return true;
    }
    // the world matrix: the program's c14-c16 (rows on column vectors), else the fixed function World (row vectors)
    float w[12];
    if (sh.prog) {
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) w[r * 4 + c] = s.vsc[size_t(96 + 14 + r)][size_t(c)];
    } else {
        const float* m = s.transforms[kTsWorld].data();
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) w[r * 4 + c] = m[c * 4 + r];
    }
    // a tracer (tracer_smoke): each of its quads' two farthest corners, its ends, kept for the smoke it leaves along
    // its path (ModernParticlesApply); the game draws it as ever
    if (trail) {
        const uint32_t grp = n % 6 == 0 ? 6u : 3u;
        for (uint32_t g0 = 0; g0 + grp <= n && tracer_trails_.size() < 2048; g0 += grp) {
            float pt[6][3];
            bool ok = true;
            for (uint32_t j = 0; j < grp && ok; j++) {
                const uint32_t si = a.strip ? (g0 + j) / 3 + (g0 + j) % 3 : g0 + j;
                int64_t vi = si;
                if (a.index_count)
                    vi = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[si]
                                           : static_cast<const uint32_t*>(a.index_src)[si]) + a.base_vertex;
                float o[3];
                ok = vi >= 0 && ReadVertexPosition(a, uint32_t(vi), o);
                for (int r = 0; ok && r < 3; r++)
                    pt[j][r] = w[r * 4] * o[0] + w[r * 4 + 1] * o[1] + w[r * 4 + 2] * o[2] + w[r * 4 + 3];
            }
            if (!ok) break;
            uint32_t ia = 0, ib = 1;
            float best = -1;
            for (uint32_t i = 0; i < grp; i++)
                for (uint32_t j = i + 1; j < grp; j++) {
                    float d2 = 0;
                    for (int r = 0; r < 3; r++) d2 += (pt[i][r] - pt[j][r]) * (pt[i][r] - pt[j][r]);
                    if (d2 > best) best = d2, ia = i, ib = j;
                }
            if (!(best > 0) || !std::isfinite(best)) continue;
            TracerTrail t{};
            for (int r = 0; r < 3; r++) t.a[r] = pt[ia][r], t.b[r] = pt[ib][r];
            tracer_trails_.push_back(t);
        }
        return false;
    }
    // a rocket's motor flame: the game draws it (and its smoke trail, a ribbon); its hot air bends what is behind
    // it, once it has left the plane that fired it (on the plane, the shimmer was left in the air behind it), and it
    // lights its own smoke from inside, orange by the motor and grey further back (a hot source either way: its
    // shimmer drawn only with heat_distortion)
    if (rocket) {
        if (!st.gpu_particles) return false;
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (uint32_t i = 0; i < std::min(n, 24u); i++) {
            int64_t vi = i;
            if (a.index_count)
                vi = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                       : static_cast<const uint32_t*>(a.index_src)[i]) + a.base_vertex;
            float o[3];
            if (vi < 0 || !ReadVertexPosition(a, uint32_t(vi), o)) return false;
            for (int r = 0; r < 3; r++) {
                const float x = w[r * 4] * o[0] + w[r * 4 + 1] * o[1] + w[r * 4 + 2] * o[2] + w[r * 4 + 3];
                lo[r] = std::min(lo[r], x), hi[r] = std::max(hi[r], x);
            }
        }
        float mid[3], extent = 0;
        for (int r = 0; r < 3; r++) mid[r] = (lo[r] + hi[r]) * 0.5f, extent = std::max(extent, hi[r] - lo[r]);
        if (!(extent > 0 && extent < 200)) return false;
        if (mp_heat_.size() < modern_particles::kMaxHeat && !CarrierVelocity(mid)) {
            modern_particles::Emitter h{};
            for (int r = 0; r < 3; r++) h.pos[r] = mid[r];
            h.size = std::clamp(extent * 0.6f, 0.3f, 8.0f);
            h.family = uint32_t(particles::Family::Fire);
            h.seed = Rand01(uint32_t(presents_) ^ uint32_t(mp_heat_.size() * 7919u));
            h.heat = 0.45f;
            mp_heat_.push_back(h);
        }
        return false;
    }
    mp_verts_.resize(base + n);
    modern_particles::QuadVertex* v = mp_verts_.data() + base;
    const uint32_t tfac = s.rs[kRsTextureFactor];
    if (tracer) {
        const auto& t0 = s.tss[0];
        trd_.cop = t0[kTssColorOp], trd_.ca1 = t0[kTssColorArg1], trd_.ca2 = t0[kTssColorArg2];
        trd_.aop = t0[kTssAlphaOp], trd_.aa1 = t0[kTssAlphaArg1], trd_.aa2 = t0[kTssAlphaArg2];
        trd_.tf = tfac, trd_.vprog = sh.prog, trd_.pshader = s.ps != nullptr;
        for (int r = 0; r < 3; r++) trd_.tex_col[r] = tx->pt_col[r];
        trd_.tex_alpha = tx->pt_alpha, trd_.tex_cover = tx->pt_cover;
    }
    const uint32_t info = uint32_t(family) | (add ? 0x100u : 0u) | (k.src == 1 ? 0x200u : 0u);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t si = a.strip ? i / 3 + i % 3 : i;
        int64_t vi = si;
        if (a.index_count)
            vi = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[si]
                                   : static_cast<const uint32_t*>(a.index_src)[si]) + a.base_vertex;
        float o[3], col[4] = {1, 1, 1, 1};
        modern_particles::QuadVertex& q = v[i];
        if (vi < 0 || !ReadVertexPosition(a, uint32_t(vi), o) || !ReadVertex2(a, uvr, uint32_t(vi), q.uv)) {
            mp_verts_.resize(base);
            return TracerLeft(tracer, "vertices unreadable"), skip("vertices unreadable");
        }
        ReadVertexColour(a, uint32_t(vi), col);
        for (int r = 0; r < 3; r++) q.pos[r] = w[r * 4] * o[0] + w[r * 4 + 1] * o[1] + w[r * 4 + 2] * o[2] + w[r * 4 + 3];
        uint32_t packed = 0;
        for (int c = 0; c < 4; c++) packed |= uint32_t(std::clamp(col[c], 0.0f, 1.0f) * 255.0f + 0.5f) << (8 * c);
        q.col = packed;
        q.info = info;
        q.loc[0] = q.loc[1] = 0;
        q.pad[0] = q.pad[1] = 0;
        q.vel[0] = q.vel[1] = q.vel[2] = 0;
        q.hw = 0;
    }
    // a shock ring (firering, shockwave1 and the like): ours in its place, never the game's sprite. Which of ours
    // from how the game lays its ring: flat (its normal up) on the sea, the sea's ring (a slick, white water, a spray
    // dome) at its surface; flat elsewhere, the ground's (a ring of dust rolling out); facing the camera, the air's
    if (shock) {
        float lo[3] = {3e38f, 3e38f, 3e38f}, hi[3] = {-3e38f, -3e38f, -3e38f};
        for (uint32_t i = 0; i < n; i++)
            for (int r = 0; r < 3; r++) lo[r] = std::min(lo[r], v[i].pos[r]), hi[r] = std::max(hi[r], v[i].pos[r]);
        float mid[3], extent = 0;
        for (int r = 0; r < 3; r++) mid[r] = (lo[r] + hi[r]) * 0.5f, extent = std::max(extent, hi[r] - lo[r]);
        const float e1[3] = {v[1].pos[0] - v[0].pos[0], v[1].pos[1] - v[0].pos[1], v[1].pos[2] - v[0].pos[2]};
        const float e2[3] = {v[2].pos[0] - v[0].pos[0], v[2].pos[1] - v[0].pos[1], v[2].pos[2] - v[0].pos[2]};
        const float nm[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        const float nl = std::sqrt(nm[0] * nm[0] + nm[1] * nm[1] + nm[2] * nm[2]);
        const bool level = nl > 1e-8f && std::fabs(nm[1]) / nl > 0.85f;
        if (std::isfinite(extent) && extent > 0 && extent < 400.0f && !CarrierVelocity(mid)) {
            uint8_t variant = effekseer::Layer::kInAir;
            float at[3] = {mid[0], mid[1], mid[2]};
            if (OnSea(mid, 3.0f + extent * 0.25f)) variant = effekseer::Layer::kOnWater, at[1] = 0.3f;
            else if (level) variant = effekseer::Layer::kOnGround;
            efk_->Spawn(uint8_t(family), at, std::max(extent * 2.0f, 6.0f), variant);
        }
        mp_verts_.resize(base);
        return true;
    }
    // each quad (six indices, else each triangle): its corners' places on it from their texture coordinates, its size
    const uint32_t group = n % 6 == 0 ? 6u : 3u;
    const uint32_t groups = n / group;
    double all[3] = {};
    float extent = 0;
    const bool emits = st.gpu_particles && !efk && !ribbon &&
                       (family == particles::Family::Fire || family == particles::Family::Explosion ||
                        family == particles::Family::Spark || family == particles::Family::Water);
    const float rate = family == particles::Family::Explosion ? 30.0f : family == particles::Family::Fire ? 16.0f
                     : family == particles::Family::Spark ? 30.0f : 12.0f;
    // the particles this draw throws off this frame, from its quads picked at random
    uint32_t seed = uint32_t(presents_ * 2654435761u) ^ uint32_t(base * 40503u);
    float throw_off = emits ? std::min(rate * mp_dt_ * std::sqrt(float(groups)), 64.0f) : 0.0f;
    // sparks, dust and small blasts at the open sea's surface are shots into the water: not drawn, spray thrown off
    // in their place (OnSea once a few units)
    const bool may_wet = family == particles::Family::Spark || family == particles::Family::Dust ||
                         family == particles::Family::Explosion;
    int wet_cell[2] = {0, 0};
    bool wet_known = false, wet_last = false, all_wet = true, on_carrier = false;
    uint32_t bad = 0;  // quads left out (corners on one point, or far too large)
    for (uint32_t g = 0; g < groups; g++) {
        modern_particles::QuadVertex* q = v + g * group;
        float c[3] = {}, lo[2] = {3e38f, 3e38f}, hi[2] = {-3e38f, -3e38f};
        for (uint32_t j = 0; j < group; j++) {
            for (int r = 0; r < 3; r++) c[r] += q[j].pos[r] / float(group);
            for (int r = 0; r < 2; r++) lo[r] = std::min(lo[r], q[j].uv[r]), hi[r] = std::max(hi[r], q[j].uv[r]);
        }
        float size = 0;
        for (uint32_t j = 0; j < group; j++) {
            float d2 = 0;
            for (int r = 0; r < 3; r++) d2 += (q[j].pos[r] - c[r]) * (q[j].pos[r] - c[r]);
            size = std::max(size, std::sqrt(d2));
        }
        // quads made in the vertex shader (all corners at one point) or something far too large: not ours to draw.
        // That quad alone is left out (drawn as nothing), the draw's others kept. A newborn puff comes with all its
        // corners on one point (the game grows it from nothing): dropping the whole draw for it had hidden a rising
        // smoke column for as long as it was fed, then shown it whole, popping in full grown and out again. A
        // tracer's likewise (one fired straight at the camera's line can come with its corners on one point, or none)
        if (!(size > 1e-3f) || !(size < 2000.0f)) {
            if (tracer) trd_.bad++;
            bad++;
            for (uint32_t j = 0; j < group; j++) {
                q[j].col = 0;
                q[j].pos[0] = q[j].pos[1] = q[j].pos[2] = 0;
                q[j].loc[0] = q[j].loc[1] = 0;
                q[j].size = 1;
                q[j].hw = 0;
            }
            continue;
        }
        for (uint32_t j = 0; j < group; j++) {
            // (a ribbon's segment: no place on a round puff, its texture alone shapes it)
            for (int r = 0; r < 2; r++) {
                const float half = (hi[r] - lo[r]) * 0.5f;
                q[j].loc[r] = !ribbon && half > 1e-6f ? std::clamp((q[j].uv[r] - (lo[r] + half)) / half, -1.0f, 1.0f) : 0.0f;
            }
            q[j].size = size;
            // its noise's seed: smooth in its centre, so its billows drift as it moves rather than jump
            q[j].pad[0] = c[0] * 0.0071f + c[1] * 0.0113f + c[2] * 0.0089f;
        }
        // a tracer: its streak's middle, axis and width, for vsquad to build it facing the camera. The game's is a
        // flat strip fixed in the world, which seen edge on (from behind a plane flying straight and firing ahead)
        // was too thin to draw at all. Its corners (each once: a quad's two triangles share two of them) from their
        // places on it; its length the longer of its two directions
        if (tracer) trd_.quads++;
        if (family == particles::Family::Tracer && !ribbon && group == 6) {
            float corner[4][5];
            int nc = 0;
            for (uint32_t j = 0; j < group && nc <= 4; j++) {
                bool seen = false;
                for (int k = 0; k < nc; k++) seen = seen || (corner[k][3] == q[j].loc[0] && corner[k][4] == q[j].loc[1]);
                if (seen) continue;
                if (nc == 4) { nc = 5; break; }
                for (int r = 0; r < 3; r++) corner[nc][r] = q[j].pos[r];
                corner[nc][3] = q[j].loc[0], corner[nc][4] = q[j].loc[1];
                nc++;
            }
            if (nc == 4) {
                float axis[2][3] = {};
                for (int k = 0; k < 4; k++)
                    for (int d = 0; d < 2; d++)
                        for (int r = 0; r < 3; r++) axis[d][r] += corner[k][r] * corner[k][3 + d] * 0.25f;
                float len[2] = {};
                for (int d = 0; d < 2; d++)
                    len[d] = std::sqrt(axis[d][0] * axis[d][0] + axis[d][1] * axis[d][1] + axis[d][2] * axis[d][2]);
                const int al = len[0] > len[1] ? 0 : 1;
                // its width: the strip's, which the game turns to the camera across its line, so a tracer seen end on
                // (fired straight ahead, seen from behind) comes with none at all: then a thin round's own
                const float width = std::max({len[1 - al], len[al] * 0.03f, 0.08f});
                if (len[al] > 1e-4f) {
                    trd_.rebuilt++;
                    if (len[1 - al] < 1e-3f) trd_.widthless++;
                    {
                        float to[3], d2 = 0, ax = 0, lum = 0;
                        for (int r = 0; r < 3; r++) to[r] = c[r] - mp_eye_prev_[r], d2 += to[r] * to[r], ax += to[r] * axis[al][r];
                        for (uint32_t j = 0; j < group; j++) {
                            const uint32_t cc = q[j].col;
                            const float m = float(std::max({cc & 255u, (cc >> 8) & 255u, (cc >> 16) & 255u}));
                            lum += m * float(cc >> 24) / (255.0f * 255.0f * float(group));
                        }
                        const bool end_on = d2 > 1e-6f && std::fabs(ax) / (std::sqrt(d2) * len[al]) > 0.9f;
                        (end_on ? trd_.end_n : trd_.side_n)++;
                        (end_on ? trd_.end_lum : trd_.side_lum) += lum;
                        const float dist = std::sqrt(d2);
                        trd_.span[dist < 50.0f ? 0 : dist < 200.0f ? 1 : dist < 800.0f ? 2 : 3]++;
                        trd_.half_sum += len[al], trd_.half_max = std::max(trd_.half_max, len[al]);
                        trd_.width_sum += len[1 - al], trd_.width_min = std::min(trd_.width_min, len[1 - al]);
                    }
                    // (measured alone: the game's own quad is drawn, kRebuildTracers)
                    for (uint32_t j = 0; kRebuildTracers && j < group; j++) {
                        for (int r = 0; r < 3; r++) q[j].pos[r] = c[r], q[j].vel[r] = axis[al][r];
                        q[j].hw = width;
                        q[j].pad[1] = (hi[al] - lo[al]) * 0.5f;  // its texture's half span along it (psquad, end on)
                        if (al == 0) q[j].info |= 0x400u;
                    }
                }
            }
        }
        for (int r = 0; r < 3; r++) all[r] += c[r];
        extent = std::max(extent, size);
        // on a flying aircraft (its guns' muzzle flashes): the game's own gunfire, as Crimson Skies moves it, with
        // nothing thrown off it (below); never taken for a shot into the sea beneath it
        const float* carrier = CarrierVelocity(c);
        on_carrier = on_carrier || carrier;
        // its motion (EffectsMotion): the aircraft's it rides on, else none (the game's smoke hangs where it is made)
        if (carrier && q[0].hw <= 0)
            for (uint32_t j = 0; j < group; j++)
                for (int r = 0; r < 3; r++) q[j].vel[r] = carrier[r];
        bool wet = false;
        // (a dust puff from a shot into shallow water rises off the seabed and above the surface: still the sea's)
        const float above = family == particles::Family::Dust ? 3.0f + size * 1.5f : 3.0f;
        if (may_wet && !carrier && c[1] < above && c[1] > -40.0f && (family != particles::Family::Explosion || size < 12.0f)) {
            const int cell[2] = {int(std::floor(c[0] / 3.0f)), int(std::floor(c[2] / 3.0f))};
            if (!wet_known || cell[0] != wet_cell[0] || cell[1] != wet_cell[1]) {
                wet_known = true;
                wet_cell[0] = cell[0], wet_cell[1] = cell[1];
                wet_last = OnSea(c, above);
            }
            wet = wet_last;
        }
        all_wet = all_wet && wet;
        if (wet) {
            for (uint32_t j = 0; j < group; j++) q[j].col = 0;
            if (mp_sources_.size() < modern_particles::kMaxEmitters && Rand01(seed++) < 12.0f * mp_dt_) {
                MpSource src{};
                src.pos[0] = c[0], src.pos[1] = 0.0f, src.pos[2] = c[2];
                src.size = std::clamp(size, 0.4f, 6.0f);
                src.family = uint32_t(particles::Family::Water);
                src.count = family == particles::Family::Explosion ? 10.0f : 2.0f;
                mp_sources_.push_back(src);
            }
            continue;
        }
        if (carrier) continue;
        if (throw_off > 0 && mp_sources_.size() < modern_particles::kMaxEmitters &&
            Rand01(seed++) < throw_off / float(groups - g)) {
            throw_off -= 1;
            MpSource src{};
            for (int r = 0; r < 3; r++) src.pos[r] = c[r];
            // fire and explosion sprites throw off embers alone: the game draws their smoke, and smoke puffs as large
            // as its sprites piled up into one dark ball
            const bool hot = family == particles::Family::Fire || family == particles::Family::Explosion;
            src.size = hot ? std::clamp(size * 0.08f, 0.15f, 1.0f) : std::min(size, 2.0f);
            src.family = uint32_t(hot ? particles::Family::Ember : family);
            src.count = 1;
            src.heat = family == particles::Family::Spark || family == particles::Family::Water ? 0.0f : 1.0f;
            // moving only as the sprite it came from moves (heat -1, -2 hot: gpu_particles.h Born)
            if (src.family == uint32_t(particles::Family::Spark) || src.family == uint32_t(particles::Family::Ember))
                src.heat = src.heat > 0.5f ? -2.0f : -1.0f;
            mp_sources_.push_back(src);
        }
    }
    if (bad >= groups) {  // (none of its quads ours to draw: skipped, its family logged)
        mp_verts_.resize(base);
        van_.dropped++, van_.why_dropped = "quads made in the vertex shader, or too large";
        van_.family = particles::FamilyName(family);
        return true;
    }
    float mid[3];
    for (int r = 0; r < 3; r++) mid[r] = float(all[r] / (groups - bad));
    // a fireball on the open sea: the water hits' splash and spray take its place (no fire stands on water; the
    // explosion's fireball over the waves had read as a cream white blob in the spray, and lit it from inside as a
    // hot source)
    if (family == particles::Family::Explosion && !on_carrier && extent < 60.0f && OnSea(mid, extent + 3.0f)) {
        mp_verts_.resize(base);
        return true;
    }
    // thick smoke and dust cast a shadow on the world under them (merged with one it overlaps)
    if ((family == particles::Family::Smoke || family == particles::Family::Dust) && !all_wet && !ribbon && extent > 1.0f) {
        bool merged = false;
        for (MpCaster& m : mp_casters_) {
            float d2 = 0;
            for (int r = 0; r < 3; r++) d2 += (m.pos[r] - mid[r]) * (m.pos[r] - mid[r]);
            if (d2 < (m.radius + extent * 0.5f) * (m.radius + extent * 0.5f)) {
                m.radius = std::max(m.radius, extent * 0.5f);
                m.density = std::min(m.density + 0.15f, 1.0f);
                merged = true;
                break;
            }
        }
        if (!merged && mp_casters_.size() < 64)
            mp_casters_.push_back({{mid[0], mid[1], mid[2]}, std::clamp(extent * 0.5f, 1.0f, 80.0f),
                                   family == particles::Family::Dust ? 0.35f : 0.5f});
    }
    // the air over fire and explosions shimmers, and they light the smoke near them (not a splash's)
    if ((family == particles::Family::Fire || family == particles::Family::Explosion) && !all_wet && !ribbon) {
        bool merged = false;
        for (modern_particles::Emitter& h : mp_heat_) {
            float d2 = 0;
            for (int r = 0; r < 3; r++) d2 += (h.pos[r] - mid[r]) * (h.pos[r] - mid[r]);
            if (d2 < (h.size + extent) * (h.size + extent)) {
                h.size = std::max(h.size, extent);
                merged = true;
                break;
            }
        }
        if (!merged && mp_heat_.size() < modern_particles::kMaxHeat) {
            modern_particles::Emitter h{};
            for (int r = 0; r < 3; r++) h.pos[r] = mid[r];
            h.size = std::clamp(extent, 0.5f, 60.0f);
            h.family = uint32_t(family);
            h.seed = Rand01(seed++);
            h.heat = family == particles::Family::Explosion ? 1.0f : 0.7f;
            mp_heat_.push_back(h);
        }
    }
    mp_captured_++;
    // its Effekseer effect plays where it stands: only for a draw standing still and on no craft in flight (a moving
    // one, a gun's flame on a plane, a rocket's flame, a fireball flying, stays the game's own sprite, moved by the game)
    if (efk && !all_wet && !on_carrier) {
        const bool still = MpStandsStill(uint8_t(family), mid, extent);
        if (still || InEffekseerSpot(mid, extent)) {
            // its Effekseer effect plays in its place (throttled to one in a few units and frames); inside one
            // already playing, the sprite stays hidden whether judged still this frame or not
            if (still) efk_->Spawn(uint8_t(family), mid, extent * 2);
            mp_verts_.resize(base);
            return true;
        }
    }
    // a tracer is light (a burning pellet): added onto the frame after the upscale, sharp at full resolution, whatever
    // the game's blend. Blended over, it went into the reduced resolution layer that keeps a history over frames,
    // where a dot a few pixels across flying through it every frame was averaged away to nothing
    const bool oit = over && !tracer;
    if (!mp_batches_.empty()) {
        MpBatch& b = mp_batches_.back();
        if (b.tex.Get() == stages.res[0] && b.oit == oit && b.first + b.count == base &&
            b.sv.Format == stages.sv[0].Format && b.sv.Shader4ComponentMapping == stages.sv[0].Shader4ComponentMapping) {
            b.count += n;
            return true;
        }
    }
    mp_batches_.push_back({stages.res[0], stages.sv[0], uint32_t(base), n, oit});
    return true;
}

// the captured puffs' motion and afterlife: this frame's puff quads (six vertices each) matched against the last
// frame's by place (the nearest of the same family within most of its size). A matched puff's velocity (smoothed) goes
// into its vertices for the motion pass: captured with none, every moving puff had been handed to the upscaler and the
// frame generator as standing still, its history smeared and its in-between frames juddering. A smoke, fire, dust or
// spray puff of the last frame's with no match is one the game deleted, its last quad kept as a ghost that fades out
// over about a second, drifting and spreading as it goes. Ghosts are added to this frame's captures (their own
// batches); dt 0 (paused) holds them
void D3D12Backend::MpGhosts(float dt, bool reset) {
    if (reset) mp_ghosts_.clear(), mp_prev_puffs_.clear();
    auto ghostly = [](uint32_t f) {
        return f == uint32_t(particles::Family::Smoke) || f == uint32_t(particles::Family::Fire) ||
               f == uint32_t(particles::Family::Dust) || f == uint32_t(particles::Family::Water);
    };
    std::vector<MpPuff> cur;
    constexpr size_t kMaxPuffs = 8192, kMaxGhosts = 4096;
    for (const MpBatch& bt : mp_batches_) {
        if (bt.count % 6) continue;
        for (uint32_t g = bt.first; g + 6 <= bt.first + bt.count && cur.size() < kMaxPuffs; g += 6) {
            const modern_particles::QuadVertex* q = mp_verts_.data() + g;
            const uint32_t f = q[0].info & 0xFFu;
            if (f == uint32_t(particles::Family::Tracer) || f == uint32_t(particles::Family::Spark) || q[0].hw > 0 ||
                (q[0].loc[0] == 0 && q[0].loc[1] == 0 && q[1].loc[0] == 0 && q[1].loc[1] == 0))
                continue;
            MpPuff pf{bt.tex, bt.sv, bt.oit, uint8_t(f), {}, q[0].size, 0, 0, {}, g, q[0].pad[0], {}};
            for (int j = 0; j < 6; j++) {
                pf.v[j] = q[j];
                for (int r = 0; r < 3; r++) pf.c[r] += q[j].pos[r] / 6.0f;
            }
            cur.push_back(std::move(pf));
        }
    }
    // the matching: a grid of this frame's puffs, cells 16 units
    constexpr float kCell = 16.0f;
    auto key = [](int x, int y, int z) {
        return (uint64_t(uint32_t(x) & 0x1FFFFF) << 42) | (uint64_t(uint32_t(y) & 0x1FFFFF) << 21) | uint64_t(uint32_t(z) & 0x1FFFFF);
    };
    std::unordered_map<uint64_t, std::vector<uint32_t>> grid;
    grid.reserve(cur.size());
    for (uint32_t i = 0; i < cur.size(); i++)
        grid[key(int(std::floor(cur[i].c[0] / kCell)), int(std::floor(cur[i].c[1] / kCell)), int(std::floor(cur[i].c[2] / kCell)))].push_back(i);
    // one to one, nearest pairs first: in thick smoke a puff gone had been claimed by a neighbour still there (many
    // last frame's to one of this), so it never faded, it vanished
    struct Pair { float d2; uint32_t prev, cur; };
    std::vector<Pair> pairs;
    for (uint32_t p = 0; p < mp_prev_puffs_.size(); p++) {
        const MpPuff& pf = mp_prev_puffs_[p];
        const float reach = std::min(std::max(pf.size * 0.75f, 3.0f), kCell);
        const int cx = int(std::floor(pf.c[0] / kCell)), cy = int(std::floor(pf.c[1] / kCell)), cz = int(std::floor(pf.c[2] / kCell));
        for (int dx = -1; dx <= 1; dx++)
            for (int dy = -1; dy <= 1; dy++)
                for (int dz = -1; dz <= 1; dz++) {
                    auto it = grid.find(key(cx + dx, cy + dy, cz + dz));
                    if (it == grid.end()) continue;
                    for (uint32_t i : it->second) {
                        const MpPuff& o = cur[i];
                        if (o.family != pf.family) continue;
                        float d2 = 0;
                        for (int r = 0; r < 3; r++) d2 += (o.c[r] - pf.c[r]) * (o.c[r] - pf.c[r]);
                        if (d2 < reach * reach) pairs.push_back({d2, p, i});
                    }
                }
    }
    std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.d2 < b.d2; });
    std::vector<int> match(mp_prev_puffs_.size(), -1);
    std::vector<uint8_t> taken(cur.size(), 0);
    for (const Pair& pr : pairs)
        if (match[pr.prev] < 0 && !taken[pr.cur]) match[pr.prev] = int(pr.cur), taken[pr.cur] = 1;
    for (uint32_t p = 0; p < mp_prev_puffs_.size(); p++) {
        MpPuff& pf = mp_prev_puffs_[p];
        if (const int best = match[p]; best >= 0) {
            MpPuff& o = cur[size_t(best)];
            if (dt > 0)
                for (int r = 0; r < 3; r++) o.vel[r] = 0.5f * (o.c[r] - pf.c[r]) / dt + 0.5f * pf.vel[r];
            o.seed = pf.seed;  // the same puff: its billows keep their pattern (a seed from its place boiled them as it moved)
            continue;
        }
        if (!ghostly(pf.family) || mp_ghosts_.size() >= kMaxGhosts) continue;
        pf.age = 0;
        pf.life = std::clamp(1.5f + pf.size * 0.05f, 1.5f, 4.0f);  // slowly: seconds, the larger the longer
        mp_ghosts_.push_back(std::move(pf));
    }
    // their motion (units a second: vsquad hands it to the motion pass) and lasting seeds into this frame's vertices
    for (MpPuff& pf : cur)
        for (uint32_t j = 0; j < 6; j++) {
            for (int r = 0; r < 3; r++) mp_verts_[pf.first + j].vel[r] = pf.vel[r];
            mp_verts_[pf.first + j].pad[0] = pf.v[j].pad[0] = pf.seed;
        }
    mp_prev_puffs_ = std::move(cur);
    // the ghosts, aged, faded and spread, into this frame's captures
    size_t keep = 0;
    for (size_t i = 0; i < mp_ghosts_.size(); i++) {
        MpPuff& gh = mp_ghosts_[i];
        gh.age += dt;
        if (gh.age >= gh.life) continue;
        const float damp = std::exp(-1.5f * dt);
        for (int r = 0; r < 3; r++) {
            const float d = gh.vel[r] * dt;
            gh.c[r] += d;
            for (int j = 0; j < 6; j++) gh.v[j].pos[r] += d;
            gh.vel[r] *= damp;
        }
        if (keep != i) mp_ghosts_[keep] = std::move(gh);
        keep++;
    }
    mp_ghosts_.resize(keep);
    for (const MpPuff& gh : mp_ghosts_) {
        if (mp_verts_.size() + 6 > modern_particles::kMaxQuadVerts) break;
        const float t = gh.age / gh.life, k = 1.0f - t * t * (3.0f - 2.0f * t), grow = 1.0f + 0.25f * t;
        const uint32_t first = uint32_t(mp_verts_.size());
        for (int j = 0; j < 6; j++) {
            modern_particles::QuadVertex q = gh.v[j];
            for (int r = 0; r < 3; r++) q.pos[r] = gh.c[r] + (q.pos[r] - gh.c[r]) * grow;
            q.size *= grow;
            for (int r = 0; r < 3; r++) q.vel[r] = gh.vel[r];
            // additive: its light; premultiplied over: colour and alpha together; over: its alpha
            const bool add = (q.info & 0x100u) != 0, premul = (q.info & 0x200u) != 0;
            uint32_t col = 0;
            for (int ch = 0; ch < 4; ch++) {
                float v = float((q.col >> (8 * ch)) & 0xFFu);
                if (add ? ch < 3 : (premul || ch == 3)) v *= k;
                col |= uint32_t(std::clamp(v + 0.5f, 0.0f, 255.0f)) << (8 * ch);
            }
            q.col = col;
            mp_verts_.push_back(q);
        }
        if (!mp_batches_.empty()) {
            MpBatch& bt = mp_batches_.back();
            if (bt.tex.Get() == gh.tex.Get() && bt.oit == gh.oit && bt.first + bt.count == first &&
                bt.sv.Format == gh.sv.Format && bt.sv.Shader4ComponentMapping == gh.sv.Shader4ComponentMapping) {
                bt.count += 6;
                continue;
            }
        }
        mp_batches_.push_back({gh.tex, gh.sv, first, 6, gh.oit});
    }
}

// the root signatures (made once), and the particles' ring, lists and passes for capacity (0: the roots alone)
bool D3D12Backend::ModernInit(uint32_t capacity) {
    if (mp_failed_) return false;
    auto fail = [&](const char* why) {
        LOGW("modern particles: %s: the game draws its own particles", why);
        mp_failed_ = true;
        mp_ready_ = false;
        return false;
    };
    auto make_root = [&](const D3D12_ROOT_SIGNATURE_DESC& rsd, ComPtr<ID3D12RootSignature>& out) {
        ComPtr<ID3DBlob> blob, err;
        return SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) &&
               SUCCEEDED(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&out)));
    };
    D3D12_DESCRIPTOR_RANGE depth{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    if (!mp_root_) {
        // the draws: b0, the particles (t1), their lists (t2), the captured vertices (t5), the hot sources (t6), the
        // depth (t0), the texture and a second (t3, t4); linear clamped (s0) and wrapped (s1) samplers
        D3D12_DESCRIPTOR_RANGE texs{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 3, 0, 0};
        D3D12_ROOT_PARAMETER p[7] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        const UINT srvs[4] = {1, 2, 5, 6};
        for (int i = 0; i < 4; i++) {
            p[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            p[1 + i].Descriptor.ShaderRegister = srvs[i];
        }
        p[5].ParameterType = p[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[5].DescriptorTable = {1, &depth};
        p[6].DescriptorTable = {1, &texs};
        D3D12_STATIC_SAMPLER_DESC smp[2] = {};
        for (int i = 0; i < 2; i++) {
            smp[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            smp[i].AddressU = smp[i].AddressV = smp[i].AddressW =
                i ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            smp[i].MaxLOD = D3D12_FLOAT32_MAX;
            smp[i].ShaderRegister = UINT(i);
            smp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 7;
        rsd.pParameters = p;
        rsd.NumStaticSamplers = 2;
        rsd.pStaticSamplers = smp;
        if (!make_root(rsd, mp_root_)) return fail("its root signature failed");
        // the simulation: b0, the particles (u0), the lists (u1), the counts (u2), the emitters (t2), the depth (t0)
        D3D12_ROOT_PARAMETER c[7] = {};
        c[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        for (int i = 0; i < 3; i++) {
            c[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            c[1 + i].Descriptor.ShaderRegister = UINT(i);
        }
        c[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        c[4].Descriptor.ShaderRegister = 2;
        c[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        c[5].DescriptorTable = {1, &depth};
        // the ray traced scene (t3) for world collision (the WORLD simulation; unbound otherwise)
        c[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        c[6].Descriptor.ShaderRegister = 3;
        D3D12_ROOT_SIGNATURE_DESC csd{};
        csd.NumParameters = 7;
        csd.pParameters = c;
        if (!make_root(csd, mp_cs_root_)) return fail("its compute root signature failed");
        D3D12_INDIRECT_ARGUMENT_DESC arg{};
        arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        D3D12_COMMAND_SIGNATURE_DESC sd{};
        sd.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
        sd.NumArgumentDescs = 1;
        sd.pArgumentDescs = &arg;
        if (FAILED(dev_->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&mp_draw_sig_))))
            return fail("its indirect draw failed");
        D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC rbd = BufferDesc(kFrames * 4);
        if (FAILED(dev_->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &rbd,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mp_readback_))))
            return fail("its count's readback failed");
    }
    if (!capacity || capacity == mp_capacity_) return true;
    if (!mp_emit_cs_ || !mp_sim_cs_) {
        const std::string src = ModernSource("", modern_particles::kSim);
        uint64_t h;
        for (auto [entry, out] : {std::pair{"csemit", mp_emit_cs_.ReleaseAndGetAddressOf()},
                                   std::pair{"cssim", mp_sim_cs_.ReleaseAndGetAddressOf()}}) {
            ID3DBlob* cs = Compile(src, entry, "cs_5_0", h);
            if (!cs) return fail("its simulation's shaders did not compile");
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = mp_cs_root_.Get();
            cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            if (FAILED(dev_->CreateComputePipelineState(&cd, IID_PPV_ARGS(out)))) return fail("its simulation failed");
        }
    }
    // a new budget: the ring and lists made again (the old kept until the frames using them are done)
    for (ComPtr<ID3D12Resource>* r : {std::addressof(mp_parts_), std::addressof(mp_lists_), std::addressof(mp_args_)})
        if (*r) CurrentFrame().garbage.push_back(std::move(*r));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC pd = BufferDesc(uint64_t(capacity) * modern_particles::kParticleBytes);
    D3D12_RESOURCE_DESC ld = BufferDesc(uint64_t(capacity) * 2 * 4);
    D3D12_RESOURCE_DESC ad = BufferDesc(64);
    pd.Flags = ld.Flags = ad.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    mp_parts_state_ = mp_lists_state_ = mp_args_state_ = D3D12_RESOURCE_STATE_COMMON;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pd, mp_parts_state_, nullptr, IID_PPV_ARGS(&mp_parts_))) ||
        FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &ld, mp_lists_state_, nullptr, IID_PPV_ARGS(&mp_lists_))) ||
        FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &ad, mp_args_state_, nullptr, IID_PPV_ARGS(&mp_args_))))
        return fail("its particle buffers could not be made");
    mp_capacity_ = capacity;
    mp_head_ = 0;
    mp_kill_ = true;  // the new ring's contents unknown: everything in it dead
    LOGR("modern particles: GPU particles ready, a budget of %u (%.1f MB)", capacity,
         double(capacity) * (modern_particles::kParticleBytes + 8) / 1048576.0);
    return true;
}

// kind: 0 captured quads into the order independent targets, 1 GPU particles into them, 2 their composite over the
// frame, 3 captured quads added onto the frame, 4 GPU particles added onto it, 5 the heat distortion
// smoke's shadow on the world: each pixel's surface looks toward the sun through the frame's thickest smoke (the
// eight nearest the camera of mp_casters_), darkened by the smoke it meets (particle_shadows: how much). Drawn from a
// copy of the frame over it, before the particles
void D3D12Backend::ModernSmokeShadows(Target& rt, Target& ds, const float inv[16], const float eye[3]) {
    static const char* const kSmokeShadowHlsl = R"(
cbuffer C : register(b1) { float4 inv[4]; float4 sun; float4 info; float4 cs[8]; float4 dn[2]; };
// sun: toward it, w strength; info: 1/width, 1/height, depth texels a pixel (x, y); cs: centre, radius; dn: density.
// 64 floats, all PassN uploads (an eye vector here had pushed dn[1] past them: casters five to eight read garbage
// densities and cast pure black ellipses)
Texture2D<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain(float4 p : SV_Position) : SV_Target {
    float4 c = scene.Load(int3(p.xy, 0));
    float d = depth.Load(int3(p.xy * info.zw, 0));
    if (d <= 0) return c;
    float2 ndc = float2(p.x * info.x * 2 - 1, 1 - p.y * info.y * 2);
    float4 h = float4(ndc, 1 - d, 1);
    float4 w = float4(dot(inv[0], h), dot(inv[1], h), dot(inv[2], h), dot(inv[3], h));
    float3 wp = w.xyz / w.w;
    float tr = 1;
    [unroll] for (uint i = 0; i < 8; ++i) {
        float r = cs[i].w;
        if (r <= 0) continue;
        float3 o = cs[i].xyz - wp;
        float t = dot(o, sun.xyz);
        if (t <= 0) continue;  // the smoke is not between it and the sun
        float m2 = dot(o, o) - t * t;
        if (m2 >= r * r) continue;
        float chord = sqrt(r * r - m2) / r;  // 1 through the middle, 0 at the edge
        tr *= 1 - saturate(dn[i >> 2][i & 3u]) * chord * chord;
    }
    return float4(c.rgb * lerp(1, saturate(tr), saturate(sun.w)), c.a);
}
)";
    const D3D12_RESOURCE_DESC od = rt.res->GetDesc();
    if (od.MipLevels != 1 || od.DepthOrArraySize != 1) return;
    if (!mp_shadow_copy_ || mp_shadow_w_ != rt.w || mp_shadow_h_ != rt.h || mp_shadow_fmt_ != od.Format) {
        if (mp_shadow_copy_) CurrentFrame().garbage.push_back(std::move(mp_shadow_copy_));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC cd = Texture2DDesc(od.Format, od.Width, od.Height);
        mp_shadow_copy_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, mp_shadow_copy_state_, nullptr,
                                                 IID_PPV_ARGS(&mp_shadow_copy_)))) {
            mp_shadow_copy_.Reset();
            return;
        }
        mp_shadow_w_ = rt.w, mp_shadow_h_ = rt.h, mp_shadow_fmt_ = od.Format;
    }
    // the eight nearest the camera (a far plume's shadow is not seen)
    std::sort(mp_casters_.begin(), mp_casters_.end(), [&](const MpCaster& a, const MpCaster& b) {
        float da = 0, db = 0;
        for (int c = 0; c < 3; c++)
            da += (a.pos[c] - eye[c]) * (a.pos[c] - eye[c]), db += (b.pos[c] - eye[c]) * (b.pos[c] - eye[c]);
        return da < db;
    });
    float p[64] = {};
    std::memcpy(p, inv, 16 * sizeof(float));
    const float* sd = spray_frame_.sun;
    const float len = std::sqrt(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
    if (len < 1e-6f || sd[1] / len < 0.02f) return;  // the sun down: no shadow to cast
    for (int c = 0; c < 3; c++) p[16 + c] = sd[c] / len;
    p[19] = std::min(float(app::Get().particle_shadows), 4.0f) * 0.2f;  // up to 80% of the light taken
    p[20] = 1.0f / float(rt.w), p[21] = 1.0f / float(rt.h);
    p[22] = float(ds.w) / float(rt.w), p[23] = float(ds.h) / float(rt.h);
    for (size_t i = 0; i < std::min<size_t>(mp_casters_.size(), 8); i++) {
        const MpCaster& m = mp_casters_[i];
        p[24 + i * 4] = m.pos[0], p[25 + i * 4] = m.pos[1], p[26 + i * 4] = m.pos[2], p[27 + i * 4] = m.radius;
        p[56 + i] = std::clamp(m.density, 0.0f, 1.0f);  // dn[0], dn[1]
    }
    Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(mp_shadow_copy_.Get(), mp_shadow_copy_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(mp_shadow_copy_.Get(), rt.res.Get());
    Transition(mp_shadow_copy_.Get(), mp_shadow_copy_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Transition(ds.res.Get(), ds.state, read);
    ID3D12Resource* const srcs[3] = {mp_shadow_copy_.Get(), ds.res.Get(), nullptr};
    const DXGI_FORMAT fmts[3] = {rt.fmt, kDepthRead, kBgra};
    PassN(kSmokeShadowHlsl, "psmain", rt.fmt, View(rt), rt.w, rt.h, srcs, fmts, p, 64, -1);
}

// the fluid simulation's root signatures and pipelines (once; failed: no fluid simulation this run)
bool D3D12Backend::FluidInit() {
    if (fluid_advect_) return true;
    if (fluid_failed_) return false;
    fluid_failed_ = true;
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_DESCRIPTOR_RANGE srvs{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE uavs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
    auto make_root = [&](bool compute, ComPtr<ID3D12RootSignature>& out) {
        D3D12_ROOT_PARAMETER p[3] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[1].ParameterType = p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable = {1, &srvs};
        p[2].DescriptorTable = {1, &uavs};
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = compute ? 3 : 2;
        rsd.pParameters = p;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers = &smp;
        rsd.Flags = compute ? D3D12_ROOT_SIGNATURE_FLAG_NONE : D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ComPtr<ID3DBlob> blob, err;
        return SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) &&
               SUCCEEDED(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&out)));
    };
    if (!make_root(true, fluid_cs_root_) || !make_root(false, fluid_root_)) {
        LOGW("fluid simulation: its root signatures failed: off");
        return false;
    }
    const std::string src = fluid::kSimHlsl;
    using Pso = ComPtr<ID3D12PipelineState>;
    const std::pair<const char*, Pso*> kernels[] = {
        {"csclear", std::addressof(fluid_clear_)}, {"csadvect", std::addressof(fluid_advect_)},
        {"csdiv", std::addressof(fluid_div_)},     {"cspressure", std::addressof(fluid_pres_)},
        {"csproject", std::addressof(fluid_proj_)}};
    for (auto [entry, out] : kernels) {
        uint64_t h;
        ID3DBlob* cs = Compile(src, entry, "cs_5_0", h);
        if (!cs) {
            LOGW("fluid simulation: its %s did not compile: off", entry);
            fluid_advect_.Reset();
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = fluid_cs_root_.Get();
        cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        if (FAILED(dev_->CreateComputePipelineState(&cd, IID_PPV_ARGS(out->ReleaseAndGetAddressOf())))) {
            LOGW("fluid simulation: its %s failed: off", entry);
            fluid_advect_.Reset();
            return false;
        }
    }
    fluid_failed_ = false;
    LOGR("fluid simulation: ready (local smoke and fire grids, Red Skies' own solver)");
    return true;
}

// an instance's grids at n cells a side (made again when n changes)
bool D3D12Backend::FluidResources(FluidInst& f, uint32_t n) {
    if (f.n == n && f.div) return true;
    auto drop = [&](ComPtr<ID3D12Resource>& r) {
        if (r) CurrentFrame().garbage.push_back(std::move(r));
    };
    for (int i = 0; i < 2; i++) drop(f.vel[i]), drop(f.den[i]), drop(f.pres[i]);
    drop(f.div);
    f.n = 0;
    auto make = [&](DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& out, D3D12_RESOURCE_STATES& state) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        d.Width = d.Height = n;
        d.DepthOrArraySize = UINT16(n);
        d.MipLevels = 1;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        state = D3D12_RESOURCE_STATE_COMMON;
        return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&out)));
    };
    for (int i = 0; i < 2; i++)
        if (!make(DXGI_FORMAT_R16G16B16A16_FLOAT, f.vel[i], f.vel_s[i]) || !make(DXGI_FORMAT_R16_FLOAT, f.den[i], f.den_s[i]) ||
            !make(DXGI_FORMAT_R16_FLOAT, f.pres[i], f.pres_s[i]))
            return false;
    if (!make(DXGI_FORMAT_R16_FLOAT, f.div, f.div_s)) return false;
    f.n = n;
    f.cleared = false;
    return true;
}

// the fluid simulation a frame: instances started on the nearest big explosions and burning wrecks, fed while their
// source lasts, stepped, and drawn over the frame
void D3D12Backend::FluidApply(Target& rt, Target& ds, const float vp[16], const float inv[16], const float eye[3]) {
    const app::Settings& st = app::Get();
    fluid_live_ = 0;
    if (st.fluid_simulation == "off" || mp_dt_ <= 0 || !FluidInit()) {
        for (FluidInst& f : fluid_) f.live = false;
        return;
    }
    const bool full = st.fluid_simulation == "full";
    // over the GPU budget at its last step: one instance only
    const uint32_t most = full && mp_degrade_ < modern_particles::kDegradeFluid ? 2u : 1u;
    const uint32_t n = full ? fluid::kFullCells : fluid::kSelectiveCells;
    const double now = anim_seconds_;
    auto dist2 = [&](const float p[3]) {
        float d2 = 0;
        for (int c = 0; c < 3; c++) d2 += (p[c] - eye[c]) * (p[c] - eye[c]);
        return d2;
    };
    // the candidates: explosions begun this frame (big ones), fires burning (big hot sources)
    struct Cand {
        float pos[3], size;
        bool explosion;
    };
    std::vector<Cand> cands;
    for (const MpBurst& b : mp_recent_bursts_)
        if (b.at == now && b.size >= 14.0f && dist2(b.pos) < fluid::kReach * fluid::kReach)
            cands.push_back({{b.pos[0], b.pos[1], b.pos[2]}, b.size, true});
    for (const modern_particles::Emitter& h : mp_heat_)
        if (h.heat >= 0.6f && h.family == uint32_t(particles::Family::Fire) && h.size >= 3.0f &&
            dist2(h.pos) < fluid::kReach * fluid::kReach)
            cands.push_back({{h.pos[0], h.pos[1], h.pos[2]}, h.size, false});
    std::sort(cands.begin(), cands.end(), [&](const Cand& a, const Cand& b) { return dist2(a.pos) < dist2(b.pos); });
    for (uint32_t i = most; i < fluid::kMaxInstances; i++) fluid_[i].live = false;
    for (const Cand& c : cands) {
        bool fed = false;
        for (uint32_t i = 0; i < most; i++) {
            FluidInst& f = fluid_[i];
            if (!f.live) continue;
            float d2 = 0;
            for (int k = 0; k < 3; k++) d2 += (c.pos[k] - f.centre[k]) * (c.pos[k] - f.centre[k]);
            if (d2 < f.box * f.box * 0.12f) {
                if (!f.explosion) f.fed = now;  // a fire burning on
                fed = true;
                break;
            }
        }
        if (fed) continue;
        // a free instance, else the farthest one no longer fed, if this is nearer
        FluidInst* pick = nullptr;
        for (uint32_t i = 0; i < most && !pick; i++)
            if (!fluid_[i].live) pick = &fluid_[i];
        if (!pick)
            for (uint32_t i = 0; i < most; i++) {
                FluidInst& f = fluid_[i];
                if (now - f.fed > 1.0 && dist2(f.centre) > dist2(c.pos) && (!pick || dist2(f.centre) > dist2(pick->centre)))
                    pick = &f;
            }
        if (!pick || !FluidResources(*pick, n)) continue;
        FluidInst& f = *pick;
        f.live = true, f.explosion = c.explosion, f.cleared = false;
        f.size = c.size;
        f.box = c.explosion ? std::clamp(c.size * 5.0f, 20.0f, 140.0f) : std::clamp(c.size * 8.0f, 16.0f, 100.0f);
        for (int k = 0; k < 3; k++) f.centre[k] = c.pos[k], f.lo[k] = c.pos[k] - f.box * 0.5f;
        f.lo[1] = c.pos[1] - f.box * (c.explosion ? 0.4f : 0.15f);  // room above for what rises
        f.born = f.fed = now;
    }
    const float* sd = spray_frame_.sun;
    const float sl = std::sqrt(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
    WindTick();
    const float gusty = wind_.Speed() * (1.0f + wind_.GustNow(std::fmod(anim_seconds_, 6283.185307179586))) * 1.5f;
    const float wind[3] = {wind_.Dir()[0] * gusty, 0.0f, wind_.Dir()[1] * gusty};
    const float dt = std::min(mp_dt_, 1.0f / 30.0f);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // a pass's views: three textures read (null where not), two written
    auto bind = [&](FluidInst& f, ID3D12Resource* t0, ID3D12Resource* t1, ID3D12Resource* t2, ID3D12Resource* u0,
                    ID3D12Resource* u1) {
        const uint32_t slot = AllocSrvSlots(5);
        ID3D12Resource* srv[3] = {t0, t1, t2};
        for (int i = 0; i < 3; i++) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = i == 0 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R16_FLOAT;
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Texture3D.MipLevels = 1;
            dev_->CreateShaderResourceView(srv[i], &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
        }
        ID3D12Resource* uav[2] = {u0, u1};
        for (int i = 0; i < 2; i++) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = i == 0 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R16_FLOAT;
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            uv.Texture3D.WSize = f.n;
            dev_->CreateUnorderedAccessView(uav[i], nullptr, &uv, Cpu(srv_heap_.Get(), slot + 3 + i, srv_inc_));
        }
        cl_->SetComputeRootDescriptorTable(1, Gpu(srv_heap_.Get(), slot, srv_inc_));
        cl_->SetComputeRootDescriptorTable(2, Gpu(srv_heap_.Get(), slot + 3, srv_inc_));
    };
    for (FluidInst& f : fluid_) {
        if (!f.live) continue;
        if (now - f.fed > fluid::kLinger) {
            f.live = false;
            continue;
        }
        fluid_live_++;
        fluid::Constants k{};
        const float cell = f.box / float(f.n);
        k.grid[0] = float(f.n), k.grid[1] = 1.0f / float(f.n), k.grid[2] = dt, k.grid[3] = cell;
        for (int c = 0; c < 3; c++) k.origin[c] = f.lo[c], k.src[c] = (f.centre[c] - f.lo[c]) / cell;
        // an explosion feeds for its first half second, a fire while it burns
        k.origin[3] = f.explosion ? (now - f.born < 0.5 ? 1.0f : 0.0f) : (now - f.fed < 0.3 ? 1.0f : 0.0f);
        k.src[3] = std::max(2.0f, f.size * 0.5f / cell);
        k.srcv[0] = (f.explosion ? 16.0f : 5.0f) / cell, k.srcv[1] = f.explosion ? 1.0f : 0.85f;
        k.srcv[2] = f.explosion ? 10.0f : 3.0f, k.srcv[3] = f.explosion ? 1.0f : 0.0f;
        for (int c = 0; c < 3; c++) k.wind[c] = (st.particle_environment ? wind[c] * 0.6f : 0.0f) / cell;
        k.wind[3] = 7.0f / cell;
        k.misc[0] = f.explosion ? 0.22f : 0.35f, k.misc[1] = 0.35f, k.misc[2] = f.explosion ? 0.9f : 0.7f, k.misc[3] = 2.5f;
        std::memcpy(k.vp, vp, sizeof(k.vp));
        std::memcpy(k.inv, inv, sizeof(k.inv));
        for (int c = 0; c < 3; c++) {
            k.eye[c] = eye[c];
            k.sun[c] = sl > 1e-6f ? sd[c] / sl : (c == 1 ? 1.0f : 0.0f);
            k.suncol[c] = std::pow(std::clamp(spray_frame_.sun_col[c], 0.0f, 1.0f), 2.2f);
            k.amb[c] = std::pow(std::clamp(spray_frame_.ambient[c], 0.0f, 1.0f), 2.2f);
            k.box[c] = f.lo[c];
        }
        k.box[3] = f.box;
        k.scr[0] = float(ds.w) / float(rt.w), k.scr[1] = float(ds.h) / float(rt.h);
        k.scr[2] = 1.0f / float(rt.w), k.scr[3] = 1.0f / float(rt.h);
        k.rp[0] = full ? 64.0f : 48.0f, k.rp[1] = 1.2f, k.rp[2] = 3.0f;
        Alloc cb = Upload(sizeof(k), 256);
        std::memcpy(cb.cpu, &k, sizeof(k));
        const UINT groups = (f.n + 3) / 4;
        cl_->SetComputeRootSignature(fluid_cs_root_.Get());
        cl_->SetComputeRootConstantBufferView(0, cb.gpu);
        auto uav = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES& s) {
            if (s == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                b.UAV.pResource = r;
                cl_->ResourceBarrier(1, &b);
            }
            Transition(r, s, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        if (!f.cleared) {
            cl_->SetPipelineState(fluid_clear_.Get());
            const std::pair<int, int> pairs[4] = {{0, 0}, {1, 1}, {1, 10}, {1, 11}};
            for (auto [v, s] : pairs) {
                ID3D12Resource* second = s < 10 ? f.den[s].Get() : f.pres[s - 10].Get();
                D3D12_RESOURCE_STATES& ss = s < 10 ? f.den_s[s] : f.pres_s[s - 10];
                uav(f.vel[v].Get(), f.vel_s[v]);
                uav(second, ss);
                bind(f, nullptr, nullptr, nullptr, f.vel[v].Get(), second);
                cl_->Dispatch(groups, groups, groups);
            }
            f.cleared = true;
            f.dcur = f.pcur = 0;
        }
        // carried along: velocity 0 to 1, density dcur to its other
        const uint32_t dn = 1 - f.dcur;
        Transition(f.vel[0].Get(), f.vel_s[0], read);
        Transition(f.den[f.dcur].Get(), f.den_s[f.dcur], read);
        uav(f.vel[1].Get(), f.vel_s[1]);
        uav(f.den[dn].Get(), f.den_s[dn]);
        cl_->SetPipelineState(fluid_advect_.Get());
        bind(f, f.vel[0].Get(), f.den[f.dcur].Get(), nullptr, f.vel[1].Get(), f.den[dn].Get());
        cl_->Dispatch(groups, groups, groups);
        // the divergence of velocity 1
        Transition(f.vel[1].Get(), f.vel_s[1], read);
        uav(f.div.Get(), f.div_s);
        cl_->SetPipelineState(fluid_div_.Get());
        bind(f, f.vel[1].Get(), nullptr, nullptr, nullptr, f.div.Get());
        cl_->Dispatch(groups, groups, groups);
        // the pressure, from last frame's
        Transition(f.div.Get(), f.div_s, read);
        cl_->SetPipelineState(fluid_pres_.Get());
        for (uint32_t j = 0; j < fluid::kJacobi; j++) {
            const uint32_t pn = 1 - f.pcur;
            Transition(f.pres[f.pcur].Get(), f.pres_s[f.pcur], read);
            uav(f.pres[pn].Get(), f.pres_s[pn]);
            bind(f, nullptr, f.pres[f.pcur].Get(), f.div.Get(), nullptr, f.pres[pn].Get());
            cl_->Dispatch(groups, groups, groups);
            f.pcur = pn;
        }
        // velocity 1 less the pressure's gradient, back into velocity 0
        Transition(f.pres[f.pcur].Get(), f.pres_s[f.pcur], read);
        uav(f.vel[0].Get(), f.vel_s[0]);
        cl_->SetPipelineState(fluid_proj_.Get());
        bind(f, f.vel[1].Get(), f.pres[f.pcur].Get(), nullptr, f.vel[0].Get(), nullptr);
        cl_->Dispatch(groups, groups, groups);
        f.dcur = dn;
        // drawn: the box's faces, each pixel marching through it to the scene
        Transition(f.vel[0].Get(), f.vel_s[0], read);
        Transition(f.den[f.dcur].Get(), f.den_s[f.dcur], read);
        Transition(ds.res.Get(), ds.state, read);
        auto& pso = fluid_draw_[uint32_t(rt.fmt)];
        if (!pso) {
            uint64_t h;
            ID3DBlob* vs = Compile(fluid::kDrawHlsl, "vs", "vs_5_0", h);
            ID3DBlob* ps = Compile(fluid::kDrawHlsl, "ps", "ps_5_0", h);
            if (!vs || !ps) {
                fluid_failed_ = true;
                fluid_advect_.Reset();
                LOGW("fluid simulation: its drawing did not compile: off");
                return;
            }
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = fluid_root_.Get();
            d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
            d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
            auto& b = d.BlendState.RenderTarget[0];
            b.BlendEnable = TRUE;
            b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
            b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.RasterizerState.DepthClipEnable = FALSE;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 1;
            d.RTVFormats[0] = rt.fmt;
            d.SampleDesc.Count = 1;
            if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) return;
        }
        const uint32_t slot = AllocSrvSlots(3);
        ID3D12Resource* srv[3] = {f.vel[0].Get(), f.den[f.dcur].Get(), ds.res.Get()};
        for (int i = 0; i < 3; i++) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = i == 0 ? DXGI_FORMAT_R16G16B16A16_FLOAT : i == 1 ? DXGI_FORMAT_R16_FLOAT : kDepthRead;
            sv.ViewDimension = i == 2 ? D3D12_SRV_DIMENSION_TEXTURE2D : D3D12_SRV_DIMENSION_TEXTURE3D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (i == 2) sv.Texture2D.MipLevels = 1;
            else sv.Texture3D.MipLevels = 1;
            dev_->CreateShaderResourceView(srv[i], &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
        }
        Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rh = View(rt);
        cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
        SetFullViewport(rt.w, rt.h);
        cl_->SetGraphicsRootSignature(fluid_root_.Get());
        cl_->SetGraphicsRootConstantBufferView(0, cb.gpu);
        cl_->SetGraphicsRootDescriptorTable(1, Gpu(srv_heap_.Get(), slot, srv_inc_));
        cl_->SetPipelineState(pso.Get());
        cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl_->DrawInstanced(36, 1, 0, 0);
    }
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

ID3D12PipelineState* D3D12Backend::ModernWorldSim() {
    if (mp_sim_world_cs_) return mp_sim_world_cs_.Get();
    if (mp_world_failed_ || !dxc_ || !mp_cs_root_) return nullptr;
    mp_world_failed_ = true;
    uint64_t h;
    ID3DBlob* cs = Compile(ModernSource("#define WORLD 1\n", modern_particles::kSim), "cssim", "cs_6_5", h);
    if (!cs) {
        LOGW("modern particles: world collision's simulation did not compile: depth collision stands in");
        return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = mp_cs_root_.Get();
    cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (FAILED(dev_->CreateComputePipelineState(&cd, IID_PPV_ARGS(&mp_sim_world_cs_)))) {
        LOGW("modern particles: world collision's simulation failed: depth collision stands in");
        return nullptr;
    }
    mp_world_failed_ = false;
    LOGR("modern particles: world collision ready (the ray traced scene)");
    return mp_sim_world_cs_.Get();
}

ID3D12PipelineState* D3D12Backend::ModernPipeline(uint32_t kind, DXGI_FORMAT fmt) {
    auto& slot = mp_psos_[kind | uint32_t(fmt) << 8];
    if (slot) return slot.Get();
    if (mp_failed_) return nullptr;
    // 6, 7: the blended layer's temporal accumulation (psoitresolve, psoittemporal), into RGBA16F targets unblended
    // 8, 9, 10: the effects' motion (EffectsMotion: psquadmv, psgpumv, psspotmv) into the upscaler's, depth tested
    static const char* const kVs[11] = {"vsquad", "vsgpu", "vsfull", "vsquad", "vsgpu", "vsheat", "vsfull", "vsfull",
                                        "vsquad", "vsgpu", "vsspot"};
    static const char* const kPs[11] = {"psquad", "psgpu", "pscomposite", "psquad", "psgpu", "psheat", "psoitresolve",
                                        "psoittemporal", "psquadmv", "psgpumv", "psspotmv"};
    if (kind >= 11) return nullptr;
    const bool motion = kind >= 8;
    if (motion && mp_motion_failed_) return nullptr;
    const bool oit = kind < 2;
    const std::string src = ModernSource(oit ? "#define OIT 1\n" : "", modern_particles::kDraw);
    uint64_t hv, hp;
    ID3DBlob* vs = Compile(src, kVs[kind], "vs_5_0", hv);
    ID3DBlob* ps = vs ? Compile(src, kPs[kind], "ps_5_0", hp) : nullptr;
    if ((!vs || !ps) && motion) {
        LOGW("modern particles: %s did not compile: the effects keep the scene's motion", kPs[kind]);
        mp_motion_failed_ = true;
        return nullptr;
    }
    if (!vs || !ps) {
        LOGW("modern particles: %s did not compile: the game draws its own particles", kPs[kind]);
        mp_failed_ = true;
        mp_ready_ = false;
        return nullptr;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, fmt);
    d.pRootSignature = mp_root_.Get();
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.BlendEnable = TRUE;
    b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    if (oit) {
        // the colour weighted by its opacity and nearness summed, and the product of what shows through
        d.NumRenderTargets = 2;
        d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.RTVFormats[1] = DXGI_FORMAT_R16_FLOAT;
        d.BlendState.IndependentBlendEnable = TRUE;
        b.SrcBlend = b.DestBlend = b.SrcBlendAlpha = b.DestBlendAlpha = D3D12_BLEND_ONE;
        D3D12_RENDER_TARGET_BLEND_DESC& r = d.BlendState.RenderTarget[1];
        r = b;
        r.SrcBlend = r.SrcBlendAlpha = D3D12_BLEND_ZERO;
        r.DestBlend = D3D12_BLEND_INV_SRC_COLOR;
        r.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        r.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    } else if (motion) {
        // over the scene's motion by the effect's weight (the shader's alpha), where the effect is in front
        b.SrcBlend = D3D12_BLEND_SRC_ALPHA, b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        b.SrcBlendAlpha = D3D12_BLEND_ZERO, b.DestBlendAlpha = D3D12_BLEND_ONE;
        d.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
        d.DepthStencilState.DepthEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;  // reversed
        d.DSVFormat = kDepthFormat;
    } else if (kind >= 6) {
        b.BlendEnable = FALSE;
        d.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    } else if (kind == 3 || kind == 4) {
        // light added; the target keeps its alpha
        b.SrcBlend = b.DestBlend = D3D12_BLEND_ONE;
        b.SrcBlendAlpha = D3D12_BLEND_ZERO, b.DestBlendAlpha = D3D12_BLEND_ONE;
    } else {
        b.SrcBlend = D3D12_BLEND_SRC_ALPHA, b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        b.SrcBlendAlpha = D3D12_BLEND_ZERO, b.DestBlendAlpha = D3D12_BLEND_ONE;
    }
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &slot)) && motion) {
        LOGW("modern particles: the motion pipeline %u failed: the effects keep the scene's motion", kind);
        mp_motion_failed_ = true;
        return nullptr;
    }
    if (!slot) {
        LOGW("modern particles: pipeline %u failed: the game draws its own particles", kind);
        mp_failed_ = true;
        mp_ready_ = false;
        return nullptr;
    }
    return slot.Get();
}

// the GPU particles emitted and moved, then the captured game particles and the GPU ones drawn (blended ones through
// the order independent targets, light added), then the heat distortion and the fluid grids. stage 0: all of it
// after the upscale, beside the debris; stage 1: before the upscale, at the render size and jittered with the world
// (the simulation, the blended volumes, the haze, the fluid: the upscaler accumulates them, ReactiveBegin marks them);
// stage 2: after it, the light alone (sparks, tracers, flashes: sharp, at the output's size)
void D3D12Backend::ModernParticlesApply(int stage) {
    SpanScope span_{this, stage == 1 ? "modern particles (before the upscale)" : "modern particles"};
    const bool pre = stage != 2, post = stage != 1;
    // the frame's captures and sources: kept for stage 2 after stage 1, cleared once the frame's last stage has run
    struct Done {
        D3D12Backend* b;
        bool last;
        ~Done() {
            if (!last) return;
            b->mp_verts_.clear(), b->mp_batches_.clear(), b->mp_sources_.clear(), b->mp_heat_.clear();
            b->mp_found_bursts_.clear(), b->mp_casters_.clear(), b->tracer_trails_.clear();
        }
    } done_{this, post};
    const app::Settings& st = app::Get();
    float vp[16], inv[16], eye[3];
    Target* rt = nullptr;
    Target* ds = nullptr;
    // its targets, camera and first pipelines: stage 1 takes nothing of the frame unless it can draw (stage 0 then
    // does it all after the upscale)
    auto viable = [&]() {
        if (!app::ParticlesModern() || mp_failed_ || !WorldCamera(vp, inv, eye)) return false;
        const bool after_post = stage != 1 && post_frame_.have;
        rt = FindTarget(after_post ? post_frame_.rt : spray_frame_.rt, false);
        ds = FindTarget(after_post ? post_frame_.zs : spray_frame_.zs, true);
        if (!rt || !ds || !rt->res || !ds->res) return false;
        if (stage == 1 && (rt == up_swapped_ || up_frame_.applied)) return false;
        if (rt != up_swapped_ && (rt->w != ds->w || rt->h != ds->h)) return false;
        if (!ModernInit(0)) return false;
        // the passes every frame needs; captured draws are skipped only once these are made
        return ModernPipeline(0, DXGI_FORMAT_UNKNOWN) && ModernPipeline(2, rt->fmt) && ModernPipeline(3, rt->fmt);
    };
    std::vector<particles::Spawn> spawns;
    float dt = mp_dt_;
    auto take = [&]() {
        spawns = particles::TakeSpawns();
        rendered_.modern_replaced = mp_captured_;
        mp_captured_ = 0;
        SimTick();
        dt = 0;
        if (sim_reset_) {
            mp_kill_ = true;  // a new level: its clock began again
            if (efk_) efk_->Clear();
        } else if (mp_clock_ >= 0) {
            dt = sim_dt_;
        }
        mp_clock_ = 0;
        mp_dt_ = dt;
        MpGhosts(dt, sim_reset_);
    };
    if (stage == 1) {
        if (!viable()) return;
        take();
        mp_pre_frame_ = presents_;
    } else if (stage == 0) {
        take();
        if (!app::ParticlesModern() || mp_failed_) {
            mp_ready_ = false;
            return;
        }
        if (!viable()) return;
    } else if (!viable()) {
        return;
    }
    mp_ready_ = true;
    // before the upscale: drawn with the world's jitter, as the world was (else each puff shifted against the scene
    // by the jitter every frame, and the upscaler, finding nothing settle, smeared and shimmered them)
    if (stage == 1 && up_ratio_ > 0 && !up_frame_.applied) {
        float jvp[16], jinv[16];
        depth_precision::JitterProjection(vp, jitter_clip_[0], jitter_clip_[1], jvp);
        if (Invert4(jvp, jinv)) {
            std::memcpy(vp, jvp, sizeof(jvp));
            std::memcpy(inv, jinv, sizeof(jinv));
        }
    }
    const uint32_t qi = ParticleQuality();
    GpuTimer& timer = stage == 2 ? mp_post_timer_ : mp_timer_;
    timer.Begin(cl_.Get(), uint32_t(frame_));
    (stage == 2 ? mp_post_timed_ : mp_timed_) = true;
    if (stage == 0) mp_post_timed_ = false;
    TimerEnd time_particles{timer, cl_.Get()};
    // the GPU budget: over it, a step down (twice a second at most); well under it, a step back up
    if (pre) {
        const float budget = modern_particles::kGpuBudgetMs[qi];
        const float ms = (mp_timer_.Measured() ? mp_timer_.Ms() : 0.0f) + (efk_timer_.Measured() ? efk_timer_.Ms() : 0.0f) +
                         (mp_post_timed_ && mp_post_timer_.Measured() ? mp_post_timer_.Ms() : 0.0f);
        const uint32_t was = mp_degrade_;
        if (st.particle_budget != "adaptive") {
            mp_degrade_ = 0;
        } else if (anim_seconds_ - mp_degrade_at_ > 0.5) {
            mp_degrade_at_ = anim_seconds_;
            if (ms > budget && mp_degrade_ < modern_particles::kDegradeMax) mp_degrade_++;
            else if (ms < budget * 0.6f && mp_degrade_ > 0) mp_degrade_--;
        }
        if (mp_degrade_ != was && st.particle_diagnostics)
            LOGR("modern particles: %.2f ms of GPU time against a %.2f ms budget: step %u of %u", double(ms),
                 double(budget), mp_degrade_, modern_particles::kDegradeMax);
    }
    const bool gpu = st.gpu_particles && ModernInit(modern_particles::kCapacity[qi]) && ModernPipeline(1, DXGI_FORMAT_UNKNOWN) &&
                     ModernPipeline(4, rt->fmt);
    // the GPU particles alive (read back from kFrames ago) and the adaptive budget
    if (gpu && mp_readback_ && pre) {
        uint32_t* counts = nullptr;
        const uint32_t at = uint32_t(frame_ % kFrames);
        D3D12_RANGE r{at * 4, at * 4 + 4};
        if (SUCCEEDED(mp_readback_->Map(0, &r, reinterpret_cast<void**>(&counts)))) {
            mp_alive_ = std::min(counts[at], mp_capacity_);
            D3D12_RANGE none{0, 0};
            mp_readback_->Unmap(0, &none);
        }
        const float fill = float(mp_alive_) / float(std::max(mp_capacity_, 1u));
        if (st.particle_budget == "adaptive") {
            if (fill > 0.85f) mp_adapt_ = std::max(mp_adapt_ * 0.9f, 0.1f);
            else if (fill < 0.6f) mp_adapt_ = std::min(mp_adapt_ * 1.05f, 1.0f);
        } else {
            mp_adapt_ = 1;
        }
    }
    if (!gpu) mp_alive_ = 0;
    rendered_.modern_particles = mp_alive_;
    // the emitters: the game's particles born (the hooks), the explosions and fires, the captured fire and sparks
    const bool efk = efk_ && st.effekseer_effects;
    std::vector<modern_particles::Emitter> em;
    uint32_t total = 0;
    const float mult = modern_particles::kEmission[qi] * mp_adapt_ * float(std::min(st.debris_amount, 200u)) / 100.0f;
    const float far2 = float(st.particle_draw_distance) * float(st.particle_draw_distance) * 1.44f;
    uint32_t seed = uint32_t(presents_ * 2654435761u);
    auto emit = [&](const float pos[3], const float* vel, float size, particles::Family fam, float count, float heat) {
        if (!gpu || !pre || mp_kill_ || em.size() >= modern_particles::kMaxEmitters) return;
        float d2 = 0;
        for (int c = 0; c < 3; c++) d2 += (pos[c] - eye[c]) * (pos[c] - eye[c]);
        if (d2 > far2) return;
        // over the GPU budget: fewer far away, then fewer embers, debris and thrown sparks (never the game's own: a
        // spark or ember moving as the game's particle, heat below -0.5)
        if (mp_degrade_ >= modern_particles::kDegradeDistant && d2 > far2 * 0.16f) count *= 0.5f;
        // the weather (particle_environment): rain lays the dust and puts out embers, and thickens mist and spray
        if (st.particle_environment && rain_amount_ > 0.01f) {
            const float r = std::clamp(rain_amount_, 0.0f, 1.0f);
            if (fam == particles::Family::Dust) count *= 1.0f - 0.7f * r;
            else if (fam == particles::Family::Ember && heat > -0.5f) count *= 1.0f - 0.5f * r;
            else if (fam == particles::Family::Mist || fam == particles::Family::Water) count *= 1.0f + 0.5f * r;
        }
        if (mp_degrade_ >= modern_particles::kDegradeSecondary && heat > -0.5f &&
            (fam == particles::Family::Ember || fam == particles::Family::Debris || fam == particles::Family::Spark))
            count *= 0.5f;
        uint32_t c = uint32_t(count * mult + Rand01(seed++));
        c = std::min(c, mp_capacity_ / 2 - std::min(total, mp_capacity_ / 2));
        if (!c) return;
        modern_particles::Emitter e{};
        for (int k = 0; k < 3; k++) e.pos[k] = pos[k], e.vel[k] = vel ? vel[k] : 0.0f;
        e.size = size;
        e.family = uint32_t(fam);
        e.first = total;
        e.count = c;
        e.seed = Rand01(seed++) * 4096.0f;
        e.heat = heat;
        total += c;
        em.push_back(e);
    };
    // the tracers' smoke (tracer_smoke): small puffs left along each tracer's streak this frame, by its length (a
    // trail as long as it flies), none close to the camera (where the guns are: the trail starts a way out). The
    // wind carries them and its curl bends the line, as a burning tracer's smoke wavers behind it. Every tracer the
    // game draws, whoever fires it (the player, wingmen, enemies, boats' and the ground's guns): their emitters held
    // to a share of the frame's (a big dogfight's guns never take the explosions' and fires'), thinned evenly over
    // all of them (not the first drawn taking it all), and a far one's line kept about a pixel wide
    if (st.tracer_smoke && pre && !tracer_trails_.empty()) {
        const float amt = float(std::min(st.tracer_smoke_amount, 300u)) / 100.0f;
        const float width = float(std::clamp(st.tracer_smoke_width, 25u, 300u)) / 100.0f;
        auto want_of = [&](const TracerTrail& t, float dv[3], float& dist) {
            float m[3], len2 = 0, e2 = 0;
            for (int r = 0; r < 3; r++) {
                dv[r] = t.b[r] - t.a[r], m[r] = (t.a[r] + t.b[r]) * 0.5f;
                len2 += dv[r] * dv[r], e2 += (m[r] - eye[r]) * (m[r] - eye[r]);
            }
            const float len = std::sqrt(len2);
            dist = std::sqrt(e2);
            if (!(len > 0.05f && len < 400.0f) || e2 < 25.0f * 25.0f) return 0.0f;
            return std::clamp(len / 3.0f, 0.5f, 5.0f) * amt;
        };
        float total_want = 0;
        for (const TracerTrail& t : tracer_trails_) {
            float dv[3], dist;
            total_want += want_of(t, dv, dist);
        }
        const float share = float(modern_particles::kMaxEmitters) * 0.3f;
        const float thin = total_want > share ? share / total_want : 1.0f;
        for (const TracerTrail& t : tracer_trails_) {
            float dv[3], dist;
            const float want = want_of(t, dv, dist) * thin;
            if (!(want > 0)) continue;
            const uint32_t k = uint32_t(want) + (Rand01(seed++) < want - std::floor(want) ? 1u : 0u);
            const float size = 0.45f * width * std::clamp(std::sqrt(dist / 150.0f), 1.0f, 3.0f);
            for (uint32_t i = 0; i < k; i++) {
                const float f = Rand01(seed++);
                const float at[3] = {t.a[0] + dv[0] * f, t.a[1] + dv[1] * f, t.a[2] + dv[2] * f};
                emit(at, nullptr, size, particles::Family::Smoke, 1.0f, 2.0f);
            }
        }
    }
    // the cloud wisps' rate (cloud_wisps): wisps each of the game's cloud puffs throws off. The setting's multiplier
    // and, dynamic, the plane's speed (the camera's, which follows it) and boost, and the air it flies in: few when
    // slow in clear air, many when fast or boosting, most inside a cloud, terrain mist or smoke. Eased, so they thicken
    // as it enters and thin out after it leaves
    float wisp_rate = 0;
    if (st.cloud_wisps && pre) {
        auto smooth = [](float a, float b, float x) {
            const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
            return t * t * (3 - 2 * t);
        };
        float speed_f = 1, env_f = 1;
        if (st.cloud_wisp_dynamic) {
            const float sp = std::sqrt(mp_camv_[0] * mp_camv_[0] + mp_camv_[1] * mp_camv_[1] + mp_camv_[2] * mp_camv_[2]);
            const float boost = boost_blur_frame_ != ~0ull && boost_blur_frame_ + 2 >= frame_ ? boost_env_ : 0.0f;
            const float dt = std::clamp(mp_dt_, 0.0f, 0.1f);
            wisp_speed_ += (smooth(20.0f, 110.0f, sp) + 0.8f * boost - wisp_speed_) * (1 - std::exp(-dt / 0.6f));
            float in = 0;
            if (sky_on_ && sky_ && sky_->Ready()) {
                const CloudConstants cc = SkyClouds();
                in = std::max(in, smooth(0.08f, 0.40f, sky_->DensityAt(eye, cc)));
                in = std::max(in, smooth(0.15f, 0.65f, MistAt(eye, cc)));
            }
            for (size_t k = 0; k + 3 < vapour_smoke_pts_.size(); k += 4) {
                const float* s = vapour_smoke_pts_.data() + k;
                const float o[3] = {s[0] - eye[0], s[1] - eye[1], s[2] - eye[2]};
                const float r = s[3];
                const float d2 = o[0] * o[0] + o[1] * o[1] + o[2] * o[2];
                if (r > 0 && d2 < r * r) in = std::max(in, 0.8f * (1 - smooth(0.25f, 0.9f, std::sqrt(d2) / r)));
            }
            wisp_env_ += (in - wisp_env_) * (1 - std::exp(-dt / (in > wisp_env_ ? 0.3f : 1.2f)));
            speed_f = 0.15f + 1.1f * wisp_speed_;  // slow: a few; full speed: as the game strews them; boosting: more
            env_f = 0.5f + 3.0f * wisp_env_;       // clear air: half; deep in a cloud, mist or smoke: three and a half
        }
        wisp_rate = std::min(float(std::min(st.cloud_wisp_amount, 400u)) / 100.0f * speed_f * env_f, 8.0f);
    }
    for (const particles::Spawn& sp : spawns) {  // (none in stage 2: taken by stage 1)
        using particles::Family;
        Family f = sp.family;
        // a trail ribbon's (a rocket's smoke and flame): the game's own trail, nothing thrown off it
        if (_strnicmp(sp.texture, "extrusion", 9) == 0) continue;
        // born on a flying aircraft (its guns firing): the game's own gunfire, nothing added (no effect left standing
        // where the plane was)
        if (CarrierVelocity(sp.pos)) continue;
        // at the open sea's surface sparks, dust and blasts are spray, before any effect file: the explosion's (a
        // fireball, its flash and burning fragments) had played on the water, a cream white blob in the spray
        if ((f == Family::Spark || f == Family::Electric || f == Family::Ember || f == Family::Glow || f == Family::Dust ||
             f == Family::Debris || f == Family::Explosion || f == Family::Tracer) && OnSea(sp.pos)) {
            const float at[3] = {sp.pos[0], 0.0f, sp.pos[2]};
            emit(at, nullptr, f == Family::Explosion ? 2.5f : 0.8f, Family::Water, f == Family::Explosion ? 14.0f : 2.0f, 0.0f);
            continue;
        }
        // an effect file plays where it is spawned: for a particle born nearly still alone (a gun's flame, a rocket's,
        // flying off fast stays the game's own particle)
        const float speed2 = sp.vel[0] * sp.vel[0] + sp.vel[1] * sp.vel[1] + sp.vel[2] * sp.vel[2];
        if (efk && efk_->Has(uint8_t(f)) && speed2 < 8.0f * 8.0f) {
            // (a shock ring born on the open sea: the sea's, at its surface)
            if (f == Family::Shockwave && OnSea(sp.pos)) {
                const float at[3] = {sp.pos[0], 0.3f, sp.pos[2]};
                efk_->Spawn(uint8_t(f), at, 2.0f, effekseer::Layer::kOnWater);
            } else {
                efk_->Spawn(uint8_t(f), sp.pos, 2.0f);
            }
            continue;
        }
        // what each game particle born throws off
        float count = 1, size = 1, heat = 0;
        switch (f) {
            case Family::Explosion: count = 3, size = 2, heat = 1; break;
            case Family::Fire: count = 1, size = 1.5f, heat = 1; break;
            case Family::Spark: case Family::Electric: f = Family::Spark, count = 2, size = 0.5f; break;
            case Family::Ember: case Family::Glow: f = Family::Ember, count = 1, size = 0.5f, heat = 1; break;
            case Family::Water: count = 2; break;
            case Family::Debris: f = Family::Dust; break;
            case Family::Smoke: case Family::Dust: break;
            // the game's cloud puffs strewn round the plane (cloudpuff*.tga): a cloud wisp each (cloud_wisps), marked
            // (heat 1, which mist takes for nothing else) for vsgpu and psgpu to draw as a streak
            case Family::Mist: {
                // as many as the rate says (a fraction: now and then), the extras strewn round the game's puff
                const float want = wisp_rate;
                const uint32_t nw = uint32_t(want) + (Rand01(seed++) < want - std::floor(want) ? 1u : 0u);
                for (uint32_t k = 0; k < nw; k++) {
                    float at[3];
                    for (int r = 0; r < 3; r++) at[r] = sp.pos[r] + (k ? (Rand01(seed++) * 2 - 1) * 14.0f : 0.0f);
                    emit(at, sp.vel, size, Family::Mist, 1.0f, 1.0f);
                }
                continue;
            }
            // a tracer is the shot itself: no sparks thrown off it
            case Family::Tracer: continue;
            default: continue;
        }
        // a spark or ember of the game's own particle moves only as that particle does (heat -1, -2 hot: Born)
        if (f == Family::Spark || f == Family::Ember) heat = heat > 0.5f ? -2.0f : -1.0f;
        emit(sp.pos, sp.vel, size, f, count, heat);
    }
    // (once a frame: before the upscale when in two stages)
    if (pre)
    // the explosions: those the game told of this frame (each explosion emitter's first births, their spread its size),
    // then those found from the effect lights; one burst each, sparks and embers flying out (the told one's smoke is
    // the game's own particles'; a found one's is added)
    {
        using particles::Family;
        struct Told {
            float lo[3], hi[3];
        };
        std::unordered_map<uint32_t, Told> told;
        for (const particles::Spawn& sp : spawns) {
            // (on a craft in flight: its guns' flashes, not a burst left in the air behind it)
            if (sp.family != Family::Explosion || CarrierVelocity(sp.pos)) continue;
            auto seen = mp_seen_emitters_.find(sp.generation);
            if (seen != mp_seen_emitters_.end() && seen->second != presents_) continue;
            mp_seen_emitters_[sp.generation] = presents_;
            auto [it, fresh] = told.try_emplace(sp.generation);
            for (int c = 0; c < 3; c++) {
                it->second.lo[c] = fresh ? sp.pos[c] : std::min(it->second.lo[c], sp.pos[c]);
                it->second.hi[c] = fresh ? sp.pos[c] : std::max(it->second.hi[c], sp.pos[c]);
            }
        }
        if (mp_seen_emitters_.size() > 4096) mp_seen_emitters_.clear();
        std::erase_if(mp_recent_bursts_, [&](const MpBurst& b) { return anim_seconds_ - b.at > 1.0; });
        auto burst = [&](const float pos[3], float size, bool smoke) {
            for (const MpBurst& r : mp_recent_bursts_) {
                float d2 = 0;
                for (int c = 0; c < 3; c++) d2 += (pos[c] - r.pos[c]) * (pos[c] - r.pos[c]);
                const float reach = std::max({size, r.size, 12.0f}) * 1.5f;
                if (d2 < reach * reach) return;
            }
            mp_recent_bursts_.push_back({{pos[0], pos[1], pos[2]}, size, anim_seconds_});
            if (OnSea(pos)) return;  // into the sea: its splash is the water hits'
            if (smoke) {
                if (efk && efk_->Has(uint8_t(Family::Explosion))) efk_->Spawn(uint8_t(Family::Explosion), pos, size * 2);
                else emit(pos, nullptr, size, Family::Explosion, std::clamp(size * 1.2f, 18.0f, 60.0f), 1.0f);
            }
            emit(pos, nullptr, 0.6f, Family::Spark, std::clamp(size * 1.5f, 12.0f, 80.0f), 1.0f);
            emit(pos, nullptr, 0.5f, Family::Ember, std::clamp(size, 8.0f, 40.0f), 1.0f);
        };
        for (const auto& [generation, t] : told) {
            float mid[3], extent = 0;
            for (int c = 0; c < 3; c++) {
                mid[c] = (t.lo[c] + t.hi[c]) * 0.5f;
                extent = std::max(extent, t.hi[c] - t.lo[c]);
            }
            burst(mid, std::clamp(extent * 2.0f, 6.0f, 60.0f), false);
        }
        for (const MpBurst& b : mp_found_bursts_) burst(b.pos, b.size, true);
    }
    for (const MpSource& src : mp_sources_) {
        if (!pre) break;  // emitted by stage 1
        const particles::Family f = particles::Family(src.family);
        // (an effect file plays where it is spawned: never for a source on a craft in flight, a burning plane, nor an
        // explosion on the open sea, whose splash is the water hits')
        if (f == particles::Family::Explosion && OnSea(src.pos)) continue;
        if (efk && efk_->Has(uint8_t(f)) && !CarrierVelocity(src.pos)) {
            efk_->Spawn(uint8_t(f), src.pos, src.size * 2);
            continue;
        }
        emit(src.pos, src.vel, src.size, f, src.count, src.heat);
    }
    // rain (particle_environment): drops falling round the camera while the level rains, drifting with the wind and
    // ending where they land (particle_collision; the sea takes them)
    if (st.particle_environment && rain_amount_ > 0.02f && !mp_kill_) {
        WindTick();
        const float gusty = wind_.Speed() * (1.0f + wind_.GustNow(std::fmod(anim_seconds_, 6283.185307179586))) * 1.5f;
        const float fall[3] = {wind_.Dir()[0] * gusty * 0.6f, -9.5f, wind_.Dir()[1] * gusty * 0.6f};
        const float at[3] = {eye[0] - fall[0] * 1.5f, eye[1], eye[2] - fall[2] * 1.5f};  // upwind: they drift over
        emit(at, fall, 40.0f, particles::Family::Rain, std::clamp(rain_amount_, 0.0f, 1.0f) * 1800.0f * mp_dt_, 0.0f);
    }
    // the engines' exhaust: the air just behind each nearby aircraft in flight shimmers (heat_distortion)
    if (st.heat_distortion && pre) {
        TrackCrafts();
        for (size_t i = 0; i < craft_snapshot_count_ && i < craft_snapshot_.size(); i++) {
            const Craft& cr = craft_snapshot_[i];
            if (!cr.axes_ok || cr.size < 2 || cr.size > 60 || mp_heat_.size() >= modern_particles::kMaxHeat) continue;
            auto it = mp_crafts_.find(cr.id);
            if (it == mp_crafts_.end() || !it->second.moving) continue;
            const float* v = it->second.vel;
            if (v[0] * v[0] + v[1] * v[1] + v[2] * v[2] < 20.0f * 20.0f) continue;  // flying, not a ship or a hulk
            modern_particles::Emitter h{};
            float d2 = 0;
            for (int c = 0; c < 3; c++) {
                h.pos[c] = cr.pos[c] - cr.axes[0][c] * cr.size * 0.3f;
                d2 += (h.pos[c] - eye[c]) * (h.pos[c] - eye[c]);
            }
            if (d2 > 150.0f * 150.0f) continue;  // too far for a shimmer this faint to be seen
            h.size = std::clamp(cr.size * 0.18f, 0.4f, 4.0f);
            h.family = uint32_t(particles::Family::Fire);
            h.seed = Rand01(cr.id * 2654435761u);
            h.heat = 0.18f;
            mp_heat_.push_back(h);
        }
    }
    total = std::min(total, mp_capacity_);
    // the constants: at the output's size for the additive pass, the composite and the heat; at the order independent
    // targets' for the blended pass
    WindTick();
    const uint32_t rows = modern_particles::kHeadRows + kWakeRows;
    const uint32_t stride = (rows * 16 + 255) & ~255u;  // the second copy 256 byte aligned
    Alloc cb = Upload(stride * 2, 256);
    float* p = reinterpret_cast<float*>(cb.cpu);
    std::memset(p, 0, rows * 16);
    std::memcpy(p, vp, sizeof(vp));
    std::memcpy(p + 16, inv, sizeof(inv));
    p[32] = eye[0], p[33] = eye[1], p[34] = eye[2], p[35] = float(std::fmod(anim_seconds_, 1000.0));
    p[36] = float(rt->w), p[37] = float(rt->h), p[38] = 1.0f / float(rt->w), p[39] = 1.0f / float(rt->h);
    p[40] = float(ds->w) / float(rt->w), p[41] = float(ds->h) / float(rt->h), p[42] = float(ds->w), p[43] = float(ds->h);
    const float* sd = spray_frame_.sun;
    const float len = std::sqrt(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
    for (int c = 0; c < 3; c++) {
        p[44 + c] = len > 1e-6f ? sd[c] / len : (c == 1 ? 1.0f : 0.0f);
        p[48 + c] = std::pow(std::clamp(spray_frame_.sun_col[c], 0.0f, 1.0f), 2.2f);
        p[52 + c] = std::pow(std::clamp(spray_frame_.ambient[c], 0.0f, 1.0f), 2.2f);
    }
    p[47] = st.particle_lighting ? 1.0f : 0.0f;
    p[51] = float(std::min(st.particle_shadows, 4u));
    p[55] = fog_end_ > 0 ? fog_end_ * float(st.draw_distance) / 100.0f : 0.0f;
    const float gusty = wind_.Speed() * (1.0f + wind_.GustNow(std::fmod(anim_seconds_, 6283.185307179586))) * 1.5f;
    p[56] = wind_.Dir()[0] * gusty, p[57] = 0, p[58] = wind_.Dir()[1] * gusty;
    const bool wakes = st.particle_turbulence && st.effect_wake && wake_frame_ == presents_ + 1 && wake_camera_ok_;
    p[59] = wakes ? 1.0f : 0.0f;
    // a level's first frame or a new budget: everything in the ring aged out, nothing new
    p[60] = mp_kill_ ? 1e6f : dt, p[61] = float(mp_capacity_), p[62] = float(mp_head_), p[63] = float(mp_kill_ ? 0 : total);
    // collision: 0 off, 1 depth, 2 world, 3 hybrid; world and hybrid need the ray traced scene this frame and the
    // simulation that reads it, depth stands in without them
    RtShadows::Scene mp_scene{};
    const bool want_world = st.particle_collision == "world" || st.particle_collision == "hybrid";
    const bool world = want_world && dxc_ && rts_ && RtScene() && rts_frame_.applied && rts_->Built(mp_scene) &&
                       mp_scene.tlas && ModernWorldSim();
    p[64] = st.particle_collision == "off" ? 0.0f
            : world                       ? (st.particle_collision == "world" ? 2.0f : 3.0f)
                                          : 1.0f;
    // over the GPU budget: half the volume steps (at least one where there were any)
    const uint32_t step_div = mp_degrade_ >= modern_particles::kDegradeSteps ? 2u : 1u;
    const uint32_t smoke_steps = modern_particles::kSteps[std::min(st.volumetric_smoke, 4u)];
    const uint32_t fire_steps = modern_particles::kSteps[std::min(st.volumetric_explosions, 4u)];
    p[65] = float(smoke_steps ? std::max(smoke_steps / step_div, 1u) : 0u);
    p[66] = float(fire_steps ? std::max(fire_steps / step_div, 1u) : 0u);
    p[67] = st.particle_environment ? 1.0f : 0.0f;
    float right[3], up[3], fwd[3];
    CameraBasis(inv, eye, right, up, fwd);
    for (int c = 0; c < 3; c++) p[68 + c] = right[c], p[72 + c] = up[c];
    p[71] = st.soft_particles ? std::clamp(float(st.soft_particle_depth) / 100.0f, 0.25f, 4.0f) : 1e-3f;
    // half a pixel's angle: one pixel up from the screen's middle (2/h in clip space), halved
    {
        auto at = [&](float y, float out[3]) {
            float h[4] = {0, y, 0.5f, 1}, q[4];
            for (int r = 0; r < 4; r++) q[r] = inv[r * 4] * h[0] + inv[r * 4 + 1] * h[1] + inv[r * 4 + 2] * h[2] + inv[r * 4 + 3];
            for (int r = 0; r < 3; r++) out[r] = q[r] / q[3];
        };
        float a0[3], a1[3], span = 0, depth = 0;
        at(0, a0), at(2.0f / float(rt->h), a1);
        for (int c = 0; c < 3; c++) span += (a1[c] - a0[c]) * (a1[c] - a0[c]), depth += (a0[c] - eye[c]) * (a0[c] - eye[c]);
        p[75] = depth > 1e-8f ? std::sqrt(span / depth) * 0.5f : 0.0f;
    }
    p[76] = float(em.size()), p[77] = st.heat_distortion ? 1.0f : 0.0f, p[78] = float(std::min<size_t>(grass_blasts_.size(), 8));
    p[80] = float(st.particle_draw_distance);
    p[81] = water_drawn_ || kernel::g_level_sea.load() ? 1.0f : 0.0f;  // lim.y: the open sea at height 0
    // lim.z: past it smoke and fire are drawn flat, not marched (over the GPU budget: past 35% of the draw distance)
    p[82] = mp_degrade_ >= modern_particles::kDegradeFlat ? float(st.particle_draw_distance) * 0.35f : 1e9f;
    // lim.w: the volumes' march offset turns with the frame (particle_temporal: the noise is accumulated over frames,
    // by the upscaler before it, by the blended layer's own history after it); 0 the fixed offset
    p[83] = st.particle_temporal ? float(presents_ % 64u + 1u) : 0.0f;
    // the lights: the hot sources glowing on the smoke near them, the 8 that light the most of it as seen (by their
    // heat and reach over their distance: a rocket's motor by the camera before a far fire), not the frame's first 8
    uint32_t lit[8];
    size_t nlit = 0;
    {
        float score[8];
        for (uint32_t i = 0; i < uint32_t(mp_heat_.size()); i++) {
            const modern_particles::Emitter& h = mp_heat_[i];
            float d2 = 0;
            for (int r = 0; r < 3; r++) d2 += (h.pos[r] - eye[r]) * (h.pos[r] - eye[r]);
            const float sc = h.heat * h.size * h.size / std::max(d2, 1.0f);
            size_t at = nlit;
            while (at > 0 && score[at - 1] < sc) at--;
            if (at >= 8) continue;
            for (size_t j = std::min<size_t>(nlit, 7); j > at; j--) score[j] = score[j - 1], lit[j] = lit[j - 1];
            score[at] = sc, lit[at] = i;
            nlit = std::min<size_t>(nlit + 1, 8);
        }
    }
    for (size_t i = 0; i < nlit; i++) {
        const modern_particles::Emitter& h = mp_heat_[lit[i]];
        float* l = p + 84 + i * 8;
        // a fire's glow on the smoke round it, warm and within a few of its sizes (out to 6 sizes at twice the light,
        // it had lit an explosion's whole cloud a flat bright white while its sprites lasted)
        l[0] = h.pos[0], l[1] = h.pos[1], l[2] = h.pos[2], l[3] = h.size * 3;
        l[4] = 1.1f * h.heat, l[5] = 0.5f * h.heat, l[6] = 0.14f * h.heat;
    }
    const double now = anim_seconds_;
    for (size_t i = 0; i < std::min<size_t>(grass_blasts_.size(), 8); i++) {
        const GrassBlast& gb = grass_blasts_[i];
        float* q = p + 148 + i * 8;
        q[0] = gb.pos[0], q[1] = gb.pos[1], q[2] = gb.pos[2], q[3] = gb.size;
        q[4] = float(now - gb.birth);
    }
    // camv: the camera's velocity, from its moves over the shown frames' time (none across a cut); once a frame
    bool cam_cut = false;
    if (!pre) {
        for (int c = 0; c < 3; c++) p[212 + c] = mp_camv_[c];
    } else {
        float v[3] = {};
        if (mp_eye_have_ && anim_dt_ > 1e-4)
            for (int c = 0; c < 3; c++) v[c] = float((eye[c] - mp_eye_prev_[c]) / anim_dt_);
        const bool cut = !mp_eye_have_ || v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > 1500.0f * 1500.0f;
        cam_cut = cut;
        for (int c = 0; c < 3; c++) {
            mp_camv_[c] = cut ? 0.0f : mp_camv_[c] + (v[c] - mp_camv_[c]) * 0.5f;
            mp_eye_prev_[c] = eye[c];
            p[212 + c] = mp_camv_[c];
        }
        mp_eye_have_ = true;
    }
    // pvp: last frame's camera, for the blended layer's history (temporal, stage 0)
    std::memcpy(p + 216, mp_prev_vp_, sizeof(mp_prev_vp_));
    // wisp: the cloud wisps' streak length and width (0 length: round puffs)
    p[232] = float(std::min(st.cloud_wisp_streaks, 300u)) / 100.0f;
    p[233] = float(std::clamp(st.cloud_wisp_width, 25u, 200u)) / 100.0f;
    if (wakes) std::memcpy(p + modern_particles::kHeadRows * 4, wake_c_, sizeof(wake_c_));
    // the blended pass' copy: its target's size, the pass
    // the blended particles' resolution (over the GPU budget: 3/4 of it)
    const float oit_scale = modern_particles::kOitScale[qi] * (mp_degrade_ >= modern_particles::kDegradeRes ? 0.75f : 1.0f);
    const uint32_t ow = std::max(1u, uint32_t(float(rt->w) * oit_scale));
    const uint32_t oh = std::max(1u, uint32_t(float(rt->h) * oit_scale));
    float* p2 = p + stride / 4;
    std::memcpy(p2, p, rows * 16);
    p2[36] = float(ow), p2[37] = float(oh), p2[38] = 1.0f / float(ow), p2[39] = 1.0f / float(oh);
    p2[40] = float(ds->w) / float(ow), p2[41] = float(ds->h) / float(oh);
    p2[79] = 1;
    const D3D12_GPU_VIRTUAL_ADDRESS cb_out = cb.gpu, cb_oit = cb.gpu + stride;
    // the views (each written once, before any draw reads it): the depth, two a captured batch, two null ones for the
    // GPU particles' passes, the order independent targets, the heat's copy and a null one
    const uint32_t nb = uint32_t(mp_batches_.size());
    // (and four for the blended layer's history: this frame resolved with the last, the history with this frame)
    const uint32_t slot = AllocSrvSlots(1 + 2 * nb + 10);
    const uint32_t s_null = 1 + 2 * nb, s_oit = s_null + 2, s_heat = s_oit + 2, s_hist = s_heat + 2, s_comp = s_hist + 2;
    auto srv = [&](uint32_t at, ID3D12Resource* r, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = fmt;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(r, &sv, Cpu(srv_heap_.Get(), slot + at, srv_inc_));
    };
    srv(0, ds->res.Get(), DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS);
    for (uint32_t i = 0; i < nb; i++) {
        dev_->CreateShaderResourceView(mp_batches_[i].tex.Get(), &mp_batches_[i].sv, Cpu(srv_heap_.Get(), slot + 1 + 2 * i, srv_inc_));
        srv(2 + 2 * i, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    }
    srv(s_null, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    srv(s_null + 1, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Transition(ds->res.Get(), ds->state, read);
    // the simulation: the counts reset, the new particles written over the ring's oldest, all moved and listed
    if (gpu && pre) {
        Alloc reset = Upload(64, 256);
        uint32_t* a = reinterpret_cast<uint32_t*>(reset.cpu);
        std::memset(a, 0, 64);
        a[0] = a[4] = 6;  // two draws of six vertices an instance (the instances counted)
        Transition(mp_args_.Get(), mp_args_state_, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyBufferRegion(mp_args_.Get(), 0, reset.res, reset.off, 64);
        Transition(mp_args_.Get(), mp_args_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(mp_parts_.Get(), mp_parts_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(mp_lists_.Get(), mp_lists_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Alloc emitters = Upload(std::max<size_t>(em.size(), 1) * sizeof(modern_particles::Emitter), 256);
        if (!em.empty()) std::memcpy(emitters.cpu, em.data(), em.size() * sizeof(modern_particles::Emitter));
        cl_->SetComputeRootSignature(mp_cs_root_.Get());
        cl_->SetComputeRootConstantBufferView(0, cb_out);
        cl_->SetComputeRootUnorderedAccessView(1, mp_parts_->GetGPUVirtualAddress());
        cl_->SetComputeRootUnorderedAccessView(2, mp_lists_->GetGPUVirtualAddress());
        cl_->SetComputeRootUnorderedAccessView(3, mp_args_->GetGPUVirtualAddress());
        cl_->SetComputeRootShaderResourceView(4, emitters.gpu);
        cl_->SetComputeRootDescriptorTable(5, Gpu(srv_heap_.Get(), slot, srv_inc_));
        if (total && !mp_kill_) {
            cl_->SetPipelineState(mp_emit_cs_.Get());
            cl_->Dispatch((total + 63) / 64, 1, 1);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = mp_parts_.Get();
            cl_->ResourceBarrier(1, &b);
            mp_head_ = (mp_head_ + total) % mp_capacity_;
        }
        if (world) cl_->SetComputeRootShaderResourceView(6, mp_scene.tlas);
        cl_->SetPipelineState(world ? mp_sim_world_cs_.Get() : mp_sim_cs_.Get());
        cl_->Dispatch((mp_capacity_ + 63) / 64, 1, 1);
        Transition(mp_args_.Get(), mp_args_state_, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl_->CopyBufferRegion(mp_readback_.Get(), uint32_t(frame_ % kFrames) * 4, mp_args_.Get(), 32, 4);
        Transition(mp_parts_.Get(), mp_parts_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(mp_lists_.Get(), mp_lists_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        mp_kill_ = false;
    }
    // smoke's shadow on the world: the smoke over each fire and explosion too, then the pass
    for (const modern_particles::Emitter& h : mp_heat_) {
        if (!pre) break;
        if (h.heat < 0.6f || mp_casters_.size() >= 64) continue;  // not a rocket's or an engine's
        mp_casters_.push_back({{h.pos[0], h.pos[1] + h.size * 2.5f, h.pos[2]}, std::clamp(h.size * 2.0f, 2.0f, 80.0f), 0.6f});
    }
    // (smoke casts no shadow on the world: ModernSmokeShadows is not run. Its round shadows read as dark blots on the
    // sea and ground under every explosion's smoke and spray)
    // before the upscale: the frame as it was before the effects drawn ahead of it, for the reactive mask
    if (stage == 1) ReactiveBegin(*rt);
    // the draws' common bindings: the buffers each pass may read (an unused one bound to something valid)
    Alloc quads = Upload(std::max<size_t>(mp_verts_.size(), 1) * sizeof(modern_particles::QuadVertex), 256);
    if (!mp_verts_.empty()) std::memcpy(quads.cpu, mp_verts_.data(), mp_verts_.size() * sizeof(modern_particles::QuadVertex));
    Alloc heats = Upload(std::max<size_t>(mp_heat_.size(), 1) * sizeof(modern_particles::Emitter), 256);
    if (!mp_heat_.empty()) std::memcpy(heats.cpu, mp_heat_.data(), mp_heat_.size() * sizeof(modern_particles::Emitter));
    const D3D12_GPU_VIRTUAL_ADDRESS parts = gpu ? mp_parts_->GetGPUVirtualAddress() : quads.gpu;
    const D3D12_GPU_VIRTUAL_ADDRESS lists = gpu ? mp_lists_->GetGPUVirtualAddress() : quads.gpu;
    cl_->SetGraphicsRootSignature(mp_root_.Get());
    cl_->SetGraphicsRootShaderResourceView(1, parts);
    cl_->SetGraphicsRootShaderResourceView(2, lists);
    cl_->SetGraphicsRootShaderResourceView(3, quads.gpu);
    cl_->SetGraphicsRootShaderResourceView(4, heats.gpu);
    cl_->SetGraphicsRootDescriptorTable(5, Gpu(srv_heap_.Get(), slot, srv_inc_));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // before the upscale: what the effects' motion pass draws again (EffectsMotion, in Upscale)
    if (stage == 1) {
        mp_motion_.frame = presents_;
        mp_motion_.cb.assign(p, p + rows * 4);
        mp_motion_.quads = quads.gpu, mp_motion_.parts = parts, mp_motion_.lists = lists;
        mp_motion_.gpu = gpu;
        mp_motion_.w = rt->w, mp_motion_.h = rt->h;
    }
    bool blended = gpu && pre;
    for (const MpBatch& b : mp_batches_) blended = blended || (pre && b.oit);
    // 1 the blended ones into the order independent targets, then over the frame
    if (blended) {
        if (!mp_acc_ || mp_oit_w_ != ow || mp_oit_h_ != oh) {
            for (ComPtr<ID3D12Resource>* r : {std::addressof(mp_acc_), std::addressof(mp_rev_)})
                if (*r) CurrentFrame().garbage.push_back(std::move(*r));
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            // the sums in 32 bit floats: half floats overflowed under close thick smoke and lost thin smoke's colour,
            // either turning the smoke black
            D3D12_RESOURCE_DESC ad = Texture2DDesc(DXGI_FORMAT_R32G32B32A32_FLOAT, ow, oh);
            D3D12_RESOURCE_DESC rd = Texture2DDesc(DXGI_FORMAT_R16_FLOAT, ow, oh);
            ad.Flags = rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_CLEAR_VALUE ca{DXGI_FORMAT_R32G32B32A32_FLOAT, {0, 0, 0, 0}};
            D3D12_CLEAR_VALUE cr{DXGI_FORMAT_R16_FLOAT, {1, 1, 1, 1}};
            mp_acc_state_ = mp_rev_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &ad, mp_acc_state_, &ca, IID_PPV_ARGS(&mp_acc_))) ||
                FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, mp_rev_state_, &cr, IID_PPV_ARGS(&mp_rev_)))) {
                mp_acc_.Reset(), mp_rev_.Reset();
                mp_oit_w_ = mp_oit_h_ = 0;
            } else {
                mp_oit_w_ = ow, mp_oit_h_ = oh;
                dev_->CreateRenderTargetView(mp_acc_.Get(), nullptr, Cpu(rtv_heap_.Get(), kMpAccRtv, rtv_inc_));
                dev_->CreateRenderTargetView(mp_rev_.Get(), nullptr, Cpu(rtv_heap_.Get(), kMpRevRtv, rtv_inc_));
            }
        }
        if (mp_acc_) {
            Transition(mp_acc_.Get(), mp_acc_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Transition(mp_rev_.Get(), mp_rev_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_CPU_DESCRIPTOR_HANDLE rh[2] = {Cpu(rtv_heap_.Get(), kMpAccRtv, rtv_inc_), Cpu(rtv_heap_.Get(), kMpRevRtv, rtv_inc_)};
            const float zero[4] = {0, 0, 0, 0}, one[4] = {1, 1, 1, 1};
            cl_->ClearRenderTargetView(rh[0], zero, 0, nullptr);
            cl_->ClearRenderTargetView(rh[1], one, 0, nullptr);
            cl_->OMSetRenderTargets(2, rh, FALSE, nullptr);
            SetFullViewport(ow, oh);
            cl_->SetGraphicsRootConstantBufferView(0, cb_oit);
            cl_->SetPipelineState(ModernPipeline(0, DXGI_FORMAT_UNKNOWN));
            for (uint32_t i = 0; i < nb; i++) {
                if (!mp_batches_[i].oit) continue;
                cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + 1 + 2 * i, srv_inc_));
                cl_->DrawInstanced(mp_batches_[i].count, 1, mp_batches_[i].first, 0);
            }
            if (gpu) {
                cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + s_null, srv_inc_));
                cl_->SetPipelineState(ModernPipeline(1, DXGI_FORMAT_UNKNOWN));
                cl_->ExecuteIndirect(mp_draw_sig_.Get(), 1, mp_args_.Get(), 16, nullptr, 0);
            }
            Transition(mp_acc_.Get(), mp_acc_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Transition(mp_rev_.Get(), mp_rev_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            srv(s_oit, mp_acc_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
            srv(s_oit + 1, mp_rev_.Get(), DXGI_FORMAT_R16_FLOAT);
            // after the upscale (stage 0, particle_temporal): the layer's noise accumulated here, as the upscaler does
            // before it. This frame resolved (premultiplied), then blended with the history where this pixel's scene
            // was last frame, clamped to this frame's neighbours (no trails), then composited from the history
            constexpr DXGI_FORMAT kHistFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
            bool temporal = stage == 0 && st.particle_temporal && ModernPipeline(6, kHistFmt) && ModernPipeline(7, kHistFmt);
            if (temporal && (!mp_cur_ || mp_hist_w_ != ow || mp_hist_h_ != oh)) {
                for (ComPtr<ID3D12Resource>* r : {std::addressof(mp_cur_), std::addressof(mp_hist_[0]), std::addressof(mp_hist_[1])})
                    if (*r) CurrentFrame().garbage.push_back(std::move(*r));
                D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                D3D12_RESOURCE_DESC hd = Texture2DDesc(kHistFmt, ow, oh);
                hd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                D3D12_CLEAR_VALUE cv{kHistFmt, {0, 0, 0, 0}};
                mp_cur_state_ = mp_hist_state_[0] = mp_hist_state_[1] = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bool made = true;
                ComPtr<ID3D12Resource>* made_list[3] = {std::addressof(mp_cur_), std::addressof(mp_hist_[0]), std::addressof(mp_hist_[1])};
                for (int i = 0; i < 3 && made; i++)
                    made = SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &hd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                                   &cv, IID_PPV_ARGS(made_list[i]->ReleaseAndGetAddressOf())));
                if (!made) {
                    mp_cur_.Reset(), mp_hist_[0].Reset(), mp_hist_[1].Reset();
                    mp_hist_w_ = mp_hist_h_ = 0;
                    temporal = false;
                } else {
                    mp_hist_w_ = ow, mp_hist_h_ = oh;
                    dev_->CreateRenderTargetView(mp_cur_.Get(), nullptr, Cpu(rtv_heap_.Get(), kMpCurRtv, rtv_inc_));
                    for (uint32_t i = 0; i < 2; i++)
                        dev_->CreateRenderTargetView(mp_hist_[i].Get(), nullptr, Cpu(rtv_heap_.Get(), kMpHistRtv + i, rtv_inc_));
                }
                mp_hist_frame_ = UINT64_MAX;  // nothing to blend with yet
            }
            if (temporal) {
                const uint32_t last = mp_hist_i_ & 1u, next = last ^ 1u;
                const bool have = mp_hist_frame_ != UINT64_MAX && mp_hist_frame_ + 1 == presents_ && !cam_cut && !sim_reset_;
                cl_->SetGraphicsRootConstantBufferView(0, cb_oit);
                SetFullViewport(ow, oh);
                Transition(mp_cur_.Get(), mp_cur_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
                D3D12_CPU_DESCRIPTOR_HANDLE cur_rtv = Cpu(rtv_heap_.Get(), kMpCurRtv, rtv_inc_);
                cl_->OMSetRenderTargets(1, &cur_rtv, FALSE, nullptr);
                cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + s_oit, srv_inc_));
                cl_->SetPipelineState(ModernPipeline(6, kHistFmt));
                cl_->DrawInstanced(3, 1, 0, 0);
                Transition(mp_cur_.Get(), mp_cur_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                Transition(mp_hist_[last].Get(), mp_hist_state_[last], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                Transition(mp_hist_[next].Get(), mp_hist_state_[next], D3D12_RESOURCE_STATE_RENDER_TARGET);
                srv(s_hist, mp_cur_.Get(), kHistFmt);
                srv(s_hist + 1, mp_hist_[last].Get(), kHistFmt);
                p2[215] = have ? 1.0f : 0.0f;  // camv.w: the history is this view's (the constants are read when it runs)
                D3D12_CPU_DESCRIPTOR_HANDLE hist_rtv = Cpu(rtv_heap_.Get(), kMpHistRtv + next, rtv_inc_);
                cl_->OMSetRenderTargets(1, &hist_rtv, FALSE, nullptr);
                cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + s_hist, srv_inc_));
                cl_->SetPipelineState(ModernPipeline(7, kHistFmt));
                cl_->DrawInstanced(3, 1, 0, 0);
                Transition(mp_hist_[next].Get(), mp_hist_state_[next], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                srv(s_comp, mp_hist_[next].Get(), kHistFmt);
                srv(s_comp + 1, mp_cur_.Get(), kHistFmt);
                p[215] = 1.0f;  // camv.w: the composite reads the premultiplied history
                mp_hist_i_ = next;
                mp_hist_frame_ = presents_;
            }
            Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_CPU_DESCRIPTOR_HANDLE oh_rtv = View(*rt);
            cl_->OMSetRenderTargets(1, &oh_rtv, FALSE, nullptr);
            SetFullViewport(rt->w, rt->h);
            cl_->SetGraphicsRootConstantBufferView(0, cb_out);
            cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + (temporal ? s_comp : s_oit), srv_inc_));
            cl_->SetPipelineState(ModernPipeline(2, rt->fmt));
            cl_->DrawInstanced(3, 1, 0, 0);
        }
    }
    if (stage == 0) std::memcpy(mp_prev_vp_, vp, sizeof(mp_prev_vp_));  // the history's camera next frame
    // 2 light added onto the frame: the additive captured draws, the sparks and embers (after the upscale: sharp)
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = View(*rt);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    SetFullViewport(rt->w, rt->h);
    cl_->SetGraphicsRootConstantBufferView(0, cb_out);
    if (post) {
        cl_->SetPipelineState(ModernPipeline(3, rt->fmt));
        for (uint32_t i = 0; i < nb; i++) {
            if (mp_batches_[i].oit) continue;
            cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + 1 + 2 * i, srv_inc_));
            cl_->DrawInstanced(mp_batches_[i].count, 1, mp_batches_[i].first, 0);
        }
        if (gpu && ModernPipeline(4, rt->fmt)) {
            cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + s_null, srv_inc_));
            cl_->SetPipelineState(ModernPipeline(4, rt->fmt));
            cl_->ExecuteIndirect(mp_draw_sig_.Get(), 1, mp_args_.Get(), 0, nullptr, 0);
        }
    }
    // 3 the heat distortion: the frame copied, the air over the hot sources bent through it
    if (pre && st.heat_distortion && !mp_heat_.empty() && ModernPipeline(5, rt->fmt)) {
        const D3D12_RESOURCE_DESC od = rt->res->GetDesc();
        if (!mp_copy_ || mp_copy_w_ != rt->w || mp_copy_h_ != rt->h || mp_copy_fmt_ != od.Format) {
            if (mp_copy_) CurrentFrame().garbage.push_back(std::move(mp_copy_));
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC cd = Texture2DDesc(od.Format, od.Width, od.Height);
            mp_copy_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, mp_copy_state_, nullptr, IID_PPV_ARGS(&mp_copy_))))
                mp_copy_.Reset();
            mp_copy_w_ = rt->w, mp_copy_h_ = rt->h, mp_copy_fmt_ = od.Format;
        }
        if (mp_copy_ && od.MipLevels == 1 && od.DepthOrArraySize == 1) {
            Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Transition(mp_copy_.Get(), mp_copy_state_, D3D12_RESOURCE_STATE_COPY_DEST);
            cl_->CopyResource(mp_copy_.Get(), rt->res.Get());
            Transition(mp_copy_.Get(), mp_copy_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            srv(s_heat, mp_copy_.Get(), rt->fmt);
            srv(s_heat + 1, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
            cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
            cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + s_heat, srv_inc_));
            cl_->SetPipelineState(ModernPipeline(5, rt->fmt));
            cl_->DrawInstanced(6, uint32_t(mp_heat_.size()), 0, 0);
        }
    }
    if (pre) FluidApply(*rt, *ds, vp, inv, eye);
    if (post && st.particle_diagnostics && now - mp_told_ > 5.0) {
        mp_told_ = now;
        LOGR("modern particles: %u game particle draws drawn in their place, %u batches, %zu vertices; %u GPU particles "
             "alive of %u (%u new from %zu emitters, emission %.0f%%), %zu hot sources%s; GPU %.2f ms (Effekseer %.2f) "
             "of %.2f, step %u of %u; collision %s",
             rendered_.modern_replaced, nb, mp_verts_.size(), mp_alive_, mp_capacity_, total, em.size(),
             double(mp_adapt_) * 100.0, mp_heat_.size(), efk_ ? ", Effekseer on" : "",
             (mp_timed_ && mp_timer_.Measured() ? double(mp_timer_.Ms()) : 0.0) +
                 (mp_post_timed_ && mp_post_timer_.Measured() ? double(mp_post_timer_.Ms()) : 0.0),
             efk_timed_ && efk_timer_.Measured() ? double(efk_timer_.Ms()) : 0.0,
             double(modern_particles::kGpuBudgetMs[qi]), mp_degrade_, modern_particles::kDegradeMax,
             p[64] > 2.5f ? "hybrid" : p[64] > 1.5f ? "world" : p[64] > 0.5f ? "depth" : "off");
    }
    // the console path binds everything again
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// the reactive mask's first half: the frame before the effects drawn ahead of the upscale (the modern particles'
// volumes, the heat haze, the fluid grids, Effekseer), copied once a present at the first of them
void D3D12Backend::ReactiveBegin(Target& rt) {
    if (react_frame_ == presents_ || !UpscaleOn() || up_frame_.applied || !rt.res) return;
    const D3D12_RESOURCE_DESC od = rt.res->GetDesc();
    if (od.MipLevels != 1 || od.DepthOrArraySize != 1 || od.SampleDesc.Count != 1) return;
    if (!react_before_ || react_before_w_ != rt.w || react_before_h_ != rt.h || react_before_fmt_ != od.Format) {
        if (react_before_) CurrentFrame().garbage.push_back(std::move(react_before_));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC cd = Texture2DDesc(od.Format, od.Width, od.Height);
        react_before_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, react_before_state_, nullptr,
                                                 IID_PPV_ARGS(&react_before_)))) {
            react_before_.Reset();
            return;
        }
        react_before_w_ = rt.w, react_before_h_ = rt.h, react_before_fmt_ = od.Format;
    }
    Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(react_before_.Get(), react_before_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(react_before_.Get(), rt.res.Get());
    Transition(react_before_.Get(), react_before_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    react_src_ = rt.res.Get();
    react_frame_ = presents_;
}

// the reactive mask's second half, just before the upscale: how much each pixel changed since ReactiveBegin (the
// effects there, which leave no depth and no motion), up to 0.85 so the upscaler still accumulates their noise a
// little; cleared when nothing was drawn ahead of it this present. Left in the upscaler's read state
void D3D12Backend::ReactiveEnd(Target& rt, uint32_t w, uint32_t h) {
    static const char* const kReactiveHlsl = R"(
Texture2D<float4> before : register(t0);
Texture2D<float4> now : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float psmain(float4 p : SV_Position) : SV_Target {
    int3 t = int3(p.xy, 0);
    float3 d = abs(now.Load(t).rgb - before.Load(t).rgb);
    float m = max(d.r, max(d.g, d.b));
    return smoothstep(.004, .1, m) * .85;
}
)";
    const D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), kReactiveRtv, rtv_inc_);
    dev_->CreateRenderTargetView(up_reactive_.res.Get(), nullptr, rh);
    Transition(up_reactive_.res.Get(), up_reactive_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bool drawn = false;
    if (react_frame_ == presents_ && react_src_ == rt.res.Get() && react_before_ && react_before_w_ == w &&
        react_before_h_ == h) {
        Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* src[3] = {react_before_.Get(), rt.res.Get(), nullptr};
        const DXGI_FORMAT fmt[3] = {rt.fmt, rt.fmt, kBgra};
        const float none[4] = {};
        drawn = PassN(kReactiveHlsl, "psmain", DXGI_FORMAT_R8_UNORM, rh, w, h, src, fmt, none, 4, -1);
    }
    if (!drawn) {
        const float zero[4] = {};
        cl_->ClearRenderTargetView(rh, zero, 0, nullptr);
    }
    Transition(up_reactive_.res.Get(), up_reactive_.state,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

// the scene behind Effekseer's effects (Layer::SetScene): the frame copied, for its distortion (heat haze, shock rings),
// and the depth as R32_FLOAT, for its soft particles. Once a present: both are simultaneous access textures handed
// over in COMMON, as they are again only when this command list has run. False when they could not be made
bool D3D12Backend::EffekseerScene(Target& rt, Target& ds) {
    static const char* const kEfkDepthHlsl = R"(
Texture2D<float> depth : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float psmain(float4 p : SV_Position) : SV_Target { return depth.Load(int3(p.xy, 0)); }
)";
    static const char* const kEfkCopyHlsl = R"(
Texture2D<float4> scene : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain(float4 p : SV_Position) : SV_Target { return scene.Load(int3(p.xy, 0)); }
)";
    // read already this present (a second draw of the effects): the copy made then, rather than none (a shock ring's
    // refraction with no scene behind it had drawn a black disc)
    if (efk_scene_frame_ == presents_) {
        if (!efk_bg_) return false;
        efk_->SetScene(efk_bg_.Get(), efk_depth_.Get());
        return true;
    }
    const D3D12_RESOURCE_DESC od = rt.res->GetDesc();
    if (od.MipLevels != 1 || od.DepthOrArraySize != 1 || od.SampleDesc.Count != 1) return false;
    // what Effekseer's DX12 textures can be (LLGI): another (an HDR frame's) drawn into a half float copy
    bool direct = false;
    switch (rt.fmt) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT:
        direct = true;
        break;
    default:
        break;
    }
    const DXGI_FORMAT bg_fmt = direct ? rt.fmt : DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!efk_bg_ || !efk_depth_ || efk_scene_w_ != rt.w || efk_scene_h_ != rt.h || efk_bg_fmt_ != rt.fmt) {
        if (efk_bg_) CurrentFrame().garbage.push_back(std::move(efk_bg_));
        if (efk_depth_) CurrentFrame().garbage.push_back(std::move(efk_depth_));
        efk_scene_w_ = rt.w, efk_scene_h_ = rt.h, efk_bg_fmt_ = rt.fmt;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC cd = Texture2DDesc(bg_fmt, od.Width, od.Height);
        cd.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | (direct ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        D3D12_RESOURCE_DESC dd = Texture2DDesc(DXGI_FORMAT_R32_FLOAT, od.Width, od.Height);
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&efk_bg_))) ||
            FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&efk_depth_)))) {
            efk_bg_.Reset(), efk_depth_.Reset();
            return false;
        }
        dev_->CreateRenderTargetView(efk_depth_.Get(), nullptr, Cpu(rtv_heap_.Get(), kEfkDepthRtv, rtv_inc_));
        if (!direct) dev_->CreateRenderTargetView(efk_bg_.Get(), nullptr, Cpu(rtv_heap_.Get(), kEfkBgRtv, rtv_inc_));
    }
    efk_scene_frame_ = presents_;
    D3D12_RESOURCE_STATES bg_state = D3D12_RESOURCE_STATE_COMMON, depth_state = D3D12_RESOURCE_STATE_COMMON;
    bool bg_ok = true;
    if (direct) {
        Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(efk_bg_.Get(), bg_state, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyResource(efk_bg_.Get(), rt.res.Get());
    } else {
        Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(efk_bg_.Get(), bg_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* const bsrc[3] = {rt.res.Get(), nullptr, nullptr};
        const DXGI_FORMAT bfmt[3] = {rt.fmt, kBgra, kBgra};
        const float bp[4] = {};
        bg_ok = PassN(kEfkCopyHlsl, "psmain", bg_fmt, Cpu(rtv_heap_.Get(), kEfkBgRtv, rtv_inc_), rt.w, rt.h, bsrc, bfmt, bp, 4, -1);
    }
    Transition(efk_bg_.Get(), bg_state, D3D12_RESOURCE_STATE_COMMON);
    Transition(ds.res.Get(), ds.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(efk_depth_.Get(), depth_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* const srcs[3] = {ds.res.Get(), nullptr, nullptr};
    const DXGI_FORMAT fmts[3] = {kDepthRead, kBgra, kBgra};
    const float p[4] = {};
    const bool drawn = PassN(kEfkDepthHlsl, "psmain", DXGI_FORMAT_R32_FLOAT, Cpu(rtv_heap_.Get(), kEfkDepthRtv, rtv_inc_),
                             rt.w, rt.h, srcs, fmts, p, 4, -1);
    Transition(efk_depth_.Get(), depth_state, D3D12_RESOURCE_STATE_COMMON);
    efk_->SetScene(bg_ok ? efk_bg_.Get() : nullptr, drawn ? efk_depth_.Get() : nullptr);
    return bg_ok;
}

// Effekseer's renderer for targets of fmt, its effect files loaded (their textures and buffers made): made again when
// the world's target is another format
bool D3D12Backend::EffekseerMake(DXGI_FORMAT fmt) {
    if (efk_) LOGR("effekseer: the world's target is format %d, not %d: made again", int(fmt), int(efk_fmt_));
    efk_.reset();
    const std::u8string dir = (app::ExeDir() / "effects").u8string();
    const PerfClock::time_point start = PerfClock::now();
    // its frames' slots (descriptors, vertices, constants), each reused only once the GPU is done with it: ours in
    // flight and two more, for the frame generator's present running behind
    efk_ = effekseer::Layer::Create(dev_.Get(), queue_.Get(), fmt, kDepthFormat, kFrames + 2,
                                    std::string(dir.begin(), dir.end()));
    efk_fmt_ = fmt;
    if (!efk_) {
        efk_failed_ = true;
        return false;
    }
    LOGR("effekseer: effects loaded in %.1f ms%s", PerfMs(start), world_draws_ ? "" : " (during loading)");
    return true;
}

// Effekseer preloaded while the title shows its loading screens and menus (no world drawn): its renderer made and
// its effect files read and uploaded then, not in the first frame of the level. For the front's format, the one the
// world draws into; EffekseerApply makes it again if the world's target turns out another
void D3D12Backend::EffekseerPreload(const Target& front) {
    if (efk_ || efk_failed_ || world_draws_ || up_frame_.have || !front.res) return;
    const app::Settings& st = app::Get();
    if (!app::ParticlesModern() || !st.effekseer_effects || !effekseer::Available()) return;
    if (front.gw != guest_w_ || front.gh != guest_h_) return;
    EffekseerMake(front.fmt);
}

// Effekseer's effects (effekseer_layer.h): before the upscale, at the render size, depth tested against the world
void D3D12Backend::EffekseerApply() {
    const app::Settings& st = app::Get();
    if (!app::ParticlesModern() || !st.effekseer_effects || efk_failed_ || !effekseer::Available() || !spray_frame_.have)
        return;
    Target* rt = FindTarget(spray_frame_.rt, false);
    Target* ds = FindTarget(spray_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res || rt->w != ds->w || rt->h != ds->h || rt == up_swapped_) return;
    if ((!efk_ || efk_fmt_ != rt->fmt) && !EffekseerMake(rt->fmt)) return;
    // once a present: each draw takes Effekseer's next frame slot, and a second world in the same present (the game
    // draws one now and then) took a slot the GPU was still reading. Its descriptors and vertices written over in use
    // drew its sprites with the wrong textures (the scene's: white squares over explosions) or as stray triangles,
    // and could hang the GPU
    if (efk_drawn_frame_ == presents_) return;
    float vp[16], inv[16], eye[3];
    if (!WorldCamera(vp, inv, eye)) return;
    efk_drawn_frame_ = presents_;
    SimTick();
    const float dt = efk_clock_ >= 0 && !sim_reset_ ? sim_dt_ : 0.0f;
    efk_clock_ = 0;
    SpanScope span_{this, "effekseer"};
    efk_timer_.Begin(cl_.Get(), uint32_t(frame_));
    efk_timed_ = true;
    TimerEnd time_effekseer{efk_timer_, cl_.Get()};
    // its camera: a view from the camera's basis, the projection what is left of ours, its depth reversed
    float right[3], up[3], fwd[3];
    CameraBasis(inv, eye, right, up, fwd);
    float view[16] = {}, view_inv[16], proj[16];
    for (int c = 0; c < 3; c++) view[c] = right[c], view[4 + c] = up[c], view[8 + c] = fwd[c];
    for (int r = 0; r < 3; r++) view[r * 4 + 3] = -(view[r * 4] * eye[0] + view[r * 4 + 1] * eye[1] + view[r * 4 + 2] * eye[2]);
    view[15] = 1;
    if (!Invert4(view, view_inv)) return;
    MatMul(vp, view_inv, proj);
    for (int c = 0; c < 4; c++) proj[8 + c] = proj[12 + c] - proj[8 + c];
    ReactiveBegin(*rt);  // its effects marked for the upscaler (unless the particles before it began the mask)
    if (!EffekseerScene(*rt, *ds)) efk_->SetScene(nullptr, nullptr);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = View(*rt);
    D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), ds->view, dsv_inc_);
    cl_->OMSetRenderTargets(1, &rh, FALSE, &dh);
    SetFullViewport(rt->w, rt->h);
    efk_->Draw(cl_.Get(), view, proj, dt);
    rendered_.effekseer = efk_->Live();
    // its own heaps and state: ours again
    ID3D12DescriptorHeap* heaps[] = {srv_heap_.Get(), smp_heap_.Get()};
    cl_->SetDescriptorHeaps(2, heaps);
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
    if (efk_->Live()) EffekseerSanitize(*rt);
}

bool D3D12Backend::FixCopy(Target& rt) {
    const D3D12_RESOURCE_DESC od = rt.res->GetDesc();
    if (od.MipLevels != 1 || od.DepthOrArraySize != 1 || od.SampleDesc.Count != 1) return false;
    if (!efk_fix_ || efk_fix_w_ != rt.w || efk_fix_h_ != rt.h || efk_fix_fmt_ != rt.fmt) {
        if (efk_fix_) CurrentFrame().garbage.push_back(std::move(efk_fix_));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC cd = Texture2DDesc(rt.fmt, od.Width, od.Height);
        cd.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&efk_fix_)))) {
            efk_fix_.Reset();
            return false;
        }
        efk_fix_w_ = rt.w, efk_fix_h_ = rt.h, efk_fix_fmt_ = rt.fmt;
    }
    D3D12_RESOURCE_STATES fix_state = D3D12_RESOURCE_STATE_COMMON;
    Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(efk_fix_.Get(), fix_state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(efk_fix_.Get(), rt.res.Get());
    Transition(efk_fix_.Get(), fix_state, D3D12_RESOURCE_STATE_COMMON);
    Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    return true;
}

// the frame as the upscaler takes it: each pixel held to 0 to 1, a not a number (NaN) or infinite one the mean of its
// finite neighbours. The upscaler is told its input is that range (colorBuffersHDR off) and writes 8 bits, so nothing
// above white survives it anyway; but fed the effects' added light many times past white, it rang round each over
// bright place (the white balls ringed in spikes on explosions), and it spread a NaN into a pure black blob
void D3D12Backend::UpscaleSanitize(Target& rt) {
    static const char* const kUpFixHlsl = R"(
Texture2D<float4> drawn : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain(float4 p : SV_Position) : SV_Target {
    int2 at = int2(p.xy);
    float4 c = drawn.Load(int3(at, 0));
    if (any(!isfinite(c))) {
        uint w, h;
        drawn.GetDimensions(w, h);
        float4 sum = 0;
        float n = 0;
        [unroll] for (int y = -2; y <= 2; ++y)
            [unroll] for (int x = -2; x <= 2; ++x) {
                float4 s = drawn.Load(int3(clamp(at + int2(x, y), int2(0, 0), int2(w, h) - 1), 0));
                if (all(isfinite(s))) sum += saturate(s), n += 1;
            }
        c = n > 0 ? sum / n : float4(0, 0, 0, 1);
    }
    return saturate(c);
}
)";
    const bool fl = rt.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT || rt.fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                    rt.fmt == DXGI_FORMAT_R11G11B10_FLOAT;
    if (!up_fmt_logged_) {
        up_fmt_logged_ = true;
        LOGR("upscaler: the world's frame is format %d (%s): %s", int(rt.fmt), fl ? "float" : "not float",
             fl ? "held to 0 to 1 and made finite before the upscaler" : "taken as it is");
    }
    if (!fl || !FixCopy(rt)) return;
    ID3D12Resource* const srcs[3] = {efk_fix_.Get(), nullptr, nullptr};
    const DXGI_FORMAT fmts[3] = {rt.fmt, kBgra, kBgra};
    const float p[4] = {};
    PassN(kUpFixHlsl, "psmain", rt.fmt, View(rt), rt.w, rt.h, srcs, fmts, p, 4, -1);
}

// what Effekseer drew, made safe before the upscaler reads it: a pixel it left not a number (NaN) or infinite is the
// scene before it (its background copy), and its light is held to a sane brightness. A NaN (its smoke's soft edge
// where a puff dips under the water) had come out of the upscaler as a pure black blob on the sea, and a run away
// brightness as a white ball ringed in spikes. Float frames only: an 8 bit one keeps neither
void D3D12Backend::EffekseerSanitize(Target& rt) {
    static const char* const kEfkFixHlsl = R"(
Texture2D<float4> drawn : register(t0);
Texture2D<float4> before : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain(float4 p : SV_Position) : SV_Target {
    float4 c = drawn.Load(int3(p.xy, 0));
    if (any(!isfinite(c))) {
        c = before.Load(int3(p.xy, 0));
        if (any(!isfinite(c))) c = float4(0, 0, 0, 1);
    }
    return float4(clamp(c.rgb, 0, 32), c.a);
}
)";
    switch (rt.fmt) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT: break;
    default: return;
    }
    if (efk_scene_frame_ != presents_ || !efk_bg_ || efk_bg_fmt_ != rt.fmt || efk_scene_w_ != rt.w || efk_scene_h_ != rt.h)
        return;
    if (!FixCopy(rt)) return;
    ID3D12Resource* const srcs[3] = {efk_fix_.Get(), efk_bg_.Get(), nullptr};
    const DXGI_FORMAT fmts[3] = {rt.fmt, rt.fmt, kBgra};
    const float p[4] = {};
    PassN(kEfkFixHlsl, "psmain", rt.fmt, View(rt), rt.w, rt.h, srcs, fmts, p, 4, -1);
}

namespace {
// the grass' HLSL, with defines before it: AS_STAGE or MS_STAGE for the mesh stages, MOTION for the motion pass
std::string GrassSource(const char* defines = "") {
    char head[48];
    std::snprintf(head, sizeof head, "#define WAKE_ROWS %u\n", kWakeRows);
    return std::string(head) + defines + grass::kHead + airflow::kKernelHlsl + grass::kBody + grass::kField +
           grass::kDraw;
}
// a stage of the mesh pipelines, compiled by DXC alone (Shader Model 6.5): one failing turns the grass off, not the
// renderer's DXC
// On a worker (GrassBlobsReady), kept on disk like the renderer's other shaders: a level (a process of its own) loads
// them rather than compiling them again
ComPtr<ID3DBlob> GrassDxc(const char* defines, const char* entry, const char* profile) {
    const std::string src = GrassSource(defines);
    const uint64_t hash = shader_cache::CompileHash(src, entry, profile);
    ComPtr<ID3DBlob> blob;
    if (ID3DBlob* cached = shader_cache::Load(hash, true)) {
        blob.Attach(cached);
        return blob;
    }
    std::string err;
    blob.Attach(dxc::Compile(src, entry, profile, err, true));
    if (blob) shader_cache::Save(hash, true, blob.Get());
    else LOGW("grass: %s (%s) did not compile: %s", entry, profile, err.c_str());
    return blob;
}
// a pipeline state stream's subobject, aligned as D3D12 reads them
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, class V>
struct alignas(void*) MeshSub {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
    V value{};
};
struct MeshStream {
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> as;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sample_mask;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rtvs;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsv;
    MeshSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sample;
};
}  // namespace

ComPtr<ID3D12PipelineState> D3D12Backend::MeshPipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, ID3DBlob* as,
                                                       ID3DBlob* ms) {
    ComPtr<ID3D12Device2> dev2;
    ComPtr<ID3D12PipelineState> pso;
    if (!as || !ms || FAILED(dev_.As(&dev2))) return pso;
    MeshStream s;
    s.root.value = d.pRootSignature;
    s.as.value = {as->GetBufferPointer(), as->GetBufferSize()};
    s.ms.value = {ms->GetBufferPointer(), ms->GetBufferSize()};
    s.ps.value = d.PS;
    s.blend.value = d.BlendState;
    s.sample_mask.value = d.SampleMask;
    s.raster.value = d.RasterizerState;
    s.depth.value = d.DepthStencilState;
    s.rtvs.value.NumRenderTargets = d.NumRenderTargets;
    for (int i = 0; i < 8; i++) s.rtvs.value.RTFormats[i] = d.RTVFormats[i];
    s.dsv.value = d.DSVFormat;
    s.sample.value = d.SampleDesc;
    D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof(s), &s};
    if (FAILED(dev2->CreatePipelineState(&sd, IID_PPV_ARGS(&pso)))) pso.Reset();
    return pso;
}

// the grass' root signatures, the field's passes and its buffers, made once. Mesh shaders (tier 1) and DXC are needed
bool D3D12Backend::GrassInit() {
    if (grass_clear_cs_ && grass_field_cs_ && grass_valid_cs_ && grass_sclear_cs_ && grass_surf_cs_ && grass_surfw_cs_ &&
        grass_svalid_cs_ && grass_field_ && grass_best_ && grass_surf_ && grass_surf_tag_ && grass_surf_best_ && grass_root_)
        return true;
    if (grass_failed_) return false;
    auto fail = [&](const char* why) {
        LOGW("grass: %s: tall grass off", why);
        grass_failed_ = true;
        return false;
    };
    if (!dxc_ || caps_.mesh_shaders < D3D12_MESH_SHADER_TIER_1)
        return fail("it needs mesh shaders (Shader Model 6.5, with DXC), which this GPU, driver or setup lacks");
    GrassBlobsReady();  // the blades' worker started while the field is made here
    auto make_root = [&](const D3D12_ROOT_PARAMETER* p, UINT n, ComPtr<ID3D12RootSignature>& out) {
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = n;
        rsd.pParameters = p;
        ComPtr<ID3DBlob> blob, err;
        return SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) &&
               SUCCEEDED(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&out)));
    };
    // the field's passes: b0, the mask at t0 and the frame's depth at t3, the field (u0), the nearest pixels' keys
    // (u1), the pass at b1; the surfaces' slots (u2), tags (u3) and keys (u4)
    D3D12_DESCRIPTOR_RANGE mask{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE mask_depth[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, 1}};
    D3D12_ROOT_PARAMETER cp[8] = {};
    cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    cp[1].DescriptorTable.NumDescriptorRanges = 2;
    cp[1].DescriptorTable.pDescriptorRanges = mask_depth;
    cp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    cp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    cp[3].Descriptor.ShaderRegister = 1;
    cp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    cp[4].Constants.ShaderRegister = 1;
    cp[4].Constants.Num32BitValues = 1;
    for (UINT u = 2; u <= 4; u++) {
        cp[3 + u].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        cp[3 + u].Descriptor.ShaderRegister = u;
    }
    if (!make_root(cp, 8, grass_cs_root_)) return fail("its compute root signature failed");
    // the blades: b0, the field at t1, the kind (0 grass, 1 moss) at b1, the mask at t0 (grass_debug), the surfaces
    // at t2
    D3D12_ROOT_PARAMETER gp[5] = {};
    gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    gp[1].Descriptor.ShaderRegister = 1;
    gp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    gp[2].Constants.ShaderRegister = 1;
    gp[2].Constants.Num32BitValues = 1;
    gp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    gp[3].DescriptorTable.NumDescriptorRanges = 1;
    gp[3].DescriptorTable.pDescriptorRanges = &mask;
    gp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    gp[4].Descriptor.ShaderRegister = 2;
    if (!make_root(gp, 5, grass_root_)) return fail("its root signature failed");
    const std::string src = GrassSource();
    uint64_t h;
    for (auto [entry, out] : {std::pair{"csclear", grass_clear_cs_.ReleaseAndGetAddressOf()},
                               std::pair{"csfield", grass_field_cs_.ReleaseAndGetAddressOf()},
                               std::pair{"csvalid", grass_valid_cs_.ReleaseAndGetAddressOf()},
                               std::pair{"cssclear", grass_sclear_cs_.ReleaseAndGetAddressOf()},
                               std::pair{"cssurf", grass_surf_cs_.ReleaseAndGetAddressOf()},
                               std::pair{"cssurfw", grass_surfw_cs_.ReleaseAndGetAddressOf()},
                               std::pair{"cssvalid", grass_svalid_cs_.ReleaseAndGetAddressOf()}}) {
        ID3DBlob* cs = Compile(src, entry, "cs_5_0", h);
        if (!cs) return fail("its field's shaders did not compile");
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = grass_cs_root_.Get();
        cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        if (FAILED(dev_->CreateComputePipelineState(&cd, IID_PPV_ARGS(out))))
            return fail("its field's pipelines failed");
    }
    const uint64_t texels = uint64_t(grass::kFieldN) * grass::kFieldN * grass::kFieldLevels;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC fd = BufferDesc(texels * grass::kFieldBytes);
    fd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_RESOURCE_DESC bd = BufferDesc(texels * 4);
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    grass_field_state_ = grass_best_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_DESC sd = BufferDesc(uint64_t(grass::kSurfSlots) * grass::kSurfBytes);
    sd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_RESOURCE_DESC td = BufferDesc(uint64_t(grass::kSurfSlots) * 4);
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    grass_surf_state_ = grass_surf_tag_state_ = grass_surf_best_state_ = D3D12_RESOURCE_STATE_COMMON;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &fd, grass_field_state_, nullptr,
                                             IID_PPV_ARGS(&grass_field_))) ||
        FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, grass_best_state_, nullptr,
                                             IID_PPV_ARGS(&grass_best_))) ||
        FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, grass_surf_state_, nullptr,
                                             IID_PPV_ARGS(&grass_surf_))) ||
        FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, grass_surf_tag_state_, nullptr,
                                             IID_PPV_ARGS(&grass_surf_tag_))) ||
        FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, grass_surf_best_state_, nullptr,
                                             IID_PPV_ARGS(&grass_surf_best_))))
        return fail("its field could not be made");
    grass_field_reset_ = true;
    LOGR("grass: mesh shader grass and moss ready (a field of the ground of %u levels of %ux%u, %.0f MB; %u surface "
         "cells for walls, cliffs and overhangs, %.0f MB)",
         grass::kFieldLevels, grass::kFieldN, grass::kFieldN, double(texels * (grass::kFieldBytes + 4)) / 1048576.0,
         grass::kSurfSlots, double(uint64_t(grass::kSurfSlots) * (grass::kSurfBytes + 8)) / 1048576.0);
    return true;
}

// the blades in two passes: their solid part (psmain: covered at least half) opaque, depth written; then their soft
// edges and faint tips (psedge) blended over it, depth tested and not written
// the blades' stages (a few hundred ms of DXC the first time) on a worker, started with the grass: until they are in,
// no blades rather than a frame held up
bool D3D12Backend::GrassBlobsReady() {
    if (grass_blobs_ready_) return !grass_failed_;
    if (!grass_job_.valid()) {
        grass_job_ = std::async(std::launch::async, [] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            auto t0 = std::chrono::steady_clock::now();
            std::array<ComPtr<ID3DBlob>, kGrassBlobs> b;
            b[0] = GrassDxc("#define AS_STAGE 1\n", "asmain", "as_6_5");
            b[1] = GrassDxc("#define MS_STAGE 1\n", "msmain", "ms_6_5");
            b[2] = GrassDxc("", "psmain", "ps_6_5");
            b[3] = GrassDxc("", "psedge", "ps_6_5");
            b[4] = GrassDxc("#define MS_STAGE 1\n#define MOTION 1\n", "msmain", "ms_6_5");
            b[5] = GrassDxc("#define MOTION 1\n", "psmotion", "ps_6_5");
            b[6] = GrassDxc("#define AS_STAGE 1\n#define SURF 1\n", "asmain", "as_6_5");
            b[7] = GrassDxc("#define MS_STAGE 1\n#define SURF 1\n", "msmain", "ms_6_5");
            b[8] = GrassDxc("#define MS_STAGE 1\n#define SURF 1\n#define MOTION 1\n", "msmain", "ms_6_5");
            LOGR("grass: the blades' shaders ready in %.0f ms (on a worker)",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            return b;
        });
    }
    if (grass_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    grass_blobs_ = grass_job_.get();
    grass_blobs_ready_ = true;
    if (!grass_blobs_[0] || !grass_blobs_[1] || !grass_blobs_[2] || !grass_blobs_[3] || !grass_blobs_[6] ||
        !grass_blobs_[7]) {
        LOGW("grass: the blades' mesh shaders did not compile: tall grass off");
        grass_failed_ = true;
    }
    return !grass_failed_;
}

ID3D12PipelineState* D3D12Backend::GrassPipeline(DXGI_FORMAT fmt, bool edges, bool surfaces) {
    auto& slot = grass_psos_[uint32_t(fmt) | (edges ? 0x10000u : 0u) | (surfaces ? 0x20000u : 0u)];
    if (slot) return slot.Get();
    if (!GrassBlobsReady()) return nullptr;
    ID3DBlob* as = grass_blobs_[surfaces ? 6 : 0].Get();
    ID3DBlob* ms = grass_blobs_[surfaces ? 7 : 1].Get();
    ID3DBlob* ps = grass_blobs_[edges ? 3 : 2].Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(ps, ps, fmt);
    d.pRootSignature = grass_root_.Get();
    // the colour alone: the target's alpha stays the ground's
    d.BlendState.RenderTarget[0].RenderTargetWriteMask =
        D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    // the second target: the blades' flag (GrassFlagView), blended like the colour at the edges
    d.NumRenderTargets = 2;
    d.RTVFormats[1] = kGrassFlagFormat;
    d.BlendState.IndependentBlendEnable = TRUE;
    d.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (edges) {
        for (int k = 0; k < 2; k++) {
            D3D12_RENDER_TARGET_BLEND_DESC& bl = d.BlendState.RenderTarget[k];
            bl.BlendEnable = TRUE;
            bl.LogicOpEnable = FALSE;
            bl.SrcBlend = D3D12_BLEND_SRC_ALPHA, bl.DestBlend = D3D12_BLEND_INV_SRC_ALPHA, bl.BlendOp = D3D12_BLEND_OP_ADD;
            bl.SrcBlendAlpha = D3D12_BLEND_ZERO, bl.DestBlendAlpha = D3D12_BLEND_ONE, bl.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        // the flag's coverage: the union of the edges over it
        d.BlendState.RenderTarget[1].SrcBlendAlpha = D3D12_BLEND_ONE;
        d.BlendState.RenderTarget[1].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    }
    d.DepthStencilState.DepthEnable = TRUE;
    d.DepthStencilState.DepthWriteMask = edges ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;  // the frame's depth is reversed
    d.DSVFormat = kDepthFormat;
    slot = MeshPipeline(d, as, ms);
    if (!slot) {
        LOGW("grass: the blades' mesh pipeline failed: tall grass off");
        grass_failed_ = true;
        return nullptr;
    }
    return slot.Get();
}

void D3D12Backend::GrassDispatch(D3D12_GPU_VIRTUAL_ADDRESS cb, bool grass, bool moss, uint32_t grass_top,
                                 uint32_t moss_top, ID3D12PipelineState* rings, ID3D12PipelineState* surfs) {
    ComPtr<ID3D12GraphicsCommandList6> cl6;
    if (FAILED(cl_.As(&cl6))) return;
    cl_->SetGraphicsRootConstantBufferView(0, cb);
    cl_->SetGraphicsRootShaderResourceView(1, grass_field_->GetGPUVirtualAddress());
    cl_->SetGraphicsRootShaderResourceView(4, grass_surf_->GetGPUVirtualAddress());
    // each ring's square of patches, a thread each (the ring's level the group's y); the surfaces' slots, a thread
    // each
    const uint32_t side = 2 * grass::kRing;
    const uint32_t groups = (side * side + grass::kPatchGroup - 1) / grass::kPatchGroup;
    const uint32_t surf_groups = grass::kSurfSlots / grass::kPatchGroup;
    for (uint32_t kind : {1u, 0u}) {
        if (!(kind ? moss : grass)) continue;
        cl_->SetGraphicsRoot32BitConstant(2, kind, 0);
        cl_->SetPipelineState(rings);
        cl6->DispatchMesh(groups, (kind ? moss_top : grass_top) + 1, 1);
        if (surfs) {
            cl_->SetPipelineState(surfs);
            cl6->DispatchMesh(surf_groups, 1, 1);
        }
    }
}

// the wind, stepped once a frame (gpu/wind.h): the level's Weather entity (read again every second), the sea's wind,
// and a seed from the level's sky for a direction of its own (taken once it has held for two seconds, so a sky fading
// in does not reset the wind each frame)
void D3D12Backend::WindTick() {
    if (wind_tick_ == presents_) return;
    const bool first = wind_tick_ == ~0ull;
    wind_tick_ = presents_;
    if ((first || presents_ % 60 == 0) && g_level_wind) {
        LevelWind lw;
        const bool had = level_wind_.have;
        level_wind_ = g_level_wind(lw) ? lw : LevelWind{};
        if (level_wind_.have != had)
            LOGR("grass: wind from the level's Weather: %s", level_wind_.have ? "yes" : "no, the sky's own");
    }
    uint32_t seed = 2166136261u;
    if (weather_init_)
        for (int c = 0; c < 3; c++)
            for (float f : {weather_.zenith[c], weather_.horizon[c]}) seed = (seed ^ uint32_t(std::clamp(f, 0.0f, 1.0f) * 12.0f)) * 16777619u;
    if (seed != wind_seed_) {
        if (seed != wind_seed_next_) wind_seed_next_ = seed, wind_seed_frames_ = 0;
        if (first || ++wind_seed_frames_ > 120) wind_seed_ = seed;
    }
    const float sky = weather_init_ ? weather_.wind : float(app::Get().water_wind);
    const app::Settings& ws = app::Get();
    wind_.Update(std::fmod(anim_seconds_, 6283.185307179586), level_wind_, sky, wind_seed_, float(ws.wind_strength) * 0.01f,
                 float(ws.wind_variation) * 0.01f, float(ws.wind_gusts) * 0.01f);
    // the wind's direction on screen (the trees sway along it), from the last camera known
    {
        float cvp[16], cinv[16], ceye[3], right[3], up[3], fwd[3];
        if (WorldCamera(cvp, cinv, ceye)) {
            CameraBasis(cinv, ceye, right, up, fwd);
            wind_screen_[0] = wind_.Dir()[0] * right[0] + wind_.Dir()[1] * right[2];
            wind_screen_[1] = wind_.Dir()[0] * up[0] + wind_.Dir()[1] * up[2];
        }
    }
    const double now = anim_seconds_;
    // the explosions: each shock (0.7 s) kept as a blast for 4 s, by its birth on the animation clock
    for (const Shock& sk : shocks_) {
        const double birth = now - sk.age;
        const float size = std::clamp(sk.size, 1.0f, 40.0f);
        bool known = false;
        for (GrassBlast& gb : grass_blasts_) {
            float d2 = 0;
            for (int c = 0; c < 3; c++) d2 += (gb.pos[c] - sk.pos[c]) * (gb.pos[c] - sk.pos[c]);
            if (std::fabs(gb.birth - birth) < 0.5 && d2 < (size * 2 + 5) * (size * 2 + 5)) {
                known = true;
                gb.size = std::max(gb.size, size);
                break;
            }
        }
        if (!known && grass_blasts_.size() < grass::kBlasts)
            grass_blasts_.push_back({{sk.pos[0], sk.pos[1], sk.pos[2]}, size, birth});
    }
    std::erase_if(grass_blasts_, [&](const GrassBlast& gb) { return now - gb.birth > 4.0 || gb.birth > now + 1.0; });
    // the clouds (and the mist the sky marches with them) drift with the wind aloft: a little faster than at the
    // ground and veered 17 degrees, moved on by the frame's time so a change of direction or speed does not jump
    const double step = wind_anim_ < 0 ? 0.0 : std::clamp(now - wind_anim_, 0.0, 0.25);
    wind_anim_ = now;
    const float aloft = wind_.Angle() + 0.3f, cloud_speed = std::clamp(wind_.Speed() * 1.35f, 4.0f, 45.0f);
    cloud_dir_[0] = std::cos(aloft), cloud_dir_[1] = std::sin(aloft);
    for (int k = 0; k < 2; k++) {
        cloud_off_[k] = std::fmod(cloud_off_[k] + cloud_dir_[k] * cloud_speed * step, 40000.0);
        if (cloud_off_[k] < 0) cloud_off_[k] += 40000.0;
    }
}

// after the world, before the ray traced shadows and the upscale: the mask into the world field, then the blades from
// the field by mesh shaders (grass_blades.h)
void D3D12Backend::GrassApply() {
    SpanScope span_{this, "grass"};
    grass_frame_.applied = true;
    const app::Settings& st = app::Get();
    if (!st.ground_cover || !(st.grass_blades || st.moss_blades) || !grass_tex_ || !grass_flag_ || grass_failed_) return;
    Target* rt = FindTarget(grass_frame_.rt, false);
    Target* ds = FindTarget(grass_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res || rt->w != grass_w_ || rt->h != grass_h_ || ds->w != rt->w || ds->h != rt->h)
        return;
    float vp[16], inv[16], eye[3];
    if (!WorldCamera(vp, inv, eye) || !GrassInit()) return;
    ID3D12PipelineState* pso = GrassPipeline(rt->fmt, false);
    ID3D12PipelineState* pso_edges = pso ? GrassPipeline(rt->fmt, true) : nullptr;
    ID3D12PipelineState* spso = pso_edges ? GrassPipeline(rt->fmt, false, true) : nullptr;
    ID3D12PipelineState* spso_edges = spso ? GrassPipeline(rt->fmt, true, true) : nullptr;
    if (!pso || !pso_edges || !spso || !spso_edges) return;
    // a pixel's angle: one pixel up from the screen's middle
    auto unproject = [&](float x, float y, float out[3]) {
        float hv[4] = {x, y, 0.5f, 1};
        float q[4];
        for (int r = 0; r < 4; r++) q[r] = inv[r * 4] * hv[0] + inv[r * 4 + 1] * hv[1] + inv[r * 4 + 2] * hv[2] + inv[r * 4 + 3];
        for (int r = 0; r < 3; r++) out[r] = q[r] / q[3];
    };
    float c0[3], cy[3];
    unproject(0, 0, c0);
    unproject(0, 2.0f / float(rt->h), cy);
    float span = 0, depth = 0;
    for (int c = 0; c < 3; c++) span += (cy[c] - c0[c]) * (cy[c] - c0[c]), depth += (c0[c] - eye[c]) * (c0[c] - eye[c]);
    if (!(depth > 1e-8f) || !(span > 0)) return;
    grass_timer_.Begin(cl_.Get(), uint32_t(frame_));
    grass_timed_ = true;
    TimerEnd time_grass{grass_timer_, cl_.Get()};
    const float pixel = std::sqrt(span / depth);
    // the load guard: the latest measured grass time (a few frames old). Long for a while: a step down (fewer blades,
    // nearer); very long once (a frame near the driver's timeout): straight to the least; short enough that the step
    // above would still fit for 5 s: a step back up
    static constexpr float kGrassLoads[] = {1.0f, 0.7f, 0.5f, 0.35f, 0.25f, 0.18f, 0.12f};
    static constexpr uint32_t kGrassSteps = uint32_t(std::size(kGrassLoads));
    static constexpr float kGrassBudget = 8.0f, kGrassPanic = 40.0f;
    if (grass_timer_.Count() != grass_seen_) {
        grass_seen_ = grass_timer_.Count();
        const float ms = grass_timer_.LastMs();
        grass_worst_ms_ = std::max(grass_worst_ms_, ms);
        const uint32_t was = grass_step_;
        if (ms > kGrassPanic) grass_step_ = kGrassSteps - 1;
        else if (ms > kGrassBudget) {
            grass_under_ = 0;
            if (++grass_over_ >= 8 && grass_step_ + 1 < kGrassSteps) grass_step_++, grass_over_ = 0;
        } else {
            grass_over_ = 0;
            const bool fits = grass_step_ > 0 &&
                              ms * kGrassLoads[grass_step_ - 1] / kGrassLoads[grass_step_] < kGrassBudget * 0.7f;
            if (fits && ++grass_under_ >= 300) grass_step_--, grass_under_ = 0;
            else if (!fits) grass_under_ = 0;
        }
        if (grass_step_ > was) {
            grass_cuts_++;
            if (grass_load_log_ + 600 < presents_ || grass_step_ == kGrassSteps - 1) {
                grass_load_log_ = presents_;
                LOGW("grass: %.1f ms of GPU time (worst %.1f): blades cut to %.0f%% of the settings' to keep the GPU "
                     "from hanging (%u cuts so far)", ms, grass_worst_ms_, kGrassLoads[grass_step_] * 100.0f,
                     grass_cuts_);
            }
        }
    }
    const float load = kGrassLoads[grass_step_];
    // the base cells (24 blades a cell's area, grass_blades.h BladeAt), finer with the density: grass about 60 blades
    // a square unit at 100%, moss about 600 leaves
    const uint32_t gd = std::clamp(st.grass_density, 25u, 800u), md = std::clamp(st.moss_density, 25u, 800u);
    const float grass_cell = 0.63f / std::sqrt(std::max(float(gd) * load, 25.0f) / 100.0f);
    const float moss_cell = 0.2f / std::sqrt(std::max(float(md) * load, 25.0f) / 100.0f);
    const float reach = std::sqrt(load);
    const float grass_far = std::max(float(std::clamp(st.grass_distance, 40u, 10000u)) * reach, 40.0f);
    const float moss_far = std::max(float(std::clamp(st.moss_distance, 10u, 10000u)) * reach, 10.0f);
    // the rings each kind needs: the top one's square reaches past the farthest blade
    auto top_ring = [](float cell, float range) {
        uint32_t L = 0;
        while (L + 1 < grass::kMaxRings && float(grass::kRing) * cell * std::exp2(float(L)) < range * 1.05f) L++;
        return L;
    };
    const uint32_t grass_top = top_ring(grass_cell, grass_far), moss_top = top_ring(moss_cell, moss_far);
    const bool grass_on = st.grass_blades, moss_on = st.moss_blades;
    const float sway = float(st.foliage_sway) * 0.01f;
    WindTick();
    const double t = std::fmod(anim_seconds_, 6283.185307179586);
    const double now = anim_seconds_;
    const uint32_t rows = grass::kHeadRows + kWakeRows;
    Alloc cb = Upload(rows * 16, 256);
    float* p = reinterpret_cast<float*>(cb.cpu);
    std::memset(p, 0, rows * 16);
    std::memcpy(p, vp, sizeof(vp));
    std::memcpy(p + 16, inv, sizeof(inv));
    p[32] = eye[0], p[33] = eye[1], p[34] = eye[2], p[35] = float(t);
    p[36] = float(rt->w), p[37] = float(rt->h), p[38] = 1.0f / float(rt->w), p[39] = 1.0f / float(rt->h);
    p[40] = grass::kFieldTexel, p[41] = float(grass::kFieldN), p[42] = float(grass::kFieldLevels);
    p[43] = float(std::clamp(st.grass_coverage, 50u, 300u)) * 0.01f;
    // kindc: the base cell, the height scale, the farthest blade, on
    p[44] = grass_cell, p[45] = float(std::clamp(st.grass_height, 25u, 1500u)) * 0.01f;
    p[46] = grass_far, p[47] = grass_on ? 1.0f : 0.0f;
    p[48] = moss_cell, p[49] = float(std::clamp(st.moss_height, 25u, 1500u)) * 0.01f;
    p[50] = moss_far, p[51] = moss_on ? 1.0f : 0.0f;
    // windc, wind2: the direction, the speed, the sway; the gusts' fronts' speed, a pixel's angle, the blasts
    p[52] = wind_.Dir()[0], p[53] = wind_.Dir()[1], p[54] = wind_.Speed(), p[55] = sway;
    p[56] = std::max(4.0f, wind_.Speed() * 1.6f), p[57] = pixel, p[58] = float(grass_blasts_.size()), p[59] = wind_.Variation();
    if (up_ratio_ > 0 && !up_frame_.applied) p[60] = jitter_clip_[0], p[61] = jitter_clip_[1];
    // jit.zw: the blades' and the leaves' thickness
    p[62] = float(std::clamp(st.grass_width, 25u, 1000u)) * 0.01f, p[63] = float(std::clamp(st.moss_width, 25u, 1000u)) * 0.01f;
    for (int i = 0; i < WindModel::kGusts; i++) {
        const WindModel::Gust& g = wind_.Gusts()[i];
        p[64 + i * 4] = g.start, p[65 + i * 4] = g.duration, p[66 + i * 4] = g.power, p[67 + i * 4] = g.angle;
    }
    for (size_t i = 0; i < grass_blasts_.size(); i++) {
        const GrassBlast& gb = grass_blasts_[i];
        float* q = p + 76 + i * 8;
        q[0] = gb.pos[0], q[1] = gb.pos[1], q[2] = gb.pos[2], q[3] = gb.size;
        q[4] = float(now - gb.birth);
    }
    // last frame's camera and the time since, for the motion pass (this frame's when the last was not drawn)
    const bool prev_ok = grass_prev_present_ + 1 == presents_ && now > grass_prev_time_ && now - grass_prev_time_ < 0.25;
    std::memcpy(p + 140, prev_ok ? grass_prev_vp_ : vp, sizeof(vp));
    for (int c = 0; c < 3; c++) p[156 + c] = prev_ok ? grass_prev_eye_[c] : eye[c];
    p[159] = prev_ok ? float(now - grass_prev_time_) : 0.0f;
    // rings: a ring's half side, the kinds' top rings, the thinning's start in base cells
    p[160] = float(grass::kRing), p[161] = float(grass_top), p[162] = float(moss_top), p[163] = float(grass::kKeep);
    // fadec: under an upscaler a fading blade dithers (its edge pass is not drawn), the frame for the dither
    p[164] = up_ratio_ > 0 && !up_frame_.applied ? 1.0f : 0.0f, p[165] = float(presents_ % 64);
    // surfc: the frame (24 bits, the surfaces' ages), 1 when they are emptied (with the field)
    p[168] = float(presents_ & 0xFFFFFFu), p[169] = grass_field_reset_ ? 1.0f : 0.0f;
    std::memcpy(grass_prev_vp_, vp, sizeof(vp));
    std::memcpy(grass_prev_eye_, eye, sizeof(eye));
    grass_prev_time_ = now;
    grass_prev_present_ = presents_;
    if (st.effect_wake && wake_frame_ == presents_ + 1 && wake_camera_ok_)
        std::memcpy(p + grass::kHeadRows * 4, wake_c_, sizeof(wake_c_));
    // a jump of the camera (a new level, a cut): the field starts again
    float jump = 0;
    for (int c = 0; c < 3; c++) jump += (eye[c] - grass_field_eye_[c]) * (eye[c] - grass_field_eye_[c]);
    if (jump > 400.0f * 400.0f) grass_field_reset_ = true;
    std::memcpy(grass_field_eye_, eye, sizeof(eye));
    // the mask for the field's pass (and grass_debug), the frame's depth for its check
    uint32_t slot = AllocSrvSlots(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = grass::kMaskFormat;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(grass_tex_.Get(), &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    sv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dev_->CreateShaderResourceView(ds->res.Get(), &sv, Cpu(srv_heap_.Get(), slot + 1, srv_inc_));
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // the field: the keys reset (and the field emptied on a reset), the nearest pixel to each texel's centre found,
    // then that pixel writing it
    Transition(grass_field_.Get(), grass_field_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(grass_best_.Get(), grass_best_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(grass_surf_.Get(), grass_surf_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(grass_surf_tag_.Get(), grass_surf_tag_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(grass_surf_best_.Get(), grass_surf_best_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(grass_tex_.Get(), grass_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto uav_barrier = [&] {
        D3D12_RESOURCE_BARRIER b[5] = {};
        ID3D12Resource* r[5] = {grass_field_.Get(), grass_best_.Get(), grass_surf_.Get(), grass_surf_tag_.Get(),
                                grass_surf_best_.Get()};
        for (int k = 0; k < 5; k++) b[k].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, b[k].UAV.pResource = r[k];
        cl_->ResourceBarrier(5, b);
    };
    cl_->SetComputeRootSignature(grass_cs_root_.Get());
    cl_->SetComputeRootConstantBufferView(0, cb.gpu);
    cl_->SetComputeRootDescriptorTable(1, Gpu(srv_heap_.Get(), slot, srv_inc_));
    cl_->SetComputeRootUnorderedAccessView(2, grass_field_->GetGPUVirtualAddress());
    cl_->SetComputeRootUnorderedAccessView(3, grass_best_->GetGPUVirtualAddress());
    cl_->SetComputeRootUnorderedAccessView(5, grass_surf_->GetGPUVirtualAddress());
    cl_->SetComputeRootUnorderedAccessView(6, grass_surf_tag_->GetGPUVirtualAddress());
    cl_->SetComputeRootUnorderedAccessView(7, grass_surf_best_->GetGPUVirtualAddress());
    const uint32_t texels = grass::kFieldN * grass::kFieldN * grass::kFieldLevels;
    cl_->SetComputeRoot32BitConstant(4, grass_field_reset_ ? 1u : 0u, 0);
    cl_->SetPipelineState(grass_clear_cs_.Get());
    cl_->Dispatch((texels + 63) / 64, 1, 1);
    // the surfaces' keys reset, their stale cells emptied (all on a reset: surfc.y)
    cl_->SetPipelineState(grass_sclear_cs_.Get());
    cl_->Dispatch(grass::kSurfSlots / 64, 1, 1);
    grass_field_reset_ = false;
    uav_barrier();
    cl_->SetPipelineState(grass_field_cs_.Get());
    for (uint32_t pass : {0u, 1u}) {
        cl_->SetComputeRoot32BitConstant(4, pass, 0);
        cl_->Dispatch((rt->w + 7) / 8, (rt->h + 7) / 8, 1);
        uav_barrier();
    }
    // the surfaces: each cell's nearest pixel found (a pass a pixel), then each slot written from it (a pass a slot;
    // grass_blades.h cssurf, cssurfw)
    cl_->SetPipelineState(grass_surf_cs_.Get());
    cl_->Dispatch((rt->w + 7) / 8, (rt->h + 7) / 8, 1);
    uav_barrier();
    cl_->SetPipelineState(grass_surfw_cs_.Get());
    cl_->Dispatch(grass::kSurfSlots / 64, 1, 1);
    uav_barrier();
    // the field checked against what the frame shows: ground seen through is emptied (grass_blades.h csvalid), the
    // surfaces too (cssvalid)
    cl_->SetPipelineState(grass_valid_cs_.Get());
    cl_->Dispatch((texels + 63) / 64, 1, 1);
    cl_->SetPipelineState(grass_svalid_cs_.Get());
    cl_->Dispatch(grass::kSurfSlots / 64, 1, 1);
    uav_barrier();
    Transition(grass_field_.Get(), grass_field_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(grass_surf_.Get(), grass_surf_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    // the blades and leaves, depth tested and written into the world: moss first, under the grass
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    Transition(grass_flag_.Get(), grass_flag_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh[2] = {View(*rt), Cpu(rtv_heap_.Get(), kGrassFlagRtv, rtv_inc_)};
    D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), ds->view, dsv_inc_);
    const float zero[4] = {0, 0, 0, 0};
    cl_->ClearRenderTargetView(rh[1], zero, 0, nullptr);
    cl_->OMSetRenderTargets(2, rh, FALSE, &dh);
    SetFullViewport(rt->w, rt->h);
    cl_->SetGraphicsRootSignature(grass_root_.Get());
    cl_->SetGraphicsRootDescriptorTable(3, Gpu(srv_heap_.Get(), slot, srv_inc_));
    // solid, then the soft edges over it. Not under an upscaler: it smooths the edges itself from the frames' jitter,
    // and the edges blended in shimmered in its history
    const bool upscaling = up_ratio_ > 0 && !up_frame_.applied;
    for (int pass = 0; pass < 2; pass++) {
        if (upscaling && pass == 1) continue;
        GrassDispatch(cb.gpu, grass_on, moss_on, grass_top, moss_top, pass ? pso_edges : pso, pass ? spso_edges : spso);
    }
    // grass_debug: the field over the world (grass_blades.h psdebug)
    if (st.grass_debug && !grass_debug_failed_) {
        if (!grass_debug_pso_) {
            uint64_t hv, hp;
            const std::string src = GrassSource();
            ID3DBlob* vs = Compile(src, "vsdebug", "vs_5_0", hv);
            ID3DBlob* ps = Compile(src, "psdebug", "ps_5_0", hp);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            if (vs && ps) {
                d = FullScreenPipelineDesc(vs, ps, rt->fmt);
                d.pRootSignature = grass_root_.Get();
                D3D12_RENDER_TARGET_BLEND_DESC& bl = d.BlendState.RenderTarget[0];
                bl.BlendEnable = TRUE;
                bl.SrcBlend = D3D12_BLEND_SRC_ALPHA, bl.DestBlend = D3D12_BLEND_INV_SRC_ALPHA, bl.BlendOp = D3D12_BLEND_OP_ADD;
                bl.SrcBlendAlpha = D3D12_BLEND_ZERO, bl.DestBlendAlpha = D3D12_BLEND_ONE, bl.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                bl.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
            }
            if (!vs || !ps || FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&grass_debug_pso_)))) {
                LOGW("grass: the field's debug view failed");
                grass_debug_failed_ = true;
            }
        }
        if (grass_debug_pso_) {
            cl_->OMSetRenderTargets(1, &rh[0], FALSE, nullptr);
            cl_->SetPipelineState(grass_debug_pso_.Get());
            cl_->SetGraphicsRootConstantBufferView(0, cb.gpu);
            cl_->SetGraphicsRootShaderResourceView(1, grass_field_->GetGPUVirtualAddress());
            cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cl_->DrawInstanced(3, 1, 0, 0);
        }
    }
    rendered_.grass = true;
    grass_flag_frame_ = frame_;
    grass_motion_ = {presents_, cb.gpu, ds->res.Get(), grass_on, moss_on, grass_top, moss_top, slot};
    // the console path binds everything again
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

void D3D12Backend::GrassFlagView(D3D12_CPU_DESCRIPTOR_HANDLE cpu, uint32_t w, uint32_t h) {
    const bool have = grass_flag_ && grass_flag_frame_ == frame_ && grass_w_ == w && grass_h_ == h;
    if (have) Transition(grass_flag_.Get(), grass_flag_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = kGrassFlagFormat;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(have ? grass_flag_.Get() : nullptr, &sv, cpu);
}

// the blades' motion (grass_blades.h msmain with MOTION, psmotion) over the camera's, into the upscalers' motion
// target at w x h: the frame's grass drawn again, depth tested against itself (a little bias) and not written
void D3D12Backend::GrassMotion(Target& ds, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h) {
    if (grass_motion_.frame != presents_ || grass_motion_.depth != ds.res.Get() || ds.w != w || ds.h != h ||
        grass_failed_ || grass_motion_failed_ || !grass_root_ || !grass_field_)
        return;
    grass_motion_.frame = ~0ull;
    if (!grass_motion_pso_) {
        // the stages the blades' worker compiled with theirs (GrassBlobsReady: in before any blades are drawn)
        if (!grass_blobs_ready_) return;
        ID3DBlob* as = grass_blobs_[0].Get();
        ID3DBlob* ms = grass_blobs_[4].Get();
        ID3DBlob* ps = grass_blobs_[5].Get();
        if (as && ms && ps) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(ps, ps, DXGI_FORMAT_R16G16_FLOAT);
            d.pRootSignature = grass_root_.Get();
            d.DepthStencilState.DepthEnable = TRUE;
            d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;  // reversed
            d.RasterizerState.DepthBias = 16;
            d.RasterizerState.SlopeScaledDepthBias = 0.5f;
            d.DSVFormat = kDepthFormat;
            grass_motion_pso_ = MeshPipeline(d, as, ms);
            // the surfaces' blades' too (none of theirs in the motion when it cannot be made)
            if (grass_blobs_[6] && grass_blobs_[8])
                grass_motion_surf_pso_ = MeshPipeline(d, grass_blobs_[6].Get(), grass_blobs_[8].Get());
        }
        if (!grass_motion_pso_) {
            LOGW("grass: the motion pass failed: the blades' sway is left out of the upscaler's motion");
            grass_motion_failed_ = true;
            return;
        }
        LOGR("grass: the blades' own motion goes to the upscaler");
    }
    SpanScope span_{this, "grass motion"};
    Transition(ds.res.Get(), ds.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    Transition(grass_field_.Get(), grass_field_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(grass_surf_.Get(), grass_surf_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(grass_tex_.Get(), grass_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), ds.view, dsv_inc_);
    cl_->OMSetRenderTargets(1, &rtv, FALSE, &dh);
    SetFullViewport(w, h);
    cl_->SetGraphicsRootSignature(grass_root_.Get());
    cl_->SetGraphicsRootDescriptorTable(3, Gpu(srv_heap_.Get(), grass_motion_.srv, srv_inc_));
    GrassDispatch(grass_motion_.cb, grass_motion_.grass, grass_motion_.moss, grass_motion_.grass_top,
                  grass_motion_.moss_top, grass_motion_pso_.Get(), grass_motion_surf_pso_.Get());
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// the effects' motion: the particles drawn before the upscale this frame (the captured game particles, the GPU
// particles' blended ones) and a disc for each Effekseer effect playing, drawn again into the upscaler's motion target
// at w x h over the scene's motion, depth tested against the scene and weighted by the reactive mask (how much the
// effects changed each pixel): smoke, fire and explosions moved by the frame generator and the upscaler as they move
// at their own depth. Without it their pixels moved as the ground or sky behind them did: every in-between frame
// put them in the wrong place (smooth play, juddering effects)
void D3D12Backend::EffectsMotion(Target& ds, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h,
                                 const float to_prev[16]) {
    if (mp_motion_.frame != presents_ || mp_motion_.w != w || mp_motion_.h != h || ds.w != w || ds.h != h ||
        mp_motion_failed_ || mp_failed_ || !mp_root_ || !up_reactive_.res)
        return;
    mp_motion_.frame = ~0ull;
    constexpr DXGI_FORMAT kMv = DXGI_FORMAT_R16G16_FLOAT;
    ID3D12PipelineState* pq = ModernPipeline(8, kMv);
    ID3D12PipelineState* pg = pq ? ModernPipeline(9, kMv) : nullptr;
    ID3D12PipelineState* pe = pg ? ModernPipeline(10, kMv) : nullptr;
    if (!pe) return;
    if (!mp_motion_logged_) {
        mp_motion_logged_ = true;
        LOGR("modern particles: the effects' own motion goes to the upscaler and the frame generator");
    }
    SpanScope span_{this, "effects motion"};
    const app::Settings& st = app::Get();
    std::vector<effekseer::Spot> spots;
    if (efk_ && st.effekseer_effects) efk_->Spots(spots);
    std::vector<modern_particles::Emitter> se(spots.size());
    for (size_t i = 0; i < spots.size(); i++) {
        for (int r = 0; r < 3; r++) se[i].pos[r] = spots[i].pos[r];
        se[i].size = spots[i].radius;
    }
    // the particles' constants, with this frame's clip space to last frame's (the upscaler's) as pvp, the jitter as
    // wind.xy, the frame's step as sim.x and the blended list (misc.w)
    const uint32_t rows = modern_particles::kHeadRows + kWakeRows;
    if (mp_motion_.cb.size() < size_t(rows) * 4) return;
    Alloc cb = Upload(rows * 16, 256);
    float* p = reinterpret_cast<float*>(cb.cpu);
    std::memcpy(p, mp_motion_.cb.data(), rows * 16);
    std::memcpy(p + 216, to_prev, 16 * sizeof(float));
    p[56] = jitter_clip_[0], p[57] = jitter_clip_[1], p[58] = p[59] = 0;
    p[60] = float(std::min(anim_dt_, 0.1));
    p[79] = 1;
    Alloc spot_buf = Upload(std::max<size_t>(se.size(), 1) * sizeof(modern_particles::Emitter), 256);
    if (!se.empty()) std::memcpy(spot_buf.cpu, se.data(), se.size() * sizeof(modern_particles::Emitter));
    // the views: a null depth (t0), then each captured batch's texture with the reactive mask (t3, t4), then a null
    // one with it (the GPU particles', the discs')
    const uint32_t nb = uint32_t(mp_batches_.size());
    const uint32_t slot = AllocSrvSlots(1 + 2 * (nb + 1));
    auto srv = [&](uint32_t at, ID3D12Resource* r, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = fmt;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(r, &sv, Cpu(srv_heap_.Get(), slot + at, srv_inc_));
    };
    srv(0, nullptr, DXGI_FORMAT_R32_FLOAT);
    for (uint32_t i = 0; i < nb; i++) {
        dev_->CreateShaderResourceView(mp_batches_[i].tex.Get(), &mp_batches_[i].sv, Cpu(srv_heap_.Get(), slot + 1 + 2 * i, srv_inc_));
        srv(2 + 2 * i, up_reactive_.res.Get(), DXGI_FORMAT_R8_UNORM);
    }
    srv(1 + 2 * nb, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    srv(2 + 2 * nb, up_reactive_.res.Get(), DXGI_FORMAT_R8_UNORM);
    Transition(ds.res.Get(), ds.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    Transition(up_reactive_.res.Get(), up_reactive_.state,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), ds.view, dsv_inc_);
    cl_->OMSetRenderTargets(1, &rtv, FALSE, &dh);
    SetFullViewport(w, h);
    cl_->SetGraphicsRootSignature(mp_root_.Get());
    cl_->SetGraphicsRootConstantBufferView(0, cb.gpu);
    const bool gpu = mp_motion_.gpu && mp_parts_ && mp_lists_ && mp_args_;
    cl_->SetGraphicsRootShaderResourceView(1, gpu ? mp_motion_.parts : mp_motion_.quads);
    cl_->SetGraphicsRootShaderResourceView(2, gpu ? mp_motion_.lists : mp_motion_.quads);
    cl_->SetGraphicsRootShaderResourceView(3, mp_motion_.quads);
    cl_->SetGraphicsRootShaderResourceView(4, spot_buf.gpu);
    cl_->SetGraphicsRootDescriptorTable(5, Gpu(srv_heap_.Get(), slot, srv_inc_));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (nb) {
        cl_->SetPipelineState(pq);
        for (uint32_t i = 0; i < nb; i++) {
            cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + 1 + 2 * i, srv_inc_));
            cl_->DrawInstanced(mp_batches_[i].count, 1, mp_batches_[i].first, 0);
        }
    }
    cl_->SetGraphicsRootDescriptorTable(6, Gpu(srv_heap_.Get(), slot + 1 + 2 * nb, srv_inc_));
    if (gpu) {
        cl_->SetPipelineState(pg);
        cl_->ExecuteIndirect(mp_draw_sig_.Get(), 1, mp_args_.Get(), 16, nullptr, 0);
    }
    if (!se.empty()) {
        cl_->SetPipelineState(pe);
        cl_->DrawInstanced(6, uint32_t(se.size()), 0, 0);
    }
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// a game droplet draw, skipped: how wet it says the lens is, from its fade (vertex alpha) and its number of drops
void D3D12Backend::LensDroplets(const Assembled& a) {
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    if (!n) return;
    double sum = 0;
    uint32_t got = 0;
    for (uint32_t i = 0, step = std::max(n / 32, 1u); i < n; i += step) {
        int64_t v = i;
        if (a.index_count)
            v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                  : static_cast<const uint32_t*>(a.index_src)[i]) + a.base_vertex;
        float col[4];
        if (v >= 0 && ReadVertexColour(a, uint32_t(v), col)) {
            sum += col[3];
            got++;
        }
    }
    float alpha = got ? float(sum / got) : 0.6f;
    float drops = float(n) / 6.0f;  // two triangles a drop
    lens_game_ = std::clamp(std::max(lens_game_, alpha * std::min(1.0f, 0.25f + drops / 10.0f)), 0.0f, 1.0f);
}

// after the upscale, before the HUD: water on the lens, from the game's droplets and the spray the camera flies through
void D3D12Backend::LensApply() {
    SpanScope span_{this, "lens"};
    spray_frame_.lens = true;
    const app::Settings& st = app::Get();
    if (!st.lens_water) return;
    float dt = float(anim_dt_);
    float vp[16], inv[16], eye[3];
    bool cam = WorldCamera(vp, inv, eye);
    if (cam) {
        if (lens_have_eye_) {
            float dx = eye[0] - lens_eye_[0], dy = eye[1] - lens_eye_[1], dz = eye[2] - lens_eye_[2];
            float v = std::sqrt(dx * dx + dy * dy + dz * dz) / std::max(dt, 1e-3f);
            if (v < 400.0f) lens_speed_ += (v - lens_speed_) * 0.1f;  // more: a cut
        }
        std::memcpy(lens_eye_, eye, sizeof(lens_eye_));
        lens_have_eye_ = true;
    }
    float speed = std::clamp(lens_speed_ / 90.0f, 0.0f, 1.0f);
    float add = std::max(lens_game_last_, cam && st.water_spray ? spray_.AtEye(eye) : 0.0f);
    add = std::max(add, rain_amount_ * 0.12f);  // rain keeps the lens wet
    // a splash, a sheet of water: only a sudden soaking (into a wave, a plane hitting the sea), not each frame of
    // skimming through spray, which had kept a blur over the whole screen for seconds
    if (add > 0.5f && add > lens_add_last_ + 0.25f && lens_fresh_ < 0.1f) lens_fresh_ = std::min(add, 0.8f);
    lens_add_last_ = lens_add_last_ + (add - lens_add_last_) * std::min(1.0f, dt * 4.0f);
    lens_wet_ = std::min(1.0f, lens_wet_ + add * dt * 1.2f);
    lens_wet_ *= std::exp(-dt * (0.25f + 0.9f * speed));  // dries, and the airflow clears it faster at speed
    lens_fresh_ *= std::exp(-dt / 0.3f);
    if (lens_wet_ < 0.01f && lens_fresh_ < 0.01f) return;
    if (st.lens_water_density == 0 && lens_fresh_ < 0.01f) return;
    Target* rt = FindTarget(spray_frame_.rt, false);
    if (!rt || !rt->res) return;
    Resolve(*rt);
    ID3D12Resource* colour = Feedback(*rt);
    if (!colour) return;
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    float p[16] = {};
    p[0] = 1.0f / float(rt->w), p[1] = 1.0f / float(rt->h), p[2] = app::PresentAspect();
    p[3] = float(std::fmod(anim_seconds_, 1000.0));
    p[4] = lens_wet_, p[5] = lens_fresh_, p[6] = speed;
    p[7] = float(st.lens_water_density) / 100.0f;
    if (cam) {  // the sun on screen, for the beads' highlights
        const float* sd = spray_frame_.sun;
        float v[4] = {eye[0] + sd[0] * 1e4f, eye[1] + sd[1] * 1e4f, eye[2] + sd[2] * 1e4f, 1};
        float c[4];
        for (int r = 0; r < 4; r++) c[r] = vp[r * 4] * v[0] + vp[r * 4 + 1] * v[1] + vp[r * 4 + 2] * v[2] + vp[r * 4 + 3];
        if (c[3] > 0) {
            float x = c[0] / c[3] * 0.5f + 0.5f, y = 0.5f - c[1] / c[3] * 0.5f;
            p[8] = x, p[9] = y;
            p[10] = (x > -0.3f && x < 1.3f && y > -0.3f && y < 1.3f) ? 1.0f : 0.0f;
        }
    }
    for (int c = 0; c < 3; c++) p[12 + c] = std::pow(std::clamp(spray_frame_.sun_col[c], 0.0f, 1.0f), 2.2f);
    ID3D12Resource* srcs[3] = {colour, nullptr, nullptr};
    DXGI_FORMAT fmts[3] = {rt->fmt, kBgra, kBgra};
    PassN(kLensHlsl, "psmain", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 16, -1);
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// ------------------------------------------------------------ camera effects (gpu/post_fx.h)

bool D3D12Backend::PostFxWanted() const {
    const app::Settings& st = app::Get();
    return (st.modern_sky && kernel::g_level_lightning.load()) || st.motion_blur || st.bloom || st.lens_flare || st.auto_exposure || st.contrails || st.god_rays ||
           st.smoke_lighting || st.surface_detail || st.depth_of_field || st.rain != "off" || st.exhaust_haze ||
           st.film_look != "off" || st.film_grain || st.vignette || st.region_grade || st.lens_softness ||
           st.shockwaves || st.material_maps || st.pom;
}

// a world draw: the frame's targets, and the sun, its colour and the ambient the title keeps in c4 to c6
void D3D12Backend::PostCollect(const State& s, const DrawShaders& sh) {
    if (!PostFxWanted()) return;
    const Target* rt = bound_rt_;
    if (!rt || !bound_ds_ || rt == up_swapped_ || rt->gw != guest_w_ || rt->gh != guest_h_ || !s.rs[kRsZEnable]) return;
    if (!post_frame_.have) {
        post_frame_.have = true;
        post_frame_.rt = s.rt;
        post_frame_.zs = s.zs;
    }
    if (sh.prog) {
        for (int c = 0; c < 3; c++) {
            post_frame_.sun[c] = s.vsc[size_t(96 + 4)][size_t(c)];
            post_frame_.sun_col[c] = s.vsc[size_t(96 + 5)][size_t(c)];
            post_frame_.ambient[c] = s.vsc[size_t(96 + 6)][size_t(c)];
        }
    }
}

// after the world's other passes and the upscale, before the lens water and the HUD: the contrails, the motion
// blur, then the bloom, god rays, lens flare and exposure in one composite
// the planes' wakes: each one's path of the last kLife seconds as segments of the air it stirred, for the next
// frame's blended effects (smoke, fire, explosions, dust, spray, cloud puffs). Kept to the kWakeSegs that matter most:
// the fast and recent near the camera, and more those through smoke or fire
size_t D3D12Backend::CraftSnapshot() {
    if (craft_snapshot_present_ != presents_) {
        craft_snapshot_present_ = presents_;
        SpanScope span_{this, "aircraft snapshot"};
        craft_snapshot_count_ = g_craft_source ? std::min(g_craft_source(craft_snapshot_.data(), craft_snapshot_.size()),
                                                         craft_snapshot_.size()) : 0;
    }
    return craft_snapshot_count_;
}

void D3D12Backend::PrepareAirWake(const float vp[16], const float eye[3]) {
    wake_camera_ok_ = false;
    const int offsets[3] = {0,4,12};
    float lens[3] = {};
    for (int a=0; a<3; ++a) {
        for (int k=0; k<3; ++k) lens[a] += vp[offsets[a]+k]*vp[offsets[a]+k];
        lens[a] = std::sqrt(lens[a]);
        if (!std::isfinite(lens[a]) || lens[a]<1e-5f || !std::isfinite(eye[a])) return;
    }
    std::memset(wake_camera_,0,sizeof(wake_camera_));
    wake_camera_[0][0]=1.f/lens[0]; wake_camera_[0][1]=1.f/lens[1]; wake_camera_[0][2]=1.f/lens[2];
    for (int a=0; a<3; ++a) for(int k=0;k<3;++k)
        wake_camera_[3+a][k]=vp[offsets[a]+k]/lens[a];
    for(int a=3;a<6;++a) for(int b=a+1;b<6;++b) {
        float d=0;for(int k=0;k<3;++k)d+=wake_camera_[a][k]*wake_camera_[b][k];
        if (std::fabs(d)>.12f) return; // reject orthographic/skewed special draws
    }
    wake_camera_ok_=true;
    if (wake_updated_!=presents_) UpdateWakes(eye,float(std::clamp(anim_dt_,1e-3,0.1)));
    else if (wake_frame_==presents_+1) std::copy_n(eye,3,wake_c_[0]);
}

// Observe a bounded set of elevated, opaque rigid draws for airships/sky assets
// that are not exposed by the title's unit reader. Never infer motion from the camera.
void D3D12Backend::AirAssetCollect(const State& s,const Assembled& a) {
    if (!app::Get().effect_wake || !app::Get().air_asset_wakes || !wake_camera_ok_ || wake_updated_!=presents_ ||
        !s.streams[0].vb || !a.index_count || !a.index_src || !(a.regs&1)) return;
    const float p[3]={s.vsc[110][3],s.vsc[111][3],s.vsc[112][3]};
    if (!(p[1]>12.f && p[1]<10000.f)) return;
    float d2=0; for(int k=0;k<3;++k) d2+=(p[k]-wake_c_[0][k])*(p[k]-wake_c_[0][k]);
    if (!(d2<450.f*450.f)) return; // only near-camera assets; known units have the normal range
    const uint64_t key=(uint64_t(s.streams[0].vb)<<32)|s.index_buffer;
    if (air_assets_.ObserveKnown(key,p,presents_)) return;
    if(air_collect_frame_!=presents_) {air_collect_frame_=presents_;air_collect_count_=0;}
    if(air_collect_count_>=96) return;
    ++air_collect_count_;
    // Cheap conservative local extent, at most eight position reads. Original
    // geometry is used when available, never a full replacement mesh walk.
    float lo[3]={1e9f,1e9f,1e9f},hi[3]={-1e9f,-1e9f,-1e9f};
    uint32_t got=0;
    const uint32_t step=std::max(1u,(a.index_count+7)/8);
    for(uint32_t i=0;i<a.index_count;i+=step) {
        const int64_t v=int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i] : static_cast<const uint32_t*>(a.index_src)[i])+a.base_vertex;
        float x[3]; if(v<0 || !ReadVertexPosition(a,uint32_t(v),x)) return;
        for(int k=0;k<3;++k) {lo[k]=std::min(lo[k],x[k]);hi[k]=std::max(hi[k],x[k]);} ++got;
    }
    if(got<3) return;
    const float size=std::max({hi[0]-lo[0],hi[1]-lo[1],hi[2]-lo[2]});
    air_assets_.Observe(key,p,size,presents_);
}

void D3D12Backend::UpdateWakes(const float eye[3], float dt) {
    if (wake_updated_ == presents_) return;
    wake_updated_ = presents_;
    air_volume_ = {};
    const int region = kernel::g_level_region.load();
    const double now = anim_seconds_;
    if (wake_time_<0 || now<wake_time_ || now-wake_time_>0.75 || region!=wake_region_) { wakes_.clear(); air_assets_.Clear(); }
    if (wake_time_>=0 && now>wake_time_) dt=float(std::clamp(now-wake_time_,.001,.25));
    wake_time_=now; wake_region_=region;
    constexpr double kLife = 3.5, kStep = 0.15;
    const float strength = float(app::Get().effect_wake) / 100.0f;
    wake_c_[0][3] = 0;
    std::copy_n(eye,3,wake_c_[0]);
    wake_frame_ = 0;
    if (strength <= 0 || !wake_camera_ok_) {
        wakes_.clear(); air_assets_.Clear();
        return;
    }
    const size_t n = CraftSnapshot();
    const auto& cr = craft_snapshot_;
    for (auto& [id, w] : wakes_) w.seen = false;
    auto track=[&](uint64_t id,const float pos[3],float size) {
        const float dx = pos[0]-eye[0], dy = pos[1]-eye[1], dz = pos[2]-eye[2];
        const float range = float(app::Get().effects_distance);
        if (dx*dx+dy*dy+dz*dz > range*range) return;
        WakeTrail& w = wakes_[id];
        w.seen = true;
        if (!w.have && !w.pts.empty()) { w.pts.clear(); std::fill_n(w.vel,3,0.f); }
        float v[3], sp2 = 0;
        for (int c = 0; c < 3; c++) {
            v[c] = w.have ? (pos[c] - w.last[c]) / dt : 0.0f;
            sp2 += v[c] * v[c];
        }
        if (w.have && sp2 > 600.0f * 600.0f) {  // a jump: a respawn, or the camera's unit changed
            w.pts.clear();
            for (float& x : w.vel) x = 0;
        } else if (w.have) {
            for (int c = 0; c < 3; c++) w.vel[c] += (v[c] - w.vel[c]) * std::min(1.0f, dt * 8.0f);
        }
        for (int c = 0; c < 3; c++) w.last[c] = pos[c];
        w.have = true;
        w.size = std::clamp(size,0.f,160.f);
        float speed = std::sqrt(w.vel[0] * w.vel[0] + w.vel[1] * w.vel[1] + w.vel[2] * w.vel[2]);
        if (!w.pts.empty() && now < w.pts.back().t) w.pts.clear();  // the clock went back (a new level)
        if (!w.pts.empty() && speed < 1.0f) {
            // A stationary object is not a source; existing segments decay.
        } else if (w.pts.empty() || now - w.pts.back().t >= kStep)
            w.pts.push_back({{pos[0], pos[1], pos[2]}, speed, now});
        while (!w.pts.empty() && now - w.pts.front().t > kLife) w.pts.pop_front();
    };
    for(size_t i=0;i<n;++i) track(cr[i].id,cr[i].pos,cr[i].size);
    if (!app::Get().air_asset_wakes) air_assets_.Clear();
    auto assets=air_assets_.Finish(presents_,dt);
    std::sort(assets.begin(),assets.end(),[](const auto& a,const auto& b){return a.size==b.size ? a.id<b.id : a.size>b.size;});
    std::vector<airflow::Assets::Sample> selected;
    for(const auto& a:assets) {
        auto close=[&](const float p[3],float size) {
            float d=0; for(int k=0;k<3;++k) d+=(p[k]-a.pos[k])*(p[k]-a.pos[k]);
            const float r=std::clamp(.55f*(size+a.size),8.f,80.f);return d<r*r;
        };
        bool duplicate=false;
        for(size_t i=0;i<n && !duplicate;++i) duplicate=close(cr[i].pos,cr[i].size);
        for(const auto& b:selected) if(close(b.pos,b.size)) {duplicate=true;break;}
        if(!duplicate) {selected.push_back(a);track((1ull<<63)|a.id,a.pos,a.size);}
    }
    for (auto it=wakes_.begin();it!=wakes_.end();) {
        auto& w=it->second;
        if (!w.seen) {
            w.have=false;
            while (!w.pts.empty() && now-w.pts.front().t>kLife) w.pts.pop_front();
        }
        it=(!w.seen && w.pts.size()<2) ? wakes_.erase(it) : std::next(it);
    }

    auto ease = [](float a, float b, float x) {
        float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
        return t * t * (3 - 2 * t);
    };
    struct Seg {
        float score;
        uint64_t id;
        float row[3][4];
    };
    static std::vector<Seg> segs;
    segs.clear();
    for (auto& [id, w] : wakes_) {
        // the air it stirs: about its wingspan across, wider as it spreads. Its trail's segments, and the stretch from
        // the last of them to the plane now (felt at once as it passes, not a fifth of a second later)
        float base = airflow::Radius(w.size,0);
        const float live_speed = std::sqrt(w.vel[0] * w.vel[0] + w.vel[1] * w.vel[1] + w.vel[2] * w.vel[2]);
        const bool live = w.seen && w.have && !w.pts.empty();
        for (size_t j = 1; j < w.pts.size() + (live ? 1 : 0); j++) {
            const WakePoint& p0 = w.pts[j - 1];
            const WakePoint p1 = j < w.pts.size() ? w.pts[j] : WakePoint{{w.last[0], w.last[1], w.last[2]}, live_speed, now};
            float age = float(now - p1.t);
            float sf = airflow::SpeedFactor(p1.speed,w.size);
            if (sf < 0.025f) continue;
            // nothing on the plane itself: stirred once it is past, strongest about a second on, settling at the end
            float env = airflow::Envelope(age);
            if (env < 0.02f) continue;
            float seg[3], mid[3], de = 0, l2 = 0;
            for (int c = 0; c < 3; c++) {
                seg[c] = p1.pos[c] - p0.pos[c];
                mid[c] = (p0.pos[c] + p1.pos[c]) * 0.5f;
                de += (mid[c] - eye[c]) * (mid[c] - eye[c]);
                l2 += seg[c] * seg[c];
            }
            if (l2 < 1e-4f || l2 > 120.0f*120.0f) continue;
            de = std::sqrt(de);
            if (de > float(app::Get().effects_distance)) continue;
            float R = airflow::Radius(w.size,age);
            float k = sf * env * strength;
            Seg s{};
            s.id = id;
            s.row[0][0] = p0.pos[0], s.row[0][1] = p0.pos[1], s.row[0][2] = p0.pos[2], s.row[0][3] = R;
            s.row[1][0] = seg[0], s.row[1][1] = seg[1], s.row[1][2] = seg[2];
            s.row[1][3] = std::min(base * 1.0f * k, R * 0.9f);       // pushed out from the path
            s.row[2][0] = std::min(1.4f * k * (0.35f + 0.65f * ease(0.0f, 1.2f, age)), 1.8f);  // swirled around it
            s.row[2][1] = base * 0.4f * k;                                   // drawn along it
            s.row[2][2] = std::min(.85f,.85f*k);                             // its middle cleared
            s.row[2][3] = age;                                               // its turbulence rolls on with it
            // Prefer recent, close, substantial wakes. Avoid scanning all effects for every trail segment.
            s.score = env * sf * (0.7f + std::min(base,65.f)/65.f) / (1 + de / 300.0f);
            segs.push_back(s);
        }
    }
    const uint32_t budget=std::clamp(app::Get().air_wake_budget,4u,airflow::kMax);
    std::sort(segs.begin(),segs.end(),[](const Seg& x,const Seg& y){
        return x.score==y.score ? x.id<y.id : x.score>y.score;
    });
    // Share the bounded budget across nearby movers instead of allowing one
    // fast aircraft to consume the entire cloud/particle wake field.
    std::unordered_map<uint64_t,uint32_t> taken;
    for (const Seg& seg:segs) {
        if (air_volume_.Count()>=budget) break;
        if (taken[seg.id]>=4) continue;
        if (air_volume_.Add(seg.row)) ++taken[seg.id];
    }
    const size_t count=air_volume_.Count();
    std::memset(wake_c_,0,sizeof(wake_c_));
    for (size_t i=0;i<count;++i) std::memcpy(wake_c_[1+3*i],air_volume_.rows[i],sizeof(air_volume_.rows[i]));
    std::memcpy(wake_c_[kWakeRows-2],air_volume_.lo,16);
    std::memcpy(wake_c_[kWakeRows-1],air_volume_.hi,16);
    wake_c_[0][0] = eye[0], wake_c_[0][1] = eye[1], wake_c_[0][2] = eye[2];
    wake_c_[0][3] = float(count);
    rendered_.air_wakes = uint32_t(count);
    wake_segs_seen_ = std::max(wake_segs_seen_, uint32_t(count));
    wake_frame_ = presents_ + 1;
    if (presents_%600==0) LOGR("airflow field: %zu unit snapshots, %zu moving scenery emitters, %zu active capsules (budget %u)",n,selected.size(),count,budget);
}

void D3D12Backend::PostFxApply() {
    SpanScope span_{this, "camera effects"};
    post_frame_.applied = true;
    const app::Settings& st = app::Get();
    if (!PostFxWanted()) return;
    Target* rt = FindTarget(post_frame_.rt, false);
    Target* ds = FindTarget(post_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res) return;
    if (rt != up_swapped_ && (rt->w != ds->w || rt->h != ds->h)) return;  // upscaled, the depth stays at the render size
    float vp[16], inv[16], eye[3];
    if (!WorldCamera(vp, inv, eye)) return;
    post_timer_.Begin(cl_.Get(),uint32_t(frame_));
    post_timed_=true; TimerEnd time_post{post_timer_,cl_.Get()};
    const float dt = float(std::clamp(anim_dt_, 1e-3, 0.1));
    const float sx = float(ds->w) / float(rt->w), sy = float(ds->h) / float(rt->h);
    const DXGI_FORMAT kDepthSrv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    float sun[3], sun_col[3], amb[3];
    {
        // Use the scene light used for shadows. Late transparent passes
        // can reuse the guest light registers for other constants.
        const float* sd = rts_frame_.sun_valid ? rts_frame_.p.sun : post_frame_.sun;
        const float* light = rts_frame_.sun_valid ? rts_frame_.sun_col : post_frame_.sun_col;
        float len = std::sqrt(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
        for (int c = 0; c < 3; c++) {
            sun[c] = len > 1e-6f ? sd[c] / len : (c == 1 ? 1.0f : 0.0f);
            sun_col[c] = std::pow(std::clamp(light[c], 0.0f, 1.0f), 2.2f);
            amb[c] = std::pow(std::clamp(post_frame_.ambient[c], 0.0f, 1.0f), 2.2f);
        }
    }
    // a cut (a new camera, a respawn) has no motion to blur
    float fwd[3] = {vp[12], vp[13], vp[14]};
    float fl = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    for (float& f : fwd) f /= std::max(fl, 1e-6f);
    bool cut = !post_have_prev_;
    if (post_have_prev_) {
        float de = std::sqrt((eye[0] - post_prev_eye_[0]) * (eye[0] - post_prev_eye_[0]) +
                             (eye[1] - post_prev_eye_[1]) * (eye[1] - post_prev_eye_[1]) +
                             (eye[2] - post_prev_eye_[2]) * (eye[2] - post_prev_eye_[2]));
        float df = fwd[0] * post_prev_fwd_[0] + fwd[1] * post_prev_fwd_[1] + fwd[2] * post_prev_fwd_[2];
        if (de > 80.0f || df < 0.85f) cut = true;
    }
    // the sun on screen for the draws' surface detail and smoke lighting (next frame's)
    {
        float right[3] = {vp[0], vp[1], vp[2]}, up[3] = {vp[4], vp[5], vp[6]};
        float rl = std::max(std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]), 1e-6f);
        float ul = std::max(std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]), 1e-6f);
        float dx = (sun[0] * right[0] + sun[1] * right[1] + sun[2] * right[2]) / rl;
        float dy = -(sun[0] * up[0] + sun[1] * up[1] + sun[2] * up[2]) / ul;
        float l = std::sqrt(dx * dx + dy * dy);
        float side = std::min(1.0f, l * 1.5f);  // the sun straight ahead or behind lights no side
        post_sunfx_[0] = l > 1e-4f ? dx / l : 0.0f;
        post_sunfx_[1] = l > 1e-4f ? dy / l : -1.0f;
        post_sunfx_[2] = st.surface_detail ? float(st.surface_detail_strength) / 100.0f * side : 0.0f;
        post_sunfx_[3] = st.smoke_lighting ? 1.0f : 0.0f;
        for (int c = 0; c < 3; c++) post_sunfx2_[c] = std::max(sun_col[c], 0.15f);
        post_sunfx2_[3] = fwd[0] * sun[0] + fwd[1] * sun[1] + fwd[2] * sun[2];
        // the material maps' camera: the projection's scale on x and y, the sun and the world's up in the camera's
        // axes (right, up, ahead) and those axes in the world
        float ax[3][3] = {{right[0] / rl, right[1] / rl, right[2] / rl}, {up[0] / ul, up[1] / ul, up[2] / ul},
                          {fwd[0], fwd[1], fwd[2]}};
        mat_cam_[0][0] = 1.0f / rl;
        mat_cam_[0][1] = 1.0f / ul;
        for (int a = 0; a < 3; a++) {
            mat_cam_[1][a] = sun[0] * ax[a][0] + sun[1] * ax[a][1] + sun[2] * ax[a][2];
            mat_cam_[2][a] = ax[a][1];
            for (int c = 0; c < 3; c++) mat_cam_[3 + a][c] = ax[a][c];
        }
        mat_cam_[3][3] = st.anisotropic_ggx ? 1.0f : 0.0f;
        mat_cam_[1][3] = float(st.material_bumps) / 100.0f;
        mat_cam_[2][3] = float(st.material_shine) / 100.0f;
        mat_cam_[4][3] = float(st.material_gloss) / 100.0f;
        mat_cam_ok_ = rl > 1e-6f && ul > 1e-6f && fl > 1e-6f;
    }
    if (wake_updated_!=presents_) PrepareAirWake(vp, eye);
    if (presents_ % 600 == 0 && st.effect_wake) {
        LOGR("airflow: %zu moving units tracked, up to %u capsule segments stirring clouds/mist/particles, %u effect draws (last 600 frames)",
             wakes_.size(), wake_segs_seen_, wake_draws_);
        wake_segs_seen_ = wake_draws_ = 0;
    }
    if (!post_logged_) {
        post_logged_ = true;
        LOGR("camera effects: motion blur %s, bloom %s, lens flare %s, auto exposure %s, god rays %s, contrails %s "
             "(%ux%u, depth %ux%u)",
             st.motion_blur ? "on" : "off", st.bloom ? "on" : "off", st.lens_flare ? "on" : "off",
             st.auto_exposure ? "on" : "off", st.god_rays ? "on" : "off", st.contrails ? "on" : "off", rt->w, rt->h,
             ds->w, ds->h);
    }
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    const float aspect = app::PresentAspect();

    // ---- contrails
    size_t crafts_n = 0;
    if ((st.contrails || st.exhaust_haze || st.depth_of_field) && g_craft_source) {
        static std::vector<Craft> crafts(512);
        crafts_n = CraftSnapshot();
        std::copy_n(craft_snapshot_.begin(), crafts_n, crafts.begin());
        const float range = float(st.effects_distance);
        crafts_n = size_t(std::remove_if(crafts.begin(), crafts.begin()+crafts_n, [&](const Craft& c) {
            float dx=c.pos[0]-eye[0], dy=c.pos[1]-eye[1], dz=c.pos[2]-eye[2];
            return dx*dx+dy*dy+dz*dz > range*range;
        }) - crafts.begin());
        // the clouds at each unit: the contrails trail only in them
        static std::vector<float> cloud(512);
        bool known = false;
        if (st.contrails && sky_on_ && sky_ && sky_->Ready()) {
            CloudConstants cc = SkyClouds();
            for (size_t i = 0; i < crafts_n; i++) known |= (cloud[i] = sky_->DensityAt(crafts[i].pos, cc)) >= 0;
        }
        contrails_.SetTurnVapour(st.contrails && st.vapour_trails ? 0.0f : -1.0f);
        // No automatic sea-level humidity. Surface spray/wakes are handled independently by water effects.
        static std::vector<float> damp(512 * 2);
        const CloudConstants mc = SkyClouds();
        for (size_t i = 0; i < crafts_n; i++) {
            damp[i * 2] = st.contrails && st.vapour_trails ? MistAt(crafts[i].pos, mc) : 0.0f;
            damp[i * 2 + 1] = 0.0f;
        }
        contrails_.Update(crafts.data(), crafts_n, anim_seconds_, dt, known ? cloud.data() : nullptr, damp.data(),
                          vapour_smoke_pts_.data(), st.contrails && st.vapour_trails ? vapour_smoke_pts_.size() / 4 : 0);
    }
    if (st.contrails && g_craft_source) {
        size_t n = crafts_n;
        static float seg[Contrails::kSegments * 12];
        std::memset(seg, 0, sizeof(seg));
        uint32_t ns = std::min(contrails_.Segments(seg, eye), st.effects_segments);
        if (presents_ % 600 == 0)
            LOGR("contrails: %zu units, %zu followed, %d trailing, fastest %.0f/s, hardest turn %.1f g, %u tubes; "
                 "wings %s; %d in clouds, %d in smoke or mist, %d sea-triggered (disabled; wingtip vapour %s; %zu smoke puffs "
                 "this frame)",
                 n, contrails_.Tracked(), contrails_.Emitting(), contrails_.FastestSpeed(), contrails_.HighestG(), ns,
                 contrails_.WingSource(), contrails_.InCloud(), contrails_.InDamp(), contrails_.OverSea(),
                 st.vapour_trails ? "on" : "off", vapour_smoke_pts_.size() / 4);
        if (ns && UploadRow(contrail_tex_, contrail_tex_state_, seg, Contrails::kSegments * 3)) {
            Resolve(*rt);
            if (ID3D12Resource* colour = Feedback(*rt)) {
                Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                float p[36] = {};
                std::memcpy(p, inv, sizeof(inv));
                p[16] = eye[0], p[17] = eye[1], p[18] = eye[2], p[19] = float(ns);
                p[20] = sun[0], p[21] = sun[1], p[22] = sun[2], p[23] = float(std::fmod(anim_seconds_, 1000.0));
                for (int c = 0; c < 3; c++) p[24 + c] = sun_col[c], p[28 + c] = amb[c];
                p[32] = 1.0f / float(rt->w), p[33] = 1.0f / float(rt->h), p[34] = sx, p[35] = sy;
                ID3D12Resource* srcs[3] = {colour, ds->res.Get(), contrail_tex_.Get()};
                DXGI_FORMAT fmts[3] = {rt->fmt, kDepthSrv, DXGI_FORMAT_R32G32B32A32_FLOAT};
                if (PassN(kPostHlsl, "pscontrail", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 36, -1))
                    rendered_.trails = ns;
            }
        }
    }

    // ---- exhaust haze: a tube of hot air behind each flying plane within 250 units
    if (st.exhaust_haze && g_craft_source) {
        Contrails::Flyer fl[64];
        size_t nf = contrails_.Flyers(fl, 64);
        struct H {
            float d;
            const Contrails::Flyer* f;
        };
        H hs[64];
        size_t nh = 0;
        for (size_t i = 0; i < nf; i++) {
            float dx = fl[i].pos[0] - eye[0], dy = fl[i].pos[1] - eye[1], dz = fl[i].pos[2] - eye[2];
            float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < 250.0f) hs[nh++] = {d, &fl[i]};
        }
        std::sort(hs, hs + nh, [](const H& a, const H& b) { return a.d < b.d; });
        nh = std::min<size_t>(nh, kHazes);
        static float tubes[kHazes * 8];
        std::memset(tubes, 0, sizeof(tubes));
        for (size_t i = 0; i < nh; i++) {
            const Contrails::Flyer& f = *hs[i].f;
            float* o = tubes + i * 8;
            for (int c = 0; c < 3; c++) o[c] = f.pos[c] - f.dir[c] * 2.5f, o[4 + c] = f.pos[c] - f.dir[c] * 14.0f;
            o[3] = 1.4f;
            o[7] = std::min(1.0f, f.speed / 80.0f);
        }
        if (nh && UploadRow(haze_tex_, haze_tex_state_, tubes, kHazes * 2)) {
            Resolve(*rt);
            if (ID3D12Resource* colour = Feedback(*rt)) {
                Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                float p[28] = {};
                std::memcpy(p, inv, sizeof(inv));
                p[16] = eye[0], p[17] = eye[1], p[18] = eye[2], p[19] = float(nh);
                p[20] = 1.0f / float(rt->w), p[21] = 1.0f / float(rt->h), p[22] = sx, p[23] = sy;
                p[24] = float(std::fmod(anim_seconds_, 1000.0)), p[25] = 0.15f;
                ID3D12Resource* srcs[3] = {colour, ds->res.Get(), haze_tex_.Get()};
                DXGI_FORMAT fmts[3] = {rt->fmt, kDepthSrv, DXGI_FORMAT_R32G32B32A32_FLOAT};
                rendered_.haze = PassN(kPostHlsl, "pshaze", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 28, -1);
            }
        }
    }

    // Light the resolved world before rain, lens effects, bloom and the HUD.
    if (lightning_.energy > 0) {
        Resolve(*rt);
        if (ID3D12Resource* colour = Feedback(*rt)) {
            Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            float p[32] = {};
            std::memcpy(p, inv, sizeof(inv));
            std::memcpy(p+16, eye, sizeof(eye));
            p[19] = lightning_.energy;
            p[20] = 1.f/rt->w; p[21] = 1.f/rt->h; p[22] = sx; p[23] = sy;
            p[24] = lightning_.x; p[25] = lightning_.height; p[26] = lightning_.z; p[27] = lightning_.age;
            p[28] = lightning_.nx; p[29] = lightning_.nz; p[30] = float(lightning_.seed % 997);
            ID3D12Resource* srcs[3] = {colour, ds->res.Get(), nullptr};
            DXGI_FORMAT fmts[3] = {rt->fmt, kDepthSrv, kBgra};
            PassN(kPostHlsl, "pslightning", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 32, -1);
        }
    }

    // ---- rain: auto in stormy, overcast skies (the level's sky panorama), eased over a few seconds
    {
        float want = st.rain == "on" ? 1.0f
                     : st.rain == "off" ? 0.0f
                     : weather_.have ? std::clamp((weather_.overcast - 0.5f) / 0.3f, 0.0f, 1.0f) : 0.0f;
        rain_amount_ += (want - rain_amount_) * (1 - std::exp(-dt * 0.5f));
        if (rain_amount_ <= 0.01f) rain_motion_.active = false;
        if (rain_amount_ > 0.01f) {
            Resolve(*rt);
            if (ID3D12Resource* colour = Feedback(*rt)) {
                Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                float p[56] = {};
                std::memcpy(p, inv, sizeof(inv));
                p[16] = eye[0], p[17] = eye[1], p[18] = eye[2], p[19] = rain_amount_;
                p[20] = 1.0f / float(rt->w), p[21] = 1.0f / float(rt->h), p[22] = sx, p[23] = sy;
                {
                    WindTick();
                    const float gusty = wind_.Speed() * (1.0f + wind_.GustNow(std::fmod(anim_seconds_, 6283.185307179586)));
                    rain_motion_.wind[0] = wind_.Dir()[0] * gusty, rain_motion_.wind[2] = wind_.Dir()[1] * gusty;
                }
                rain_motion_.Update(vp, eye, post_prev_eye_, dt, aspect, cut, p);
                for (int c = 0; c < 3; c++) p[28 + c] = std::pow(std::clamp(weather_.horizon[c], 0.0f, 1.0f), 2.2f);
                ID3D12Resource* srcs[3] = {colour, ds->res.Get(), nullptr};
                DXGI_FORMAT fmts[3] = {rt->fmt, kDepthSrv, kBgra};
                rendered_.rain = PassN(kPostHlsl, "psrain", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 56, -1);
            }
        }
    }

    // ---- depth of field in close-ups: the focus at the screen's middle (eased, 1 x 1), then the blur beyond it.
    // Never while the camera follows a plane in flight (one flying within 60 units of it, and for 1.5 s after): low
    // over the sea the water under the plane is near enough to pass for a close-up, and everything beyond blurred
    bool following = false;
    if (st.depth_of_field) {
        Contrails::Flyer fl[64];
        size_t nf = contrails_.Flyers(fl, 64);
        for (size_t i = 0; i < nf && !following; i++) {
            float d[3] = {fl[i].pos[0] - eye[0], fl[i].pos[1] - eye[1], fl[i].pos[2] - eye[2]};
            following = fl[i].speed > 20.0f && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 60.0f * 60.0f;
        }
        if (following) dof_flight_until_ = anim_seconds_ + 1.5;
    }
    if (st.depth_of_field) {
        constexpr uint32_t kBase = kRtvCount + kFrames + 7;
        constexpr auto kRt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bool fresh = !post_focus_[0].res || !post_focus_[1].res;
        bool ok = true;
        for (auto& f : post_focus_)
            ok = ok && EnsureUpTex(f, DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRt);
        if (ok) {
            auto target = [&](UpTex& t, uint32_t slot) {
                D3D12_CPU_DESCRIPTOR_HANDLE hnd = Cpu(rtv_heap_.Get(), kBase + slot, rtv_inc_);
                dev_->CreateRenderTargetView(t.res.Get(), nullptr, hnd);
                Transition(t.res.Get(), t.state, kRt);
                return hnd;
            };
            if (fresh) {
                const float zero[4] = {};
                for (int i = 0; i < 2; i++) cl_->ClearRenderTargetView(target(post_focus_[i], 13 + uint32_t(i)), zero, 0, nullptr);
            }
            UpTex& now_f = post_focus_[post_focus_i_];
            UpTex& last_f = post_focus_[post_focus_i_ ^ 1];
            {
                float p[24] = {};
                std::memcpy(p, inv, sizeof(inv));
                p[16] = eye[0], p[17] = eye[1], p[18] = eye[2], p[19] = 1.0f - std::exp(-dt * 4.0f);
                p[20] = float(ds->w), p[21] = float(ds->h);
                Transition(last_f.res.Get(), last_f.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                ID3D12Resource* srcs[3] = {nullptr, ds->res.Get(), last_f.res.Get()};
                DXGI_FORMAT fmts[3] = {kBgra, kDepthSrv, DXGI_FORMAT_R32_FLOAT};
                D3D12_CPU_DESCRIPTOR_HANDLE hnd = target(now_f, 13 + uint32_t(post_focus_i_));
                PassN(kPostHlsl, "psfocus", DXGI_FORMAT_R32_FLOAT, hnd, 1, 1, srcs, fmts, p, 24, -1);
            }
            ID3D12Resource* colour = nullptr;
            if (anim_seconds_ >= dof_flight_until_) {
                Resolve(*rt);
                colour = Feedback(*rt);
            }
            if (colour) {
                Transition(rt->res.Get(), rt->state, kRt);
                Transition(now_f.res.Get(), now_f.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                float p[28] = {};
                std::memcpy(p, inv, sizeof(inv));
                p[16] = eye[0], p[17] = eye[1], p[18] = eye[2];
                p[20] = 1.0f / float(rt->w), p[21] = 1.0f / float(rt->h), p[22] = sx, p[23] = sy;
                p[24] = 12.0f, p[25] = 8.0f, p[26] = 0.012f, p[27] = aspect;  // close-ups under 12 units, fully at 8
                ID3D12Resource* srcs[3] = {colour, ds->res.Get(), now_f.res.Get()};
                DXGI_FORMAT fmts[3] = {rt->fmt, kDepthSrv, DXGI_FORMAT_R32_FLOAT};
                rendered_.focus = PassN(kPostHlsl, "psdof", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 28, -1);
            }
            post_focus_i_ ^= 1;
        }
    }

    // ---- motion blur: as long as the camera's motion over a 60 fps frame at 100%, at any frame rate
    if (st.motion_blur && st.motion_blur_strength > 0 && !cut) {
        Resolve(*rt);
        if (ID3D12Resource* colour = Feedback(*rt)) {
            Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            float p[48] = {};
            MatMul(post_prev_vp_, inv, p);  // this frame's clip to last frame's
            std::memcpy(p + 16, inv, sizeof(inv));
            p[32] = eye[0], p[33] = eye[1], p[34] = eye[2];
            p[36] = 1.0f / float(rt->w), p[37] = 1.0f / float(rt->h), p[38] = sx, p[39] = sy;
            p[40] = float(st.motion_blur_strength) / 100.0f * std::clamp((1.0f / 60.0f) / dt, 0.5f, 4.0f);
            p[41] = 0.05f;           // at most 5% of the screen
            p[42] = 25, p[43] = 70;  // sharp within 25 units (the plane the camera follows), blurred from 70
            p[44] = float(presents_ % 1000);
            ID3D12Resource* srcs[3] = {colour, ds->res.Get(), nullptr};
            DXGI_FORMAT fmts[3] = {rt->fmt, kDepthSrv, kBgra};
            rendered_.blur = PassN(kPostHlsl, "psblur", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 48, -1);
        }
    }
    std::memcpy(post_prev_vp_, vp, sizeof(vp));
    std::memcpy(post_prev_eye_, eye, sizeof(post_prev_eye_));
    std::memcpy(post_prev_fwd_, fwd, sizeof(post_prev_fwd_));
    post_have_prev_ = true;

    // ---- bloom, god rays, lens flare, exposure
    const float look = st.film_look == "technicolor" ? 1.0f
                       : st.film_look == "newsreel" ? 2.0f
                       : st.film_look == "noir"     ? 3.0f
                       : st.film_look == "vivid"    ? 4.0f
                                                    : 0.0f;
    const bool graded = st.region_grade && st.region_grade_strength > 0;
    const bool shocks = st.shockwaves && st.effect_lights && !app::ParticlesVanilla() && !shocks_.empty();
    if (st.bloom || st.lens_flare || st.auto_exposure || st.god_rays || look > 0 || st.film_grain || st.vignette ||
        graded || st.lens_softness || shocks) {
        constexpr DXGI_FORMAT kF16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
        constexpr uint32_t kBase = kRtvCount + kFrames + 7;
        constexpr auto kRt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        constexpr auto kSrv = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        bool ok = EnsureBloomTargets(rt->w, rt->h);
        bool fresh = !post_exp_[0].res || !post_exp_[1].res;
        for (auto& e : post_exp_)
            ok = ok && EnsureUpTex(e, DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRt);
        Resolve(*rt);
        ID3D12Resource* colour = ok ? Feedback(*rt) : nullptr;
        if (colour) {
            auto target = [&](UpTex& t, uint32_t slot, DXGI_FORMAT f) {
                D3D12_CPU_DESCRIPTOR_HANDLE hnd = Cpu(rtv_heap_.Get(), kBase + slot, rtv_inc_);
                D3D12_RENDER_TARGET_VIEW_DESC rd{};
                rd.Format = f;
                rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                dev_->CreateRenderTargetView(t.res.Get(), &rd, hnd);
                Transition(t.res.Get(), t.state, kRt);
                return hnd;
            };
            auto read = [&](UpTex& t) {
                Transition(t.res.Get(), t.state, kSrv);
                return t.res.Get();
            };
            if (fresh) {
                const float zero[4] = {};
                for (int i = 0; i < 2; i++) cl_->ClearRenderTargetView(target(post_exp_[i], 11 + i, DXGI_FORMAT_R32_FLOAT), zero, 0, nullptr);
            }
            // the sun on screen
            float su = 0.5f, sv = 0.5f, son = 0;
            {
                float v[4] = {eye[0] + sun[0] * 1e4f, eye[1] + sun[1] * 1e4f, eye[2] + sun[2] * 1e4f, 1};
                float c[4];
                for (int r = 0; r < 4; r++) c[r] = vp[r * 4] * v[0] + vp[r * 4 + 1] * v[1] + vp[r * 4 + 2] * v[2] + vp[r * 4 + 3];
                if (c[3] > 0) {
                    su = c[0] / c[3] * 0.5f + 0.5f, sv = 0.5f - c[1] / c[3] * 0.5f;
                    float edge = std::max({-su, su - 1, -sv, sv - 1, 0.0f});
                    son = std::clamp(1.0f - edge / 0.25f, 0.0f, 1.0f);
                }
            }
            if (MissionDome()) son = 0;  // directional lighting is not the painted sun position
            // the frame at half size, the god rays' source in its alpha
            {
                float p[28] = {};
                p[0] = 1.0f / float(post_lv_[0].w), p[1] = 1.0f / float(post_lv_[0].h);
                p[2] = float(ds->w), p[3] = float(ds->h);
                p[4] = su, p[5] = sv, p[6] = son, p[7] = aspect;
                std::memcpy(p + 8, inv, sizeof(inv));
                p[24] = eye[0], p[25] = eye[1], p[26] = eye[2], p[27] = 2500.0f;  // farther than this counts as sky
                ID3D12Resource* srcs[3] = {colour, ds->res.Get(), nullptr};
                DXGI_FORMAT fmts[3] = {rt->fmt, kDepthSrv, kBgra};
                D3D12_CPU_DESCRIPTOR_HANDLE hnd = target(post_lv_[0], 0, kF16);
                PassN(kPostHlsl, "psbright", kF16, hnd, post_lv_[0].w, post_lv_[0].h, srcs, fmts, p, 28, -1);
            }
            // halved five times, the bright parts kept at the first
            for (int i = 1; i < 6; i++) {
                float p[4] = {1.0f / float(post_lv_[i - 1].w), 1.0f / float(post_lv_[i - 1].h), i == 1 ? 0.75f : 0.0f, 0.2f};
                ID3D12Resource* srcs[3] = {read(post_lv_[i - 1]), nullptr, nullptr};
                DXGI_FORMAT fmts[3] = {kF16, kBgra, kBgra};
                D3D12_CPU_DESCRIPTOR_HANDLE hnd = target(post_lv_[i], uint32_t(i), kF16);
                PassN(kPostHlsl, "psdown", kF16, hnd, post_lv_[i].w, post_lv_[i].h, srcs, fmts, p, 4, -1);
            }
            // the exposure: the half size frame's mean brightness, eased
            UpTex& exp_now = post_exp_[post_exp_i_];
            UpTex& exp_last = post_exp_[post_exp_i_ ^ 1];
            {
                float p[4] = {1.0f - std::exp(-dt * 1.4f), 0.22f, 0.85f, 1.5f};
                ID3D12Resource* srcs[3] = {read(post_lv_[0]), read(exp_last), nullptr};
                DXGI_FORMAT fmts[3] = {kF16, DXGI_FORMAT_R32_FLOAT, kBgra};
                D3D12_CPU_DESCRIPTOR_HANDLE hnd = target(exp_now, 11 + uint32_t(post_exp_i_), DXGI_FORMAT_R32_FLOAT);
                PassN(kPostHlsl, "psexpose", DXGI_FORMAT_R32_FLOAT, hnd, 1, 1, srcs, fmts, p, 4, -1);
            }
            // back up: each level the one below spread over it, plus its own; the last carries the exposure
            for (int i = 3; i >= 0; i--) {
                UpTex& lower = i == 3 ? post_lv_[5] : post_up_[i + 1];
                float p[8] = {1.0f / float(lower.w), 1.0f / float(lower.h), 1.0f, 0, i == 0 ? 1.0f : 0.0f};
                ID3D12Resource* srcs[3] = {read(lower), read(post_lv_[i + 1]), read(exp_now)};
                DXGI_FORMAT fmts[3] = {kF16, kF16, DXGI_FORMAT_R32_FLOAT};
                D3D12_CPU_DESCRIPTOR_HANDLE hnd = target(post_up_[i], 6 + uint32_t(i), kF16);
                PassN(kPostHlsl, "psup", kF16, hnd, post_up_[i].w, post_up_[i].h, srcs, fmts, p, 8, -1);
            }
            // god rays from the bright sky around the sun, and how much of the sun is in view
            {
                float p[8] = {su, sv, son, 0.9f, 0.965f, 1.0f / float(post_rays_.w), 1.0f / float(post_rays_.h), 0};
                ID3D12Resource* srcs[3] = {read(post_lv_[0]), nullptr, nullptr};
                DXGI_FORMAT fmts[3] = {kF16, kBgra, kBgra};
                D3D12_CPU_DESCRIPTOR_HANDLE hnd = target(post_rays_, 10, kF16);
                PassN(kPostHlsl, "psrays", kF16, hnd, post_rays_.w, post_rays_.h, srcs, fmts, p, 8, -1);
            }
            // all of it onto the frame
            {
                Transition(rt->res.Get(), rt->state, kRt);
                float p[48] = {};
                p[16] = look, p[17] = float(st.film_grain) / 100.0f, p[18] = float(st.vignette) / 100.0f;
                // shockwaves: each explosion's ring on screen, running out to three times its size in 0.7 s
                if (shocks) {
                    int n = 0;
                    for (const Shock& sk : shocks_) {
                        float c0[4], c1[4];
                        float up[3] = {sk.pos[0], sk.pos[1] + 1.0f, sk.pos[2]};
                        for (int r = 0; r < 4; r++) {
                            c0[r] = vp[r * 4] * sk.pos[0] + vp[r * 4 + 1] * sk.pos[1] + vp[r * 4 + 2] * sk.pos[2] + vp[r * 4 + 3];
                            c1[r] = vp[r * 4] * up[0] + vp[r * 4 + 1] * up[1] + vp[r * 4 + 2] * up[2] + vp[r * 4 + 3];
                        }
                        if (c0[3] < 5.0f || c1[3] <= 0) continue;
                        float u = c0[0] / c0[3] * 0.5f + 0.5f, v = 0.5f - c0[1] / c0[3] * 0.5f;
                        // screen height of one world unit there
                        float unit = std::hypot(c1[0] / c1[3] - c0[0] / c0[3], c1[1] / c1[3] - c0[1] / c0[3]) * 0.5f;
                        float t = sk.age / 0.7f;
                        float radius = sk.size * (0.4f + 2.6f * t) * unit;
                        if (radius < 0.003f || radius > 1.5f) continue;
                        float fade = (1.0f - t) * (1.0f - t);
                        p[20 + n * 4] = u, p[21 + n * 4] = v, p[22 + n * 4] = radius;
                        p[23 + n * 4] = fade * std::clamp(radius * 6.0f, 0.3f, 1.0f);
                        if (++n == 4) break;
                    }
                }
                // the region's grade: shadow tint, highlight tint, saturation, contrast, lift; grey weather mutes it
                if (graded) {
                    struct Grade {
                        float sh[3], hi[3], sat, contrast, lift;
                    };
                    static const Grade kGrades[6] = {
                        {{1.00f, 0.99f, 0.98f}, {1.03f, 1.00f, 0.96f}, 1.04f, 1.03f, 0.00f},  // menus, the Pandora, unknown
                        {{0.93f, 1.00f, 1.05f}, {1.07f, 1.01f, 0.90f}, 1.14f, 1.05f, 0.00f},  // Sea Haven: warm sun, teal shade
                        {{1.03f, 0.97f, 0.91f}, {1.09f, 1.00f, 0.84f}, 0.92f, 1.04f, 0.03f},  // Arixo: dusty amber, bleached
                        {{0.91f, 0.96f, 1.07f}, {1.01f, 1.00f, 0.97f}, 0.86f, 1.10f, 0.00f},  // Chicago: cool smog, deep shade
                        {{0.93f, 1.04f, 0.96f}, {1.03f, 1.05f, 0.91f}, 1.04f, 0.96f, 0.04f},  // the Lost City: humid green
                        {{0.95f, 0.95f, 1.02f}, {1.08f, 0.98f, 0.88f}, 1.02f, 1.08f, 0.00f},  // the final battle: dramatic
                    };
                    const Grade& g = kGrades[std::clamp(kernel::g_level_region.load(), 0, 5)];
                    Weather wx = weather_init_ ? weather_ : Weather{};
                    float k = float(st.region_grade_strength) / 100.0f * (1.0f - 0.35f * std::clamp(wx.overcast, 0.0f, 1.0f));
                    for (int c = 0; c < 3; c++) p[36 + c] = g.sh[c], p[40 + c] = g.hi[c];
                    p[39] = k;
                    p[43] = 1.0f + (g.sat - 1.0f) * (1.0f - 0.5f * std::clamp(wx.overcast, 0.0f, 1.0f));
                    p[45] = g.contrast, p[46] = g.lift;
                }
                p[44] = float(st.lens_softness) / 100.0f;
                p[19] = float(std::fmod(anim_seconds_, 1000.0));
                p[0] = 1.0f / float(rt->w), p[1] = 1.0f / float(rt->h);
                p[2] = st.bloom ? float(st.bloom_strength) / 100.0f * 0.25f : 0.0f;
                p[3] = st.god_rays ? float(st.god_rays_strength) / 100.0f : 0.0f;
                p[4] = su, p[5] = sv, p[6] = son, p[7] = aspect;
                p[8] = std::max(sun_col[0], 0.2f), p[9] = std::max(sun_col[1], 0.2f), p[10] = std::max(sun_col[2], 0.2f);
                p[11] = st.lens_flare ? 1.0f : 0.0f;
                p[12] = st.auto_exposure ? 1.0f : 0.0f, p[13] = 1.0f;
                ID3D12Resource* srcs[3] = {colour, read(post_up_[0]), read(post_rays_)};
                DXGI_FORMAT fmts[3] = {rt->fmt, kF16, kF16};
                if (PassN(kPostHlsl, "pscomposite", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 48, -1)) {
                    rendered_.bloom = p[2] > 0;
                    rendered_.rays = p[3] > 0;
                    rendered_.flare = p[11] > 0;
                    rendered_.exposure = p[12] > 0;
                    rendered_.shockwave = p[23] > 0;
                    rendered_.film = graded || look > 0 || st.film_grain || st.vignette || st.lens_softness;
                }
            }
            post_exp_i_ ^= 1;
        }
    }
    // frame generation keeps the world without the HUD: taken again, with the effects
    if (fg_frame_ && rt == up_swapped_ && fg_world_.res) {
        Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(fg_world_.res.Get(), fg_world_.state, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyResource(fg_world_.res.Get(), rt->res.Get());
        Transition(fg_world_.res.Get(), fg_world_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

void D3D12Backend::CameraSpeedUpdate() {
    if (cam_frame_ == frame_) return;
    cam_frame_ = frame_;
    float vp[16], inv[16], eye[3];
    if (!WorldCamera(vp, inv, eye)) return;
    float dt = float(anim_dt_);
    if (cam_have_ && dt > 1e-4f) {
        float dx = eye[0] - cam_eye_[0], dy = eye[1] - cam_eye_[1], dz = eye[2] - cam_eye_[2];
        float v = std::sqrt(dx * dx + dy * dy + dz * dz) / dt;
        // a jump (a cut, a respawn, the free camera) is not speed
        if (v < 1500.0f) cam_speed_ += (v - cam_speed_) * (1.0f - std::exp(-dt / 0.25f));
    }
    std::memcpy(cam_eye_, eye, sizeof(cam_eye_));
    cam_have_ = true;
}

// how strong the boost's speed blur is at speed v (units a second): faint for a slow plane's boost, full for the
// fastest. The game's planes boost from about 100 to over 250 units a second
static float BoostBlurForSpeed(float v) {
    float t = std::clamp((v - 70.0f) / (260.0f - 70.0f), 0.0f, 1.0f);
    t = t * t * (3.0f - 2.0f * t);
    return 0.12f + 0.88f * t;
}

// the boost: the shimmer quad's area on screen and its fade (vertex alpha) drive the heat haze; the quad of the
// player's own plane (around the screen's middle, the chase camera's) adds the speed blur, once a frame
void D3D12Backend::BoostApply(const State& s, const Assembled& a) {
    SpanScope span_{this, "boost"};
    uint32_t n = a.index_count ? a.index_count : a.draw_count;
    float lo[2] = {3e38f, 3e38f}, hi[2] = {-3e38f, -3e38f}, alpha = 0;
    uint32_t got = 0;
    for (uint32_t i = 0; i < std::min(n, 64u); i++) {
        int64_t v = i;
        if (a.index_count)
            v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                  : static_cast<const uint32_t*>(a.index_src)[i]) + a.base_vertex;
        float o[3], col[4];
        if (v < 0 || !ReadVertexPosition(a, uint32_t(v), o)) continue;
        for (int k = 0; k < 2; k++) {
            lo[k] = std::min(lo[k], o[k]);
            hi[k] = std::max(hi[k], o[k]);
        }
        alpha = std::max(alpha, ReadVertexColour(a, uint32_t(v), col) ? col[3] : 1.0f);
        got++;
    }
    if (!got || alpha <= 0.01f) return;
    Target* rt = FindTarget(s.rt, false);
    if (!rt || !rt->res || !rt->gw || !rt->gh) return;
    float gw = float(rt->gw), gh = float(rt->gh);
    float rect[4] = {lo[0] / gw, lo[1] / gh, hi[0] / gw, hi[1] / gh};
    float cx = (rect[0] + rect[2]) * 0.5f, cy = (rect[1] + rect[3]) * 0.5f;
    float area = (rect[2] - rect[0]) * (rect[3] - rect[1]);
    // the player's plane: the quad's middle near the screen's, and large
    bool player = std::abs(cx - 0.5f) < 0.2f && cy > 0.3f && cy < 0.85f && area > 0.02f && boost_blur_frame_ != frame_;
    if (!boost_logged_) {
        boost_logged_ = true;
        LOGR("boost: the game's shimmer replaced (quad %.2f %.2f to %.2f %.2f, alpha %.2f%s)", rect[0], rect[1], rect[2],
             rect[3], alpha, player ? ", the player's" : "");
    }
    if (player) boost_blur_frame_ = frame_;
    float env = 1.0f;
    if (player) {
        if (boost_env_frame_ + 1 != frame_) boost_env_ = 0, boost_peak_ = 0;  // a new boost
        boost_env_frame_ = frame_;
        boost_peak_ = std::max(boost_peak_, alpha);
        bool ending = alpha < boost_peak_ * 0.95f;  // the game's fade out: the boost was let go
        float dt = float(anim_dt_);
        float tau = ending ? 0.04f : 0.08f;
        boost_env_ += ((ending ? 0.0f : 1.0f) - boost_env_) * (1.0f - std::exp(-dt / tau));
        env = boost_env_;
        if (ending && boost_env_ < 0.01f) return;  // nothing left to draw
    }
    Resolve(*rt);
    ID3D12Resource* colour = Feedback(*rt);
    if (!colour) return;
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    float p[12] = {};
    p[0] = 1.0f / float(rt->w), p[1] = 1.0f / float(rt->h), p[2] = float(std::fmod(anim_seconds_, 1000.0));
    p[3] = app::PresentAspect();
    std::memcpy(p + 4, rect, sizeof(rect));
    p[8] = std::clamp(alpha, 0.0f, 1.0f) * env;
    // the speed blur: the shimmer's fade, times how fast this plane goes
    float by_speed = BoostBlurForSpeed(cam_speed_);
    p[9] = player ? std::clamp(alpha, 0.0f, 1.0f) * by_speed * env : 0.0f;
    if (player && anim_seconds_ >= boost_log_at_) {
        boost_log_at_ = anim_seconds_ + 5.0;
        LOGR("boost: speed %.0f units a second, speed blur %.2f", cam_speed_, by_speed);
    }
    p[10] = 0.5f, p[11] = 0.45f;  // the blur's centre: where the chase camera looks, a little over the plane
    ID3D12Resource* srcs[3] = {colour, nullptr, nullptr};
    DXGI_FORMAT fmts[3] = {rt->fmt, kBgra, kBgra};
    rendered_.boost = PassN(kBoostHlsl, "psmain", rt->fmt, View(*rt), rt->w, rt->h, srcs, fmts, p, 12, -1);
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

// a world draw at the render size: the frame's targets, and its camera from the title's registers (c0-c3 World x View
// x Projection, c14-c17 World, c18 the eye), as SkyDraw reads them
void D3D12Backend::UpscaleRecord(const State& s, const DrawShaders& sh) {
    if (!up_frame_.have) {
        up_frame_.have = true;
        up_frame_.rt = s.rt;
        up_frame_.zs = s.zs;
    }
    if (!sh.prog || s.rt.data != up_frame_.rt.data) return;
    auto reg = [&](int d3d) -> const std::array<float, 4>& { return s.vsc[size_t(96 + d3d)]; };
    float wvp[16], world[16], inv_world[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            wvp[r * 4 + c] = reg(r)[size_t(c)];
            world[r * 4 + c] = reg(14 + r)[size_t(c)];
        }
    if (!Invert4(world, inv_world)) return;
    MatMul(wvp, inv_world, up_frame_.vp);
    for (int c = 0; c < 3; c++) up_frame_.eye[c] = reg(18)[size_t(c)];
    up_frame_.vp_ok = true;
}

bool D3D12Backend::MakeUp(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, bool early) {
    const app::Settings& st = app::Get();
    auto t0 = PerfClock::now();
    UpscalerDesc d{dev_.Get(), queue_.Get(), adapter_.Get(), vendor_, st.upscaler, st.upscaler_quality, ow, oh, w, h};
    up_ = MakeUpscaler(d);
    Begin();  // a vendor's set up may record nothing, but binds nothing of ours either
    double ms = PerfMs(t0);
    NoteSetup("the upscaler made", ms);
    if (!up_) {
        up_failed_ = true;
        LOGW("upscaler: none can run on this PC, render_percent applies");
        return false;
    }
    up_made_[0] = ow, up_made_[1] = oh, up_made_[2] = w, up_made_[3] = h;
    up_early_ = early;
    up_used_ = false;
    have_prev_ = false;
    up_fails_ = 0;
    LOGR("upscaler: %s (%s), the world at %ux%u upscaled to %ux%u, made in %.0f ms%s", up_->Name(),
         st.upscaler_quality.c_str(), w, h, ow, oh, ms, early ? ", ahead of the world" : "");
    return true;
}

void D3D12Backend::PrewarmUpscaler(Target& t) {
    if (up_frame_.have || !UpscaleOn() || !t.res || t.gw != guest_w_ || t.gh != guest_h_) return;
    // The first HDR resize invalidates the FG presentation. Leave the one-shot
    // allocation and SR evaluation for the next loading frame with stable output.
    if (hdr_changed_ || !hdr_color_valid_ || kernel::g_relaunching.load()) return;
    const uint32_t ow = UpWidth(t.gw), oh = UpHeight(t.gh);
    if (ow < t.w || oh < t.h) return;
    if (!up_ && !MakeUp(t.w, t.h, ow, oh, true)) return;
    if (up_used_ || up_made_[0] != ow || up_made_[1] != oh || up_made_[2] != t.w || up_made_[3] != t.h) return;
    // Allocate real-sized inputs while the title is still displaying loading/menu frames.
    // Keep the loading image on the normal presentation path.
    const bool first = !up_depth_.res;
    constexpr auto kRt = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr auto kAllowRt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    constexpr auto kOut = DXGI_FORMAT_R8G8B8A8_UNORM;
    bool ok = EnsureUpTex(up_depth_, DXGI_FORMAT_R32_FLOAT, t.w, t.h, kAllowRt, kRt) &&
              EnsureUpTex(up_motion_, DXGI_FORMAT_R16G16_FLOAT, t.w, t.h, kAllowRt, kRt) &&
              EnsureUpTex(up_out_, kOut, ow, oh, kAllowRt | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (fg_ && app::Get().frame_generation != "off") {
        ok = EnsureUpTex(fg_world_, kOut, ow, oh, kAllowRt, D3D12_RESOURCE_STATE_COPY_DEST) && ok;
        ok = EnsureUpTex(fg_sdr_, kBgra, bb_w_, bb_h_, kAllowRt, kRt) && ok;
        if (hdr_) ok = EnsureUpTex(fg_hdr_, kHdrFormat, bb_w_, bb_h_, kAllowRt, kRt) && ok;
    }
    if (first && ok) {
        if (RtGiOn()) rtgi_->WarmTargets(t.w, t.h, effects_budget::Divisor(app::Get().rt_light_divisor));
        if (water_on_) water_->WarmTargets(t.w, t.h);
        const auto& settings = app::Get();
        if (settings.bloom || settings.lens_flare || settings.auto_exposure || settings.god_rays)
            EnsureBloomTargets(ow, oh);
    }
    if (first && ok && !raster_active_ && rts_on_) {
        auto start = PerfClock::now();
        rts_->WarmBuild(cl_.Get());
        LOGR("cinematic warmup: DXR build setup %.1f ms", PerfMs(start));
    }
    if (first && ok && rts_on_ && app::Get().rt_soft_shadows && app::Get().rt_shadow_sun_size > 0)
        rts_->WarmTraceTarget(t.w, t.h);
    if (first && ok && up_->Kind() == UpscalerKind::Dlss && !world_draws_ && !up_swapped_ &&
        t.res->GetDesc().SampleDesc.Count == 1 && (t.fmt == kBgra || t.fmt == kOut)) {
        // slAllocateResources alone returned eErrorInvalidParameter. Run SR
        // once on the actual static loading image with zero motion and flat
        // far depth. Never present this output or carry it into gameplay.
        auto start = PerfClock::now();
        constexpr auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        auto clear = [&](UpTex& tex, uint32_t offset) {
            auto rtv = Cpu(rtv_heap_.Get(), kRtvCount + kFrames + offset, rtv_inc_);
            dev_->CreateRenderTargetView(tex.res.Get(), nullptr, rtv);
            Transition(tex.res.Get(), tex.state, kRt);
            const float zero[4]{};
            cl_->ClearRenderTargetView(rtv, zero, 0, nullptr);
            Transition(tex.res.Get(), tex.state, read);
        };
        clear(up_depth_, 3);
        clear(up_motion_, 4);
        const auto was = t.state;
        Transition(t.res.Get(), t.state, read);
        UpscaleInputs in{};
        in.cl = cl_.Get();
        in.color = t.res.Get();
        in.depth = up_depth_.res.Get();
        in.motion = up_motion_.res.Get();
        in.output = up_out_.res.Get();
        in.render_w = t.w;
        in.render_h = t.h;
        in.out_w = ow;
        in.out_h = oh;
        in.frame = uint32_t(presents_);
        in.reset = true;
        in.dt_ms = 1000.0f / 60;
        in.vp[0] = float(t.h) / float(t.w);
        in.vp[5] = in.vp[14] = 1.0f;
        in.vp[10] = 1.0001f;
        in.vp[11] = -0.10001f;
        std::memcpy(in.prev_vp, in.vp, sizeof(in.vp));
        const bool ready = up_->Evaluate(in);
        if (ready && fg_ && fg_->RetainsResources() && app::Get().frame_generation != "off" &&
            hdr_color_valid_ && !hdr_changed_ && !kernel::g_relaunching.load()) {
            fg_loading_ = true;
            fg_cam_ = in;
        }
        Begin();
        Transition(t.res.Get(), t.state, was);
        Transition(up_out_.res.Get(), up_out_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        have_prev_ = false;
        LOGR("cinematic warmup: DLSS loading pass %s in %.1f ms", ready ? "ready" : "deferred", PerfMs(start));
    }
    if (first && ok) LOGR("cinematic warmup: upscale/FG scene buffers allocated before the world (%ux%u -> %ux%u)",
                          t.w, t.h, ow, oh);
}

bool D3D12Backend::EnsureUpTex(UpTex& t, DXGI_FORMAT fmt, uint32_t w, uint32_t h, D3D12_RESOURCE_FLAGS flags,
                               D3D12_RESOURCE_STATES initial) {
    if (t.res && t.w == w && t.h == h) return true;
    if (t.res) Release(std::move(t.res));
    t.res = nullptr;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(fmt, w, h);
    td.Flags = flags;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = fmt;
    bool rt = flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, initial, rt ? &cv : nullptr,
                                             IID_PPV_ARGS(&t.res))))
        return false;
    t.w = w;
    t.h = h;
    t.state = initial;
    return true;
}

// after the world's post passes: its colour, depth and the camera's motion to the upscaler, whose output then stands
// in for the world target until the present
void D3D12Backend::Upscale() {
    SpanScope span_{this, "upscaler"};
    up_frame_.applied = true;
    if (!UpscaleOn() || !up_frame_.vp_ok) return;
    Target* rt = FindTarget(up_frame_.rt, false);
    Target* ds = FindTarget(up_frame_.zs, true);
    if (!rt || !ds || !rt->res || !ds->res || rt->w != ds->w || rt->h != ds->h || rt == up_swapped_) return;
    const app::Settings& st = app::Get();
    uint32_t w = rt->w, h = rt->h;
    uint32_t ow = UpWidth(rt->gw);
    uint32_t oh = UpHeight(rt->gh);
    if (ow < w || oh < h) return;
    (void)st;
    if (up_ && (up_made_[0] != ow || up_made_[1] != oh || up_made_[2] != w || up_made_[3] != h)) {
        if (up_early_)
            LOGR("upscaler: the one made ahead was for %ux%u to %ux%u, the world is %ux%u to %ux%u: made again",
                 up_made_[2], up_made_[3], up_made_[0], up_made_[1], w, h, ow, oh);
        Submit(true);  // nothing in flight uses the old one
        up_.reset();
    }
    if (!up_ && !MakeUp(w, h, ow, oh, false)) return;
    constexpr DXGI_FORMAT kOutFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!EnsureUpTex(up_depth_, DXGI_FORMAT_R32_FLOAT, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_RENDER_TARGET) ||
        !EnsureUpTex(up_motion_, DXGI_FORMAT_R16G16_FLOAT, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_RENDER_TARGET) ||
        !EnsureUpTex(up_reactive_, DXGI_FORMAT_R8_UNORM, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_RENDER_TARGET) ||
        !EnsureUpTex(up_out_, kOutFormat, ow, oh,
                     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
        return;
    D3D12_CPU_DESCRIPTOR_HANDLE depth_rtv = Cpu(rtv_heap_.Get(), kRtvCount + kFrames + 3, rtv_inc_);
    D3D12_CPU_DESCRIPTOR_HANDLE motion_rtv = Cpu(rtv_heap_.Get(), kRtvCount + kFrames + 4, rtv_inc_);
    dev_->CreateRenderTargetView(up_depth_.res.Get(), nullptr, depth_rtv);
    dev_->CreateRenderTargetView(up_motion_.res.Get(), nullptr, motion_rtv);

    // the camera: the modern sky's when it drew, else the world draw's
    float vp[16];
    std::memcpy(vp, sky_frame_.have ? sky_frame_.vp : up_frame_.vp, sizeof(vp));
    // a camera cut (out of a cutscene, a respawn, a view switched): the upscaler's history and the frame generator's
    // in-between frame start over, or the last view smears into the new one for a moment (a dark, warped or torn
    // frame). Both read the same reset. A cut: the eye jumped over 60 units, or turned over about 30 degrees, in a frame
    float fwd[3] = {vp[12], vp[13], vp[14]};
    float fl = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    for (float& f : fwd) f /= std::max(fl, 1e-6f);
    bool cut = false;
    if (have_prev_) {
        float de2 = 0, df = 0;
        for (int c = 0; c < 3; c++) {
            float d = up_frame_.eye[c] - prev_up_eye_[c];
            de2 += d * d;
            df += fwd[c] * prev_up_fwd_[c];
        }
        cut = de2 > 60.0f * 60.0f || df < 0.86f;
        if (cut && up_cuts_++ < 16)
            LOGR("upscaler: a camera cut (the eye moved %.0f units, turned %.0f degrees): its history and the frame "
                 "generator's start over", std::sqrt(de2), std::acos(std::clamp(df, -1.0f, 1.0f)) * 57.2958f);
    }
    for (int c = 0; c < 3; c++) prev_up_eye_[c] = up_frame_.eye[c], prev_up_fwd_[c] = fwd[c];
    const bool camera_changed = cinema_up_camera_.Observe(presents_, vp, up_frame_.eye);
    if (camera_changed && have_prev_ && !cut && up_cuts_++ < 16)
        LOGR("upscaler: camera history discontinuity (projection or frame gap), resetting current frame");
    bool reset = !have_prev_ || cut || camera_changed;
    // If reprojection cannot be formed, do not feed an uninitialized/identity history to the vendor.

    float to_prev[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (!reset && !depth_precision::Reprojection(vp, prev_vp_, to_prev)) reset = true;
    float p[20];
    std::memcpy(p, to_prev, sizeof(to_prev));
    p[16] = jitter_clip_[0];
    p[17] = jitter_clip_[1];
    p[18] = float(w);
    p[19] = float(h);
    up_timer_.Begin(cl_.Get(), uint32_t(frame_));
    Resolve(*rt);
    UpscaleSanitize(*rt);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(up_depth_.res.Get(), up_depth_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(up_motion_.res.Get(), up_motion_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {ds->res.Get(), nullptr, nullptr};
    DXGI_FORMAT fmt[3] = {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, kBgra, kBgra};
    PassN(kUpscaleHlsl, "psdepth", DXGI_FORMAT_R32_FLOAT, depth_rtv, w, h, src, fmt, p, 20, -1);
    PassN(kUpscaleHlsl, "psmotion", DXGI_FORMAT_R16G16_FLOAT, motion_rtv, w, h, src, fmt, p, 20, -1);
    if (!reset) GrassMotion(*ds, motion_rtv, w, h);  // the swaying blades' own motion over the camera's
    ReactiveEnd(*rt, w, h);  // the effects drawn ahead of the upscale (ReactiveBegin), else nothing
    // the effects' own motion over the scene's, where they show (the reactive mask): the frame generator's in-between
    // frames and the upscaler's history move them as they move, not as the ground or sky behind them
    if (!reset) EffectsMotion(*ds, motion_rtv, w, h, to_prev);
    constexpr D3D12_RESOURCE_STATES kRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Transition(rt->res.Get(), rt->state, kRead);
    Transition(up_depth_.res.Get(), up_depth_.state, kRead);
    Transition(up_motion_.res.Get(), up_motion_.state, kRead);
    Transition(up_out_.res.Get(), up_out_.state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    UpscaleInputs in{};
    in.cl = cl_.Get();
    in.color = rt->res.Get();
    in.depth = up_depth_.res.Get();
    in.motion = up_motion_.res.Get();
    in.reactive = up_reactive_.res.Get();
    in.output = up_out_.res.Get();
    in.render_w = w;
    in.render_h = h;
    in.out_w = ow;
    in.out_h = oh;
    in.jitter[0] = jitter_[0];
    in.jitter[1] = jitter_[1];
    in.reset = reset;
    in.dt_ms = float(anim_dt_ * 1000.0);
    in.sharpness = float(st.upscaler_sharpness) / 100.0f;
    std::memcpy(in.vp, vp, sizeof(vp));
    std::memcpy(in.prev_vp, reset ? vp : prev_vp_, sizeof(vp));
    std::memcpy(in.eye, up_frame_.eye, sizeof(in.eye));
    in.frame = uint32_t(presents_);
    bool ok = up_->Evaluate(in);
    Begin();  // the vendor's passes leave their own heaps and root signature bound
    up_timer_.End(cl_.Get());
    std::memcpy(prev_vp_, vp, sizeof(vp));
    have_prev_ = ok;
    if (!ok) {
        stats_up_present_ = UINT64_MAX;
        up_used_ = false;
        if (++up_fails_ >= 60) {
            up_failed_ = true;
            LOGW("upscaler: %s keeps failing, render_percent applies", up_->Name());
        }
        return;
    }
    up_fails_ = 0;
    if (!up_used_ && up_early_) LOGR("upscaler: the one made ahead of the world is used");
    up_used_ = true;
    stats_world_w_ = w; stats_world_h_ = h; stats_up_w_ = ow; stats_up_h_ = oh;
    stats_up_present_ = presents_;
    // Keep the camera now, but capture the HUD-less colour only after PostWorld has finished
    // the post-upscale effects (bloom, exposure, debris and lens water).
    fg_frame_ = false;
    fg_cam_ = in;
    // the output stands in for the world target: the HUD and the frame's 2D are drawn on it at the output's size
    up_low_.res = rt->res;
    up_low_.w = rt->w;
    up_low_.h = rt->h;
    up_low_.state = rt->state;
    up_low_.fmt = rt->fmt;
    up_low_.fb = rt->fb;
    up_low_.fb_state = rt->fb_state;
    rt->res = up_out_.res;
    rt->w = ow;
    rt->h = oh;
    rt->state = up_out_.state;
    rt->fmt = kOutFormat;
    rt->fb = nullptr;
    rt->fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
    dev_->CreateRenderTargetView(rt->res.Get(), nullptr, View(*rt));
    up_swapped_ = rt;
}

// at the present, its frame recorded: the world target as it was, for the next frame
void D3D12Backend::UpscaleRestore() {
    Target* rt = up_swapped_;
    if (!rt) return;
    up_swapped_ = nullptr;
    up_out_.state = rt->state;
    if (rt->fb) Release(std::move(rt->fb));
    rt->res = std::move(up_low_.res);
    rt->w = up_low_.w;
    rt->h = up_low_.h;
    rt->state = up_low_.state;
    rt->fmt = up_low_.fmt;
    rt->fb = std::move(up_low_.fb);
    rt->fb_state = up_low_.fb_state;
    dev_->CreateRenderTargetView(rt->res.Get(), nullptr, View(*rt));
    bound_rt_ = bound_ds_ = nullptr;
}

// the next frame's sub-pixel jitter: a Halton (2, 3) sequence, 8 x ratio^2 phases long
void D3D12Backend::AdvanceJitter() {
    if (up_ratio_ <= 0) {
        jitter_[0] = jitter_[1] = jitter_clip_[0] = jitter_clip_[1] = 0;
        return;
    }
    auto halton = [](uint32_t i, uint32_t b) {
        float f = 1, r = 0;
        for (; i; i /= b) {
            f /= float(b);
            r += f * float(i % b);
        }
        return r;
    };
    uint32_t phases = std::max(8u, uint32_t(std::ceil(8.0f * up_ratio_ * up_ratio_)));
    jitter_index_ = (jitter_index_ + 1) % phases;
    jitter_[0] = halton(jitter_index_ + 1, 2) - 0.5f;
    jitter_[1] = halton(jitter_index_ + 1, 3) - 0.5f;
    float rw = std::max(1.0f, std::round(float(guest_w_) * scale_x_));
    float rh = std::max(1.0f, std::round(float(guest_h_) * scale_));
    // +x right and +y down in pixels: clip y runs up
    jitter_clip_[0] = 2.0f * jitter_[0] / rw;
    jitter_clip_[1] = -2.0f * jitter_[1] / rh;
}

// Only replace the letterbox edges. Full-screen draws retain their original ordering.
bool D3D12Backend::DrawCinematicEdge(const State& s, const Assembled& a) {
    if (!a.pretransformed || a.topology != Topology::Triangles || !bound_rt_ || bound_ds_ ||
        bound_rt_->gw != guest_w_ || bound_rt_->gh != guest_h_ || !guest_w_ || !guest_h_ ||
        (!world_draws_ && !sky_frame_.have && !up_frame_.have) || s.ps ||
        s.rs[kRsZEnable] || s.rs[kRsStencilEnable] || SimpleState(s,kMAlphaTestEnable) ||
        SimpleState(s,kMCountEnable)) return false;
    const uint32_t cw = SimpleState(s,kMColorWriteEnable);
    if ((cw & 0x00010101u) != 0x00010101u) return false;
    for (unsigned i=0;i<4;++i)
        if (s.textures[i] && (s.tss[i][kTssColorOp] != kTopDisable || s.tss[i][kTssAlphaOp] != kTopDisable)) return false;
    const bool blend=SimpleState(s,kMBlendEnable)!=0;
    if (blend && (SimpleState(s,kMSrcBlend)!=0x302 || SimpleState(s,kMDestBlend)!=0x303 ||
                  BlendOp(SimpleState(s,kMBlendOp))!=D3D12_BLEND_OP_ADD)) return false;
    const float w=float(guest_w_), h=float(guest_h_);
    float hud[4];
    if (a.x_min>1.0f || a.x_max<w-1.0f) return false;
    if (!CinematicBar(a, {guest_w_,guest_h_}, false,hud)) return false;
    // A rectangle must cover all four corners; reject triangles, text, gradients and other shapes.
    const uint32_t n=a.index_count ? a.index_count : a.draw_count;
    if (n<4 || n>6 || (a.index_count && !a.index_src) || !(a.regs & 1) ||
        !a.buffers[a.elements[0].buffer].src) return false;
    unsigned corners=0;
    float alpha=-1;
    for(uint32_t i=0;i<n;++i) {
        int64_t v=i;
        if (a.index_count) v=int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i] :
                    static_cast<const uint32_t*>(a.index_src)[i])+a.base_vertex;
        float col[4], pos[3];
        if (v<0 || !ReadVertexColour(a,uint32_t(v),col) || !ReadVertexPosition(a,uint32_t(v),pos)) return false;
        if (std::max({col[0],col[1],col[2]})>1.0f/255.0f || (alpha>=0 && std::abs(alpha-col[3])>1.0f/255.0f)) return false;
        alpha=col[3];
        const bool left=std::abs(pos[0]-a.x_min)<1.0f,right=std::abs(pos[0]-a.x_max)<1.0f;
        const bool top=std::abs(pos[1]-a.y_min)<1.0f,bottom=std::abs(pos[1]-a.y_max)<1.0f;
        if ((!left&&!right)||(!top&&!bottom)) return false;
        corners |= 1u << (unsigned(right)+2u*unsigned(bottom));
    }
    if (corners!=15) return false;
    Target* t=bound_rt_;
    // Verify the replacement pipeline before suppressing the native draw.
    if (!EnsurePassPipeline(kCinematicHlsl,"psmain",t->fmt,1.0f)) return false;
    const bool top=a.y_min<=1.0f;
    const unsigned edge=top?0u:1u;
    const bool duplicate=(cinema_.seen & (1u<<edge))!=0;
    const float raw_alpha=blend?alpha:1.0f;
    const float opacity=cinema_.Opacity(edge,raw_alpha);
    if (duplicate) return false; // another guest draw is not silently swallowed
    if (opacity<=0.0f) return true;
    // Measure the guest rectangle before the extra pixel used to seal its edge.
    const float native_height=std::clamp((top?a.y_max:h-a.y_min)/h,0.0f,0.45f);
    const float progress=cinema_.travel[edge].Update(native_height,opacity,raw_alpha);
    const float thickness=std::clamp(native_height+1.5f/h,0.0f,0.45f);
    const float p[8]={1.0f/float(t->w),1.0f/float(t->h),thickness,top?1.0f:0.0f,
        cinematic::AnimatedSideFraction(app::PresentAspect(),progress),0,0,0};
    ID3D12Resource* src[3]={nullptr,nullptr,nullptr};
    const DXGI_FORMAT fmt[3]={kBgra,kBgra,kBgra};
    Pass(kCinematicHlsl,"psmain",t->fmt,View(*t),t->w,t->h,src,fmt,p,opacity);
    // Mirror only the bars themselves, not the guest HUD already on t. Both real
    // and generated frames must contain the same continuous four-edge fade.
    if (fg_frame_ && t == up_swapped_ && fg_world_.res && fg_world_.w == t->w && fg_world_.h == t->h) {
        auto rh = Cpu(rtv_heap_.Get(), kFgWorldRtv, rtv_inc_);
        dev_->CreateRenderTargetView(fg_world_.res.Get(), nullptr, rh);
        Transition(fg_world_.res.Get(), fg_world_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Pass(kCinematicHlsl,"psmain",t->fmt,rh,t->w,t->h,src,fmt,p,opacity);
        Transition(fg_world_.res.Get(), fg_world_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // Zero motion only behind completely opaque pixels. During the fade the
        // visible scene still moves, so keep its original motion vectors.
        if (opacity >= 0.9999f && up_motion_.res) {
            const LONG mw = LONG(up_motion_.w), mh = LONG(up_motion_.h);
            const LONG y = LONG(std::floor(float(mh)*thickness));
            const LONG x = LONG(std::floor(float(mw)*p[4]));
            const LONG middle = mh/2;
            D3D12_RECT rects[3] = {{0,top?0:mh-y,mw,top?y:mh},
                                  {0,top?0:middle,x,top?middle:mh},
                                  {mw-x,top?0:middle,mw,top?middle:mh}};
            D3D12_RECT valid[3]; UINT count=0;
            for (const auto& r : rects) if (r.right>r.left && r.bottom>r.top) valid[count++]=r;
            if (count) {
                const auto was = up_motion_.state;
                Transition(up_motion_.res.Get(), up_motion_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                const float zero[4] = {};
                cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), kRtvCount+kFrames+4, rtv_inc_),zero,count,valid);
                Transition(up_motion_.res.Get(), up_motion_.state, was);
            }
        }
        ++fg_layers_;
    }
    return true;
}

// a draw's middle in the world and its half reach, from up to 16 of its vertices
bool D3D12Backend::DrawMiddle(const State& s, const Assembled& a, bool prog, float mid[3], float& reach) {
    float w[12];
    if (prog) {
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) w[r * 4 + c] = s.vsc[size_t(96 + 14 + r)][size_t(c)];
    } else {
        const float* m = s.transforms[kTsWorld].data();
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) w[r * 4 + c] = m[c * 4 + r];
    }
    const uint32_t n = a.index_count ? a.index_count : a.draw_count;
    float lo[3] = {3e38f, 3e38f, 3e38f}, hi[3] = {-3e38f, -3e38f, -3e38f};
    uint32_t got = 0;
    for (uint32_t i = 0, step = std::max(n / 16, 1u); i < n; i += step) {
        int64_t v = i;
        if (a.index_count)
            v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                  : static_cast<const uint32_t*>(a.index_src)[i]) + a.base_vertex;
        float o[3];
        if (v < 0 || !ReadVertexPosition(a, uint32_t(v), o)) continue;
        for (int r = 0; r < 3; r++) {
            const float p = w[r * 4] * o[0] + w[r * 4 + 1] * o[1] + w[r * 4 + 2] * o[2] + w[r * 4 + 3];
            lo[r] = std::min(lo[r], p), hi[r] = std::max(hi[r], p);
        }
        got++;
    }
    if (!got) return false;
    reach = 0;
    for (int r = 0; r < 3; r++) mid[r] = (lo[r] + hi[r]) * 0.5f, reach = std::max(reach, (hi[r] - lo[r]) * 0.5f);
    return std::isfinite(mid[0]) && std::isfinite(mid[1]) && std::isfinite(mid[2]);
}

void D3D12Backend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (SpriteOnStage3(s, prim)) {
        Draw(SpriteStageZero(s), prim, start, count, indices);
        return;
    }
    // Reserve headroom for compound effects and the final present at a draw boundary.
    if (CurrentFrame().srv > kSrvCount / kFrames - 2048) Submit(true);
    PerfScope perf_draw{g_perf.draw};
    g_perf.draws++;
    // a light's glow: taken first, so a draw that ends early does not pass it on to the next
    bool glow_next = glow_next_;  // a running light's glow: its light comes from its mark
    glow_next_ = false;
    bool glow_sprite = glow_next || glow_drawing_;
    glow_pull_ = 0;
    if (cap_) CapStep(s.rt);
    if (DepthCopy(s)) return;
    DrawEnd draw_end{ext_};
    if (ext_) ext_->BeginDraw(s);
    Assembled& a = asm_;
    if (!AssembleDraw(s, prim, start, count, indices, a)) return;
    // the game's water on the lens: a bump map refracting a copy of the screen (water_droplet.psh, texture modes
    // 0xC1), replaced by the lens pass
    if (app::Get().lens_water && s.ps && s.rs[kRsPsTextureModes] == 0xC1) {
        LensDroplets(a);
        return;
    }
    if (a.pretransformed && PostWorldDue(s.rt)) PostWorld();
    // the game's boost shimmer (shimmer.psh: texture modes 0x4C1), replaced at full resolution
    if (app::Get().modern_boost && a.pretransformed && s.ps && s.rs[kRsPsTextureModes] == 0x4C1) {
        BoostApply(s, a);
        return;
    }
    // the game's HUD switched off (g_hide_hud): its screen space draws are left out
    if (a.pretransformed && g_hide_hud.load(std::memory_order_relaxed)) return;
    // past the ring every upload is a buffer of its own: seconds lost on a frame that draws a whole level once
    if (CurrentFrame().used > kUploadSize - kUploadReserve) Submit(true);
    if (!BindTargets(s)) return;
    if (ext_ && ext_->Bound(*this, s, bound_rt_, bound_ds_, a.pretransformed) && !BindTargets(s)) return;

    if (DrawCinematicEdge(s, a)) return;

    // vertex shader
    DrawShaders sh = ClassifyShaders(s, a, count);
    if (sh.prog) EnsureProgramHash(s);
    if (app::Get().effect_wake && wake_updated_!=presents_ && sh.prog && !a.pretransformed &&
        !sh.quad && s.rs[kRsZEnable] && bound_rt_ && bound_ds_ && bound_rt_->gw==guest_w_ && bound_rt_->gh==guest_h_) {
        float wvp[16], world[16], inv_world[16], vp[16], eye[3];
        for(int r=0;r<4;++r) for(int k=0;k<4;++k) {
            wvp[r*4+k]=s.vsc[size_t(96+r)][size_t(k)];
            world[r*4+k]=s.vsc[size_t(96+14+r)][size_t(k)];
        }
        for(int k=0;k<3;++k) eye[k]=s.vsc[size_t(96+18)][size_t(k)];
        if (Invert4(world,inv_world)) { MatMul(wvp,inv_world,vp); PrepareAirWake(vp,eye); }
    }

    if (sh.prog && !diag::SkipPrograms().empty() &&
        std::find(diag::SkipPrograms().begin(), diag::SkipPrograms().end(), s.vs->hash) != diag::SkipPrograms().end())
        return;
    if ((sky_on_ || water_on_) && sh.prog &&
        std::find(g_sky_programs.begin(), g_sky_programs.end(), s.vs->hash) != g_sky_programs.end()) {
        if (sky_on_) {
            if (!sky_drawn_) SkyDraw(s, a);
            return;
        }
        // Read original sky lighting once per present, without suppressing its draw.
        if (water_weather_frame_ != presents_) {
            water_weather_frame_ = presents_;
            SkyWeather(s);
        }
    }
    if (water_on_ && sh.prog &&
        std::find(g_water_programs.begin(), g_water_programs.end(), s.vs->hash) != g_water_programs.end() &&
        WaterDraw(s, a))
        return;
    if (rts_on_ && sh.prog && !g_rt_replaced_programs.empty() &&
        std::find(g_rt_replaced_programs.begin(), g_rt_replaced_programs.end(), s.vs->hash) !=
            g_rt_replaced_programs.end()) {
        if (census_) census_->rt_replaced++;
        // the map they draw into: its readers draw the game's shadow on the water and the ground
        if (bound_rt_) game_shadow_map_ = bound_rt_->data, game_shadow_frame_ = presents_;
        return;
    }
    // Snapshot the original draw as a non-owning view; never copy its potentially large vectors.
    // The source storage belongs to asm_ and remains alive throughout this draw.
    Assembled source_geom;
    if (s.rs[kRsZEnable] && !a.pretransformed && a.topology == Topology::Triangles &&
        (app::Get().custom_meshes || app::Get().dump_meshes)) {
        source_geom.regs=a.regs; source_geom.vertex_count=a.vertex_count; source_geom.topology=a.topology;
        source_geom.strip=a.strip; source_geom.pretransformed=a.pretransformed; source_geom.decode=a.decode;
        source_geom.elements=a.elements; source_geom.buffers=a.buffers; source_geom.buffer_count=a.buffer_count;
        source_geom.index_src=a.index_src; source_geom.index16=a.index16; source_geom.index_count=a.index_count;
        source_geom.draw_count=a.draw_count; source_geom.base_vertex=a.base_vertex;
        SpanScope mesh_span{this,"mesh replacements"};
        // a skinned model (its program picks each vertex's bones through a0): no generated meshes, they would
        // mix vertices bound to different bones into stretched slabs
        meshpack::Apply(a, SimpleState(s, kMZWriteEnable) != 0, s, sh.prog, sh.prog && Facts(s).palette);
    }
    const Assembled& coast_geom = a.mesh_terrain ? source_geom : a;
    // The shared DXR scene always sees the exact raster geometry. The original
    // terrain view is only for the independent coastal/air-effect collectors.
    source_geom.mesh_source_key = a.mesh_alias_source_key ? a.mesh_alias_source_key : a.mesh_source_key;
    const Assembled& rt_geom = a;
    sh.vkey = VertexKey(s, a, sh);
    uint32_t compiler_gen = compiler_gen_;
    // an effect over the frame (blended, depth tested, no depth written: smoke, fire, sparks, spray, glows) may wait
    // for its shaders and pipeline: left out for the few frames they take on a worker, never holding the game
    const bool may_wait = !a.pretransformed && s.rs[kRsZEnable] && SimpleState(s, kMBlendEnable) &&
                          !SimpleState(s, kMZWriteEnable) && bound_rt_ && bound_rt_->gw == guest_w_ &&
                          bound_rt_->gh == guest_h_ && app::Get().async_shaders;
    // For a required draw, let the vertex compiler run alongside texture
    // uploads and pixel compilation. Always resolve both stages before drawing.
    const bool overlap = !may_wait && !a.pretransformed && s.rs[kRsZEnable] && PreviewShaders();
    EnsureVertexShader(s, a, sh, may_wait || overlap);

    // stage textures, then the pixel shader made for them
    DrawTextures stages;
    // screen space: pretransformed, or drawn without a depth test (the HUD, menus, text and loading screens)
    drawing_2d_ = a.pretransformed || !s.rs[kRsZEnable];
    drawing_pre_ = a.pretransformed;
    // a texture dumped now goes to the folder of what this draw is (texture_dump_sorted): 2D in flight the HUD, else a
    // menu's; a 3D effect (blended, no depth written: smoke, fire, sparks, glows) a particle; the rest the world's
    if (app::Get().dump_textures)
        texturedumper::SetDumpKind(drawing_2d_ ? (g_hud_scaling.load(std::memory_order_relaxed) ? texturedumper::DumpKind::Hud
                                                                                                 : texturedumper::DumpKind::Menus)
                                   : SimpleState(s, kMBlendEnable) && !SimpleState(s, kMZWriteEnable)
                                       ? texturedumper::DumpKind::Particles
                                       : texturedumper::DumpKind::World);
    bool bound = BindStageTexturesAndTargets(s, stages);
    drawing_2d_ = false;
    if (!bound) return;
    if (stages.lightning && sky_on_ && post_frame_.have && kernel::g_level_lightning.load() &&
        SimpleState(s, kMBlendEnable) && bound_rt_ && bound_rt_->gw == guest_w_ && bound_rt_->gh == guest_h_) {
        float vp[16], inv[16], eye[3];
        if (WorldCamera(vp, inv, eye)) {
            float lo[3] = {1e20f,1e20f,1e20f}, hi[3] = {-1e20f,-1e20f,-1e20f};
            const auto n = a.index_count ? a.index_count : a.draw_count;
            for (uint32_t i=0; !a.pretransformed && i<n; i+=std::max(1u,n/32)) {
                int64_t v = i;
                if (a.index_count)
                    v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                          : static_cast<const uint32_t*>(a.index_src)[i]) + a.base_vertex;
                float o[3];
                if (v < 0 || !ReadVertexPosition(a,uint32_t(v),o)) continue;
                for (int r=0; r<3; ++r) {
                    auto m = [&](int c) { return sh.prog ? s.vsc[96+14+r][c] : s.transforms[kTsWorld][4*c+r]; };
                    float q = m(0)*o[0]+m(1)*o[1]+m(2)*o[2]+m(3);
                    lo[r]=std::min(lo[r],q);
                    hi[r]=std::max(hi[r],q);
                }
            }
            // Smaller bolts are also used by weapons. Leave those and the impact sprites alone.
            float span = hi[1]-lo[1];
            if (stages.lightning == 1 || span > 160.f) {
                lightning_.Observe((lo[0]+hi[0])*0.5f,(lo[2]+hi[2])*0.5f,span);
                return;
            }
        }
    }
    // Refined props and terrain both use RSM1. A 32-byte stream alone
    // cannot distinguish a cliff from a cutout girder or railing.
    const bool world_alpha = !a.pretransformed && a.topology == Topology::Triangles &&
                             s.rs[kRsZEnable] && bound_ds_ && bound_rt_ &&
                             bound_rt_->gw == guest_w_ && bound_rt_->gh == guest_h_;
    const bool tested = SimpleState(s,kMAlphaTestEnable) != 0;
    const bool alpha_blend = SimpleState(s,kMBlendEnable) != 0;
    bool masked = false;
    if (world_alpha && tested && !stages.terrain_base)
        stages.foliage_profile = meshpack::FoliageProfile(a);
    if (world_alpha && !stages.terrain_base) {
        const unsigned distance = app::Get().draw_distance;
        // Source-alpha blends can use fractional opacity without ever
        // falling below the cutout detector's half-alpha threshold.
        const bool over = alpha_blend && SimpleState(s,kMDestBlend) == 0x303;
        for (int i=0; i<4; ++i) {
            const auto& view = stages.sv[i];
            if (!stages.res[i] || stages.rt[i] || stages.movie[i] || stages.info[i].shadow ||
                view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D) continue;
            const bool kill = s.tss[size_t(i)][kTssAlphaKill] == 4;
            const bool mask = kill || ((tested || alpha_blend) && stages.cutout[i] != 0);
            if (!mask && !over) continue;
            masked |= mask;
            if (distance <= 100 || view.Texture2D.MipLevels < 2) continue;
            // A factor of two in projected range corresponds to one mip.
            stages.alpha_lod[i] = std::log2(float(distance) / 100.0f);
            static unsigned logged = 0;
            if (logged != distance) {
                logged = distance;
                LOGR("draw distance: world alpha %u%%, retaining %.2f mip levels",distance,stages.alpha_lod[i]);
            }
        }
    }
    const Assembled& cliff_decl = source_geom.buffer_count ? source_geom : a;
    stages.cliff_surface = !a.pretransformed && a.topology == Topology::Triangles &&
                           s.rs[kRsZEnable] && (stages.terrain_base ||
                           (cliff_decl.regs == 63 && cliff_decl.buffers[0].stride == 32 &&
                            ((a.mesh_terrain && !masked) || stages.cliff[0] || stages.cliff[1] || stages.cliff[2] || stages.cliff[3])));
    if (stages.cliff_surface) {
        static bool reported = false;
        if (!reported) {
            LOGR("terrain stability: terrain material detected (RSM %d), stable mip filtering, solid shadow caster", int(a.mesh_terrain));
            reported = true;
        }
    }
    // the game's propwash rings under a low plane: the spray pass (gpu/spray.h) draws the water's answer instead, and
    // both at once had drawn two
    if (app::Get().water_spray && (stages.propwash[0] || stages.propwash[1])) return;
    // the game's shore water, a strip of coloured, foaming water over the beach: the modern sea draws its own shallows
    // and surf there
    // Only a blended draw that writes no depth, an overlay: the beaches' own ground samples the same textures, opaque
    // or blended with depth (skipping those had taken the beaches away)
    if (water_on_ && !a.pretransformed &&
        (stages.shore[0] || stages.shore[1] || stages.shore[2] || stages.shore[3])) {
        bool blended = SimpleState(s, kMBlendEnable) != 0;
        static uint32_t told = 0;
        uint32_t kind = 1u << ((blended ? 4 : 0) + (stages.shore[0] ? 0 : stages.shore[1] ? 1 : stages.shore[2] ? 2 : 3));
        if (!(told & kind)) {
            told |= kind;
            LOGR("modern water: a draw samples the game's shore textures (stages %d%d%d%d, %s, z write %d, %u "
                 "vertices): %s",
                 stages.shore[0], stages.shore[1], stages.shore[2], stages.shore[3], blended ? "blended" : "opaque",
                 int(SimpleState(s, kMZWriteEnable) != 0), a.index_count ? a.index_count : a.draw_count,
                 blended && !SimpleState(s, kMZWriteEnable) ? "skipped" : "kept");
        }
        if (blended && !SimpleState(s, kMZWriteEnable)) return;
        // a flat sheet lying on the sea (a few vertices, all at sea level: the shallows' colour drawn around a dock or
        // a rock, a diamond of flat cyan without waves or foam over the modern sea) is water, not sand: the modern sea
        // draws its own there. The beaches' strips rise from the sea onto the land and stay
        if (blended) {
            uint32_t n = a.index_count ? a.index_count : a.draw_count;
            float lo = 3e38f, hi = -3e38f;
            bool read = n > 0;
            for (uint32_t k = 0, step = std::max(n / 32, 1u); read && k < n; k += step) {
                int64_t v = k;
                if (a.index_count)
                    v = int64_t(a.index16 ? static_cast<const uint16_t*>(a.index_src)[k]
                                          : static_cast<const uint32_t*>(a.index_src)[k]) + a.base_vertex;
                float o[3];
                if (v < 0 || !ReadVertexPosition(a, uint32_t(v), o)) {
                    read = false;
                    break;
                }
                float y;
                if (sh.prog) {
                    const auto& row = s.vsc[size_t(96 + 15)];  // World's y row
                    y = row[0] * o[0] + row[1] * o[1] + row[2] * o[2] + row[3];
                } else {
                    const float* m = s.transforms[kTsWorld].data();  // row vectors: y = o . column 1
                    y = m[1] * o[0] + m[5] * o[1] + m[9] * o[2] + m[13];
                }
                lo = std::min(lo, y), hi = std::max(hi, y);
            }
            if (read && std::fabs(lo) < 3.0f && std::fabs(hi) < 3.0f && hi - lo < 1.5f) {
                static uint32_t flat_told = 0;
                if (flat_told++ < 4)
                    LOGR("modern water: a flat sheet of shallows at sea level (%u vertices, %.1f to %.1f): skipped", n,
                         lo, hi);
                return;
            }
        }
        // the beach's own strip, the sand with the game's foam over it in one pass: kept for the sand, its foam stage
        // read as transparent black (a null view), so the foam is the modern sea's moving swash and not a still band
        bool unbound = false;
        for (int i = 0; i < 4; i++)
            if (stages.shore_foam[i]) stages.res[i] = nullptr, unbound = true;
        static bool told_ps = false;
        if (unbound && !told_ps) {
            told_ps = true;
            LOGR("modern water: the beach strip's foam stage unbound; its pixel shader:\n%s",
                 PixelHlsl(MakePixelKey(s, stages.info)).c_str());
        }
    }
    // the game's projected shadow: a blended pass that draws the sea and ground under a plane again, its own old look
    // and the (empty, its casters skipped) shadow map, a disc around the plane. The RT shadows stand in for it
    if (!a.pretransformed && (stages.game_shadow[0] || stages.game_shadow[1] || stages.game_shadow[2] ||
                              stages.game_shadow[3])) {
        bool blended = SimpleState(s, kMBlendEnable) != 0;
        static int told = 0;
        if (told < 4) {
            told++;
            LOGR("sun shadows: a draw reads the game's shadow map (stages %d%d%d%d, %s): %s", stages.game_shadow[0],
                 stages.game_shadow[1], stages.game_shadow[2], stages.game_shadow[3], blended ? "blended" : "opaque",
                 blended || stages.game_shadow[0] ? "skipped" : "kept");
        }
        if (blended || stages.game_shadow[0]) {
            if (census_) census_->rt_replaced++;
            return;
        }
    }
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.text_stages = stages.text_stages;
    pk.quad = sh.quad;
    pk.env = EnvStage(s, a, sh, pk);
    pk.env_block = pk.env ? 0 : EnvBlock(s, a, sh, pk);
    // soft particles: a blended world draw that writes no depth (smoke, fire, explosions, spray), fading its alpha
    // (alpha blends) or its colour (additive with a source of ONE) where it meets the scene behind it
    pk.soft = 0;
    pk.smoke = 0;
    bool translucent = false, vertex_fog = false, particle = false, vol_add = false, vol_one = false;
    pk.volume = 0;
    pk.fxlook = 0;
    bool wake_draw = false;  // a blended effect the planes' wakes move
    pk.pom = pk.relief = 0;
    pk.material = 0;
    const app::Settings& fx = app::Get();
    if (!a.pretransformed && !sh.quad && s.rs[kRsZEnable] && bound_rt_ && bound_ds_ &&
        bound_rt_->w == bound_ds_->w && bound_rt_->h == bound_ds_->h) {
        PsoKey bk;
        std::memset(&bk, 0, sizeof(bk));
        bk.has_ds = true;
        KeyBlend(s, bk);
        KeyDepthStencil(s, a, bk);
        vertex_fog = bk.zwrite && s.rs[kRsFogEnable] && (!ModernFog() || MissionDome());
        // 3D particles are the enhanced system's (particle_system)
        const bool p3d = fx.particles_3d && app::ParticlesEnhanced();
        if (sh.prog && pvcam_frame_ != presents_ && p3d) PvolCamera(s);
        if (!pk.env && bk.blend && !bk.zwrite && !stages.cliff_surface) {
            // D3DBLEND: 0 zero, 1 one, 0x300 src colour, 0x301 inverse src colour, 0x302 src alpha, 0x303 inverse src
            // alpha, 0x306 dest colour
            bool add = bk.dst == 1, over = bk.dst == 0x303, screen = bk.dst == 0x301;
            translucent = over && (bk.src == 0x302 || bk.src == 1) && BlendOp(bk.op) == D3D12_BLEND_OP_ADD &&
                          !glow_sprite && !stages.prop_disc[0] && !stages.prop_disc[1];
            // Only source-over and additive RGB can be accumulated independently
            // of the background. Keep decals, shore effects and screen copies in place.
            particle = (over || add) && (bk.src == 0x302 || bk.src == 1) &&
                       BlendOp(bk.op) == D3D12_BLEND_OP_ADD && (bk.wmask & 7) == 7 &&
                       !stages.rt[0] && !stages.movie[0] && !stages.shore[0] && !stages.shore[1] &&
                       !stages.propwash[0] && !stages.propwash[1] && !stages.shore_foam[0] &&
                       !stages.foliage[0] && !stages.prop_disc[0] && !stages.prop_disc[1];
            if (fx.soft_particles && g_reversed_depth && !app::ParticlesVanilla()) {
                if (bk.src == 0x302 && (add || over || screen)) pk.soft = kSoftAlpha;
                else if (bk.src == 1 && (add || screen)) pk.soft = kSoftColour;
                else if (bk.src == 1 && over) pk.soft = kSoftAlpha | kSoftColour;  // premultiplied
                else if ((bk.src == 0x306 && bk.dst == 0) || (bk.src == 0 && bk.dst == 0x300)) pk.soft = kSoftMul;
                else if (bk.src == 0x306 && bk.dst == 0x300) pk.soft = kSoftMul2;
                if (pk.soft && glow_sprite) {
                    pk.soft |= kSoftGlow;
                    glow_pull_ = std::clamp(glow_size_ * 0.5f, 0.5f, 60.0f);
                }
                if (pk.soft) soft_kinds_[0]++;
                else {
                    soft_kinds_[1]++;
                    if (soft_other_ == 0) soft_other_ = (bk.src << 16) | bk.dst;
                }
            }
            // Airflow: alpha-blended smoke/dust, not additive flashes or glow sprites, prop discs or shadow decals.
            wake_draw = fx.effect_wake && over && (bk.src == 0x302 || bk.src == 1) && !glow_sprite &&
                        !stages.prop_disc[0] && !stages.prop_disc[1] && !stages.shore[0] && !stages.shore[1] &&
                        !stages.propwash[0] && !stages.propwash[1];
            // smoke: drawn over what is behind it by its alpha (fire and flashes are mostly additive)
            if (fx.smoke_lighting && bk.src == 0x302 && over && !app::ParticlesVanilla()) pk.smoke = 1;
            // the modern look on the tracers and muzzle flashes the modern particle system leaves to the game (their
            // vertex program shapes and turns them): drawn where and as the game draws them, shaded modern
            // (a light's glow sprite only as a lamp: its halo still pulled toward the camera by the soft path)
            bool flak_flash = false;
            if (app::ParticlesModern() && (add || over) && (bk.src == 0x302 || bk.src == 1)) {
                TextureDesc tfd;
                if (s.textures[0] && Describe(s.textures[0], tfd))
                    if (const Tex* tf = TexByData(tfd.data)) {
                        const uint64_t tk = tf->pt_key;
                        flak_flash = particles::FlakFlash(tk);
                        if (particles::Lamp(tk) || flak_flash) pk.fxlook = 4;
                        else if (glow_sprite) {
                        } else if (particles::Family(tf->pt_family) == particles::Family::Tracer) pk.fxlook = 1;
                        else if (particles::MuzzleFlash(tk)) pk.fxlook = 5;  // (a gun's flash: fuller, round)
                        else if (particles::RocketExhaust(tk) || particles::BoostFlame(tk))
                            pk.fxlook = 2;  // (a rocket's motor flame and the boost's, which the game draws, as flames too)
                        else if (particles::RocketFlare(tk)) pk.fxlook = 3;
                    }
                if (pk.fxlook) pk.smoke = 0;
                if (pk.fxlook && bk.src == 1) pk.fxlook |= 16;  // (ONE: its colour premultiplied by its shape)
            }
            // burst1.tga (a flak burst's white flash): never on an explosion, ours or the game's (it lingered as a
            // white light in the smoke), nor at the open sea's surface (a blast there is spray alone, registered as
            // no explosion: the flash had stood on the water as a white blob); elsewhere ours alone, a lamp, never the
            // game's picture
            if (app::ParticlesModern()) {
                if (!flak_flash && s.textures[0]) {
                    TextureDesc fd;
                    if (Describe(s.textures[0], fd))
                        if (const Tex* ft = TexByData(fd.data)) flak_flash = particles::FlakFlash(ft->pt_key);
                }
                if (flak_flash) {
                    float fm[3], fr = 0;
                    if (!(pk.fxlook & 15) || !DrawMiddle(s, a, pk.programmable != 0, fm, fr) ||
                        NearExplosion(fm, std::max(fr, 1.0f)) || OnSea(fm, 6.0f + std::max(fr, 1.0f) * 2.0f))
                        return;
                }
            }
            // 3D particles: the world's sprites (smoke, fire, sparks, flashes, glows, lamp halos) drawn as volumes;
            // a screen blend (ONE, INVSRCCOLOR: the lamps' halos and light cones) takes the volume's light as an
            // additive one does
            const bool screen_fx = screen && bk.src == 1 && BlendOp(bk.op) == D3D12_BLEND_OP_ADD && (bk.wmask & 7) == 7 &&
                                   !stages.rt[0] && !stages.movie[0] && !stages.shore[0] && !stages.shore[1] &&
                                   !stages.propwash[0] && !stages.propwash[1] && !stages.shore_foam[0] &&
                                   !stages.foliage[0] && !stages.prop_disc[0] && !stages.prop_disc[1];
            // only the game's particle textures (the ParticleKind table) and its lights' glows: a blended world
            // surface guessed at from its picture was made one too (lava as burning smoke, neon signs as tracers,
            // a ship's glass as a shockwave, plain translucent geometry as smoke puffs)
            bool known = glow_sprite;
            if (!known) {
                TextureDesc td0;
                if (s.textures[0] && Describe(s.textures[0], td0))
                    if (const Tex* t0x = TexByData(td0.data)) known = t0x->pt_kind != 0;
            }
            const bool vol_blend = (((particle || glow_sprite) && (add || over)) || screen_fx) && known;
            if (vol_blend && p3d && a.topology == Topology::Triangles && !stages.cloud[0] &&
                stages.lightning != 1 && PvolFrame()) {
                pk.volume = 1;
                pk.smoke = 0;  // its own light through the puff in place of the smoke lighting
                vol_add = add || screen;
                vol_one = bk.src == 1;
            } else if (p3d) {
                // why: 1 its blend, 2 a cloud layer, 4 lightning, 8 no camera this frame
                const uint32_t why = (vol_blend ? 0u : 1u) | (stages.cloud[0] ? 2u : 0u) |
                                     (stages.lightning == 1 ? 4u : 0u) |
                                     (vol_blend && !stages.cloud[0] && stages.lightning != 1 ? 8u : 0u);
                if (volume_skipped_++ == 0) volume_skip_blend_ = (bk.src << 16) | bk.dst;
                volume_skip_why_ |= why;
                if ((add || over || screen) && (bk.src == 0x302 || bk.src == 1))
                    VolumeTexNote(s, false, 0, 0, 0, add || screen,
                                  why | ((bk.wmask & 7) != 7 ? 32u : 0u) | (stages.prop_disc[0] ? 64u : 0u) |
                                      (stages.rt[0] ? 128u : 0u) | (stages.shore[0] ? 256u : 0u) | (known ? 0u : 512u));
                if ((add || over) && (bk.src == 0x302 || bk.src == 1) && !vol_blend) {
                    volume_fx_kept_++;
                    volume_fx_why_ |= (stages.rt[0] ? 1u : 0u) | (stages.movie[0] ? 2u : 0u) |
                                      (stages.shore[0] || stages.shore[1] || stages.shore_foam[0] ? 4u : 0u) |
                                      (stages.propwash[0] || stages.propwash[1] ? 8u : 0u) |
                                      (stages.foliage[0] ? 16u : 0u) |
                                      (stages.prop_disc[0] || stages.prop_disc[1] ? 32u : 0u) |
                                      ((bk.wmask & 7) != 7 ? 64u : 0u) |
                                      (BlendOp(bk.op) != D3D12_BLEND_OP_ADD ? 128u : 0u);
                }
            }
        }
        // surface detail: an opaque world draw at the frame's size whose stage 0 is a plain 2D texture at tc0
        const TexInfo& t0 = stages.info[0];
        bool plain0 = t0.kind == kTex2D && !t0.shadow && !(t0.flags & (kTexWide | kTexUpscale | kTexTarget)) && !stages.rt[0];
        bool at_tc0 = pk.programmable ? (pk.tex_modes & 0x1F) == 1 : pk.ff[0][0] > 1 && !(pk.proj & 1);
        // Many solid world draws have blending enabled. Keep the depth
        // writers, excluding compositing passes and translucent effects.
        const bool solid = !bk.blend || (BlendOp(bk.op) == D3D12_BLEND_OP_ADD &&
                           ((bk.src == 1 && bk.dst == 0) || (bk.src == 0x302 && bk.dst == 0x303)));
        const bool surface = solid && bk.zwrite && plain0 && at_tc0 && bound_rt_->gw == guest_w_ &&
                             bound_rt_->gh == guest_h_ && !stages.cloud[0] && !stages.movie[0] &&
                             !stages.prop_disc[0] && !stages.prop_disc[1] && !stages.shore_foam[0];
        // Shared detail atlases also contain props. Only the verified rock
        // draws may grow ground cover from those atlases.
        if (fx.ground_cover && sh.prog && solid && bk.zwrite && !pk.env && !sh.sprite &&
            a.topology == Topology::Triangles && (a.regs & 1) &&
            bound_rt_->gw == guest_w_ && bound_rt_->gh == guest_h_) {
            const auto key = a.mesh_source_key;
            const bool smallRock = key == 0x0e350d835b8c20efull || key == 0xb947444cc86fbd87ull ||
                key == 0x523fb20e0ec198e1ull || key == 0xf138a3b67997fe5dull ||
                key == 0xd49c254da6c5f7c6ull || key == 0xb829dafd467364c0ull;
            for (unsigned j=0; j<4; ++j) {
                if (!pk.programmable && pk.ff[j][0] <= 1) break;
                const auto& t = stages.info[j];
                if (!(stages.ground[j] || (smallRock && j==0)) || t.kind != kTex2D ||
                    t.shadow || stages.rt[j]) continue;
                if (pk.programmable && ((pk.tex_modes >> (5*j)) & 31) != 1) continue;
                pk.ground_cover = j+1;
                break;
            }
        }
        pk.pom = !pk.env && !bk.blend && surface && fx.pom && fx.pom_depth && mat_cam_ok_ && !pk.alphakill && !pk.alphatest &&
                 !stages.cloud[0] && !stages.rt[0] && !t0.rect &&
                 (pk.programmable || pk.ff[0][0] < 25);
        // material maps: its pack's material map in place of the surface detail's guess; and the material kept for
        // the effect lights while they light the frame
        const bool automatic = fx.local_materials && !t0.rect && stages.res[0] &&
                               stages.sv[0].Texture2D.MipLevels > 1 && !stages.shore[0];
        if (surface && !fx.normal_only && fx.material_maps && (stages.mat[0] || automatic) && mat_cam_ok_) {
            pk.material = stages.mat[0] ? kMaterialOn : kMaterialAuto;
            if (fx.effect_lights && !fx_frame_.applied && MaterialBegin()) pk.material |= kMaterialOut;
        } else if (!pk.env && fx.surface_detail && fx.surface_detail_strength > 0 && surface) {
            pk.relief = 1;
        }
    }
    if (sky_on_ && sky_ && sky_->Ready() && !a.pretransformed && !pk.env && stages.cloud[0] &&
        stages.info[0].kind == kTex2D && !stages.info[0].shadow &&
        bound_rt_ && bound_rt_->gw == guest_w_ && bound_rt_->gh == guest_h_) {
        // the game's cloud puffs: the modern sky's volumetric clouds and terrain mist (world space, marched once,
        // lit as clouds) stand for them; the sprites marched one by one in their own texture's space swam, flickered
        // and showed coloured rims, and cost their overdraw
        static bool told = false;
        if (!told) {
            told = true;
            LOGR("modern sky: the game's cloud puff sprites left to the volumetric clouds and terrain mist");
        }
        VolumeTexNote(s, false, 0, 0, 0, false, 16);
        return;
    }
    // Cloud banks use source-over and disable depth writes in build_key below.
    // Select the layer before compiling so these pixels never write a second
    // shadow coverage target for colour that is absent from the opaque scene.
    const bool effect_layer = (particle || pk.cloud) && !pk.env && !(pk.material & kMaterialOut) &&
                              s.zs.data == sky_frame_.zs.data && PropLayerBegin(s);
    if (!effect_layer && rts_on_ && !rts_frame_.applied && (translucent || pk.cloud || vertex_fog) &&
        !pk.env && !(pk.material & kMaterialOut) && !sh.quad && BeginHaze(s))
        pk.haze = (translucent || pk.cloud) ? 1u : 2u;
    pk.airflow = wake_draw ? 1u : 0u;
    // tall grass: the ground cover's draws write its mask beside their colour (and the haze's or material's target)
    pk.grass_out = pk.ground_cover && !pk.env && GrassBegin(s) ? (((pk.material & kMaterialOut) || pk.haze) ? 2u : 1u) : 0u;
    // a material map or the surface detail is an extra on an opaque draw that is drawn in any case: its shader and
    // pipeline are made on a worker and the draw shown without the extra meanwhile, never a frame held for it (the
    // stutters where a new area's materials met the frame: several shaders and pipelines compiled in it)
    // so are the high quality HUD's drawings and a 3D particle's volume where the draw cannot wait (the HUD, a smaller
    // target): the sprite drawn as it is for the frames they take, not a frame held 200-450 ms for their compile
    bool hud_art = false;
    for (const TexInfo& t : pk.tex) hud_art = hud_art || t.art;
    bool extra = (pk.material || pk.relief || pk.pom || pk.volume || hud_art) && !may_wait && dxc_ && fx.async_shaders;
    auto plain = [&] {
        pk.material = 0;
        pk.volume = 0;
        for (TexInfo& t : pk.tex) t.art = 0;
        if (pk.grass_out) pk.grass_out = pk.haze ? 2u : 1u;
        pk.pom = pk.relief = 0;
        extra = false;
        sh.pkey = Hash(&pk, sizeof(pk));
        EnsurePixelShader(pk, sh, may_wait);
        frame_fallbacks_++;
    };
    sh.pkey = Hash(&pk, sizeof(pk));
    EnsurePixelShader(pk, sh, may_wait || extra);
    if (extra && !sh.ps_code) plain();
    if (compiler_gen != compiler_gen_ || (overlap && !sh.vs_code)) {
        const auto pixel_gen = compiler_gen_;
        EnsureVertexShader(s, a, sh);
        // A failed vertex job may have switched the backend to FXC.
        if (pixel_gen != compiler_gen_) EnsurePixelShader(pk, sh, may_wait);
    }
    if (!sh.vs_code || !sh.ps_code) return;

    // pipeline
    PsoKey k;
    bool to_layer = false;
    auto build_key = [&] {
        BuildPipelineKey(s, a, sh.vh, sh.ph, k);
        if (pk.cloud) {
            k.blend = 1;
            k.src = 0x302;
            k.dst = 0x303;
            k.op = 0x8006;
            k.zwrite = 0;
        }
        // a spinning propeller's disc is see-through: its depth would hide what is behind it from the passes after
        // the world (fog, the sky and clouds' overlay, god rays) and cast a ray traced shadow of a solid disc on the sea
        if (k.zwrite && !a.pretransformed && (stages.prop_disc[0] || stages.prop_disc[1])) k.zwrite = 0;
        // and, alpha blended, into the propeller layer while the sky's overlay is still to come
        const bool prop = (stages.prop_disc[0] || stages.prop_disc[1]) && !a.pretransformed && k.blend &&
                          k.src == 0x302 && k.dst == 0x303 && BlendOp(k.op) == D3D12_BLEND_OP_ADD;
        to_layer = !k.zwrite && k.has_rt && k.has_ds && (effect_layer || (prop && PropLayerBegin(s)));
        if (to_layer) k.layer = 1;
        k.sprite = sh.sprite;
        k.env = pk.env && k.has_rt ? 1 : 0;
        k.haze = k.has_rt && !to_layer ? pk.haze : 0;
        k.mat = (pk.material & kMaterialOut) && k.has_rt ? 1 : 0;
        k.grass = k.has_rt && !k.env && !to_layer ? pk.grass_out : 0;
    };
    build_key();
    auto pipeline = [&]() -> ID3D12PipelineState* {
        auto* ready = EnsurePipeline(k, sh.vs_code, sh.ps_code, may_wait || extra);
        if (ready || !dxc_) return ready;
        // A worker that is still compiling has no entry yet. A completed null entry means the
        // driver rejected the draw. Rebuild all stages together without changing other SM6 passes.
        uint64_t key = DrawPipelineHash(k);
        if (!psos_.contains(key) || !retried_psos_.insert(key).second || FAILED(dev_->GetDeviceRemovedReason()))
            return nullptr;
        PsoKey compat = k;
        std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
        if (sh.quad) src = QuadHlsl(std::move(src));
        auto* vs = Compile(src, "main", "vs_5_0", compat.vs, true);
        auto* ps = Compile(PixelHlsl(pk), "main", "ps_5_0", compat.ps, true);
        if (vs && ps) ready = EnsurePipeline(compat, vs, ps, false);
        if (ready) {
            psos_[key] = ready;
            LOGR("d3d12: recovered draw pipeline %016llx using FXC", static_cast<unsigned long long>(key));
        } else {
            LOGE("d3d12: FXC retry failed for draw pipeline %016llx", static_cast<unsigned long long>(key));
        }
        return ready;
    };
    ID3D12PipelineState* pso = pipeline();
    if (!pso && extra) {
        plain();
        if (!sh.ps_code) return;
        build_key();
        pso = pipeline();
    }
    if (k.has_ds && k.zwrite) depth_writes_++;  // the soft particles' depth copy is behind by one more
    if (!pso) return;
    if (census_) CensusDraw(s, a, sh, count);
    const bool collect_coast = water_on_ && presents_ % std::max(1u, app::Get().coast_collect_interval) == 0;
    if (collect_coast || (RtScene() && !rts_frame_.applied) || (census_ && water_on_))
        RtCollect(s, rt_geom, coast_geom, sh, k, pk, stages);
    if (rts_on_ && rts_frame_.applied && sh.prog && !a.pretransformed && k.zwrite &&
        s.rs[kRsZEnable] == 1 && s.rt.data == rts_frame_.rt.data && s.zs.data == rts_frame_.zs.data)
        ++rts_frame_.late_draws;
    if (sh.prog && k.zwrite && !k.blend && !pk.alphatest && !a.pretransformed && !stages.cliff_surface &&
        !stages.foliage[0] && !stages.cloud[0] && !stages.shore[0] && !stages.rt[0] &&
        bound_rt_ && bound_ds_ && bound_rt_->gw==guest_w_ && bound_rt_->gh==guest_h_)
        AirAssetCollect(s,coast_geom);

    // additive effects, and alpha blended ones that look like fire (the boost's afterburner flame, burning wrecks)
    if (glow_sprite && glow_pending_have_) GlowTint(s, a);
    if (glow_next) {
    } else if (k.blend && (k.dst == 1 || k.dst == 0x303 || (k.dst == 0x301 && k.src == 1)) && !k.zwrite &&
               !a.pretransformed &&
        ((!fx_frame_.applied && app::Get().effect_lights) ||
         (!post_frame_.applied && k.dst == 0x303 && app::Get().contrails && app::Get().vapour_trails)))
        FxCollect(s, a, sh, k);
    else if (k.blend && (k.dst == 1 || k.dst == 0x303) && !k.zwrite && !a.pretransformed && fx_frame_.applied &&
             app::Get().effect_lights && bound_rt_ && bound_rt_->gw == guest_w_ && bound_rt_->gh == guest_h_) {
        if (fx_late_seen_ != presents_) fx_late_seen_ = presents_, fx_late_frames_++;
        fx_late_++;
    }
    // the modern particle system draws this one itself, after the upscale (its light and blasts taken above)
    if (ModernCapture(s, a, sh, k, stages, glow_sprite)) return;
    if (!k.blend && k.zwrite && !a.pretransformed && !spray_frame_.applied) SprayCollect(s, coast_geom, sh);
    if (!k.blend && k.zwrite && !a.pretransformed && !post_frame_.applied) PostCollect(s, sh);
    if (ext_) binds_ = {};  // the extension may set anything
    if (pso != binds_.pso) cl_->SetPipelineState(pso);
    binds_.pso = pso;

    // constants
    GuestExtent size;
    SurfaceSize(bound_rt_ ? s.rt : s.zs, size.w, size.h);
    DrawConstants c{};
    std::memcpy(c.sunfx, post_sunfx_, sizeof(c.sunfx));
    std::memcpy(c.sunfx2, post_sunfx2_, sizeof(c.sunfx2));
    if (pk.relief) c.sunfx[3] = fx.normal_only ? float(fx.normal_radius) * (fx.normal_invert ? -1.f : 1.f) : 0.f;
    if (pk.cloud) {
        c.sunfx[2] = std::max(water_night_, weather_.night);
        c.sunfx[3] = weather_.coverage;
        // Local banks use the same measured palette without needing the dome texture bound.
        c.sunfx2[3] = 0;
        if (fx.sky_dome && pano_ && pano_->tinted) {
            std::copy_n(pano_->tint, 3, c.sunfx2);
            c.sunfx2[3] = float(fx.sky_dome_strength) / 100.0f;
        }
    }
    if (wake_draw && wake_frame_ == presents_+1 && wake_c_[0][3] > 0 && wake_camera_ok_) {
        std::memcpy(c.matcam, wake_camera_, sizeof(c.matcam));
        std::memcpy(c.wake, wake_c_, sizeof(c.wake));
        c.wake[kWakeRows-1][3] = k.src==1 ? 2.0f : 1.0f;
        wake_draws_++;
    }
    if (pk.volume && bound_rt_) {
        std::memcpy(c.pvol, pvol_, sizeof(c.pvol));
        TextureDesc td;
        // the 3D effect drawn in the sprite's place (ParticleVolume): 0 smoke or fire, 1 glowing gas, 2 dust,
        // 3 the card kept (a damage decal, a rain streak), 4 a shockwave's shell, 5 a tracer's filament, 6 a light,
        // 7 sparks, 8 an electric arc, 9 solid objects (debris), 10 a light shaft
        float mode = glow_sprite ? 6.0f : 0.0f, warm = 0.0f, sub = 0.0f;
        c.pvol[11][0] = c.pvol[11][1] = c.pvol[11][2] = 0.8f;
        c.pvol[11][3] = 1.0f;
        if (s.textures[0] && Describe(s.textures[0], td)) {
            if (const Tex* tx = TexByData(td.data)) {
                const bool streak = td.width >= 2 * td.height || td.height >= 2 * td.width;
                const float* col = tx->pt_col;
                const bool fire = col[0] > 0.25f && col[0] > col[2] * 1.5f && col[1] > col[2] * 0.9f;
                if (tx->pt_kind) {
                    // the game's own texture says what it is
                    mode = float(tx->pt_kind - 1);
                    sub = float(tx->pt_sub);
                    warm = float(tx->pt_warm);
                    if (mode == 5.0f && !streak) mode = 6.0f;  // a tracer's head seen end on: its light
                } else if (tx->pt_ring) mode = 4.0f;
                else if (streak) mode = vol_add ? 5.0f : 3.0f;
                else if (tx->hud_shape && !vol_add) mode = tx->pt_cover < 0.55f ? 2.0f : 3.0f;
                else if (glow_sprite) mode = 6.0f;
                else if (vol_add && !fire) mode = 1.0f;
                else warm = fire ? 1.0f : 0.0f;
                for (int k = 0; k < 3; k++) c.pvol[11][k] = std::clamp(col[k], 0.02f, 1.0f);
                c.pvol[11][3] = vol_add ? 1.0f : std::clamp(tx->pt_alpha, 0.2f, 1.0f);
                c.pvol[6][0] = tx->floor_rgb;
                c.pvol[6][1] = tx->floor_a;
                if (tx->swap) {  // the pack's image in its place: its background too
                    c.pvol[6][0] = std::max(c.pvol[6][0], tx->swap->floor_rgb);
                    c.pvol[6][1] = std::max(c.pvol[6][1], tx->swap->floor_a);
                }
                // a light's or a light shaft's card: its grey background taken out whole (no rectangle)
                if (mode == 6.0f || mode == 10.0f)
                    c.pvol[6][0] = std::max(c.pvol[6][0], tx->swap ? std::max(tx->floor_raw, tx->swap->floor_raw)
                                                                    : tx->floor_raw);
            }
        }
        c.pvol[6][2] = vol_add ? 2.0f : 1.0f;
        c.pvol[6][3] = mode;
        c.pvol[7][0] = 1.0f / float(std::max(bound_rt_->w, 1u));
        c.pvol[7][1] = 1.0f / float(std::max(bound_rt_->h, 1u));
        c.pvol[7][2] = warm;
        c.pvol[7][3] = vol_one ? 1.0f : 0.0f;
        c.pvol[5][1] = sub;
        c.pvol[16][3] = pk.soft ? 1.0f : 0.0f;  // the scene's depth bound: the effect collides with it
        volume_kinds_[std::min(int(mode), 10)]++;
        volume_draws_++;
        VolumeTexNote(s, true, mode, sub, warm, vol_add, 0);
    }
    if (pk.ground_cover) {
        static_assert(airflow::kMax*3+1 <= 69);
        if (fx.effect_wake && wake_frame_ == presents_+1 && wake_camera_ok_)
            std::memcpy(c.wake, wake_c_, sizeof(c.wake));
        std::copy_n(s.vsc[96+18].data(),3,c.wake[0]);
        const auto nearTier = std::min(2u,fx.mesh_quality);
        const auto farTier = std::min(nearTier,fx.mesh_lod_quality);
        c.wake[69][0] = float(nearTier);
        c.wake[69][1] = float(farTier);
        c.wake[69][2] = std::max(50.f,float(fx.mesh_lod_distance));
        c.wake[70][0] = float(std::fmod(anim_seconds_,6283.185307179586));
        WindTick();
        c.wake[69][3] = wind_.Angle();  // the painted blades' wind: the level's direction, its speed with the gusts now
        c.wake[70][1] = wind_.Speed() * (1.0f + wind_.GustNow(std::fmod(anim_seconds_, 6283.185307179586)));
        c.wake[70][2] = float(fx.foliage_sway)*.01f;
        c.wake[70][3] = 1.f;
    }
    if ((pk.material || pk.pom) && bound_rt_) {
        c.surface_params[0] = fx.roughness_scale * .01f;
        c.surface_params[1] = fx.metal_scale * .01f;
        c.surface_params[2] = fx.pom_depth * (fx.pom_invert ? -.01f : .01f);
        c.surface_params[3] = float(fx.pom_steps);
        std::memcpy(c.matcam, mat_cam_, sizeof(c.matcam));
        if (pk.material && rts_frame_.sun_valid) {
            // Project the current light into the material camera axes.
            const auto& light = rts_frame_.p.sun;
            const float len = std::sqrt(light[0]*light[0]+light[1]*light[1]+light[2]*light[2]);
            for (int j=0; j<3; ++j) {
                const float* axis = c.matcam[3+j];
                c.matcam[1][j] = (axis[0]*light[0]+axis[1]*light[1]+axis[2]*light[2])/std::max(len,1e-6f);
                c.sunfx2[j] = std::pow(std::clamp(rts_frame_.sun_col[j],0.0f,1.0f),2.2f);
            }
        }
        c.matcam[0][2] = 2.0f / float(bound_rt_->w);
        c.matcam[0][3] = 2.0f / float(bound_rt_->h);
    }
    if (!a.pretransformed && bound_rt_ && bound_rt_->gw == guest_w_ && bound_rt_->gh == guest_h_) world_draws_++;
    if (!hud_groups_) hud_groups_ = std::make_unique<HudGroups>();
    HudFit(a, size, stages, world_draws_ == 0, c.hud, *hud_groups_);
    bool fg_layer = false;
    if (a.pretransformed && fg_frame_ && up_swapped_ && bound_rt_ == up_swapped_ && size.w == guest_w_ &&
        size.h == guest_h_ && a.x_max - a.x_min >= 0.9f * float(size.w)) {
        bool reads_frame = false;  // the boost lens and the like: effects on the frame, not a layer over it
        for (int i = 0; i < 4; i++) reads_frame |= stages.rt[i] && !stages.info[i].shadow;
        // Wide HUD strips appearing at the handoff must not replace
        // whole rows of the HUD-less scene or clear their motion vectors.
        const bool full_height = a.y_min <= 1.0f && a.y_max >= float(size.h) - 1.0f;
        float edge_hud[4]{};
        fg_layer = !reads_frame && (full_height || CinematicBar(a, size, false, edge_hud));
    }
    if (a.pretransformed && fg_frame_ && bound_rt_ == up_swapped_ && !fg_layer) fg_hud_drawn_ = true;
    // temporal upscaling: the world's draws at the render size are jittered, the first one records the frame
    if (up_ratio_ > 0 && !a.pretransformed && bound_rt_ && bound_rt_ != up_swapped_ && !up_frame_.applied &&
        bound_rt_->gw == guest_w_ && bound_rt_->gh == guest_h_) {
        c.jitter[0] = jitter_clip_[0];
        c.jitter[1] = jitter_clip_[1];
        if (bound_ds_ && s.rs[kRsZEnable] && (!up_frame_.have || !up_frame_.vp_ok)) UpscaleRecord(s, sh);
    }
    UploadConstants(s, sh, k, stages, size, c);
    if (ext_) binds_ = {};

    if (cap_) {
        CaptureDraw(s, prim, count, k, c, stages);
        EndDrawCapture(s, a, count, c);
        CaptureShaders(s, a, sh, pk);
    }

    // texture views and samplers, viewport and scissor, blend factor and stencil reference
    SetTextureViewsAndSamplers(s, a, stages);
    SetViewportScissor(s, size.w);
    SetBlendFactorStencilRef(s);

    rendered_.meshes += a.mesh_upload_id != 0;
    rendered_.mapped += (pk.material & kMaterialOn) != 0;
    rendered_.fallback += (pk.material & kMaterialAuto) != 0;
    rendered_.relief += pk.relief != 0;
    rendered_.parallax += pk.pom != 0;
    rendered_.particles += pk.soft != 0;
    if (pk.soft) BindSoftDepth();
    if (pk.material & kMaterialOn) BindMaterialMap(*stages.mat[0]);
    if (pk.material) {
        static unsigned seen = 0;
        const unsigned kind = ((pk.material & kMaterialAuto) ? 1u : 0u) + (pk.env ? 2u : 0u) + (k.mat ? 4u : 0u);
        if (!(seen & (1u << kind))) {
            seen |= 1u << kind;
            LOGR("material lighting: %s, sun %.2f %.2f %.2f, effect output %u, reflection output %u",
                 (kind & 1) ? "diffuse fallback" : "packed map",
                 c.sunfx2[0],c.sunfx2[1],c.sunfx2[2],k.mat,k.env);
        }
    }

    // geometry, counted while the title runs a visibility test
    uint32_t query = BeginCountedDraw(s);
    if (to_layer) {
        D3D12_CPU_DESCRIPTOR_HANDLE lh = Cpu(rtv_heap_.Get(), kPropLayerRtv, rtv_inc_);
        D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), bound_rt_->view, rtv_inc_);
        D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), bound_ds_->view, dsv_inc_);
        cl_->OMSetRenderTargets(1, &lh, FALSE, &dh);
        DrawGeometry(a);
        cl_->OMSetRenderTargets(1, &rh, FALSE, &dh);
    } else if (k.env) {
        // the env reflection info beside the colour, for this draw alone
        D3D12_CPU_DESCRIPTOR_HANDLE rh[3] = {Cpu(rtv_heap_.Get(), bound_rt_->view, rtv_inc_), env_->Rtv(),
                                            Cpu(rtv_heap_.Get(), kMaterialRtv, rtv_inc_)};
        D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), bound_ds_->view, dsv_inc_);
        cl_->OMSetRenderTargets(k.mat ? 3 : 2, rh, FALSE, &dh);
        DrawGeometry(a);
        cl_->OMSetRenderTargets(1, rh, FALSE, &dh);
        env_frame_.have = true;
    } else if (k.mat || k.haze || k.grass) {
        // A material or a translucent coverage layer beside the colour, then the tall grass mask.
        D3D12_CPU_DESCRIPTOR_HANDLE rh[3] = {Cpu(rtv_heap_.Get(), bound_rt_->view, rtv_inc_)};
        UINT n = 1;
        if (k.mat || k.haze) rh[n++] = Cpu(rtv_heap_.Get(), k.haze ? kHazeRtv : kMaterialRtv, rtv_inc_);
        if (k.grass) rh[n++] = Cpu(rtv_heap_.Get(), kGrassRtv, rtv_inc_);
        D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), bound_ds_->view, dsv_inc_);
        cl_->OMSetRenderTargets(n, rh, FALSE, &dh);
        DrawGeometry(a);
        cl_->OMSetRenderTargets(1, rh, FALSE, &dh);
    } else {
        DrawGeometry(a);
    }
    EndCountedDraw(query);
    if (fg_layer) FrameGenLayer(a, size);
}

// Keep an independent source before screen layers, including when those
// layers are copied into the frame generator's normally HUD-less texture.
void D3D12Backend::SaveExitScene() {
    if (exit_saved_ == presents_ || !world_draws_) return;
    if (!cinema_.previous && (bars_left_ == PerfClock::time_point{} || PerfMs(bars_left_) > 1500)) return;
    // The original render-resolution scene survives the upscale until Present.
    // Otherwise preserve the post-processed world before the guest draws UI.
    Target* t = up_swapped_;
    if (!t && post_frame_.have) t = FindTarget(post_frame_.rt, false);
    if (!t && sky_frame_.have) t = FindTarget(sky_frame_.rt, false);
    if (!t || !t->res || t->gw != guest_w_ || t->gh != guest_h_) return;
    if (up_swapped_ && up_low_.res) {
        exit_saved_ = presents_;
        return;
    }
    if (t->fmt != kBgra || t->res->GetDesc().SampleDesc.Count != 1) return;
    if (!EnsureUpTex(exit_scene_, kBgra, t->w, t->h, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST)) return;
    const auto was = t->state;
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(exit_scene_.res.Get(), exit_scene_.state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(exit_scene_.res.Get(), t->res.Get());
    Transition(t->res.Get(), t->state, was);
    exit_saved_ = presents_;
}

void D3D12Backend::RestoreExitScene(Target* t, D3D12_CPU_DESCRIPTOR_HANDLE output, bool hudless) {
    if (!exit_guard_) return;
    const bool low = up_swapped_ && up_low_.res;
    auto* clean = exit_saved_ == presents_ ? (low ? up_low_.res.Get() : exit_scene_.res.Get()) : nullptr;
    if (clean && ((t && clean == t->res.Get()) || clean->GetDesc().SampleDesc.Count != 1)) clean = nullptr;
    const bool previous = exit_bridge_ && exit_history_.res && exit_history_frame_ == presents_ - 1 &&
                          exit_history_.w == bb_w_ && exit_history_.h == bb_h_;
    if ((!clean && !previous) || !EnsurePassPipeline(kExitHlsl,"measure",kBgra,-1) ||
        !EnsurePassPipeline(kExitHlsl,"restore",kBgra,-1)) return;
    constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (!EnsureUpTex(exit_mask_, kBgra, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, rt)) return;
    auto& state = low ? up_low_.state : exit_scene_.state;
    if (clean) Transition(clean, state, read);
    if (previous) Transition(exit_history_.res.Get(), exit_history_.state, read);
    Transition(exit_mask_.res.Get(), exit_mask_.state, rt);
    auto mh = Cpu(rtv_heap_.Get(), kExitMaskRtv, rtv_inc_);
    dev_->CreateRenderTargetView(exit_mask_.res.Get(), nullptr, mh);
    ID3D12Resource* images[3] = {t ? t->res.Get() : nullptr, clean, lut_.Get()};
    DXGI_FORMAT formats[3] = {t ? t->fmt : kBgra, low ? up_low_.fmt : kBgra, kBgra};
    float constants[8] = {float(frame_box_.left), float(frame_box_.top),
        1.0f / std::max(1u,frame_box_.right-frame_box_.left),
        1.0f / std::max(1u,frame_box_.bottom-frame_box_.top),gamma_ && t ? 1.0f : 0.0f,
        previous ? 1.0f : 0.0f, 1.0f/bb_w_, 1.0f/bb_h_};
    Pass(kExitHlsl,"measure",kBgra,mh,1,1,images,formats,constants,-1);
    Transition(exit_mask_.res.Get(), exit_mask_.state, read);
    images[0] = clean;
    images[1] = exit_mask_.res.Get();
    formats[0] = formats[1];
    formats[1] = kBgra;
    images[2] = previous ? exit_history_.res.Get() : nullptr;
    Pass(kExitHlsl,"restore",kBgra,output,bb_w_,bb_h_,images,formats,constants,-1);
    // FrameGenHudless runs first. Both outputs must consume the same history
    // before the display path updates it, without a CPU readback or a fence.
    if (hudless || !exit_bridge_) return;
    if (!clean) {
        if (previous) exit_history_frame_ = presents_;
        return;
    }
    if (!EnsurePassPipeline(kExitHlsl,"remember",kBgra,-1) ||
        !EnsureUpTex(exit_history_, kBgra, bb_w_, bb_h_, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, rt)) return;
    Transition(exit_history_.res.Get(), exit_history_.state, rt);
    auto history = Cpu(rtv_heap_.Get(), kExitHistoryRtv, rtv_inc_);
    dev_->CreateRenderTargetView(exit_history_.res.Get(), nullptr, history);
    if (!previous) {
        const float empty[4] = {};
        cl_->ClearRenderTargetView(history, empty, 0, nullptr);
    }
    images[2] = nullptr;
    Pass(kExitHlsl,"remember",kBgra,history,bb_w_,bb_h_,images,formats,constants,-1);
    exit_history_frame_ = presents_;
    cl_->OMSetRenderTargets(1, &output, FALSE, nullptr);
}

void D3D12Backend::CaptureFrameGenWorld() {
    Target* t = up_swapped_;
    if (fg_frame_ || !t || !t->res || !FrameGenWanted()) return;
    if (!EnsureUpTex(fg_world_, DXGI_FORMAT_R8G8B8A8_UNORM, t->w, t->h,
                     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST)) return;
    const auto was = t->state;
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(fg_world_.res.Get(), fg_world_.state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(fg_world_.res.Get(), t->res.Get());
    Transition(t->res.Get(), t->state, was);
    Transition(fg_world_.res.Get(), fg_world_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    fg_frame_ = true;
    fg_hud_drawn_ = false;
    binds_ = {};
}

void D3D12Backend::FrameGenLayer(const Assembled& a, GuestExtent size) {
    Target* t = up_swapped_;
    if (!t || !t->res || !fg_world_.res || fg_world_.w != t->w || fg_world_.h != t->h || !size.h) return;
    // the rows the layer covers, in the output's pixels
    const float ky = float(t->h) / float(size.h);
    const bool bar = a.y_max - a.y_min < 0.5f * float(size.h);
    const float grow = bar ? 2.0f : 0.0f;  // a cinematic bar is drawn a little further in (CinematicBar)
    UINT y0 = UINT(std::clamp(std::floor((a.y_min - grow) * ky), 0.0f, float(t->h)));
    UINT y1 = UINT(std::clamp(std::ceil((a.y_max + grow) * ky), 0.0f, float(t->h)));
    if (bar && a.y_min <= 1.0f) y0 = 0;                          // a bar at an edge: to the edge (CinematicBar)
    if (bar && a.y_max >= float(size.h) - 1.0f) y1 = t->h;
    if (y1 <= y0) return;
    if (fg_hud_drawn_) return;  // Never copy previously drawn HUD into generated scene rows.
    D3D12_RESOURCE_STATES was = t->state;
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(fg_world_.res.Get(), fg_world_.state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl{fg_world_.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{t->res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_BOX box{0, y0, 0, t->w, y1, 1};
    cl_->CopyTextureRegion(&dl, 0, y0, 0, &sl, &box);
    Transition(fg_world_.res.Get(), fg_world_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(t->res.Get(), t->state, was);
    // a bar (not a whole screen fade): its rows still in the frames between, whatever moves behind it
    if (bar && up_motion_.res && up_motion_.h) {
        const float my = float(up_motion_.h) / float(size.h);
        D3D12_RECT r{0, LONG(std::floor((a.y_min - grow) * my)), LONG(up_motion_.w),
                     LONG(std::ceil((a.y_max + grow) * my))};
        r.top = std::clamp<LONG>(r.top, 0, LONG(up_motion_.h));
        r.bottom = std::clamp<LONG>(r.bottom, 0, LONG(up_motion_.h));
        if (r.bottom > r.top) {
            D3D12_RESOURCE_STATES mwas = up_motion_.state;
            Transition(up_motion_.res.Get(), up_motion_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            const float zero[4] = {};
            cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), kRtvCount + kFrames + 4, rtv_inc_), zero, 1, &r);
            Transition(up_motion_.res.Get(), up_motion_.state, mwas);
        }
    }
    // the draw's own target bound again (the clear and copies leave the command list's targets as they were, but
    // the next draw sets what it needs)
    binds_ = {};
    fg_layers_++;
}

// the material target at the bound colour target's size, in RENDER_TARGET state, cleared at its first use a frame
bool D3D12Backend::MaterialBegin() {
    if (!bound_rt_ || !bound_ds_) return false;
    const uint32_t w = bound_rt_->w, h = bound_rt_->h;
    if (mat_tex_ && (mat_w_ != w || mat_h_ != h)) {
        if (mat_frame_ == frame_) return false;  // another size this frame: the first one's kept
        Release(std::move(mat_tex_));
        mat_tex_.Reset();
    }
    if (!mat_tex_) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(kMaterialFormat, w, h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{kMaterialFormat, {0, 0, 0, 0}};
        mat_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, mat_state_, &cv,
                                                 IID_PPV_ARGS(&mat_tex_)))) {
            mat_tex_.Reset();
            return false;
        }
        mat_w_ = w;
        mat_h_ = h;
        dev_->CreateRenderTargetView(mat_tex_.Get(), nullptr, Cpu(rtv_heap_.Get(), kMaterialRtv, rtv_inc_));
        mat_frame_ = ~0ull;
    }
    Transition(mat_tex_.Get(), mat_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (mat_frame_ != frame_) {
        const float zero[4] = {0, 0, 0, 0};
        cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), kMaterialRtv, rtv_inc_), zero, 0, nullptr);
        mat_frame_ = frame_;
    }
    return true;
}

// tall grass (gpu/grass_blades.h): its mask at the bound target's size, cleared and taken for the frame by its first
// ground cover draw. A later target of the frame's size (the world after a reflection) takes it over: the last is the
// world the blades are drawn into
bool D3D12Backend::GrassBegin(const State& s) {
    const app::Settings& st = app::Get();
    if (!st.ground_cover || !(st.grass_blades || st.moss_blades) || grass_failed_ || grass_frame_.applied || !bound_rt_ ||
        !bound_ds_ ||
        bound_rt_ == up_swapped_)
        return false;
    const uint32_t w = bound_rt_->w, h = bound_rt_->h;
    if (!w || !h || bound_ds_->w != w || bound_ds_->h != h) return false;
    bool latched = grass_frame_.have && grass_frame_.rt.data == s.rt.data && grass_frame_.zs.data == s.zs.data;
    if (grass_tex_ && (grass_w_ != w || grass_h_ != h)) {
        Release(std::move(grass_tex_));
        grass_tex_.Reset();
        if (grass_flag_) Release(std::move(grass_flag_));
        grass_flag_.Reset();
        latched = false;
    }
    if (!grass_tex_) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(grass::kMaskFormat, w, h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{grass::kMaskFormat, {0, 0, 0, 0}};
        grass_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, grass_state_, &cv,
                                                 IID_PPV_ARGS(&grass_tex_)))) {
            grass_tex_.Reset();
            grass_failed_ = true;
            LOGW("grass: the %ux%u mask could not be made: tall grass off", w, h);
            return false;
        }
        grass_w_ = w;
        grass_h_ = h;
        dev_->CreateRenderTargetView(grass_tex_.Get(), nullptr, Cpu(rtv_heap_.Get(), kGrassRtv, rtv_inc_));
    }
    if (!grass_flag_) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(kGrassFlagFormat, w, h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{kGrassFlagFormat, {0, 0, 0, 0}};
        grass_flag_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
        grass_flag_frame_ = ~0ull;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, grass_flag_state_, &cv,
                                                 IID_PPV_ARGS(&grass_flag_)))) {
            grass_flag_.Reset();
            grass_failed_ = true;
            LOGW("grass: the %ux%u blade flag could not be made: tall grass off", w, h);
            return false;
        }
        dev_->CreateRenderTargetView(grass_flag_.Get(), nullptr, Cpu(rtv_heap_.Get(), kGrassFlagRtv, rtv_inc_));
    }
    Transition(grass_tex_.Get(), grass_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!latched) {
        const float zero[4] = {0, 0, 0, 0};
        cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), kGrassRtv, rtv_inc_), zero, 0, nullptr);
        grass_frame_.have = true;
        grass_frame_.rt = s.rt;
        grass_frame_.zs = s.zs;
    }
    return true;
}

// a material map at t4: a map without alpha (BC1) reads metallic 0, not the opaque 1 its blocks give. A map saved as
// sRGB was given its linear format when it was read (texturedumper ReadPackImage)
void D3D12Backend::BindMaterialMap(const Tex& m) {
    uint32_t slot = AllocSrvSlots(1);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = m.fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping =
        m.fmt == DXGI_FORMAT_BC1_UNORM || m.fmt == DXGI_FORMAT_BC1_UNORM_SRGB
            ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0)
            : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = m.levels;
    dev_->CreateShaderResourceView(m.res.Get(), &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    cl_->SetGraphicsRootDescriptorTable(4, Gpu(srv_heap_.Get(), slot, srv_inc_));
    mat_draws_++;
    if (!mat_logged_ && mat_draws_ >= 300) {
        mat_logged_ = true;
        LOGR("material maps: %u draws lit by %zu maps in the texture pack (%u textures took one so far)", mat_draws_,
             texturedumper::MaterialMaps(), mat_maps_seen_);
    }
}

void D3D12Backend::BindSoftDepth() {
    Target* ds = const_cast<Target*>(bound_ds_);
    if (soft_frame_ != frame_) {
        soft_frame_ = frame_;
        soft_copies_ = 0;
        soft_src_ = nullptr;
    }
    bool stale = soft_src_ != ds || soft_writes_ != depth_writes_;
    if (stale && soft_copies_ < kSoftCopies && ds && ds->res) {
        if (!soft_tex_ || soft_w_ != ds->w || soft_h_ != ds->h) {
            soft_src_ = nullptr;
            if (soft_tex_) Release(std::move(soft_tex_));
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = ds->w;
            td.Height = ds->h;
            td.DepthOrArraySize = 1;
            td.MipLevels = 1;
            td.Format = kDepthTypeless;  // the depth target's own, so the copy is a plain CopyResource
            td.SampleDesc.Count = 1;
            soft_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, soft_state_, nullptr,
                                                     IID_PPV_ARGS(&soft_tex_)))) {
                soft_tex_.Reset();
                soft_w_ = soft_h_ = 0;
            } else {
                soft_w_ = ds->w;
                soft_h_ = ds->h;
            }
        }
        if (soft_tex_) {
            D3D12_RESOURCE_STATES was = ds->state;
            Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Transition(soft_tex_.Get(), soft_state_, D3D12_RESOURCE_STATE_COPY_DEST);
            cl_->CopyResource(soft_tex_.Get(), ds->res.Get());
            Transition(soft_tex_.Get(), soft_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Transition(ds->res.Get(), ds->state, was);
            soft_slot_ = AllocSrvSlots(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Texture2D.MipLevels = 1;
            dev_->CreateShaderResourceView(soft_tex_.Get(), &sv, Cpu(srv_heap_.Get(), soft_slot_, srv_inc_));
            soft_src_ = ds;
            soft_writes_ = depth_writes_;
            soft_copies_++;
        }
    }
    if (!ds || soft_src_ != ds) {
        soft_src_ = nullptr;
        // no copy of this target's depth: a null view, which reads 0 (no fade)
        soft_slot_ = AllocSrvSlots(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(nullptr, &sv, Cpu(srv_heap_.Get(), soft_slot_, srv_inc_));
    }
    cl_->SetGraphicsRootDescriptorTable(4, Gpu(srv_heap_.Get(), soft_slot_, srv_inc_));
    soft_draws_++;
    if (!soft_logged_ && soft_draws_ >= 200) {
        soft_logged_ = true;
        LOGR("soft particles: %u draws so far, depth copied %u times this frame (%ux%u); blended effects made soft %u, "
             "left as they were %u (a blend of %X / %X)",
             soft_draws_, soft_copies_, soft_w_, soft_h_, soft_kinds_[0], soft_kinds_[1], soft_other_ >> 16,
             soft_other_ & 0xFFFF);
    }
    if (soft_draws_ >= volume_next_log_) {
        volume_next_log_ = soft_draws_ < 1000 ? 1000 : soft_draws_ * 4;
        LOGR("3d particles: %u sprites replaced so far: %u smoke or fire, %u glowing gas, %u dust, %u shockwaves, "
             "%u tracers, %u lights, %u sparks, %u electric arcs, %u debris objects, %u light shafts; %u kept as drawn "
             "(decals); %u blended effects left 2D (first a blend of %X / %X; reasons %s%s%s%s)", volume_draws_,
             volume_kinds_[0], volume_kinds_[1], volume_kinds_[2], volume_kinds_[4], volume_kinds_[5],
             volume_kinds_[6], volume_kinds_[7], volume_kinds_[8], volume_kinds_[9], volume_kinds_[10],
             volume_kinds_[3], volume_skipped_,
             volume_skip_blend_ >> 16, volume_skip_blend_ & 0xFFFF, (volume_skip_why_ & 1) ? "blend " : "",
             (volume_skip_why_ & 2) ? "cloud " : "", (volume_skip_why_ & 4) ? "lightning " : "",
             (volume_skip_why_ & 8) ? "no-camera" : "");
        LOGR("3d particles: of those left 2D, %u additive or alpha blended (kept for: %s%s%s%s%s%s%s%s); the rest "
             "multiply decals, shadows and screen passes", volume_fx_kept_,
             (volume_fx_why_ & 1) ? "render target " : "", (volume_fx_why_ & 2) ? "movie " : "",
             (volume_fx_why_ & 4) ? "shore " : "", (volume_fx_why_ & 8) ? "propwash " : "",
             (volume_fx_why_ & 16) ? "foliage " : "", (volume_fx_why_ & 32) ? "propeller " : "",
             (volume_fx_why_ & 64) ? "write mask " : "", (volume_fx_why_ & 128) ? "blend op" : "");
        VolumeTexLog();
    }
}

void D3D12Backend::VolumeTexNote(const State& s, bool made, float mode, float sub, float warm, bool add,
                                 uint32_t why) {
    TextureDesc td;
    if (!s.textures[0] || !Describe(s.textures[0], td)) return;
    const Tex* tx = TexByData(td.data);
    const uint64_t key = tx && tx->pt_key ? tx->pt_key : (uint64_t(td.width) << 48 | uint64_t(td.height) << 32 | 0xFFFFFFFFull);
    if (volume_tex_.size() >= 512 && !volume_tex_.contains(key)) return;
    VolumeTexStat& v = volume_tex_[key];
    v.w = td.width, v.h = td.height;
    v.table = tx && tx->pt_kind ? 1 : 0;
    v.swap = tx && tx->swap ? 1 : 0;
    v.add = add ? 1 : 0;
    if (made) {
        v.draws++;
        v.mode = uint8_t(mode), v.sub = uint8_t(sub), v.warm = uint8_t(warm);
    } else {
        v.flat++;
        v.why |= why;
    }
}

// the sprites by texture, most drawn first: the key is the dump's (textures\dumps\...\WxH_key_format.png; a key
// of ffffffff: no particle-sized texture), its mode as ParticleVolume's (0 smoke/fire, 1 glowing gas, 2 dust,
// 3 card, 4 shockwave, 5 tracer, 6 light, 7 sparks, 8 arc, 9 objects, 10 shaft)
void D3D12Backend::VolumeTexLog() {
    std::vector<std::pair<uint64_t, VolumeTexStat>> all(volume_tex_.begin(), volume_tex_.end());
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) {
        return a.second.draws + a.second.flat > b.second.draws + b.second.flat;
    });
    LOGR("3d particles by texture (%zu textures; 3D draws / 2D draws, mode sub warm, blend, table: from the "
         "ParticleKind table or guessed, pack: a texture pack image):", all.size());
    const size_t n = std::min<size_t>(all.size(), 48);
    for (size_t i = 0; i < n; i++) {
        const auto& [key, v] = all[i];
        const uint32_t y = v.why;
        LOGR("  %ux%u_%016llx: 3D %u, 2D %u, mode %u sub %u warm %u, %s, %s%s; 2D for:%s%s%s%s%s%s%s%s%s%s%s", v.w, v.h,
             static_cast<unsigned long long>(key), v.draws, v.flat, v.mode, v.sub, v.warm,
             v.add ? "additive" : "alpha", v.table ? "table" : "guessed", v.swap ? ", pack" : "",
             (y & 1) ? " blend" : "", (y & 2) ? " cloud-puff" : "", (y & 4) ? " lightning" : "", (y & 16) ? " not-drawn(modern-sky-clouds)" : "",
             (y & 8) ? " no-camera" : "", (y & 32) ? " write-mask" : "", (y & 64) ? " propeller" : "",
             (y & 128) ? " render-target" : "", (y & 256) ? " shore" : "", (y & 512) ? " not-a-particle" : "", y ? "" : " -");
    }
}

// a guest rect scaled to the target and clamped to it
D3D12_RECT ScaledRect(const Target& t, int x0, int y0, int x1, int y1) {
    float sc = float(t.w) / t.gw, sy = float(t.h) / t.gh;
    return {std::clamp<LONG>(LONG(x0 * sc), 0, t.w), std::clamp<LONG>(LONG(y0 * sy), 0, t.h),
            std::clamp<LONG>(LONG(x1 * sc), 0, t.w), std::clamp<LONG>(LONG(y1 * sy), 0, t.h)};
}

// rs: the rects buffer, reused across targets
void D3D12Backend::ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<D3D12_RECT>& rs) {
    depth_writes_++;
    rs.clear();
    if (c.count && c.rects) {
        for (uint32_t i = 0; i < c.count; i++) {
            int32_t r[4];
            std::memcpy(r, c.rects + size_t(i) * sizeof(r), sizeof(r));
            rs.push_back(ScaledRect(t, r[0], r[1], r[2], r[3]));
        }
    } else {
        const auto& v = s.viewport;
        rs.push_back(ScaledRect(t, int(v.x), int(v.y), int(v.x + v.w), int(v.y + v.h)));
    }
    if (t.depth) {
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        D3D12_CLEAR_FLAGS cf = D3D12_CLEAR_FLAGS(((c.flags & kClearZ) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                                                 ((c.flags & kClearStencil) ? D3D12_CLEAR_FLAG_STENCIL : 0));
        float reversed = 1 - std::clamp(c.z, 0.0f, 1.0f);
        cl_->ClearDepthStencilView(Cpu(dsv_heap_.Get(), t.view, dsv_inc_), cf, reversed, UINT8(c.stencil),
                                   UINT(rs.size()), rs.data());
    } else {
        // pixels the CPU wrote before this clear go in first, a later upload would paint over the clear
        if (LatchCpuWrite(t)) UploadTarget(t, s.rt);
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        float col[4];
        Color(c.color, col);
        for (int i = 0; t.range != 1 && i < 3; i++) col[i] /= t.range;
        // D3DCLEAR_TARGET_R/G/B/A are bits 4 to 7, D3D12's write mask has the same order
        uint8_t mask = uint8_t((c.flags & kClearTarget) >> 4);
        if (mask == D3D12_COLOR_WRITE_ENABLE_ALL) {
            cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), col, UINT(rs.size()), rs.data());
        } else {
            ClearChannels(t, col, mask, rs);
        }
    }
    t.drawn = true;
}

// ClearChannels' pipeline for the target format and channel mask, kept in blit_psos_; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsureClearPipeline(DXGI_FORMAT rtv, uint8_t mask) {
    uint64_t seed = uint64_t(rtv) << 8 | mask;
    auto& pso = blit_psos_[Hash(kClearHlsl, std::strlen(kClearHlsl), seed)];
    if (pso) return pso.Get();
    ID3DBlob *vs, *ps;
    CompileVsPs(kClearHlsl, "psmain", vs, ps);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv);
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = mask;
    if (FAILED(CreatePipelineCached(dev_.Get(), d, &pso))) return nullptr;
    return pso.Get();
}

// a clear of some colour channels: drawn over each rect writing only those
void D3D12Backend::ClearChannels(Target& t, const float col[4], uint8_t mask, const std::vector<D3D12_RECT>& rs) {
    ID3D12PipelineState* pso = EnsureClearPipeline(t.fmt, mask);
    if (!pso) {
        LOG_FIRST(4, "d3d12: channel clear pipeline failed, mask %X", mask);
        return;
    }
    SetBlitTarget(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), t.w, t.h);
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, col, 4 * sizeof(float));
    uint32_t slot = AllocSrvSlots(1);
    for (const D3D12_RECT& r : rs) {
        cl_->RSSetScissorRects(1, &r);
        binds_ = {};
        DrawFullScreen(pso, cb.gpu, slot);
    }
}

void D3D12Backend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                         uint32_t stencil) {
    PerfScope perf_clear{g_perf.clear};
    if (cap_) {
        CapStep(s.rt);
        fprintf(cap_, "%04u clear rt %08X ds %08X flags %X color %08X z %.3f\n", cap_i_++, s.rt.data, s.zs.data, flags,
                color, z);
    }
    Target* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    Target* ds = (flags & (kClearZ | kClearStencil)) ? EnsureTarget(s.zs, true) : nullptr;
    if (census_)
        for (Target* t : {rt, ds})
            if (t) census_->clears[uint64_t(t->gw) << 32 | t->gh]++;
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(rt ? s.rt : s.zs, gw, gh);
    std::vector<D3D12_RECT> rs;
    ClearArgs c{.count = count, .rects = rects, .flags = flags, .color = color, .z = z, .stencil = stencil};
    for (Target* t : {rt, ds}) {
        if (t) ClearTarget(*t, s, c, rs);
    }
}

// CopyRects' guest lists: src_rects RECTs, dst_points POINTs, all int32
constexpr uint32_t kGuestRectBytes = 16;
constexpr uint32_t kRectLeft = 0;
constexpr uint32_t kRectTop = 4;
constexpr uint32_t kRectRight = 8;
constexpr uint32_t kRectBottom = 12;
constexpr uint32_t kGuestPointBytes = 8;
constexpr uint32_t kPointX = 0;
constexpr uint32_t kPointY = 4;

struct GuestRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

struct GuestPoint {
    int32_t x;
    int32_t y;
};

GuestRect ReadGuestRect(uint32_t rects, uint32_t i) {
    uint32_t r = rects + i * kGuestRectBytes;
    GuestRect g;
    g.left = int32_t(kernel::R32(r + kRectLeft));
    g.top = int32_t(kernel::R32(r + kRectTop));
    g.right = int32_t(kernel::R32(r + kRectRight));
    g.bottom = int32_t(kernel::R32(r + kRectBottom));
    return g;
}

GuestPoint ReadGuestPoint(uint32_t points, uint32_t i) {
    uint32_t p = points + i * kGuestPointBytes;
    GuestPoint g;
    g.x = int32_t(kernel::R32(p + kPointX));
    g.y = int32_t(kernel::R32(p + kPointY));
    return g;
}

// a drawn copy's rect in guest pixels: the source corners and where it lands
struct DrawnRect {
    float x0 = 0;
    float y0 = 0;
    float x1 = 0;
    float y1 = 0;
    float dx = 0;
    float dy = 0;
};

// without dst_points the rect lands where it is
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i) {
    GuestRect g = ReadGuestRect(src_rects, i);
    DrawnRect r;
    r.x0 = float(g.left);
    r.y0 = float(g.top);
    r.x1 = float(g.right);
    r.y1 = float(g.bottom);
    r.dx = r.x0;
    r.dy = r.y0;
    if (dst_points) {
        GuestPoint p = ReadGuestPoint(dst_points, i);
        r.dx = float(p.x);
        r.dy = float(p.y);
    }
    return r;
}

// a guest coordinate read as unsigned, times the host scale
UINT ScaleUnsigned(int32_t v, float sc) { return UINT(uint32_t(v) * sc); }

// a drawn copy's taps round down a ratio a hair over a whole number
constexpr float kTapsSlack = 1e-3f;

// one Blit per rect: for formats that differ
void D3D12Backend::CopyByDraw(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state,
                              Target& dst_t, const CopyList& l) {
    Transition(src_res, src_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dst_t.res.Get(), dst_t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), dst_t.view, rtv_inc_);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    float gw = src_t.gw * l.kx, gh = src_t.gh * l.ky;  // the source in the guest pixels the rects use
    float src_scale = float(src_t.w) / gw, src_scale_y = float(src_t.h) / gh;
    float dst_scale = float(dst_t.w) / dst_t.gw, dst_scale_y = float(dst_t.h) / dst_t.gh;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        float whole_w = std::min(gw, float(dst_t.gw));
        float whole_h = std::min(gh, float(dst_t.gh));
        DrawnRect r{.x0 = 0, .y0 = 0, .x1 = whole_w, .y1 = whole_h};
        if (listed) r = ReadDrawnRect(l.src_rects, l.dst_points, i);
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        D3D12_VIEWPORT vp{r.dx * dst_scale, r.dy * dst_scale_y, (r.x1 - r.x0) * dst_scale,
                          (r.y1 - r.y0) * dst_scale_y, 0, 1};
        LONG right = std::min(LONG(vp.TopLeftX + vp.Width), LONG(dst_t.w));
        LONG bottom = std::min(LONG(vp.TopLeftY + vp.Height), LONG(dst_t.h));
        D3D12_RECT scissor{LONG(vp.TopLeftX), LONG(vp.TopLeftY), right, bottom};
        if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) continue;
        cl_->RSSetViewports(1, &vp);
        cl_->RSSetScissorRects(1, &scissor);
        binds_ = {};
        float uv[4] = {r.x0 / gw, r.y0 / gh, (r.x1 - r.x0) / gw, (r.y1 - r.y0) / gh};
        uint32_t taps = uint32_t(
            std::ceil(std::max({src_scale / dst_scale, src_scale_y / dst_scale_y, 1.0f}) - kTapsSlack));
        float mul = 1 / dst_t.range;
        BlitOptions o{.alpha = true, .taps = taps, .mul = mul, .rtv = dst_t.fmt};
        Blit(src_res, src_t.fmt, uv, o);
    }
    dst_t.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

// one CopyTextureRegion per rect, clamped to both targets
void D3D12Backend::CopyByRegion(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state,
                                Target& dst_t, const CopyList& l) {
    Transition(src_res, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(dst_t.res.Get(), dst_t.state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl{dst_t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{src_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    float dst_scale = float(dst_t.w) / dst_t.gw, dst_scale_y = float(dst_t.h) / dst_t.gh;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        D3D12_BOX b{0, 0, 0, std::min(src_t.w, dst_t.w), std::min(src_t.h, dst_t.h), 1};
        uint32_t dx = 0;
        uint32_t dy = 0;
        if (listed) {
            GuestRect r = ReadGuestRect(l.src_rects, i);
            b.left = ScaleUnsigned(r.left, dst_scale);
            b.top = ScaleUnsigned(r.top, dst_scale_y);
            b.right = std::min(ScaleUnsigned(r.right, dst_scale), src_t.w);
            b.bottom = std::min(ScaleUnsigned(r.bottom, dst_scale_y), src_t.h);
            dx = b.left;
            dy = b.top;
            if (l.dst_points) {
                GuestPoint p = ReadGuestPoint(l.dst_points, i);
                dx = ScaleUnsigned(p.x, dst_scale);
                dy = ScaleUnsigned(p.y, dst_scale_y);
            }
        }
        if (b.right <= b.left || b.bottom <= b.top || dx >= dst_t.w || dy >= dst_t.h) continue;
        b.right = std::min<UINT>(b.right, b.left + dst_t.w - dx);
        b.bottom = std::min<UINT>(b.bottom, b.top + dst_t.h - dy);
        cl_->CopyTextureRegion(&dl, dx, dy, 0, &sl, &b);
    }
    dst_t.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

void D3D12Backend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects,
                        uint32_t dst_points, float src_kx, float src_ky) {
    PerfScope perf_copy{g_perf.copy};
    Target* src_t = FindTarget(src, false);
    if (cap_) {
        const char* from = "memory";
        if (src_t) from = src_t->drawn ? "target" : "idle target";
        fprintf(cap_, "%04u copy %08X %s to %08X\n", cap_i_++, src.data, from, dst.data);
    }
    // pixels the CPU made: the copy happens in memory, textures and targets pick it up from there
    if (!src_t || !src_t->drawn) {
        if (!CopySurfaceMemory(src, dst, count, src_rects, dst_points)) {
            LOG_FIRST(8, "d3d12: CopyRects %08X to %08X skipped", src.data, dst.data);
        } else if (Target* dst_t = FindTarget(dst, false)) {
            UploadTarget(*dst_t, dst);
        }
        return;
    }
    Resolve(*src_t);
    Target* dst_t = EnsureTarget(dst, false);
    if (!dst_t || src_t == dst_t) return;
    CopyList l{.count = count, .src_rects = src_rects, .dst_points = dst_points, .kx = src_kx, .ky = src_ky};
    if (src_t->fmt != dst_t->fmt || src_kx != 1 || src_ky != 1) {
        // formats or scales differ: drawn across
        CopyByDraw(*src_t, src_t->res.Get(), src_t->state, *dst_t, l);
        return;
    }
    CopyByRegion(*src_t, src_t->res.Get(), src_t->state, *dst_t, l);
    if (cap_) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_copy_%08X", cap_i_, dst_t->data);
        CapSave(*dst_t, name);
    }
}

void D3D12Backend::ResizeSwap() {
    HWND hwnd = static_cast<HWND>(app::Window());
    RECT rc{};
    GetClientRect(hwnd, &rc);
    uint32_t w = std::max<LONG>(rc.right - rc.left, 1);
    uint32_t h = std::max<LONG>(rc.bottom - rc.top, 1);
    const std::string mode = app::Get().hdr;
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    const bool changed = mode != hdr_mode_ || monitor != hdr_monitor_;
    if (changed || presents_ % kHdrCheck == 0 || presents_ < 2) {
        const bool was_wanted = hdr_wanted_;
        hdr_mode_ = mode;
        hdr_monitor_ = monitor;
        hdr_wanted_ = mode != "off" && WantHdr();
        if (changed || was_wanted != hdr_wanted_) {
            hdr_failed_ = false;
            hdr_retry_after_ = 0;
        }
    }
    hdr_changed_ = false;
    bool want = hdr_wanted_ && (!hdr_failed_ || presents_ >= hdr_retry_after_);
    const bool size_changed = w != bb_w_ || h != bb_h_;
    auto failed = [&] {
        hdr_failed_ = true;
        hdr_retry_after_ = presents_ + 600;
    };
    // Prepare both intermediates and the shader BEFORE switching to a 10-bit backbuffer.
    // Keep old resources if the resize fails; never draw an 8-bit PSO into a 10-bit RTV.
    Post scene, ui;
    if (want && (!hdr_ || size_changed || !hdr_color_valid_)) {
        scene = sdr_;
        ui = hdr_ui_;
        if (!EnsurePassPipeline(kHdrHlsl, "psmain", kHdrFormat, -1) ||
            !MakeHdrTarget(scene, w, h) || !MakeHdrTarget(ui, w, h)) {
            LOGE("d3d12: HDR shader or intermediate allocation failed; using SDR");
            failed();
            want = false;
        }
    }
    if (want != hdr_ || size_changed || !hdr_color_valid_) {
        if (fg_) fg_->BeforeResize();
        fg_on_ = false;
        SetGenerated(0);
        Flush();
        for (auto& f : frames_) if (f.fence) WaitFence(f.fence);
        for (auto& b : bb_) b.Reset();
        const bool old_hdr = hdr_;
        const bool old_valid = hdr_color_valid_;
        const UINT flags = (tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0) |
                           (latency_wait_ ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0);
        auto resize = [&](bool on) {
            return swap_->ResizeBuffers(kFrames, w, h, on ? kHdrFormat : kBgra, flags);
        };
        HRESULT hr = resize(want);
        if (FAILED(hr)) {
            LOGE("d3d12: ResizeBuffers (%s) failed (hr %08lX); retaining previous buffers", want ? "HDR10" : "SDR", hr);
            if (want && (!old_hdr || !old_valid)) failed();
            hdr_ = old_hdr;
            hdr_color_valid_ = old_valid;
        } else {
            bb_w_ = w;
            bb_h_ = h;
            hdr_ = want;
            hdr_color_valid_ = SetOutputColorSpace(want);
            if (!hdr_color_valid_ && want) {
                // HDR support belongs to the NEW format. Roll back only after testing it.
                failed();
                LOGW("d3d12: HDR10 color space unavailable; restoring SDR");
                hr = resize(false);
                if (SUCCEEDED(hr)) {
                    hdr_ = false;
                    hdr_color_valid_ = SetOutputColorSpace(false);
                } else {
                    LOGE("d3d12: SDR fallback ResizeBuffers failed (hr %08lX)", hr);
                }
            }
            if (hdr_ && hdr_color_valid_) {
                hdr_failed_ = false;
                hdr_retry_after_ = 0;
                sdr_ = std::move(scene);
                hdr_ui_ = std::move(ui);
                dev_->CreateRenderTargetView(sdr_.res.Get(), nullptr, Cpu(rtv_heap_.Get(), kRtvCount + kFrames + 2, rtv_inc_));
                dev_->CreateRenderTargetView(hdr_ui_.res.Get(), nullptr, Cpu(rtv_heap_.Get(), kHdrUiRtv, rtv_inc_));
            } else if (!hdr_) {
                sdr_ = {};
                hdr_ui_ = {};
            }
            hdr_metadata_dirty_ = true;
            hdr_changed_ = true;
            LOGR("d3d12: %s output%s", hdr_ ? "HDR10 (PQ, Rec. 2020)" : "SDR", hdr_color_valid_ ? "" : " (color space failed)");
        }
        CreateBackBufferViews();
    }
    UpdateHdrCalibration();
    hdr_fg_reset_pending_ |= hdr_changed_;
}

void D3D12Backend::FinishCapture(const Surface& front) {
    CapStep(Surface{});
    if (Target* f = FindTarget(front, false)) CapSave(*f, "final");
    for (auto& t : cap_tex_) {
        char name[32];
        snprintf(name, sizeof(name), "tex_%08X", t.data);
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        CapSave({.res = t.res.Get(), .state = &st, .fmt = t.fmt, .w = t.w, .h = t.h}, name);
    }
    fclose(cap_);
    cap_ = nullptr;
    cap_tex_.clear();
    LOGI("d3d12: frame captured to %s", cap_dir_.string().c_str());
}

void D3D12Backend::StartCapture() {
    SYSTEMTIME tm;
    GetLocalTime(&tm);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%02u%02u%02u", tm.wHour, tm.wMinute, tm.wSecond);
    std::error_code ec;
    cap_dir_ = std::filesystem::weakly_canonical(app::ExeDir() / diag::CaptureDir() / stamp, ec);
    std::filesystem::create_directories(cap_dir_, ec);
    cap_ = _wfopen((cap_dir_ / "frame.txt").c_str(), L"w");
    cap_i_ = cap_rt_ = 0;
    cap_seen_.clear();
    cap_sh_.clear();
}

// ramp_ holds the red, green and blue ramps, 256 entries each
constexpr int kRampRed = 0;
constexpr int kRampGreen = 256;
constexpr int kRampBlue = 512;

void D3D12Backend::UploadGammaRamp() {
    constexpr uint32_t kRampBytes = 256 * 4;  // one BGRA texel per ramp entry
    ramp_dirty_ = false;
    Alloc a = Upload(kRampBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    bool identity = true;
    for (int i = 0; i < 256; i++) {
        uint8_t* p = a.cpu + i * 4;
        p[0] = ramp_[kRampBlue + i];
        p[1] = ramp_[kRampGreen + i];
        p[2] = ramp_[kRampRed + i];
        p[3] = 255;
        identity &= ramp_[kRampRed + i] == i && ramp_[kRampGreen + i] == i && ramp_[kRampBlue + i] == i;
    }
    gamma_ = !identity;
    Transition(lut_.Get(), lut_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl{lut_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    sl.PlacedFootprint.Offset = a.off;
    sl.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, 256, 1, 1, kRampBytes};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
}

ID3D12Resource* D3D12Backend::PostTarget(int i, uint32_t w, uint32_t h) {
    Post& p = post_[i];
    if (!p.res || p.w != w || p.h != h) {
        if (p.res) CurrentFrame().garbage.push_back(p.res);
        p.res = nullptr;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(kBgra, w, h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = kBgra;
        p.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, p.state, &cv, IID_PPV_ARGS(&p.res)))) {
            p.res = nullptr;
            p.w = p.h = 0;
            return nullptr;
        }
        p.w = w;
        p.h = h;
        dev_->CreateRenderTargetView(p.res.Get(), nullptr, Cpu(rtv_heap_.Get(), kRtvCount + kFrames + i, rtv_inc_));
    }
    return p.res.Get();
}

void D3D12Backend::FsrPass(const char* entry, ID3D12Resource* src, DXGI_FORMAT fmt, const float c[20]) {
    ID3D12PipelineState* pso = EnsurePassPipeline(kFsrHlsl, entry, kBgra, -1);
    if (!pso) return;
    uint32_t slot = AllocSrvSlots(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(src, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    sv.Format = kBgra;
    dev_->CreateShaderResourceView(lut_.Get(), &sv, Cpu(srv_heap_.Get(), slot + 1, srv_inc_));
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, c, 20 * sizeof(float));
    DrawFullScreen(pso, cb.gpu, slot);
}

void D3D12Backend::BlitFrame(Target& t, D3D12_CPU_DESCRIPTOR_HANDLE bb) {
    // the window's own shape (app::PresentAspect; 4:3 with original_aspect), so the frame fills it
    float aspect = app::PresentAspect();
    float w = float(bb_w_);
    float h = float(bb_h_);
    float vw = std::min(w, h * aspect);
    float vh = vw / aspect;
    float uv[4] = {0, 0, 1, 1};
    D3D12_RECT scissor{0, 0, LONG(bb_w_), LONG(bb_h_)};
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_RESOURCE_DESC sd = t.res->GetDesc();
    const app::Settings& s = app::Get();
    // a frame rendered above the output's size (render_percent over 100) is averaged down over a box of its texels
    // per pixel, which is what makes it supersampling; one bilinear tap would skip most of them
    uint32_t taps = uint32_t(std::clamp(std::lround(float(sd.Height) / vh), 1l, 4l));
    // upscaling is the temporal upscaler's (DLSS, FSR 4, XeSS: gpu/upscaler.h), on the 3D world; a frame still
    // smaller than the output here is stretched by the blit. Sharpening is AMD's RCAS on the frame at the output's size
    uint32_t ow = uint32_t(std::max(std::lround(vw), 1l)), oh = uint32_t(std::max(std::lround(vh), 1l));
    // FSR sharpened the frame itself (upscaler_sharpness, its RCAS): the pass is for the others and no upscaler
    const uint32_t sharpening = up_ && up_used_ && up_->Kind() == UpscalerKind::Fsr ? 0 : s.upscaler_sharpness;
    bool rcas = sharpening > 0;
    // a pass whose shader or pipeline can't be made falls back to the plain blit, never an undrawn target
    if (rcas && !EnsurePassPipeline(kFsrHlsl, "rcas", kBgra, -1)) rcas = false;
    ID3D12Resource* out = rcas ? PostTarget(0, ow, oh) : nullptr;
    if (!out) {
        D3D12_VIEWPORT vp{(w - vw) / 2, (h - vh) / 2, vw, vh, 0, 1};
        cl_->RSSetViewports(1, &vp);
        cl_->RSSetScissorRects(1, &scissor);
        binds_ = {};
        Blit(t.res.Get(), t.fmt, uv, {.gamma = gamma_, .taps = taps});
        frame_box_ = {UINT(std::lround(vp.TopLeftX)), UINT(std::lround(vp.TopLeftY)), 0,
                      UINT(std::lround(vp.TopLeftX + vw)), UINT(std::lround(vp.TopLeftY + vh)), 1};
        return;
    }
    auto ready = [&](int i) {  // post_[i] drawn, to read
        Transition(post_[i].res.Get(), post_[i].state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    };
    auto draw_to = [&](int i) {
        Transition(post_[i].res.Get(), post_[i].state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        SetBlitTarget(Cpu(rtv_heap_.Get(), kRtvCount + kFrames + i, rtv_inc_), post_[i].w, post_[i].h);
    };
    draw_to(0);
    Blit(t.res.Get(), t.fmt, uv, {.taps = taps});
    ready(0);
    // to the screen, the frame's rectangle on whole pixels so the output's pixels meet the backbuffer's
    float x0 = std::floor((w - float(ow)) / 2), y0 = std::floor((h - float(oh)) / 2);
    cl_->OMSetRenderTargets(1, &bb, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    D3D12_VIEWPORT vp{x0, y0, float(ow), float(oh), 0, 1};
    frame_box_ = {UINT(x0), UINT(y0), 0, UINT(x0) + ow, UINT(y0) + oh, 1};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &scissor);
    binds_ = {};
    if (rcas) {
        // 0 to 100% is 2 to 0 stops below the strongest
        float stops = 2.0f * (1.0f - float(std::min(sharpening, 100u)) / 100.0f);
        float c[20] = {std::exp2(-stops), 0, x0, y0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, gamma_ ? 1.0f : 0.0f, 0, 0, 0};
        FsrPass("rcas", out, kBgra, c);
    } else {
        Blit(out, kBgra, uv, {.gamma = gamma_});
    }
}

void D3D12Backend::RenderUi() {
    std::lock_guard lock(app::UiLock());
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    if (app::kGame.ui) app::kGame.ui(fps_);
    if (app::Get().subtitles && !g_clean_view) {
        if (!subs_ready_ && subs_tries_ < 20 && presents_ % 60 == 0) SubtitlesSetup();
        if (subs_ready_) {
            Subtitles::View v;

            v.frame[0] = float(frame_box_.left);
            v.frame[1] = float(frame_box_.top);
            v.frame[2] = float(frame_box_.right - frame_box_.left);
            v.frame[3] = float(frame_box_.bottom - frame_box_.top);
            if (v.frame[2] <= 0 || v.frame[3] <= 0) {
                v.frame[0] = v.frame[1] = 0;
                v.frame[2] = float(bb_w_);
                v.frame[3] = float(bb_h_);
            }
            float inv[16];
            v.camera = WorldCamera(v.vp, inv, v.eye);
            if (UINT dpi = GetDpiForWindow(static_cast<HWND>(app::Window()))) v.dpi = float(dpi);
            v.now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            // a new text size: the atlas drawn again at it, at most twice a second (resizing a window)
            if (presents_ - subs_rescaled_ >= 30 && subs_.Rescale(v)) {
                subs_rescaled_ = presents_;
                SubtitlesUpload();
            }
            v.texture = subs_ready_ ? reinterpret_cast<void*>(Gpu(ui_heap_.Get(), subs_slot_, srv_inc_).ptr) : nullptr;
            subs_.Draw(ImGui::GetBackgroundDrawList(), v);
        }
    }
    ImGui::Render();
    ID3D12DescriptorHeap* uh[] = {ui_heap_.Get()};
    cl_->SetDescriptorHeaps(1, uh);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cl_.Get());
}

void D3D12Backend::DrawFrame(Target* t, uint32_t bi) {
    fg_hudless_ = nullptr;
    if (hdr_color_valid_ && !hdr_changed_ && t && fg_frame_ && t == up_swapped_) FrameGenHudless(*t);
    D3D12_RESOURCE_STATES bs = D3D12_RESOURCE_STATE_PRESENT;
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE bh = Cpu(rtv_heap_.Get(), kRtvCount + bi, rtv_inc_);
    // An exceptional failed HDR rollback must not submit an incompatible render pipeline.
    if (!hdr_color_valid_) {
        const float black[4] = {0, 0, 0, 1};
        cl_->ClearRenderTargetView(bh, black, 0, nullptr);
        Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_PRESENT);
        fg_hudless_ = nullptr;
        return;
    }
    ID3D12Resource* target = bb_[bi].Get();
    D3D12_RESOURCE_STATES* ts = &bs;
    D3D12_CPU_DESCRIPTOR_HANDLE rh = bh;
    if (hdr_) {
        target = sdr_.res.Get();
        ts = &sdr_.state;
        rh = Cpu(rtv_heap_.Get(), kRtvCount + kFrames + 2, rtv_inc_);
        Transition(target, *ts, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    float black[4] = {0, 0, 0, 1};
    cl_->ClearRenderTargetView(rh, black, 0, nullptr);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    if (t) BlitFrame(*t, rh);
    RestoreExitScene(t, rh, false);
    const bool shot = t && g_screenshot.exchange(false);
    if (shot) {
        CopyScreenshot(target, *ts);  // SDR, as the game made it
        cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    }
    if (hdr_) {
        const auto uh = Cpu(rtv_heap_.Get(), kHdrUiRtv, rtv_inc_);
        Transition(hdr_ui_.res.Get(), hdr_ui_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float transparent[4] = {};
        cl_->ClearRenderTargetView(uh, transparent, 0, nullptr);
        cl_->OMSetRenderTargets(1, &uh, FALSE, nullptr);
        RenderUi();
        Begin(); // ImGui left its own heap and root signature bound
        Transition(target, *ts, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(hdr_ui_.res.Get(), hdr_ui_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (shot && shot_) CopyHdrScreenshot(target);  // as the screen shows it, without the overlays
        const auto p = hdr_calibration_.Constants(true);
        ID3D12Resource* src[3] = {target, hdr_ui_.res.Get(), nullptr};
        const DXGI_FORMAT fmt[3] = {kBgra, kBgra, kBgra};
        Pass(kHdrHlsl, "psmain", kHdrFormat, bh, bb_w_, bb_h_, src, fmt, p.data(), -1);
    } else {
        RenderUi();
    }
    if (fg_loading_) {
        // Use the exact loading picture in the swap chain's colour space.
        // The reset prevents interpolation with a preceding menu or movie.
        UpTex& copy = hdr_ ? fg_hdr_ : fg_sdr_;
        Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(copy.res.Get(), copy.state, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyResource(copy.res.Get(), bb_[bi].Get());
        Transition(copy.res.Get(), copy.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        fg_hudless_ = copy.res.Get();
    }
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_PRESENT);
}

// the frame without its HUD, as DrawFrame draws the frame: stretched to the backbuffer's size and, in HDR, to PQ
void D3D12Backend::FrameGenHudless(Target& t) {
    if (!EnsureUpTex(fg_sdr_, kBgra, bb_w_, bb_h_, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_RENDER_TARGET))
        return;
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), kRtvCount + kFrames + 5, rtv_inc_);
    dev_->CreateRenderTargetView(fg_sdr_.res.Get(), nullptr, rh);
    Transition(fg_sdr_.res.Get(), fg_sdr_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    float black[4] = {0, 0, 0, 1};
    cl_->ClearRenderTargetView(rh, black, 0, nullptr);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    Target world;
    world.res = fg_world_.res;
    world.w = world.gw = fg_world_.w;
    world.h = world.gh = fg_world_.h;
    world.state = fg_world_.state;
    world.fmt = t.fmt;
    BlitFrame(world, rh);
    RestoreExitScene(&world, rh, true);
    fg_world_.state = world.state;
    // read by the frame generator's compute and pixel passes
    constexpr D3D12_RESOURCE_STATES kRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Transition(fg_sdr_.res.Get(), fg_sdr_.state, kRead);
    fg_hudless_ = fg_sdr_.res.Get();
    if (!hdr_) return;
    if (!EnsureUpTex(fg_hdr_, kHdrFormat, bb_w_, bb_h_, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_RENDER_TARGET)) {
        fg_hudless_ = nullptr;
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE hh = Cpu(rtv_heap_.Get(), kRtvCount + kFrames + 6, rtv_inc_);
    dev_->CreateRenderTargetView(fg_hdr_.res.Get(), nullptr, hh);
    Transition(fg_hdr_.res.Get(), fg_hdr_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto p = hdr_calibration_.Constants();
    ID3D12Resource* src[3] = {fg_sdr_.res.Get(), nullptr, nullptr};
    const DXGI_FORMAT fmt[3] = {kBgra, kBgra, kBgra};
    Pass(kHdrHlsl, "psmain", kHdrFormat, hh, bb_w_, bb_h_, src, fmt, p.data(), -1);
    Transition(fg_hdr_.res.Get(), fg_hdr_.state, kRead);
    fg_hudless_ = fg_hdr_.res.Get();
}

// before the frame's commands are submitted: DLSS-G on with this frame's inputs, or off for a frame without a world
void D3D12Backend::FrameGenPresent() {
    if (!fg_) return;
    const app::Settings& st = app::Get();
    if (st.frame_generation != "off" && st.upscaler == "off" && !fg_note_) {
        fg_note_ = true;
        LOGW("frame generation: needs an upscaler (upscaler = \"auto\", quality \"native\" for none)");
    }
    auto count = [&](bool on) {
        (on ? fg_stats_.on : fg_stats_.off)++;
        if (on != fg_stats_.last) fg_stats_.switches++;
        fg_stats_.last = on;
    };
    // every 5 s: rendered frames, frame generation on or off, and the game's clock against real time
    auto report = [&] {
        auto now = std::chrono::steady_clock::now();
        double secs = std::chrono::duration<double>(now - fg_stats_.since).count();
        double game = g_game_clock ? g_game_clock() : 0.0;
        if (secs < 5.0) return;
        uint32_t shown = 0;
        int status = 0;
        if (fg_on_) fg_->Status(shown, status);
        uint32_t n = fg_stats_.on + fg_stats_.off;
        double rate = fg_stats_.game0 > 0 && game > fg_stats_.game0 ? (game - fg_stats_.game0) / secs * 100.0 : -1.0;
        LOGR("%s: last %.1f s: %u frames rendered (%.0f fps): on %u, off %u (no HUD-less picture %u, no depth or "
             "motion %u, refused %u), screen layers kept in its picture %u, switched %u times; %u frames shown at the last present, status %d; game clock "
             "%s%.0f%% of real time",
             fg_->Name(), secs, n, double(n) / secs, fg_stats_.on, fg_stats_.off, fg_stats_.no_hudless,
             fg_stats_.no_inputs, fg_stats_.refused, fg_stats_.layers, fg_stats_.switches, shown, status, rate < 0 ? "unknown " : "",
             rate < 0 ? 0.0 : rate);
        bool last = fg_stats_.last;
        fg_stats_ = {};
        fg_stats_.last = last;
        fg_stats_.since = now;
        fg_stats_.game0 = game;
    };
    // the old process while the new one takes over (kernel::Relaunch): frame generation off, so DLSS-G is not
    // presenting when the process ends
    if (kernel::g_relaunching.load()) {
        if (fg_on_) LOGR("%s: off for the handover to the next process", fg_->Name());
        fg_on_ = fg_->Frame(nullptr);
        SetGenerated(0);
        return;
    }
    fg_stats_.layers += fg_layers_;
    fg_layers_ = 0;
    if (!fg_hudless_ || (!fg_loading_ && !FrameGenWanted()) || !up_depth_.res || !up_motion_.res) {
        if (FrameGenWanted()) (fg_hudless_ ? fg_stats_.no_inputs : fg_stats_.no_hudless)++;
        fg_on_ = fg_->Frame(nullptr);
        SetGenerated(0);
        if (FrameGenWanted()) {
            count(false);
            report();
        }
        return;
    }
    FrameGenInputs in{};
    in.cl = cl_.Get();
    in.frame = uint32_t(presents_);
    in.depth = up_depth_.res.Get();
    in.motion = up_motion_.res.Get();
    in.render_w = up_depth_.w;
    in.render_h = up_depth_.h;
    in.hudless = fg_hudless_;
    in.bb_fmt = hdr_ ? kHdrFormat : kBgra;
    in.bb_w = bb_w_;
    in.bb_h = bb_h_;
    in.box = frame_box_;
    in.frames = fg_->Frames(st.frame_generation);
    in.cam = fg_cam_;
    in.cam.reset |= hdr_fg_reset_pending_;
    fg_on_ = fg_->Frame(&in);
    if (fg_loading_) {
        LOGR("cinematic warmup: DLSS-G loading present %s", fg_on_ ? "armed" : "declined");
        if (!fg_on_) fg_->Frame(nullptr);
        return;
    }
    if (fg_on_) hdr_fg_reset_pending_ = false;
    SetGenerated(fg_on_ ? std::max(in.frames, 1u) : 0);
    if (!fg_on_) {
        fg_->Frame(nullptr);  // never reuse the previous frame's inputs after a refused update
        fg_stats_.refused++;
    }
    count(fg_on_);
    report();
}

// Detect the window's actual output, independent of the current swap chain format.
bool D3D12Backend::WantHdr() {
    display_peak_ = 0.0f; // never inherit the previous monitor's peak
    if (!factory_->IsCurrent()) {
        ComPtr<IDXGIFactory4> f;
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)))) factory_ = f;
    }
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(app::Window()), MONITOR_DEFAULTTONEAREST);
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> ad;
        if (FAILED(factory_->EnumAdapters1(a, &ad))) break;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> out;
            if (FAILED(ad->EnumOutputs(o, &out))) break;
            ComPtr<IDXGIOutput6> o6;
            DXGI_OUTPUT_DESC1 d{};
            if (FAILED(out.As(&o6)) || FAILED(o6->GetDesc1(&d)) || d.Monitor != mon) continue;
            if (std::isfinite(d.MaxLuminance) && d.MaxLuminance >= 80.0f) display_peak_ = d.MaxLuminance;
            return d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        }
    }
    return false;
}

bool D3D12Backend::MakeHdrTarget(Post& target, uint32_t w, uint32_t h) {
    if (target.res && target.w == w && target.h == h) return true;
    Post fresh;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(kBgra, w, h);
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = kBgra;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, fresh.state, &cv,
                                             IID_PPV_ARGS(&fresh.res)))) return false;
    fresh.w = w;
    fresh.h = h;
    target = std::move(fresh);
    return true;
}

bool D3D12Backend::SetOutputColorSpace(bool on) {
    const auto space = on ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (on) {
        UINT support = 0;
        if (FAILED(swap_->CheckColorSpaceSupport(space, &support)) ||
            !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) return false;
    }
    const HRESULT hr = swap_->SetColorSpace1(space);
    if (FAILED(hr)) LOGE("d3d12: SetColorSpace1 failed (hr %08lX)", hr);
    return SUCCEEDED(hr);
}

void D3D12Backend::UpdateHdrCalibration() {
    const auto& s = app::Get();
    const auto next = ResolveHdr(s.hdr_paper_white, s.hdr_peak, s.hdr_highlights, display_peak_);
    const bool changed = next != hdr_calibration_;
    hdr_calibration_ = next;
    if (!hdr_metadata_dirty_ && (!hdr_ || !changed)) return;
    hdr_metadata_dirty_ = false;
    if (hdr_ && hdr_color_valid_) hdr_changed_ |= changed;
    // Set metadata on calibration changes as well as format changes. The shader is
    // authoritative; Windows may ignore this metadata, but FG wrappers can use it.
    ComPtr<IDXGISwapChain4> sc4;
    if (SUCCEEDED(swap_.As(&sc4))) {
        HRESULT hr;
        if (hdr_ && hdr_color_valid_) {
            DXGI_HDR_METADATA_HDR10 md{};
            md.RedPrimary[0] = 35400; md.RedPrimary[1] = 14600;
            md.GreenPrimary[0] = 8500; md.GreenPrimary[1] = 39850;
            md.BluePrimary[0] = 6550; md.BluePrimary[1] = 2300;
            md.WhitePoint[0] = 15635; md.WhitePoint[1] = 16450;
            md.MaxMasteringLuminance = UINT(std::lround(next.peak));
            md.MinMasteringLuminance = 10;
            md.MaxContentLightLevel = UINT16(std::lround(next.ContentPeak()));
            // No luminance histogram is available; advertise a conservative upper bound, not a measured MaxFALL.
            md.MaxFrameAverageLightLevel = md.MaxContentLightLevel;
            hr = sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(md), &md);
        } else {
            hr = sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
        }
        if (FAILED(hr)) LOGW("d3d12: HDR metadata not accepted (hr %08lX)", hr);
    }
    if (hdr_ && hdr_color_valid_)
        LOGR("d3d12: HDR paper white %.0f nits, peak %.0f nits (%s), highlights %.0f%%, content max %.0f nits",
             next.paper, next.peak, s.hdr_peak ? "setting" : display_peak_ > 0 ? "display" : "fallback",
             next.highlights * 100.0f, next.ContentPeak());
}

void D3D12Backend::ReleaseOldTextures() {
    constexpr uint64_t kSweepEvery = 60;    // presents between sweeps
    constexpr size_t kTexturesKept = 2048;  // no sweep below this many
    constexpr uint64_t kIdleFrames = 600;
    // textures unused for ten seconds go, levels stream theirs in and out
    if (presents_ % kSweepEvery != 0 || textures_.size() <= kTexturesKept) return;
    for (auto it = textures_.begin(); it != textures_.end();) {
        if (it->second.frame + kIdleFrames < presents_) {
            CurrentFrame().garbage.push_back(it->second.res);
            it = textures_.erase(it);
        } else {
            ++it;
        }
    }
}

void D3D12Backend::ResetFrame() {
    WindTick();  // the wind steps every frame, whatever uses it
    Frame& f = CurrentFrame();
    if (f.fence && CompletedFence() < f.fence) {
        auto perf_wait = PerfClock::now();
        WaitFence(f.fence);
        g_perf.wait += PerfMs(perf_wait);
    }
    fault::Check(dev_.Get(), f.alloc->Reset(), "allocator reset");
    f.garbage.clear();
    f.used = 0;
    f.mesh_uploads.clear();
    f.srv = 0;
    fault::Check(dev_.Get(), cl_->Reset(f.alloc.Get(), nullptr), "command list reset");
    Begin();
    frame_timer_.Begin(cl_.Get(), uint32_t(frame_));
    frame_timed_ = true;
}

void D3D12Backend::CountFps() {
    fps_n_++;
    auto now = std::chrono::steady_clock::now();
    double el = std::chrono::duration<double>(now - fps_t_).count();
    if (el >= 0.5) {
        fps_ = fps_n_ / el;
        fps_n_ = 0;
        fps_t_ = now;
    }
}

// a texture's size on the GPU from its description: every level, BC formats in 4x4 blocks (close to what the
// driver allocates; asking it for thousands of textures each second would cost more than the number is worth)
uint64_t TextureBytes(const D3D12_RESOURCE_DESC& d) {
    uint32_t bpp = 32, block = 1;
    switch (d.Format) {
        case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC4_UNORM: bpp = 4, block = 4; break;
        case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB: bpp = 8, block = 4; break;
        case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM:
        case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_FLOAT: bpp = 16; break;
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM: bpp = 8; break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: bpp = 64; break;
        default: break;
    }
    uint64_t total = 0, w = d.Width, h = d.Height;
    const uint32_t faces = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : d.DepthOrArraySize;
    uint64_t depth = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? d.DepthOrArraySize : 1;
    for (uint32_t l = 0; l < std::max<uint32_t>(d.MipLevels, 1); l++) {
        uint64_t bw = (w + block - 1) / block * block, bh = (h + block - 1) / block * block;
        total += bw * bh * depth * bpp / 8;
        w = std::max<uint64_t>(w / 2, 1), h = std::max<uint64_t>(h / 2, 1), depth = std::max<uint64_t>(depth / 2, 1);
    }
    return total * faces;
}

void D3D12Backend::PublishRtStatus() {
    const int tier = caps_.raytracing >= D3D12_RAYTRACING_TIER_1_0 ? int(caps_.raytracing) - 10 : -1;
    char dxr[32];
    std::snprintf(dxr, sizeof dxr, tier < 0 ? "no DXR" : "DXR 1.%d", tier);
    if (raster_active_) std::snprintf(dxr, sizeof dxr, "Raster SM 6.0");
    char b[256];
    if (!rts_) {
        if (!raster_active_ && !caps_.RayQuery())
            std::snprintf(b, sizeof b, "Unavailable: %s, shader model %d.%d (needs DXR 1.1 and 6.5)", dxr,
                          caps_.shader_model >> 4, caps_.shader_model & 0xF);
        else
            std::snprintf(b, sizeof b, "Unavailable: %s", dxc::Available() ? "start failed (see the log)"
                                                                            : "no shader compiler (dxcompiler.dll)");
        app::SetRtStatus(b);
        return;
    }
    const app::Settings& set = app::Get();
    std::string on;
    auto add = [&](bool v, const char* n) {
        if (v) on += (on.empty() ? "" : ", ") + std::string(n);
    };
    add(rts_on_, "shadows");
    add(rtgi_ && set.rt_ao, "AO");
    add(rtgi_ && set.rt_gi, "GI");
    add(EnvReflections() || Reflections(), "reflections");
    float ms = 0;
    bool timed = false;
    if (rts_on_ && rt_timer_.Measured()) ms += rt_timer_.Ms(), timed = true;
    if (RtGiOn() && rtgi_->Timer().Measured()) ms += rtgi_->Timer().Ms(), timed = true;
    if (Reflections() && water_->ReflectTimer().Measured()) ms += water_->ReflectTimer().Ms(), timed = true;
    if (on.empty())
        std::snprintf(b, sizeof b, "Ready, %s: every effect off", dxr);
    else if (timed)
        std::snprintf(b, sizeof b, "On, %s: %s - %.1f ms", dxr, on.c_str(), ms);
    else
        std::snprintf(b, sizeof b, "On, %s: %s", dxr, on.c_str());
    app::SetRtStatus(b);
}

void D3D12Backend::PublishStats() {
    uint64_t draws = g_perf.draws;
    uint32_t frame_draws = uint32_t(draws >= stats_draws_ ? draws - stats_draws_ : draws);  // LogPerf may zero it
    stats_draws_ = draws;
    if (presents_ % 30 == 1 && adapter_) {  // the video memory, twice a second or so
        ComPtr<IDXGIAdapter3> a3;
        DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
        if (SUCCEEDED(adapter_.As(&a3)) && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) {
            stats_vram_used_ = mi.CurrentUsage;
            stats_vram_budget_ = mi.Budget;
        }
    }
    if (presents_ % 60 == 2) {  // texture memory, once a second or so
        stats_pack_bytes_ = stats_game_bytes_ = 0;
        stats_pack_count_ = stats_game_count_ = 0;
        for (const auto& [key, t] : pack_textures_)
            if (t.res) stats_pack_bytes_ += TextureBytes(t.res->GetDesc()), stats_pack_count_++;
        for (const auto& [key, t] : textures_)
            if (t.res && !t.swap) stats_game_bytes_ += TextureBytes(t.res->GetDesc()), stats_game_count_++;
        // Whether the pack is matching: its images on the GPU (textures and material maps) against the game's own
        // textures still drawn as they are. 0 in use while the game draws textures means names that do not match.
        if (presents_ % 1200 == 2 && texturedumper::Replacing() && texturedumper::PackFiles())
            LOGR("texture pack: %u images in use (%.0f MB, material maps included) of %zu in the pack, %u of the "
                 "game's textures drawn without a replacement, %zu decoding",
                 stats_pack_count_, double(stats_pack_bytes_) / (1024.0 * 1024.0), size_t(texturedumper::PackFiles()),
                 stats_game_count_, size_t(texturedumper::PackDecoding()));
    }
    const app::Settings& st = app::Get();
    bool up = up_ && up_used_ && stats_up_present_ != UINT64_MAX && presents_ - stats_up_present_ <= 2;
    std::lock_guard lock(g_stats_mutex);
    FrameStats& s = g_stats;
    rendered_.raster = raster_active_;
    s.effects = rendered_;
    rendered_ = {};
    s.out_w = bb_w_;
    s.out_h = bb_h_;
    s.world_w = up ? stats_world_w_ : 0;
    s.world_h = up ? stats_world_h_ : 0;
    s.up_w = up ? stats_up_w_ : 0;
    s.up_h = up ? stats_up_h_ : 0;
    s.draws = frame_draws;
    s.foliage_draws = foliage_draws_;
    foliage_draws_ = 0;
    s.up_failed = up_failed_;
    s.up_sdk_size = up_plan_dlss_ && up && up_->Kind() == UpscalerKind::Dlss;
    s.mesh_cpu_ms=s.rt_collect_cpu_ms=s.post_cpu_ms=0;
    for(const auto& span:frame_spans_) {
        if (std::strcmp(span.name,"mesh replacements")==0) s.mesh_cpu_ms=float(span.ms);
        else if (std::strcmp(span.name,"ray traced scene: gathering")==0) s.rt_collect_cpu_ms=float(span.ms);
        else if (std::strcmp(span.name,"camera effects")==0) s.post_cpu_ms=float(span.ms);
    }
    s.mesh_gpu_hits = mesh_gpu_hits_;
    s.mesh_gpu_misses = mesh_gpu_misses_;
    s.mesh_gpu_bytes = 0;
    for (const auto& page : mesh_pages_) if (page.resource) s.mesh_gpu_bytes += kMeshPageBytes;
    mesh_gpu_hits_ = mesh_gpu_misses_ = 0;
    s.rt_gpu_ms = rts_frame_.applied && rt_timer_.Measured() ? rt_timer_.Ms() : 0.0f;
    s.gi_gpu_ms = rts_frame_.applied && RtGiOn() && rtgi_->Timer().Measured() ? rtgi_->Timer().Ms() : 0.0f;
    s.sky_gpu_ms = sky_frame_.have && sky_on_ && sky_ && sky_->Timer().Measured() ? sky_->Timer().Ms() : 0.0f;
    s.water_gpu_ms = water_drawn_ && water_on_ && water_ && water_->Timer().Measured() ? water_->Timer().Ms() : 0.0f;
    s.post_gpu_ms=post_timed_&&post_timer_.Measured()?post_timer_.Ms():0.0f;
    s.env_gpu_ms=env_timed_&&env_timer_.Measured()?env_timer_.Ms():0.0f;
    s.rt_scene_builds=rts_?rts_->scene_builds_:0;
    s.rt_scene_reuses=rts_?rts_->scene_reuses_:0;
    s.light_gpu_ms = fx_frame_.applied && fx_timer_.Measured() ? fx_timer_.Ms() : 0.0f;
    s.water_reflect_gpu_ms = water_drawn_ && Reflections() && water_->ReflectTimer().Measured() ? water_->ReflectTimer().Ms() : 0.0f;
    s.fog_gpu_ms = sky_frame_.have && sky_on_ && sky_ && sky_->OverlayTimer().Measured() ? sky_->OverlayTimer().Ms() : 0.0f;
    effects_budget::preset=std::min(st.effects_profile,2u);
    s.effects_ms = (rts_frame_.applied?s.rt_gpu_ms+s.gi_gpu_ms:0.0f)+
            (sky_frame_.have?s.sky_gpu_ms+s.fog_gpu_ms:0.0f)+(water_drawn_?s.water_gpu_ms+s.water_reflect_gpu_ms:0.0f)+s.light_gpu_ms+s.post_gpu_ms+s.env_gpu_ms;
    if (!st.adaptive_effects || presents_%120==0) {
        effects_budget::Update(st.adaptive_effects,g_flight.load() && (rts_frame_.applied || sky_frame_.have || water_drawn_),s.effects_ms,float(st.effects_gpu_budget));
    }
    s.effects_tier=effects_budget::Tier();
    post_timed_=env_timed_=false;
    if (presents_%600==0) LOGR("mesh preset: normal %u, LOD %u, cache limit %zu MiB",
        st.mesh_quality, st.mesh_lod_quality, MeshPageLimit() * size_t(kMeshPageBytes >> 20));
    if (presents_%600==0) LOGR("effects performance: tier %u, cache %u hit/%u miss, %llu MiB reserved, RT builds/reuses %llu/%llu; CPU mesh %.2f RT gather %.2f camera %.2f ms; GPU RT %.2f AO/GI %.2f sky %.2f mist %.2f water %.2f water RT %.2f env %.2f lights %.2f post %.2f ms",
        s.effects_tier,s.mesh_gpu_hits,s.mesh_gpu_misses,(unsigned long long)(s.mesh_gpu_bytes>>20),
        (unsigned long long)s.rt_scene_builds,(unsigned long long)s.rt_scene_reuses,s.mesh_cpu_ms,s.rt_collect_cpu_ms,s.post_cpu_ms,
        s.rt_gpu_ms,s.gi_gpu_ms,s.sky_gpu_ms,s.fog_gpu_ms,s.water_gpu_ms,s.water_reflect_gpu_ms,s.env_gpu_ms,s.light_gpu_ms,s.post_gpu_ms);
    if (presents_%600==0 && rts_ && !raster_active_) LOGR("RT component reuse: opaque BLAS %llu, cutout BLAS %llu (partial scene builds), moving shapes %llu",
        (unsigned long long)rts_->opaque_blas_reuses_, (unsigned long long)rts_->cutout_blas_reuses_,
        (unsigned long long)rts_->shape_reuses_);
    s.up_gpu_ms = up && up_timer_.Measured() ? up_timer_.Ms() : 0.0f;
    s.frame_gpu_ms = frame_timer_.Measured() ? frame_timer_.Ms() : 0.0f;
    s.gpu_frame_ms = frame_timer_.PeriodMeasured() ? frame_timer_.PeriodMs() : 0.0f;
    s.grass_gpu_ms = grass_timed_ && grass_frame_.applied && grass_timer_.Measured() ? grass_timer_.Ms() : 0.0f;
    s.particles_gpu_ms = (mp_timed_ && mp_timer_.Measured() ? mp_timer_.Ms() : 0.0f) +
                         (mp_post_timed_ && mp_post_timer_.Measured() ? mp_post_timer_.Ms() : 0.0f) +
                         (efk_timed_ && efk_timer_.Measured() ? efk_timer_.Ms() : 0.0f);
    s.vsync = st.vsync && (!fg_on_ || (fg_ && fg_->VsyncOk()));
    s.hdr = hdr_ && hdr_color_valid_;
    s.hdr_windows = hdr_wanted_;
    s.hdr_failed = hdr_failed_ || !hdr_color_valid_;
    s.hdr_display_peak = display_peak_;
    s.hdr_effective_paper = hdr_calibration_.paper;
    s.hdr_effective_peak = hdr_calibration_.peak;
    s.vram_used = stats_vram_used_;
    s.vram_budget = stats_vram_budget_;
    std::snprintf(s.gpu, sizeof s.gpu, "%s", stats_gpu_);
    std::snprintf(s.upscaler, sizeof s.upscaler, "%s", up ? up_->Name() : "");
    s.generated = fg_on_ && fg_ ? std::max(fg_->Frames(st.frame_generation), 1u) : 0;
    std::snprintf(s.framegen, sizeof s.framegen, "%s", fg_on_ && fg_ ? fg_->Name() : "");
    s.pack_bytes = stats_pack_bytes_;
    s.pack_count = stats_pack_count_;
    s.game_bytes = stats_game_bytes_;
    s.game_count = stats_game_count_;
    s.pack_files = uint32_t(texturedumper::Replacing() ? texturedumper::PackFiles() : 0);
    s.pack_decoding = uint32_t(texturedumper::PackDecoding());
}

void LogPerf() {
    static PerfClock::time_point perf_start = PerfClock::now();
    static uint64_t perf_frames = 0;
    perf_frames++;
    double el = PerfMs(perf_start);
    if (el >= 1000.0) {
        Perf& p = g_perf;
        double n = double(perf_frames);
        double host = p.draw + p.clear + p.copy + p.present + p.sync;
        LOGI("perf: %.1f fps %.2f ms/frame | host %.2f (draw %.2f: assemble %.2f bind %.2f [check %.2f, upload %.2f] "
             "compile %.2f; clear %.2f copy %.2f sync %.2f present %.2f [swap %.2f wait %.2f]) other %.2f",
             n * 1000.0 / el, el / n, host / n, p.draw / n, p.assemble / n, p.bind / n, p.sig / n, p.texup / n,
             p.compile / n, p.clear / n, p.copy / n, p.sync / n, p.present / n, p.swap / n, p.wait / n,
             (el - host) / n);
        LOGI("perf: title thread per frame: recording %.2f ms, waiting %.2f ms (%.1f waits: read-back %.2f "
             "resource %.2f fence %.2f flush %.2f copy %.2f, next frame %.2f) | read-backs waited for: %.1f lock, "
             "%.1f NOOVERWRITE",
             g_perf_capture_ns.exchange(0) / n / 1e6, g_perf_wait_ns.exchange(0) / n / 1e6,
             g_perf_waits.exchange(0) / n, g_perf_wait_kind_ns[0].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[1].exchange(0) / n / 1e6, g_perf_wait_kind_ns[2].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[3].exchange(0) / n / 1e6, g_perf_wait_kind_ns[4].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[5].exchange(0) / n / 1e6, g_perf_sync_block.exchange(0) / n,
             g_perf_sync_late.exchange(0) / n);
        LOGI("perf: per frame %.0f draws (%.0f raw) %.0fk verts %.1f MB upload %.1f overflow | %.0f checks %.2f MB "
             "hashed | %.1f tex uploads %.2f MB, %.1f new tex, %.1f new targets, %.1f target uploads, %.1f shrinks, "
             "%.1f read-backs %.1f late | %llu shaders %llu psos this second",
             p.draws / n, p.raw / n, p.verts / n / 1000.0, p.upload / n / 1048576.0, p.overflow / n, p.sigs / n,
             p.sig_bytes / n / 1048576.0, p.texups / n, p.texup_bytes / n / 1048576.0, p.newtex / n,
             p.targets / n, p.rtups / n, p.shrinks / n, p.syncs / n, p.lates / n,
             (unsigned long long)p.shaders, (unsigned long long)p.psos);
        g_perf = Perf{};
        perf_start = PerfClock::now();
        perf_frames = 0;
    }
}

void D3D12Backend::CopyScreenshot(ID3D12Resource* bb, D3D12_RESOURCE_STATES& bs) {
    D3D12_BOX box = frame_box_;
    box.right = std::min<UINT>(box.right, bb_w_);
    box.bottom = std::min<UINT>(box.bottom, bb_h_);
    if (box.right <= box.left || box.bottom <= box.top) return;
    uint32_t w = box.right - box.left, h = box.bottom - box.top;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(kBgra, w, h);
    ComPtr<ID3D12Resource> shot;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&shot)))) {
        LOGE("screenshot: no copy of %ux%u", w, h);
        return;
    }
    Transition(bb, bs, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dl{shot.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{bb, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, &box);
    D3D12_RESOURCE_STATES ss = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(shot.Get(), ss, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(bb, bs, D3D12_RESOURCE_STATE_RENDER_TARGET);
    shot_ = shot;
    shot_w_ = w;
    shot_h_ = h;
}

// HDR output's screenshot: the HDR pass (kHdrHlsl's psmain, the paper white, peak and highlights of the screen) once
// more without the overlays, into 16 bits a channel instead of the swap chain's 10, then the frame's rectangle copied
// out like CopyScreenshot's. Written as a 16-bit PNG marked Rec. 2020 and PQ (cICP), the way an HDR viewer shows it as
// the screen did: no tone mapping back to SDR, which the SDR PNG (the game's own SDR picture) already is
void D3D12Backend::CopyHdrScreenshot(ID3D12Resource* sdr) {
    if (app::Get().screenshot_hdr == 2) return;  // the SDR PNG only
    constexpr DXGI_FORMAT kPq16 = DXGI_FORMAT_R16G16B16A16_UNORM;
    if (!EnsureUpTex(shot_pq_, kPq16, bb_w_, bb_h_, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_RENDER_TARGET)) {
        LOGE("screenshot: no HDR target of %ux%u", bb_w_, bb_h_);
        return;
    }
    const auto rh = Cpu(rtv_heap_.Get(), kShotRtv, rtv_inc_);
    dev_->CreateRenderTargetView(shot_pq_.res.Get(), nullptr, rh);
    Transition(shot_pq_.res.Get(), shot_pq_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto p = hdr_calibration_.Constants();
    ID3D12Resource* src[3] = {sdr, nullptr, nullptr};
    const DXGI_FORMAT fmt[3] = {kBgra, kBgra, kBgra};
    Pass(kHdrHlsl, "psmain", kPq16, rh, bb_w_, bb_h_, src, fmt, p.data(), -1);
    D3D12_BOX box = frame_box_;
    box.right = std::min<UINT>(box.right, bb_w_);
    box.bottom = std::min<UINT>(box.bottom, bb_h_);
    if (box.right - box.left != shot_w_ || box.bottom - box.top != shot_h_) return;  // as the SDR copy
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(kPq16, shot_w_, shot_h_);
    ComPtr<ID3D12Resource> out;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&out)))) {
        LOGE("screenshot: no HDR copy of %ux%u", shot_w_, shot_h_);
        return;
    }
    Transition(shot_pq_.res.Get(), shot_pq_.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dl{out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{shot_pq_.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, &box);
    D3D12_RESOURCE_STATES os = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(out.Get(), os, D3D12_RESOURCE_STATE_COPY_SOURCE);
    shot_hdr_ = out;
}

// screenshots\<name>_<date>_<time>.png beside the exe, and in HDR <...>_hdr.png; the read-back waits for the frame,
// the PNGs are written off thread
void D3D12Backend::SaveScreenshot() {
    ComPtr<ID3D12Resource> shot = std::move(shot_);
    ComPtr<ID3D12Resource> shot_hdr = std::move(shot_hdr_);
    const uint32_t mode = app::Get().screenshot_hdr;
    std::vector<uint8_t> px, hdr_px;
    if (!ReadBack(shot.Get(), shot_w_, shot_h_, px)) {
        LOGE("screenshot: read-back failed");
        return;
    }
    if (shot_hdr && !ReadBack(shot_hdr.Get(), shot_w_, shot_h_, hdr_px)) {
        LOGE("screenshot: HDR read-back failed");
        hdr_px.clear();
    }
    shot_pq_ = {};  // the GPU is done with it (ReadBack waited): no backbuffer sized target kept for the next one
    const bool hdr = !hdr_px.empty();
    const bool sdr = !hdr || mode != 1;
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;  // opaque, whatever the backbuffer's alpha held
    SYSTEMTIME tm;
    GetLocalTime(&tm);
    wchar_t stamp[64];
    swprintf(stamp, std::size(stamp), L"%ls_%04u-%02u-%02u_%02u-%02u-%02u", app::kGame.name, tm.wYear, tm.wMonth,
             tm.wDay, tm.wHour, tm.wMinute, tm.wSecond);
    std::error_code ec;
    std::filesystem::path dir = app::ExeDir() / "screenshots";
    std::filesystem::create_directories(dir, ec);
    // a name no file has and no earlier screenshot of this run took: those are written off thread, maybe not yet
    static std::unordered_set<std::wstring> taken;
    std::filesystem::path path, hdr_path, jxr_path;
    for (int n = 1;; n++) {
        std::wstring name = std::wstring(stamp) + (n > 1 ? L"_" + std::to_wstring(n) : L"");
        path = dir / (name + L".png");
        hdr_path = dir / (name + L"_hdr.png");
        jxr_path = dir / (name + L".jxr");
        if (!std::filesystem::exists(path, ec) && !std::filesystem::exists(hdr_path, ec) &&
            !std::filesystem::exists(jxr_path, ec) && taken.insert(name).second)
            break;
    }
    // one note for the shot: the HDR PNG's when there is one
    void (*sdr_note)(bool) = [](bool ok) {
        if (ok) app::PostNote("Screenshot saved to the screenshots folder");
    };
    void (*both_note)(bool) = [](bool ok) {
        if (ok) app::PostNote("Screenshot saved to the screenshots folder (SDR and HDR)");
    };
    void (*hdr_note)(bool) = [](bool ok) {
        if (ok) app::PostNote("HDR screenshot saved to the screenshots folder");
    };
    if (sdr) texturedumper::WritePngAsync(path, std::move(px), shot_w_, shot_h_, hdr ? nullptr : sdr_note);
    if (hdr) {
        // R16G16B16A16 to the PNG's 16-bit RGB: the alpha (1) dropped
        std::vector<uint16_t> rgb(size_t(shot_w_) * shot_h_ * 3);
        const uint16_t* src = reinterpret_cast<const uint16_t*>(hdr_px.data());
        for (size_t i = 0, n = size_t(shot_w_) * shot_h_; i < n; i++) {
            rgb[i * 3 + 0] = src[i * 4 + 0];
            rgb[i * 3 + 1] = src[i * 4 + 1];
            rgb[i * 3 + 2] = src[i * 4 + 2];
        }
        // the HDR file as PNG, JPEG XR or both (screenshot_hdr_format): the note from the last one written
        const uint32_t fmt = app::Get().screenshot_hdr_format;
        void (*note)(bool) = sdr ? both_note : hdr_note;
        if (fmt == 1) texturedumper::WriteHdrPngAsync(hdr_path, std::move(rgb), shot_w_, shot_h_, note);
        if (fmt == 2) texturedumper::WriteHdrJxrAsync(jxr_path, std::move(rgb), shot_w_, shot_h_, note);
        if (fmt == 0) {
            texturedumper::WriteHdrPngAsync(hdr_path, rgb, shot_w_, shot_h_, nullptr);
            texturedumper::WriteHdrJxrAsync(jxr_path, std::move(rgb), shot_w_, shot_h_, note);
        }
    }
}

void D3D12Backend::Present(const Surface& front) {
    PerfScope perf_present{g_perf.present};
    FgMarker(FrameMarker::SimulationEnd);
    FgMarker(FrameMarker::RenderSubmitStart);
    PostWorld();
    if (diag::ShotEvery() && presents_ && presents_ % diag::ShotEvery() == 0) g_screenshot = true;
    if (diag::CaptureEvery() && presents_ && presents_ % diag::CaptureEvery() == 0) g_capture = true;
    if (shot_) SaveScreenshot();
    if (cap_) {
        FinishCapture(front);
    } else if (g_capture.exchange(false) && CaptureOn()) {
        StartCapture();
    }
    ResizeSwap();
    Target* t = EnsureTarget(front, false);
    if (t && LatchCpuWrite(*t)) UploadTarget(*t, front);
    if (t) Resolve(*t);
    WarmMissionTextures();
    WarmCameraPass();
    if (t) PrewarmUpscaler(*t);
    if (t) EffekseerPreload(*t);
    if (ramp_dirty_) UploadGammaRamp();
    Transition(lut_.Get(), lut_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    uint32_t bi = swap_->GetCurrentBackBufferIndex();
    const bool retreating = cinema_.edge[0].releasing || cinema_.edge[1].releasing ||
                            cinema_.travel[0].retreating || cinema_.travel[1].retreating;
    const bool smooth_exit = last_bar_faded_;
    last_bar_faded_ = retreating;
    const bool boundary = cinema_.FinishFrame();
    if (boundary) {
        bars_left_ = cinema_.previous ? PerfClock::time_point{} : PerfClock::now();
        // Fading bars do not guarantee continuity of the HUD or scene.
        // Reset interpolation once on the first usable gameplay picture.
        exit_reset_pending_ = !cinema_.previous;
    }
    // Arm during retraction and bridge only the first four unbarred presents.
    if (boundary && cinema_.previous) exit_history_frame_ = ~uint64_t(0);
    if (cinema_.previous) exit_bridge_ = retreating ? 4u : 0u;
    else if (boundary) exit_bridge_ = 4;
    exit_guard_ = exit_bridge_ || (bars_left_ != PerfClock::time_point{} && PerfMs(bars_left_) <= 1500);
    if (boundary && !cinema_.previous)
        LOGR("cinematic exit: fade %s, live picture %s, gamma %s, previous scene %s", smooth_exit ? "yes" : "no",
             exit_saved_ == presents_ ? "available" : "unavailable", gamma_ ? "on" : "off",
             exit_history_.res && exit_history_frame_ == presents_-1 ? "buffered" : "unavailable");
    // The first unbarred present can lack a usable HUD-less scene. Keep
    // the reset pending until a real gameplay picture reaches the generator.
    if (exit_reset_pending_ && fg_frame_) {
        fg_cam_.reset = true;
        std::memcpy(fg_cam_.prev_vp, fg_cam_.vp, sizeof(fg_cam_.vp));
    }
    DrawFrame(t, bi);
    if (!cinema_.previous && exit_bridge_ && --exit_bridge_ == 0) {
        if (exit_history_.res) Release(std::move(exit_history_.res));
        exit_history_frame_ = ~uint64_t(0);
    }
    FrameGenPresent();
    if (fg_frame_ && fg_on_ && fg_hudless_ && !fg_loading_) exit_reset_pending_ = false;
    if (boundary) LOGR("cinematic bars: %s; FG %s, camera reset %s",
                       cinema_.previous ? "enter" : "exit", fg_on_ ? "on" : "off",
                       fg_frame_ && fg_cam_.reset ? "yes" : "no");
    UpscaleRestore();
    if (frame_timed_) frame_timer_.End(cl_.Get());
    frame_timed_ = false;
    Submit(false);
    FgMarker(FrameMarker::RenderSubmitEnd);
    // FSR frame generation with Anti-Lag 2: the frame's rendering is in, and FSR's swap chain marks generated frames
    if (fg_on_ && fg_ && !LatencyOwned()) {
        low_latency::EndOfFrameRendering();
        low_latency::TagSwapChain(swap_.Get());
    }
    present_fence_[presents_ % (kFrames + 1)].store(fence_value_);
    DeliverReports();
    // a frame generator without VSync support presents its frames at once
    bool vsync = app::Get().vsync && (!fg_on_ || fg_->VsyncOk());
    auto perf_swap = PerfClock::now();
    FgMarker(FrameMarker::PresentStart);
    if (fg_) fg_->BeforePresent(uint32_t(presents_));
    {
        MsScope swap_ms{frame_swap_ms_};
        HRESULT hr = swap_->Present(vsync ? 1 : 0, !vsync && tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
        if (FAILED(hr)) {
            if (FAILED(dev_->GetDeviceRemovedReason())) fault::Stop(dev_.Get(), hr, "Present");
            static unsigned failures = 0;
            if (failures++ < 3)
                LOGE("d3d12: Present failed (hr %08lX, device %08lX)", hr, dev_->GetDeviceRemovedReason());
        }
    }
    FgMarker(FrameMarker::PresentEnd);
    if (fg_loading_) {
        fg_loading_ = false;
        if (fg_on_) fg_on_ = fg_->Frame(nullptr);  // retain resources, leave menus at native cadence
        LOGR("cinematic warmup: loading present %.1f ms", PerfMs(perf_swap));
    }
    g_perf.swap += PerfMs(perf_swap);
    if (fg_on_ && (presents_ % 600 == 0 || presents_ == 300)) {
        uint32_t shown = 0;
        int status = 0;
        fg_->Status(shown, status);
        LOGR("%s: %u frames shown at the last present, status %d", fg_->Name(), shown, status);
    }

    presents_++;
    AdvanceAnimation();
    presents_seen_.store(presents_);
    SweepMeshes();
    frame_++;
    ReleaseOldTextures();
    ResetFrame();
    CountFps();
    PublishStats();
    if (presents_ % 120 == 0) PublishRtStatus();
    if (diag::Perf()) LogPerf();
    if (census_) LogCensus();
    if (rts_ && rts_frame_.have && presents_ % 600 == 0)
        LOGR("sun shadows: %u draws (%u alpha tested), %zu triangles, %u draws not read (%u no texture coordinate, %u "
             "texture coordinate or %u position format, %u empty mask), %u repeated; kept off screen %u draws, %zu "
             "triangles",
             rts_->draws_, rts_->cutout_draws_, rts_->Triangles(), rts_->skipped_, rts_->skip_no_uv_, rts_->skip_uv_,
             rts_->skip_pos_, rts_->skip_mask_, rts_->repeats_, rts_->kept_, rts_->kept_tris_);
    if (presents_ % 600 == 0 && shaders_compiled_ + shaders_from_disk_ != shaders_logged_) {
        shaders_logged_ = shaders_compiled_ + shaders_from_disk_;
        LOGR("shaders: %llu compiled this run (%llu of them on workers, and %llu effect pipelines), %llu "
             "loaded from the disk cache (shadercache)",
             static_cast<unsigned long long>(shaders_compiled_), static_cast<unsigned long long>(async_shaders_),
             static_cast<unsigned long long>(async_psos_), static_cast<unsigned long long>(shaders_from_disk_));
    }
    if (presents_ % 600 == 0 && ((rts_on_ && rt_timer_.Measured()) || (sky_on_ && sky_ && sky_->Timer().Measured()) ||
                                 (water_on_ && water_ && water_->Timer().Measured())))
        LOGR("gpu time: %s shadows %.2f ms, modern sky %.2f ms, cloud overlay and god rays %.2f ms, modern water "
             "%.2f ms (%s), water reflections %.2f ms", raster_active_ ? "cascaded" : "DXR",
             rts_on_ ? rt_timer_.Ms() : 0.0f, sky_on_ && sky_ ? sky_->Timer().Ms() : 0.0f,
             sky_on_ && sky_ ? sky_->OverlayTimer().Ms() : 0.0f, water_on_ && water_ ? water_->Timer().Ms() : 0.0f,
             water_drawn_ ? "drawn" : "no sea this frame",
             Reflections() && water_->ReflectTimer().Measured() ? water_->ReflectTimer().Ms() : 0.0f);
    if (presents_ % 600 == 0 && (env_stats_[0] || env_stats_[8])) {
        const uint32_t* e = env_stats_;
        std::string blends;
        for (auto& [k, n] : env_blends_) {
            char b[64];
            std::snprintf(b, sizeof b, "%s%x/%x op %x: %u", blends.empty() ? "" : ", ", uint32_t(k & 0xFFFF),
                          uint32_t((k >> 16) & 0xFFFF), uint32_t(k >> 32), n);
            if (blends.size() < 400) blends += b;
        }
        LOGR("env reflections: %u env map draws, %u ray traced; left: %u not a program or sky, %u off the world target, "
             "%u no depth test, %u other blend%s%s%s, %u mirrored, %u no info target; %u lighting cube draws kept",
             e[0], e[1], e[2], e[3], e[4], e[5], blends.empty() ? "" : " (", blends.c_str(), blends.empty() ? "" : ")",
             e[6], e[7], e[8]);
        std::memset(env_stats_, 0, sizeof(env_stats_));
        env_blends_.clear();
    }
    if (presents_ % 600 == 0 && env_blocked_) {
        LOGR("material maps: %u of the game's env map draws blocked (its cube reflections and lighting)", env_blocked_);
        env_blocked_ = 0;
    }
    if (RtGiOn() && presents_ % 600 == 0 && rtgi_->Timer().Measured())
        LOGR("gpu time: %s ambient occlusion and global illumination %.2f ms", raster_active_ ? "raster" : "DXR", rtgi_->Timer().Ms());
    if (up_ && presents_ % 600 == 0 && up_timer_.Measured())
        LOGR("gpu time: upscaler %s %.2f ms (jitter %.2f %.2f)", up_->Name(), up_timer_.Ms(), jitter_[0], jitter_[1]);
    // the frame as a whole: its own work against the GPU's whole frame (what runs between: the frame generator's
    // in-between frames, the present), and the passes timed nowhere else
    if (presents_ % 600 == 0 && frame_timer_.Measured() && frame_timer_.PeriodMeasured()) {
        const float own = frame_timer_.Ms(), whole = frame_timer_.PeriodMs();
        LOGR("gpu time: the frame %.2f ms of its own work in a GPU frame of %.2f ms (%.0f fps if the GPU limits it), "
             "%.2f ms between frames (%s); grass %.2f ms, modern particles %.2f ms, Effekseer %.2f ms, camera effects "
             "%.2f ms, effect lights %.2f ms",
             own, whole, whole > 0 ? 1000.0 / whole : 0.0, std::max(whole - own, 0.0f),
             fg_on_ && fg_ ? "the frame generator's in-between frames, the present and any idle time"
                           : "the present and any idle time",
             grass_timed_ && grass_timer_.Measured() ? grass_timer_.Ms() : 0.0f,
             (mp_timed_ && mp_timer_.Measured() ? mp_timer_.Ms() : 0.0f) +
                 (mp_post_timed_ && mp_post_timer_.Measured() ? mp_post_timer_.Ms() : 0.0f),
             efk_timed_ && efk_timer_.Measured() ? efk_timer_.Ms() : 0.0f,
             post_timed_ && post_timer_.Measured() ? post_timer_.Ms() : 0.0f,
             fx_timer_.Measured() ? fx_timer_.Ms() : 0.0f);
    }
    // the height fields from this frame's camera, before it is cleared below: called after, they never had one, and
    // the terrain mist and the shore map were never made
    MistUpdate();
    ShoreUpdate();
    pso_lib_.MaybeSave();
    if (presents_ % 600 == 0 && (pso_lib_.Loaded() || pso_lib_.Stored()))
        LOGR("pipeline library: %u pipelines loaded from earlier runs, %u new this run", pso_lib_.Loaded(),
             pso_lib_.Stored());
    // Report actual submitted shadow draws, not just the user's enable flag.
    // Bounded diagnostics distinguish missing passes from unstable pixel shading.
    if (rts_ && rts_on_ && (world_draws_ || rts_frame_.have)) {
        if (rts_->ShadowDrawn()) {
            ++rt_drawn_frames_;
            rt_grace_peak_ = std::max(rt_grace_peak_, rts_->grace_draws_);
        }
        else {
            ++rt_missing_frames_;
            if (rt_failure_reports_ < 8) {
                ++rt_failure_reports_;
                LOGR("%s shadow coverage: missing at present %llu: %s, %zu current triangles", raster_active_ ? "Raster" : "RT",
                     (unsigned long long)presents_, rts_frame_.failure ? rts_frame_.failure : "unknown", rts_->Triangles());
            }
        }
        if (rts_frame_.late_draws) ++rt_late_frames_;
    }
    if (presents_ % 600 == 0 && (rt_drawn_frames_ || rt_missing_frames_)) {
        LOGR("%s shadow coverage: %u submitted, %u missing, %u frames with late depth draws; retained %u draws / %zu triangles, peak %u casters in grace", raster_active_ ? "Raster" : "RT",
             rt_drawn_frames_, rt_missing_frames_, rt_late_frames_, rts_->kept_, rts_->kept_tris_, rt_grace_peak_);
        rt_grace_peak_ = 0;
        rt_drawn_frames_ = rt_missing_frames_ = rt_late_frames_ = 0;
    }
    if (sky_on_ && kernel::g_level_lightning.load() && post_frame_.have && post_have_prev_) {
        if (lightning_.Advance(float(anim_dt_), post_prev_eye_, post_prev_fwd_,
                               lightning_.pending ? SkyClouds().bottom : 0.f))
            LOGR("weather: lightning at %.0f %.0f, cloud base %.0f", lightning_.x, lightning_.z, lightning_.height);
    } else lightning_ = {};
    // Publish only immutable mesh streams. No reads of live game memory
    // from the collision solver, and no readback of GPU buffers.
    {
        auto world=std::make_shared<shards::Scene>();
        world->time=g_game_clock ? g_game_clock() : anim_seconds_;
        world->frame=presents_;
        size_t count=0;
        float vp[16],inv[16],eye[3];
        if (app::Get().debris_physics && WorldCamera(vp,inv,eye)) {
            world->sea=water_drawn_ || kernel::g_level_sea.load();
            WindTick();
            const float wind=wind_.Speed()*(1.0f+wind_.GustNow(std::fmod(anim_seconds_,6283.185307179586)));
            world->wind={wind_.Dir()[0]*wind,0,wind_.Dir()[1]*wind};
            if (wake_frame_==presents_+1) world->air=air_volume_;
            count=CraftSnapshot();
            auto* geometry=RtScene() && rts_ ? rts_.get() : coast_geometry_.get();
            // Pinning every nearby mesh costs a refcount each; skip it while nothing is in flight.
            if (geometry && shards::Busy(presents_))
                geometry->CollisionScene(*world,eye,float(app::Get().effects_distance));
        }
        shards::Publish(std::move(world),craft_snapshot_.data(),count);
    }
    rts_frame_ = {};
    sky_frame_ = {};
    world_fog_valid_ = world_fog_seen_;
    world_fog_seen_ = false;
    water_frame_ = {};
    env_frame_ = {};
    if (!up_frame_.applied) have_prev_ = false;  // a frame without an upscale: the next one starts its history over
    up_frame_ = {};
    fg_frame_ = false;
    spray_.EndFrame(anim_seconds_, float(anim_dt_), 0.0f,
                    app::Get().water_spray ? float(app::Get().spray_strength) / 100.0f : 0.0f);
    if (presents_ % 600 == 0 && spray_.Objects())
        LOGR("spray: %zu moving objects, %zu trails, strongest %.2f; lens wet %.2f", spray_.Objects(), spray_.Trails(),
             spray_.Strongest(), lens_wet_);
    spray_frame_ = {};
    grass_frame_ = {};
    post_frame_ = {};
    lens_game_last_ = lens_game_;
    lens_game_ = 0;
    fx_frame_ = {};
    fx_lights_.clear();
    fx_fires_ = 0;
    if (world_draws_ && opening_frames_ < kPreviewFrames) {
        ++opening_frames_;
        if (opening_frames_ == 1 || opening_frames_ == 60 || opening_frames_ == 360 || opening_frames_ == kPreviewFrames)
            LOGR("cinematic warmup: %u world frames, %u preview jobs, %u required shader joins, %.1f ms shader wait, "
                 "%u preview pipelines, %u required pipeline joins, %.1f ms pipeline wait",
                 opening_frames_, preview_jobs_, shader_joins_, shader_wait_ms_,
                 preview_pipelines_, pipeline_joins_, pipeline_wait_ms_);
    }
    world_draws_ = 0;
    if (hud_groups_) {  // this frame's elements, each with the anchor its whole outline gives, for the next frame
        for (HudBox& g : hud_groups_->cur) HudAnchor(g, float(guest_w_), float(guest_h_));
        hud_groups_->last.swap(hud_groups_->cur);
        hud_groups_->cur.clear();
        hud_groups_->projected.clear();
    }
    if (fog_end_seen_ > 0) fog_end_ = fog_end_seen_;
    fog_end_seen_ = 0;
    if (rts_) rts_->Clear();
    if (coast_geometry_) coast_geometry_->Clear();
    // F4 / F6 / F11 switch the setting (saved with the next change), and a setting switched in the in-game settings
    // (Insert) takes effect here, the next frame
    app::Settings& live = app::Get();
    // the vanilla visuals key (vanilla_key) or the menu's button: every Red Skies visual setting switched at once
    if (app::TakeVanillaToggle()) {
        app::SetVanillaVisuals(!app::VanillaVisuals());
        app::PostNote(app::VanillaVisuals() ? "Vanilla visuals" : "Red Skies visuals");
    }
    if (g_rt_toggle.exchange(false) && rts_) {
        live.rt_shadows = !rts_on_;
        app::PostNote(live.rt_shadows ? "Sun shadows on" : "Sun shadows off");
    }
    if (rts_ && live.rt_shadows != rts_on_) {
        rts_on_ = live.rt_shadows;
        LOGR("sun shadows: %s", rts_on_ ? "on" : "off");
    }
    sky_drawn_ = false;
    water_drawn_ = false;
    if (g_water_toggle.exchange(false) && water_) {
        live.modern_water = !water_on_;
        app::PostNote(live.modern_water ? "FFT ocean on" : "FFT ocean off");
    }
    if (water_ && live.modern_water != water_on_) {
        water_on_ = live.modern_water;
        LOGR("modern water: %s", water_on_ ? "on" : "off");
    }
    if (g_sky_toggle.exchange(false) && sky_) {
        live.modern_sky = !sky_on_;
        app::PostNote(live.modern_sky ? "Physical sky on" : "Physical sky off");
    }
    if (sky_ && live.modern_sky != sky_on_) {
        sky_on_ = live.modern_sky;
        LOGR("modern sky: %s", sky_on_ ? "on" : "off");
    }
    if (diag::Census() && presents_ % 600 == 0) census_ = std::make_unique<Census>();
    ApplySettings();
    AdvanceJitter(); // jitter must use the newly allocated render size, not last frame
    HarvestWorkers();
    smoke_pts_.clear();
    vapour_smoke_pts_.clear();
    // a long frame: where its time went, so a stutter can be told apart (the game's own work, shaders and pipelines,
    // the pack's uploads, the swap chain, Reflex, or drawing)
    {
        auto now = std::chrono::steady_clock::now();
        if (frame_start_.time_since_epoch().count())
            LogFrameTime(std::chrono::duration<double, std::milli>(now - frame_start_).count());
        frame_start_ = now;
        frame_compiles_ = frame_psos_ = 0;
        frame_upload_bytes_ = 0;
        frame_pack_bytes_ = 0;
        frame_pack_ms_ = 0;
        frame_setup_ms_ = 0;
        frame_setup_what_.clear();
        frame_spans_.clear();
        frame_compile_ms_ = frame_swap_ms_ = frame_sleep_ms_ = frame_gpu_wait_ms_ = 0;
        frame_fallbacks_ = 0;
    }
    // the renderer's thread in MMCSS like the game's (Pace), then the low latency mode and the fps cap's holder
    app::BoostThread();
    ApplyLatency();
    // Reflex, Anti-Lag 2 or XeLL: the CPU waits here so the GPU's queue stays short, then the next frame's simulation
    // starts; with DXGI's own swap chain, first until it takes another frame
    {
        MsScope sleep_ms{frame_sleep_ms_};
        if (latency_wait_) WaitForSingleObjectEx(latency_wait_, 100, TRUE);
        if (LatencyOwned()) fg_->Sleep(uint32_t(presents_));
        else low_latency::Sleep(uint32_t(presents_));
    }
}

// workers' shaders and pipelines that are done, taken in at once: a draw that asked for one and was not drawn again
// had left it waiting (and counted as on a worker) for good, and a draw that comes back finds it ready
void D3D12Backend::HarvestWorkers() {
    for (auto p = pending_shaders_.begin(); p != pending_shaders_.end();) {
        if (p->second.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++p;
            continue;
        }
        ComPtr<ID3DBlob> code = p->second.job.get();
        if (code) {
            KeepBlob(p->second.hash, code);
            // A late DXC result must not replace the FXC stage after a compiler switch.
            if (dxc_) shader_src_[p->first] = p->second.hash;
            shaders_compiled_++;
        } else {
            async_failed_.insert(p->first);  // its draw compiles it itself, where a failure is handled
        }
        pacing_.harvested++;
        p = pending_shaders_.erase(p);
    }
    for (auto p = pending_psos_.begin(); p != pending_psos_.end();) {
        if (p->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++p;
            continue;
        }
        ComPtr<ID3D12PipelineState> made = p->second.get();
        psos_[p->first] = made;
        pacing_.harvested++;
        p = pending_psos_.erase(p);
    }
}

void D3D12Backend::SetGenerated(uint32_t n) {
    generated_ = n;
    app::SetGeneratedFrames(n);
}

void D3D12Backend::ApplyLatency() {
    const app::Settings& st = app::Get();
    const low_latency::Mode mode = low_latency::ParseMode(st.low_latency);
    // the cap Pace would hold (frame generation's share of the refresh, the variable refresh cap, fps_cap); with
    // frame_limiter "auto" the low latency driver holds it at the frame's start instead, one pacer for both threads
    const uint32_t cap = app::PacedFps();
    const uint32_t offer = st.frame_limiter == "precise" ? 0 : cap;
    const bool owned = LatencyOwned();
    // a generator whose limiter counts the frames it shows: the rendered cap times the frames shown for each
    const uint32_t shown = owned && fg_->LimitsShownFrames() && generated_ ? generated_ + 1 : 1;
    const bool held = owned ? fg_->SetLatency(uint32_t(mode), offer * shown) : low_latency::Apply(mode, offer);
    app::SetDriverLimits(held);
    if (latency_wait_ && frame_latency_ != st.max_frame_latency) {
        frame_latency_ = st.max_frame_latency;
        swap_->SetMaximumFrameLatency(frame_latency_);
    }
    // the Frame pacing page's status, rebuilt when something in it changed
    const char* tech = owned ? fg_->LatencyName() : low_latency::Name();
    const bool forced_on = owned && mode == low_latency::Mode::Off;  // a generator keeps its own on
    char key[160];
    std::snprintf(key, sizeof key, "%s|%u|%u|%d|%u|%d", tech, uint32_t(mode), cap, int(held), frame_latency_,
                  int(forced_on));
    if (latency_status_key_ == key) return;
    latency_status_key_ = key;
    std::string s = *tech ? tech : "No low latency driver";
    if (*tech) {
        s += mode == low_latency::Mode::Off && !forced_on ? " off" : forced_on ? " on (frame generation)" : " on";
        if (mode == low_latency::Mode::Boost && std::strcmp(tech, "NVIDIA Reflex") == 0) s += " + Boost";
    }
    s += cap ? (held ? ", driver limiter " : ", precise timer ") + std::to_string(cap) + " fps" : ", no fps cap";
    if (latency_wait_) s += ", " + std::to_string(frame_latency_) + " queued";
    app::SetLatencyStatus(s);
    LOGR("frame pacing: %s", s.c_str());
}

// a frame's time on the render thread (present to present), split by where it went; a hitch (well over the usual)
// logged with its split, and every 10 s a summary: the average, the worst 1% and the worst, and the hitches' causes
void D3D12Backend::LogFrameTime(double ms) {
    double game = g_ft_idle_ns.exchange(0) / 1e6;  // the render thread idle: the game's own work
    double held[6];
    for (int i = 0; i < 6; i++) held[i] = g_ft_title_wait_ns[i].exchange(0) / 1e6;
    // the game's thread held up mid-frame (read-backs, resources, fences, flushes, copies); its wait for the frame
    // before (held[5]) is the ordinary pacing
    double stalled = held[0] + held[1] + held[2] + held[3] + held[4];
    double draw = std::max(0.0, ms - game - frame_compile_ms_ - frame_pack_ms_ - frame_swap_ms_ - frame_sleep_ms_ -
                                    frame_gpu_wait_ms_ - frame_setup_ms_);
    pacing_.all_game += game;
    pacing_.all_compile += frame_compile_ms_;
    pacing_.all_pack += frame_pack_ms_;
    pacing_.all_swap += frame_swap_ms_;
    pacing_.all_sleep += frame_sleep_ms_;
    pacing_.all_gpu += frame_gpu_wait_ms_;
    pacing_.all_draw += draw;
    pacing_.all_setup += frame_setup_ms_;
    pacing_.all_title_wait += stalled;
    for (const FrameSpan& s : frame_spans_) {
        if (std::strcmp(s.name, "mesh replacements") == 0) pacing_.all_mesh += s.ms;
        else if (std::strcmp(s.name, "ray traced scene: gathering") == 0) pacing_.all_rt += s.ms;
        else if (std::strcmp(s.name, "camera effects") == 0) pacing_.all_camera += s.ms;
        else if (std::strcmp(s.name, "aircraft snapshot") == 0) pacing_.all_craft += s.ms;
        bool found = false;
        for (FrameSpan& a : pacing_.spans)
            if (a.name == s.name) {
                a.ms += s.ms, a.n += s.n, found = true;
                break;
            }
        if (!found) pacing_.spans.push_back(s);
    }
    const double usual = frame_avg_ms_;
    const bool hitch = usual > 0 && ms > std::max(usual * 2.0, usual + 10.0);
    if (hitch) {
        struct Part {
            const char* name;
            double ms;
        } parts[] = {{"the game's own work (its thread, the render thread idle)", game},
                     {"compiling shaders and pipelines", frame_compile_ms_},
                     {"the texture pack's uploads", frame_pack_ms_},
                     {"the swap chain's present", frame_swap_ms_},
                     {"Reflex's wait", frame_sleep_ms_},
                     {"waiting for the GPU", frame_gpu_wait_ms_},
                     {"one-off set up", frame_setup_ms_},
                     {"drawing (the game's draws made into the GPU's)", draw}};
        const Part* top = &parts[0];
        for (const Part& p : parts)
            if (p.ms > top->ms) top = &p;
        pacing_.hitches++;
        pacing_.game += game, pacing_.compile += frame_compile_ms_, pacing_.pack += frame_pack_ms_;
        pacing_.swap += frame_swap_ms_, pacing_.sleep += frame_sleep_ms_, pacing_.gpu += frame_gpu_wait_ms_;
        pacing_.draw += draw, pacing_.title_wait += stalled;
        if (long_frames_logged_ < 300) {
            long_frames_logged_++;
            // the passes that took a share of it
            std::sort(frame_spans_.begin(), frame_spans_.end(),
                      [](const FrameSpan& x, const FrameSpan& y) { return x.ms > y.ms; });
            std::string spans;
            for (const FrameSpan& s : frame_spans_) {
                if (s.ms < 2.0 || spans.size() > 400) break;
                char b[96];
                std::snprintf(b, sizeof b, "%s%s %.1f ms", spans.empty() ? "; passes: " : ", ", s.name, s.ms);
                spans += b;
            }
            LOGR("hitch: %.0f ms (usually %.1f), mostly %s: the game %.1f ms (its thread held up %.1f ms: read-backs "
                 "%.1f, resources %.1f, fences %.1f, flushes %.1f, copies %.1f), compiling %.1f ms (%u shaders, %u "
                 "pipelines), the texture pack %.1f ms (%.0f MB; %.0f MB of textures in all), present %.1f ms, Reflex "
                 "%.1f ms, the GPU %.1f ms, drawing %.1f ms; %zu shaders and %zu pipelines on workers, %u draws without "
                 "their material while it compiles; video memory %.0f of %.0f MB%s%s%s",
                 ms, usual, top->name, game, stalled, held[0], held[1], held[2], held[3], held[4], frame_compile_ms_,
                 frame_compiles_, frame_psos_, frame_pack_ms_, double(frame_pack_bytes_) / (1 << 20),
                 double(frame_upload_bytes_) / (1 << 20), frame_swap_ms_, frame_sleep_ms_, frame_gpu_wait_ms_, draw,
                 pending_shaders_.size(), pending_psos_.size(), frame_fallbacks_, stats_vram_used_ / 1048576.0,
                 stats_vram_budget_ / 1048576.0, frame_setup_what_.empty() ? "" : "; set up: ",
                 frame_setup_what_.c_str(), spans.c_str());
        }
    }
    if (ms < 250) frame_avg_ms_ = frame_avg_ms_ > 0 ? frame_avg_ms_ * 0.98 + ms * 0.02 : ms;
    pacing_.fallbacks += frame_fallbacks_;
    auto now = std::chrono::steady_clock::now();
    if (!pacing_.since.time_since_epoch().count()) pacing_.since = now;
    pacing_.ms.push_back(float(ms));
    double span = std::chrono::duration<double>(now - pacing_.since).count();
    if (span < 10.0) return;
    std::vector<float>& v = pacing_.ms;
    double sum = 0;
    for (float f : v) sum += f;
    std::sort(v.begin(), v.end());
    double avg = sum / double(v.size());
    double p99 = v[std::min(v.size() - 1, size_t(double(v.size()) * 0.99))];
    double hit = std::max(1e-6, pacing_.game + pacing_.compile + pacing_.pack + pacing_.swap + pacing_.sleep +
                                    pacing_.gpu + pacing_.draw);
    auto pct = [&](double x) { return 100.0 * x / hit; };
    LOGR("frame pacing: last %.1f s: %zu frames on the render thread, average %.1f ms (%.0f fps), worst 1%% %.1f ms, "
         "worst %.1f ms, %u hitches%s",
         span, v.size(), avg, 1000.0 / avg, p99, double(v.back()), pacing_.hitches, pacing_.hitches ? ":" : "");
    const double inv_count = 1.0 / double(v.size());
    LOGR("frame CPU averages: game idle %.2f, draw/other %.2f, present %.2f, Reflex %.2f, GPU wait %.2f, compile %.2f, textures %.2f, setup %.2f ms; title waits %.2f ms (overlap)",
         pacing_.all_game*inv_count, pacing_.all_draw*inv_count, pacing_.all_swap*inv_count,
         pacing_.all_sleep*inv_count, pacing_.all_gpu*inv_count, pacing_.all_compile*inv_count,
         pacing_.all_pack*inv_count, pacing_.all_setup*inv_count, pacing_.all_title_wait*inv_count);
    LOGR("frame CPU nested averages: mesh %.2f, RT gather %.2f, camera %.2f, aircraft snapshot %.2f ms (may overlap)",
         pacing_.all_mesh*inv_count, pacing_.all_rt*inv_count, pacing_.all_camera*inv_count, pacing_.all_craft*inv_count);
    if (!pacing_.spans.empty()) {
        std::sort(pacing_.spans.begin(), pacing_.spans.end(),
                  [](const FrameSpan& x, const FrameSpan& y) { return x.ms > y.ms; });
        std::string line;
        for (const FrameSpan& s : pacing_.spans) {
            const double per = s.ms * inv_count;
            if (per < 0.05 || line.size() > 700) break;
            char b[96];
            std::snprintf(b, sizeof b, "%s%s %.2f", line.empty() ? "" : ", ", s.name, per);
            line += b;
        }
        if (!line.empty()) LOGR("frame CPU by pass (ms a frame, nested passes in both): %s", line.c_str());
    }
    if (pacing_.hitches)
        LOGR("frame pacing: the hitches' time: the game %.0f%%, compiling %.0f%%, the texture pack %.0f%%, present "
             "%.0f%%, Reflex %.0f%%, the GPU %.0f%%, drawing %.0f%%; the game's thread held up %.1f ms in them",
             pct(pacing_.game), pct(pacing_.compile), pct(pacing_.pack), pct(pacing_.swap), pct(pacing_.sleep),
             pct(pacing_.gpu), pct(pacing_.draw), pacing_.title_wait);
    LOGR("frame pacing: %u draws shown without their material map while it compiled, %u worker results taken in; "
         "%zu shaders and %zu pipelines on workers; video memory %.0f of %.0f MB",
         pacing_.fallbacks, pacing_.harvested, pending_shaders_.size(), pending_psos_.size(),
         stats_vram_used_ / 1048576.0, stats_vram_budget_ / 1048576.0);
    pacing_ = Pacing{};
    pacing_.since = now;
    pacing_.ms.reserve(2048);
}

// the slot is not reused before the caller's wait: the title runs at most one present ahead
void D3D12Backend::WaitGpuFrame(uint64_t n) {
    uint64_t fence = present_fence_[n % (kFrames + 1)].load();
    if (fence > CompletedFence()) {
        fault::Check(dev_.Get(), fence_->SetEventOnCompletion(fence, nullptr), "present fence");
        if (CompletedFence() < fence) fault::Stop(dev_.Get(), E_FAIL, "present wait");
    }
}

void D3D12Backend::ApplySettings() {
    if (texturedumper::Update()) ReleasePackTextures();
    const auto old_mesh_generation = meshpack::Generation();
    meshpack::Update();
    if (old_mesh_generation != meshpack::Generation()) {
        if (rts_) rts_->ForgetGeometry();
        if (coast_geometry_) coast_geometry_->ForgetGeometry();
        LOGR("mesh pack: changed, discarded retained RT/coastal geometry");
    }
    float want = app::RenderScale(guest_h_);
    const app::Settings& st = app::Get();
    std::string key = st.upscaler + "/" + st.upscaler_quality;
    // Match the fitted viewport that BlitFrame uses, including original-aspect bars.
    const auto output = upscale_resolution::Fit(bb_w_ ? bb_w_ : app::CachedOutput().width,
                                                bb_h_ ? bb_h_ : app::CachedOutput().height, app::PresentAspect());
    const uint32_t ow = output.w, oh = output.h;
    const bool plan_changed = key != up_key_ || (st.upscaler != "off" && (ow != up_plan_ow_ || oh != up_plan_oh_));
    if (plan_changed) {
        if (up_) Flush();
        up_.reset();
        up_used_ = up_early_ = false;
        up_failed_ = false;
        have_prev_ = false;
        jitter_index_ = 0;
        stats_up_present_ = UINT64_MAX;
        up_key_ = key;
        up_plan_ow_ = ow; up_plan_oh_ = oh;
        up_plan_dlss_ = false;
        if (st.upscaler != "off") {
            const float ratio = UpscaleRatio(st.upscaler_quality);
            const auto generic = upscale_resolution::Generic(output, ratio);
            up_plan_rw_ = generic.w; up_plan_rh_ = generic.h;
            if (st.upscaler == "dlss" || (st.upscaler == "auto" && vendor_ == 0x10DE))
                up_plan_dlss_ = DlssRenderSize(adapter_.Get(), st.upscaler_quality, ow, oh, up_plan_rw_, up_plan_rh_);
            LOGR("upscaler plan: %s %ux%u -> %ux%u (%s, %.1f%% pixels)", key.c_str(), up_plan_rw_, up_plan_rh_,
                 ow, oh, up_plan_dlss_ ? "NVIDIA SDK" : "generic ratios / fallback",
                 upscale_resolution::PixelPercent({up_plan_rw_, up_plan_rh_}, output));
        }
    }
    if (up_failed_ && up_) {
        Flush();
        up_.reset();
        up_used_ = false;
        have_prev_ = false;
    }
    up_ratio_ = 0;
    if (UpscaleWanted()) {
        up_ratio_ = float(up_plan_oh_) / float(up_plan_rh_);
        want = float(up_plan_rh_) / float(guest_h_);
    }
    bool remake = ext_ && ext_->Settings();
    // the width follows the window's shape: while a window edge is dragged it changes every few frames, and each
    // change makes every target again (a stall), so a new shape is taken once it has held for a quarter second
    float want_x = UpscaleWanted() ? float(up_plan_rw_) / float(guest_w_) : WideScaleX(want);
    if (std::fabs(want_x - aspect_want_) > 1e-4f) {
        aspect_want_ = want_x;
        aspect_since_ = presents_;
    }
    const bool shape_settled = UpscaleWanted() || plan_changed || presents_ - aspect_since_ >= 15 || scale_x_ <= 0;
    const bool shape_changed = std::fabs(want_x - scale_x_) > 1e-4f && shape_settled;
    if (std::fabs(want - scale_) > 1e-4f || shape_changed || remake) {
        Flush();
        for (auto& [key, tg] : targets_) (tg.depth ? free_dsv_ : free_rtv_).push_back(tg.view);
        targets_.clear();
        scale_ = want;
        scale_x_ = want_x;
        have_prev_ = false;
        if (ext_) ext_->Reset(*this);
        bound_rt_ = bound_ds_ = nullptr;
    }
}

// the target resolved, then shrunk with o when it is not guest sized BGRA; res null on failure
D3D12Backend::CopySource D3D12Backend::PrepareCopySource(Target& t, const ShrinkOptions& o) {
    Resolve(t);
    CopySource out{t.res.Get(), nullptr};
    if (t.w != t.gw || t.h != t.gh || t.fmt != kBgra) {
        out.down = Shrink(t.res.Get(), t.state, t.fmt, t.gw, t.gh, o);
        out.res = out.down.Get();
    } else {
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    return out;
}

// long unused: the title freed it and other data is at this address now
bool D3D12Backend::TargetStale(uint32_t data) const {
    auto it = target_used_.find(data);
    uint64_t used = it == target_used_.end() ? 0 : it->second;
    return frame_ - used > kStaleFrames;
}

// the CPU reads a surface the GPU drew: bring the pixels back
void D3D12Backend::Sync(uint32_t data, uint32_t) {
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || !it->second.drawn || TargetStale(data)) return;
    PerfScope perf_sync{g_perf.sync};
    g_perf.syncs++;
    if (diag::Perf()) {
        LOG_FIRST(16, "perf: read-back of %08X (%ux%u guest, %ux%u host)", data, it->second.gw, it->second.gh,
                  it->second.w, it->second.h);
    }
    Target& t = it->second;
    // src.down, when there is one, stays alive until ReadBack is done
    CopySource src = PrepareCopySource(t, {});
    if (!src.res) return;
    std::vector<uint8_t> px;
    if (!ReadBack(src.res, t.gw, t.gh, px)) return;
    // color targets are 32 bit linear in guest memory, the pitch rounds to 64 bytes
    uint32_t pitch = GuestPitch(t.gw);
    uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    for (uint32_t y = 0; y < t.gh; y++) std::memcpy(guest + size_t(y) * pitch, &px[size_t(y) * t.gw * 4], t.gw * 4);
    t.read = std::move(px);
    t.drawn = false;
    t.sig = MemSig(t.data, t.bytes);
}

// A NOOVERWRITE lock: the console reads whatever the GPU has finished, so a surface locked every frame gets the newest
// finished copy (a frame or two old) and the CPU never waits on the GPU; one locked now and then still waits in Sync
void D3D12Backend::SyncLate(uint32_t data) {
    if (!DeliverLate(data)) Sync(data, 0);
    RecordLate(data);
}

bool D3D12Backend::DeliverLate(uint32_t data) {
    std::lock_guard lock(late_lock_);
    auto it = late_.find(data);
    if (it == late_.end()) return false;
    Late& l = it->second;
    uint64_t done = CompletedFence();
    uint64_t now = presents_seen_.load();
    int best = -1;
    for (int i = 0; i < kFrames; i++) {
        bool finished = l.fence[i] && l.fence[i] <= done;
        bool recent = now - l.frame[i] <= uint64_t(kFrames) + 1;
        bool newest = best < 0 || l.fence[i] > l.fence[best];
        if (finished && recent && newest) best = i;
    }
    if (best < 0) {
        if (diag::Perf()) {
            LOG_FIRST(16, "perf: late %08X nothing finished: done %llu now %llu, slots %llu/%llu %llu/%llu %llu/%llu",
                      data, (unsigned long long)done, (unsigned long long)now, (unsigned long long)l.fence[0],
                      (unsigned long long)l.frame[0], (unsigned long long)l.fence[1], (unsigned long long)l.frame[1],
                      (unsigned long long)l.fence[2], (unsigned long long)l.frame[2]);
        }
        return false;
    }
    if (l.fence[best] > l.delivered) {
        uint8_t* p = nullptr;
        // the last row is not padded to the pitch: a range to the end of the pitch fails to map
        D3D12_RANGE rr{0, size_t(l.row_pitch) * (l.gh - 1) + l.gw * 4};
        if (FAILED(l.rb[best]->Map(0, &rr, reinterpret_cast<void**>(&p)))) return false;
        uint32_t pitch = GuestPitch(l.gw);
        uint8_t* dst = static_cast<uint8_t*>(kernel::HostPtr(data));
        for (uint32_t y = 0; y < l.gh; y++) std::memcpy(dst + size_t(y) * pitch, p + size_t(y) * l.row_pitch, l.gw * 4);
        D3D12_RANGE none{0, 0};
        l.rb[best]->Unmap(0, &none);
        l.delivered = l.fence[best];
    }
    return true;
}

// a slot set for another size: its buffers go with the frame
void D3D12Backend::ResetLate(Late& l, const Target& t) {
    auto& garbage = CurrentFrame().garbage;
    for (auto& r : l.rb) {
        if (r) garbage.push_back(r);
    }
    if (l.down) garbage.push_back(l.down);
    l = Late{};
    l.gw = t.gw;
    l.gh = t.gh;
}

// the target as a guest sized BGRA copy source, shrunk into l.down when it is not one already
ID3D12Resource* D3D12Backend::PrepareLateSource(Target& t, Late& l) {
    ShrinkOptions reuse{.into = l.down.Get(), .into_state = l.down_state};
    CopySource src = PrepareCopySource(t, reuse);
    if (src.down) {
        l.down = src.down;
        l.down_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    return src.res;
}

// src into the readback buffer of the slot, made on first use
void D3D12Backend::RecordLateCopy(Late& l, uint32_t slot, ID3D12Resource* src) {
    D3D12_RESOURCE_DESC rd = src->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    if (!l.rb[slot]) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&l.rb[slot])))) {
            return;
        }
    }
    D3D12_TEXTURE_COPY_LOCATION dl{l.rb[slot].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION sl{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    l.row_pitch = fp.Footprint.RowPitch;
    l.fence[slot] = fence_value_ + 1;  // the next Submit carries it
    l.frame[slot] = presents_;
    l.next = (slot + 1) % kFrames;
}

void D3D12Backend::RecordLate(uint32_t data) {
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || TargetStale(data)) return;
    Target& t = it->second;
    PerfScope perf_sync{g_perf.sync};
    g_perf.lates++;
    // what DeliverLate or Sync left in guest memory is no CPU write to upload back
    t.sig = MemSig(t.data, t.bytes);
    t.read.clear();
    std::lock_guard lock(late_lock_);
    Late& l = late_[data];
    if (l.gw != t.gw || l.gh != t.gh) {
        if (diag::Perf()) LOG_FIRST(16, "perf: late %08X ring reset, %ux%u -> %ux%u", data, l.gw, l.gh, t.gw, t.gh);
        ResetLate(l, t);
    }
    // a copy for a later lock, unless the GPU is a whole ring behind
    uint32_t slot = l.next;
    if (l.fence[slot] > CompletedFence()) return;
    ID3D12Resource* src = PrepareLateSource(t, l);
    if (!src) return;
    RecordLateCopy(l, slot, src);
}

// filters src into a new w x h target, left as a copy source
ComPtr<ID3D12Resource> D3D12Backend::Shrink(ID3D12Resource* src, D3D12_RESOURCE_STATES& st, DXGI_FORMAT fmt,
                                            uint32_t w, uint32_t h, const ShrinkOptions& o) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, w, h);
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = td.Format;
    ComPtr<ID3D12Resource> down = o.into;
    D3D12_RESOURCE_STATES down_state = o.into ? o.into_state : D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_perf.shrinks++;
    if (free_rtv_.empty()) return nullptr;
    if (down) {
        Transition(down.Get(), down_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    } else if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&down)))) {
        return nullptr;
    }
    // borrows the next free view without taking it, only for this recording
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), free_rtv_.back(), rtv_inc_);
    dev_->CreateRenderTargetView(down.Get(), nullptr, rh);
    Transition(src, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    SetBlitTarget(rh, w, h);
    float uv[4] = {0, 0, 1, 1};
    Blit(src, fmt, uv, {.alpha = true, .taps = o.taps, .mul = o.mul});
    Transition(down.Get(), down_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    return down;
}

// a BGRA copy source to the CPU, rows packed; waits for the GPU
bool D3D12Backend::ReadBack(ID3D12Resource* res, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    D3D12_RESOURCE_DESC rd = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    ComPtr<ID3D12Resource> rb;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&rb)))) {
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION dl{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION sl{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    Flush();
    uint8_t* p = nullptr;
    rb->Map(0, nullptr, reinterpret_cast<void**>(&p));
    // 4 bytes a pixel, 8 for the 16-bit HDR screenshot
    const size_t bpp = rd.Format == DXGI_FORMAT_R16G16B16A16_UNORM || rd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
    out.resize(size_t(w) * h * bpp);
    for (uint32_t y = 0; y < h; y++)
        std::memcpy(&out[size_t(y) * w * bpp], p + size_t(y) * fp.Footprint.RowPitch, w * bpp);
    rb->Unmap(0, nullptr);
    return true;
}

// BMP file and info header: byte offsets of the fields CapSave writes
constexpr int kBmpHeaderBytes = 54;
constexpr int kBmpFileSize = 2;
constexpr int kBmpPixelOffset = 10;
constexpr int kBmpInfoSize = 14;
constexpr int kBmpWidth = 18;
constexpr int kBmpHeight = 22;  // negative: rows top down
constexpr int kBmpPlanes = 26;
constexpr int kBmpBitCount = 28;
constexpr int kBmpImageSize = 34;
constexpr uint32_t kBmpInfoBytes = 40;

void D3D12Backend::CapSave(const CapImage& img, const char* name) {
    ComPtr<ID3D12Resource> down = Shrink(img.res, *img.state, img.fmt, img.w, img.h, {.mul = img.mul});
    std::vector<uint8_t> px;
    if (!down || !ReadBack(down.Get(), img.w, img.h, px)) return;
    FILE* f = _wfopen((cap_dir_ / (std::string(name) + ".bmp")).c_str(), L"wb");
    if (!f) return;
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};  // BITMAPFILEHEADER and BITMAPINFOHEADER, top down 32 bit
    auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
    put(kBmpFileSize, kBmpHeaderBytes + uint32_t(px.size()));
    put(kBmpPixelOffset, kBmpHeaderBytes);
    put(kBmpInfoSize, kBmpInfoBytes);
    put(kBmpWidth, img.w);
    put(kBmpHeight, uint32_t(-int32_t(img.h)));
    hd[kBmpPlanes] = 1;
    hd[kBmpBitCount] = 32;
    put(kBmpImageSize, uint32_t(px.size()));
    fwrite(hd, 1, kBmpHeaderBytes, f);
    fwrite(px.data(), 1, px.size(), f);
    fclose(f);
}

void D3D12Backend::CapSave(Target& t, const char* name) {
    DXGI_FORMAT fmt = t.depth ? kDepthRead : t.fmt;
    float mul = t.depth ? 1 : t.range;
    CapSave({.res = t.res.Get(), .state = &t.state, .fmt = fmt, .w = t.gw, .h = t.gh, .mul = mul}, name);
}

// the frame moves to another target: save the one it leaves
void D3D12Backend::CapStep(const Surface& rt) {
    uint32_t d = rt.header ? mem::VirtualFromPhysical(rt.data) : 0;
    if (d == cap_rt_) return;
    auto it = targets_.find(TargetMapKey(cap_rt_, false));
    if (cap_rt_ && it != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X", cap_i_, cap_rt_);
        CapSave(it->second, name);
    }
    auto z = targets_.find(TargetMapKey(cap_rt_, true));
    if (cap_rt_ && z != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X_z", cap_i_, cap_rt_);
        CapSave(z->second, name);
    }
    cap_rt_ = d;
}

void D3D12Backend::Capture(Target& t, const char* tag, float mul) {
    if (!cap_) return;
    char name[32];
    snprintf(name, sizeof(name), "%04u_%s_%08X", cap_i_, tag, t.data);
    CapSave({.res = t.res.Get(), .state = &t.state, .fmt = t.fmt, .w = t.gw, .h = t.gh, .mul = mul}, name);
}

void D3D12Backend::SetGamma(const uint8_t* ramp) {
    std::memcpy(ramp_, ramp, sizeof(ramp_));
    ramp_dirty_ = true;
}

}  // namespace

std::unique_ptr<Backend> CreateBackend() { return std::make_unique<D3D12Backend>(); }

}  // namespace gpu
