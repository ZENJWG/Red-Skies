// NVIDIA PhysX 5 and Blast debris: see debris_physx.h
#include "gpu/debris_physx.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "core/log.h"

#if RS_PHYSX
#include "PxPhysicsAPI.h"
#include "NvBlast.h"
#include "NvBlastExtDamageShaders.h"
#endif

namespace gpu::physx_debris {

#if !RS_PHYSX
bool Built() { return false; }
void Step(const std::shared_ptr<const shards::Scene>&, float, const Settings&, const float*) {}
void Explosion(const float*, float) {}
bool Active() { return false; }
void Clear() {}
void FragmentSpawned(uint32_t) {}
bool FragmentStep(uint32_t, const float*, const float*, shards::Vec, shards::Vec&, shards::Vec&, float, float) { return false; }
bool FragmentPose(uint32_t, float*, const float*) { return false; }
void Wreckage(std::vector<float>& out) { out.clear(); }
std::vector<Event> TakeEvents() { return {}; }
Stats GetStats() { return {}; }
#else

using namespace physx;

namespace {

constexpr float kGravity = 9.8f;
constexpr uint32_t kMaxActors = 160;     // wreckage bodies (panels and their broken pieces)
constexpr uint32_t kMaxFragments = 96;   // the game's fragments made bodies at once
constexpr float kCell = 64.0f;           // a big static mesh cooked in cells this wide
constexpr uint32_t kWholeTris = 20000;   // up to this many triangles a static mesh is cooked whole
constexpr uint64_t kStaticKeep = 600;    // steps a cooked static mesh is kept unused
constexpr float kFar = 2500.0f;          // wreckage farther than this from the camera goes

// --- the bodies' owners (an actor's userData) ----------------------------------------------------------------------
struct Body {
    enum Kind { Fragment, Panel } kind;
    float last_hit = -1;  // the clock at its last reported contact
    bool wet = false;     // in the sea last step
};

// a game fragment: written by the game's thread (its stage, throw, transform) and the render thread (its pose)
struct Frag : Body {
    enum Stage { New, Ready, Live, Native } stage = New;
    float spin[3] = {}, pivot[3] = {}, vel[3] = {}, m[12] = {};
    float spin_scale = 0.0174533f, scale[3] = {1, 1, 1};
    uint64_t seen = 0;   // the step it last moved in
    bool reset = false;  // its address used again: the old body to go
    // the render thread's
    PxRigidDynamic* rb = nullptr;
    bool posed = false;
    float pos[3] = {}, q[4] = {0, 0, 0, 1}, v[3] = {};
    Frag() { kind = Fragment; }
};

// --- wreckage: Blast assets (plates cut into cells) and their actors ----------------------------------------------
struct Vtx {
    float p[3], n[3], edge;  // edge: 1 on a broken face (a cell's side against another)
};
struct Template {
    NvBlastAsset* asset = nullptr;
    std::vector<uint8_t> mem;
    std::vector<std::vector<Vtx>> geo;     // a chunk's triangles (chunk 0, the whole plate, none)
    std::vector<PxConvexMesh*> convex;     // a chunk's hull
    std::vector<float> centroid;           // 3 a chunk
    uint32_t chunks = 0, bonds = 0;
    float half[3] = {};
};
struct Panel {
    int tmpl = 0;
    std::vector<uint8_t> family_mem;
    NvBlastFamily* family = nullptr;
    float heat = 0, age = 0, life = 30, seed = 0, smoke = 0;
};
struct PActor : Body {
    NvBlastActor* actor = nullptr;
    PxRigidDynamic* rb = nullptr;
    int panel = 0;
    std::vector<uint32_t> chunks;
    PActor() { kind = Panel; }
};
struct Damage {
    PActor* a;
    PxVec3 at;  // world
    float amount, radius;
};

// --- a cooked piece of the static world ---------------------------------------------------------------------------
struct StaticKey {
    const void* owner;
    int32_t cx, cz;
    bool operator==(const StaticKey& o) const { return owner == o.owner && cx == o.cx && cz == o.cz; }
};
struct StaticHash {
    size_t operator()(const StaticKey& k) const {
        return std::hash<const void*>()(k.owner) ^ (size_t(uint32_t(k.cx)) * 73856093u) ^ (size_t(uint32_t(k.cz)) * 19349663u);
    }
};
struct Static {
    std::shared_ptr<const void> owner;  // pinned: its address not reused while cooked
    PxRigidStatic* actor = nullptr;
    uint64_t used = 0;
};

// PhysX's errors to the log (its warnings, such as a world mesh's large triangles, not), the first few
class Errors : public PxErrorCallback {
public:
    int told = 0;
    void reportError(PxErrorCode::Enum code, const char* msg, const char* file, int line) override {
        if (code == PxErrorCode::eDEBUG_INFO || code == PxErrorCode::eDEBUG_WARNING || code == PxErrorCode::ePERF_WARNING ||
            told >= 16) return;
        told++;
        LOGR("physx debris: PhysX error %d: %s (%s:%d)", int(code), msg ? msg : "", file ? file : "", line);
    }
};

struct World {
    PxDefaultAllocator alloc;
    Errors errors;
    PxFoundation* foundation = nullptr;
    PxPhysics* physics = nullptr;
    PxDefaultCpuDispatcher* dispatcher = nullptr;
    PxScene* scene = nullptr;
    PxMaterial* metal = nullptr;
    PxMaterial* ground = nullptr;
    bool failed = false;
    std::vector<Template> templates;
    std::vector<std::unique_ptr<Panel>> panels;
    std::vector<std::unique_ptr<PActor>> actors;
    std::unordered_map<StaticKey, Static, StaticHash> statics;
    // the moving world near the bodies (aircraft, boats): kinematic hulls made again each step from the snapshot
    struct Hull { PxRigidDynamic* rb; PxVec3 c, e; };
    std::vector<Hull> hulls;
    std::vector<Damage> damage;
    std::vector<Event> step_events;  // the contact callback's, merged after the step
    std::vector<std::array<float, 4>> explosions;
    uint64_t steps = 0;
    float clock = 0;
    uint32_t rng = 0x9E3779B9u, splits = 0;
};

std::mutex g_mu;  // the fragments, the events, the wreckage's triangles, the stats
std::unordered_map<uint32_t, std::unique_ptr<Frag>> g_frags;
std::vector<Event> g_events;
std::vector<float> g_wreck;
Stats g_stats;
std::atomic<uint64_t> g_steps{0};
std::atomic<bool> g_active{false};
World* g_world = nullptr;

float Rand(World& w) {
    w.rng ^= w.rng << 13, w.rng ^= w.rng >> 17, w.rng ^= w.rng << 5;
    return float(w.rng & 0xFFFFFF) / float(0x1000000);
}
void BlastLog(int type, const char* msg, const char*, int) {
    if (type <= 1) LOGW("blast: %s", msg ? msg : "");
}

// the contacts: hard ones told to the particles and, on a panel, breaking it
class Contacts : public PxSimulationEventCallback {
public:
    World* w = nullptr;
    void onConstraintBreak(PxConstraintInfo*, PxU32) override {}
    void onWake(PxActor**, PxU32) override {}
    void onSleep(PxActor**, PxU32) override {}
    void onTrigger(PxTriggerPair*, PxU32) override {}
    void onAdvance(const PxRigidBody* const*, const PxTransform*, const PxU32) override {}
    void onContact(const PxContactPairHeader& header, const PxContactPair* pairs, PxU32 count) override {
        if (header.flags & (PxContactPairHeaderFlag::eREMOVED_ACTOR_0 | PxContactPairHeaderFlag::eREMOVED_ACTOR_1)) return;
        PxContactPairPoint pts[8];
        for (PxU32 i = 0; i < count; i++) {
            const PxU32 n = pairs[i].extractContacts(pts, 8);
            if (!n) continue;
            PxVec3 impulse(0), at(0);
            for (PxU32 k = 0; k < n; k++) impulse += pts[k].impulse, at += pts[k].position;
            at *= 1.0f / float(n);
            const bool both = header.actors[0]->is<PxRigidDynamic>() && header.actors[1]->is<PxRigidDynamic>();
            for (int s = 0; s < 2; s++) {
                PxRigidDynamic* rb = header.actors[s]->is<PxRigidDynamic>();
                if (!rb || !rb->userData) continue;
                Body* b = static_cast<Body*>(rb->userData);
                const float dv = impulse.magnitude() / std::max(rb->getMass(), 1.0f);
                if (dv < 2.5f || w->clock - b->last_hit < 0.12f) continue;
                b->last_hit = w->clock;
                Event e{};
                e.kind = Event::Impact;
                // metal on metal (two pieces), on the world chips and dust (stone), sparks too when hard
                e.material = both ? 1 : (dv > 9.0f ? 1 : 3);
                e.pos[0] = at.x, e.pos[1] = at.y, e.pos[2] = at.z;
                const PxVec3 v = rb->getLinearVelocity();
                e.vel[0] = v.x, e.vel[1] = v.y, e.vel[2] = v.z;
                e.strength = std::clamp((dv - 2.5f) / 14.0f, 0.05f, 1.0f);
                w->step_events.push_back(e);
                // (a bond's health is 1: a landing over about 12 breaks the plate where it struck)
                if (b->kind == Body::Panel && dv > 5.0f)
                    w->damage.push_back({static_cast<PActor*>(b), at, std::clamp((dv - 4.0f) / 8.0f, 0.2f, 1.6f),
                                         std::clamp(0.6f + dv * 0.08f, 0.8f, 2.4f)});
            }
        }
    }
};
Contacts g_contacts;

PxFilterFlags Filter(PxFilterObjectAttributes, PxFilterData, PxFilterObjectAttributes, PxFilterData, PxPairFlags& flags,
                     const void*, PxU32) {
    flags = PxPairFlag::eCONTACT_DEFAULT | PxPairFlag::eNOTIFY_TOUCH_FOUND | PxPairFlag::eNOTIFY_CONTACT_POINTS |
            PxPairFlag::eDETECT_CCD_CONTACT;
    return PxFilterFlag::eDEFAULT;
}

PxCookingParams Cooking(World& w) {
    PxCookingParams p(w.physics->getTolerancesScale());
    p.meshPreprocessParams |= PxMeshPreprocessingFlag::eDISABLE_ACTIVE_EDGES_PRECOMPUTE;
    return p;
}
PxConvexMesh* Hull(World& w, const std::vector<PxVec3>& pts) {
    if (pts.size() < 4) return nullptr;
    PxConvexMeshDesc d;
    d.points.count = PxU32(pts.size());
    d.points.stride = sizeof(PxVec3);
    d.points.data = pts.data();
    d.flags = PxConvexFlag::eCOMPUTE_CONVEX | PxConvexFlag::eSHIFT_VERTICES;
    d.vertexLimit = 32;
    return PxCreateConvexMesh(Cooking(w), d, w.physics->getPhysicsInsertionCallback());
}

// --- the templates: a plate cut into Voronoi cells (prisms), bonded along the edges they share --------------------
struct V2 { float x, z; };
void MakeTemplate(World& w, float wid, float dep, float thick, uint32_t cells, float bend) {
    Template t;
    std::vector<V2> sites(cells);
    for (auto& s : sites) s = {(Rand(w) - 0.5f) * wid * 0.92f, (Rand(w) - 0.5f) * dep * 0.92f};
    struct Poly { std::vector<V2> v; std::vector<int> own; };
    std::vector<Poly> polys(cells);
    for (uint32_t i = 0; i < cells; i++) {
        Poly p{{{-wid / 2, -dep / 2}, {wid / 2, -dep / 2}, {wid / 2, dep / 2}, {-wid / 2, dep / 2}}, {-1, -1, -1, -1}};
        for (uint32_t j = 0; j < cells && p.v.size() >= 3; j++) {
            if (j == i) continue;
            const V2 n{sites[j].x - sites[i].x, sites[j].z - sites[i].z};
            const V2 mid{(sites[i].x + sites[j].x) / 2, (sites[i].z + sites[j].z) / 2};
            auto side = [&](V2 a) { return (a.x - mid.x) * n.x + (a.z - mid.z) * n.z; };
            Poly o;
            const size_t c = p.v.size();
            for (size_t k = 0; k < c; k++) {
                const V2 a = p.v[k], b = p.v[(k + 1) % c];
                const float sa = side(a), sb = side(b);
                const bool ia = sa <= 0, ib = sb <= 0;
                auto cut = [&] { float f = sa / (sa - sb); return V2{a.x + (b.x - a.x) * f, a.z + (b.z - a.z) * f}; };
                if (ia) { o.v.push_back(a), o.own.push_back(p.own[k]); }
                if (ia && !ib) { o.v.push_back(cut()), o.own.push_back(int(j)); }
                if (!ia && ib) { o.v.push_back(cut()), o.own.push_back(p.own[k]); }
            }
            p = std::move(o);
        }
        polys[i] = std::move(p);
    }
    auto y_of = [&](float x, float z) { return bend * (x * x / (wid * wid) - 0.25f) * wid + 0.04f * std::sin(z * 2.3f); };
    std::vector<NvBlastChunkDesc> cd(cells + 1);
    std::vector<NvBlastBondDesc> bd;
    t.geo.resize(cells + 1);
    t.convex.assign(cells + 1, nullptr);
    t.centroid.assign((cells + 1) * 3, 0.0f);
    cd[0] = {{0, 0, 0}, wid * dep * thick, UINT32_MAX, NvBlastChunkDesc::NoFlags, 0};
    for (uint32_t i = 0; i < cells; i++) {
        const Poly& p = polys[i];
        if (p.v.size() < 3) return;  // (a degenerate cut: this template is not made)
        float area = 0, cx = 0, cz = 0;
        for (size_t k = 0; k < p.v.size(); k++) {
            const V2 a = p.v[k], b = p.v[(k + 1) % p.v.size()];
            const float cr = a.x * b.z - b.x * a.z;
            area += cr, cx += (a.x + b.x) * cr, cz += (a.z + b.z) * cr;
        }
        area *= 0.5f;
        if (std::abs(area) < 1e-4f) return;
        cx /= 6 * area, cz /= 6 * area;
        const float cy = y_of(cx, cz);
        cd[i + 1] = {{cx, cy, cz}, std::abs(area) * thick, 0, NvBlastChunkDesc::SupportFlag, i + 1};
        t.centroid[(i + 1) * 3] = cx, t.centroid[(i + 1) * 3 + 1] = cy, t.centroid[(i + 1) * 3 + 2] = cz;
        // the prism: its top and bottom following the plate's bend, its sides
        auto& g = t.geo[i + 1];
        std::vector<PxVec3> hull;
        const float h = thick / 2;
        auto vert = [&](V2 a, float dy, PxVec3 n, float edge) {
            g.push_back({{a.x, y_of(a.x, a.z) + dy, a.z}, {n.x, n.y, n.z}, edge});
        };
        const size_t c = p.v.size();
        for (size_t k = 1; k + 1 < c; k++) {
            vert(p.v[0], h, {0, 1, 0}, 0), vert(p.v[k + 1], h, {0, 1, 0}, 0), vert(p.v[k], h, {0, 1, 0}, 0);
            vert(p.v[0], -h, {0, -1, 0}, 0), vert(p.v[k], -h, {0, -1, 0}, 0), vert(p.v[k + 1], -h, {0, -1, 0}, 0);
        }
        for (size_t k = 0; k < c; k++) {
            const V2 a = p.v[k], b = p.v[(k + 1) % c];
            PxVec3 n(b.z - a.z, 0, -(b.x - a.x));
            n.normalize();
            if (n.x * (a.x - cx) + n.z * (a.z - cz) < 0) n = -n;
            const float e = p.own[k] >= 0 ? 1.0f : 0.0f;
            vert(a, h, n, e), vert(b, h, n, e), vert(b, -h, n, e);
            vert(a, h, n, e), vert(b, -h, n, e), vert(a, -h, n, e);
            hull.push_back({a.x, y_of(a.x, a.z) + h, a.z}), hull.push_back({a.x, y_of(a.x, a.z) - h, a.z});
            // the bond to the cell across this edge (once a pair)
            const int j = p.own[k];
            if (j > int(i)) {
                const float len = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.z - a.z) * (b.z - a.z));
                if (len < 1e-3f) continue;
                NvBlastBondDesc bond{};
                PxVec3 bn(sites[j].x - sites[i].x, 0, sites[j].z - sites[i].z);
                bn.normalize();
                bond.bond.normal[0] = bn.x, bond.bond.normal[1] = bn.y, bond.bond.normal[2] = bn.z;
                bond.bond.area = len * thick;
                const float mx = (a.x + b.x) / 2, mz = (a.z + b.z) / 2;
                bond.bond.centroid[0] = mx, bond.bond.centroid[1] = y_of(mx, mz), bond.bond.centroid[2] = mz;
                bond.chunkIndices[0] = i + 1, bond.chunkIndices[1] = uint32_t(j) + 1;
                bd.push_back(bond);
            }
        }
        t.convex[i + 1] = Hull(w, hull);
        if (!t.convex[i + 1]) return;
    }
    NvBlastAssetDesc desc{cells + 1, cd.data(), uint32_t(bd.size()), bd.data()};
    std::vector<uint8_t> scratch(std::max<size_t>(NvBlastGetRequiredScratchForCreateAsset(&desc, BlastLog), 16));
    t.mem.resize(NvBlastGetAssetMemorySize(&desc, BlastLog));
    t.asset = t.mem.empty() ? nullptr : NvBlastCreateAsset(t.mem.data(), &desc, scratch.data(), BlastLog);
    if (!t.asset) return;
    t.chunks = cells + 1, t.bonds = uint32_t(bd.size());
    t.half[0] = wid / 2, t.half[1] = thick / 2 + std::abs(bend) * wid, t.half[2] = dep / 2;
    w.templates.push_back(std::move(t));
}

