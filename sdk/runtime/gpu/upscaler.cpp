#include "gpu/framegen.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

#include "core/log.h"
#include "gpu/vendor_util.h"

#if XBE_HAVE_STREAMLINE
#include <sl.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_security.h>
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")
#endif
#if XBE_HAVE_FIDELITYFX
#include <ffx_api.h>
#include <ffx_upscale.h>
#include <dx12/ffx_api_dx12.h>
#endif
#if XBE_HAVE_XESS
#include <xess/xess_d3d12.h>
#endif

namespace gpu {

using namespace vendor;

float UpscaleRatio(const std::string& q) {
    if (q == "native") return 1.0f;
    if (q == "balanced") return 1.7f;
    if (q == "performance") return 2.0f;
    if (q == "ultra_performance") return 3.0f;
    return 1.5f;
}

// ---------------------------------------------------------------------------------------------------------------------
// DLSS through Streamline
#if XBE_HAVE_STREAMLINE
namespace {

struct SlApi {
    HMODULE dll = nullptr;
    bool up = false;       // slInit succeeded
    bool device = false;   // slSetD3DDevice succeeded
    PFun_slInit* init = nullptr;
    PFun_slShutdown* shutdown = nullptr;
    PFun_slIsFeatureSupported* supported = nullptr;
    PFun_slIsFeatureLoaded* loaded = nullptr;
    PFun_slSetD3DDevice* set_device = nullptr;
    PFun_slGetNewFrameToken* token = nullptr;
    PFun_slSetConstants* constants = nullptr;
    PFun_slSetTagForFrame* tag = nullptr;
    PFun_slEvaluateFeature* evaluate = nullptr;
    PFun_slGetFeatureFunction* function = nullptr;
    PFun_slFreeResources* free = nullptr;
    PFun_slUpgradeInterface* upgrade = nullptr;
    // DLSS-G and Reflex
    bool fg_requested = false;
    bool fg = false;  // loaded and supported
    PFun_slDLSSGSetOptions* fg_set = nullptr;
    PFun_slDLSSGGetState* fg_get = nullptr;
    PFun_slReflexSetOptions* reflex_set = nullptr;
    PFun_slReflexSleep* reflex_sleep = nullptr;
    PFun_slPCLSetMarker* marker = nullptr;
    bool fg_on = false;
    // Reflex on its own (any GeForce from the 900 series), DLSS-G or not
    bool reflex = false;
    bool reflex_set_once = false;
    sl::ReflexMode reflex_mode = sl::ReflexMode::eOff;
    uint32_t reflex_limit_us = 0;  // Reflex's frame limiter as last set (0 none)
    sl::DLSSGOptions fg_opt{};
    uint32_t fg_max = 1;
    bool fg_vsync = false;
    uint32_t fg_fails = 0;
    // the frame's token, shared by everything for the frame
    sl::FrameToken* token_ptr = nullptr;
    uint32_t token_frame = ~0u;
} g_sl;

sl::FrameToken* Token(uint32_t frame) {
    if (g_sl.token_ptr && g_sl.token_frame == frame) return g_sl.token_ptr;
    sl::FrameToken* t = nullptr;
    uint32_t index = frame;
    if (g_sl.token(t, &index) != sl::Result::eOk || !t) return nullptr;
    g_sl.token_ptr = t;
    g_sl.token_frame = frame;
    return t;
}

void SlLog(sl::LogType type, const char* msg) {
    if (type == sl::LogType::eError) LOGE("streamline: %s", msg);
    else if (type == sl::LogType::eWarn) LOGW("streamline: %s", msg);
}

}  // namespace

void StreamlineBeforeDevice(uint32_t vendor, const std::string& /*want*/, bool frame_gen) {
    // Prepare SR even when the initial selection is Off/FSR/XeSS: a later live switch to DLSS
    // cannot initialize Streamline after the D3D12 device has already been created.
    if (vendor != 0x10DE || g_sl.dll) return;
    std::filesystem::path p = ExeDir() / L"sl.interposer.dll";
    if (!std::filesystem::exists(p)) return;
    // Streamline loads its plugins from here: only NVIDIA's own signed copy
    if (!sl::security::verifyEmbeddedSignature(p.c_str())) {
        LOGW("streamline: sl.interposer.dll is not signed by NVIDIA, DLSS stays off");
        return;
    }
    g_sl.dll = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_sl.dll) return;
    g_sl.init = Proc<PFun_slInit*>(g_sl.dll, "slInit");
    g_sl.shutdown = Proc<PFun_slShutdown*>(g_sl.dll, "slShutdown");
    g_sl.supported = Proc<PFun_slIsFeatureSupported*>(g_sl.dll, "slIsFeatureSupported");
    g_sl.loaded = Proc<PFun_slIsFeatureLoaded*>(g_sl.dll, "slIsFeatureLoaded");
    g_sl.set_device = Proc<PFun_slSetD3DDevice*>(g_sl.dll, "slSetD3DDevice");
    g_sl.token = Proc<PFun_slGetNewFrameToken*>(g_sl.dll, "slGetNewFrameToken");
    g_sl.constants = Proc<PFun_slSetConstants*>(g_sl.dll, "slSetConstants");
    g_sl.tag = Proc<PFun_slSetTagForFrame*>(g_sl.dll, "slSetTagForFrame");
    g_sl.evaluate = Proc<PFun_slEvaluateFeature*>(g_sl.dll, "slEvaluateFeature");
    g_sl.function = Proc<PFun_slGetFeatureFunction*>(g_sl.dll, "slGetFeatureFunction");
    g_sl.free = Proc<PFun_slFreeResources*>(g_sl.dll, "slFreeResources");
    g_sl.upgrade = Proc<PFun_slUpgradeInterface*>(g_sl.dll, "slUpgradeInterface");
    if (!g_sl.init || !g_sl.set_device || !g_sl.token || !g_sl.constants || !g_sl.tag || !g_sl.evaluate ||
        !g_sl.function || !g_sl.supported || !g_sl.upgrade) {
        LOGW("streamline: sl.interposer.dll lacks the functions this build calls");
        return;
    }
    // Reflex and its latency markers (PCL) always, for the low latency setting on their own; DLSS-G wants them too
    static const sl::Feature features[] = {sl::kFeatureDLSS, sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS_G};
    static std::wstring plugins = ExeDir().wstring();
    static const wchar_t* paths[] = {plugins.c_str()};
    sl::Preferences pref{};
    pref.showConsole = false;
    pref.logLevel = sl::LogLevel::eDefault;
    pref.pathsToPlugins = paths;
    pref.numPathsToPlugins = 1;
    pref.logMessageCallback = SlLog;
    // the renderer makes its own device and swap chain and hands Streamline the device; no downloads at run time
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking |
                 sl::PreferenceFlags::eUseFrameBasedResourceTagging | sl::PreferenceFlags::eDisableDebugText;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = frame_gen ? 4 : 3;
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "xboxrecomp";
    pref.projectId = "6f2c0a43-8d1e-4b7a-9c55-3e1f2b8a7d10";
    pref.renderAPI = sl::RenderAPI::eD3D12;
    sl::Result r = g_sl.init(pref, sl::kSDKVersion);
    if (r != sl::Result::eOk) {
        LOGW("streamline: slInit failed (%d), DLSS stays off", int(r));
        return;
    }
    g_sl.up = true;
    g_sl.fg_requested = frame_gen;
}

