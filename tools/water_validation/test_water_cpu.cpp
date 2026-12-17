// Portable regression tests for the CPU geometry and wake code. No game assets required.
#include "gpu/terrain_mist.h"
#include "gpu/spray.h"
#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>
using namespace gpu;
static void quad(std::vector<float>& t, float x, float z, float size, float y) {
    const float a[] = {x,y,z, x+size,y,z, x+size,y,z+size, x,y,z, x+size,y,z+size, x,y,z+size};
    t.insert(t.end(),a,a+18);
}
static float at(const ShoreField& f,float x,float z,int channel) {
    int ix=int(std::floor((x-f.x0)/f.cell)), iz=int(std::floor((z-f.z0)/f.cell));
    return f.rg[(size_t(iz)*ShoreField::kN+ix)*4+channel];
}
int main() {
    std::vector<float> tris;
    quad(tris,0,0,30,4);       // substantial island
    quad(tris,600,0,2,4);      // sub-cell obstacle well offshore
    quad(tris,80,0,12,-3);     // authored seabed
    auto f=BuildShoreField(tris,0,0,0,3);
    assert(at(f,1,1,0)>3.9f && at(f,1,1,1)==0);
    assert(at(f,601,1,1)==0);
    assert(at(f,604,1,1)<=3.1f && at(f,604,1,0)<-30); // no fake shoal around buoy
    assert(std::abs(at(f,85,4,0)+3)<1e-4f);
    assert(at(f,34,4,0)>at(f,150,4,0));
    assert(at(f,34,4,1)>0);
    // Inferred shelf must be shallow enough to sustain multiple offshore wave fronts.
    assert(at(f,65,4,0)>-3.0f && at(f,65,4,0)<-1.0f);
    assert(at(f,120,4,0)>-7.0f && at(f,120,4,0)<-4.0f);
    std::vector<float> wall={0,0,0, 30,0,30, 30,8,30};
    auto w=BuildShoreField(wall,0,0,0,3);
    assert(at(w,28,1,0)<0); // diagonal wall must not fill its bounding rectangle
    assert(at(f,604,1,2)>500); // obstacle distance must not seed a coastal wave train
    assert(at(f,85,4,3)==1 && at(f,65,4,3)==0); // authored flag survives
    assert(at(f,65,4,2)==at(f,65,4,1));
    std::vector<float> flat;
    quad(flat,0,0,60,0); // legacy beach authored exactly at sea level
    quad(flat,65,0,60,-25); // steep authored bottom must be preserved
    auto low=BuildShoreField(flat,0,0,0,3);
    assert(at(low,10,10,2)==0 && at(low,10,10,0)==0);
    assert(at(low,80,10,2)>10 && at(low,80,10,2)<30);
    assert(at(low,80,10,0)==-25 && at(low,80,10,3)==1);
    auto empty=BuildShoreField({},0,0,0,3);
    assert(at(empty,1,1,0)==-60 && at(empty,1,1,1)>1000);
    Spray spray;
    float out[Spray::kWakes*8]{};
    for(int i=0;i<100;i++) {
        float x=i*0.4f, lo[]={x,0,0}, hi[]={x+4,3,4};
        spray.AddDraw(lo,hi); spray.EndFrame(100+i*0.05,0.05f,0,1);
    }
    auto n=spray.Wakes(out);
    assert(n>0 && n<=Spray::kWakes);
    for(unsigned i=0;i<n;i++) assert(out[i*8+4]>=0 && out[i*8+4]<=3.1f && out[i*8+6]>0);
    spray.EndFrame(0,0.05f,0,1);
    assert(spray.Wakes(out)==0); // clock reset clears old trails
    std::cout<<"PASS: island, small obstacle, bathymetry, diagonal wall, empty atlas, separated beach and obstacle distance, sea-level beach, authored steep seabed, slow-vessel wakes, clock reset\n";
}