bool Init(World& w) {
    w.foundation = PxCreateFoundation(PX_PHYSICS_VERSION, w.alloc, w.errors);
    if (!w.foundation) return false;
    w.physics = PxCreatePhysics(PX_PHYSICS_VERSION, *w.foundation, PxTolerancesScale(), false, nullptr);
    if (!w.physics) return false;
    w.dispatcher = PxDefaultCpuDispatcherCreate(2);
    PxSceneDesc sd(w.physics->getTolerancesScale());
    sd.gravity = PxVec3(0, -kGravity, 0);
    sd.cpuDispatcher = w.dispatcher;
    sd.filterShader = Filter;
    g_contacts.w = &w;
    sd.simulationEventCallback = &g_contacts;
    sd.flags |= PxSceneFlag::eENABLE_CCD | PxSceneFlag::eENABLE_PCM;
    w.scene = w.physics->createScene(sd);
    if (!w.scene) return false;
    w.metal = w.physics->createMaterial(0.55f, 0.45f, 0.28f);
    w.ground = w.physics->createMaterial(0.7f, 0.6f, 0.15f);
    // the wreckage's plates: a broad skin panel, a smaller one, a long strip (a spar or a wing's edge), a square
    const float kPlates[][5] = {{3.0f, 1.7f, 0.06f, 11, 0.06f}, {2.0f, 1.2f, 0.05f, 8, 0.1f}, {4.2f, 0.9f, 0.08f, 9, 0.03f},
                                {1.6f, 1.5f, 0.06f, 7, 0.12f}, {2.6f, 2.2f, 0.05f, 12, 0.08f}};
    for (const auto& p : kPlates)
        for (int tries = 0; tries < 4 && w.templates.size() < size_t(&p - kPlates + 1); tries++)
            MakeTemplate(w, p[0], p[1], p[2], uint32_t(p[3]), p[4]);
    LOGR("physx debris: PhysX %d.%d.%d (CPU, 2 threads) and Blast ready, %zu wreckage templates", PX_PHYSICS_VERSION_MAJOR,
         PX_PHYSICS_VERSION_MINOR, PX_PHYSICS_VERSION_BUGFIX, w.templates.size());
    return true;
}
World* Get() {
    if (g_world) return g_world->failed ? nullptr : g_world;
    g_world = new World();
    if (!Init(*g_world)) {
        g_world->failed = true;
        LOGR("physx debris: PhysX could not start: the debris keeps the swept collision");
        return nullptr;
    }
    return g_world;
}

