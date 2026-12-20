#pragma once
#include <cstdint>

namespace gpu::terrain {
// These textures use alpha to blend detail. RGB must survive even at zero
// alpha. Match the damaged BC7 mip as well as the game's texture identity
// so corrected replacements for the same level can still load.
inline constexpr uint64_t LostCity = 0xc4f37ea23b56b95eull;
inline constexpr uint64_t DamagedMip(uint64_t key) {
    switch (key) {
        case LostCity: return 0xa118f2fdd6544583ull;
        case 0xc72ff1a41381c101ull: return 0x5266015d640ca3dcull;
        case 0xd3739ed4bc90f9ffull: return 0x6e52aa1865480923ull;
        case 0xd8b520f6bf6317b9ull: return 0xdcff33ec50e13c29ull;
        default: return 0;
    }
}
// Terrain classification is independent of replacement mip damage.
// The game uses alpha for layer blending, not holes in a shadow caster.
inline constexpr bool SolidTerrain(uint64_t key) {
    switch (key) {
        case 0x90e2f2723a5a751cull: // AZ_terrain_Boss
        case 0x7640cdbf4a1f27d2ull: // AZ_terrain_Maria
        case 0xc72ff1a41381c101ull: // AZ_terrain_Navajo
        case 0xd8b520f6bf6317b9ull: // AZ_terrain_Scouting
        case LostCity:
        case 0xd3739ed4bc90f9ffull: // mpl_az_terrain
        case 0x683ce366677e5931ull: // sh_valcano
        case 0xe1e04dcc374b43d0ull: // AZ_mesaWall
        case 0x487cb811d39c3dbcull: // AZ_mesaTops
        case 0x5adba00332345997ull: // MP_Cliff_a
        case 0x83cd7ae6daa951fcull: // MP_Cliff_Detail
        case 0xeb1dd58bac595cf1ull: // MP_landform08
            return true;
        default: return false;
    }
}
} // namespace gpu::terrain
