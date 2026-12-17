#include "gpu/water_lighting.h"
#include <cassert>
#include <cmath>
#include <iostream>
using namespace gpu;
int main() {
    auto day = EvaluateWaterLighting(0.6f,0.9f,0.4f,0,0,0.2f);
    auto night = EvaluateWaterLighting(0.6f,0.9f,0.4f,1,0,0.2f);
    auto below = EvaluateWaterLighting(-0.3f,0.9f,0.4f,0,0,0.2f);
    auto storm = EvaluateWaterLighting(0.6f,0.9f,0.4f,0,1,0.95f);
    auto dim = EvaluateWaterLighting(0.6f,0.05f,0.08f,0,0,0.2f);
    auto dusk = EvaluateWaterLighting(0.05f,0.8f,0.3f,0.3f,0,0.2f);
    auto forced = EvaluateWaterLighting(0.6f,0.9f,0.4f,0,0,0.2f,1);
    auto forcedDay = EvaluateWaterLighting(0.6f,0.9f,0.4f,1,0,0.2f,0);
    assert(day.night == 0 && day.direct == 22.0f && day.ambientScale == 22.0f);
    assert(night.night == 1 && night.direct == 0 && std::abs(night.ambientScale-3.08f)<1e-5f);
    assert(below.night == 1 && below.direct == 0);
    assert(storm.direct < day.direct*0.2f && storm.ambientScale == day.ambientScale);
    assert(dim.night == 1 && dim.direct == 0);
    assert(dusk.direct > 0 && dusk.direct < day.direct*0.25f);
    assert(forced.direct == 0 && forcedDay.direct == 22.0f);
    assert(EvaluateWaterLighting(0.6f,0,0.5f,0,0,0).direct == 0);
    float last = day.direct;
    for (int i=0;i<=1000;++i) {
        auto x=EvaluateWaterLighting(0.6f,0.9f,0.4f,i/1000.0f,0,0.2f);
        assert(std::isfinite(x.direct) && x.direct >= 0 && x.direct <= last+1e-5f);
        assert(x.ambientScale >= 3.079f && x.ambientScale <= 22.001f);
        last=x.direct;
    }
    std::cout << "PASS: day, painted night with above-horizon light, below horizon, storm, dim guest registers, dusk, manual override, zero light, monotonic transitions\n";
    for(auto x:{day,dusk,storm,night}) std::cout << "night=" << x.night << " direct=" << x.direct << " ambientScale=" << x.ambientScale << '\n';
}
