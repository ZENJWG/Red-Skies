#include "gpu/low_latency.h"

#include <dxgi.h>

#include "core/log.h"
#include "gpu/vendor_util.h"

#if XBE_HAVE_ANTILAG2
#include <ffx_antilag2_dx12.h>
#endif
#if XBE_HAVE_XESS
#include <xell/xell_d3d12.h>
#endif

namespace gpu::low_latency {

using namespace vendor;

namespace {

enum class Tech { None, Reflex, AntiLag2, XeLL };

struct State {
    ID3D12Device* device = nullptr;
    uint32_t vendor = 0;
    Tech tech = Tech::None;
    bool picked = false;
    Mode mode = Mode::Off;
    uint32_t fps = 0;  // the cap the driver holds (0 none)
#if XBE_HAVE_ANTILAG2
    AMD::AntiLag2DX12::Context al2{};
#endif
#if XBE_HAVE_XESS
    xell_context_handle_t xell = nullptr;
    decltype(&::xellD3D12CreateContext) xell_create = nullptr;
    decltype(&::xellSetSleepMode) xell_mode = nullptr;
    decltype(&::xellSleep) xell_sleep = nullptr;
    decltype(&::xellAddMarkerData) xell_marker = nullptr;
    decltype(&::xellDestroyContext) xell_destroy = nullptr;
    bool xell_set = false;
    uint32_t xell_us = 0;
    bool xell_on = false;
#endif
} g;

void Pick() {
    if (g.picked || !g.device) return;
    g.picked = true;
    if (ReflexAvailable()) {
        g.tech = Tech::Reflex;
    }
#if XBE_HAVE_ANTILAG2
    // amdxc64.dll is loaded by AMD's driver with the device: S_OK means the driver has Anti-Lag 2
    else if (g.vendor == 0x1002) {
        HRESULT hr = AMD::AntiLag2DX12::Initialize(&g.al2, g.device);
        if (hr == S_OK) g.tech = Tech::AntiLag2;
        else LOGR("AMD Anti-Lag 2: unavailable (hr %08lX; it needs an RX 5000 or newer and Adrenalin 24.7.1 or later)", hr);
    }
#endif
#if XBE_HAVE_XESS
    else if (g.vendor == 0x8086) {
        if (HMODULE m = LoadBeside(L"libxell.dll")) {
            g.xell_create = Proc<decltype(&::xellD3D12CreateContext)>(m, "xellD3D12CreateContext");
            g.xell_mode = Proc<decltype(&::xellSetSleepMode)>(m, "xellSetSleepMode");
            g.xell_sleep = Proc<decltype(&::xellSleep)>(m, "xellSleep");
            g.xell_marker = Proc<decltype(&::xellAddMarkerData)>(m, "xellAddMarkerData");
            g.xell_destroy = Proc<decltype(&::xellDestroyContext)>(m, "xellDestroyContext");
            if (g.xell_create && g.xell_mode && g.xell_sleep && g.xell_marker &&
                g.xell_create(g.device, &g.xell) == XELL_RESULT_SUCCESS && g.xell)
                g.tech = Tech::XeLL;
            else LOGR("Intel XeLL: unavailable on this GPU or driver");
        }
    }
#endif
    if (g.tech != Tech::None) LOGR("low latency: %s available", Name());
    else LOGR("low latency: none on this graphics card, the frame limiter is Red Skies' own timer");
}

}  // namespace

Mode ParseMode(const std::string& s) {
    if (s == "off") return Mode::Off;
    if (s == "boost") return Mode::Boost;
    return Mode::On;
}

void Init(ID3D12Device* device, uint32_t vendor) {
    g.device = device;
    g.vendor = vendor;
}

void Shutdown() {
#if XBE_HAVE_ANTILAG2
    if (g.tech == Tech::AntiLag2) AMD::AntiLag2DX12::DeInitialize(&g.al2);
#endif
#if XBE_HAVE_XESS
    if (g.xell && g.xell_destroy) g.xell_destroy(g.xell);
    g.xell = nullptr;
#endif
    g.tech = Tech::None;
    g.picked = false;
    g.device = nullptr;
}

bool Apply(Mode mode, uint32_t fps) {
    Pick();
    g.mode = mode;
    const bool on = mode != Mode::Off;
    switch (g.tech) {
        case Tech::Reflex:
            g.fps = ReflexApply(uint32_t(mode), fps) && on ? fps : 0;
            break;
        case Tech::AntiLag2:
            // set at the next Update (the frame's Sleep), which applies it only when it changes
            g.fps = on ? fps : 0;
            break;
#if XBE_HAVE_XESS
        case Tech::XeLL: {
            uint32_t us = on && fps ? 1000000u / fps : 0;
            if (!g.xell_set || us != g.xell_us || on != g.xell_on) {
                xell_sleep_params_t sp{};
                sp.bLowLatencyMode = on ? 1 : 0;
                sp.minimumIntervalUs = us;
                if (g.xell_mode(g.xell, &sp) != XELL_RESULT_SUCCESS) {
                    g.fps = 0;
                    break;
                }
                g.xell_set = true;
                g.xell_us = us;
                g.xell_on = on;
            }
            g.fps = us ? fps : 0;
            break;
        }
#endif
        default:
            g.fps = 0;
    }
    return g.fps != 0;
}

void Sleep(uint32_t frame) {
    switch (g.tech) {
        case Tech::Reflex: ReflexSleep(frame); break;
#if XBE_HAVE_ANTILAG2
        // the SDK's Update: once a frame, before the game reads its input (here the frame's start, which the game's
        // thread follows: it waits for the render thread before its next frame); it sets the state only on a change
        case Tech::AntiLag2: AMD::AntiLag2DX12::Update(&g.al2, g.mode != Mode::Off, g.fps); break;
#endif
#if XBE_HAVE_XESS
        case Tech::XeLL:
            if (g.mode != Mode::Off) g.xell_sleep(g.xell, frame);
            Marker(FrameMarker::SimulationStart, frame);
            break;
#endif
        default: break;
    }
}

void Marker(FrameMarker m, uint32_t frame) {
    switch (g.tech) {
        case Tech::Reflex: ReflexMarker(m, frame); break;
#if XBE_HAVE_XESS
        case Tech::XeLL: {
            static const xell_latency_marker_type_t kMarker[] = {XELL_SIMULATION_START,   XELL_SIMULATION_END,
                                                                 XELL_RENDERSUBMIT_START, XELL_RENDERSUBMIT_END,
                                                                 XELL_PRESENT_START,      XELL_PRESENT_END};
            g.xell_marker(g.xell, frame, kMarker[int(m)]);
            break;
        }
#endif
        default: break;
    }
}

void EndOfFrameRendering() {
#if XBE_HAVE_ANTILAG2
    if (g.tech == Tech::AntiLag2 && g.mode != Mode::Off) AMD::AntiLag2DX12::MarkEndOfFrameRendering(&g.al2);
#endif
}

void TagSwapChain(IDXGISwapChain* swap) {
#if XBE_HAVE_ANTILAG2
    if (g.tech != Tech::AntiLag2 || !swap) return;
    // the GUID and layout FSR 3.1.1's frame interpolation swap chain reads (the Anti-Lag 2 SDK's README)
    static const GUID kAntiLag2Data = {0x5083ae5b, 0x8070, 0x4fca, {0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13}};
    struct {
        AMD::AntiLag2DX12::Context* context;
        bool enabled;
    } data{&g.al2, g.mode != Mode::Off};
    swap->SetPrivateData(kAntiLag2Data, sizeof(data), &data);
#else
    (void)swap;
#endif
}

const char* Name() {
    switch (g.tech) {
        case Tech::Reflex: return "NVIDIA Reflex";
        case Tech::AntiLag2: return "AMD Anti-Lag 2";
        case Tech::XeLL: return "Intel XeLL";
        default: return "";
    }
}

}  // namespace gpu::low_latency
