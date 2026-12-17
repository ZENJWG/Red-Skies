#include "gpu/hdr_output.h"
#include <cassert>
#include <cstdio>
#include <limits>
using gpu::ResolveHdr;
static float decode(float v) { return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f); }
// CPU reference of the shader's grayscale branch and ST.2084 transfer.
static float nits(float v, gpu::HdrCalibration c) {
    const float m = decode(v), t = std::clamp((m - .55f) / .45f, 0.f, 1.f);
    return m * (c.paper + (c.peak - c.paper) * c.highlights * t*t*t / std::max(m, 1e-6f));
}
static double pq(double n) {
    double p = std::pow(n / 10000., 0.1593017578125);
    return std::pow((0.8359375 + 18.8515625*p)/(1+18.6875*p),78.84375);
}
static bool near(double a, double b, double tolerance = .002) { return std::abs(a-b) < tolerance; }
int main() {
    auto c = ResolveHdr(300, 0, 60, 1000);
    assert(c.paper == 300 && c.peak == 1000 && near(c.ContentPeak(),720));
    assert(ResolveHdr(500, 200, 100, 900).paper == 200);
    assert(ResolveHdr(300, 0, 60, 600).peak == 600);
    assert(ResolveHdr(300, 0, 60, std::numeric_limits<float>::quiet_NaN()).peak == 1000);
    assert(ResolveHdr(300, 0, 60, 0).peak == 1000);
    assert(ResolveHdr(1, 1, 999, 1000).paper == 80);
    assert(ResolveHdr(999, 99999, 999, 1000).peak == 10000);
    assert(near(nits(1,ResolveHdr(300,1000,0,0)),300));
    assert(near(nits(1,c),720));
    assert(near(nits(1,ResolveHdr(300,1000,100,0)),1000));
    assert(near(nits(.5f,c),nits(.5f,ResolveHdr(300,1000,0,0))));
    assert(nits(.5f,ResolveHdr(400,1000,60,0)) > nits(.5f,c));
    assert(nits(1,ResolveHdr(300,2000,60,0)) > nits(1,c));
    for (unsigned h = 0; h <= 100; h += 5) {
        auto cal=ResolveHdr(300,1000,h,0); float previous=0;
        for (unsigned i=0;i<=1023;i++) {
            float y=nits(float(i)/1023,cal);
            assert(std::isfinite(y) && y>=previous && y <= cal.ContentPeak()+.002f);
            previous=y;
        }
    }
    assert(near(pq(100),.508078,1e-6));
    assert(near(pq(1000),.751827,1e-6));
    assert(near(pq(10000),1,1e-6));
    auto a = c.Constants(false), b = c.Constants(true);
    for (int i=0;i<4;i++) assert(a[i]==b[i]);
    assert(a[4]==0 && b[4]==1);
    // An opaque white overlay always maps to paper, regardless of game expansion.
    float ui = decode(1.f)*c.paper;
    assert(near(ui,300) && nits(1,c)>ui);
    std::puts("PASS: calibration limits, display changes/fallback, control endpoints, monotonicity, PQ anchors, shared constants and paper-white overlay.");
}
