#pragma once
// Ray traced sun shadows: DXR 1.1 inline ray queries (Shader Model 6.5) against the frame's world geometry.
//
// The renderer hands over each opaque world draw as it is drawn: its object space positions (v0) and the World rows
// the title keeps in c14-c16. They are moved to world space on the CPU and kept by a key of the World rows and a
// sample of the draw's indices and positions (full source identity/revision for generated terrain). A draw met in kStaticFrames frames is static: once off screen it is
// kept for kRetainSeconds, so hills and buildings behind or beside the camera still cast shadows into view. A kept draw
// inside the view frustum that the game did not draw this frame (a LOD swap, a moved object) is dropped. Each frame
// the drawn and the kept are built into one bottom level acceleration structure (fast build) under a single identity
// instance. Before the frame's 2D (or at its
// present), one full screen pass reads the depth buffer, rebuilds each pixel's world position from the inverse of
// View x Projection, casts a ray toward the sun (c4) and multiplies the colour target by the shadow factor where the
// ray is blocked. The geometric normal selects the ray offset side, not the shadow strength.
//
// Alpha tested draws (trees, foliage, fences, rigging) go in a second, non-opaque instance (mask 0x02) with their
// texture coordinates and a small alpha mask of their texture (CutoutMask): the shadow ray tests the mask where it
// meets one of their triangles and passes through the cut out texels. The scene's other users (reflections, GI) trace
// only the opaque instance (mask 0x01).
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
#include <memory>
#include <unordered_map>
#include <vector>

#include "gpu/vertex.h"

namespace gpu {

namespace shards { struct Scene; struct Blocks; }
struct DeviceCaps;
struct CloudConstants;

// v0 of vertex i (after base vertex, before World) as x y z, for the formats the ray traced scene reads
bool ReadVertexPosition(const Assembled& a, uint32_t i, float out[3]);

// input register reg of vertex i as x y z w (missing lanes 0 0 0 1), for every host format the vertex assembler
// makes except packed normals; false out of the buffer
bool ReadVertexElement(const Assembled& a, int reg, uint32_t i, float out[4]);

// where an alpha tested draw's texture coordinate comes from: input register reg, two of its lanes, scaled and
// offset per lane (what the vertex program does to make oT0: a mov, mul, add or mad with constants)
struct UvMap {
    int reg = -1;  // -1: the first 2 component register (v9 first), as stored
    int lane[2] = {0, 1};
    float scale[2] = {1, 1}, offset[2] = {0, 0};
};

// an alpha tested texture's level 0 reduced to at most kSize x kSize: 255 where the alpha test keeps the texel, 0
// where it cuts it
struct CutoutMask {
    static constexpr uint32_t kSize = 512;  // the largest; app::Settings::rt_cutout_detail picks the size
    std::vector<uint8_t> alpha;  // w x h, rows top to bottom
    uint32_t w = 0, h = 0;
};

class RtShadows {
    struct Entry;
public:
    using ReleaseFn = std::function<void(Microsoft::WRL::ComPtr<ID3D12Resource>)>;
    // false when the GPU (DXR 1.1, SM 6.5) or DXC cannot; release takes resources still in flight
    void WarmBuild(ID3D12GraphicsCommandList* cl);
    bool WarmTraceTarget(uint32_t w, uint32_t h) { return EnsureTraced(w, h); }
    void WarmPipelines(DXGI_FORMAT fmt, bool soft) {
        Pipeline(fmt, 0);
        if (raster_) Pipeline(DXGI_FORMAT_UNKNOWN, 3);
        if (soft) {
            Pipeline(DXGI_FORMAT_R16G16B16A16_FLOAT, 1);
            Pipeline(fmt, 2);
        }
    }
    bool Init(ID3D12Device* dev, const DeviceCaps& caps, ReleaseFn release);

    // a world draw's triangles; world: rows 0 to 2 of its World matrix (3 x 4), acting on column vectors.
    // Returns false when its positions are in a format not read here
    // mask: an alpha tested draw's texture, whose cut out texels let the sun through (null: opaque). Such a draw
    // needs a texture coordinate the scene can read (uv; null: the first 2 component register), else it is left out
    // moved: the draw's model space positions after its vertex program moved them (3 floats a vertex), else null
    bool AddDraw(const Assembled& a, const float world[12], std::shared_ptr<const CutoutMask> mask = nullptr,
                 const UvMap* uv = nullptr, bool static_only = false,
                 const std::vector<float>* moved = nullptr);
    // world space triangles of the renderer's own this frame (the PhysX wreckage), stride floats a vertex, the place
    // first: a moving caster, replaced by the next call; never in the collision snapshot (its own bodies)
    void AddTriangles(const float* v, uint32_t verts, uint32_t stride);
    // triangles drawn this frame, the kept ones not yet counted
    size_t Triangles() const { return frame_tris_; }
    bool ShadowDrawn() const { return shadow_drawn_; }
    const char* Failure() const { return failure_; }
    void Clear();  // the next frame's draws
    // Drop CPU-retained casters after pack changes. GPU resources remain fence-owned.
    void ForgetGeometry() { cache_.clear(); }

