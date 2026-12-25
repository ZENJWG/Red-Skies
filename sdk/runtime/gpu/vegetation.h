#pragma once
// The vegetation of the terrain: grass of several species, ferns, flowers, shrubs, reeds, ivy and moss, placed, bent, lit
// and drawn by the GPU alone (docs/MODERN_RENDERER.md, Vegetation). AMD's mesh shader grass is where it started (its
// patches, its blades out of a curve); a frame of it now (shaders/vegetation):
//   VegetationClassifyPS     the terrain's own pixel shader writes what grows there, by the texture it is drawn with
//   VegetationHiZCS          the scene's depth halved again and again
//   VegetationFieldCS        what the frame shows of the ground kept in a field of the world round the camera (height,
//                            normal, colour, cover, class), and the steep faces' own cells; the terrain's triangles
//                            (Terrain) put their heights in before they are seen
//   VegetationWindCS, InteractionCS, DamageCS
//                            the bending: a damped spring a patch of ground under the wind, the wakes and the blasts,
//                            stepped at a set rate; flattened and burnt places last
//   GrassCanopyCS            how much sun reaches the roots
//   VegetationCullCS         the patches in range, in view, not hidden and not bare
//   VegetationScatterCS      their blades and plants, each worked out once
//   Grass*MS, FlowerMS ...   each drawn at the detail its size on the screen asks for (indirect mesh dispatches)
//   GrassLightingPS, GrassMotionPS, VegetationShadowPS
// Like the effects volume (volume_fx.h) it holds nothing of the renderer: a device, a command list and a few callbacks
// (Host), so tools/vegetation_validation runs the very same code without the game, under the D3D12 debug layer.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

namespace gpu {

class Vegetation {
public:
    template <class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    // the field: levels of a square of texels round the camera, each twice as coarse as the last
    static constexpr uint32_t kFieldN = 512, kFieldLevels = 9, kFieldBytes = 16;
    static constexpr float kFieldTexel = 0.25f;
    static constexpr uint32_t kKeep = 36, kRing = 74, kMaxRings = 12, kSurfSlots = 262144, kBlasts = 8;
    static constexpr uint32_t kMaxBlades = 786432, kMaxPatches = 65535, kMaxPlants = 65536, kLists = 10;
    static constexpr uint32_t kSimN = 256, kSimLevels = 3;
    static constexpr float kSimTexel = 0.5f;
    static constexpr DXGI_FORMAT kMaskFormat = DXGI_FORMAT_R32G32_UINT, kFlagFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    enum List : uint32_t { kNear, kMid, kFar, kMoss, kFlower, kFern, kShrub, kIvy, kReed, kShell };

