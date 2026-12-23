#pragma once
// Temporal upscalers from the GPU makers, each loaded from its DLL at run time (docs/UPSCALERS.md):
//   DLSS   NVIDIA Streamline 2 (sl.interposer.dll), manual hooking: RTX GPUs
//   FSR    AMD FidelityFX SDK 2 (amd_fidelityfx_loader_dx12.dll): FSR 4 on RDNA 4, FSR 3.1 on any DX12 GPU
//   XeSS   Intel XeSS SDK 3 (libxess.dll): XMX on Arc, DP4a (Shader Model 6.4) on other GPUs
// The renderer jitters the world's draws by Jitter(), draws its camera's motion vectors, and calls Evaluate after the
// world, before the HUD: the world's colour, depth and motion at the render size go in, the output size comes out
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <memory>
#include <string>

namespace gpu {

enum class UpscalerKind { None, Dlss, Fsr, Xess };

// per axis, output size over render size
float UpscaleRatio(const std::string& quality);
// Query the NVIDIA runtime before allocating the world render targets. False means no valid DLSS sizing.
bool DlssRenderSize(IDXGIAdapter1* adapter, const std::string& quality, uint32_t ow, uint32_t oh,
                    uint32_t& rw, uint32_t& rh);

struct UpscaleInputs {
    ID3D12GraphicsCommandList* cl;
    // colour (render size, display referred sRGB), depth (R32_FLOAT, 1 near to 0 far), motion (R16G16_FLOAT, pixels
    // from this frame's place to last frame's): in PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE
    ID3D12Resource* color;
    ID3D12Resource* depth;
    ID3D12Resource* motion;
    // how much of each pixel is effects drawn before the upscale that leave no depth or motion (R8_UNORM, render
    // size, 0 to 1; smoke, fire volumes, Effekseer): read as FSR's reactive mask, XeSS' responsive pixel mask, DLSS'
    // bias current colour hint, so their history gives way there and they do not smear. In the read state above; null
    // none (XeSS made with it needs one every frame)
    ID3D12Resource* reactive;
    ID3D12Resource* output;  // output size, UNORDERED_ACCESS
    uint32_t render_w, render_h, out_w, out_h;
    float jitter[2];  // the frame's jitter in render pixels, +x right, +y down
    bool reset;       // no history: the first frame, a cut, a size change
    float dt_ms;
    float sharpness;  // 0 to 1
    // the camera: view x projection without the jitter, last frame's, rows acting on column vectors (clip = vp x p)
    float vp[16], prev_vp[16];
    float eye[3];
    uint32_t frame;
};

class Upscaler {
public:
    virtual ~Upscaler() = default;
    virtual UpscalerKind Kind() const = 0;
    virtual const char* Name() const = 0;
    // records the upscale into in.cl; the caller binds its heaps and root signature again after
    virtual bool Evaluate(const UpscaleInputs& in) = 0;
};

struct UpscalerDesc {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    IDXGIAdapter1* adapter;
    uint32_t vendor;  // PCI vendor: 0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel
    std::string want;     // the upscaler setting
    std::string quality;  // the upscaler_quality setting
    uint32_t out_w, out_h;
    uint32_t render_w, render_h;  // the largest render size
};

// Streamline comes up before the device is made (StreamlineBeforeDevice, on an NVIDIA adapter when the settings may
// pick DLSS or ask for frame generation), then is handed the device (StreamlineSetDevice) before the device makes
// anything
void StreamlineBeforeDevice(uint32_t vendor, const std::string& want, bool frame_gen);
void StreamlineSetDevice(ID3D12Device* device, IDXGIAdapter1* adapter);
void ShutdownStreamline();
// Streamline is up: the swap chain is made through StreamlineUpgrade's proxy factory, so Streamline sees each present
bool StreamlineActive();
// *iface (a DXGI factory, D3D12 device) replaced by Streamline's proxy for it; false leaves it as it was
bool StreamlineUpgrade(void** iface);

// the setting's upscaler, else auto's choice for the vendor, else the others in turn; null when none can run
std::unique_ptr<Upscaler> MakeUpscaler(const UpscalerDesc& d);

// ---------------------------------------------------------------------------------------------------------------------
// DLSS frame generation (Streamline DLSS-G, with Reflex): one or more frames made between the game's, at the present,
// from the frame without its HUD, the depth and the motion the upscaler had. One Streamline frame token per present
// (the present count) is shared by the upscaler, the markers and the frame generation's inputs.

// DLSS-G is loaded and this GPU and driver run it
bool DlssgAvailable();
// frames generated per rendered frame for the setting ("auto" and "2x" 1, "3x" 2, "4x" 3), at most what the GPU can
uint32_t DlssgFrames(const std::string& setting);

enum class FrameMarker { SimulationStart, SimulationEnd, RenderSubmitStart, RenderSubmitEnd, PresentStart, PresentEnd };
// NVIDIA Reflex through Streamline, with DLSS-G or on its own (the low latency setting, gpu/low_latency.h)
bool ReflexAvailable();
// mode 0 off, 1 on, 2 on with Boost (the GPU's clocks kept up); fps a cap on Reflex's own frame limiter (0 none),
// held at the frame's start where Reflex already waits. Set only when it changes; true when Reflex took it
bool ReflexApply(uint32_t mode, uint32_t fps);
// Reflex's latency markers for the frame (PC latency statistics)
void ReflexMarker(FrameMarker m, uint32_t frame);
// at the start of a frame: Reflex holds the CPU so that the GPU's queue stays short, then the simulation starts
void ReflexSleep(uint32_t frame);

struct FrameGenInputs {
    ID3D12GraphicsCommandList* cl;
    uint32_t frame;
    // render size, as UpscaleInputs: PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE until the present
    ID3D12Resource* depth;
    ID3D12Resource* motion;
    uint32_t render_w, render_h;
    // the frame as presented but without its HUD: the backbuffer's size, format and colour space, PIXEL_SHADER_RESOURCE
    ID3D12Resource* hudless;
    DXGI_FORMAT bb_fmt;
    uint32_t bb_w, bb_h;
    D3D12_BOX box;     // the game's frame in the backbuffer: frame generation runs on it
    uint32_t frames;   // frames to generate per frame rendered
    UpscaleInputs cam; // the frame's camera, jitter, render size and time, as the upscaler had them
};
// before the present: on with this frame's inputs, or off (null) for a frame without a world (menus, loading) or
// before the swap chain is resized; false when DLSS-G is off after the call
bool DlssgFrame(const FrameGenInputs* in);
// DLSS-G presents with a sync interval: VSync with frame generation
bool DlssgVsyncOk();
// for the log: frames shown per rendered frame at the last present, and DLSS-G's status bits
void DlssgState(uint32_t& presented, uint32_t& status, uint32_t& max_frames);

}  // namespace gpu
