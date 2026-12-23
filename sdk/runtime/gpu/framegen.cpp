#include "gpu/framegen.h"

#include "core/log.h"
#include "gpu/vendor_util.h"

#if XBE_HAVE_FIDELITYFX
#include <ffx_api.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_dx12.h>
#include <dx12/ffx_api_framegeneration_dx12.h>
#endif
#if XBE_HAVE_XESS
#include <xell/xell_d3d12.h>
#include <xess_fg/xefg_swapchain_d3d12.h>
#endif

namespace gpu {

using namespace vendor;
using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// ---------------------------------------------------------------------------------------------------------------------
// DLSS-G: Streamline's (upscaler.cpp), the swap chain made through its proxy factory
class Dlssg final : public FrameGen {
public:
    static std::unique_ptr<FrameGen> Make(const FrameGenDesc& d, ComPtr<IDXGISwapChain1>& swap) {
        if (!DlssgAvailable()) return nullptr;
        void* p = d.factory;
        d.factory->AddRef();
        if (!StreamlineUpgrade(&p)) {
            d.factory->Release();
            return nullptr;
        }
        ComPtr<IDXGIFactory2> proxy;
        proxy.Attach(static_cast<IDXGIFactory2*>(p));
        DXGI_SWAP_CHAIN_DESC1 sd = d.desc;
        if (FAILED(proxy->CreateSwapChainForHwnd(d.queue, d.hwnd, &sd, nullptr, nullptr, &swap))) return nullptr;
        LOGR("streamline: the swap chain is made through its proxy");
        return std::make_unique<Dlssg>();
    }
    const char* Name() const override { return "DLSS frame generation"; }
    uint32_t Frames(const std::string& s) const override { return DlssgFrames(s); }
    void Marker(FrameMarker m, uint32_t f) override { ReflexMarker(m, f); }
    void Sleep(uint32_t f) override { ReflexSleep(f); }
    const char* LatencyName() const override { return "NVIDIA Reflex"; }
    // DLSS-G needs Reflex on: off becomes on
    bool SetLatency(uint32_t mode, uint32_t fps) override { return ReflexApply(mode ? mode : 1, fps) && fps; }
    // with DLSS-G on, Reflex's frame limit holds the frames presented: a rendered cap of 78 given as it is held the
    // game to 39 rendered (78 shown)
    bool LimitsShownFrames() const override { return true; }
    bool RetainsResources() const override { return true; }
    bool Frame(const FrameGenInputs* in) override { return DlssgFrame(in); }
    void BeforeResize() override { DlssgFrame(nullptr); }
    bool VsyncOk() const override { return DlssgVsyncOk(); }
    void Status(uint32_t& shown, int& status) override {
        uint32_t st = 0, most = 0;
        DlssgState(shown, st, most);
        status = int(st);
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// FSR frame generation: FidelityFX's frame interpolation swap chain, and a frame generation context it calls back
#if XBE_HAVE_FIDELITYFX
class FsrFg final : public FrameGen {
public:
    static std::unique_ptr<FrameGen> Make(const FrameGenDesc& d, ComPtr<IDXGISwapChain1>& swap) {
        HMODULE m = LoadBeside(L"amd_fidelityfx_loader_dx12.dll");
        if (!m || !std::filesystem::exists(ExeDir() / L"amd_fidelityfx_framegeneration_dx12.dll")) return nullptr;
        auto u = std::make_unique<FsrFg>();
        u->create_ = Proc<PfnFfxCreateContext>(m, "ffxCreateContext");
        u->destroy_ = Proc<PfnFfxDestroyContext>(m, "ffxDestroyContext");
        u->configure_ = Proc<PfnFfxConfigure>(m, "ffxConfigure");
        u->dispatch_ = Proc<PfnFfxDispatch>(m, "ffxDispatch");
        u->query_ = Proc<PfnFfxQuery>(m, "ffxQuery");
        if (!u->create_ || !u->destroy_ || !u->configure_ || !u->dispatch_) return nullptr;
        u->device_ = d.device;
        DXGI_SWAP_CHAIN_DESC1 sd = d.desc;
        IDXGISwapChain4* sc = nullptr;
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 cd{};
        cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        cd.swapchain = &sc;
        cd.hwnd = d.hwnd;
        cd.desc = &sd;
        cd.fullscreenDesc = nullptr;
        cd.dxgiFactory = d.factory;
        cd.gameQueue = d.queue;
        ffxReturnCode_t r = u->create_(&u->swap_ctx_, &cd.header, nullptr);
        if (r != FFX_API_RETURN_OK || !sc) {
            LOGW("FSR frame generation: its swap chain failed (%u)", r);
            return nullptr;
        }
        u->swap_ = sc;
        swap.Attach(sc);  // the reference the call handed over
        LOGR("FSR frame generation: the swap chain is FidelityFX's frame interpolation swap chain");
        return u;
    }
    // the renderer keeps its swap chain to the end of the process, and FidelityFX's contexts go with it
    ~FsrFg() override = default;
    const char* Name() const override { return name_.c_str(); }
    uint32_t Frames(const std::string&) const override { return 1; }

    bool Frame(const FrameGenInputs* in) override {
        if (!in) {
            if (on_) Disable();
            return false;
        }
        bool hdr = in->bb_fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
        if (ctx_ && (in->bb_w != bb_w_ || in->bb_h != bb_h_ || in->bb_fmt != fmt_ || in->render_w != rw_ ||
                     in->render_h != rh_))
            Release();
        if (!ctx_) {
            if (failed_) return false;
            ffxCreateBackendDX12Desc backend{};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device = device_;
            ffxCreateContextDescFrameGenerationHudless hud{};
            hud.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
            hud.header.pNext = &backend.header;
            hud.hudlessBackBufferFormat = ffxApiGetSurfaceFormatDX12(in->bb_fmt);
            ffxCreateContextDescFrameGeneration cd{};
            cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
            cd.header.pNext = &hud.header;
            cd.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | (hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0);
            cd.displaySize = {in->bb_w, in->bb_h};
            cd.maxRenderSize = {in->render_w, in->render_h};
            cd.backBufferFormat = ffxApiGetSurfaceFormatDX12(in->bb_fmt);
            ffxReturnCode_t r = create_(&ctx_, &cd.header, nullptr);
            if (r != FFX_API_RETURN_OK) {
                ctx_ = nullptr;
                failed_ = true;
                LOGW("FSR frame generation: context failed (%u), frame generation stays off", r);
                return false;
            }
            bb_w_ = in->bb_w, bb_h_ = in->bb_h, fmt_ = in->bb_fmt, rw_ = in->render_w, rh_ = in->render_h;
            name_ = "FSR frame generation";
            if (query_) {
                ffxQueryGetProviderVersion q{};
                q.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
                if (query_(&ctx_, &q.header) == FFX_API_RETURN_OK && q.versionName)
                    name_ = std::string("FSR ") + q.versionName + " frame generation";
            }
            LOGR("%s: on, the world's depth and motion at %ux%u, the frame %ux%u%s", name_.c_str(), rw_, rh_, bb_w_,
                 bb_h_, hdr ? " HDR10" : "");
        }
        // the swap chain calls back at the present to generate; the HUD-less frame lets it keep the HUD sharp
        ffxConfigureDescFrameGeneration c{};
        c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        c.swapChain = swap_;
        c.presentCallback = nullptr;
        c.frameGenerationCallback = [](ffxDispatchDescFrameGeneration* p, void* user) -> ffxReturnCode_t {
            auto* self = static_cast<FsrFg*>(user);
            return self->dispatch_(&self->ctx_, &p->header);
        };
        c.frameGenerationCallbackUserContext = this;
        c.frameGenerationEnabled = true;
        c.allowAsyncWorkloads = false;
        c.HUDLessColor = ffxApiGetResourceDX12(in->hudless, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        c.flags = 0;
        c.onlyPresentGenerated = false;
        c.generationRect = {int32_t(in->box.left), int32_t(in->box.top), int32_t(in->box.right - in->box.left),
                            int32_t(in->box.bottom - in->box.top)};
        c.frameID = in->frame;
        ffxReturnCode_t r = configure_(&ctx_, &c.header);
        if (r != FFX_API_RETURN_OK) {
            if (fails_++ < 4) LOGW("FSR frame generation: configure failed (%u)", r);
            return false;
        }
        on_ = true;  // configure enabled interpolation, even if prepare below fails
        const UpscaleInputs& cam = in->cam;
        Camera cm = Decompose(cam.vp);
        float sx, sy;
        JitterSign(sx, sy);
        ffxDispatchDescFrameGenerationPrepareV2 p{};
        p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        p.frameID = in->frame;
        p.flags = 0;
        p.commandList = in->cl;
        p.renderSize = {in->render_w, in->render_h};
        p.jitterOffset = {cam.jitter[0] * sx, cam.jitter[1] * sy};
        p.motionVectorScale = {1.0f, 1.0f};  // pixels
        p.frameTimeDelta = cam.dt_ms;
        p.reset = cam.reset;
        p.cameraNear = cm.far_z;  // inverted depth: near and far swap places, as for FSR's upscaler
        p.cameraFar = cm.near_z;
        p.cameraFovAngleVertical = cm.fov;
        p.viewSpaceToMetersFactor = 1.0f;
        p.depth = ffxApiGetResourceDX12(in->depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        p.motionVectors = ffxApiGetResourceDX12(in->motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        for (int i = 0; i < 3; i++) {
            p.cameraPosition[i] = cam.eye[i];
            p.cameraUp[i] = cm.up[i];
            p.cameraRight[i] = cm.right[i];
            p.cameraForward[i] = cm.fwd[i];
        }
        r = dispatch_(&ctx_, &p.header);
        if (r != FFX_API_RETURN_OK) {
            if (fails_++ < 4) LOGW("FSR frame generation: prepare failed (%u)", r);
            return false;
        }
        last_ = r;
        return true;
    }
    void BeforeResize() override { Release(); }
    void Status(uint32_t& shown, int& status) override {
        shown = on_ ? 2 : 1;
        status = int(last_);
    }

private:
    // generation off at the swap chain, its presents done
    void Disable() {
        if (!ctx_) return;
        ffxConfigureDescFrameGeneration c{};
        c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        c.swapChain = swap_;
        c.frameGenerationEnabled = false;
        configure_(&ctx_, &c.header);
        if (swap_ctx_) {
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 w{};
            w.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            dispatch_(&swap_ctx_, &w.header);
        }
        on_ = false;
    }
    void Release() {
        if (!ctx_) return;
        Disable();
        destroy_(&ctx_, nullptr);
        ctx_ = nullptr;
    }
    PfnFfxCreateContext create_ = nullptr;
    PfnFfxDestroyContext destroy_ = nullptr;
    PfnFfxConfigure configure_ = nullptr;
    PfnFfxDispatch dispatch_ = nullptr;
    PfnFfxQuery query_ = nullptr;
    ID3D12Device* device_ = nullptr;
    // the swap chain's context lives as long as the process: the renderer holds the swap chain to the end
    ffxContext swap_ctx_ = nullptr;
    ffxContext ctx_ = nullptr;
    IDXGISwapChain4* swap_ = nullptr;
    uint32_t bb_w_ = 0, bb_h_ = 0, rw_ = 0, rh_ = 0;
    DXGI_FORMAT fmt_ = DXGI_FORMAT_UNKNOWN;
    bool on_ = false, failed_ = false;
    uint32_t fails_ = 0;
    ffxReturnCode_t last_ = 0;
    std::string name_ = "FSR frame generation";
};
#endif

// ---------------------------------------------------------------------------------------------------------------------
// XeSS-FG: XeSS-FG's proxy swap chain, with XeLL for the latency
#if XBE_HAVE_XESS
class XessFg final : public FrameGen {
public:
    static std::unique_ptr<FrameGen> Make(const FrameGenDesc& d, ComPtr<IDXGISwapChain1>& swap) {
        HMODULE fg = LoadBeside(L"libxess_fg.dll");
        HMODULE ll = LoadBeside(L"libxell.dll");
        if (!fg || !ll) return nullptr;
        auto u = std::make_unique<XessFg>();
#define XFN(m, f) u->f##_ = Proc<decltype(&::f)>(m, #f)
        XFN(fg, xefgSwapChainD3D12CreateContext);
        XFN(fg, xefgSwapChainSetLoggingCallback);
        XFN(fg, xefgSwapChainSetLatencyReduction);
        XFN(fg, xefgSwapChainD3D12InitFromSwapChainDesc);
        XFN(fg, xefgSwapChainD3D12GetSwapChainPtr);
        XFN(fg, xefgSwapChainD3D12GetInitializationParameters);
        XFN(fg, xefgSwapChainSetEnabled);
        XFN(fg, xefgSwapChainSetNumInterpolatedFrames);
        XFN(fg, xefgSwapChainD3D12TagFrameResource);
        XFN(fg, xefgSwapChainTagFrameConstants);
        XFN(fg, xefgSwapChainSetPresentId);
        XFN(fg, xefgSwapChainGetLastPresentStatus);
        XFN(fg, xefgSwapChainGetVersion);
        XFN(fg, xefgSwapChainDestroy);
        XFN(ll, xellD3D12CreateContext);
        XFN(ll, xellSetSleepMode);
        XFN(ll, xellSleep);
        XFN(ll, xellAddMarkerData);
        XFN(ll, xellDestroyContext);
#undef XFN
        if (!u->xefgSwapChainD3D12CreateContext_ || !u->xefgSwapChainSetLatencyReduction_ ||
            !u->xefgSwapChainD3D12InitFromSwapChainDesc_ || !u->xefgSwapChainD3D12GetSwapChainPtr_ ||
            !u->xefgSwapChainSetEnabled_ || !u->xefgSwapChainD3D12TagFrameResource_ ||
            !u->xefgSwapChainTagFrameConstants_ || !u->xefgSwapChainSetPresentId_ || !u->xellD3D12CreateContext_ ||
            !u->xellSetSleepMode_ || !u->xellSleep_ || !u->xellAddMarkerData_) {
            LOGW("XeSS-FG: libxess_fg.dll or libxell.dll lacks the functions this build calls");
            return nullptr;
        }
        // XeLL first: XeSS-FG's swap chain won't start without it
        if (u->xellD3D12CreateContext_(d.device, &u->xell_) != XELL_RESULT_SUCCESS || !u->xell_) {
            LOGR("XeSS-FG: XeLL won't run on this GPU or driver");
            return nullptr;
        }
        xefg_swapchain_result_t r = u->xefgSwapChainD3D12CreateContext_(d.device, &u->ctx_);
        if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS || !u->ctx_) {
            LOGR("XeSS-FG: not supported on this GPU or driver (%d)", int(r));
            u->ctx_ = nullptr;
            return nullptr;
        }
        if (u->xefgSwapChainSetLoggingCallback_)
            u->xefgSwapChainSetLoggingCallback_(
                u->ctx_, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING,
                [](const char* msg, xefg_swapchain_logging_level_t level, void*) {
                    if (level >= XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR) LOGE("XeSS-FG: %s", msg);
                    else LOGW("XeSS-FG: %s", msg);
                },
                nullptr);
        xell_sleep_params_t sp{};
        sp.bLowLatencyMode = 1;
        u->xellSetSleepMode_(u->xell_, &sp);
        u->xefgSwapChainSetLatencyReduction_(u->ctx_, u->xell_);
        xefg_swapchain_d3d12_init_params_t ip{};
        ip.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
        ip.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
        ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
        DXGI_SWAP_CHAIN_DESC1 sd = d.desc;
        r = u->xefgSwapChainD3D12InitFromSwapChainDesc_(u->ctx_, d.hwnd, &sd, nullptr, d.queue, d.factory, &ip);
        if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
            LOGW("XeSS-FG: its swap chain failed (%d)", int(r));
            return nullptr;
        }
        if (u->xefgSwapChainD3D12GetSwapChainPtr_(u->ctx_, IID_PPV_ARGS(&swap)) != XEFG_SWAPCHAIN_RESULT_SUCCESS || !swap) {
            LOGW("XeSS-FG: no swap chain");
            swap.Reset();
            return nullptr;
        }
        if (u->xefgSwapChainD3D12GetInitializationParameters_ &&
            u->xefgSwapChainD3D12GetInitializationParameters_(u->ctx_, &ip) == XEFG_SWAPCHAIN_RESULT_SUCCESS)
            u->max_ = std::max(1u, ip.maxInterpolatedFrames);
        xefg_swapchain_version_t v{};
        if (u->xefgSwapChainGetVersion_ && u->xefgSwapChainGetVersion_(&v) == XEFG_SWAPCHAIN_RESULT_SUCCESS)
            u->name_ = "XeSS-FG " + std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
        u->made_ = true;
        LOGR("%s: the swap chain is XeSS-FG's proxy, up to %ux, XeLL low latency on", u->name_.c_str(), u->max_ + 1);
        return u;
    }
    ~XessFg() override {
        // made: the renderer holds the proxy swap chain to the end, XeSS-FG and XeLL go with the process
        if (made_) return;
        if (ctx_ && xefgSwapChainDestroy_) xefgSwapChainDestroy_(ctx_);
        if (xell_ && xellDestroyContext_) xellDestroyContext_(xell_);
    }
    const char* Name() const override { return name_.c_str(); }
    uint32_t Frames(const std::string& s) const override {
        return RequestedFrames(s, max_);
    }
    void Marker(FrameMarker m, uint32_t frame) override {
        static const xell_latency_marker_type_t kMarker[] = {XELL_SIMULATION_START,   XELL_SIMULATION_END,
                                                             XELL_RENDERSUBMIT_START, XELL_RENDERSUBMIT_END,
                                                             XELL_PRESENT_START,      XELL_PRESENT_END};
        xellAddMarkerData_(xell_, frame, kMarker[int(m)]);
    }
    void Sleep(uint32_t frame) override {
        xellSleep_(xell_, frame);
        Marker(FrameMarker::SimulationStart, frame);
    }
    const char* LatencyName() const override { return "Intel XeLL"; }
    // XeSS-FG needs XeLL on; XeLL has no Boost. Its minimum interval is the cap
    bool SetLatency(uint32_t, uint32_t fps) override {
        uint32_t us = fps ? 1000000u / fps : 0;
        if (us != latency_us_ || !latency_set_) {
            xell_sleep_params_t sp{};
            sp.bLowLatencyMode = 1;
            sp.minimumIntervalUs = us;
            if (xellSetSleepMode_(xell_, &sp) != XELL_RESULT_SUCCESS) return false;
            latency_us_ = us;
            latency_set_ = true;
        }
        return fps != 0;
    }
    bool Frame(const FrameGenInputs* in) override {
        if (!in) {
            if (on_) xefgSwapChainSetEnabled_(ctx_, 0);
            on_ = false;
            return false;
        }
        if (in->frames != frames_ && xefgSwapChainSetNumInterpolatedFrames_) {
            xefgSwapChainSetNumInterpolatedFrames_(ctx_, in->frames);
            frames_ = in->frames;
        }
        auto tag = [&](xefg_swapchain_resource_type_t type, ID3D12Resource* res, uint32_t x, uint32_t y, uint32_t w,
                       uint32_t h) {
            xefg_swapchain_d3d12_resource_data_t rd{};
            rd.type = type;
            rd.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
            rd.resourceBase = {x, y};
            rd.resourceSize = {w, h};
            rd.pResource = res;
            rd.incomingState = D3D12_RESOURCE_STATES(kRead);
            return xefgSwapChainD3D12TagFrameResource_(ctx_, in->cl, in->frame, &rd);
        };
        const D3D12_BOX& b = in->box;
        uint32_t bw = b.right - b.left, bh = b.bottom - b.top;
        xefg_swapchain_result_t r = tag(XEFG_SWAPCHAIN_RES_DEPTH, in->depth, 0, 0, in->render_w, in->render_h);
        if (r >= 0) r = tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, in->motion, 0, 0, in->render_w, in->render_h);
        if (r >= 0) r = tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, in->hudless, b.left, b.top, bw, bh);
        // the game's frame inside the backbuffer: bars at its sides are copied as they are
        if (r >= 0) r = tag(XEFG_SWAPCHAIN_RES_BACKBUFFER, nullptr, b.left, b.top, bw, bh);
        if (r < 0) {
            if (fails_++ < 4) LOGW("XeSS-FG: inputs refused (%d)", int(r));
            return false;
        }
        // view and projection, row major for row vectors (DirectX), without the jitter
        const UpscaleInputs& cam = in->cam;
        Camera c = Decompose(cam.vp);
        const float* e = cam.eye;
        auto dot = [&](const float* v) { return v[0] * e[0] + v[1] * e[1] + v[2] * e[2]; };
        xefg_swapchain_frame_constant_data_t k{};
        const float view[16] = {c.right[0], c.up[0], c.fwd[0], 0, c.right[1], c.up[1], c.fwd[1], 0,
                                c.right[2], c.up[2], c.fwd[2], 0, -dot(c.right), -dot(c.up), -dot(c.fwd), 1};
        const float proj[16] = {c.p00, 0, 0, 0, 0, c.p11, 0, 0, 0, 0, c.a, 1, 0, 0, c.b, 0};
        std::memcpy(k.viewMatrix, view, sizeof(view));
        std::memcpy(k.projectionMatrix, proj, sizeof(proj));
        float sx, sy;
        JitterSign(sx, sy);
        k.jitterOffsetX = cam.jitter[0] * sx;
        k.jitterOffsetY = cam.jitter[1] * sy;
        k.motionVectorScaleX = 1.0f;  // pixels, this frame to last
        k.motionVectorScaleY = 1.0f;
        k.resetHistory = cam.reset ? 1 : 0;
        k.frameRenderTime = cam.dt_ms;
        r = xefgSwapChainTagFrameConstants_(ctx_, in->frame, &k);
        if (r < 0) {
            if (fails_++ < 4) LOGW("XeSS-FG: constants refused (%d)", int(r));
            return false;
        }
        if (!on_) {
            r = xefgSwapChainSetEnabled_(ctx_, 1);
            if (r < 0) {
                if (fails_++ < 4) LOGW("XeSS-FG: won't turn on (%d)", int(r));
                return false;
            }
            LOGR("%s: on, %ux, the world's depth and motion at %ux%u, the frame %ux%u%s", name_.c_str(),
                 in->frames + 1, in->render_w, in->render_h, in->bb_w, in->bb_h,
                 in->bb_fmt == DXGI_FORMAT_R10G10B10A2_UNORM ? " HDR10" : "");
            on_ = true;
        }
        return true;
    }
    void BeforePresent(uint32_t frame) override { xefgSwapChainSetPresentId_(ctx_, frame); }
    void BeforeResize() override { Frame(nullptr); }
    void Status(uint32_t& shown, int& status) override {
        shown = 0;
        status = 0;
        xefg_swapchain_present_status_t ps{};
        if (xefgSwapChainGetLastPresentStatus_ &&
            xefgSwapChainGetLastPresentStatus_(ctx_, &ps) == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
            shown = ps.framesPresented;
            status = int(ps.frameGenResult);
        }
    }

private:
#define XDECL(f) decltype(&::f) f##_ = nullptr
    XDECL(xefgSwapChainD3D12CreateContext);
    XDECL(xefgSwapChainSetLoggingCallback);
    XDECL(xefgSwapChainSetLatencyReduction);
    XDECL(xefgSwapChainD3D12InitFromSwapChainDesc);
    XDECL(xefgSwapChainD3D12GetSwapChainPtr);
    XDECL(xefgSwapChainD3D12GetInitializationParameters);
    XDECL(xefgSwapChainSetEnabled);
    XDECL(xefgSwapChainSetNumInterpolatedFrames);
    XDECL(xefgSwapChainD3D12TagFrameResource);
    XDECL(xefgSwapChainTagFrameConstants);
    XDECL(xefgSwapChainSetPresentId);
    XDECL(xefgSwapChainGetLastPresentStatus);
    XDECL(xefgSwapChainGetVersion);
    XDECL(xefgSwapChainDestroy);
    XDECL(xellD3D12CreateContext);
    XDECL(xellSetSleepMode);
    XDECL(xellSleep);
    XDECL(xellAddMarkerData);
    XDECL(xellDestroyContext);
#undef XDECL
    xefg_swapchain_handle_t ctx_ = nullptr;
    xell_context_handle_t xell_ = nullptr;
    uint32_t max_ = 1, frames_ = 0, fails_ = 0, latency_us_ = 0;
    bool on_ = false, made_ = false, latency_set_ = false;
    std::string name_ = "XeSS-FG";
};
#endif

}  // namespace

std::unique_ptr<FrameGen> MakeFrameGen(const FrameGenDesc& d, ComPtr<IDXGISwapChain1>& swap) {
    enum Kind { Dlss, Fsr, Xess };
    auto create = [&](Kind k) -> std::unique_ptr<FrameGen> {
        switch (k) {
            case Dlss: return Dlssg::Make(d, swap);
#if XBE_HAVE_FIDELITYFX
            case Fsr: return FsrFg::Make(d, swap);
#endif
#if XBE_HAVE_XESS
            case Xess: return XessFg::Make(d, swap);
#endif
            default: return nullptr;
        }
    };
    auto make = [&](Kind k) {
        auto generator = create(k);
        if (!generator || !swap) return std::unique_ptr<FrameGen>{};
        // DLSS super resolution still needs one Streamline Present per frame when another
        // vendor owns interpolation. DLSS-G already created its chain via the proxy factory.
        if (k != Dlss && StreamlineActive()) {
            void* chain = swap.Get();
            if (StreamlineUpgrade(&chain)) {
                swap.Detach();  // the proxy takes the original reference
                swap.Attach(static_cast<IDXGISwapChain1*>(chain));
                LOGR("streamline: tracking presents on %s", generator->Name());
            } else {
                LOGR("streamline: unable to track presents on %s", generator->Name());
            }
        }
        return generator;
    };
    Kind first = Fsr;
    if (d.want == "dlss") first = Dlss;
    else if (d.want == "xess") first = Xess;
    else if (d.want == "fsr") first = Fsr;
    else if (d.vendor == 0x10DE && DlssgAvailable()) first = Dlss;
    else if (d.vendor == 0x8086) first = Xess;
    if (auto g = make(first)) return g;
    for (Kind k : {Dlss, Fsr, Xess}) {
        if (k == first) continue;
        swap.Reset();
        if (auto g = make(k)) {
            LOGR("frame generation: %s is unavailable, using %s", d.want.c_str(), g->Name());
            return g;
        }
    }
    swap.Reset();
    LOGR("frame generation: no compatible generator, presenting rendered frames only");
    return nullptr;
}

}  // namespace gpu
