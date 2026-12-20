"""Compare preview declarations with the actual assembler on synthetic buffers."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
gpu = root/'sdk/runtime/gpu'
source = (gpu/'vertex.cpp').read_text()
source = source.replace('#include "core/log.h"', '#define LOG_FIRST(...)')
source = source.replace('#include "kernel/kernel.h"', r'''
#include <cassert>
#include <cstdio>
static unsigned reads;
namespace kernel {
static uint32_t R32(uint32_t addr) { ++reads; return addr; }
static const void* HostPtr(uint32_t addr) {
    ++reads;
    static unsigned char buf[4096]{};
    return buf + addr;
}
}
using kernel::R32;
using kernel::HostPtr;
namespace mem { uint32_t VirtualFromPhysical(uint32_t addr) { return addr; } bool IsCommitted(uint32_t addr) { return addr < 4096; } }
''')
source += r'''
int main() {
    using namespace gpu;
    State state{};
    state.vs_handle=1;
    state.vs=std::make_shared<VertexShader>();
    state.vs->inputs[0]={2,0,0x32};
    state.vs->inputs[3]={0,0,0x40};
    state.vs->inputs[9]={2,12,0x22};
    state.streams[2]={128,20};
    state.streams[0]={64,4};
    auto check=[&] {
        Assembled predicted{}, live{};
        reads=0;
        assert(PreviewVertexLayout(state,predicted));
        assert(!reads);
        assert(Assemble(state,5,0,3,nullptr,live));
        assert(reads);
        assert(predicted.regs==live.regs && predicted.decode==live.decode);
        for (int i=0;i<16;i++) if (live.regs & (1<<i)) {
            auto a=predicted.elements[i], b=live.elements[i];
            assert(a.buffer==b.buffer && a.format==b.format && a.offset==b.offset);
        }
    };
    check();
    state.streams[2].stride=21;
    check();
    state.vs.reset();
    state.vs_handle=0x142;
    state.streams[0].stride=24;
    check();
    Assembled hud{};
    state.vs_handle=0x144;
    assert(!PreviewVertexLayout(state,hud));
    puts("PASS: raw multi-stream, converted, FVF, HUD rejection and zero preview buffer reads");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path/'preview.cpp').write_text(source)
    exe = path/'preview.exe'
    subprocess.run([os.environ.get('CXX','clang++'),'-std=c++20','-O2','-I',str(root/'sdk/runtime'),
                    str(path/'preview.cpp'),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
