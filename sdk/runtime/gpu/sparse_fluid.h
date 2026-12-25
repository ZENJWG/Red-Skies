#pragma once
// Red Skies' own sparse fire and smoke simulation (fluid_simulation), wholly on the GPU with the renderer's device: no
// second API, no readback of its cells. shaders/particles/SparseFluid*.hlsl; drawn by the effects volume (volume_fx.h),
// whose bricks sample it, so its smoke is lit, shadowed and hidden together with every other effect's.
//
// Two grids of 64 x 64 x 64 bricks (8 x 8 x 8 cells each) round the camera, a fine one and a coarser one
// for the great blasts. Only bricks that hold smoke, heat or fuel, those they are about to flow into and those the
// sources reach exist: chosen again by the GPU each step. A step, 15 to 30 a second whatever the frame rate, the drawing
// between the last two:
//   SparseFluidAllocateCS    this step's bricks, their places and neighbours
//   SparseFluidAdvectCS      carried along by itself (MacCormack), its curl
//   SparseFluidCombustionCS  sources, fuel burning into heat, soot and swelling gas, buoyancy, cooling, eddies, wind
//   SparseFluidPressureCS    divergence, pressure (settled bricks skipped), projection, the bricks' rims
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>
#include <wrl/client.h>

#include <vector>

#include "volume_fx.h"

namespace gpu {

class SparseFluid {
public:
    template <class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    static constexpr uint32_t kDomains = 2, kSide = 64, kTable = kSide * kSide * kSide, kMaxSources = 48;
    static constexpr float kCoarser = 2.4f;  // the coarse grid's cells against the fine one's
    // what feeds it (the shaders' FSrc)
    struct Source {
        float pos[3], r;
        float vel[3], push;  // push above 0: an aircraft's wash, moving the air alone (how fast it takes hold)
        float heat, fuel, soot, seed;
        uint32_t domain;     // 0 the fine grid, 1 the coarse
        float burst;         // thrown outward, units a second
        float pad[2];
    };
    static_assert(sizeof(Source) == 64);
    struct Quality {
        uint32_t bricks = 1024;
        float rate = 30;       // steps a second
        uint32_t sweeps = 6;   // pressure passes (8 half sweeps each)
        float cell = 0.5f;     // the fine grid's
    };
    struct Frame {
        const float* eye = nullptr;
        float wind[3] = {};
        float ground = -1e6f;  // solid below
        // the static world's distance field, readable by compute (particle_sdf.h; null: none), its lowest corner, a cell's
        // width and its cells: the smoke flows round what is there
        ID3D12Resource* world = nullptr;
        float world_at[3] = {}, world_cell = 1;
        uint32_t world_size[3] = {1, 1, 1};
        float dt = 0;          // since the last frame (game time: 0 while paused)
        bool cut = false;      // a new level: all of it gone
        const std::vector<Source>* sources = nullptr;
        Quality q;
    };
    bool Init(const VolumeFx::Host& h);
    bool Ready() const { return ready_; }
    bool Live() const { return have_; }  // smoke of its own is still there
    // the steps due recorded (none most frames); what the volume draws of it (View().on false: nothing there)
    void Step(ID3D12GraphicsCommandList* cl, const Frame& f);
    VolumeFx::Fluid View() const;
    struct Stats { uint32_t bricks = 0, wanted = 0; };
    Stats Last() const { return stats_; }

private:
    struct Res {
        ComPtr<ID3D12Resource> r;
        D3D12_RESOURCE_STATES s = D3D12_RESOURCE_STATE_COMMON;
    };
    void To(ID3D12GraphicsCommandList* cl, Res& r, D3D12_RESOURCE_STATES want);
    bool Make(uint32_t bricks);
    void One(ID3D12GraphicsCommandList* cl, const Frame& f, float dt);
    bool Fail(const char* what);
    VolumeFx::Host host_;
    bool ready_ = false, failed_ = false;
    ComPtr<ID3D12RootSignature> root_;
    enum { kClear, kKeep, kSource, kAlloc, kArgs, kNear, kAdvect, kCurl, kReact, kDiv, kPress, kProject, kBorder, kPasses };
    ComPtr<ID3D12PipelineState> cs_[kPasses];
    ComPtr<ID3D12CommandSignature> dispatch_;
    Res tab_[2], args_[2], iargs_[2], bricks_[2], act_[2], pres_[2], near_, read_;
    Res s_[2], v_[2], st_, vt_, curl_;
    uint32_t cap_ = 0, dim_[3] = {}, now_ = 0, step_ = 0, idle_ = 0;
    int32_t lo_[2][kDomains][3] = {};
    float cell_[kDomains] = {}, acc_ = 0, rate_ = 30;
    double time_ = 0;
    bool have_ = false;  // the last step's is there
    uint32_t* read_map_ = nullptr;
    Stats stats_;
};

}  // namespace gpu
