#pragma once
// The modern sky: a physically based atmosphere (Rayleigh and Mie single scattering, a sun disk) with Nubis style
// volumetric clouds (docs/NUBIS_CLOUDS.md), drawn in place of the title's sky dome.
//
// The cloud noise (a 128^3 Perlin-Worley / Worley volume and a 32^3 Worley volume, both tiling) is made once by compute
// shaders. The sky is one full screen pass, drawn where the dome's first draw of the frame would have been: before the
// world, without depth, so everything the game draws afterwards covers it. The sun is the title's light (c4 the
// direction, c5 the colour), and the clouds' ambient light is its ambient (c6), so the sky follows each level's time of
// day. The horizon fades to the fog colour, which the game's distant terrain and sea fade to as well.
//
// The cloud density function (CloudHlsl) is shared with the ray traced shadow pass, which marches it toward the sun so
// that the clouds shadow the world.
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
#include <future>
#include <string>
#include <vector>
#include <unordered_map>

#include "gpu/gpu_timer.h"
#include "gpu/airflow.h"
#include "gpu/terrain_mist.h"
#include "gpu/weather.h"

namespace gpu {

struct DeviceCaps;

// the clouds' shape and place, the b1 constants of every pass that reads CloudHlsl
struct CloudConstants {
    float bottom, top, coverage, density;          // layer heights (game units), coverage 0 to 1, extinction a unit
    float wind_x, wind_z, weather_scale, detail_scale;  // wind offset so far (units), 1 / tile sizes
    float planet_radius, base_scale, shadows, on;  // shadows, on: 1 or 0
    float shear_x, shear_z, cirrus, cirrus_alt;    // the wind's direction (tops pushed ahead of the bases); cirrus
                                                   // coverage 0 to 1 and altitude
    // the sky only (rt_shadows takes the first 16): the level's sky (gpu/weather.h)
    float level_zenith[4];   // overhead, display rgb; how much of the modern sky's colour is the level's
    float level_horizon[4];  // at the horizon, display rgb; how dark the level's sky is
    // the sky dome (Draw fills it in): its strength (faded across a change of texture), 0, 1 with a dome texture;
    // the star texture's brightness (0 without one)
    float dome[4];
    // the terrain mist (gpu/terrain_mist.h; d3d12 fills in the amounts, Draw the field's place): the field's corner
    // x and z, 1 / its span, the mist on high ground (0 none); the highest ground, the mist's thickness above the
    // ground (units), 0, the mist lying in valleys
    float mist[8];
    // Measured cloud colour in display RGB and a flag indicating a valid palette.
    float paint[4];
};

class ModernSky {
public:
    using ReleaseFn = std::function<void(Microsoft::WRL::ComPtr<ID3D12Resource>)>;
    void WarmPipelines(DXGI_FORMAT fmt) {
        Pipeline(kHalfFormat, Pass::March);
        Pipeline(fmt, Pass::Composite);
        Pipeline(kHalfFormat, Pass::Env);
        Pipeline(fmt, Pass::Overlay);
    }
    bool Init(ID3D12Device* dev, ID3D12CommandQueue* queue, const DeviceCaps& caps, ReleaseFn release);
    bool Ready() const { return made_; }
    void ResetHistory() { have_prev_ = false; }

    // HLSL declaring Texture3D base_noise (t2), detail_noise (t3), SamplerState wrap (s0), cbuffer Cloud (b1),
    // CloudSegment(origin, direction, max) and CloudDensity(p, full)
    static const char* CloudHlsl();
    // the constants for this frame: settings, and the wind moved on by seconds
    static CloudConstants Constants(double seconds, const Weather& w);

