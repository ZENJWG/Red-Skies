#include "gpu/loading_texture.h"
#include "gpu/post_fx.h"
#include <cassert>
#include <cstdio>
using namespace gpu;
int main() {
    constexpr uint64_t keys[] = {0x5bb9afb9a0e830ddull,0x19e219389f777c6full,0x93ce408a3f5712beull,0x781655bfa3dcadcdull,0x80662124fc1485a3ull,0xbd4be4d165d9e6beull,0xc977359961a4927dull,0xf9da7196150df965ull};
    for (auto k: keys) assert(ImmediatePicture(k,false,512,512,false));
    assert(ImmediatePicture(123,true,512,256,false));
    assert(!ImmediatePicture(123,false,512,512,false));
    assert(!ImmediatePicture(123,true,64,64,false));
    assert(!ImmediatePicture(123,true,640,480,true));
    float eye[3]={0,5,0}, out[Contrails::kSegments*12];
    auto run = [&](float cloud,float mist,float sea,bool smoke,bool rear,float size,bool wingtip) {
        Contrails tr; tr.SetTurnVapour(wingtip?0:-1); Craft cr; cr.id=1; cr.size=size; cr.pos[1]=5;
        float damp[2]={mist,sea};
        for(int f=1;f<=100;++f) {
            cr.pos[0]=f*2.0f; float puff[]={cr.pos[0]+(rear?-6.0f:1.0f),5,0,8};
            tr.Update(&cr,1,f/60.0,1.0f/60,&cloud,damp,smoke?puff:nullptr,smoke?1:0);
        }
        auto n=tr.Segments(out,eye);
        if(n) {
            for(unsigned i=0;i<n;++i) { assert(out[i*12+3]<=0.681f); assert(out[i*12+8]<=0.274f); }
            // Leave the cloud/smoke. No new emission; existing narrow trail fades.
            float dry=0, dryd[2]={0,1};
            cr.pos[0]+=2; tr.Update(&cr,1,101/60.0,1.f/60,&dry,dryd);
            assert(tr.Emitting()==0);
            for(int f=102;f<=160;++f) {cr.pos[0]+=2;tr.Update(&cr,1,f/60.0,1.f/60,&dry,dryd);}
            assert(tr.Segments(out,eye)==0);
        }
        return n;
    };
    assert(!run(0,0,1,false,false,12,true)); // sea alone
    assert(!run(-1,0.19f,0,false,false,12,true)); // unknown cloud, thin mist
    assert(!run(0.11f,0,0,false,false,12,true)); // thin cloud
    assert(run(0.75f,0,0,false,false,12,true)); // dense cloud
    assert(run(0,0.9f,0,false,false,12,true)); // dense fog
    assert(run(0,0,0,true,false,12,true)); // intersecting smoke
    assert(!run(0,0,0,true,true,12,true)); // trailing smoke
    assert(!run(0.75f,0,0,false,false,60,true)); // oversized unit
    assert(!run(0,0.9f,0,true,false,12,false)); // toggle off for smoke/mist
    assert(run(0.75f,0,0,false,false,12,false)); // cloud contrails independent
    puts("PASS: 8 loading-screen keys, first-draw policy, dry/sea/unknown rejection, cloud/fog/smoke, rear smoke, size and toggle gates, immediate emission stop and trail expiration.");
}
