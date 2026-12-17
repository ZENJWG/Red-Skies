#include "gpu/aircraft_water_wake.h"
#include <cassert>
#include <iostream>
using namespace gpu;
static float eye[]={0,8,0};
static uint32_t run(AircraftWaterWake& w,float altitude,float speed,float size,float strength=1,float maxheight=25) {
    Craft c{}; c.id=123; c.size=size;
    for(int i=0;i<90;++i) {
        c.pos[0]=speed*i*0.016f; c.pos[1]=altitude; c.pos[2]=5;
        w.Update(&c,1,i*0.016,0,eye,maxheight,strength,1000);
    }
    float out[16*8]{}; auto n=w.Pack(out,16,eye);
    for(uint32_t i=0;i<n;++i) { assert(out[i*8+7]<0); assert(out[i*8+6]>0 && out[i*8+6]<=2); assert(out[i*8+4]>=out[i*8+5]); assert(out[i*8+5]>=0); }
    return n;
}
int main() {
    AircraftWaterWake low,medium,high,slow,blimp,fastLarge,boat,disabled;
    assert(run(low,2,75,12)>0); assert(run(medium,12,75,12)>0);
    assert(run(high,30,75,12)==0); assert(run(slow,6,12,12)==0);
    assert(run(blimp,8,12,42)==0); assert(run(fastLarge,8,75,42)==0);
    assert(run(boat,0,50,12)==0); assert(run(disabled,2,75,12,0)==0);
    float l[16*8]{},m[16*8]{}; low.Pack(l,16,eye); medium.Pack(m,16,eye); assert(l[6]>m[6]);
    assert(low.Pack(l,4,eye)<=4); assert(low.Pack(l,0,eye)==0);
    Craft jump{}; jump.id=123; jump.size=12; jump.pos[0]=900; jump.pos[1]=2;
    low.Update(&jump,1,1.44,0,eye,25,1,1000); assert(low.Pack(l,16,eye)==0);
    for(int i=90;i<300;++i) medium.Update(nullptr,0,i*0.016,0,eye,25,1,1000);
    assert(medium.Pack(m,16,eye)==0);
    AircraftWaterWake multiple; Craft c[2]{}; c[0].id=1;c[1].id=2;c[0].size=c[1].size=10;
    for(int i=0;i<90;++i) { for(int j=0;j<2;++j) {c[j].pos[0]=i*1.4f;c[j].pos[1]=3;c[j].pos[2]=j*40.0f;} multiple.Update(c,2,i*0.016,0,eye,25,1,1000); }
    auto n=multiple.Pack(l,16,eye); bool a=false,b=false;for(uint32_t i=0;i<n;++i){a|=l[i*8+1]==0;b|=l[i*8+1]==40;}assert(a&&b);
    multiple.Update(c,2,0,0,eye,25,1,1000); assert(multiple.Pack(l,16,eye)==0);
    std::cout<<"PASS: low/medium flybys, altitude attenuation, high/slow/large unit rejection, surface boat isolation, off, budget, teleport, fade, multiple aircraft, clock reset\n";
}
