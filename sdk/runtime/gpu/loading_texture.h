#pragma once
#include <cstdint>
namespace gpu {
// These are original level-zero keys, not hashes of replacement PNGs.
inline constexpr bool LoadingPicture(uint64_t key) {
    switch (key) {
        case 0x5bb9afb9a0e830ddull: case 0x19e219389f777c6full:
        case 0x93ce408a3f5712beull: case 0x781655bfa3dcadcdull:
        case 0x80662124fc1485a3ull: case 0xbd4be4d165d9e6beull:
        case 0xc977359961a4927dull: case 0xf9da7196150df965ull:
            return true;
        default: return false;
    }
}
inline constexpr bool ImmediatePicture(uint64_t key, bool screen, uint32_t width, uint32_t height, bool linear) {
    // Large non-linear screen art can be drawn only once, before a blocking mission load.
    return LoadingPicture(key) || (screen && !linear && width >= 512 && height >= 256);
}
} // namespace gpu
