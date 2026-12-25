// The game's own terrain and tree pixel shaders (shaders.cpp PixelHlsl), written out for each class of ground and each
// way the renderer draws them, for check_terrain.py to compile. Links shaders.cpp alone.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

#include "gpu/shaders.h"

int main(int argc, char** argv) {
    const std::string to = argc > 1 ? argv[1] : ".";
    auto put = [&](const std::string& name, const gpu::PixelKey& k) {
        std::ofstream(to + "/" + name + ".hlsl", std::ios::binary) << gpu::PixelHlsl(k);
    };
    gpu::PixelKey k;
    std::memset(static_cast<void*>(&k), 0, sizeof k);
    k.tex[0].kind = gpu::kTex2D;
    // stage 0: the texture times the vertex colour (D3DTOP_MODULATE, D3DTA_TEXTURE, D3DTA_CURRENT)
    k.ff[0][0] = 4, k.ff[0][1] = 2, k.ff[0][2] = 1, k.ff[0][4] = 2, k.ff[0][5] = 2;
    for (uint32_t cls = 0; cls < 10; cls++) {
        k.ground_cover = 1 | cls << gpu::kCoverClass;
        const std::string n = "class" + std::to_string(cls);
        k.grass_out = 1;
        put(n, k);
        k.material = gpu::kMaterialAuto | gpu::kMaterialOut, k.grass_out = 2, k.pom = 1;
        put(n + "_material", k);
        k.material = k.pom = 0, k.haze = 2;
        put(n + "_fog", k);
        k.haze = 0, k.grass_out = 0, k.relief = 1;
        put(n + "_painted", k);
        k.relief = 0;
    }
    k.ground_cover = 0, k.leaves = 1, k.alphatest = 1;
    put("leaves", k);
    k.material = gpu::kMaterialAuto;
    put("leaves_material", k);
}
