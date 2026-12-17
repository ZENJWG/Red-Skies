#include "gpu/upscale_resolution.h"
#include "gpu/foliage_material.h"
#include <cassert>
#include <cmath>
#include <cstdio>
using namespace gpu;
int main() {
    using namespace upscale_resolution;
    auto out = Fit(3840,2160,16.f/9.f);
    assert(out.w==3840 && out.h==2160);
    auto bars=Fit(3840,2160,4.f/3.f); assert(bars.w==2880 && bars.h==2160);
    auto portrait=Fit(1080,1920,4.f/3.f); assert(portrait.w==1080 && portrait.h==810);
    auto tiny=Fit(1,1,8); assert(tiny.w==1 && tiny.h==1);
    auto native=Generic(out,1), quality=Generic(out,1.5f), balanced=Generic(out,1.7f), performance=Generic(out,2), ultra=Generic(out,3);
    assert(native.w==3840 && native.h==2160 && quality.w==2560 && quality.h==1440);
    assert(performance.w==1920 && performance.h==1080 && ultra.w==1280 && ultra.h==720);
    assert(PixelPercent(native,out)>PixelPercent(quality,out) && PixelPercent(quality,out)>PixelPercent(balanced,out));
    assert(PixelPercent(balanced,out)>PixelPercent(performance,out) && PixelPercent(performance,out)>PixelPercent(ultra,out));
    for(auto r:{native,quality,balanced,performance,ultra}) {
        float sx=float(r.w)/640.f, sy=float(r.h)/480.f;
        assert(std::lround(640*sx)==r.w && std::lround(480*sy)==r.h);
        std::printf("4K fallback: %ux%u %.2f%% pixels\n",r.w,r.h,PixelPercent(r,out));
    }
    foliage::Samples leaves, gray, solid, sparse, olive;
    for(unsigned i=0;i<100;i++) {
        bool visible=i<60;
        leaves.Add(visible,.12f,.31f,.09f); gray.Add(visible,.3f,.3f,.3f);
        solid.Add(true,.12f,.31f,.09f); sparse.Add(i<3,.12f,.31f,.09f);
        olive.Add(visible,.34f,.33f,.12f);
    }
    assert(leaves.IsFoliage() && olive.IsFoliage());
    assert(!gray.IsFoliage() && !solid.IsFoliage() && !sparse.IsFoliage());
    auto bc=foliage::BcColor(0x07e0,0x001f,2,false); assert(bc.g>.6f && bc.b>.3f);
    auto transparent=foliage::BcColor(0,0x07e0,3,true); assert(transparent.r==0 && transparent.g==0 && transparent.b==0);
    for(float wind:{0.f,6.f,12.f,30.f}) {
        assert(foliage::Amplitude(0,wind)==0);
        assert(foliage::Amplitude(25,wind)<foliage::Amplitude(100,wind));
        assert(std::fabs(foliage::Amplitude(200,wind)-2*foliage::Amplitude(100,wind))<1e-6);
    }
    assert(foliage::Amplitude(100,12)>foliage::Amplitude(100,0));
    puts("PASS: viewport fitting, fallback dimensions, target scale round-trip, BC palette, foliage classification and wind amplitude.");
}
