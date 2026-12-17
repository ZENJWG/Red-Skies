#include <cassert>
#include <cstring>
#include <strings.h>
#define _stricmp strcasecmp
#include <iostream>
#include "gpu/meshpack.cpp"
#include "gpu/mesh_lod.h"
namespace app { Settings& Get(){static Settings st;return st;} std::filesystem::path ExeDir(){return {};}}
namespace logx{void Write(Level,const char*,...) {}}
int main(int argc,char** argv){
 assert(argc==2);const char* file=argv[1];std::ifstream in(file,std::ios::binary);uint32_t hdr[4];assert(in.read(reinterpret_cast<char*>(hdr),16));
 std::vector<uint8_t> source(hdr[1]*32); gpu::Assembled a;a.vertex_count=hdr[1];a.regs=63;a.buffer_count=1;a.buffers[0]={source.data(),uint32_t(source.size()),32};a.elements[0]={DXGI_FORMAT_R32G32B32_FLOAT,0,0};a.elements[1]={DXGI_FORMAT_R32_UINT,0,12};a.decode=uint64_t(gpu::kDecodePacked)<<4;
 for(int r=2;r<6;++r)a.elements[r]={DXGI_FORMAT_R16G16_SINT,0,uint16_t(8+4*r)};
 gpu::meshpack::Terrain warm;assert(warm.ReadFile(file,std::filesystem::file_size(file),0));
 auto bad=a;bad.vertex_count++;assert(!warm.Load(file,std::filesystem::file_size(file),bad,0));
 bad=a;bad.regs=0;assert(!warm.Load(file,std::filesystem::file_size(file),bad,0));
 assert(warm.Load(file,std::filesystem::file_size(file),a,0));
 gpu::meshpack::Terrain t;assert(t.Load(file,std::filesystem::file_size(file),a,0));
 assert(warm.indices==t.indices && warm.parents==t.parents && warm.vertices.size()==t.vertices.size());auto original=a;t.Bind(a);assert(a.mesh_upload_id&&a.index_count==hdr[3]);auto id=a.mesh_upload_id;auto b=original;t.Bind(b);assert(b.mesh_upload_id==id);source[16]=1;auto c=original;t.Bind(c);assert(c.mesh_upload_id!=id);auto d=original;t.Bind(d);assert(d.mesh_upload_id==c.mesh_upload_id);
 const float lo[3]={-1,-1,10},hi[3]={1,1,12};const float m[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,1,0};assert(gpu::mesh_lod::Small(lo,hi,m,1000,1000,160));assert(!gpu::mesh_lod::Small(lo,hi,m,1000,1000,80));assert(!gpu::mesh_lod::Small(lo,hi,m,1000,1000,0));const float behind[3]={-1,-1,-1};assert(!gpu::mesh_lod::Small(behind,hi,m,1000,1000,640));assert(!gpu::mesh_lod::Small(lo,hi,nullptr,1000,1000,640));
 std::cout<<"PASS: cold and predecoded RSM loader, incompatible live draw rejection, content-ID invalidation/reuse, projected LOD near plane/far/disabled"<<std::endl;
}
