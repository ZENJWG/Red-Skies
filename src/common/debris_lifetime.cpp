// The game owns orientation, emitter rates, lifetimes and cleanup.
// Sweep native position changes against the last completed world snapshot.
#include "gpu/debris_physx.h"
#include "gpu/debris_world.h"
#include "common/particle_bridge.h"
#include "app/app.h"
#include "cpu/x86_context.h"
#include "gpu/state.h"
#include "xdk/d3d8.h"

#include <cstring>
#include <mutex>
#include <unordered_set>

namespace {
std::mutex emitter_mutex;
std::unordered_set<uint32_t> casings;

void Extend(uint8_t* address, uint32_t scale) {
    float seconds;
    std::memcpy(&seconds, address, sizeof seconds);
    if (!(seconds > 0 && seconds < 3600)) return;
    seconds *= float(scale);
    std::memcpy(address, &seconds, sizeof seconds);
}
}  // namespace

// 17BA2D stores the random MinLifetime..MaxLifetime. The update at 17B40E
// counts it down. Preserve the original final fade interval at +0x0C.
// the game's fragments as PhysX bodies: Red Skies particles with PhysX debris on (and PhysX built)
static bool PhysxFragments() {
    static const bool built = gpu::physx_debris::Built();
    return built && app::Get().physx_debris && app::Get().particle_system == "redskies";
}

void Debris_Fragment(X86Context& ctx, uint8_t* base) {
    if (PhysxFragments()) gpu::physx_debris::FragmentSpawned(ctx.ebp);
    const auto scale = app::Get().debris_lifetime;
    if (scale > 1) Extend(base + ctx.ebp + 8, scale);
}

// ParticleEffect reads Texture just before passing the name to the texture
// loader. Track emitters by address, including reloads that reuse an address.
void Debris_Texture(X86Context& ctx, uint8_t* base) {
    const char* name = ctx.eax ? reinterpret_cast<const char*>(base + ctx.eax) : "";
    const bool shell = _stricmp(name, "shell_70mm.tga") == 0;
    particle_bridge::Emitter(ctx.edi, name);
    std::lock_guard lock(emitter_mutex);
    if (shell) casings.insert(ctx.edi);
    else casings.erase(ctx.edi);
}

// 184282 and 18429F store an emitter's ranges squared from the camera: past the first, its update (185130) frees
// every live particle at once (183DA0), a smoke column vanishing whole as the camera moved off; within the second
// one with none starts. Its particles now live out their lives at any range, and it starts from twice as far.
void Debris_EmitterRange(X86Context& ctx, uint8_t* base) {
    uint8_t* emitter = base + ctx.edi;
    float start;
    std::memcpy(&start, emitter + 0xA0, 4);
    if (start > 0 && start < 1e30f) start *= 4.0f;
    const float keep = 3.0e38f;
    std::memcpy(emitter + 0x9C, &keep, 4);
    std::memcpy(emitter + 0xA0, &start, 4);
}

void Debris_Release(X86Context& ctx, uint8_t*) {
    particle_bridge::Release(ctx.ecx);
    std::lock_guard lock(emitter_mutex);
    casings.erase(ctx.ecx);
}

// After 183840 has initialized a particle, ESI is the emitter and EDI the
// particle. Its colour ramp uses total minus remaining, so extend both.
void Debris_Particle(X86Context& ctx, uint8_t* base) {
    const auto scale = app::Get().debris_lifetime;
    {
        // every particle's birth to the modern particle system (its emitter's family decides what it throws off)
        uint8_t record[particle_bridge::kRecord];
        std::memcpy(record, base + ctx.edi, sizeof record);
        particle_bridge::Born(ctx.esi, ctx.edi, record);
    }
    {
        std::lock_guard lock(emitter_mutex);
        if (!casings.contains(ctx.esi)) return;
    }
    if (scale>1) {
        Extend(base + ctx.edi + 0x3C, scale);
        Extend(base + ctx.edi + 0x40, scale);
    }
    using namespace gpu::shards;
    Vec p,v;
    std::memcpy(&p,base+ctx.edi,12);
    std::memcpy(&v,base+ctx.edi+12,12);
    if (app::Get().debris_physics) v=Eject(p,v);
    std::memcpy(base+ctx.edi+12,&v,12);
}

