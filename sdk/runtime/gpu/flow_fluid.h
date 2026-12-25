#pragma once
// NVIDIA Flow for the fluid simulation's boxes (gpu/particle_volume.h; nvidia_flow, docs/GUIDE.md, Particles): Flow
// 2.2 (vendor/nvflow, BSD-3; cmake/NvFlow.cmake) simulates the boxes' smoke and fire, with its combustion (fuel burning
// into heat and soot), on a Vulkan device of the same GPU beside the renderer's D3D12 one. Flow shares only Vulkan
// memory and binary semaphores, which D3D12 cannot reliably open or wait on, so its results come back by readback:
// each frame its density is sampled into every box's cells on the GPU (nvflow_export/shaders/FlowExportCS.hlsl), a
// few MB copied to readable memory, and the newest finished copy (a frame or two old) handed to the renderer, which
// uploads it into the boxes' grids and ray marches them as it does its own solver's.
//
// Without the Flow DLLs (nvflow.dll, nvflowext.dll beside the exe), a Vulkan driver, or a build without Flow
// (RS_NVFLOW), Start fails and the renderer keeps its own solver.
#include <cstdint>

namespace gpu::flow_fluid {

inline constexpr uint32_t kMaxBoxes = 2;
// Flow's channels to the ray march's: smoke to density (per world unit), temperature to the 0 to 1 the march reads
inline constexpr float kSmokeToDensity = 0.6f;
inline constexpr float kTemperatureScale = 0.5f;  // ours = 1 - exp(-kTemperatureScale * Flow's): its burning 3 near 0.8

// one box this frame, as the renderer placed it (the same boxes its own solver would simulate)
struct Box {
    bool live = false;
    bool explosion = false;
    bool feeding = false;      // its source emits this frame
    uint64_t gen = 0;          // changes when the box is given a new source (its layer cleared)
    float centre[3] = {};      // the source's middle
    float lo[3] = {};          // the box's low corner
    float box = 0;             // its size
    float size = 0;            // the source's size (its emitter's diameter)
    float wind[3] = {};        // the wind carrying it (units a second)
};

// a finished export: n cells a side a box, each a half2 (smoke low, temperature high), box after box, x fastest
struct Result {
    const uint32_t* cells = nullptr;
    uint32_t n = 0;
    uint32_t count = 0;
    uint64_t gen[kMaxBoxes] = {};
};

// the Vulkan device on the adapter of this LUID (the D3D12 device's), Flow's grid and the export; true when running
bool Start(const uint8_t luid[8]);
bool Running();
// a frame: the boxes' emitters set, Flow stepped by dt seconds, the boxes sampled at n cells a side and copied back
void Step(const Box* boxes, uint32_t count, uint32_t n, float dt);
// the newest finished export, valid until the next Step; false while none has finished
bool Latest(Result& out);
void Stop();

}  // namespace gpu::flow_fluid