void Release(World& w, PxRigidDynamic*& rb) {
    if (!rb) return;
    w.scene->removeActor(*rb);
    rb->release();
    rb = nullptr;
}

// --- a wreckage actor's body: its visible cells' hulls in the panel's frame ---------------------------------------
PActor* MakeActor(World& w, int panel, NvBlastActor* actor, const PxTransform& pose, const PxVec3& v, const PxVec3& av) {
    const Template& t = w.templates[w.panels[panel]->tmpl];
    auto a = std::make_unique<PActor>();
    a->actor = actor, a->panel = panel;
    const uint32_t n = NvBlastActorGetVisibleChunkCount(actor, BlastLog);
    std::vector<uint32_t> visible(n);
    NvBlastActorGetVisibleChunkIndices(visible.data(), n, actor, BlastLog);
    // (the whole plate, chunk 0, is visible while nothing is broken: drawn and shaped as its cells)
    for (uint32_t c : visible) {
        if (c == 0)
            for (uint32_t k = 1; k < t.chunks; k++) a->chunks.push_back(k);
        else a->chunks.push_back(c);
    }
    a->rb = w.physics->createRigidDynamic(pose);
    for (uint32_t c : a->chunks) {
        if (c >= t.convex.size() || !t.convex[c]) continue;
        PxRigidActorExt::createExclusiveShape(*a->rb, PxConvexMeshGeometry(t.convex[c]), *w.metal);
    }
    if (!a->rb->getNbShapes()) {
        a->rb->release();
        return nullptr;
    }
    PxRigidBodyExt::updateMassAndInertia(*a->rb, 1100.0f);
    a->rb->setLinearVelocity(v);
    a->rb->setAngularVelocity(av);
    a->rb->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_CCD, true);
    a->rb->setAngularDamping(0.25f);
    a->rb->setMaxDepenetrationVelocity(8.0f);
    a->rb->userData = static_cast<Body*>(a.get());
    w.scene->addActor(*a->rb);
    w.actors.push_back(std::move(a));
    return w.actors.back().get();
}

