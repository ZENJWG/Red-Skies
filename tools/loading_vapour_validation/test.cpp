#include "gpu/loading_texture.h"
#include "gpu/post_fx.h"
#undef NDEBUG
#include <algorithm>
#include <cassert>
#include <cmath>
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
    // the game's own wing trails: one thin tube a tip up to the wing, by the settings and the air
    struct Got { float r=0, a=0, len=0; unsigned n=0; int trails=0; };
    auto trail = [&](Contrails::Tune tune, float cloud, float smoke, float heat, bool given=true) {
        Contrails tr; tr.SetTurnVapour(0); tr.SetTune(tune); Craft cr; cr.id=1; cr.size=12; cr.pos[1]=5;
        float damp[2]={0,0};
        for(int f=1;f<=200;++f) {
            cr.pos[0]=f*1.5f;
            const float l[3]={cr.pos[0]-4,5,-5}, r[3]={cr.pos[0]-4,5,5}, // (the plane drawn a step behind)
                puff[4]={cr.pos[0]+1,5,0,8}, hot[5]={cr.pos[0],5,0,40,heat};
            if(given) tr.GameTip(1,0,l,f/60.0), tr.GameTip(1,1,r,f/60.0);
            tr.SetHot(hot,heat>0);
            tr.Update(&cr,1,f/60.0,1.f/60,&cloud,damp,smoke>0?puff:nullptr,smoke>0);
        }
        Got g; g.n=tr.Segments(out,eye); g.trails=tr.GameTrails();
        float lo=1e9f, hi=-1e9f;
        for(unsigned i=0;i<g.n;++i) {
            const float* o=out+i*12;
            g.r=std::max(g.r,o[3]); g.a=std::max({g.a,o[8],o[9]});
            lo=std::min(lo,o[0]); hi=std::max(hi,o[4]);
            assert(std::abs(std::abs(o[2])-5)<.01f);
        }
        g.len=hi-lo;
        if(g.n) assert(std::abs(hi-(300-4))<.01f); // to the ribbon's end, not past it
        return g;
    };
    Contrails::Tune t; t.dynamic=true;
    const Got clear=trail(t,0,0,0), cloudy=trail(t,.8f,0,0), smoky=trail(t,0,1,0), burning=trail(t,0,0,1);
    printf("clear r %.2f a %.2f len %.0f n %u | cloud %.2f %.2f %.0f | smoke %.2f %.2f %.0f | fire %.2f %.2f %.0f\n",clear.r,clear.a,clear.len,clear.n,
        cloudy.r,cloudy.a,cloudy.len,smoky.r,smoky.a,smoky.len,burning.r,burning.a,burning.len);
    assert(clear.trails==1 && clear.n && clear.r<1);
    assert(cloudy.a>clear.a*1.5f && cloudy.r>clear.r && cloudy.len>clear.len);
    assert(smoky.a>clear.a && smoky.r>clear.r);
    assert(burning.a<clear.a*.5f && burning.r<clear.r && burning.len<clear.len);
    assert(!trail(t,0,0,0,false).n); // clear air, no trail of the game's
    Contrails::Tune off=t; off.contrails=false; assert(!trail(off,0,0,0).n);
    Contrails::Tune none=t; none.density=0; assert(!trail(none,0,0,0).n);
    Contrails::Tune big=t; big.width=2; big.length=2; big.density=2;
    const Got b=trail(big,0,0,0); assert(b.r>clear.r*1.8f && b.len>clear.len*1.6f && b.a>clear.a*1.7f);
    Contrails::Tune still=t; still.dynamic=false; assert(std::abs(trail(still,0,0,1).a-trail(still,0,0,0).a)<1e-4f);
    puts("PASS: 8 loading-screen keys, first-draw policy, dry/sea/unknown rejection, cloud/fog/smoke, rear smoke, size and toggle gates, immediate emission stop and trail expiration.");
}
