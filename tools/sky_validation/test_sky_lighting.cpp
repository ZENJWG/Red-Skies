#include "sky_lighting.h"
#include <cassert>
#include <iostream>
int main() {
    using gpu::EvaluateSkyLighting;
    auto day = EvaluateSkyLighting(.65f, 1.f, .4f, 0.f);
    auto dusk = EvaluateSkyLighting(.01f, .6f, .2f, .35f);
    auto dark = EvaluateSkyLighting(.65f, 1.f, .4f, 1.f);
    auto below = EvaluateSkyLighting(-.3f, 1.f, .4f, 0.f);
    auto dim = EvaluateSkyLighting(.65f, .01f, .01f, 0.f);
    assert(day.direct > 21.9f && day.night == 0);
    assert(dusk.direct > 0 && dusk.direct < day.direct);
    assert(dark.direct == 0 && dark.night == 1 && dark.ambientFloor > 0);
    assert(below.direct == 0 && below.night == 1);
    assert(dim.direct == 0 && dim.night == 1);
    float previous = day.direct;
    for(int i=0;i<=100;++i) {
        auto x=EvaluateSkyLighting(.65f,1.f,.4f,i/100.f);
        assert(x.direct <= previous+1e-5f && x.direct>=0);
        previous=x.direct;
    }
    std::cout << "Clear day: " << day.direct << "; dusk: " << dusk.direct << "; night: " << dark.direct << "\n";
    std::cout << "PASS: daylight, twilight, painted night, below-horizon, dim registers, monotonic transition.\n";
}