void SpawnPanels(World& w, const float pos[3], float size, const Settings& s) {
    if (w.templates.empty()) return;
    const uint32_t count = uint32_t(std::clamp(size / 9.0f, 1.0f, 4.0f) + Rand(w) * 0.99f);
    for (uint32_t i = 0; i < count && w.actors.size() < std::min(s.most, kMaxActors); i++) {
        auto p = std::make_unique<Panel>();
        p->tmpl = int(Rand(w) * float(w.templates.size())) % int(w.templates.size());
        const Template& t = w.templates[p->tmpl];
        p->family_mem.resize(NvBlastAssetGetFamilyMemorySize(t.asset, BlastLog));
        p->family = NvBlastAssetCreateFamily(p->family_mem.data(), t.asset, BlastLog);
        if (!p->family) continue;
        NvBlastActorDesc ad{};
        ad.uniformInitialBondHealth = 1.0f;
        ad.uniformInitialLowerSupportChunkHealth = 1.0f;
        std::vector<uint8_t> scratch(std::max<size_t>(NvBlastFamilyGetRequiredScratchForCreateFirstActor(p->family, BlastLog), 16));
        NvBlastActor* actor = NvBlastFamilyCreateFirstActor(p->family, &ad, scratch.data(), BlastLog);
        if (!actor) continue;
        p->heat = Rand(w) < 0.6f ? 0.7f + 0.3f * Rand(w) : 0.0f;
        p->life = (25.0f + 15.0f * Rand(w)) * std::clamp(s.lifetime, 1.0f, 10.0f);
        p->seed = Rand(w);
        // thrown out of the fire: a random way round, up more than down, faster from a bigger blast
        PxVec3 dir(Rand(w) - 0.5f, 0.35f + Rand(w) * 0.6f, Rand(w) - 0.5f);
        dir.normalize();
        const float speed = (8.0f + 14.0f * Rand(w)) * std::clamp(size / 20.0f, 0.6f, 1.8f);
        PxQuat q(Rand(w) * 6.2831853f, PxVec3(Rand(w) - 0.5f, Rand(w) - 0.5f, Rand(w) - 0.5f).getNormalized());
        PxVec3 at(pos[0], pos[1], pos[2]);
        at += dir * (size * 0.2f + 1.0f);
        PxVec3 av(Rand(w) - 0.5f, Rand(w) - 0.5f, Rand(w) - 0.5f);
        av *= 6.0f + 6.0f * Rand(w);
        w.panels.push_back(std::move(p));
        MakeActor(w, int(w.panels.size() - 1), actor, PxTransform(at, q), dir * speed, av);
    }
}

// damage to a wreckage actor at a world point: Blast's radial falloff on its bonds, then the split, each new actor
// flying on from where it was with the old one's motion and a kick away from the hit
void Break(World& w, PActor* a, const PxVec3& at, float amount, float radius) {
    if (!a->rb || !a->actor || a->chunks.size() < 2 || w.actors.size() >= kMaxActors + 40) return;
    const Template& t = w.templates[w.panels[a->panel]->tmpl];
    const PxTransform pose = a->rb->getGlobalPose();
    const PxVec3 local = pose.transformInv(at);
    NvBlastExtRadialDamageDesc d{amount, {local.x, local.y, local.z}, radius * 0.35f, radius};
    NvBlastExtProgramParams params(&d, nullptr, nullptr);
    const NvBlastDamageProgram program{NvBlastExtFalloffGraphShader, NvBlastExtFalloffSubgraphShader};
    std::vector<NvBlastBondFractureData> bonds(std::max(t.bonds, 1u));
    std::vector<NvBlastChunkFractureData> chunks(t.chunks);
    NvBlastFractureBuffers cmd{uint32_t(bonds.size()), uint32_t(chunks.size()), bonds.data(), chunks.data()};
    NvBlastActorGenerateFracture(&cmd, a->actor, program, &params, BlastLog, nullptr);
    if (!cmd.bondFractureCount && !cmd.chunkFractureCount) return;
    NvBlastActorApplyFracture(nullptr, a->actor, &cmd, BlastLog, nullptr);
    const uint32_t most = NvBlastActorGetMaxActorCountForSplit(a->actor, BlastLog);
    std::vector<NvBlastActor*> made(std::max(most, 1u));
    std::vector<uint8_t> scratch(std::max<size_t>(NvBlastActorGetRequiredScratchForSplit(a->actor, BlastLog), 16));
    NvBlastActorSplitEvent ev{nullptr, made.data()};
    const uint32_t n = NvBlastActorSplit(&ev, a->actor, uint32_t(made.size()), scratch.data(), BlastLog, nullptr);
    if (!n) return;
    const PxVec3 v = a->rb->getLinearVelocity(), av = a->rb->getAngularVelocity();
    a->actor = nullptr;  // (deleted by the split)
    Release(w, a->rb);
    w.splits++;
    for (uint32_t i = 0; i < n; i++) {
        // its kick: away from the hit through its own cells' middle
        PxVec3 mid(0);
        const uint32_t nc = NvBlastActorGetVisibleChunkCount(made[i], BlastLog);
        std::vector<uint32_t> cs(nc);
        NvBlastActorGetVisibleChunkIndices(cs.data(), nc, made[i], BlastLog);
        for (uint32_t c : cs) mid += PxVec3(t.centroid[c * 3], t.centroid[c * 3 + 1], t.centroid[c * 3 + 2]);
        if (nc) mid *= 1.0f / float(nc);
        PxVec3 away = pose.rotate(mid - local);
        away = away.magnitudeSquared() > 1e-6f ? away.getNormalized() : PxVec3(0, 1, 0);
        MakeActor(w, a->panel, made[i], pose, v + away * (1.5f + 3.0f * amount), av + away.cross(PxVec3(0, 1, 0)) * 2.0f);
    }
}

