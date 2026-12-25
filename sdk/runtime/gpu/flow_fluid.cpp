// NVIDIA Flow for the fluid simulation's boxes: gpu/flow_fluid.h. Built with Flow's headers only when cmake/NvFlow.cmake
// found Flow (RS_NVFLOW, this file alone); otherwise Start fails and the renderer keeps its own solver.
#include "gpu/flow_fluid.h"

#include "core/log.h"

#if defined(RS_NVFLOW)

#ifndef NOMINMAX
#define NOMINMAX  // NvFlowLoader.h includes Windows.h
#endif
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include "NvFlowLoader.h"
#include "NvFlowReadbackBuffer.h"
#include "NvFlowUploadBuffer.h"
#include "shaders/FlowExportParams.h"
#include "shaders/FlowExportCS.hlsl.h"

namespace gpu::flow_fluid {
namespace {

void FlowLog(NvFlowLogLevel level, const char* format, ...) {
    char buf[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    if (level == eNvFlowLogLevel_error || level == eNvFlowLogLevel_warning) LOGW("NVIDIA Flow: %s", buf);
}

void LoaderError(const char* str, void*) {
    LOGW("NVIDIA Flow: a DLL did not load: %s", str ? str : "?");
}

struct Meta {
    uint64_t version = 0;
    uint32_t n = 0, count = 0;
    uint64_t gen[kMaxBoxes] = {};
};

// a blast's gas pushed out in lobes round its core (below)
constexpr uint32_t kLobes = 6;
// Flow's cells this many to a box's exported cell a side. At one, a blast's lobes and core were about a velocity cell
// across (Flow's velocity grid is half its density's): each jet smeared out within a cell or two of leaving its
// emitter and the cloud stayed a smooth lump where it was emitted (measured: a 40 a second jet carried its smoke under
// three cells in 1.4 s). Twice as fine, the jets' shear rolls up into billows; three times added little
constexpr float kSimScale = 2.0f;

struct State {
    bool tried = false, running = false;
    NvFlowLoader loader{};
    NvFlowContextInterface ci{};
    NvFlowDeviceManager* manager = nullptr;
    NvFlowDevice* device = nullptr;
    NvFlowDeviceQueue* queue = nullptr;
    NvFlowContext* ctx = nullptr;
    NvFlowGrid* grid = nullptr;
    NvFlowGridParamsNamed* named = nullptr;
    NvFlowGridParams* params = nullptr;
    FlowExportCS_Pipeline pipe{};
    NvFlowUploadBuffer global{}, boxes{};
    NvFlowReadbackBuffer readback{};
    bool mapped = false;
    std::vector<Meta> metas;  // the copies in flight, oldest first
    double sim_time = 0;
    uint64_t version = 0;
    uint64_t layer_gen[kMaxBoxes] = {};
    // this frame's parameters (Flow keeps pointers to them until it simulates)
    NvFlowGridSimulateLayerParams simulate[kMaxBoxes]{};
    NvFlowGridSimulateLayerParams* simulate_ptr[kMaxBoxes]{};
    NvFlowGridEmitterSphereParams spheres[kMaxBoxes * (1 + kLobes)]{};
    NvFlowGridEmitterSphereParams* sphere_ptr[kMaxBoxes * (1 + kLobes)]{};
    NvFlowGridEmitterBoxParams winds[kMaxBoxes]{};
    NvFlowGridEmitterBoxParams* wind_ptr[kMaxBoxes]{};
    NvFlowDatabaseTypeSnapshot types[3]{};
};
State g;

// a blast's lobes' directions, sizes and speeds from its generation: the same blast the same shape each frame it feeds
float Hash01(uint64_t gen, uint32_t k) {
    uint64_t x = gen * 0x9E3779B97F4A7C15ull + k * 0xBF58476D1CE4E5B9ull;
    x ^= x >> 31, x *= 0x94D049BB133111EBull, x ^= x >> 29;
    return float(x >> 40) / float(1u << 24);
}

// Flow's layer of a box: 1 and 2 (0 is Flow's default layer, left empty)
int LayerOf(uint32_t i) { return int(i) + 1; }

void Release() {
    if (g.queue) g.loader.deviceInterface.waitIdle(g.queue);
    if (g.ctx) {
        if (g.mapped) NvFlowReadbackBuffer_unmapLatest(g.ctx, &g.readback);
        g.mapped = false;
        NvFlowReadbackBuffer_destroy(g.ctx, &g.readback);
        NvFlowUploadBuffer_destroy(g.ctx, &g.global);
        NvFlowUploadBuffer_destroy(g.ctx, &g.boxes);
        if (g.pipe.pipeline) FlowExportCS_destroy(g.ctx, &g.pipe);
        if (g.grid) g.loader.gridInterface.destroyGrid(g.ctx, g.grid);
    }
    if (g.named) g.loader.gridParamsInterface.destroyGridParamsNamed(g.named);
    if (g.queue) {
        NvFlowUint64 flushed = 0;
        g.loader.deviceInterface.flush(g.queue, &flushed, nullptr, nullptr);
        g.loader.deviceInterface.waitIdle(g.queue);
    }
    if (g.device) g.loader.deviceInterface.destroyDevice(g.manager, g.device);
    if (g.manager) g.loader.deviceInterface.destroyDeviceManager(g.manager);
    if (g.loader.module_nvflow || g.loader.module_nvflowext) NvFlowLoaderDestroy(&g.loader);
    const bool tried = g.tried;
    g.~State();
    new (&g) State();
    g.tried = tried;
}

}  // namespace

bool Start(const uint8_t luid[8]) {
    if (g.running) return true;
    if (g.tried) return false;
    g.tried = true;
    NvFlowLoaderInitDeviceAPI(&g.loader, LoaderError, nullptr, eNvFlowContextApi_vulkan);
    if (!g.loader.module_nvflow || !g.loader.module_nvflowext || !g.loader.deviceInterface.createDeviceManager) {
        LOGW("NVIDIA Flow: nvflow.dll or nvflowext.dll missing beside the exe: the fluid boxes use Red Skies' own solver");
        Release();
        return false;
    }
    g.manager = g.loader.deviceInterface.createDeviceManager(NV_FLOW_FALSE, nullptr, 0u);
    if (!g.manager) {
        LOGW("NVIDIA Flow: no Vulkan (its device manager failed): the fluid boxes use Red Skies' own solver");
        Release();
        return false;
    }
    // the renderer's GPU, by its LUID
    NvFlowUint pick = 0u;
    bool found = false;
    for (NvFlowUint i = 0u;; i++) {
        NvFlowPhysicalDeviceDesc pd{};
        if (!g.loader.deviceInterface.enumerateDevices(g.manager, i, &pd)) break;
        if (pd.deviceLUIDValid && std::memcmp(pd.deviceLUID, luid, 8) == 0) {
            pick = i, found = true;
            break;
        }
    }
    if (!found) LOGW("NVIDIA Flow: no Vulkan device matches the D3D12 adapter's LUID, using Vulkan device 0");
    NvFlowDeviceDesc dd{};
    dd.deviceIndex = pick;
    dd.enableExternalUsage = NV_FLOW_FALSE;
    dd.logPrint = FlowLog;
    g.device = g.loader.deviceInterface.createDevice(g.manager, &dd);
    if (!g.device) {
        LOGW("NVIDIA Flow: its Vulkan device failed: the fluid boxes use Red Skies' own solver");
        Release();
        return false;
    }
    g.queue = g.loader.deviceInterface.getDeviceQueue(g.device);
    NvFlowContextInterface_duplicate(&g.ci, g.loader.deviceInterface.getContextInterface(g.queue));
    g.ctx = g.loader.deviceInterface.getContext(g.queue);
    NvFlowGridDesc gd = NvFlowGridDesc_default;
    g.grid = g.loader.gridInterface.createGrid(&g.ci, g.ctx, g.loader.opList_orig, g.loader.extOpList_orig, &gd);
    g.named = g.loader.gridParamsInterface.createGridParamsNamed("redskies");
    g.params = g.named ? g.loader.gridParamsInterface.mapGridParamsNamed(g.named) : nullptr;
    if (!g.grid || !g.params) {
        LOGW("NVIDIA Flow: its grid failed: the fluid boxes use Red Skies' own solver");
        Release();
        return false;
    }
    FlowExportCS_init(&g.ci, g.ctx, &g.pipe);
    if (!g.pipe.pipeline) {
        LOGW("NVIDIA Flow: the boxes' export shader failed: the fluid boxes use Red Skies' own solver");
        Release();
        return false;
    }
    NvFlowUploadBuffer_init(&g.ci, g.ctx, &g.global, eNvFlowBufferUsage_constantBuffer, eNvFlowFormat_unknown, 0u);
    NvFlowUploadBuffer_init(&g.ci, g.ctx, &g.boxes, eNvFlowBufferUsage_structuredBuffer, eNvFlowFormat_unknown,
                            sizeof(FlowExportCS_Box));
    NvFlowReadbackBuffer_init(&g.ci, g.ctx, &g.readback);
    g.running = true;
    // the Vulkan device closed before the process ends (the renderer has no teardown of its own)
    static bool hooked = false;
    if (!hooked) std::atexit([] { Stop(); });
    hooked = true;
    LOGR("NVIDIA Flow: ready (Vulkan device %u%s): the fluid boxes' smoke and fire", pick, found ? ", the renderer's GPU" : "");
    return true;
}

bool Running() { return g.running; }

void Step(const Box* boxes, uint32_t count, uint32_t n, float dt) {
    if (!g.running) return;
    if (g.mapped) {
        NvFlowReadbackBuffer_unmapLatest(g.ctx, &g.readback);
        g.mapped = false;
    }
    count = std::min(count, kMaxBoxes);
    uint32_t live = 0;
    for (uint32_t i = 0; i < count; i++) live += boxes[i].live ? 1u : 0u;
    if (live == 0 || n == 0) return;
    dt = std::clamp(dt, 0.0f, 1.0f / 15.0f);

    // the parameters: a layer a live box (its cells a box's n), an emitter a feeding source, the wind a box
    uint32_t nsim = 0, nsphere = 0, nwind = 0;
    for (uint32_t i = 0; i < count; i++) {
        const Box& b = boxes[i];
        if (!b.live) continue;
        const int layer = LayerOf(i);
        const float cell = b.box / (float(n) * kSimScale);
        const bool fresh = g.layer_gen[i] != b.gen;
        g.layer_gen[i] = b.gen;
        NvFlowGridSimulateLayerParams& s = g.simulate[nsim];
        s = NvFlowGridSimulateLayerParams_default;
        s.luid = 0x52530000ull + uint64_t(layer);
        s.layer = layer;
        s.densityCellSize = cell;
        s.forceClear = fresh ? NV_FLOW_TRUE : NV_FLOW_FALSE;  // a new source: the last one's smoke gone
        s.stepsPerSecond = 60.0f;
        s.maxStepsPerSimulate = 2u;
        s.enableVariableTimeStep = NV_FLOW_TRUE;
        // Red Skies is y up, in world units a second. Flow's heat cools faster than Red Skies' own solver's and its
        // velocity grid is half as fine, so its buoyancy is stronger (20 units a second a second at temperature 1)
        // for the plume to rise as far
        s.advection.gravity = {0.0f, -10.0f, 0.0f};
        s.advection.buoyancyPerTemp = 2.0f;
        s.advection.coolingRate = 1.0f;
        s.advection.smokePerBurn = 1.0f;
        // soot thins as Red Skies' own solver's does, by a share a second (0.22 a blast's, 0.35 a fire's), nearly
        // without Flow's fade: that takes a fixed amount a second off every cell (0.65 by default), which erased the
        // thin smoke at the edges of a cloud within a second, so the cloud never spread past its dense middle
        s.advection.smoke.damping = b.explosion ? 0.2f : 0.3f;
        s.advection.smoke.fade = 0.02f;
        // the swirl kept and strengthened where there is smoke: Flow has no noise of its own, its billows come only
        // from the curl in its flow (the lobes' shear, below), which vorticity confinement feeds
        s.vorticity.forceScale = b.explosion ? 1.4f : 0.9f;
        s.vorticity.smokeMask = 0.5f;
        g.simulate_ptr[nsim] = &s;
        nsim++;
        if (b.feeding) {
            const float radius = std::max(2.0f * cell, b.size * 0.5f);
            auto sphere = [&](uint32_t k) -> NvFlowGridEmitterSphereParams& {
                NvFlowGridEmitterSphereParams& e = g.spheres[nsphere];
                e = NvFlowEmitterSphereParams_default;
                e.luid = 0x52531000ull + uint64_t(layer) * 16u + k;
                e.layer = layer;
                e.position = {b.centre[0], b.centre[1], b.centre[2]};
                e.radiusIsWorldSpace = NV_FLOW_TRUE;
                e.velocityIsWorldSpace = NV_FLOW_TRUE;
                e.coupleRateVelocity = 2.0f, e.coupleRateTemperature = 2.0f, e.coupleRateFuel = 2.0f;
                g.sphere_ptr[nsphere] = &e;
                nsphere++;
                return e;
            };
            if (b.explosion) {
                // a blast: hot (1, as Red Skies' own solver's), sooty gas, a little fuel burning off (at 2 with more
                // fuel, combustion left the whole cloud at full heat: one glowing blob). One sphere pushing outward
                // evenly made an even ball (no curl for the swirl to grow from); so a core and lobes round it, each
                // thrown out its own way at its own speed, their shear rolling into billows
                NvFlowGridEmitterSphereParams& e = sphere(0);
                e.radius = std::max(2.0f * cell, radius * 0.6f);
                e.velocity = {0.0f, 4.0f, 0.0f};
                e.divergence = 10.0f / std::max(e.radius, 1.0f);
                e.temperature = 1.0f, e.fuel = 0.25f, e.smoke = 1.5f;
                // (impulsive: an emitter moves its cells by 0.5 dt rate a step toward its values, so at the rates of
                // a steady source a blast's half second of feeding reached under half its speed)
                e.coupleRateVelocity = 60.0f, e.coupleRateDivergence = 240.0f, e.coupleRateSmoke = 4.0f;
                for (uint32_t k = 1; k <= kLobes; k++) {
                    // a direction over the sphere, leaning up (the blast's heat lifting it)
                    const float zz = 1.0f - 2.0f * Hash01(b.gen, k * 8u), ph = 6.2831853f * Hash01(b.gen, k * 8u + 1u);
                    const float rr = std::sqrt(std::max(0.0f, 1.0f - zz * zz));
                    float d[3] = {rr * std::cos(ph), zz * 0.8f + 0.25f, rr * std::sin(ph)};
                    const float dl = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                    for (float& c : d) c /= dl;
                    const float off = radius * (0.45f + 0.35f * Hash01(b.gen, k * 8u + 2u));
                    const float speed = radius * (0.9f + 1.4f * Hash01(b.gen, k * 8u + 3u));
                    NvFlowGridEmitterSphereParams& l = sphere(k);
                    l.position = {b.centre[0] + d[0] * off, b.centre[1] + d[1] * off, b.centre[2] + d[2] * off};
                    l.radius = std::max(1.5f * cell, radius * (0.3f + 0.25f * Hash01(b.gen, k * 8u + 4u)));
                    l.velocity = {d[0] * speed, d[1] * speed + 3.0f, d[2] * speed};
                    l.divergence = 3.0f / std::max(l.radius, 1.0f);
                    l.temperature = 0.75f + 0.25f * Hash01(b.gen, k * 8u + 5u), l.fuel = 0.2f;
                    l.smoke = 1.1f + 0.8f * Hash01(b.gen, k * 8u + 6u);
                    l.coupleRateVelocity = 90.0f, l.coupleRateDivergence = 120.0f, l.coupleRateSmoke = 4.0f;
                }
            } else {
                // a fire: fuel at ignition temperature, Flow's combustion making its flames and smoke
                NvFlowGridEmitterSphereParams& e = sphere(0);
                e.radius = radius;
                e.velocity = {0.0f, 5.0f, 0.0f};
                e.temperature = 1.0f, e.fuel = 0.9f, e.smoke = 0.0f;
                e.coupleRateSmoke = 0.0f;
            }
        }
        // the whole box allocated from the start, and the wind's velocity over it. Flow allocates blocks (32 by 16 by
        // 16 cells, half the box or more here) only round its emitters and where smoke already is, so a blast's smoke
        // was cut off flat at the faces of the few blocks round its middle: a block with a notch
        {
            const float wl = std::sqrt(b.wind[0] * b.wind[0] + b.wind[1] * b.wind[1] + b.wind[2] * b.wind[2]);
            NvFlowGridEmitterBoxParams& w = g.winds[nwind];
            w = NvFlowEmitterBoxParams_default;
            w.luid = 0x52532000ull + uint64_t(layer);
            w.layer = layer;
            w.position = {b.lo[0] + b.box * 0.5f, b.lo[1] + b.box * 0.5f, b.lo[2] + b.box * 0.5f};
            w.halfSize = {b.box * 0.5f, b.box * 0.5f, b.box * 0.5f};
            w.allocationScale = 1.0f;
            w.velocityIsWorldSpace = NV_FLOW_TRUE;
            w.velocity = {b.wind[0], b.wind[1], b.wind[2]};
            w.temperature = w.fuel = w.burn = w.smoke = 0.0f;
            w.coupleRateVelocity = wl > 0.01f ? 0.4f : 0.0f;
            w.coupleRateDivergence = w.coupleRateTemperature = w.coupleRateFuel = w.coupleRateBurn = w.coupleRateSmoke = 0.0f;
            g.wind_ptr[nwind] = &w;
            nwind++;
        }
    }
    g.version++;
    g.types[0] = {g.version, &NvFlowGridSimulateLayerParams_NvFlowReflectDataType, (NvFlowUint8**)g.simulate_ptr, nsim};
    g.types[1] = {g.version, &NvFlowGridEmitterSphereParams_NvFlowReflectDataType, (NvFlowUint8**)g.sphere_ptr, nsphere};
    g.types[2] = {g.version, &NvFlowGridEmitterBoxParams_NvFlowReflectDataType, (NvFlowUint8**)g.wind_ptr, nwind};
    g.sim_time += dt;
    NvFlowGridParamsDescSnapshot snap{};
    snap.snapshot = {g.version, g.types, 3u};
    snap.absoluteSimTime = g.sim_time;
    snap.deltaTime = dt;
    snap.globalForceClear = NV_FLOW_FALSE;
    g.loader.gridParamsInterface.commitParams(g.params, &snap);

    NvFlowGridParamsDesc desc{};
    NvFlowGridParamsSnapshot* ps = g.loader.gridParamsInterface.getParamsSnapshot(g.params, g.sim_time, 0llu);
    if (!g.loader.gridParamsInterface.mapParamsDesc(g.params, ps, &desc)) return;
    g.loader.gridInterface.simulate(g.ctx, g.grid, &desc, NV_FLOW_FALSE);
    NvFlowGridRenderData rd{};
    g.loader.gridInterface.getRenderData(g.ctx, g.grid, &rd);
    g.loader.gridParamsInterface.unmapParamsDesc(g.params, ps);

    // the export: every box's cells sampled from the density level, then copied to readable memory
    const NvFlowSparseParams& sp = rd.sparseParams;
    if (rd.densityTexture && rd.sparseBuffer && sp.levelCount > 0u) {
        const NvFlowSparseLevelParams& level = sp.levels[0];
        auto* gp = (FlowExportCS_Params*)NvFlowUploadBuffer_map(g.ctx, &g.global, sizeof(FlowExportCS_Params));
        gp->n = n, gp->boxCount = count, gp->pad1 = gp->pad2 = 0u;
        gp->table = level;
        NvFlowBufferTransient* gt = NvFlowUploadBuffer_unmap(g.ctx, &g.global);
        auto* bp = (FlowExportCS_Box*)NvFlowUploadBuffer_map(g.ctx, &g.boxes, count * sizeof(FlowExportCS_Box));
        for (uint32_t i = 0; i < count; i++) {
            const Box& b = boxes[i];
            FlowExportCS_Box& o = bp[i];
            o.lo = {b.lo[0], b.lo[1], b.lo[2]};
            o.cell = b.box / float(n);
            o.worldToVidx = {0.0f, 0.0f, 0.0f};
            o.layerAndLevel = -1;
            const NvFlowUint lp = b.live ? NvFlowSparseParams_layerToLayerParamIdx(&sp, LayerOf(i), 0) : ~0u;
            if (lp != ~0u) {
                const NvFlowSparseLayerParams& L = sp.layers[lp];
                o.worldToVidx = {float(level.blockDimLessOne.x + 1u) / L.blockSizeWorld.x,
                                 float(level.blockDimLessOne.y + 1u) / L.blockSizeWorld.y,
                                 float(level.blockDimLessOne.z + 1u) / L.blockSizeWorld.z};
                o.layerAndLevel = L.layerAndLevel;
            }
        }
        NvFlowBufferTransient* bt = NvFlowUploadBuffer_unmap(g.ctx, &g.boxes);
        const NvFlowUint64 bytes = NvFlowUint64(n) * n * n * count * 4u;
        NvFlowBufferDesc cd{};
        cd.usageFlags = eNvFlowBufferUsage_rwStructuredBuffer | eNvFlowBufferUsage_structuredBuffer | eNvFlowBufferUsage_bufferCopySrc;
        cd.format = eNvFlowFormat_unknown;
        cd.structureStride = 4u;
        cd.sizeInBytes = bytes;
        NvFlowBufferTransient* cells = g.ci.getBufferTransient(g.ctx, &cd);
        FlowExportCS_PassParams pp{};
        pp.paramsIn = gt;
        pp.boxesIn = bt;
        pp.tableIn = rd.sparseBuffer;
        pp.densityIn = rd.densityTexture;
        pp.cellsOut = cells;
        const NvFlowUint3 groups = {NvFlowUint((bytes / 4u + 127u) / 128u), 1u, 1u};
        FlowExportCS_addPassCompute(g.ctx, &g.pipe, groups, &pp);
        Meta m;
        NvFlowReadbackBuffer_copy(g.ctx, &g.readback, bytes, cells, &m.version);
        m.n = n, m.count = count;
        for (uint32_t i = 0; i < count; i++) m.gen[i] = boxes[i].gen;
        g.metas.push_back(m);
        if (g.metas.size() > 16) g.metas.erase(g.metas.begin());
    }

    NvFlowUint64 flushed = 0;
    if (g.loader.deviceInterface.flush(g.queue, &flushed, nullptr, nullptr)) {
        LOGW("NVIDIA Flow: its Vulkan device was lost: the fluid boxes use Red Skies' own solver");
        g.running = false;
        Release();
    }
}

bool Latest(Result& out) {
    out = {};
    if (!g.running || g.metas.empty()) return false;
    if (g.mapped) {
        NvFlowReadbackBuffer_unmapLatest(g.ctx, &g.readback);
        g.mapped = false;
    }
    NvFlowUint64 version = 0, bytes = 0;
    void* p = NvFlowReadbackBuffer_mapLatest(g.ctx, &g.readback, &version, &bytes);
    if (!p) return false;
    g.mapped = true;
    for (const Meta& m : g.metas)
        if (m.version == version) {
            if (bytes < NvFlowUint64(m.n) * m.n * m.n * m.count * 4u) return false;
            out.cells = static_cast<const uint32_t*>(p);
            out.n = m.n, out.count = m.count;
            for (uint32_t i = 0; i < m.count; i++) out.gen[i] = m.gen[i];
            // the older copies' records are no longer needed
            while (!g.metas.empty() && g.metas.front().version < version) g.metas.erase(g.metas.begin());
            return true;
        }
    return false;
}

void Stop() {
    if (!g.running && !g.tried) return;
    g.running = false;
    Release();
    g.tried = false;
}

}  // namespace gpu::flow_fluid

#else

namespace gpu::flow_fluid {
bool Start(const uint8_t*) {
    static bool said = false;
    if (!said) LOGR("NVIDIA Flow: not in this build: the fluid boxes use Red Skies' own solver");
    said = true;
    return false;
}
bool Running() { return false; }
void Step(const Box*, uint32_t, uint32_t, float) {}
bool Latest(Result& out) {
    out = {};
    return false;
}
void Stop() {}
}  // namespace gpu::flow_fluid

#endif
