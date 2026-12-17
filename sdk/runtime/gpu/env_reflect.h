#pragma once
// Ray traced reflections in place of the game's environment maps (DXR 1.1 inline ray queries, SM 6.5).
//
// The title fakes shine with cube maps: its env vertex programs (env.h) reflect the eye ray about the normal in world
// space, or texm3x3vspec does it per pixel through a bump map, and the pixel combiners or texture stages mix that cube
// texel in, weighed by the material's own terms (an env mask in a texture's alpha, constants, a fresnel term, the
// vertex light, the fog). With RT reflections on, such a draw is made twice in one shader (PixelKey::env): once with
// the cube texel black and once white. The black one is drawn: the shine taken out. The difference is the game's
// own weight of the reflection, which goes with the reflection vector and the game's cube texel into a second target
// (kInfoFormat, the size of the world's colour target).
//
// After the world, one full screen pass: each pixel whose info is still on top (its depth unchanged) casts the
// game's reflection ray into the scene RtShadows built. A hit that is on screen and not hidden takes the frame's
// colour there; one that is not is shaded plainly (a grey albedo under the game's sun, with a shadow ray, and its
// ambient). A miss takes the sky: the modern sky's own map of it (ModernSky::Env), or a plain sky in the level's
// light without it; the game's cube map is never used. The colour is added at the game's weight.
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

namespace gpu {

struct DeviceCaps;

class EnvReflect {
public:
    using ReleaseFn = std::function<void(Microsoft::WRL::ComPtr<ID3D12Resource>)>;
    static constexpr DXGI_FORMAT kInfoFormat = DXGI_FORMAT_R32G32B32A32_UINT;
    // false when the GPU (DXR 1.1, SM 6.5) or DXC cannot
    void WarmPipelines(DXGI_FORMAT fmt) {
        Pipeline(fmt);
    }
    bool Init(ID3D12Device* dev, const DeviceCaps& caps, ReleaseFn release);

    // the info target for a w x h colour target, cleared once a frame (frame: any number that changes each frame);
    // false when it cannot be made. Its view is Rtv(), in RENDER_TARGET state after this
    bool Begin(ID3D12GraphicsCommandList* cl, uint64_t frame, uint32_t w, uint32_t h);
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv() const { return rtv_heap_->GetCPUDescriptorHandleForHeapStart(); }
    // the info was written this frame
    bool Drawn(uint64_t frame) const { return begun_ == frame && info_.res; }

    struct Params {
        float vp[16];      // View x Projection, row major, acting on column vectors
        float inv_vp[16];  // its inverse
        float eye[4];
        float sun[4];      // toward the sun
        float sun_col[4];  // the game's c5 and c6
        float ambient[4];
        float size[4];     // w, h, 1 / w, 1 / h
        float misc[4];     // x: sky given to Apply (1) or not (0), y: its exposure (ModernSky::kExposure)
    };
    static constexpr uint32_t kViews = 4;  // descriptors Apply writes in the bound shader visible heap
    struct Views {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        UINT inc;
    };
    // colour: the world's colour target, in RENDER_TARGET state (copied here first, back to RENDER_TARGET after);
    // depth in PIXEL_SHADER_RESOURCE; sky: the modern sky's map in PIXEL_SHADER_RESOURCE, or null. Leaves the list's
// root signature, pipeline and targets changed
    void Apply(ID3D12GraphicsCommandList* cl, const Views& views, ID3D12Resource* colour, D3D12_RESOURCE_STATES& colour_state,
               D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt, ID3D12Resource* depth, ID3D12Resource* sky, const Params& p,
               D3D12_GPU_VIRTUAL_ADDRESS tlas, D3D12_GPU_VIRTUAL_ADDRESS positions, D3D12_GPU_VIRTUAL_ADDRESS indices);

private:
    struct Tex {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };
    void To(ID3D12GraphicsCommandList* cl, Tex& t, D3D12_RESOURCE_STATES s);
    ID3D12PipelineState* Pipeline(DXGI_FORMAT fmt);

    Microsoft::WRL::ComPtr<ID3D12Device> dev_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3DBlob> vs_, ps_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> psos_;
    ReleaseFn release_;
    Tex info_, copy_;
    uint64_t begun_ = ~0ull;
};

}  // namespace gpu
