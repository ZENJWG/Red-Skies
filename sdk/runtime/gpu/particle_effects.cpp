// The particle effects' shared database (particle_effects.h)
#include "gpu/particle_effects.h"

#include <cctype>
#include <cstring>
#include <mutex>
#include <string>

namespace gpu::particles {

namespace {
// The game's particle textures by what they show, so each effect is replaced by its own kind: smoke, mist and
// spray; fire and explosions; dust clouds; lights and sparks; electric arcs; light shafts; shockwave shells; tracer
// filaments; and solid objects for debris
constexpr ParticleKind kKinds[] = {
    {0x007c10934abf2659ull, 3, 0, 0, Family::Card, "damage_small1.tga"},  // damage_small1.tga
    {0x04fa19fcec1da04bull, 8, 0, 0, Family::Electric, "bolt!4.tga"},  // bolt!4.tga
    {0x07b3abe35e22a2c7ull, 0, 0, 0, Family::Smoke, "extrusion_smoke2.tga"},  // extrusion_smoke2.tga
    {0x08f1edc25a481bfaull, 8, 0, 0, Family::Electric, "lightninghit1.tga"},  // lightninghit1.tga
    {0x093e85503a2aae91ull, 0, 0, 1, Family::Fire, "extrusion_fire2.tga"},  // extrusion_fire2.tga
    {0x0a37c355776f9105ull, 0, 1, 0, Family::Mist, "cloudpuff.tga"},  // cloudpuff.tga (sub 1: mist)
    {0x0b7a7961a5a94666ull, 3, 0, 0, Family::Card, "decal_grass_crater.tga"},  // decal_grass_crater.tga
    {0x0bacac1c3f42f9c1ull, 0, 0, 1, Family::Explosion, "15_frame!6.tga"},  // 15_frame!6.tga
    {0x0bda355fba66bcc5ull, 3, 0, 0, Family::Card, "waterfall2.tga"},  // waterfall2.tga (falling streaks: the card)
    {0x0c55a982d0b570a8ull, 0, 0, 1, Family::Explosion, "15_frame!12.tga"},  // 15_frame!12.tga
    {0x110afbda08a0d777ull, 2, 0, 0, Family::Dust, "blast_dirt1.tga"},  // blast_dirt1.tga
    {0x144723ebb7a5f2fbull, 0, 0, 1, Family::Explosion, "15_frame!8.tga"},  // 15_frame!8.tga
    {0x159d64cb42e53436ull, 10, 0, 0, Family::Card, "lightcone.tga"},  // lightcone.tga
    {0x1bcee3d2fba4e40cull, 0, 0, 1, Family::Explosion, "fireball_a!8.tga"},  // fireball_a!8.tga
    {0x1e607c5f08d37f08ull, 2, 0, 0, Family::Dust, "duststorm.tga"},  // duststorm.tga
    {0x20a1922e5804a775ull, 4, 0, 0, Family::Shockwave, "firering_add.tga"},  // firering_add.tga
    {0x231bc66a4cbd8881ull, 0, 0, 1, Family::Explosion, "15_frame!5.tga"},  // 15_frame!5.tga
    {0x259aa12fae2c2afdull, 0, 0, 1, Family::Explosion, "15_frame!7.tga"},  // 15_frame!7.tga
    {0x29b090f8936c29b0ull, 0, 0, 1, Family::Explosion, "15_frame!4.tga"},  // 15_frame!4.tga
    {0x2bc0ce7ce4306a0aull, 0, 0, 0, Family::Water, "splash2.tga"},  // splash2.tga
    {0x31d6ce17281586d9ull, 0, 0, 1, Family::Explosion, "fireball_a!7.tga"},  // fireball_a!7.tga
    {0x3a67c96143db8b90ull, 3, 0, 0, Family::Card, "ripples.tga"},  // ripples.tga
    {0x3b0222cf2c05d0cdull, 0, 0, 1, Family::Explosion, "fireball_a!3.tga"},  // fireball_a!3.tga
    {0x3b33d7c868128345ull, 3, 0, 0, Family::Card, "decal_dirt_crater.tga"},  // decal_dirt_crater.tga
    {0x3b761087ef39164cull, 3, 0, 0, Family::Card, "waterfall1.tga"},  // waterfall1.tga (falling streaks: the card)
    {0x499166e4c77497ccull, 8, 0, 0, Family::Electric, "bolt!0.tga"},  // bolt!0.tga
    {0x4d56f88377654f77ull, 8, 0, 0, Family::Electric, "bolt!7.tga"},  // bolt!7.tga
    {0x5166cad5d68d4c1aull, 0, 0, 0, Family::Water, "bullet_water.tga"},  // bullet_water.tga
    {0x558d733348ca4360ull, 0, 0, 1, Family::Explosion, "15_frame!10.tga"},  // 15_frame!10.tga
    {0x5d8898343d308de6ull, 4, 0, 0, Family::Shockwave, "firering.tga"},  // firering.tga
    {0x5ff15eb015af27a2ull, 8, 0, 0, Family::Electric, "bolt!1.tga"},  // bolt!1.tga
    {0x6247d56470ff3c1aull, 0, 0, 1, Family::Fire, "extrusion_fire1.tga"},  // extrusion_fire1.tga
    {0x6254858d4cbcea3bull, 0, 0, 1, Family::Fire, "aa_flak_flame.tga"},  // aa_flak_flame.tga
    {0x67ea1bd4d86ea6edull, 3, 0, 0, Family::Card, "decal_rock.tga"},  // decal_rock.tga
    {0x6b3eb88095f68b94ull, 3, 0, 0, Family::Card, "decal_brickwall_aagun.tga"},  // decal_brickwall_aagun.tga
    {0x6ccbb7f1ef0f30c8ull, 3, 0, 0, Family::Card, "decal_brickwall.tga"},  // decal_brickwall.tga
    {0x79f7d38df63d714cull, 3, 0, 0, Family::Card, "boatwake2.tga"},  // boatwake2.tga (foam on the water: the card)
    {0x7a27661e42ab08fdull, 3, 0, 0, Family::Card, "damage_small2.tga"},  // damage_small2.tga
    {0x7ef9666b74122f49ull, 0, 0, 1, Family::Explosion, "fireball_a!5.tga"},  // fireball_a!5.tga
    {0x80761dc0b97230eeull, 0, 0, 1, Family::Explosion, "fireball_a!0.tga"},  // fireball_a!0.tga
    {0x8947701f125b2a88ull, 0, 0, 1, Family::Explosion, "fireball_a!1.tga"},  // fireball_a!1.tga
    {0x8d6ac0b3ef7c4093ull, 8, 0, 0, Family::Electric, "bolt!2.tga"},  // bolt!2.tga
    {0x95a5e14ca84f8132ull, 0, 0, 1, Family::Explosion, "blast1.tga"},  // blast1.tga
    {0x96cbbf6b5f0fbccaull, 0, 0, 1, Family::Explosion, "15_frame!9.tga"},  // 15_frame!9.tga
    {0x98556debbe2f6f5full, 0, 1, 0, Family::Mist, "cloudpuff2.tga"},  // cloudpuff2.tga
    {0x9f265093fbc605f9ull, 0, 0, 1, Family::Explosion, "15_frame!13.tga"},  // 15_frame!13.tga
    {0xa90f6e21f2ae6ddeull, 3, 0, 0, Family::Card, "pa__faneffect.tga"},  // pa__faneffect.tga
    {0xa9c9543300f7c443ull, 8, 0, 0, Family::Electric, "bolt!6.tga"},  // bolt!6.tga
    {0xab4d53e5b2c527adull, 6, 0, 0, Family::Glow, "corona.tga"},  // corona.tga
    {0xae2d097633a14764ull, 0, 0, 1, Family::Explosion, "fireball_a!6.tga"},  // fireball_a!6.tga
    {0xaeb786450b06a0acull, 4, 0, 0, Family::Shockwave, "shockwave_blue.tga"},  // shockwave_blue.tga
    {0xaf2ad1cad1e55fdbull, 6, 0, 0, Family::Glow, "flare_blue.tga"},  // flare_blue.tga
    {0xb2b78397f82946daull, 0, 0, 1, Family::Explosion, "fireball_a!2.tga"},  // fireball_a!2.tga
    {0xb70d3b7e3727c143ull, 4, 0, 0, Family::Shockwave, "shockwave1.tga"},  // shockwave1.tga
    {0xb9d766732065d89cull, 8, 0, 0, Family::Electric, "bolt!5.tga"},  // bolt!5.tga
    {0xbc119e6434e98695ull, 0, 0, 1, Family::Explosion, "15_frame!3.tga"},  // 15_frame!3.tga
    {0xc7e65f5360e73636ull, 0, 0, 0, Family::Water, "splash1.tga"},  // splash1.tga
    {0xcd78aab0f144125aull, 0, 0, 1, Family::Explosion, "15_frame!0.tga"},  // 15_frame!0.tga
    {0xcff291803c0dab30ull, 0, 0, 0, Family::Smoke, "extrusion_smoke1.tga"},  // extrusion_smoke1.tga
    {0xd51c0ee0de25e9bfull, 8, 0, 0, Family::Electric, "bolt!3.tga"},  // bolt!3.tga
    {0xd5c923a76c87a671ull, 0, 0, 1, Family::Explosion, "fireball2.tga"},  // fireball2.tga
    {0xd6dff7b34fcd9f26ull, 6, 0, 0, Family::Glow, "flare_red.tga"},  // flare_red.tga
    {0xd9efde214923dd33ull, 0, 0, 1, Family::Explosion, "15_frame!11.tga"},  // 15_frame!11.tga
    {0xdade2ddd1d2df1b9ull, 0, 0, 1, Family::Explosion, "fireball7.tga"},  // fireball7.tga
    {0xdbc52fcbace5105aull, 3, 0, 0, Family::Card, "decal_cement.tga"},  // decal_cement.tga
    {0xe1164129da735004ull, 0, 0, 1, Family::Explosion, "15_frame!1.tga"},  // 15_frame!1.tga
    {0xe67948f221d82513ull, 0, 0, 1, Family::Explosion, "fireball_a!4.tga"},  // fireball_a!4.tga
    {0xe881cf24832bc76cull, 3, 0, 0, Family::Card, "boatwake1.tga"},  // boatwake1.tga (foam on the water: the card)
    {0xeed762c28640c06eull, 0, 0, 1, Family::Explosion, "blast4.tga"},  // blast4.tga
    {0xf10ea38bee496298ull, 8, 0, 0, Family::Electric, "lightningbolt.tga"},  // lightningbolt.tga
    {0xf563205f85690845ull, 0, 0, 1, Family::Explosion, "15_frame!2.tga"},  // 15_frame!2.tga
    {0xf95acf4361e65bd6ull, 0, 0, 0, Family::Smoke, "blast3.tga"},  // blast3.tga (dark dirt smoke, not fire)
    {0x182574a762242606ull, 5, 0, 0, Family::Tracer, "tracer_aagun_flak.tga"},  // tracer_aagun_flak.tga
    {0x24c2970d2f6956e2ull, 5, 0, 0, Family::Tracer, "tracer_gatling.tga"},  // tracer_gatling.tga
    {0x347939b286a47c4eull, 5, 0, 0, Family::Tracer, "tracer_orange!1.tga"},  // tracer_orange!1.tga
    {0x4e1a62ec15ebab46ull, 5, 0, 0, Family::Tracer, "tracer!2.tga"},  // tracer!2.tga
    {0x4e3b4340214108efull, 5, 0, 0, Family::Tracer, "tracer!0.tga"},  // tracer!0.tga
    {0x5f01637815961cabull, 5, 0, 0, Family::Tracer, "tracer_orange!0.tga"},  // tracer_orange!0.tga
    {0x63a7f229a87e707aull, 5, 0, 0, Family::Tracer, "tracer!1.tga"},  // tracer!1.tga
    {0xaa590b7c46dcda64ull, 5, 0, 0, Family::Tracer, "tracer_orange!3.tga"},  // tracer_orange!3.tga
    {0xf3f223492f9b6e60ull, 5, 0, 0, Family::Tracer, "tracer_orange!2.tga"},  // tracer_orange!2.tga
    {0xf88e0dbf27f69313ull, 5, 0, 0, Family::Tracer, "tracer_machinegun.tga"},  // tracer_machinegun.tga
    {0xfa1eebe452fa51aaull, 5, 0, 0, Family::Tracer, "tracer!3.tga"},  // tracer!3.tga
    {0xb4ca6c62a9a588dbull, 3, 0, 0, Family::Card, "holedmg_glow.tga"},  // holedmg_glow.tga (a damage hole's glowing patch: the card kept)
    {0xc0a3d3bddff914edull, 10, 0, 0, Family::Card, "pa_projectionlight.tga"},  // pa_projectionlight.tga
    {0x5b6ee57f98f115f3ull, 3, 0, 0, Family::Card, "tornado_small.tga"},  // tornado_small.tga (a tall funnel: the card)
    {0x08a8572eea07cfd1ull, 6, 0, 0, Family::Glow, "flakshell2.tga"},  // flakshell2.tga (a flak shell in flight: a white glowing ball, not debris)
    {0x218d1fcd3cd3244full, 6, 0, 0, Family::Glow, "beacon_white.tga"},  // beacon_white.tga
    {0x3c16abf02eeb699dull, 6, 0, 0, Family::Glow, "flakshell.tga"},  // flakshell.tga (a flak shell in flight: a white glowing ball, not debris)
    {0x52b28124121881c7ull, 9, 0, 0, Family::Debris, "rock1.tga"},  // rock1.tga
    {0x74b0fb3d812a7118ull, 6, 0, 0, Family::Glow, "pa_roomglow.tga"},  // pa_roomglow.tga
    {0xaecf2460c5a9a689ull, 9, 0, 0, Family::Debris, "wep_debris_edge.tga"},  // wep_debris_edge.tga
    {0x00a473be985a9989ull, 6, 0, 0, Family::Glow, "strobe_white.tga"},  // strobe_white.tga
    {0x04fb843faf36c6baull, 0, 0, 0, Family::Smoke, "burst3.tga"},  // burst3.tga (a flak burst's lingering white smoke, not fire)
    {0x05c72a52a696b788ull, 9, 0, 0, Family::Debris, "debris_rock_grey1.tga"},  // debris_rock_grey1.tga
    {0x09a849444e630565ull, 1, 0, 1, Family::Glow, "muzzle_machine_side.tga"},  // muzzle_machine_side.tga
    {0x0bc07a86fcc21cc0ull, 0, 0, 0, Family::Smoke, "smoke4.tga"},  // smoke4.tga
    {0x0d15fa8af0c4583dull, 7, 0, 0, Family::Spark, "sparks1.tga"},  // sparks1.tga
    {0x0f2a11c5b7e6a025ull, 2, 0, 0, Family::Dust, "bullet_dirt.tga"},  // bullet_dirt.tga
    {0x1358bbdd61ab5220ull, 1, 0, 1, Family::Glow, "flakflash.tga"},  // flakflash.tga
    {0x15b0b8bb304f017bull, 6, 0, 0, Family::Glow, "rocketflare.tga"},  // rocketflare.tga
    {0x1acdf2bf0d59fc70ull, 1, 0, 1, Family::Glow, "boost.tga"},  // boost.tga
    {0x1c122cd784e5c3c9ull, 1, 0, 1, Family::Glow, "rocketexhaust_ap.tga"},  // rocketexhaust_ap.tga
    {0x1f39ab99eb9c9d99ull, 0, 0, 1, Family::Explosion, "fireball3.tga"},  // fireball3.tga
    {0x24e13a0389b11d5bull, 0, 0, 1, Family::Explosion, "fireball.tga"},  // fireball.tga
    {0x24e6c22e6724062full, 3, 0, 0, Family::Card, "decal_blast1.tga"},  // decal_blast1.tga
    {0x281a51f32d14e817ull, 2, 0, 0, Family::Dust, "bullet_grass.tga"},  // bullet_grass.tga
    {0x289360b1c1c9b3d4ull, 0, 0, 0, Family::Smoke, "smoke2.tga"},  // smoke2.tga
    {0x2e83a1d941b5ed6dull, 0, 0, 1, Family::Explosion, "fireball0.tga"},  // fireball0.tga
    {0x30a6949a8ed3d214ull, 2, 0, 0, Family::Dust, "bullet_wood.tga"},  // bullet_wood.tga
    {0x31ecefc42d46f1a8ull, 1, 0, 1, Family::Glow, "muzzle_rocket_end.tga"},  // muzzle_rocket_end.tga
    {0x3282fe1a497d1bb3ull, 3, 0, 0, Family::Card, "mask_far.tga"},  // mask_far.tga
    {0x33105b9940901956ull, 0, 0, 0, Family::Smoke, "smoke0.tga"},  // smoke0.tga
    {0x33ba89dde9b39ad7ull, 0, 0, 1, Family::Fire, "fire_flame1.tga"},  // fire_flame1.tga
    {0x376b5f4f1a824f65ull, 6, 0, 0, Family::Glow, "pa_greenglow.tga"},  // pa_greenglow.tga
    {0x3985325012578ef1ull, 0, 0, 0, Family::Smoke, "smoke5.tga"},  // smoke5.tga
    {0x39bd8437fd59b9a8ull, 3, 0, 0, Family::Card, "decal_default.tga"},  // decal_default.tga
    {0x3e69a3c883c7cb87ull, 1, 0, 1, Family::Glow, "muzzle_rocket_side.tga"},  // muzzle_rocket_side.tga
    {0x47dba1ba245189e3ull, 0, 0, 0, Family::Smoke, "smoke7.tga"},  // smoke7.tga
    {0x4864d25d227362a7ull, 0, 0, 0, Family::Smoke, "aaflak_smoke_fire.tga"},  // aaflak_smoke_fire.tga
    {0x4ae40d94de36a69bull, 0, 0, 1, Family::Fire, "fire_smoke1.tga"},  // fire_smoke1.tga (an orange glowing puff of flame)
    {0x4fda74378247a3dbull, 1, 0, 1, Family::Glow, "muzzle_machine_end.tga"},  // muzzle_machine_end.tga
    {0x50424be537323ccbull, 0, 0, 0, Family::Smoke, "smoke10.tga"},  // smoke10.tga
    {0x533665257c3e44b8ull, 1, 0, 1, Family::Glow, "muzzle_flak_end.tga"},  // muzzle_flak_end.tga
    {0x55fdf1053a92ddfbull, 9, 4, 0, Family::Debris, "bullet_glass2.tga"},  // bullet_glass2.tga
    {0x5665e98c7351b152ull, 6, 0, 0, Family::Glow, "pa_blueglow.tga"},  // pa_blueglow.tga
    {0x58f4922eafc84a85ull, 9, 0, 0, Family::Debris, "debris_rock_red1.tga"},  // debris_rock_red1.tga
    {0x5c9f175aaf544fb9ull, 9, 4, 0, Family::Debris, "bullet_glass.tga"},  // bullet_glass.tga
    {0x60f33e5c65f69779ull, 6, 0, 0, Family::Glow, "strobe_yellow.tga"},  // strobe_yellow.tga
    {0x6338a7d60ac0b11cull, 0, 0, 1, Family::Explosion, "fireball1.tga"},  // fireball1.tga
    {0x638a4e8c68db5084ull, 1, 0, 1, Family::Glow, "muzzleglow1.tga"},  // muzzleglow1.tga
    {0x674fc965e43c05d1ull, 1, 0, 1, Family::Glow, "muzzle_flak_side.tga"},  // muzzle_flak_side.tga
    {0x6a39bca86dba7a06ull, 0, 0, 1, Family::Explosion, "blast2.tga"},  // blast2.tga
    {0x6ae56cddc3ed9783ull, 6, 0, 0, Family::Glow, "pa_yellowglow.tga"},  // pa_yellowglow.tga
    {0x72ad36a6b965df8full, 6, 0, 0, Family::Glow, "headlight.tga"},  // headlight.tga
    {0x76329f0da1b92b68ull, 0, 0, 0, Family::Smoke, "smoke6.tga"},  // smoke6.tga
    {0x79b22192f409b36bull, 6, 0, 0, Family::Glow, "flare.tga"},  // flare.tga
    {0x7ec29ba05694d601ull, 6, 0, 0, Family::Glow, "strobe_streetlight.tga"},  // strobe_streetlight.tga
    {0x804b73307d0030c4ull, 3, 0, 0, Family::Card, "mask_near.tga"},  // mask_near.tga
    // the water drops a blast or a splash flings (flat white blobs with ragged edges): spray, redrawn as ours. As
    // debris they were left to the game, its picture drawn close by as white balls ringed in spikes
    {0x825356bb31dc4118ull, 0, 0, 0, Family::Water, "waterdrop2.tga"},  // waterdrop2.tga
    {0x83be9da1fb8a648cull, 3, 0, 0, Family::Card, "feather.tga"},  // feather.tga
    {0x867dc5d99f9c6384ull, 0, 0, 1, Family::Fire, "fire_flame2.tga"},  // fire_flame2.tga
    {0x8b81018182b99649ull, 0, 0, 0, Family::Smoke, "smoke9.tga"},  // smoke9.tga
    {0x9ae2caa9d882800eull, 6, 0, 0, Family::Glow, "strobe_red.tga"},  // strobe_red.tga
    {0x9bbbdde3bccf18b3ull, 1, 0, 1, Family::Glow, "muzzle_machine_end!1.tga"},  // muzzle_machine_end!1.tga
    {0x9e4232b2ce80ed2full, 6, 0, 0, Family::Glow, "strobe_blue.tga"},  // strobe_blue.tga
    {0xa0aa1b70522cb6cbull, 0, 0, 0, Family::Smoke, "smoke11.tga"},  // smoke11.tga
    {0xa2651379461af16aull, 6, 0, 0, Family::Glow, "strobe_green.tga"},  // strobe_green.tga
    {0xa3a62f6fa6a0c06aull, 0, 0, 1, Family::Explosion, "fireball4.tga"},  // fireball4.tga
    {0xace701fe451cd268ull, 3, 0, 0, Family::Card, "bullet.tga"},  // bullet.tga
    {0xaf145bebb4d91825ull, 1, 0, 0, Family::Glow, "burst1.tga"},  // burst1.tga (a flak burst's white flash: glowing gas)
    {0xb1e196ae077451d0ull, 0, 0, 1, Family::Explosion, "fireball6.tga"},  // fireball6.tga
    {0xb926406dabe7c11cull, 0, 0, 0, Family::Smoke, "smoke8.tga"},  // smoke8.tga
    {0xba6c43026eae830aull, 9, 0, 0, Family::Debris, "bullet_rock_debris.tga"},  // bullet_rock_debris.tga
    {0xbac17de026ee0badull, 1, 0, 1, Family::Glow, "muzzle_gun40_end.tga"},  // muzzle_gun40_end.tga
    {0xbc68688774d9b176ull, 7, 0, 0, Family::Spark, "spark1.tga"},  // spark1.tga
    {0xc2784165bd3be4a5ull, 0, 0, 0, Family::Water, "waterdrop.tga"},  // waterdrop.tga (spray: see waterdrop2)
    {0xc654a6b1fa353c42ull, 0, 0, 0, Family::Water, "splash.tga"},  // splash.tga
    {0xc893c23dc32c7680ull, 1, 0, 1, Family::Glow, "muzzle_machine_end!0.tga"},  // muzzle_machine_end!0.tga
    {0xcc85264be4732feeull, 9, 2, 0, Family::Debris, "debris_wood.tga"},  // debris_wood.tga
    {0xd64226fc40a5ff06ull, 5, 1, 0, Family::Tracer, "tracer1.tga"},  // tracer1.tga (sub 1: a streak drawn in a square texture)
    {0xd7d38bb640b85a65ull, 1, 0, 1, Family::Glow, "muzzle_gun40_side.tga"},  // muzzle_gun40_side.tga
    {0xdd5e8f40f8fc1038ull, 6, 0, 0, Family::Glow, "rocketflare_red.tga"},  // rocketflare_red.tga
    {0xde0c215b797221a2ull, 3, 0, 0, Family::Card, "decal_zepbag.tga"},  // decal_zepbag.tga
    {0xe22fc76dafc9402aull, 6, 0, 0, Family::Glow, "rocketflareorange.tga"},  // rocketflareorange.tga
    {0xe828c0963dddc07bull, 6, 0, 0, Family::Glow, "rocketflare_blue.tga"},  // rocketflare_blue.tga
    {0xe9d7aa46ba172249ull, 0, 0, 0, Family::Smoke, "smoke3.tga"},  // smoke3.tga
    {0xeff7ebdc0c8466bcull, 2, 0, 0, Family::Dust, "bullet_cement.tga"},  // bullet_cement.tga
    {0xf3b270b9ed996196ull, 9, 3, 0, Family::Debris, "shell_70mm.tga"},  // shell_70mm.tga
    {0xf43bed19dc5718a9ull, 0, 0, 1, Family::Explosion, "burst2.tga"},  // burst2.tga
    {0xf501a0a5a55054c9ull, 0, 0, 1, Family::Explosion, "fireball5.tga"},  // fireball5.tga
    {0xf7617bad9a24013cull, 0, 0, 0, Family::Smoke, "smoke1.tga"},  // smoke1.tga
    {0xfdb392be42762290ull, 9, 1, 0, Family::Debris, "dirt_debris.tga"},  // dirt_debris.tga
    {0xfe4e39083b679a0bull, 7, 0, 0, Family::Spark, "sparks2.tga"},  // sparks2.tga
    {0xff59058777123ad7ull, 0, 1, 0, Family::Mist, "cloudpuff3.tga"},  // cloudpuff3.tga
    {0x62c76293be3e5c01ull, 6, 0, 0, Family::Glow, "particle.tga"},  // particle.tga
    {0x1249aa2993ce4e2bull, 6, 0, 0, Family::Glow, "particle2.tga"},  // particle2.tga
};

std::mutex g_lock;
std::vector<Spawn> g_spawns;
size_t g_next = 0;  // past kMaxSpawns: the slot the next birth overwrites
}  // namespace

const ParticleKind* AllParticleKinds(size_t& count) {
    count = sizeof(kKinds) / sizeof(kKinds[0]);
    return kKinds;
}

const ParticleKind* FindParticleKind(uint64_t key) {
    for (const ParticleKind& k : kKinds)
        if (k.key == key) return &k;
    return nullptr;
}

bool RocketExhaust(uint64_t key) { return key == 0x1c122cd784e5c3c9ull; }

bool RocketFlare(uint64_t key) { return key == 0x15b0b8bb304f017bull; }

bool Lamp(uint64_t key) {
    switch (key) {
        case 0xab4d53e5b2c527adull:  // corona
        case 0xaf2ad1cad1e55fdbull:  // flare_blue
        case 0xd6dff7b34fcd9f26ull:  // flare_red
        case 0x79b22192f409b36bull:  // flare
        case 0x218d1fcd3cd3244full:  // beacon_white
        case 0x00a473be985a9989ull:  // strobe_white
        case 0x60f33e5c65f69779ull:  // strobe_yellow
        case 0x7ec29ba05694d601ull:  // strobe_streetlight
        case 0x9ae2caa9d882800eull:  // strobe_red
        case 0x9e4232b2ce80ed2full:  // strobe_blue
        case 0xa2651379461af16aull:  // strobe_green
        case 0xdd5e8f40f8fc1038ull:  // rocketflare_red
        case 0xe22fc76dafc9402aull:  // rocketflareorange
        case 0xe828c0963dddc07bull:  // rocketflare_blue
            return true;
        default: return false;
    }
}

bool BoostFlame(uint64_t key) { return key == 0x1acdf2bf0d59fc70ull; }

bool FlakFlash(uint64_t key) { return key == 0xaf145bebb4d91825ull; }

bool MuzzleFlash(uint64_t key) {
    switch (key) {
    case 0x09a849444e630565ull:  // muzzle_machine_side.tga
    case 0x1358bbdd61ab5220ull:  // flakflash.tga
    case 0x31ecefc42d46f1a8ull:  // muzzle_rocket_end.tga
    case 0x3e69a3c883c7cb87ull:  // muzzle_rocket_side.tga
    case 0x4fda74378247a3dbull:  // muzzle_machine_end.tga
    case 0x533665257c3e44b8ull:  // muzzle_flak_end.tga
    case 0x638a4e8c68db5084ull:  // muzzleglow1.tga
    case 0x674fc965e43c05d1ull:  // muzzle_flak_side.tga
    case 0x9bbbdde3bccf18b3ull:  // muzzle_machine_end!1.tga
    case 0xbac17de026ee0badull:  // muzzle_gun40_end.tga
    case 0xc893c23dc32c7680ull:  // muzzle_machine_end!0.tga
    case 0xd7d38bb640b85a65ull:  // muzzle_gun40_side.tga
        return true;
    default:
        return false;
    }
}

uint32_t RedSkiesLook(uint64_t key) {
    if (Lamp(key) || FlakFlash(key)) return 4;
    const ParticleKind* k = FindParticleKind(key);
    if (k && k->family == Family::Tracer) return 1;
    if (MuzzleFlash(key)) return 5;
    if (RocketExhaust(key) || BoostFlame(key)) return 2;
    if (RocketFlare(key)) return 3;
    if (!k) return 0;
    auto is = [&](const char* n) { return _stricmp(k->name, n) == 0; };
    switch (k->family) {
    case Family::Shockwave: return is("firering.tga") || is("firering_add.tga") ? 7 : 6;
    case Family::Electric: return 8;
    case Family::Debris: return k->sub == 4 ? 10 : k->sub == 3 ? 11 : 9;
    case Family::Glow:
        // points of light (a headlight, a flak shell in flight, a lit porthole): lamps; broad dim glows: soft
        if (is("headlight.tga") || is("flakshell.tga") || is("flakshell2.tga") || is("particle2.tga") ||
            is("pa_greenglow.tga") || is("pa_blueglow.tga") || is("pa_yellowglow.tga"))
            return 4;
        if (is("pa_roomglow.tga") || is("particle.tga")) return 12;
        return 0;
    case Family::Card: return k->mode == 10 ? 13 : 0;  // (decals, wakes and waterfalls keep the game's picture)
    default: return 0;
    }
}

bool Ribbon(uint64_t key) {
    switch (key) {
    case 0xcff291803c0dab30ull:  // extrusion_smoke1.tga
    case 0x07b3abe35e22a2c7ull:  // extrusion_smoke2.tga
    case 0x6247d56470ff3c1aull:  // extrusion_fire1.tga
    case 0x093e85503a2aae91ull:  // extrusion_fire2.tga
        return true;
    default:
        return false;
    }
}

uint32_t ImpactMaterial(const char* texture, Family family) {
    char low[32] = {};
    for (size_t i = 0; i < sizeof(low) - 1 && texture[i]; i++) low[i] = char(std::tolower(uint8_t(texture[i])));
    auto has = [&](const char* w) { return std::strstr(low, w) != nullptr; };
    if (has("glass")) return 6;
    if (has("wood") || has("splinter")) return 2;
    if (has("grass") || has("leaf") || has("foliage")) return 7;
    if (has("cement") || has("concrete") || has("rock") || has("stone") || has("brick")) return 3;
    if (has("dirt") || has("sand") || has("mud") || has("soil")) return 4;
    if (has("bullet_water") || has("splash")) return 5;
    if (has("spark") || has("metal")) return 1;
    // a family without its texture telling: sparks are struck metal, dust the ground's dirt
    return family == Family::Spark ? 1u : family == Family::Dust ? 4u : 0u;
}

uint32_t PictureShape(const char* texture) {
    auto is = [&](const char* w) { return _strnicmp(texture, w, std::strlen(w)) == 0; };
    if (is("splash2")) return 6;
    if (is("splash1") || is("blast_dirt") || is("blast3")) return 1;
    if (is("splash") || is("bullet_")) return 2;
    if (is("waterdrop")) return 3;
    if (is("blast") || is("burst2")) return 4;
    if (is("fire_flame") || is("aa_flak_flame")) return 5;
    return 0;
}

const ParticleKind* KindByName(const char* name) {
    if (!name || !*name) return nullptr;
    const char* base = name;
    for (const char* c = name; *c; c++)
        if (*c == '/' || *c == '\\') base = c + 1;
    for (const ParticleKind& k : kKinds)
        if (_stricmp(k.name, base) == 0) return &k;
    return nullptr;
}

Family FamilyByName(const char* name) {
    if (!name || !*name) return Family::Unknown;
    // the table first (its families are the game's textures as they look): the words below are a guess for a name it
    // does not have. By the words alone "rocket" read as rock (rocket flares and exhausts threw off debris), a flak
    // gun's muzzle flash as an explosion, ground decals as explosions, debris and dust, waterfalls and wakes as spray
    if (const ParticleKind* k = KindByName(name)) return k->family;
    std::string n(name);
    for (char& c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
    auto has = [&](const char* w) { return n.find(w) != std::string::npos; };
    if (has("shell") || has("debris") || (has("rock") && !has("rocket")) || has("wood") || has("glass") || has("chunk")) return Family::Debris;
    if (has("tracer")) return Family::Tracer;
    if (has("spark")) return Family::Spark;
    if (has("bolt") || has("lightning") || has("arc")) return Family::Electric;
    if (has("ring") || has("shock")) return Family::Shockwave;
    if (has("blast_dirt") || has("dust") || has("dirt") || has("sand")) return Family::Dust;
    // burst1.tga, a flak burst's and a shot's white flash: glowing gas as in the table above, never an explosion
    // (each round into the sea had played a whole explosion, its flash a white blob over the water)
    if (n.rfind("burst1", 0) == 0 && (n.size() == 6 || !std::isdigit(static_cast<unsigned char>(n[6]))))
        return Family::Glow;
    if (has("fireball") || has("frame") || has("burst") || has("explo") || has("flak") || has("blast"))
        return Family::Explosion;
    if (has("fire") || has("flame") || has("burn")) return Family::Fire;
    if (has("smoke") || has("steam") || has("damage")) return Family::Smoke;
    if (has("cloud") || has("mist") || has("fog")) return Family::Mist;
    if (has("water") || has("splash") || has("spray") || has("wake") || has("bubble")) return Family::Water;
    if (has("glow") || has("light") || has("flare") || has("lamp") || has("particle")) return Family::Glow;
    if (has("decal") || has("crater") || has("ripple") || has("waterfall")) return Family::Card;
    return Family::Unknown;
}

const char* FamilyName(Family f) {
    static const char* const kNames[] = {"unknown", "smoke", "fire", "explosion", "dust", "mist", "water",
                                         "spark", "tracer", "glow", "electric", "shockwave", "debris", "card",
                                         "ember", "rain"};
    const size_t i = size_t(f);
    return i < sizeof(kNames) / sizeof(kNames[0]) ? kNames[i] : "unknown";
}

bool Replaced(Family f) {
    switch (f) {
    case Family::Smoke: case Family::Fire: case Family::Explosion: case Family::Dust: case Family::Mist:
    // (tracers stay the game's: its vertex program builds each, turned to the camera, on the GPU; taken from the
    // vertices before it runs, a tracer seen from behind the guns was the unturned strip edge on, unseen)
    case Family::Water: case Family::Spark:
    // (shock rings: the game's place, size and fade, the front drawn ours, psquad; its picture of radial streaks,
    // left to the game, had stood as a white starburst under a rocket's splash and dark spindles in blast smoke)
    case Family::Shockwave:
        return true;
    default:
        return false;
    }
}

void PushSpawn(const Spawn& s) {
    std::lock_guard lock(g_lock);
    if (g_spawns.size() < kMaxSpawns) {
        g_spawns.push_back(s);
    } else {
        g_spawns[g_next] = s;
        g_next = (g_next + 1) % kMaxSpawns;
    }
}

uint32_t NameHash(const char* texture) {
    const char* base = texture ? texture : "";
    for (const char* c = base; *c; c++)
        if (*c == '/' || *c == '\\') base = c + 1;
    uint32_t h = 2166136261u;
    for (int i = 0; base[i] && i < 23; i++)
        h = (h ^ uint32_t(std::tolower(static_cast<unsigned char>(base[i])))) * 16777619u;
    return h;
}

std::vector<Spawn> TakeSpawns() {
    std::vector<Spawn> out;
    std::lock_guard lock(g_lock);
    out.swap(g_spawns);
    g_next = 0;
    return out;
}

}  // namespace gpu::particles