    static constexpr uint32_t kStaticFrames = 3;     // frames a draw is met in, unchanged, before it is kept off screen
    // how long an off screen draw is kept: in seconds, not frames, which at 240 fps lasted only 7.5 s, and hills
    // behind the camera stopped casting shadows into view after a short turn
    // (app::Settings::rt_shadow_memory seconds, rt_shadow_memory_tris millions of triangles, rt_shadow_grace frames)

    struct Params {
        float inv_vp[16];  // inverse(View x Projection), row major, acting on column vectors
        float inv_depth_vp[16];  // inverse of the jittered, reversed-depth projection
        float inv_shadow_vp[16]; // same inverse, translated to camera-relative space
        float depth_vp[16];      // jittered forward projection for screen-space GI reprojection
        float sun[4];      // xyz toward the sun (normalized here), w the colour factor in shadow (0 black, 1 none)
        float eye[4];      // xyz the camera, w 1 for the debug view (XBE_RT_DEBUG)
        float vp[16];      // View x Projection, row major, acting on column vectors: what is on screen
        // soft shadows: the sun's angular radius (radians), rays a pixel, reserved, 1 on
        float soft[4] = {0, 0, 0, 0};
        // how much the modern sky leaves its distant clouds to the painted dome (a mission: 1 - the storm), so only
        // the clouds it draws as volumes shadow the world
        float dome_clouds = 0;
    };
    // builds the scene and draws the shadow over rtv (w x h). depth_srv: 3 views in the bound shader visible heap, the
    // depth target's R32 view then the modern sky's 2 noise volumes (ModernSky::WriteNoiseViews; null views when
    // there is no sky). cloud.on and cloud.shadows 1: the clouds shadow too. Leaves the list's root signature,
    // pipeline and targets changed
    // shadows false: the scene is built (for the water's reflections) and no shadow is drawn
    // traced_srv: the 4th view of the table (t5), where the soft shadows' trace is put
    void Apply(ID3D12GraphicsCommandList* cl, uint32_t slot, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt,
               D3D12_GPU_DESCRIPTOR_HANDLE depth_srv, D3D12_CPU_DESCRIPTOR_HANDLE traced_srv, uint32_t w, uint32_t h,
               const Params& p,
               const CloudConstants& cloud, bool shadows = true);

    // the scene the last Apply built, until the next Clear: its top level structure, and its world space positions
    // (3 floats a vertex) and triangle indices (uint32) as raw buffers. False when none was built
    struct Scene {
        D3D12_GPU_VIRTUAL_ADDRESS tlas, positions, indices;
    };
    UINT MirrorGeometry(Scene& out) const {
        if (!raster_ || !scene_.positions) return 0;
        out=scene_;
        return UINT(indices_.size());
    }
    bool Built(Scene& out) const {
        if (!built_) return false;
        out = scene_;
        return true;
    }

    // the static draws kept (met in kStaticFrames frames, not too old) within radius of (x, z), as world space
    // triangles, 9 floats each: the land, rocks and buildings, without the planes; for the terrain mist's height field
    struct MistSnapshot {
        std::vector<std::shared_ptr<const Entry>> meshes;
        size_t floats = 0;
        std::vector<float> Expand() const;
    };
    void CollisionScene(shards::Scene& out, const float eye[3], float distance);
    MistSnapshot SnapshotMist(float x, float z, float radius) const;
    void StaticTriangles(float x, float z, float radius, std::vector<float>& out, bool coastal = false) const;
    // diagnostics, since the last Clear; kept_ the off screen draws in the last Apply, and their triangles
    uint32_t draws_ = 0, skipped_ = 0, repeats_ = 0, kept_ = 0, cutout_draws_ = 0;
    // skipped_ by why: no texture coordinate found, a texture coordinate or a position not readable, an empty mask
    uint32_t skip_no_uv_ = 0, skip_uv_ = 0, skip_pos_ = 0, skip_mask_ = 0;
    size_t kept_tris_ = 0;
    uint32_t grace_draws_ = 0;
    uint64_t scene_reuses_ = 0, scene_builds_ = 0;
    uint64_t opaque_blas_reuses_ = 0, cutout_blas_reuses_ = 0;
    uint64_t shape_reuses_ = 0;  // moving draws rebuilt from a kept object-space shape

private:
    static constexpr int kSlots = 3;  // the renderer's frames in flight
    bool raster_ = false;
    Microsoft::WRL::ComPtr<ID3DBlob> caster_;
    Microsoft::WRL::ComPtr<ID3D12Resource> atlas_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> atlas_heap_;
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D12Resource> upload;  // positions, indices, the instance
        uint8_t* map = nullptr;
        uint64_t upload_size = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> raster_geometry;
        uint64_t raster_capacity = 0;
        // Common opaque prefix since this frame slot was last written.
        uint64_t valid_vertices = 0, valid_indices = 0, index_offset = 0;
        uint64_t scene_revision = 0, opaque_revision = 0, cutout_revision = 0, dynamic_revision = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> blas, tlas, scratch, cblas, cscratch, dblas, dscratch;
        uint64_t blas_size = 0, tlas_size = 0, scratch_size = 0, cblas_size = 0, cscratch_size = 0;
        uint64_t dblas_size = 0, dscratch_size = 0;
    };
    bool Ensure(Microsoft::WRL::ComPtr<ID3D12Resource>& r, uint64_t& have, uint64_t want, bool upload,
                D3D12_RESOURCE_STATES state);
    ID3D12PipelineState* Pipeline(DXGI_FORMAT fmt, int kind);  // kind 0 hard, 1 the soft trace, 2 the soft filter
    bool EnsureTraced(uint32_t w, uint32_t h);
    Microsoft::WRL::ComPtr<ID3D12Resource> traced_;  // R16G16B16A16_FLOAT, the trace for the filter
    D3D12_RESOURCE_STATES traced_state_ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    uint32_t traced_w_ = 0, traced_h_ = 0;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap_;