// --- a game fragment made a body: its hull from its own mesh in the snapshot, its mass about its pivot -------------
void MakeFragment(World& w, Frag& f, const shards::Scene* scene) {
    PxVec3 axes[3];
    for (int r = 0; r < 3; r++) {
        axes[r] = PxVec3(f.m[r * 3], f.m[r * 3 + 1], f.m[r * 3 + 2]);
        const float len = axes[r].magnitude();
        if (!(len > 1e-4f)) { f.stage = Frag::Native; return; }
        f.scale[r] = len;
        axes[r] *= 1.0f / len;
    }
    // (a mirrored transform has no rotation to give PhysX: left to the game)
    if (axes[0].cross(axes[1]).dot(axes[2]) < 0.5f) { f.stage = Frag::Native; return; }
    const PxMat33 rot(axes[0], axes[1], axes[2]);
    const PxVec3 origin(f.m[9], f.m[10], f.m[11]);
    const PxQuat q(rot);
    const PxVec3 pivot(f.pivot[0], f.pivot[1], f.pivot[2]);
    const PxVec3 pivot_w = origin + rot * pivot;
    std::vector<PxVec3> pts;
    if (scene) {
        const shards::Mesh* best = nullptr;
        float best_vol = 1e30f;
        for (const shards::Mesh& m : scene->meshes) {
            if (!m.moving || !m.indices || m.indices->empty()) continue;
            const float g = 0.3f;
            if (pivot_w.x < m.box.lo.x - g || pivot_w.x > m.box.hi.x + g || pivot_w.y < m.box.lo.y - g ||
                pivot_w.y > m.box.hi.y + g || pivot_w.z < m.box.lo.z - g || pivot_w.z > m.box.hi.z + g) continue;
            const shards::Vec e = m.box.hi - m.box.lo;
            if (e.x > 40 || e.y > 40 || e.z > 40) continue;  // (an aircraft or a building, not a piece)
            const float vol = (e.x + 0.1f) * (e.y + 0.1f) * (e.z + 0.1f);
            if (vol < best_vol) best_vol = vol, best = &m;
        }
        if (best) {
            const auto& ids = *best->indices;
            const size_t stride = std::max<size_t>(1, ids.size() / 384);
            for (size_t i = 0; i < ids.size(); i += stride) {
                const float* p = best->vertices + size_t(ids[i]) * 3;
                pts.push_back(rot.transformTranspose(PxVec3(p[0], p[1], p[2]) - origin));
            }
        }
    }
    PxConvexMesh* hull = Hull(w, pts);
    f.rb = w.physics->createRigidDynamic(PxTransform(origin, q));
    if (hull) {
        PxRigidActorExt::createExclusiveShape(*f.rb, PxConvexMeshGeometry(hull), *w.metal);
        hull->release();  // (the shape keeps it)
    } else {
        PxShape* s = PxRigidActorExt::createExclusiveShape(*f.rb, PxBoxGeometry(0.35f, 0.2f, 0.35f), *w.metal);
        s->setLocalPose(PxTransform(pivot));
    }
    PxRigidBodyExt::updateMassAndInertia(*f.rb, 450.0f, &pivot);
    f.rb->setLinearVelocity(PxVec3(f.vel[0], f.vel[1], f.vel[2]));
    // the game's turn rates (about its own axes, scaled to radians) in the world
    const PxVec3 spin_l(f.spin[0] * f.spin_scale, f.spin[1] * f.spin_scale, f.spin[2] * f.spin_scale);
    f.rb->setAngularVelocity(rot * spin_l);
    f.rb->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_CCD, true);
    f.rb->setAngularDamping(0.15f);
    f.rb->setMaxDepenetrationVelocity(8.0f);
    f.rb->userData = static_cast<Body*>(&f);
    w.scene->addActor(*f.rb);
    f.stage = Frag::Live;
}

// --- the moving world near the bodies: each aircraft's, boat's or vehicle's mesh this frame as a kinematic convex
// hull about its middle, moved there from where it was a step ago (its velocity: the snapshot's, its aircraft's, else
// from the last step's hull of its size nearest), so a plane flying through the wreckage throws it aside. Not a mesh
// holding one of our own fragments (its own picture); not a moving piece too small to matter
void Kinematics(World& w, const shards::Scene& scene, const std::vector<PxBounds3>& near, const std::vector<PxVec3>& own,
                float dt) {
    std::vector<World::Hull> old;
    old.swap(w.hulls);
    struct Want { const shards::Mesh* m; float d; };
    std::vector<Want> want;
    if (!near.empty())
        for (const shards::Mesh& m : scene.meshes) {
            if (!m.moving || !m.indices || m.indices->size() < 12) continue;
            const shards::Vec e = m.box.hi - m.box.lo;
            const float most = std::max({e.x, e.y, e.z});
            if (most < 2.0f || most > 800.0f) continue;
            const PxBounds3 b(PxVec3(m.box.lo.x, m.box.lo.y, m.box.lo.z), PxVec3(m.box.hi.x, m.box.hi.y, m.box.hi.z));
            bool close = false;
            for (const PxBounds3& n : near) close = close || b.intersects(n);
            if (!close) continue;
            bool mine = false;
            PxBounds3 g = b;
            g.fattenFast(0.5f);
            for (const PxVec3& p : own) mine = mine || g.contains(p);
            if (mine) continue;
            want.push_back({&m, (b.getCenter() - near[0].getCenter()).magnitudeSquared()});
        }
    std::sort(want.begin(), want.end(), [](const Want& a, const Want& b) { return a.d < b.d; });
    if (want.size() > 6) want.resize(6);
    for (const Want& o : want) {
        const shards::Mesh& m = *o.m;
        const PxVec3 lo(m.box.lo.x, m.box.lo.y, m.box.lo.z), hi(m.box.hi.x, m.box.hi.y, m.box.hi.z);
        const PxVec3 c = (lo + hi) * 0.5f, e = hi - lo;
        const auto& ids = *m.indices;
        std::vector<PxVec3> pts;
        const size_t stride = std::max<size_t>(1, ids.size() / 256);
        for (size_t i = 0; i < ids.size(); i += stride) {
            const float* p = m.vertices + size_t(ids[i]) * 3;
            pts.push_back(PxVec3(p[0], p[1], p[2]) - c);
        }
        PxConvexMesh* hull = Hull(w, pts);
        if (!hull) continue;
        PxVec3 v(m.velocity.x, m.velocity.y, m.velocity.z);
        if (v.magnitudeSquared() < 1e-4f) {
            // (no aircraft's: the last step's hull of about its size, nearest)
            float best = std::max(e.magnitude() * 0.5f, 2.0f);
            for (const World::Hull& h : old) {
                const float d = (h.c - c).magnitude();
                if (d < best && (h.e - e).magnitude() < e.magnitude() * 0.2f + 0.5f) best = d, v = (c - h.c) / std::max(dt, 1e-3f);
            }
            if (v.magnitude() > 300.0f) v = PxVec3(0);
        }
        PxRigidDynamic* rb = w.physics->createRigidDynamic(PxTransform(c - v * dt));
        rb->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, true);
        PxRigidActorExt::createExclusiveShape(*rb, PxConvexMeshGeometry(hull), *w.metal);
        hull->release();
        w.scene->addActor(*rb);
        rb->setKinematicTarget(PxTransform(c));
        w.hulls.push_back({rb, c, e});
    }
    for (World::Hull& h : old) {
        w.scene->removeActor(*h.rb);
        h.rb->release();
    }
}