    struct Upload { void* cpu = nullptr; D3D12_GPU_VIRTUAL_ADDRESS gpu = 0; ID3D12Resource* res = nullptr; uint64_t at = 0; };
    struct Slots { D3D12_CPU_DESCRIPTOR_HANDLE cpu{}; D3D12_GPU_DESCRIPTOR_HANDLE gpu{}; };
    struct Host {
        ID3D12Device* dev = nullptr;
        uint32_t inc = 0;       // the bound view heap's step
        uint32_t wake_rows = 0; // the wakes' constants
        DXGI_FORMAT depth = DXGI_FORMAT_D32_FLOAT_S8X24_UINT, depth_read = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        std::string wake_hlsl;    // airflow.h's kernel and WakeAt
        std::string noise_hlsl;   // the ground cover's mossNoise (the terrain's capture)
        // HLSL to a blob; from a worker
        std::function<ComPtr<ID3DBlob>(const std::string& src, const char* entry, const char* model)> compile;
        std::function<Upload(uint64_t bytes)> upload;        // for this frame, 256 aligned
        std::function<Slots(uint32_t n)> slots;              // of the bound view heap, for this frame
        std::function<void(ComPtr<ID3D12Resource>)> retire;  // kept until the GPU is done with it
        std::function<void(const char* text)> log;
    };
    // how it is to look (the launcher's Vegetation settings)
    struct Look {
        bool grass = true, moss = true;
        float density = 1, moss_density = 1;      // 1 = 100%
        float height = 1, moss_height = 1, width = 1, moss_width = 1, coverage = 1;
        float distance = 400, moss_distance = 60;
        float sway = 1;
        bool species = true;
        float flowers = 0.5f;                     // wildflowers and ground cover, 0 to 1
        float transmission = 1;                   // light through the blades
        bool wash = true, blasts = true, damage = true;
        int shadows = 1;                          // 0 the roots' alone, 1 the canopy's, 2 the clumps' own too
        int moss_mode = 1;                        // 0 material, 1 shells and leaves close by, 2 twice as far
        float near_px = 70, far_px = 12;          // a blade's height on screen: drawn whole above, one triangle below
        int wind_hz = 30;
        float budget_ms = 2;                      // 0: none kept to
        int season = 0;                           // 0 summer, 1 spring, 2 autumn, 3 winter
        bool work_graphs = false;                 // the culling and scatter as a work graph, where the GPU has them
    };
    struct Gust { float start, duration, power, angle; };
    struct Blast { float pos[3], size, age; };
    struct Target { ID3D12Resource* res = nullptr; D3D12_CPU_DESCRIPTOR_HANDLE view{}; DXGI_FORMAT fmt{}; };
    struct Frame {
        Look look;
        uint32_t w = 0, h = 0;
        Target color, flag, depth;           // depth's view the DSV
        ID3D12Resource* mask = nullptr;      // R32G32_UINT (vegMaskOut)
        ID3D12Resource* air = nullptr;       // the shared air (air_field.h), or none
        float air_origin[3] = {}, air_cell = 0;
        const float* vp = nullptr;           // world to clip, rows; and back
        const float* inv = nullptr;
        float eye[3] = {};
        double time = 0;                     // seconds
        uint64_t frame = 0;
        float jitter[2] = {};                // in clip space
        float pixel = 0;                     // a pixel's angle
        bool upscaling = false;
        float wind[2] = {1, 0}, wind_speed = 0, wind_variation = 0;
        Gust gusts[3] = {};
        const Blast* blasts = nullptr;
        uint32_t blast_count = 0;
        const float* wake = nullptr;         // wake_rows rows, or none
        float sun[3] = {0, 1, 0}, sun_col[3] = {1, 1, 1}, sky[3] = {.4f, .4f, .4f};
        float wetness = 0;                   // rain
        bool sea = false;
        float craft[4] = {};                 // the plane the camera follows: its place, half its span (0: none)
        float load = 1;                      // the renderer's own guard against a hung GPU: fewer blades, nearer
        float gpu_ms = 0;                    // what a frame of it took last (a few frames old), and how many it has timed
        uint32_t gpu_seen = 0;
        // a resource of the renderer's into a state (it keeps their states)
        std::function<void(ID3D12Resource*, D3D12_RESOURCE_STATES)> to;
        std::function<void(const char*)> mark;  // between the passes (the harness times them), or none
    };

    // the terrain's own triangles, for the field's heights before a place is seen
    struct TerrainMesh {
        const float* pos_uv = nullptr;       // x y z u v, in the world
        uint32_t vertices = 0;
        const uint32_t* index = nullptr;
        uint32_t indices = 0;
        uint32_t cls = 0;
        ID3D12Resource* tex = nullptr;       // kept by the caller for as long as the mesh is
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    };
    bool HasTerrain(uint64_t key) const { return terrain_.count(key) != 0; }
    void AddTerrain(ID3D12GraphicsCommandList* cl, uint64_t key, const TerrainMesh& m);
    void DropTerrain();