void StreamlineSetDevice(ID3D12Device* device, IDXGIAdapter1* adapter) {
    if (!g_sl.up) return;
    sl::Result r = g_sl.set_device(device);
    if (r != sl::Result::eOk) {
        LOGW("streamline: slSetD3DDevice failed (%d)", int(r));
        return;
    }
    g_sl.device = true;
    LUID luid{};
    DXGI_ADAPTER_DESC1 ad{};
    if (adapter && SUCCEEDED(adapter->GetDesc1(&ad))) luid = ad.AdapterLuid;
    sl::AdapterInfo ai{};
    ai.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
    ai.deviceLUIDSizeInBytes = sizeof(luid);
    auto fn = [](sl::Feature f, const char* name, auto*& out) {
        void* p = nullptr;
        if (g_sl.function(f, name, p) == sl::Result::eOk) out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(p);
        return out != nullptr;
    };
    // Reflex first: the low latency setting runs it with or without frame generation, off until asked
    bool loaded = false;
    if (g_sl.loaded && g_sl.loaded(sl::kFeatureReflex, loaded) == sl::Result::eOk && loaded &&
        g_sl.supported(sl::kFeatureReflex, ai) == sl::Result::eOk && fn(sl::kFeatureReflex, "slReflexSetOptions", g_sl.reflex_set) &&
        fn(sl::kFeatureReflex, "slReflexSleep", g_sl.reflex_sleep) && fn(sl::kFeaturePCL, "slPCLSetMarker", g_sl.marker)) {
        g_sl.reflex = true;
        LOGR("NVIDIA Reflex: available");
    } else {
        LOGR("NVIDIA Reflex: unavailable on this GPU or driver");
    }
    if (!g_sl.fg_requested) return;
    loaded = false;
    if (!g_sl.loaded || g_sl.loaded(sl::kFeatureDLSS_G, loaded) != sl::Result::eOk || !loaded) {
        LOGR("DLSS frame generation: plugin unavailable, trying another generator");
        return;
    }
    r = g_sl.supported(sl::kFeatureDLSS_G, ai);
    if (r != sl::Result::eOk) {
        LOGR("DLSS frame generation: not supported on this GPU or driver (%d)", int(r));
        return;
    }
    if (!g_sl.reflex || !fn(sl::kFeatureDLSS_G, "slDLSSGSetOptions", g_sl.fg_set) ||
        !fn(sl::kFeatureDLSS_G, "slDLSSGGetState", g_sl.fg_get)) {
        LOGW("DLSS frame generation: Streamline lacks its functions (or Reflex, which it needs)");
        return;
    }
    if (!ReflexApply(1, 0)) {
        LOGW("DLSS frame generation: Reflex won't start, frame generation stays off");
        return;
    }
    sl::DLSSGState st{};
    sl::ViewportHandle view(0u);
    if (g_sl.fg_get(view, st, nullptr) == sl::Result::eOk) {
        g_sl.fg_max = std::max(1u, st.numFramesToGenerateMax);
        g_sl.fg_vsync = st.bIsVsyncSupportAvailable == sl::Boolean::eTrue;
    }
    // dlssg_for_sm86 is optional. Observe the package Windows loaded at process start.
    // Never enable a feature that Streamline did not report as supported.
    auto ini = ExeDir() / L"dlssg_sm86.ini";
    std::error_code ec;
    if (std::filesystem::is_regular_file(ini, ec) && GetPrivateProfileIntW(L"General", L"Enabled", 1, ini.c_str())) {
        wchar_t path[MAX_PATH]{};
        bool loaded_local = false;
        for (auto name : {L"version.dll", L"winmm.dll", L"dbghelp.dll", L"dinput8.dll", L"dxgi.dll", L"d3d12.dll"}) {
            HMODULE module = GetModuleHandleW(name);
            if (module && GetModuleFileNameW(module, path, MAX_PATH) &&
                std::filesystem::equivalent(path, ExeDir() / name, ec)) {
                loaded_local = true;
                break;
            }
        }
        if (loaded_local && std::filesystem::is_regular_file(ExeDir() / L"dlssg_sm86/backend/sm86_backend.dll", ec)) {
            UINT limit = GetPrivateProfileIntW(L"FrameGeneration", L"MaxGeneratedFrames", 3, ini.c_str());
            g_sl.fg_max = std::min(g_sl.fg_max, std::clamp(limit, 1u, 5u));
            LOGR("dlssg_for_sm86: local proxy detected, INI limit %u generated frames", limit);
        } else LOGR("dlssg_for_sm86: INI present but package incomplete or proxy not loaded");
    }
    g_sl.fg = true;
    LOGR("DLSS frame generation: available, up to %ux, Reflex low latency on, VSync %s", g_sl.fg_max + 1,
         g_sl.fg_vsync ? "supported" : "not supported with it");
}