// --- the static world near the bodies: cooked as needed, a few a step --------------------------------------------
void CookStatics(World& w, const shards::Scene& scene, const std::vector<PxBounds3>& near) {
    if (near.empty()) return;
    struct Want { const shards::Mesh* m; StaticKey k; float d; };
    std::vector<Want> want;
    auto overlaps = [](const shards::Bounds& b, const PxBounds3& n) {
        return b.lo.x <= n.maximum.x && b.hi.x >= n.minimum.x && b.lo.y <= n.maximum.y && b.hi.y >= n.minimum.y &&
               b.lo.z <= n.maximum.z && b.hi.z >= n.minimum.z;
    };
    for (const shards::Mesh& m : scene.meshes) {
        if (m.moving || !m.indices || m.indices->size() < 3) continue;
        const bool whole = m.indices->size() / 3 <= kWholeTris;
        for (const PxBounds3& n : near) {
            if (!overlaps(m.box, n)) continue;
            auto add = [&](int32_t cx, int32_t cz) {
                const StaticKey k{m.owner.get(), cx, cz};
                auto it = w.statics.find(k);
                if (it != w.statics.end()) { it->second.used = w.steps; return; }
                const PxVec3 c = n.getCenter();
                const float d = (c - PxVec3((m.box.lo.x + m.box.hi.x) / 2, (m.box.lo.y + m.box.hi.y) / 2,
                                            (m.box.lo.z + m.box.hi.z) / 2)).magnitudeSquared();
                for (const Want& o : want) if (o.k == k) return;
                want.push_back({&m, k, d});
            };
            if (whole) add(INT32_MIN, INT32_MIN);
            else
                for (int32_t cx = int32_t(std::floor(n.minimum.x / kCell)); cx <= int32_t(std::floor(n.maximum.x / kCell)); cx++)
                    for (int32_t cz = int32_t(std::floor(n.minimum.z / kCell)); cz <= int32_t(std::floor(n.maximum.z / kCell)); cz++)
                        add(cx, cz);
        }
    }
    std::sort(want.begin(), want.end(), [](const Want& a, const Want& b) { return a.d < b.d; });
    const auto start = std::chrono::steady_clock::now();
    uint32_t cooked = 0;
    for (const Want& o : want) {
        if (cooked >= 4 || std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count() > 5.0f) break;
        const auto& ids = *o.m->indices;
        std::vector<PxVec3> pts;
        std::vector<PxU32> tris;
        std::unordered_map<uint32_t, uint32_t> remap;
        const bool whole = o.k.cx == INT32_MIN;
        const float x0 = float(o.k.cx) * kCell - 2, x1 = x0 + kCell + 4, z0 = float(o.k.cz) * kCell - 2, z1 = z0 + kCell + 4;
        for (size_t i = 0; i + 2 < ids.size(); i += 3) {
            const float* a = o.m->vertices + size_t(ids[i]) * 3;
            const float* b = o.m->vertices + size_t(ids[i + 1]) * 3;
            const float* c = o.m->vertices + size_t(ids[i + 2]) * 3;
            if (!whole) {
                const float lx = std::min({a[0], b[0], c[0]}), hx = std::max({a[0], b[0], c[0]});
                const float lz = std::min({a[2], b[2], c[2]}), hz = std::max({a[2], b[2], c[2]});
                if (hx < x0 || lx > x1 || hz < z0 || lz > z1) continue;
            }
            for (int k = 0; k < 3; k++) {
                const uint32_t id = ids[i + k];
                auto [it, fresh] = remap.try_emplace(id, uint32_t(pts.size()));
                if (fresh) {
                    const float* p = o.m->vertices + size_t(id) * 3;
                    pts.push_back(PxVec3(p[0], p[1], p[2]));
                }
                tris.push_back(it->second);
            }
        }
        Static st;
        st.owner = o.m->owner;
        st.used = w.steps;
        if (tris.size() >= 3) {
            PxTriangleMeshDesc d;
            d.points.count = PxU32(pts.size());
            d.points.stride = sizeof(PxVec3);
            d.points.data = pts.data();
            d.triangles.count = PxU32(tris.size() / 3);
            d.triangles.stride = 3 * sizeof(PxU32);
            d.triangles.data = tris.data();
            if (PxTriangleMesh* tm = PxCreateTriangleMesh(Cooking(w), d, w.physics->getPhysicsInsertionCallback())) {
                st.actor = w.physics->createRigidStatic(PxTransform(PxIdentity));
                PxRigidActorExt::createExclusiveShape(*st.actor,
                    PxTriangleMeshGeometry(tm, PxMeshScale(), PxMeshGeometryFlag::eDOUBLE_SIDED), *w.ground);
                tm->release();
                w.scene->addActor(*st.actor);
            }
        }
        w.statics.emplace(o.k, std::move(st));  // (a piece with nothing in it kept too: not looked at again)
        cooked++;
    }
    for (auto it = w.statics.begin(); it != w.statics.end();) {
        if (w.steps - it->second.used > kStaticKeep) {
            if (it->second.actor) {
                w.scene->removeActor(*it->second.actor);
                it->second.actor->release();
            }
            it = w.statics.erase(it);
        } else ++it;
    }
}

// the air's drag and, in the sea, what holds a body up and brakes it; true when it went in this step
bool Forces(PxRigidDynamic* rb, Body& b, const shards::Scene* scene, float dt, float sink) {
    const PxBounds3 bb = rb->getWorldBounds();
    const PxVec3 v = rb->getLinearVelocity();
    const float m = rb->getMass();
    PxVec3 wind(0);
    if (scene) wind = PxVec3(scene->wind.x, scene->wind.y, scene->wind.z);
    const PxVec3 e = bb.getExtents();
    const float area = std::max(4.0f * (e.x * e.z + e.x * e.y + e.y * e.z) / 3.0f, 0.05f);
    const PxVec3 rel = v - wind;
    const float sp = rel.magnitude();
    if (sp > 0.1f) {
        float f = 0.55f * area * sp * sp;
        f = std::min(f, sp * m / std::max(dt, 1e-3f) * 0.5f);  // (never more than halves its speed in a step)
        rb->addForce(-rel / sp * f, PxForceMode::eFORCE);
    }
    bool entered = false;
    if (scene && scene->sea && bb.minimum.y < 0) {
        const float frac = std::clamp(-bb.minimum.y / std::max(bb.maximum.y - bb.minimum.y, 0.05f), 0.0f, 1.0f);
        rb->addForce(PxVec3(0, m * kGravity * sink * frac, 0), PxForceMode::eFORCE);
        rb->addForce(-v * m * 2.2f * frac, PxForceMode::eFORCE);
        rb->setAngularDamping(0.25f + 2.5f * frac);
        entered = !b.wet && v.y < -2.0f;
        b.wet = true;
    } else if (b.wet) {
        b.wet = false;
        rb->setAngularDamping(0.25f);
    }
    return entered;
}

}  // namespace

