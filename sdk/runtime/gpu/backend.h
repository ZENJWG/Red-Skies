#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "gpu/state.h"

namespace gpu {

// D3DCLEAR flags as the XDK defines them
enum : uint32_t {
    kClearTarget = 0xF0,  // ARGB channels
    kClearZ = 0x01,
    kClearStencil = 0x02,
};

class Backend {
public:
    virtual ~Backend() = default;
    // the title's back buffer size, the output window may differ
    virtual bool Init(uint32_t width, uint32_t height) = 0;
    // rects: count D3DRECTs (4 x int32), null for the whole viewport
    virtual void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                       uint32_t stencil) = 0;
    // indices: the title's 16 bit indices, null for non indexed draws, then start is the first vertex
    // Render thread only. Preview queued state without touching guest resources.
    virtual bool PreviewShaders() const { return false; }
    virtual void PreviewDraw(const State&, uint32_t, uint32_t) {}
    virtual void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) = 0;
    // src_kx, src_ky: the source's guest pixels per pixel of its image, above 1 where the console's frame buffer is
    // multisampled or drawn scaled down
    virtual void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects_va,
                      uint32_t dst_points_va, float src_kx, float src_ky) = 0;
    virtual void Present(const Surface& front) = 0;
    // the CPU is about to touch this resource's memory: write GPU results back first
    virtual void Sync(uint32_t data_va, uint32_t size) = 0;
    // a lock that does not wait for the GPU (NOOVERWRITE): a result a frame or two old is what the console gives too
    virtual void SyncLate(uint32_t data_va) = 0;
    // SyncLate in two for the render thread: DeliverLate (any thread) writes the newest finished copy to guest memory,
    // false when there is none recent; RecordLate (in order with the draws) starts a copy for a later lock
    virtual bool DeliverLate(uint32_t) { return false; }
    virtual void RecordLate(uint32_t) {}
    virtual void Flush() = 0;
    // a light glow, in order with the draws (StreamGlow, gpu/post_fx.h): mode 1 the draws until mode 2 are its sprite,
    // 3 the next draw is; light (8 floats: place, colour, size, kind + 2 when it gives light) or null
    virtual void GlowMark(uint32_t /*mode*/, const float* /*light*/) {}
    virtual void HudProjection(float, float) {}
    virtual void SetGamma(const uint8_t* ramp /*3 x 256*/) = 0;
    // visibility tests: draws count passing pixels while simple[kMCountEnable / 4] is set, ClearReport zeroes the
    // count, GetReport writes it to a 16 byte report once the GPU is past those draws; without them it stays pending
    virtual void ClearReport() {}
    virtual void GetReport(uint32_t /*report*/) {}

    // the XDK's fences and busy checks against the render thread; a backend that draws at once is never behind
    virtual uint32_t Fence() { return ++fence_; }
    virtual bool FencePending(uint32_t) { return false; }
    virtual void WaitFence(uint32_t) {}
    virtual bool Busy(uint32_t /*resource*/) { return false; }
    virtual void WaitResource(uint32_t /*resource*/) {}
    // until the GPU has drawn present number n, counted from 0; any thread
    virtual void WaitGpuFrame(uint64_t /*n*/) {}

private:
    uint32_t fence_ = 0;
};

std::unique_ptr<Backend> CreateBackend();
// the same backend driven from a thread of its own: calls return once recorded
std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner);

// perf diagnostic: the title's thread recording for the render thread, and waiting on it
inline std::atomic<uint64_t> g_perf_capture_ns{0}, g_perf_wait_ns{0}, g_perf_waits{0};
inline std::atomic<uint64_t> g_perf_wait_kind_ns[6];  // read-back, resource, fence, flush, copy, next frame
inline std::atomic<uint64_t> g_perf_sync_late{0}, g_perf_sync_block{0};  // read-backs the title waited for, by cause
// frame pacing (always on, read and zeroed once a frame by the render thread's present): the render thread idle for
// want of the game's commands (the game's own work: its simulation, its loading), and the game's thread held up by
// the render thread or the GPU, by what it waited for (as g_perf_wait_kind_ns)
inline std::atomic<uint64_t> g_ft_idle_ns{0};
inline std::atomic<uint64_t> g_ft_title_wait_ns[6];