void ShutdownStreamline() {
    if (g_sl.up && g_sl.shutdown) g_sl.shutdown();
    g_sl.up = g_sl.device = false;
}

bool StreamlineActive() { return g_sl.device; }

bool StreamlineUpgrade(void** iface) {
    if (!g_sl.device || !g_sl.upgrade || !iface || !*iface) return false;
    void* p = *iface;
    if (g_sl.upgrade(&p) != sl::Result::eOk || !p) return false;
    *iface = p;
    return true;
}

namespace {

sl::float4x4 SlMatrix(const float* m) {  // rows acting on column vectors to Streamline's rows acting on row vectors
    sl::float4x4 o;
    for (int r = 0; r < 4; r++) o.setRow(r, sl::float4(m[0 * 4 + r], m[1 * 4 + r], m[2 * 4 + r], m[3 * 4 + r]));
    return o;
}

// SR runs before the guest HUD. FG learns about disappearing bars only
// at presentation. Separate viewport IDs let each submit constants once
// on the same frame token without overwriting the other feature's history.
constexpr uint32_t kSrView = 1;
bool SetConstants(const UpscaleInputs& in, const sl::FrameToken& token, const sl::ViewportHandle& view) {
    sl::Constants c{};
    Camera cam = Decompose(in.vp);
    // view to clip in Streamline's convention (row vector x matrix)
    float p[16] = {cam.p00, 0, 0, 0, 0, cam.p11, 0, 0, 0, 0, cam.a, cam.b, 0, 0, 1, 0};
    float ip[16], ivp[16], cur_to_prev[16], prev_to_cur[16], iprev[16];
    Inverse(p, ip);
    Inverse(in.vp, ivp);
    Mul(in.prev_vp, ivp, cur_to_prev);
    if (Inverse(in.prev_vp, iprev)) Mul(in.vp, iprev, prev_to_cur);
    else std::memcpy(prev_to_cur, cur_to_prev, sizeof(p));
    float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    c.cameraViewToClip = SlMatrix(p);
    c.clipToCameraView = SlMatrix(ip);
    c.clipToLensClip = SlMatrix(id);
    c.clipToPrevClip = SlMatrix(cur_to_prev);
    c.prevClipToClip = SlMatrix(prev_to_cur);
    float sx, sy;
    JitterSign(sx, sy);
    c.jitterOffset = sl::float2(in.jitter[0] * sx, in.jitter[1] * sy);
    c.mvecScale = sl::float2(1.0f / float(in.render_w), 1.0f / float(in.render_h));
    c.cameraPinholeOffset = sl::float2(0, 0);
    c.cameraPos = sl::float3(in.eye[0], in.eye[1], in.eye[2]);
    c.cameraUp = sl::float3(cam.up[0], cam.up[1], cam.up[2]);
    c.cameraRight = sl::float3(cam.right[0], cam.right[1], cam.right[2]);
    c.cameraFwd = sl::float3(cam.fwd[0], cam.fwd[1], cam.fwd[2]);
    c.cameraNear = cam.near_z;
    c.cameraFar = cam.far_z;
    c.cameraFOV = cam.fov;
    c.cameraAspectRatio = float(in.out_w) / float(in.out_h);
    c.motionVectorsInvalidValue = sl::INVALID_FLOAT;
    c.depthInverted = sl::Boolean::eTrue;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = in.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.orthographicProjection = sl::Boolean::eFalse;
    c.motionVectorsDilated = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;
    if (g_sl.constants(c, token, view) != sl::Result::eOk) return false;
    return true;
}

sl::DLSSMode DlssMode(const std::string& q) {
    if (q == "native") return sl::DLSSMode::eDLAA;
    if (q == "balanced") return sl::DLSSMode::eBalanced;
    if (q == "performance") return sl::DLSSMode::eMaxPerformance;
    if (q == "ultra_performance") return sl::DLSSMode::eUltraPerformance;
    return sl::DLSSMode::eMaxQuality;
}
sl::DLSSOptions DlssOptions(const std::string& q, uint32_t ow, uint32_t oh) {
    sl::DLSSOptions o{};
    o.mode = DlssMode(q);
    o.outputWidth = ow;
    o.outputHeight = oh;
    o.colorBuffersHDR = sl::Boolean::eFalse; // DLSS runs before HDR10 presentation conversion
    o.useAutoExposure = sl::Boolean::eTrue; // no scene exposure texture is supplied
    return o;
}
bool DlssOptimal(IDXGIAdapter1* adapter, const sl::DLSSOptions& o, sl::DLSSOptimalSettings& opt) {
    if (!g_sl.device || !adapter || !o.outputWidth || !o.outputHeight) return false;
    DXGI_ADAPTER_DESC1 ad{};
    if (FAILED(adapter->GetDesc1(&ad))) return false;
    sl::AdapterInfo ai{};
    ai.deviceLUID = reinterpret_cast<uint8_t*>(&ad.AdapterLuid);
    ai.deviceLUIDSizeInBytes = sizeof(ad.AdapterLuid);
    if (g_sl.supported(sl::kFeatureDLSS, ai) != sl::Result::eOk) return false;
    void* f = nullptr;
    if (g_sl.function(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", f) != sl::Result::eOk || !f) return false;
    auto r = reinterpret_cast<PFun_slDLSSGetOptimalSettings*>(f)(o, opt);
    if (r != sl::Result::eOk) {
        LOGW("DLSS: optimal settings query failed (%d)", int(r));
        return false;
    }
    if (o.mode == sl::DLSSMode::eDLAA) {
        opt.optimalRenderWidth = o.outputWidth;
        opt.optimalRenderHeight = o.outputHeight;
    }
    return opt.optimalRenderWidth && opt.optimalRenderHeight &&
           opt.optimalRenderWidth <= o.outputWidth && opt.optimalRenderHeight <= o.outputHeight;
}

class Dlss final : public Upscaler {
public:
    static std::unique_ptr<Upscaler> Make(const UpscalerDesc& d) {
        sl::DLSSOptions o = DlssOptions(d.quality, d.out_w, d.out_h);
        sl::DLSSOptimalSettings opt{};
        if (!DlssOptimal(d.adapter, o, opt)) return nullptr;
        if (d.render_w != opt.optimalRenderWidth || d.render_h != opt.optimalRenderHeight) {
            LOGW("DLSS: refusing mismatched input %ux%u (SDK expects %ux%u)", d.render_w, d.render_h,
                 opt.optimalRenderWidth, opt.optimalRenderHeight);
            return nullptr;
        }
        void* f = nullptr;
        if (g_sl.function(sl::kFeatureDLSS, "slDLSSSetOptions", f) != sl::Result::eOk || !f) return nullptr;
        auto u = std::make_unique<Dlss>();
        u->set_options_ = reinterpret_cast<PFun_slDLSSSetOptions*>(f);
        u->mode_ = o.mode;
        u->options_ = o;
        // Current Streamline DLSS does not support the deprecated sharpness field.
        u->rw_ = d.render_w; u->rh_ = d.render_h;
        // MakeUp runs during loading when possible. Configure SR here rather than
        // waiting for the first cinematic's Evaluate. If refused, Evaluate retries.
        sl::ViewportHandle view(kSrView);
        u->configured_ = u->set_options_(view, u->options_) == sl::Result::eOk;
        return u;
    }
    UpscalerKind Kind() const override { return UpscalerKind::Dlss; }
    const char* Name() const override { return mode_ == sl::DLSSMode::eDLAA ? "DLAA" : "DLSS"; }

    ~Dlss() override {
        // The backend drains its queue before replacing the upscaler.
        if (configured_ && g_sl.device) {
            sl::ViewportHandle view(kSrView);
            auto off = options_;
            off.mode = sl::DLSSMode::eOff;
            set_options_(view, off);
            if (g_sl.free) g_sl.free(sl::kFeatureDLSS, view);
        }
    }
    bool Evaluate(const UpscaleInputs& in) override {
        if (in.render_w != rw_ || in.render_h != rh_ || in.out_w != options_.outputWidth ||
            in.out_h != options_.outputHeight) return false;
        sl::FrameToken* token = Token(in.frame);
        if (!token) return false;
        sl::ViewportHandle view(kSrView);
        if (!configured_) {
            auto r = set_options_(view, options_);
            if (r != sl::Result::eOk) { if (!failed_++) LOGW("DLSS: options refused (%d)", int(r)); return false; }
            configured_ = true;
        }
        if (!SetConstants(in, *token, view)) return false;

        constexpr uint32_t kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        sl::Resource color(sl::ResourceType::eTex2d, in.color, kRead);
        sl::Resource depth(sl::ResourceType::eTex2d, in.depth, kRead);
        sl::Resource motion(sl::ResourceType::eTex2d, in.motion, kRead);
        sl::Resource out(sl::ResourceType::eTex2d, in.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        sl::Extent re{0, 0, in.render_w, in.render_h};
        sl::Extent oe{0, 0, in.out_w, in.out_h};
        sl::Resource reactive(sl::ResourceType::eTex2d, in.reactive, kRead);
        sl::ResourceTag tags[] = {
            sl::ResourceTag(&color, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &re),
            sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &re),
            sl::ResourceTag(&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &re),
            sl::ResourceTag(&out, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &oe),
            // the effects drawn before the upscale (smoke, fire volumes): DLSS leans on this frame's colour there
            sl::ResourceTag(&reactive, sl::kBufferTypeBiasCurrentColorHint, sl::ResourceLifecycle::eValidUntilEvaluate, &re),
        };
        if (g_sl.tag(*token, view, tags, in.reactive ? 5u : 4u, in.cl) != sl::Result::eOk) return false;
        const sl::BaseStructure* inputs[] = {&view};
        sl::Result r = g_sl.evaluate(sl::kFeatureDLSS, *token, inputs, 1, in.cl);
        if (r != sl::Result::eOk) {
            if (!failed_++) LOGW("DLSS: evaluate failed (%d)", int(r));
            return false;
        }
        return true;
    }

private:
    PFun_slDLSSSetOptions* set_options_ = nullptr;
    sl::DLSSMode mode_ = sl::DLSSMode::eMaxQuality;
    sl::DLSSOptions options_{};
    uint32_t rw_ = 0, rh_ = 0;
    bool configured_ = false;
    uint32_t failed_ = 0;
};

}  // namespace

bool DlssRenderSize(IDXGIAdapter1* adapter, const std::string& quality, uint32_t ow, uint32_t oh,
                    uint32_t& rw, uint32_t& rh) {
    sl::DLSSOptimalSettings opt{};
    if (!DlssOptimal(adapter, DlssOptions(quality, ow, oh), opt)) return false;
    rw = opt.optimalRenderWidth; rh = opt.optimalRenderHeight;
    return true;
}

bool DlssgAvailable() { return g_sl.fg; }

uint32_t DlssgFrames(const std::string& setting) {
    return RequestedFrames(setting, g_sl.fg_max);
}

bool ReflexAvailable() { return g_sl.reflex; }

bool ReflexApply(uint32_t mode, uint32_t fps) {
    if (!g_sl.reflex || !g_sl.reflex_set) return false;
    sl::ReflexMode m = mode >= 2 ? sl::ReflexMode::eLowLatencyWithBoost
                     : mode == 1 ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eOff;
    uint32_t us = mode && fps ? 1000000u / fps : 0;
    if (g_sl.reflex_set_once && m == g_sl.reflex_mode && us == g_sl.reflex_limit_us) return true;
    // set only on a change, like the Anti-Lag 2 SDK asks of its state: Streamline passes each call to the driver
    sl::ReflexOptions ro{};
    ro.mode = m;
    ro.frameLimitUs = us;
    if (g_sl.reflex_set(ro) != sl::Result::eOk) {
        LOG_FIRST(4, "NVIDIA Reflex: mode %u, limit %u fps refused", mode, fps);
        return false;
    }
    g_sl.reflex_set_once = true;
    g_sl.reflex_mode = m;
    g_sl.reflex_limit_us = us;
    LOGI("NVIDIA Reflex: %s%s, frame limiter %u fps", mode ? "on" : "off", mode >= 2 ? " + Boost" : "", us ? fps : 0);
    return true;
}

void ReflexMarker(FrameMarker m, uint32_t frame) {
    if (!g_sl.reflex) return;
    sl::FrameToken* t = Token(frame);
    if (!t) return;
    static const sl::PCLMarker kMarker[] = {sl::PCLMarker::eSimulationStart,   sl::PCLMarker::eSimulationEnd,
                                            sl::PCLMarker::eRenderSubmitStart, sl::PCLMarker::eRenderSubmitEnd,
                                            sl::PCLMarker::ePresentStart,      sl::PCLMarker::ePresentEnd};
    g_sl.marker(kMarker[int(m)], *t);
}

void ReflexSleep(uint32_t frame) {
    if (!g_sl.reflex) return;
    // off, Reflex's sleep does nothing; the markers still feed the PC latency statistics
    if (g_sl.reflex_mode != sl::ReflexMode::eOff)
        if (sl::FrameToken* t = Token(frame)) g_sl.reflex_sleep(*t);
    ReflexMarker(FrameMarker::SimulationStart, frame);
}


bool DlssgFrame(const FrameGenInputs* in) {
    if (!g_sl.fg) return false;
    sl::ViewportHandle view(0u);
    if (!in) {
        if (g_sl.fg_on) {
            sl::DLSSGOptions o = g_sl.fg_opt;
            o.mode = sl::DLSSGMode::eOff;
            g_sl.fg_set(view, o);
            g_sl.fg_on = false;
            LOGI("DLSS frame generation: off for now");
        }
        return false;
    }
    sl::FrameToken* t = Token(in->frame);
    if (!t) return false;
    if (!SetConstants(in->cam, *t, view)) return false;
    sl::DLSSGOptions o{};
    o.mode = sl::DLSSGMode::eOn;
    o.numFramesToGenerate = in->frames;
    // the resources stay while it is off: menus and loading screens turn it off and on
    o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    o.numBackBuffers = 0;
    o.mvecDepthWidth = in->render_w;
    o.mvecDepthHeight = in->render_h;
    o.colorWidth = in->bb_w;
    o.colorHeight = in->bb_h;
    o.colorBufferFormat = in->bb_fmt;
    o.hudLessBufferFormat = in->bb_fmt;
    o.mvecBufferFormat = DXGI_FORMAT_R16G16_FLOAT;
    o.depthBufferFormat = DXGI_FORMAT_R32_FLOAT;
    auto same = [](const sl::DLSSGOptions& a, const sl::DLSSGOptions& b) {
        return a.numFramesToGenerate == b.numFramesToGenerate && a.mvecDepthWidth == b.mvecDepthWidth &&
               a.mvecDepthHeight == b.mvecDepthHeight && a.colorWidth == b.colorWidth &&
               a.colorHeight == b.colorHeight && a.colorBufferFormat == b.colorBufferFormat;
    };
    if (!g_sl.fg_on || !same(o, g_sl.fg_opt)) {
        sl::Result r = g_sl.fg_set(view, o);
        if (r != sl::Result::eOk) {
            if (g_sl.fg_fails++ < 4) LOGW("DLSS frame generation: options refused (%d)", int(r));
            return false;
        }
        LOGR("DLSS frame generation: on, %ux, the world's depth and motion at %ux%u, the frame %ux%u%s", in->frames + 1,
             in->render_w, in->render_h, in->bb_w, in->bb_h, in->bb_fmt == DXGI_FORMAT_R10G10B10A2_UNORM ? " HDR10" : "");
        g_sl.fg_opt = o;
        g_sl.fg_on = true;
    }
    constexpr uint32_t kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    sl::Resource depth(sl::ResourceType::eTex2d, in->depth, kRead);
    sl::Resource motion(sl::ResourceType::eTex2d, in->motion, kRead);
    sl::Resource hudless(sl::ResourceType::eTex2d, in->hudless, kRead);
    sl::Extent re{0, 0, in->render_w, in->render_h};
    sl::Extent box{in->box.top, in->box.left, in->box.right - in->box.left, in->box.bottom - in->box.top};
    sl::ResourceTag tags[] = {
        sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &re),
        sl::ResourceTag(&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &re),
        sl::ResourceTag(&hudless, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &box),
        // the game's frame inside the backbuffer (bars at its sides stay as they are)
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &box),
    };
    sl::Result r = g_sl.tag(*t, view, tags, 4, in->cl);
    if (r != sl::Result::eOk) {
        if (g_sl.fg_fails++ < 4) LOGW("DLSS frame generation: inputs refused (%d)", int(r));
        return false;
    }
    return true;
}

