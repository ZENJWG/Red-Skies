#pragma once
// The modern water: an FFT ocean after Sea of Thieves (docs/SEA_OF_THIEVES_WATER.md), drawn in place of the title's
// sea.
//
// Simulation, by compute shaders each frame (Tessendorf 2001): a Phillips spectrum per cascade, made once (three
// cascades of kN x kN, each keeping its own band of wavelengths); the spectrum at time t; inverse FFTs (Stockham,
// radix 2, in group shared memory, rows then columns) of height, choppy displacement and their derivatives, two real
// fields per complex FFT; then a pass that writes each cascade's displacement and slopes and keeps its foam: injected
// where the Jacobian folds, faded and blurred with feedback each frame (Rare's foam buffer).
//
// Drawing: a camera centred grid whose cells grow geometrically to the game's draw distance, displaced by the
// cascades, drawn at the first of the sea's draws in a frame with the game's reversed depth, so the game's later
// draws, the ray traced shadows and the cloud overlay see it as they saw the old sea. Its colour follows Rare's
// paper: deep and subsurface colours blended by view angle, sun direction and a wave peak mask from the choppiness;
// Fresnel reflection of the modern sky's environment; the sun as a sphere light (Karis 2013); Jacobian foam and
// shore foam from a copy of the depth buffer; then the game's fog.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <cmath>
#include <functional>
#include <vector>
#include <unordered_map>

#include "gpu/gpu_timer.h"

namespace gpu {

struct DeviceCaps;

class ModernWater {
public:
    using ReleaseFn = std::function<void(Microsoft::WRL::ComPtr<ID3D12Resource>)>;
    bool Init(ID3D12Device* dev, ID3D12CommandQueue* queue, const DeviceCaps& caps, ReleaseFn release);
    // the sea's wind in m/s (gpu/weather.h), 0: the water_wind setting; in steps of half a metre a second, as each
    // change makes the spectrum again
    void SetWind(float mps) { wind_ = mps > 0 ? std::round(mps * 2.0f) / 2.0f : 0.0f; }

    // descriptors in the shader visible heap: kViews of them a frame
    static constexpr uint32_t kViews = 25;
    struct Views {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        uint32_t inc;
    };
    struct Params {
        float vp[16], inv_vp[16];  // View x Projection and its inverse, row major, acting on column vectors
        float eye[3];
        float sea_level;
        float sun[3], sun_col[3], ambient[3];  // c4, c5, c6 as the title keeps them
        float fog[3];                          // fog colour 0 to 1
        float fog_start, fog_end;              // linear fog by distance; end <= start: none
        double seconds;
        // wakes of what moves low over the sea (Spray::Wakes): 2 float4 each, at most kWakes
        const float* wakes = nullptr;
        uint32_t wake_count = 0;
    };
    static constexpr uint32_t kWakes = 24;
    // a copy of the game's depth before the sea, for the shore; depth in COPY_SOURCE
    void CopyDepth(ID3D12GraphicsCommandList* cl, ID3D12Resource* depth);
    // simulates the frame's ocean and draws it over rtv and dsv (the game's targets, w x h, depth reversed in
    // D32_FLOAT_S8X24_UINT, in DEPTH_WRITE). env: the modern sky's environment (ModernSky::Env) or null. Leaves the
    // list's root signatures, pipeline and targets changed
    void Draw(ID3D12GraphicsCommandList* cl, uint32_t frame, const Views& views, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
              DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dsv, uint32_t w, uint32_t h, ID3D12Resource* env,
              const Params& p);
    const GpuTimer& Timer() const { return timer_; }
    // the shore map (terrain_mist.h's ShoreField: kShoreN x kShoreN x 2 floats, ground height and distance to land,
    // its corner and cell size), uploaded at the next Draw. Until one is given the surf reads the depth buffer alone
    static constexpr uint32_t kShoreN = 1024;
    void SetShore(std::vector<float> rg, float x0, float z0, float cell);

