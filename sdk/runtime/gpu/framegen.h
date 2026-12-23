#pragma once
// Frame generation from the GPU makers: frames made between the game's at the present, from the frame without its HUD,
// the world's depth and the camera's motion the upscaler had (docs/MODERN_RENDERER.md):
//   DLSS-G   NVIDIA Streamline (sl.dlss_g.dll) with Reflex: supported RTX devices; the swap chain is Streamline's
//            proxy
//   FSR FG   AMD FidelityFX SDK (amd_fidelityfx_framegeneration_dx12.dll): any DX12 GPU; the swap chain is FidelityFX's
//            frame interpolation swap chain
//   XeSS-FG  Intel XeSS SDK (libxess_fg.dll) with XeLL (libxell.dll): Arc, and other vendors' DX12 GPUs; the swap chain
//            is XeSS-FG's proxy
// Each one makes the swap chain, so the choice is made once, at start.
#include "gpu/upscaler.h"  // first: windows.h without min and max

#include <wrl/client.h>

namespace gpu {

// The settings count the rendered frame as well. Providers report only interpolated frames.
inline uint32_t RequestedFrames(const std::string& setting, uint32_t limit) {
    if (setting == "off" || !limit) return 0;
    uint32_t frames = setting.size() == 2 && setting[1] == 'x' && setting[0] >= '2' && setting[0] <= '6'
                          ? uint32_t(setting[0] - '1') : 1;
    return frames < limit ? frames : limit;
}

class FrameGen {
public:
    virtual ~FrameGen() = default;
    virtual const char* Name() const = 0;
    // frames generated per frame rendered for the frame_generation setting, at most what this one can
    virtual uint32_t Frames(const std::string& setting) const = 0;
    // latency markers and the frame's start (Reflex, XeLL), frame being the present count
    virtual void Marker(FrameMarker, uint32_t) {}
    virtual void Sleep(uint32_t) {}
    // the maker runs its own low latency (DLSS-G Reflex, XeSS-FG XeLL): Sleep and Marker are then the frame's, and
    // SetLatency sets it; the others leave it to gpu/low_latency.h
    virtual const char* LatencyName() const { return nullptr; }
    // this frame's low latency mode (0 off, 1 on, 2 with Boost; a generator may keep it on) and the rendered frame rate
    // cap for its limiter at that wait (0 none): true when its limiter holds the cap, in place of app::Pace
    virtual bool SetLatency(uint32_t, uint32_t) { return false; }
    // its limiter counts the frames shown (rendered and generated) rather than the rendered ones: SetLatency is then
    // given the rendered cap times the frames shown for each
    virtual bool LimitsShownFrames() const { return false; }
    // before the frame's commands are submitted: on with this frame's inputs, or off (null) for a frame without a world;
    // false when it is off after the call
    // Only providers that keep their allocations when disabled can benefit.
    virtual bool RetainsResources() const { return false; }
    virtual bool Frame(const FrameGenInputs* in) = 0;
    // just before the swap chain's Present
    virtual void BeforePresent(uint32_t) {}
    // before the swap chain is resized or changes format: off, its work on the swap chain done
    virtual void BeforeResize() {}
    // presents with a sync interval (VSync) while generating
    virtual bool VsyncOk() const { return true; }
    // for the log: frames shown at the last present, and the maker's own status code
    virtual void Status(uint32_t& shown, int& status) {
        shown = 0;
        status = 0;
    }
};

struct FrameGenDesc {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    IDXGIFactory2* factory;
    HWND hwnd;
    DXGI_SWAP_CHAIN_DESC1 desc;
    uint32_t vendor;            // PCI vendor
    std::string want;           // the frame_generator setting
};

// the frame generator for the settings, which made the swap chain in swap; null (swap untouched) when none can run
std::unique_ptr<FrameGen> MakeFrameGen(const FrameGenDesc& d, Microsoft::WRL::ComPtr<IDXGISwapChain1>& swap);

}  // namespace gpu
