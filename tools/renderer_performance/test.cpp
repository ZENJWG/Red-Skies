// Portable CPU regression; compile with the project's runtime include path and DXGI definitions.
#include <cassert>
#include <cstring>
#ifndef _WIN32
#include <strings.h>
#define _stricmp strcasecmp
#endif
#include <iostream>
#include "gpu/effects_budget.h"
#include "gpu/meshpack.cpp"
namespace app { Settings& Get(){static Settings st;return st;} std::filesystem::path ExeDir(){return {};}}
namespace logx{void Write(Level,const char*,...) {}}
int main(){
 using namespace gpu::effects_budget;
 preset=0; Update(false,true,30,10); assert(Tier()==0 && Divisor(2)==2 && Rate(0,false)==0);
 Update(true,true,20,10); assert(Tier()==0); Update(true,true,20,10); assert(Tier()==1);
 assert(Divisor(2)==3 && Divisor(4)==4 && Rate(0,false)==45 && Rate(0,true)==30 && Rate(20,true)==20);
 Update(true,true,20,10); Update(true,true,20,10); assert(Tier()==2 && Reflections(2)==0 && Lights(48)==16);
 for(int i=0;i<3;++i) Update(true,true,2,10); assert(Tier()==2); Update(true,true,2,10); assert(Tier()==1);
 Update(false,true,30,10); preset=2; assert(Tier()==2 && Mist(32)==12 && ShadowRays(4)==1); preset=0;
 std::vector<uint8_t> bytes(96); uint16_t indices[]={0,1,2}; gpu::Assembled a;
 a.vertex_count=3; a.regs=63; a.buffer_count=1; a.buffers[0]={bytes.data(),96,32};
 a.elements[0]={DXGI_FORMAT_R32G32B32_FLOAT,0,0}; a.elements[1]={DXGI_FORMAT_R32_UINT,0,12};
 a.decode=uint64_t(gpu::kDecodePacked)<<4; a.index_count=3; a.index16=true; a.index_src=indices;
 gpu::meshpack::IdentitySnapshot snap; snap.Capture(a,3,123); assert(snap.Matches(a,3));
 bytes[20]=1; assert(snap.Matches(a,3)); bytes[32]=1; assert(!snap.Matches(a,3)); bytes[32]=0;
 indices[1]=2; assert(!snap.Matches(a,3)); indices[1]=1; a.base_vertex=1; assert(!snap.Matches(a,3)); a.base_vertex=0;
 a.elements[0].offset=4; assert(!snap.Matches(a,3)); a.elements[0].offset=0; assert(snap.Matches(a,3));
 std::cout<<"PASS: adaptive hysteresis, manual ceilings, presets, exact identity reuse and geometry/index/layout invalidation\n";
}
