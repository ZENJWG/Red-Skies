#pragma once
// The shared effects volume of the Red Skies particle system (docs/PARTICLES.md): the smoke, fire, dust, mist and spray
// of every effect put into one sparse volume in the world, lit once and marched once a pixel, whatever overlaps. (Each
// puff marched by itself, ten over one another cost ten marches of the same pixels.)
//
// A frame, all on the GPU (shaders/particles):
//   SparseVolumeAllocateCS  each soft particle the simulation listed (gpu_particles A_VOL) written down as a blob, the
//                           bricks it reaches marked and given places in the atlas, each brick's blobs linked
//   SparseVolumeInjectCS    each brick's samples: the smoke, its colour, the fire and its heat, all blobs summed
//   VolumeLightingCS        the light at each sample: the sun through the volume, the sky, lamps, blasts, fire's glow
//   VolumeIntegrateCS       the tiles' near and far (the empty sky skipped), then the march at a reduced size
//   VolumeTemporalCS        the march's noise averaged over frames
//   VolumeUpsamplePS        drawn into the blended particles' moments and layer, so spray, sparks' smoke and the volume
//                           hide each other rightly
// It holds nothing of the renderer: the device, a command list and a few callbacks (Host) are all it is given, so
// tools/particle_validation runs it without the game, under the D3D12 debug layer.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

