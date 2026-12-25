#pragma once
// The particle effects' shared database (docs/GUIDE.md, Particles): what each of the game's particle textures shows,
// grouped into effect families, for the renderer (which reads a draw's texture) and the game's particle hooks (which
// read an emitter's texture name), and the queue of particle births the hooks hand the renderer.
//
// The game keeps owning its effects: when they start, where, how fast they move and how long they live. The modern
// particle system (gpu_particles.h) takes over only how they look.
#include <cstdint>
#include <vector>

namespace gpu::particles {

// an effect family: the kind of thing a particle shows, which decides how the modern system draws it and what it
// throws off (sparks, embers, smoke)
enum class Family : uint8_t {
    Unknown = 0,
    Smoke,      // smoke and steam puffs, damage trails
    Fire,       // flames, burning wrecks
    Explosion,  // fireballs, flak bursts, explosion flipbooks
    Dust,       // dust, dirt and sand clouds
    Mist,       // cloud puffs and mist
    Water,      // splashes and spray
    Spark,      // sparks
    Tracer,     // bullet tracers
    Glow,       // lamps, flares, glowing gas
    Electric,   // electric arcs, lightning
    Shockwave,  // shock rings
    Debris,     // solid fragments: rock, dirt clods, wood, casings, glass
    Card,       // decals, streaks and light shafts: kept as the game draws them
    Ember,      // (the modern system's own) glowing embers thrown off fire and explosions
    Rain,       // (the modern system's own) rain falling round the camera while the level's weather rains
    Count
};

// the game's particle textures, keyed as the texture packs key them (dumps/names.txt); mode as the 3D particles'
// ParticleVolume (0 smoke or fire, 1 glowing gas, 2 dust, 3 card, 4 shockwave, 5 tracer, 6 light, 7 sparks, 8 arc,
// 9 objects, 10 light shaft); sub the object's material; warm a burning one
struct ParticleKind {
    uint64_t key;
    uint8_t mode, sub, warm;
    Family family;
    const char* name = "";  // the game's texture file
};
const ParticleKind* FindParticleKind(uint64_t key);
// every one of the game's particle textures the table knows (the particle viewer's list)
const ParticleKind* AllParticleKinds(size_t& count);
// a rocket's motor flame (rocketexhaust_ap.tga): the game draws it, the modern system adds its heat haze and smoke trail
bool RocketExhaust(uint64_t key);
// a gun's muzzle flash (muzzle_*, flakflash, muzzleglow1): the game draws it (its vertex program turns it), with the
// modern look in the pixel shader (PixelKey::fxlook) under the modern particle system
bool MuzzleFlash(uint64_t key);
// a rocket's flare (rocketflare.tga, the white light at its motor): the game draws it, with the modern look
bool RocketFlare(uint64_t key);
// the game's lamps and lights (coronas, flares, strobes, beacons, coloured rocket flares):
// drawn by the shader as a point of light, their colour the texture's
bool Lamp(uint64_t key);
// the boost's flame (the afterburner), drawn as a flame like the muzzle flashes
bool BoostFlame(uint64_t key);
// burst1.tga, a flak burst's white flash: kept off explosions altogether, drawn as a lamp elsewhere (d3d12 Draw)
bool FlakFlash(uint64_t key);
// the Red Skies look of a game effect the Red Skies particle system leaves to the game to place (PixelKey::fxlook,
// shaders.cpp FxLookHlsl): 1 a tracer, 2 a rocket's or the boost's flame, 3 a rocket's flare, 4 a lamp, 5 a muzzle
// flash, 6 a shock ring, 7 a ring of fire, 8 an electric arc or lightning, 9 debris, 10 glass, 11 a shell casing,
// 12 a soft glow, 13 a light shaft; 0 the game's own picture
uint32_t RedSkiesLook(uint64_t key);
// a trail the game draws as one ribbon stretched along a rocket's or a burning wreck's path (extrusion_smoke1/2,
// extrusion_fire1/2): never redrawn as separate puffs (its segments came out as a lumpy brown column of round puffs
// and hard white triangles); the game draws it
bool Ribbon(uint64_t key);
// from an emitter's texture name (the hooks'), Unknown when the name says nothing
Family FamilyByName(const char* name);
// the table's entry for a texture file's name (any folder, any case), null when it has none
const ParticleKind* KindByName(const char* name);
// the surface an impact effect struck, from its texture's name (the game's are per material: bullet_wood, bullet_cement,
// bullet_dirt, bullet_grass, bullet_glass, bullet_water, sparks...): the GPU particles' materials (gpu_particles.h M_):
// 0 none, 1 metal, 2 wood, 3 stone, 4 sand and dirt, 5 water, 6 glass, 7 grass
uint32_t ImpactMaterial(const char* texture, Family family);
// the shape a game picture shows, for ours in its place (gpu_particles.h ShapeOf): 0 a soft puff or a fireball, 1 a
// burst of drops or clods, 2 a fan thrown up from its foot, 3 a drop, 4 a blast's flash, 5 tongues of flame, 6 a cloud
// of fine drops
uint32_t PictureShape(const char* texture);
// a short name for logs
const char* FamilyName(Family f);
// whether the modern system draws this family in place of the game's draw (smoke, fire, explosions, dust, mist,
// water, sparks, tracers); the rest (lights, arcs, rings, objects, cards) stay the game's own
bool Replaced(Family f);

// a particle born in the game: where, how fast and in which family, which particle of which emitter, how long the
// game gave it and when. The hooks push these as the game spawns its particles (copied, so the game's memory is never
// read off its thread); the renderer takes them once a frame
struct Spawn {
    float pos[3];
    float vel[3];
    Family family;
    uint32_t emitter;     // the game's emitter (its address)
    uint32_t generation;  // that emitter's load: an address a later emitter reuses counts on
    uint32_t particle;    // the game's particle (its address)
    float life;           // its lifetime as the game set it, seconds (+0x3C); 0 when unread
    double time;          // the game's clock at its birth, seconds; 0 when the game's clock is not known
    char texture[24];     // its emitter's texture name (cut short past 23 characters)
    // how the game would move and show it, for ours in its place (gpu_particles.h P_GAME)
    float accel[3];
    float top_speed;       // held to this; below 0 not held
    float size, size_end;  // its quad's whole width at birth and at its end; 0 when unread
    float col[3];          // the colour the game tints its texture with
};
// a texture's name without its folder, any case, as a number
uint32_t NameHash(const char* texture);
void PushSpawn(const Spawn& s);
// the births since the last call (at most kMaxSpawns: past it the oldest of the frame are kept)
std::vector<Spawn> TakeSpawns();
inline constexpr size_t kMaxSpawns = 8192;

}  // namespace gpu::particles
