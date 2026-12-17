#include "gpu/spray.h"
#include "gpu/terrain_mist.h"
#include <cassert>
#include <iostream>
#include <vector>
using namespace gpu;
static void quad(std::vector<float>& tris,float x,float z,float y,float extent) {
    const float q[]={x,y,z,x+extent,y,z,x,y,z+extent,x+extent,y,z,x+extent,y,z+extent,x,y,z+extent};
    tris.insert(tris.end(),q,q+18);
}
static void run(Spray& s,float height,float speed,float width) {
    for(int i=0;i<40;i++) {
        float x=speed*i*0.05f;
        const float lo[]={x,height,0}, hi[]={x+width,height+2,width};
        s.AddDraw(lo,hi); s.EndFrame(i*0.05,0.05f,0,1);
    }
}
int main() {
    std::vector<float> terrain; quad(terrain,0,0,0,60); quad(terrain,-150,-150,28,80);
    auto f=BuildShoreField(terrain,0,0,0,3);
    auto at=[&](float x,float z,int ch){ return f.rg[(size_t((z-f.z0)/f.cell)*ShoreField::kN+size_t((x-f.x0)/f.cell))*4+ch]; };
    assert(f.triangles==2 && f.land>0); assert(at(-120,-120,0)<0 && at(-120,-120,3)==0); assert(at(30,30,3)==1);
    auto m=BuildMistField(terrain,0,0); assert(m.triangles==4);
    std::vector<float> air; quad(air,0,0,30,100); auto empty=BuildShoreField(air,0,0,0,3); assert(empty.triangles==0 && empty.land==0);
    float wakes[Spray::kWakes*8]{}, seg[Spray::kSegments*12]{};
    Spray blimp; run(blimp,30,12,40); assert(blimp.Wakes(wakes)==0 && blimp.Segments(seg)==0);
    Spray lowBlimp; run(lowBlimp,8,12,40); assert(lowBlimp.Wakes(wakes)==0 && lowBlimp.Segments(seg)==0);
    Spray plane; run(plane,1,65,12); assert(plane.Wakes(wakes)>0 && plane.Segments(seg)>0);
    Spray highPlane; run(highPlane,9,65,12); assert(highPlane.Wakes(wakes)==0);
    Spray boat; run(boat,0,12,10); assert(boat.Wakes(wakes)>0);
    boat.EndFrame(2.1,0.05f,0,0); assert(boat.Wakes(wakes)==0 && boat.Segments(seg)==0 && boat.Objects()==0);
    std::cout<<"PASS: airborne atlas rejection, shoreline retention, mist unchanged, empty coast, slow airship rejection, plane spray/wake, high plane foam rejection, boat wake, disabled reset\n";
}