bool DlssgVsyncOk() { return g_sl.fg_vsync; }

void DlssgState(uint32_t& presented, uint32_t& status, uint32_t& max_frames) {
    presented = status = 0;
    max_frames = g_sl.fg_max;
    if (!g_sl.fg) return;
    sl::DLSSGState st{};
    sl::ViewportHandle view(0u);
    if (g_sl.fg_get(view, st, nullptr) != sl::Result::eOk) return;
    presented = st.numFramesActuallyPresented;
    status = uint32_t(st.status);
}
#else
void StreamlineBeforeDevice(uint32_t, const std::string&, bool) {}
void StreamlineSetDevice(ID3D12Device*, IDXGIAdapter1*) {}
void ShutdownStreamline() {}
bool StreamlineActive() { return false; }
bool StreamlineUpgrade(void**) { return false; }
bool DlssRenderSize(IDXGIAdapter1*, const std::string&, uint32_t, uint32_t, uint32_t&, uint32_t&) { return false; }
bool DlssgAvailable() { return false; }
uint32_t DlssgFrames(const std::string&) { return 0; }
bool ReflexAvailable() { return false; }
bool ReflexApply(uint32_t, uint32_t) { return false; }
void ReflexMarker(FrameMarker, uint32_t) {}
void ReflexSleep(uint32_t) {}
bool DlssgFrame(const FrameGenInputs*) { return false; }
bool DlssgVsyncOk() { return false; }
void DlssgState(uint32_t& p, uint32_t& s, uint32_t& m) { p = s = m = 0; }
#endif