    // its root signature, buffers and textures; its shaders start on a worker. False when it cannot be
    bool Init(const Host& h);
    // the shaders are in and the pipelines for this target made; false until then (or for good: Failed)
    bool Ready(DXGI_FORMAT color);
    bool Failed() const { return failed_; }
    void Wait();  // for the worker (and the work graph's)
    // everything to the colour, the flag and the depth. The view heap bound is the host's; leaves its own root
    // signatures, targets and pipelines set
    bool Draw(ID3D12GraphicsCommandList* cl, const Frame& f);
    // the blades' motion into the bound R16G16F target (the caller binds it with the frame's depth), after Draw
    bool Motion(ID3D12GraphicsCommandList* cl);
    // the field for the particles that rise from it
    D3D12_GPU_VIRTUAL_ADDRESS Field(ID3D12GraphicsCommandList* cl);
    void Reset() { reset_ = true; }  // a new level, a cut
    struct Stats { uint32_t patches = 0, blades = 0, list[kLists] = {}, steep = 0, steep_kept = 0; float share = 1; uint32_t terrain = 0; bool graph = false; };
    const Stats& Last() const { return stats_; }

private:
    struct Res {
        ComPtr<ID3D12Resource> r;
        D3D12_RESOURCE_STATES s = D3D12_RESOURCE_STATE_COMMON;
    };
    struct Constants;
    enum Pass : uint32_t { kClear, kField, kCapturePut, kValid, kSurf, kSurfWrite, kHiZ, kWind, kWindSurf, kCanopy, kBegin,
                           kArgs, kCull, kCullSurf, kScatter, kPasses };
    struct Ground { ComPtr<ID3D12Resource> vb, ib; ComPtr<ID3D12Resource> tex; D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                    uint32_t vbytes = 0, indices = 0, cls = 0; float lo[3], hi[3]; };
    struct Blobs { ComPtr<ID3DBlob> cs[kPasses], ms[kLists], msm[kLists], main, edge, edgez, motion, shell, full, ground, cap_vs, cap_ps; };
    struct Set { ComPtr<ID3D12PipelineState> main[kLists], edge[kLists], edgez[kLists], ground; };
    bool Fail(const char* what);
    void DrawLists(ID3D12GraphicsCommandList* cl, int kind, Set* set);
    void To(ID3D12GraphicsCommandList* cl, Res& r, D3D12_RESOURCE_STATES want);
    void Uav(ID3D12GraphicsCommandList* cl, std::initializer_list<Res*> rs);
    bool Buffer(Res& r, uint64_t bytes, D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT);
    bool Image(Res& r, DXGI_FORMAT f, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, D3D12_RESOURCE_FLAGS fl,
               D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* clear = nullptr);
    void Compile();
    bool MakePipelines(DXGI_FORMAT color);
    ComPtr<ID3D12PipelineState> MeshPipeline(ID3DBlob* ms, ID3DBlob* ps, DXGI_FORMAT color, int kind);
    void Bind(ID3D12GraphicsCommandList* cl, bool graphics);
    void Capture(ID3D12GraphicsCommandList* cl, const Frame& f);
    void Budget(const Frame& f);

    Host host_;
    bool made_ = false, failed_ = false, reset_ = true;
    std::future<void> job_;
    Blobs blobs_;
    std::atomic<bool> compiled_{false};
    ComPtr<ID3D12RootSignature> root_, cap_root_;
    ComPtr<ID3D12PipelineState> cs_[kPasses], cap_pso_;
    std::map<DXGI_FORMAT, Set> sets_;
    ComPtr<ID3D12PipelineState> motion_[kLists];
    ComPtr<ID3D12CommandSignature> dispatch_, mesh_;
    Res field_, best_, surf_, tag_, sbest_, patches_, inst_, lists_, counts_, args_, state_, read_;
    Res sim_[2], harm_[2], canopy_, hiz_;
    Res cap_z_, cap_n_, cap_m_;
    ComPtr<ID3D12DescriptorHeap> cap_rtv_, cap_dsv_;
    uint32_t hiz_w_ = 0, hiz_h_ = 0, hiz_mips_ = 0;
    std::map<uint64_t, Ground> terrain_;
    uint32_t terrain_gen_ = 1;
    struct Window { int32_t x = INT32_MIN, z = INT32_MIN; uint32_t gen = 0; } cap_win_[kFieldLevels];
    uint32_t sim_at_ = 0, harm_at_ = 0;
    double sim_time_ = -1, prev_time_ = -1;
    float sim_eye_[2] = {}, canopy_eye_[3][2] = {};
    float prev_vp_[16] = {}, prev_eye_[3] = {};
    uint64_t prev_frame_ = ~0ull;
    uint32_t canopy_next_ = 0, canopy_have_ = 0, step_ = 0;
    float share_ = 1, last_height_ = -1;
    uint32_t seen_ = 0;
    uint32_t* read_map_ = nullptr;
    uint32_t reads_ = 0;
    Stats stats_;
    // the frame's, kept for the motion pass
    D3D12_GPU_VIRTUAL_ADDRESS cb_ = 0;
    Slots srv_{}, uav_{};
    bool drawn_ = false;
    // the work graph (vegetation_backend)
    void MakeGraph();
    ComPtr<ID3D12StateObject> graph_;
    D3D12_PROGRAM_IDENTIFIER graph_id_{};
    uint32_t graph_entry_ = 0;
    Res graph_mem_;
    bool graph_tried_ = false, graph_begun_ = false;
    std::atomic<bool> graph_ready_{false};
    std::future<void> graph_job_;
};

}  // namespace gpu