bool Built() { return true; }

bool Active() { return g_active.load(std::memory_order_relaxed); }

void Explosion(const float pos[3], float size) {
    std::lock_guard l(g_mu);
    if (g_world && !g_world->failed && g_world->explosions.size() < 16) g_world->explosions.push_back({pos[0], pos[1], pos[2], size});
    else if (!g_world) {
        // (the first explosion starts PhysX: kept for the next step)
        if (World* w = Get()) w->explosions.push_back({pos[0], pos[1], pos[2], size});
    }
    g_active = true;
}

void Clear() {
    std::lock_guard l(g_mu);
    if (World* w = g_world && !g_world->failed ? g_world : nullptr) {
        for (auto& a : w->actors) Release(*w, a->rb);
        w->actors.clear(), w->panels.clear(), w->damage.clear(), w->explosions.clear();
        for (auto& [k, s] : w->statics)
            if (s.actor) w->scene->removeActor(*s.actor), s.actor->release();
        w->statics.clear();
        for (auto& h : w->hulls) w->scene->removeActor(*h.rb), h.rb->release();
        w->hulls.clear();
        for (auto& [id, f] : g_frags) Release(*w, f->rb);
    }
    g_frags.clear(), g_events.clear(), g_wreck.clear();
    g_active = false;
}

void FragmentSpawned(uint32_t id) {
    std::lock_guard l(g_mu);
    auto it = g_frags.find(id);
    if (it == g_frags.end()) return;
    Frag& f = *it->second;
    f.reset = true, f.stage = Frag::New, f.posed = false;
}

bool FragmentStep(uint32_t id, const float spin[3], const float pivot[3], shards::Vec from, shards::Vec& to,
                  shards::Vec& velocity, float dt, float spin_scale) {
    std::lock_guard l(g_mu);
    auto& slot = g_frags[id];
    if (!slot) {
        if (g_frags.size() > kMaxFragments * 4) { g_frags.erase(id); return false; }
        slot = std::make_unique<Frag>();
    }
    Frag& f = *slot;
    f.seen = g_steps.load(std::memory_order_relaxed);
    g_active = true;
    if (f.stage == Frag::New) {
        std::memcpy(f.spin, spin, 12), std::memcpy(f.pivot, pivot, 12);
        f.vel[0] = velocity.x, f.vel[1] = velocity.y, f.vel[2] = velocity.z;
        f.spin_scale = spin_scale > 0 && spin_scale < 1 ? spin_scale : 0.0174533f;
        return false;
    }
    if (f.stage != Frag::Live || !f.posed) return false;
    // PhysX's place at the last step, moved on by this step's time
    to = {f.pos[0] + f.v[0] * dt, f.pos[1] + f.v[1] * dt, f.pos[2] + f.v[2] * dt};
    velocity = {f.v[0], f.v[1], f.v[2]};
    (void)from;
    return true;
}

bool FragmentPose(uint32_t id, float m[12], const float place[3]) {
    std::lock_guard l(g_mu);
    auto it = g_frags.find(id);
    if (it == g_frags.end()) return false;
    Frag& f = *it->second;
    if (f.stage == Frag::New) {
        // in the world only if what the game stores is its own place (no parent's transform after it)
        const float d = std::abs(m[9] - place[0]) + std::abs(m[10] - place[1]) + std::abs(m[11] - place[2]);
        if (d > 0.05f) { f.stage = Frag::Native; return false; }
        std::memcpy(f.m, m, sizeof(f.m));
        f.stage = Frag::Ready;
        return false;
    }
    if (f.stage != Frag::Live || !f.posed) return false;
    const PxMat33 r(PxQuat(f.q[0], f.q[1], f.q[2], f.q[3]));
    for (int c = 0; c < 3; c++)
        m[c * 3] = r[c].x * f.scale[c], m[c * 3 + 1] = r[c].y * f.scale[c], m[c * 3 + 2] = r[c].z * f.scale[c];
    return true;
}