// ---------------------------------------------------------------------------------------------------------------------
// FSR through the FidelityFX API
#if XBE_HAVE_FIDELITYFX
namespace {

class Fsr final : public Upscaler {
public:
    static std::unique_ptr<Upscaler> Make(const UpscalerDesc& d) {
        HMODULE m = LoadBeside(L"amd_fidelityfx_loader_dx12.dll");
        if (!m) return nullptr;
        auto u = std::make_unique<Fsr>();
        u->create_ = Proc<PfnFfxCreateContext>(m, "ffxCreateContext");
        u->destroy_ = Proc<PfnFfxDestroyContext>(m, "ffxDestroyContext");
        u->dispatch_ = Proc<PfnFfxDispatch>(m, "ffxDispatch");
        u->query_ = Proc<PfnFfxQuery>(m, "ffxQuery");
        if (!u->create_ || !u->destroy_ || !u->dispatch_) return nullptr;
        ffxCreateBackendDX12Desc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = d.device;
        ffxCreateContextDescUpscale cd{};
        cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        cd.header.pNext = &backend.header;
        // the colour is the game's display referred sRGB; depth is 1 near to 0 far
        cd.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
        cd.maxRenderSize = {d.render_w, d.render_h};
        cd.maxUpscaleSize = {d.out_w, d.out_h};
        cd.fpMessage = [](uint32_t type, const wchar_t* msg) {
            if (type == FFX_API_MESSAGE_TYPE_ERROR) LOGE("FSR: %ls", msg);
        };
        ffxReturnCode_t r = u->create_(&u->ctx_, &cd.header, nullptr);
        if (r != FFX_API_RETURN_OK) {
            LOGW("FSR: context failed (%u)", r);
            return nullptr;
        }
        u->version_ = "FSR";
        if (u->query_) {
            uint64_t id = 0;
            const char* name = nullptr;
            ffxQueryGetProviderVersion q{};
            q.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (u->query_(&u->ctx_, &q.header) == FFX_API_RETURN_OK) {
                id = q.versionId;
                name = q.versionName;
            }
            if (name) u->version_ = std::string("FSR ") + name;
            (void)id;
        }
        return u;
    }
    ~Fsr() override {
        if (ctx_ && destroy_) destroy_(&ctx_, nullptr);
    }
    UpscalerKind Kind() const override { return UpscalerKind::Fsr; }
    const char* Name() const override { return version_.c_str(); }