// F3: save the next frame, every draw and target, under diag::CaptureDir
inline std::atomic<bool> g_capture{false};
// F4: ray traced shadows on or off for this session
inline std::atomic<bool> g_rt_toggle{false};
// vertex programs (by the census's hash) of the game's own shadows, set by the game before boot: their draws are
// skipped while ray traced shadows are on, so a shadow map keeps its cleared, unshadowed contents
inline std::vector<uint64_t> g_rt_replaced_programs;
// F6: the modern sky (atmosphere and volumetric clouds) on or off for this session
inline std::atomic<bool> g_sky_toggle{false};
// vertex programs of the game's sky dome, set by the game before boot: while the modern sky is on, the first of their
// draws in a frame draws it in their place and all of them are skipped
inline std::vector<uint64_t> g_sky_programs;
// F11: the modern (simulated) water on or off for this session
inline std::atomic<bool> g_water_toggle{false};
// vertex programs of the game's sea, set by the game before boot: while the modern water is on, their draws near sea
// level are skipped and the first one draws the simulated ocean in their place
inline std::vector<uint64_t> g_water_programs;
// F12: the next presented frame, without the overlays, as a PNG in screenshots\ beside the exe, then an app::PostNote
inline std::atomic<bool> g_screenshot{false};
// the game's HUD hidden: its screen space (pretransformed) draws skipped while set, which the game sets each frame while
// a mission is played with its HUD option off (not over the game's own menus)
inline std::atomic<bool> g_hide_hud{false};
// Set by the game UI on the render thread. Suppress captions as well as the game's own overlays.
inline bool g_clean_view = false;
// hud_scale applies (each HUD element sized about its edge or centre): a game that can tell sets it only while the
// HUD is up (Red Skies: a mission flown, not its menus, whose pieces sized apart, a keyboard's cursor off its keys)
inline std::atomic<bool> g_hud_scaling{true};
// Guest screen coordinates, in draw order even when rendering asynchronously.
void StreamHudProjection(float x, float y);
// the game is played (not its menus, their 3D backdrops or a pause): the explosions' own effects (debris, shockwaves,
// a flash's light) are for these only, since a lamp's glow over a menu's backdrop starts like a flash (a game that can
// tell sets it each frame; Red Skies: a mission flown and not paused)
inline std::atomic<bool> g_flight{true};
// a mission is on screen (flown or paused), not the front end over its 3D backdrop: sun shadows are cast in missions
// only, since the menus' backdrops are lit by no sun of their own and a grazing one striped them with self-shadowing
inline std::atomic<bool> g_mission{true};


// A snapshot of work submitted in the last frame. A timer alone can still
// hold a previous measurement after a pass stops running.
struct RenderedEffects {
    bool sky = false, clouds = false, mist = false, fog = false, rain = false;
    bool water = false, reflections = false, raster = false, ao = false, gi = false, hiz = false;
    bool haze = false, blur = false, focus = false, bloom = false, rays = false;
    bool flare = false, exposure = false, film = false, boost = false, shockwave = false;
    bool grass = false;  // grass and moss drawn
    uint32_t blades = 0, plants = 0;  // how many, a few frames ago (gpu/vegetation.h), and how full of what was asked
    float veg_share = 1;
    uint32_t debris = 0;
    // the modern particle system (gpu_particles.h): GPU particles alive, the game's particle draws it drew in their
    // place
    uint32_t modern_particles = 0, modern_replaced = 0;
    uint32_t water_wakes = 0, air_wakes = 0, trails = 0, lights = 0;
    uint32_t meshes = 0, mapped = 0, fallback = 0, relief = 0, parallax = 0, particles = 0;
};

// Shared by the FPS overlay and settings. Published at present under g_stats_mutex.
struct FrameStats {
    RenderedEffects effects;
    float effects_ms = 0;  // Same set of measured passes as the adaptive budget.
    uint32_t out_w = 0, out_h = 0;          // the swap chain
    uint32_t world_w = 0, world_h = 0;      // the world as the upscaler took it (0: no upscaler ran lately)
    uint32_t up_w = 0, up_h = 0;            // and as it gave it back
    uint32_t foliage_draws = 0;             // animated vegetation draws in this frame
    bool up_failed = false, up_sdk_size = false;
    float up_gpu_ms = 0;
    uint32_t mesh_gpu_hits = 0, mesh_gpu_misses = 0;
    uint64_t mesh_gpu_bytes = 0;
    uint32_t effects_tier = 0;
    uint64_t rt_scene_builds=0, rt_scene_reuses=0;
    float post_gpu_ms=0, env_gpu_ms=0;
    float mesh_cpu_ms=0, rt_collect_cpu_ms=0, post_cpu_ms=0, light_gpu_ms=0, water_reflect_gpu_ms=0;
    float rt_gpu_ms = 0, gi_gpu_ms = 0, sky_gpu_ms = 0, water_gpu_ms = 0, fog_gpu_ms = 0;
    // the frame's own GPU work, the GPU's whole frame (one frame's start to the next: what runs between is the frame
    // generator's in-between frames and the present), the grass and moss, the modern particles
    float frame_gpu_ms = 0, gpu_frame_ms = 0, grass_gpu_ms = 0, particles_gpu_ms = 0;
    uint32_t draws = 0;                     // the game's draws in the last frame
    uint32_t generated = 0;                 // frame generation's frames made per rendered one (0 off)
    bool vsync = false, hdr = false;
    bool hdr_windows = false, hdr_failed = false;
    float hdr_display_peak = 0, hdr_effective_paper = 0, hdr_effective_peak = 0;
    uint64_t vram_used = 0, vram_budget = 0;  // bytes of the GPU's own memory: in use by the game, and what Windows allows
    char gpu[128] = {};
    char upscaler[48] = {};                 // the upscaler's name while it runs, else empty
    char framegen[48] = {};                 // the frame generator's while it runs
    // texture memory on the GPU, about once a second: the pack's images (and how many of the pack's files are up,
    // still decoding), and the game's own textures drawn as they are (not replaced)
    uint64_t pack_bytes = 0, game_bytes = 0;
    uint32_t pack_count = 0, pack_files = 0, pack_decoding = 0, game_count = 0;
};
inline std::mutex g_stats_mutex;
inline FrameStats g_stats;

}  // namespace gpu