void Step(const std::shared_ptr<const shards::Scene>& snap, float dt, const Settings& s, const float eye[3]) {
    if (!g_active.load(std::memory_order_relaxed)) return;
    const auto t0 = std::chrono::steady_clock::now();
    World* w = nullptr;
    {
        std::lock_guard l(g_mu);
        w = Get();
        if (!w) { g_active = false; return; }
    }
    const shards::Scene* scene = snap.get();
    if (!(dt > 0)) {
        // paused: nothing moves (the wreckage still drawn where it lies)
    } else {
        dt = std::min(dt, 0.1f);
        w->clock += dt;
        w->steps++;
        g_steps = w->steps;
        std::vector<PxBounds3> near;
        {
            std::lock_guard l(g_mu);
            // the fragments: new ones made bodies, reused or gone ones released
            uint32_t live = 0;
            for (auto it = g_frags.begin(); it != g_frags.end();) {
                Frag& f = *it->second;
                if (f.reset) { Release(*w, f.rb); f.reset = false; f.posed = false; }
                const bool stale = w->steps - f.seen > 30;
                if (stale || !s.fragments) {
                    Release(*w, f.rb);
                    if (stale) { it = g_frags.erase(it); continue; }
                    if (f.stage == Frag::Live) f.stage = Frag::Native;
                }
                if (f.stage == Frag::Ready && s.fragments && live < std::min(s.most, kMaxFragments)) MakeFragment(*w, f, scene);
                if (f.rb) {
                    live++;
                    PxBounds3 b = f.rb->getWorldBounds();
                    b.fattenFast(4.0f + f.rb->getLinearVelocity().magnitude() * 0.3f);
                    near.push_back(b);
                }
                ++it;
            }
            // the explosions: panels thrown, those near pushed and broken
            for (const auto& e : w->explosions) {
                const PxVec3 c(e[0], e[1], e[2]);
                const float reach = std::max(e[3] * 2.0f, 12.0f);
                auto push = [&](PxRigidDynamic* rb, PActor* a) {
                    const PxVec3 d = rb->getGlobalPose().p - c;
                    const float r = d.magnitude();
                    if (r > reach) return;
                    const float k = (1 - r / reach);
                    rb->addForce(d / std::max(r, 0.1f) * k * 18.0f, PxForceMode::eVELOCITY_CHANGE);
                    if (a) w->damage.push_back({a, c, 0.4f + k * 1.8f, reach * 0.6f});
                };
                for (auto& a : w->actors) if (a->rb) push(a->rb, a.get());
                for (auto& [id, f] : g_frags) if (f->rb) push(f->rb, nullptr);
                if (s.wreckage) SpawnPanels(*w, e.data(), e[3], s);
            }
            w->explosions.clear();
        }
        // the wreckage: aged, the air and the sea, gone when spent, sunk or far away
        for (auto& a : w->actors) {
            if (!a->rb) continue;
            Panel& p = *w->panels[a->panel];
            const PxVec3 at = a->rb->getGlobalPose().p;
            const float far = (at - PxVec3(eye[0], eye[1], eye[2])).magnitude();
            if (a->rb->getWorldBounds().maximum.y < -8.0f || far > kFar || (p.age > p.life && far > 120.0f) ||
                p.age > p.life * 2) {
                Release(*w, a->rb);
                continue;
            }
            if (Forces(a->rb, *a, scene, dt, 0.75f)) {
                Event e{Event::Splash, 5, {at.x, 0, at.z}, {0, 0, 0}, std::clamp(-a->rb->getLinearVelocity().y / 12.0f, 0.2f, 1.0f)};
                w->step_events.push_back(e);
            }
            PxBounds3 b = a->rb->getWorldBounds();
            b.fattenFast(4.0f + a->rb->getLinearVelocity().magnitude() * 0.3f);
            near.push_back(b);
        }
        for (auto& p : w->panels) {
            p->age += dt;
            if (p->heat > 0) p->heat = std::max(0.0f, p->heat - dt / 14.0f);
        }
        {
            std::lock_guard l(g_mu);
            for (auto& [id, f] : g_frags)
                if (f->rb && Forces(f->rb, *f, scene, dt, 0.6f)) {
                    const PxVec3 at = f->rb->getGlobalPose().p;
                    w->step_events.push_back({Event::Splash, 5, {at.x, 0, at.z}, {0, 0, 0}, 0.6f});
                }
        }
        if (scene) {
            std::vector<PxVec3> own;
            {
                std::lock_guard l(g_mu);
                for (auto& [id, f] : g_frags) if (f->rb) own.push_back(f->rb->getGlobalPose().p);
            }
            Kinematics(*w, *scene, near, own, dt);
            CookStatics(*w, *scene, near);
        }
        // fixed steps of at most 1/60 s
        const int n = std::clamp(int(std::ceil(dt * 60.0f - 0.01f)), 1, 6);
        for (int i = 0; i < n; i++) {
            w->scene->simulate(dt / float(n));
            w->scene->fetchResults(true);
        }
        // the breaks the contacts and the blasts asked for (one an actor a step)
        std::vector<PActor*> broken;
        for (const Damage& d : w->damage) {
            if (std::find(broken.begin(), broken.end(), d.a) != broken.end()) continue;
            broken.push_back(d.a);
            Break(*w, d.a, d.at, d.amount, d.radius);
        }
        w->damage.clear();
        std::erase_if(w->actors, [](const std::unique_ptr<PActor>& a) { return !a->rb; });
        // burning wreckage's smoke and flames
        for (auto& a : w->actors) {
            Panel& p = *w->panels[a->panel];
            if (p.heat <= 0.05f || a->wet) continue;
            p.smoke += dt;
            if (p.smoke < 0.12f) continue;
            p.smoke = 0;
            const PxVec3 at = a->rb->getWorldBounds().getCenter(), v = a->rb->getLinearVelocity();
            w->step_events.push_back({Event::Smoke, 0, {at.x, at.y, at.z}, {v.x, v.y, v.z}, p.heat});
            if (p.heat > 0.4f) w->step_events.push_back({Event::Fire, 0, {at.x, at.y, at.z}, {v.x, v.y, v.z}, p.heat});
        }
    }
    // what the game's thread and the renderer read: the fragments' poses, the wreckage's triangles, the events
    std::vector<float> wreck;
    for (auto& a : w->actors) {
        if (!a->rb) continue;
        const Panel& p = *w->panels[a->panel];
        const Template& t = w->templates[p.tmpl];
        const PxTransform pose = a->rb->getGlobalPose();
        const PxVec3 com = pose.transform(a->rb->getCMassLocalPose().p);
        const PxVec3 lv = a->rb->getLinearVelocity(), av = a->rb->getAngularVelocity();
        for (uint32_t c : a->chunks) {
            if (c >= t.geo.size()) continue;
            for (const Vtx& v : t.geo[c]) {
                const PxVec3 wp = pose.transform(PxVec3(v.p[0], v.p[1], v.p[2]));
                const PxVec3 wn = pose.rotate(PxVec3(v.n[0], v.n[1], v.n[2]));
                const PxVec3 vel = lv + av.cross(wp - com);
                wreck.insert(wreck.end(), {wp.x, wp.y, wp.z, p.heat * (0.4f + 0.6f * v.edge), wn.x, wn.y, wn.z,
                                           p.seed + v.edge * 2.0f, vel.x, vel.y, vel.z, 0.0f});
            }
        }
    }
    std::lock_guard l(g_mu);
    uint32_t frags = 0;
    for (auto& [id, f] : g_frags) {
        if (!f->rb) continue;
        frags++;
        const PxTransform pose = f->rb->getGlobalPose();
        const PxVec3 v = f->rb->getLinearVelocity();
        f->pos[0] = pose.p.x, f->pos[1] = pose.p.y, f->pos[2] = pose.p.z;
        f->q[0] = pose.q.x, f->q[1] = pose.q.y, f->q[2] = pose.q.z, f->q[3] = pose.q.w;
        f->v[0] = v.x, f->v[1] = v.y, f->v[2] = v.z;
        f->posed = true;
    }
    g_wreck.swap(wreck);
    if (g_events.size() < 512) g_events.insert(g_events.end(), w->step_events.begin(), w->step_events.end());
    w->step_events.clear();
    // (spent panels' families freed once none of their actors is left)
    if (w->actors.empty() && !w->panels.empty()) w->panels.clear();
    g_stats.fragments = frags;
    g_stats.actors = uint32_t(w->actors.size());
    g_stats.panels = 0;
    for (auto& p : w->panels) g_stats.panels += p->age <= p->life * 2 ? 1 : 0;
    g_stats.statics = uint32_t(w->statics.size());
    g_stats.splits = w->splits;
    g_stats.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    g_active = !g_frags.empty() || !w->actors.empty() || !w->explosions.empty();
}

void Wreckage(std::vector<float>& out) {
    std::lock_guard l(g_mu);
    out = g_wreck;
}

std::vector<Event> TakeEvents() {
    std::lock_guard l(g_mu);
    std::vector<Event> e;
    e.swap(g_events);
    return e;
}

Stats GetStats() {
    std::lock_guard l(g_mu);
    return g_stats;
}

#endif

}  // namespace gpu::physx_debris