    struct Params {
        float inv_vp[16];  // inverse(View x Projection), row major, acting on column vectors
        float eye[3];
        float sun[3];      // toward the sun (normalized here)
        float sun_col[3];  // c5, the title's colours as stored (gamma)
        float ambient[3];  // c6
        float fog[3];      // fog colour, 0 to 1
        float vp[16];      // View x Projection, row major: next frame reprojects with it
        float storm = 0;
        float strikeX = 0, strikeZ = 0, strikePower = 0;
        airflow::Volume air; // world-space aircraft/airship wakes
        // the shared air (air_field.h, R16G16B16A16_FLOAT 3D) in a state pixel shaders read, or null; its rows:
        // the grid's near corner (w a cell's size), far corner. Overlay reads the same
        ID3D12Resource* air_field = nullptr;
        float air_field_rows[8] = {};
    };
    // kViews descriptors in the shader visible heap for Draw's views
    static constexpr uint32_t kViews = 13;
    struct Views {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu;
        uint32_t inc;
    };
    // makes the noise on the first call. uav: 2 descriptors in the shader visible heap for its UAVs
    void MakeNoise(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE uav_cpu, D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu,
                   uint32_t inc);
    // 2 SRVs of the noise (t2, t3) at first and first + inc; null views when it is not made
    void WriteNoiseViews(D3D12_CPU_DESCRIPTOR_HANDLE first, uint32_t inc) const;
    // draws the sky over rtv (w x h): atmosphere and clouds at half resolution, blended with last frame's, then
    // upsampled with the sun disk. frame: the renderer's frame number. Leaves the list's root signature, pipeline
    // and targets changed
    void Draw(ID3D12GraphicsCommandList* cl, uint32_t frame, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt,
              const Views& views, uint32_t w, uint32_t h, const Params& p, const CloudConstants& cloud);
    // the sky dome: the level's own painted sky (the game's panorama, remapped to a fisheye: overhead in the middle,
    // the horizon at the rim), drawn in its own colours in place of the modern atmosphere as far as strength says,
    // under the volumetric clouds. name: what the picture is (a new name fades the old one out and makes the new one),
    // empty for none; make: fills in the fisheye (RGBA8, w x h), run on a thread of its own. strength 0 to 1; dt
    // seconds since the last call. It does not turn: fixed to the world, as the game's own sky is
    using DomeMaker = std::function<bool(std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h)>;
    bool MissionDome() const { return mission_dome_; }
    void Dome(const std::string& name, DomeMaker make, float strength, float dt);
    // the clouds' coarse density (0 to 1, CloudDensity without the detail) at a place in the world, worked out on the
    // CPU from a copy of the base noise read back once after it is made; -1 until that copy is in, or with the
    // clouds off. For the contrails: vapour behind the planes only in clouds
    float DensityAt(const float p[3], const CloudConstants& c) const;
    float MistDensityAt(const float p[3], const CloudConstants& c, float ground, float stand, float edge) const;
    const GpuTimer& Timer() const { return timer_; }
    const GpuTimer& OverlayTimer() const { return timer_overlay_; }
    // the sky around the camera (linear, R16G16B16A16_FLOAT, longitude across from -pi, latitude down from straight
    // up), in PIXEL_SHADER_RESOURCE; null unless Draw drew it in that frame
    ID3D12Resource* Env(uint32_t frame) const { return env_frame_ == frame ? env_.Get() : nullptr; }
    // the exposure Draw maps the sky's radiance to display values with: 1 - exp(-x * exposure), then gamma 2.2
    static constexpr float kExposure = 1.1f;