// 186020 draws an emitter's particles (ECX the emitter), all its draws made before its one end at 186BD7: marked in the
// renderer's state in between
void Debris_DrawBegin(X86Context& ctx, uint8_t* base) {
    d3d::State().game_particles = uint32_t(particle_bridge::Drawn(ctx.ecx, base)) + 1;
}

void Debris_DrawEnd(X86Context&, uint8_t*) { d3d::State().game_particles = 0; }

void Debris_MoveParticle(X86Context& ctx, uint8_t* base) {
    using namespace gpu::shards;
    if (!app::Get().debris_physics) return;
    auto* particle=base+ctx.esi;
    uint32_t texture;
    std::memcpy(&texture,particle+0x5c,4);
    {
        std::lock_guard lock(emitter_mutex);
        if (!casings.contains(texture-0x130)) return;
    }
    // XMM0 is this particle's actual integration time, including a partial
    // first tick. The game has just advanced by velocity * dt.
    float dt=ctx.xmm[0].f[0];
    Vec p,v;
    std::memcpy(&p,particle,12);
    std::memcpy(&v,particle+12,12);
    Step(p-v*dt,p,v,dt,Kind::Casing,ctx.esi);
    std::memcpy(particle,&p,12);
    std::memcpy(particle+12,&v,12);
}

void Debris_MoveFragment(X86Context& ctx, uint8_t* base) {
    using namespace gpu::shards;
    const bool physx=PhysxFragments();
    if (!app::Get().debris_physics && !physx) return;
    auto* body=base+ctx.ebp;
    auto* stack=base+ctx.esp;
    float dt;
    std::memcpy(&dt,stack+0x10,4);
    if (!(dt>0 && dt<=.2f)) return;
    Vec from,to;
    std::memcpy(&from,body+0x68,12);
    std::memcpy(&to,body+0x5c,12);
    Vec velocity=(to-from)*(1/dt);
    bool moved=false;
    if (physx) {
        // PhysX places it once it is a body (its spin at +0x44, the game's degrees scaled by 0x28EC70, about +0x78)
        float spin[3],pivot[3],k;
        std::memcpy(spin,body+0x44,12);
        std::memcpy(pivot,body+0x78,12);
        std::memcpy(&k,base+0x28EC70,4);
        moved=gpu::physx_debris::FragmentStep(ctx.ebp,spin,pivot,from,to,velocity,dt,k);
    }
    if (!moved && app::Get().debris_physics) moved=Step(from,to,velocity,dt,Kind::Fragment,ctx.ebp);
    if (moved) {
        // Restart native damping in the new direction after contact. Mark
        // this segment consumed so native collision cannot bounce it twice.
        float speed=std::sqrt(Dot(velocity,velocity));
        Vec dir=speed>.0001f ? velocity*(1/speed) : Vec{0,1,0};
        std::memcpy(body+0x30,&dir,12);
        std::memcpy(body+0x18,&speed,4);
        std::memset(body+0x24,0,4);
        std::memset(body+0x2c,0,4);
        std::memcpy(body+0x68,&to,12);
    }
    std::memcpy(body+0x5c,&to,12);
    std::memcpy(stack+0xa8,&to,12);
}

// 17B7A3: the fragment's transform (esp+0x84, 3 axes then its place) about to be copied into its scene node: PhysX's
// turn in place of the game's spin once the fragment is a body (FragmentPose leaves it alone otherwise)
void Debris_FragmentPose(X86Context& ctx, uint8_t* base) {
    if (!PhysxFragments()) return;
    float m[12],place[3];
    std::memcpy(m,base+ctx.esp+0x84,48);
    std::memcpy(place,base+ctx.ebp+0x5c,12);
    if (gpu::physx_debris::FragmentPose(ctx.ebp,m,place)) std::memcpy(base+ctx.esp+0x84,m,48);
}
