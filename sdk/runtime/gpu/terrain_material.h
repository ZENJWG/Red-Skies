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
} // namespace gpu::terrain