    // after the world, the frame Draw drew: the clouds in front of each surface and god rays, blended over rtv.
    // views: 4 descriptors, the last already the world's depth (R32 view of the reversed depth target); vp: this
    // frame's View x Projection. Leaves the list's root signature, pipeline and targets changed
    static constexpr uint32_t kOverlayViews = 9;
    void Overlay(ID3D12GraphicsCommandList* cl, uint32_t frame, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt,
                 const Views& views, uint32_t w, uint32_t h, const float vp[16],
                 const float inv_depth_vp[16], float fog_distance);

private:
    static constexpr uint32_t kSkyConstants = 56;
    static constexpr uint32_t kCbSlots = 8;
    // a slot: the cloud constants (b1's first 160 bytes), then the frame's light (SkyLight) the sky's shaders read
    // after them
    static constexpr uint32_t kCbSlotSize = 1024;
    struct SkyLight {
        float amb_mid[4], amb_cirrus[4], amb_alto[4], amb_low[4];
        float str_bot[4], str_top[4], str_cirrus[4], str_alto[4], str_low[4], str_eye[4];
    };
    static constexpr DXGI_FORMAT kHalfFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    enum class Pass : uint32_t { March = 1, Composite = 2, Overlay = 3, Env = 4 };
    static constexpr uint32_t kEnvW = 256, kEnvH = 128;
    Microsoft::WRL::ComPtr<ID3D12Resource> env_;  // in PIXEL_SHADER_RESOURCE outside Draw
    uint32_t env_frame_ = ~0u;
    ID3D12PipelineState* Pipeline(DXGI_FORMAT fmt, Pass pass);
    void NullDepthView(D3D12_CPU_DESCRIPTOR_HANDLE at) const;
    void AirFieldView(D3D12_CPU_DESCRIPTOR_HANDLE at) const;
    ID3D12Resource* air_field_ = nullptr;  // the shared air of the frame Draw drew (Params::air_field)
    struct Consts {
        float inv_vp[16], prev_x[4], prev_y[4], prev_w[4], eye[4], sun[4], sun_col[4], amb[4], fog[4], size[4],
            misc[4];
    };
    static_assert(sizeof(Consts) == kSkyConstants * 4);
    Consts c_{};  // the last Draw's, for Overlay
    D3D12_GPU_VIRTUAL_ADDRESS cb_now_ = 0;
    uint32_t cur_ = 0, drawn_frame_ = ~0u, drawn_w_ = 0, drawn_h_ = 0;
    GpuTimer timer_overlay_;
    bool MakeVolume(uint32_t size, Microsoft::WRL::ComPtr<ID3D12Resource>& r);
    bool EnsureHalf(uint32_t w, uint32_t h);
    struct Half {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    };
    Half half_[2];  // this frame's and last frame's, by frame & 1
    Half fog_;      // the march's second target: the fog's light, for the overlay (RTV 3)
    Half spare_half_[2], spare_fog_;
    uint32_t spare_w_ = 0, spare_h_ = 0;
    bool near_clouds_ = false;
    uint32_t half_w_ = 0, half_h_ = 0;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    uint32_t rtv_inc_ = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> cb_;  // the cloud constants and the frame's light, kCbSlots of kCbSlotSize
    uint8_t* cb_map_ = nullptr;
    float prev_vp_[16] = {};
    bool have_prev_ = false, had_lightning_ = false;
    bool march_fog_ = false;  // Draw's pass binds the fog target too (the march)
    uint32_t last_frame_ = 0;
    GpuTimer timer_;

    Microsoft::WRL::ComPtr<ID3D12Device> dev_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_, noise_root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> noise_pso_;
    Microsoft::WRL::ComPtr<ID3DBlob> vs_, ps_, ps_march_, ps_overlay_, ps_env_;
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> psos_;
    Microsoft::WRL::ComPtr<ID3D12Resource> base_, detail_;
    ReleaseFn release_;
    // the sky dome's textures (RGBA8 with mips, PIXEL_SHADER_RESOURCE) and their loading
    struct Picture {
        std::string name;
        uint32_t w = 0, h = 0;
        std::vector<std::vector<uint8_t>> mips;  // RGBA8, level 0 first
    };
    Microsoft::WRL::ComPtr<ID3D12Resource> dome_tex_, star_tex_;  // star_tex_: none, its view stays null
    std::string dome_name_, dome_want_, dome_loading_;
    std::future<Picture> dome_job_;
    bool mission_dome_ = false;
    float dome_fade_ = 0, dome_strength_ = 0;
    static Picture MakePicture(const std::string& name, const DomeMaker& make);
    ID3D12Resource* Upload(ID3D12GraphicsCommandList* cl, const Picture& p);
    void DomeViews(D3D12_CPU_DESCRIPTOR_HANDLE at, uint32_t inc) const;
public:
    // a new terrain mist field, uploaded by the next Draw; the field's place goes into the cloud constants from then
    void Mist(MistField f) { mist_pending_ = std::move(f), mist_new_ = true; }
    bool MistReady() const { return mist_tex_ != nullptr; }
private:
    MistField mist_pending_;
    bool mist_new_ = false;
    Microsoft::WRL::ComPtr<ID3D12Resource> mist_tex_;  // R32G32_FLOAT kN x kN, PIXEL_SHADER_RESOURCE
    float mist_place_[3] = {};                           // its corner x, z, 1 / span
    void MistView(D3D12_CPU_DESCRIPTOR_HANDLE at) const;
    void UploadMist(ID3D12GraphicsCommandList* cl);
    bool made_ = false;
    // the base noise's copy for DensityAt: read back a few frames after the copy is recorded
    Microsoft::WRL::ComPtr<ID3D12Resource> noise_rb_;
    uint32_t noise_rb_frame_ = 0, noise_rb_pitch_ = 0;
    bool noise_rb_failed_ = false;
    std::vector<uint8_t> noise_cpu_;  // 128^3 RGBA8, x fastest
    void ReadNoise(ID3D12GraphicsCommandList* cl, uint32_t frame);
    void NoiseAt(float u, float v, float w, float out[4]) const;
};

}  // namespace gpu
