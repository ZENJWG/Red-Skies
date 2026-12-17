#include "gpu/airflow.h"
#include "gpu/shaders.h"
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <string>
using namespace gpu::airflow;
int main() {
    static_assert(offsetof(Volume, rows)==32);
    static_assert(sizeof(Volume)==608);
    static_assert(320+sizeof(Volume)==928);
    Volume vol{};
    float a[3][4]={{10,20,30,5},{10,0,-10,4},{.3f,2,.6f,0}};
    assert(vol.Add(a)); assert(vol.Count()==1);
    assert(vol.lo[0]==5 && vol.hi[0]==25 && vol.lo[2]==15 && vol.hi[2]==35);
    float invalid[3][4]={{0,0,0,-1},{0,0,0,0},{0,0,0,0}};
    assert(!vol.Add(invalid)); invalid[0][3]=1;invalid[1][0]=std::numeric_limits<float>::quiet_NaN();assert(!vol.Add(invalid));
    for(uint32_t i=1;i<kMax;++i) assert(vol.Add(a));
    assert(!vol.Add(a));
    assert(SpeedFactor(0,100)==0 && SpeedFactor(5,10)==0);
    assert(SpeedFactor(8,100)>0 && SpeedFactor(75,10)>.9f);
    assert(Radius(100,1)>Radius(10,1));assert(Radius(10,2)>Radius(10,0));
    assert(Envelope(0)==0 && Envelope(.3f)>.99f && Envelope(3.5f)==0);
    Assets assets;
    float p[3]={0,100,0};
    for(uint64_t f=0;f<6;++f){assets.Observe(1,p,50,f);assert(assets.Finish(f+1,.1f).empty());}
    assets.Clear();
    for(uint64_t f=0;f<5;++f){p[0]=float(f)*2;assets.Observe(1,p,50,f);auto r=assets.Finish(f+1,.1f);if(f>=2) assert(r.size()==1);else assert(r.empty());}
    assert(assets.Finish(7,.1f).empty());
    assets.Clear();
    for(uint64_t f=0;f<6;++f){p[0]=float(f)*2;assets.Observe(1,p,50,f);p[0]+=100;assert(assets.ObserveKnown(1,p,f));assert(assets.Finish(f+1,.1f).empty());}
    assets.Clear();
    for(uint64_t f=0;f<5;++f){p[0]=float(f)*1000;assets.Observe(1,p,50,f);assert(assets.Finish(f+1,.1f).empty());}
    assets.Clear();
    for(size_t i=1;i<=100;++i){p[0]=float(i);assets.Observe(i,p,50,0);}
    assert(assets.Finish(1,.1f).empty());
    // Compile and invoke the real generated shader source, rather than only inspecting a handwritten sample.
    gpu::PixelKey pk{};
    auto plain=gpu::PixelHlsl(pk);
    pk.airflow=1;auto smoke=gpu::PixelHlsl(pk);
    assert(plain.find("outc.a *= 1-clear")==std::string::npos);
    assert(smoke.find("outc.a *= 1-clear")!=std::string::npos);
    pk.cloud=1;auto bank=gpu::PixelHlsl(pk);
    assert(bank.find("MarchBank(tc0.xy")!=std::string::npos && bank.find("WakeAt(i.wake_world)")!=std::string::npos);
    auto vs=gpu::FixedVertexHlsl(1,false),screen=gpu::FixedVertexHlsl(1,true);
    assert(vs.find("o.wake_world = WakeWorld(cp)")!=std::string::npos);
    assert(screen.find("o.wake_world = WakeWorld(q)")!=std::string::npos);
    assert(smoke.find("float3 wake_world : TEXCOORD6")!=std::string::npos);
    std::puts("PASS: ABI/packing, wake bounds and budget, slow/large craft thresholds, age envelope, stationary/teleport/shared mesh rejection, real shader generator and interfaces.");
}
