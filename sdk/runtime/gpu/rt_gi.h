#pragma once
// Ray traced ambient occlusion and one bounce diffuse global illumination (DXR 1.1 inline ray queries, SM 6.5),
// into the scene RtShadows builds each frame.
//
// After the world (right after the RT shadow pass), three full screen passes:
//  1. trace, at half resolution: each pixel's world position from depth, its normal from the depth of its neighbours,
//     one cosine weighted ray into the hemisphere. Ambient occlusion from the hit distance (inside a radius that grows
//     with distance); the bounce from the hit point: the frame's own colour there when the hit is on screen, else an
//     estimate (a grey albedo under the sun, its own shadow ray, and the ambient).
//  2. temporal, at half resolution: a depth aware 3 x 3 prefilter of the new sample, then accumulation over the last
//     frames, reprojected through last frame's View x Projection and dropped where the reprojected distance does not
//     match (disocclusion).
//  3. composite, at full resolution: a depth aware 4 x 4 upsample, then the colour target is relit: the pixel's albedo is
//     estimated from its colour and the game's lighting (sun c5, ambient c6, the RT shadow), the occluded share of the
//     ambient taken away and the bounce light added.
// The colour target is the game's (gamma encoded, before HDR and the upscalers).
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
#include <functional>
#include <unordered_map>

#include "gpu/gpu_timer.h"

namespace gpu {

struct DeviceCaps;

class RtGi {
public:
    using ReleaseFn = std::function<void(Microsoft::WRL::ComPtr<ID3D12Resource>)>;
    // false when the GPU (DXR 1.1, SM 6.5) or DXC cannot
    void WarmTargets(uint32_t w, uint32_t h, uint32_t divisor) { Ensure(w, h, divisor); }
    void WarmPipelines(DXGI_FORMAT fmt) {
        for (int pass = 0; pass < 3; ++pass) Pipeline(pass, fmt);
        if (ps_[3]) Pipeline(3, fmt);
    }
    bool Init(ID3D12Device* dev, ID3D12CommandQueue* queue, const DeviceCaps& caps, ReleaseFn release);

    struct Params {
        ID3D12Resource* sky = nullptr; // current HDR environment, valid for this frame
        ID3D12Resource* grass = nullptr; // the blades' flag (RGBA8 ground normal and coverage, PIXEL_SHADER_RESOURCE)
        float inv_vp[16];  // inverse jittered, reversed-depth VP, row major
        float vp[16];      // jittered forward View x Projection, for reprojection
        float eye[3];
        float sun[3];       // toward the sun
        float sun_col[3];   // the game's sun colour (c5) and ambient (c6)
        float ambient[3];
        float shadow = 1;   // the colour factor the RT shadow pass left in shadow; 1: no RT shadows (no sun ray)
        float ao = 1, gi = 1;  // strengths, 0 to 3
        float ao_radius = 5, gi_range = 80;  // metres
    };
    struct Views {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        UINT inc;
    };
    static constexpr uint32_t kViews = 20;  // descriptors Apply writes, in the bound shader visible heap (5 a pass)

    // the colour target, in COPY_SOURCE, before Apply
    void CopyColor(ID3D12GraphicsCommandList* cl, ID3D12Resource* colour);
    // rtv: the colour target (back in RENDER_TARGET); depth in PIXEL_SHADER_RESOURCE. frame: the present count (history
    // is kept only across consecutive frames). Leaves the list's root signature, pipeline and targets changed
    void Apply(ID3D12GraphicsCommandList* cl, uint64_t frame, const Views& views, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
               DXGI_FORMAT fmt, ID3D12Resource* depth, uint32_t w, uint32_t h, D3D12_GPU_VIRTUAL_ADDRESS tlas,
               D3D12_GPU_VIRTUAL_ADDRESS positions, D3D12_GPU_VIRTUAL_ADDRESS indices, const Params& p);
    const GpuTimer& Timer() const { return timer_; }
    ID3D12Resource* Probes(uint64_t frame) const { return have_history_ && last_frame_==frame ? probes_[cur_].res.Get() : nullptr; }
    void Reset() { have_history_ = false; }

private:
    struct Tex {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };
    static void To(ID3D12GraphicsCommandList* cl, Tex& t, D3D12_RESOURCE_STATES s);
    bool MakeTex(Tex& t, DXGI_FORMAT fmt, uint32_t w, uint32_t h, bool rt);
    bool Ensure(uint32_t w, uint32_t h, uint32_t divisor);
    ID3D12PipelineState* Pipeline(int pass, DXGI_FORMAT fmt);

    static constexpr int kSlots = 3;
    static constexpr uint32_t kCbSize = 512;
    Microsoft::WRL::ComPtr<ID3D12Device> dev_;
    ReleaseFn release_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3DBlob> vs_, ps_[4];
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> psos_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap_;  // raw, hist 0 1, meta 0 1
    UINT rtv_inc_ = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> cb_;
    uint8_t* cb_map_ = nullptr;
    uint32_t cb_slot_ = 0;
    Tex probes_[2], colour_, raw_, hist_[2], meta_[2];
    uint32_t divisor_ = 0;
    uint32_t w_ = 0, h_ = 0;  // full resolution the textures are for
    uint32_t last_options_ = 0;
    float last_ao_ = -1;
    bool have_colour_ = false, have_history_ = false;
    int cur_ = 0;
    uint64_t last_frame_ = 0;
    float prev_vp_[16] = {}, prev_eye_[3] = {};
    GpuTimer timer_;
};

}  // namespace gpu
