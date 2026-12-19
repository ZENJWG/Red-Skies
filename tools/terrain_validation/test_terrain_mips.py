"""Check native terrain keys and the actual installed replacement mips without launching the game."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / 'sdk/runtime/gpu/shaders.cpp').read_text()
start = source.index('uint64_t Hash(const void*')
end = source.index('\n}', start) + 2
hash_fn = source[start:end].replace('uint64_t h)', 'uint64_t h = 1469598103934665603ull)')
program = r"""
#include "gpu/terrain_material.h"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
""" + hash_fn + r"""
int main(int argc, char** argv) {
    std::ifstream input("assets/LC_Scouting.bin", std::ios::binary);
    std::string bundle((std::istreambuf_iterator<char>(input)), {});
    auto pos = bundle.find("MP_Terrain.tga");
    assert(pos != std::string::npos);
    pos += sizeof("MP_Terrain.tga") + 19;
    uint32_t shape[] = {15,1024,1024};
    assert(pos+1048576 <= bundle.size());
    auto key = Hash(bundle.data()+pos,1048576,Hash(shape,sizeof(shape)));
    assert(key == gpu::terrain::LostCity);
    assert(!gpu::terrain::DamagedMip(key^1));
    int matches = 0;
    for(int i=1; i<argc; ++i) {
        std::string name(argv[i]);
        auto start = name.find("1024x1024_")+10;
        auto k = std::stoull(name.substr(start,16),nullptr,16);
        auto bad = gpu::terrain::DamagedMip(k);
        if(!bad) continue;
        std::ifstream file(name,std::ios::binary);
        file.seekg(148+1048576);
        std::vector<char> pixels(262144);
        file.read(pixels.data(),pixels.size());
        assert(file && Hash(pixels.data(),pixels.size()) == bad);
        pixels[0] ^= 1;
        assert(Hash(pixels.data(),pixels.size()) != bad);
        ++matches;
    }
    assert(matches == 4);
    std::cout << "PASS: native Lost City key, four affected BC7 mips, modified mip acceptance\n";
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path/'test.cpp').write_text(program)
    files = list((root/'out/build/release/textures/replacement/world').glob('1024x1024_*_DXT5.dds'))
    subprocess.run([os.environ.get('CXX','clang++'),'-std=c++20','-O2','-I','sdk/runtime',
                    path/'test.cpp','-o',path/'test.exe'],cwd=root,check=True)
    subprocess.run([path/'test.exe',*files],cwd=root,check=True)