    // ray traced reflections (DXR 1.1), after the world: Reflects() whether the GPU can. CopyColor first, with the
    // colour target in COPY_SOURCE; then Reflect over rtv (that target, back in RENDER_TARGET), with depth in
    // PIXEL_SHADER_RESOURCE. views: kReflectViews descriptors. The scene from RtShadows::Built
    static constexpr uint32_t kReflectViews = 3;
    bool Reflects() const { return refl_root_ != nullptr; }
    void CopyColor(ID3D12GraphicsCommandList* cl, ID3D12Resource* colour);
    void Reflect(ID3D12GraphicsCommandList* cl, uint32_t frame, const Views& views, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                 DXGI_FORMAT fmt, ID3D12Resource* depth, uint32_t w, uint32_t h, D3D12_GPU_VIRTUAL_ADDRESS tlas,
                 D3D12_GPU_VIRTUAL_ADDRESS positions, D3D12_GPU_VIRTUAL_ADDRESS indices);
    const GpuTimer& ReflectTimer() const { return refl_timer_; }

    static constexpr uint32_t kN = 256;        // FFT size
    static constexpr uint32_t kCascades = 3;
    static constexpr uint32_t kGrid = 384;     // grid quads across
    static constexpr float kPatch[kCascades] = {1013.0f, 229.0f, 53.0f};  // patch sizes, game units (about metres)

private:
    struct Tex {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };
    bool MakeArray(Tex& t, DXGI_FORMAT fmt, uint32_t layers);
    void To(ID3D12GraphicsCommandList* cl, Tex& t, D3D12_RESOURCE_STATES s);
    void Simulate(ID3D12GraphicsCommandList* cl, const Views& views, uint32_t& slot, double seconds);
    ID3D12PipelineState* Pipeline(DXGI_FORMAT fmt, bool swash = false);
    bool EnsureDepthCopy(ID3D12Resource* depth);
    bool EnsureCopy(Tex& t, ID3D12Resource* of);
    bool EnsureInfo(uint32_t w, uint32_t h);
    ID3D12PipelineState* ReflectPipeline(DXGI_FORMAT fmt);

    Microsoft::WRL::ComPtr<ID3D12Device> dev_;
    ReleaseFn release_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> cs_root_, root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> cs_init_, cs_time_, cs_fft_h_, cs_fft_v_, cs_assemble_;
    Microsoft::WRL::ComPtr<ID3DBlob> vs_, ps_;
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> psos_;
    Microsoft::WRL::ComPtr<ID3DBlob> swash_vs_, swash_ps_;  // the swash up the beach
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> swash_psos_;
    Tex h0_;            // RGBA32F x kCascades: h0(k), conj(h0(-k))
    Tex spec_[2];       // RGBA32F x 2 kCascades: the spectra, then (in place by ping-pong) their transforms
    Tex disp_[2];       // RGBA16F x kCascades: displacement xyz, foam; this frame's and last frame's by frame & 1
    Tex deriv_;         // RGBA16F x kCascades: height slopes x z, Jacobian, 0
    Tex depth_copy_;    // the game's depth before the sea, for the shore
    Tex shore_;         // RG32F kShoreN x kShoreN: the shore map
    Microsoft::WRL::ComPtr<ID3D12Resource> shore_up_;  // its upload buffer
    std::vector<float> shore_new_;
    bool shore_dirty_ = false, shore_have_ = false;
    float shore_x0_ = 0, shore_z0_ = 0, shore_cell_ = 5;
    float shore_next_[3] = {};  // the map waiting to be uploaded: corner, cell
    void UploadShore(ID3D12GraphicsCommandList* cl);
    bool have_depth_copy_ = false;
    float wind_ = 0;
    Tex info_;          // RGBA32F, the target's size: normal x z, reflection weight, depth where the water drew
    Tex colour_copy_;   // the frame's colour before the reflections
    bool have_colour_copy_ = false;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap_;  // the info's RTV
    Microsoft::WRL::ComPtr<ID3D12RootSignature> refl_root_;
    Microsoft::WRL::ComPtr<ID3DBlob> refl_vs_, refl_ps_;
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> refl_psos_;
    D3D12_GPU_VIRTUAL_ADDRESS cb_drawn_ = 0;  // this frame's draw constants
    uint32_t drawn_frame_ = ~0u;
    GpuTimer refl_timer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> ib_;  // the grid's indices (upload heap, never changes)
    Microsoft::WRL::ComPtr<ID3D12Resource> cb_;  // the draw's constants, kCbSlots of kCbSize
    uint8_t* cb_map_ = nullptr;
    static constexpr uint32_t kCbSlots = 8, kCbSize = 1280;
    bool made_spectrum_ = false;
    float spectrum_wind_ = -1;
    double last_seconds_ = -1;
    uint32_t sim_frame_ = 0;
    GpuTimer timer_;
};

}  // namespace gpu