    Microsoft::WRL::ComPtr<ID3D12Device5> dev_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3DBlob> vs_, ps_, ps_trace_, ps_resolve_;
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> psos_;
    ReleaseFn release_;
    Slot slots_[kSlots];
    struct Entry {
        std::vector<float> pos;  // world space, 3 floats a vertex
        std::vector<uint32_t> idx;
        std::vector<float> uv;   // cutout draws: 2 floats a vertex
        std::shared_ptr<const CutoutMask> mask;
        std::shared_ptr<shards::Blocks> collision_blocks;
        float lo[3], hi[3];  // bounds
        uint32_t first = 0, last = 0, frames = 0;
        uint32_t last_outside = 0;  // do not extend the absolute lifetime from last
        uint64_t serial = 0;
        uint64_t lod_family = 0; // same replacement source + world transform across revisions
        bool own = false;        // AddTriangles': not the game's
    };
    uint64_t own_key_ = 0, own_serial_ = 0;
    // an entry seen in this frame, or static, off screen and not too old
    bool Keep(Entry& e, const float vp[16]);
    void Gather(const float vp[16]);

    std::unordered_map<uint64_t, std::shared_ptr<Entry>> cache_;
    // Object-space copies of meshes met under more than one World (aircraft,
    // boats, vehicles, instanced props). A moving draw is a new cache entry each
    // frame; with its shape kept it costs one transform a vertex, not a decode
    // and de-duplication of every index.
    struct Shape {
        std::vector<float> local;
        std::vector<uint32_t> idx;
        std::vector<float> uv;
        uint32_t last = 0;
    };
    std::unordered_map<uint64_t, Shape> shapes_;
    std::unordered_map<uint64_t, uint32_t> shape_seen_;  // shape key, frame first met
    static constexpr uint32_t kShapeFrames = 600;        // unused this long, a shape goes
    static constexpr size_t kShapeMaxVertices = 1u << 18;
    uint64_t entry_serial_ = 0, scene_revision_ = 0;
    std::vector<uint64_t> opaque_serials_, cutout_serials_;
    uint64_t opaque_revision_ = 0, cutout_revision_ = 0;
    // the opaque world in two parts: settled geometry (opaque_serials_, the first static_vertices_ floats and
    // static_indices_ indices) rebuilt at most every kStaticRefresh frames, and the rest (moving planes, new
    // geometry) after it in a small structure rebuilt when it changes
    static constexpr uint32_t kSettleFrames = 30, kStaticRefresh = 30;
    std::vector<uint64_t> dynamic_serials_;
    uint64_t dynamic_revision_ = 0;
    size_t static_vertices_ = 0, static_indices_ = 0;
    struct CasterRange {
        float center[3], extent[3];
        UINT first, count;
    };
    std::vector<CasterRange> casters_;
    size_t static_casters_ = 0;
    uint32_t static_frame_ = 0;
    uint32_t frame_ = 1;
    uint32_t retain_frames_ = 1800;  // kRetainSeconds at the measured frame rate
    double frame_clock_ = 0, frame_dt_ = 1.0 / 60.0;
    size_t frame_tris_ = 0;
    bool built_ = false, shadow_drawn_ = false;
    const char* failure_ = "not attempted";
    Scene scene_{};
    std::vector<float> positions_;  // this frame's scene, world space
    std::vector<uint32_t> indices_;
    // its alpha tested part: positions, indices, texture coordinates, each triangle's mask, the masks
    std::vector<float> cpos_, cuv_;
    std::vector<uint32_t> cidx_, ctri_;
    std::vector<std::shared_ptr<const CutoutMask>> masks_;
};

}  // namespace gpu