namespace gpu {

class VolumeFx {
public:
    template <class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    static constexpr uint32_t kLevels = 8, kSide = 64, kTable = kSide * kSide * kSide, kAtlas = 128;
    static constexpr uint32_t kMaxBricks = 4096, kMaxNodes = 262144, kMaxBlobs = 16384;
    static constexpr uint32_t kListArg = 128;  // the particles' count for the volume in their arguments (A_VOL)
    struct Upload { void* cpu = nullptr; D3D12_GPU_VIRTUAL_ADDRESS gpu = 0; };
    struct Slots { D3D12_CPU_DESCRIPTOR_HANDLE cpu{}; D3D12_GPU_DESCRIPTOR_HANDLE gpu{}; };
    struct Host {
        ID3D12Device* dev = nullptr;
        uint32_t inc = 0;  // the bound view heap's step
        std::function<ID3DBlob*(const char* part, const char* entry, const char* model)> compile;  // a kVolume shader
        std::function<Upload(uint64_t bytes)> upload;                     // for this frame, 256 aligned
        std::function<Slots(uint32_t n)> slots;                           // of the bound view heap, for this frame
        std::function<void(ComPtr<ID3D12Resource>)> retire;               // kept until the GPU is done with it
        std::function<void(const char* text)> log;
    };
    // an effect put in by the CPU, beside the particles' own: a ribbon trail's length, a fluid's box (the shaders' Blob)
    struct Blob {
        float pos[3], r;
        float alb[3], ext;
        float seed, life, cool, bias;
        uint32_t kind;
        float reach;
        float pad[2];
        // a trail's length alone (fx_ribbons.h; cool, bias and pad[0] its half axis, life and seed the smoke at its two
        // ends, pad[1] its lumps' size when it was new): where each end was born, and its radius now
        float c0[4], c1[4];
    };
    static_assert(sizeof(Blob) == 96);
    struct Quality {
        float scale = 0.5f;     // the march's size against the output's
        float steps = 24;       // march steps
        float detail = 9.0f;    // cells across a puff's radius
        float light_steps = 5;  // toward the sun
        bool fresh_light = false;  // all of the light worked out each frame, none kept from the last
        float cell = 0.15f;     // the finest cell, units
        uint32_t bricks = kMaxBricks;
    };
    // the sparse fluid's last two steps, to be drawn with the rest (sparse_fluid.h View)
    struct Fluid {
        bool on = false;
        ID3D12Resource* state[2] = {};  // readable: soot, heat, fuel, what burns
        D3D12_GPU_VIRTUAL_ADDRESS table[2] = {}, bricks = 0, args = 0;
        float cell[2] = {}, dim[3] = {}, between = 1;
        int32_t lo[2][2][3] = {};  // the step's before, then the last's; by grid
    };
    struct Frame {
        Fluid fluid;
        D3D12_GPU_VIRTUAL_ADDRESS mp = 0;      // the particles' constants (ParticleConstants.hlsl) at the layer's size
        const float* vp = nullptr;             // world to clip, rows
        const float* eye = nullptr;
        ID3D12Resource* depth = nullptr;       // readable by any shader
        DXGI_FORMAT depth_fmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        ID3D12Resource* noise[2] = {};         // the baked noise (ParticleNoiseCS)
        D3D12_GPU_VIRTUAL_ADDRESS parts = 0, lists = 0, counts = 0;  // 0: no particles, the extra blobs alone
        uint32_t list_first = 0, list_max = 0;
        const std::vector<Blob>* extra = nullptr;
        uint32_t out_w = 0, out_h = 0;         // the blended layer's size
        float full_w = 0, full_h = 0;          // the output's
        bool cut = false;                      // a new view: no history
        Quality q;
    };
    // its shaders and buffers made, once; false when it cannot be (told to the log)
    bool Init(const Host& h);
    bool Ready() const { return ready_; }
    // the volume filled, lit and marched into its own target (compute; leaves the compute root signature its own)
    void Build(ID3D12GraphicsCommandList* cl, const Frame& f);
    // drawn over the bound targets: into the moments (R32F, RGBA32F, added), into the blended layer (two RGBA16F,
    // added) seen through the other particles' moments, which must not hold the volume's yet
    void DrawBlend(ID3D12GraphicsCommandList* cl, ID3D12Resource* mom0, ID3D12Resource* mom1);
    void DrawMoments(ID3D12GraphicsCommandList* cl);
    // its motion into the upscaler's (R16G16F): mp the motion pass's constants, reactive the effects' mask
    void DrawMotion(ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS mp, ID3D12Resource* reactive);
    // the bricks and blobs of a few frames ago (read back), for the budget and the log
    struct Stats { uint32_t blobs = 0, nodes = 0, bricks = 0, wanted = 0; };
    Stats Last() const { return stats_; }
    void Forget() { have_ = false; }
    uint32_t Width() const { return w_; }
    uint32_t Height() const { return h_; }

private:
    struct Res {
        ComPtr<ID3D12Resource> r;
        D3D12_RESOURCE_STATES s = D3D12_RESOURCE_STATE_COMMON;
    };
    void To(ID3D12GraphicsCommandList* cl, Res& r, D3D12_RESOURCE_STATES want);
    void Uav(ID3D12GraphicsCommandList* cl, std::initializer_list<Res*> rs);
    bool Buffer(Res& r, uint64_t bytes, bool uav, D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT);
    bool Volume(Res& r, DXGI_FORMAT f);
    bool Image(Res& r, DXGI_FORMAT f, uint32_t w, uint32_t h);
    void Srv(D3D12_CPU_DESCRIPTOR_HANDLE at, ID3D12Resource* r, DXGI_FORMAT f, bool vol);
    void Uaview(D3D12_CPU_DESCRIPTOR_HANDLE at, ID3D12Resource* r, DXGI_FORMAT f, bool vol);
    bool Fail(const char* what);
    void Draw(ID3D12GraphicsCommandList* cl, int which, ID3D12Resource* mom0, ID3D12Resource* mom1,
              D3D12_GPU_VIRTUAL_ADDRESS mp = 0);
    D3D12_GPU_DESCRIPTOR_HANDLE DrawTable(ID3D12Resource* mom0, ID3D12Resource* mom1, bool motion);

    Host host_;
    bool ready_ = false, failed_ = false, have_ = false;
    ComPtr<ID3D12RootSignature> root_, draw_root_;
    enum { kClear, kBlobs, kAlloc, kArgs, kLink, kInject, kLight, kBounds, kMarch, kTemporal, kPasses };
    ComPtr<ID3D12PipelineState> cs_[kPasses], draw_[3];
    ComPtr<ID3D12CommandSignature> dispatch_;
    Res table_[2], args_, iargs_, bricks_, nodes_, heads_, blobs_, tiles_, a_, b_, light_[2], cur_, curz_, hist_[2], read_, none_;
    uint32_t w_ = 0, h_ = 0;
    uint32_t frame_ = 0;
    int32_t lo_[kLevels][3] = {};
    float pvp_[16] = {}, peye_[3] = {};
    Frame f_;
    D3D12_GPU_VIRTUAL_ADDRESS cb_ = 0;
    uint32_t* read_map_ = nullptr;
    Stats stats_;
    float coarser_ = 1.0f;  // the detail held back while the bricks run out
};

}  // namespace gpu