    bool Evaluate(const UpscaleInputs& in) override {
        ffxDispatchDescUpscale d{};
        d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        d.commandList = in.cl;
        d.color = ffxApiGetResourceDX12(in.color, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        d.depth = ffxApiGetResourceDX12(in.depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        d.motionVectors = ffxApiGetResourceDX12(in.motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        d.exposure = ffxApiGetResourceDX12(nullptr);
        d.reactive = in.reactive ? ffxApiGetResourceDX12(in.reactive, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ)
                                 : ffxApiGetResourceDX12(nullptr);
        d.transparencyAndComposition = ffxApiGetResourceDX12(nullptr);
        d.output = ffxApiGetResourceDX12(in.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        float sx, sy;
        JitterSign(sx, sy);
        d.jitterOffset = {in.jitter[0] * sx, in.jitter[1] * sy};
        d.motionVectorScale = {1.0f, 1.0f};  // already in render pixels
        d.renderSize = {in.render_w, in.render_h};
        d.upscaleSize = {in.out_w, in.out_h};
        d.enableSharpening = in.sharpness > 0;
        d.sharpness = in.sharpness;
        d.frameTimeDelta = in.dt_ms;
        d.preExposure = 1.0f;
        d.reset = in.reset;
        Camera cam = Decompose(in.vp);
        // inverted depth: near and far swap places for FSR
        d.cameraNear = cam.far_z;
        d.cameraFar = cam.near_z;
        d.cameraFovAngleVertical = cam.fov;
        d.viewSpaceToMetersFactor = 1.0f;
        ffxReturnCode_t r = dispatch_(&ctx_, &d.header);
        if (r != FFX_API_RETURN_OK) {
            if (!failed_++) LOGW("FSR: dispatch failed (%u)", r);
            return false;
        }
        return true;
    }

private:
    PfnFfxCreateContext create_ = nullptr;
    PfnFfxDestroyContext destroy_ = nullptr;
    PfnFfxDispatch dispatch_ = nullptr;
    PfnFfxQuery query_ = nullptr;
    ffxContext ctx_ = nullptr;
    std::string version_;
    uint32_t failed_ = 0;
};

}  // namespace
#endif

// ---------------------------------------------------------------------------------------------------------------------
// XeSS
#if XBE_HAVE_XESS
namespace {

class Xess final : public Upscaler {
public:
    static std::unique_ptr<Upscaler> Make(const UpscalerDesc& d) {
        HMODULE m = LoadBeside(L"libxess.dll");
        if (!m) return nullptr;
        auto u = std::make_unique<Xess>();
        auto create = Proc<decltype(&xessD3D12CreateContext)>(m, "xessD3D12CreateContext");
        auto init = Proc<decltype(&xessD3D12Init)>(m, "xessD3D12Init");
        auto version = Proc<decltype(&xessGetVersion)>(m, "xessGetVersion");
        u->execute_ = Proc<decltype(&xessD3D12Execute)>(m, "xessD3D12Execute");
        u->destroy_ = Proc<decltype(&xessDestroyContext)>(m, "xessDestroyContext");
        if (!create || !init || !u->execute_ || !u->destroy_) return nullptr;
        if (create(d.device, &u->ctx_) != XESS_RESULT_SUCCESS) {
            LOGW("XeSS: context failed");
            return nullptr;
        }
        xess_d3d12_init_params_t p{};
        p.outputResolution = {d.out_w, d.out_h};
        p.qualitySetting = Quality(d.quality);
        // the responsive pixel mask: the effects drawn before the upscale (UpscaleInputs::reactive, always given)
        p.initFlags = XESS_INIT_FLAG_INVERTED_DEPTH | XESS_INIT_FLAG_LDR_INPUT_COLOR | XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;
        xess_result_t r = init(u->ctx_, &p);
        if (r != XESS_RESULT_SUCCESS) {
            LOGW("XeSS: init failed (%d)", int(r));
            return nullptr;
        }
        xess_version_t v{};
        if (version && version(&v) == XESS_RESULT_SUCCESS)
            u->name_ = "XeSS " + std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
        return u;
    }
    ~Xess() override {
        if (ctx_ && destroy_) destroy_(ctx_);
    }
    UpscalerKind Kind() const override { return UpscalerKind::Xess; }
    const char* Name() const override { return name_.c_str(); }

    bool Evaluate(const UpscaleInputs& in) override {
        if (!in.reactive) return false;  // made with the responsive pixel mask: it needs one
        xess_d3d12_execute_params_t e{};
        e.pColorTexture = in.color;
        e.pVelocityTexture = in.motion;
        e.pDepthTexture = in.depth;
        e.pResponsivePixelMaskTexture = in.reactive;  // made with XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK: one each frame
        e.pOutputTexture = in.output;
        float sx, sy;
        JitterSign(sx, sy);
        e.jitterOffsetX = in.jitter[0] * sx;
        e.jitterOffsetY = in.jitter[1] * sy;
        e.exposureScale = 1.0f;
        e.resetHistory = in.reset ? 1 : 0;
        e.inputWidth = in.render_w;
        e.inputHeight = in.render_h;
        xess_result_t r = execute_(ctx_, in.cl, &e);
        if (r != XESS_RESULT_SUCCESS) {
            if (!failed_++) LOGW("XeSS: execute failed (%d)", int(r));
            return false;
        }
        return true;
    }

private:
    static xess_quality_settings_t Quality(const std::string& q) {
        if (q == "native") return XESS_QUALITY_SETTING_AA;
        if (q == "balanced") return XESS_QUALITY_SETTING_BALANCED;
        if (q == "performance") return XESS_QUALITY_SETTING_PERFORMANCE;
        if (q == "ultra_performance") return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
        return XESS_QUALITY_SETTING_QUALITY;
    }
    decltype(&xessD3D12Execute) execute_ = nullptr;
    decltype(&xessDestroyContext) destroy_ = nullptr;
    xess_context_handle_t ctx_ = nullptr;
    std::string name_ = "XeSS";
    uint32_t failed_ = 0;
};

}  // namespace
#endif

std::unique_ptr<Upscaler> MakeUpscaler(const UpscalerDesc& d) {
    if (d.want == "off") return nullptr;
    auto make = [&](UpscalerKind k) -> std::unique_ptr<Upscaler> {
        switch (k) {
#if XBE_HAVE_STREAMLINE
            case UpscalerKind::Dlss: return Dlss::Make(d);
#endif
#if XBE_HAVE_FIDELITYFX
            case UpscalerKind::Fsr: return Fsr::Make(d);
#endif
#if XBE_HAVE_XESS
            case UpscalerKind::Xess: return Xess::Make(d);
#endif
            default: return nullptr;
        }
    };
    UpscalerKind first = UpscalerKind::Fsr;
    if (d.want == "dlss") first = UpscalerKind::Dlss;
    else if (d.want == "xess") first = UpscalerKind::Xess;
    else if (d.want == "fsr") first = UpscalerKind::Fsr;
    else if (d.vendor == 0x10DE) first = UpscalerKind::Dlss;
    else if (d.vendor == 0x8086) first = UpscalerKind::Xess;
    if (auto u = make(first)) return u;
    // the one asked for can't run here: the others, DLSS only on NVIDIA
    for (UpscalerKind k : {UpscalerKind::Dlss, UpscalerKind::Fsr, UpscalerKind::Xess}) {
        if (k == first || (k == UpscalerKind::Dlss && d.vendor != 0x10DE)) continue;
        if (auto u = make(k)) {
            LOGR("upscaler: %s is unavailable, using %s", d.want.c_str(), u->Name());
            return u;
        }
    }
    return nullptr;
}

}  // namespace gpu
