// Exercises the production meshpack::Apply paths without D3D or game data.
#include <cassert>
#include <cstring>
#include <strings.h>
#define _stricmp strcasecmp
#include <iostream>
#include "gpu/meshpack.cpp"
namespace app { Settings& Get(){static Settings st;return st;} std::filesystem::path ExeDir(){return {};}}
namespace logx{void Write(Level,const char*,...) {}}
int main(int argc,char** argv){
 assert(argc==2);
 using namespace gpu;
 using namespace gpu::meshpack;
 std::array<uint8_t,96> source{};
 const float positions[3][3]={{0,0,0},{2,0,0},{0,2,0}};
 for(int i=0;i<3;i++) std::memcpy(source.data()+32*i,positions[i],12);
 const uint16_t ix[]={0,1,2};
 Assembled a;a.vertex_count=3;a.regs=63;a.buffer_count=1;a.buffers[0]={source.data(),96,32};
 a.elements[0]={DXGI_FORMAT_R32G32B32_FLOAT,0,0};a.elements[1]={DXGI_FORMAT_R32_UINT,0,12};a.decode=uint64_t(kDecodePacked)<<4;
 for(int r=2;r<6;++r)a.elements[r]={DXGI_FORMAT_R16G16_SINT,0,uint16_t(8+4*r)};
 a.index_src=ix;a.index_count=3;a.index16=true;
 Layout l;assert(Attributes(a,l));Original orig;assert(orig.Identify(a,l,3));
 const auto path=std::filesystem::path(argv[1])/"fixture.rsm";
 {std::ofstream out(path,std::ios::binary);out.write("RSM1",4);uint32_t h[]={3,4,6};out.write((const char*)h,12);
 for(int i=0;i<3;++i)out.write((const char*)source.data()+32*i,16);
 const float midpoint[]={1,0,0};uint32_t norm=0;out.write((const char*)midpoint,12);out.write((const char*)&norm,4);
 const uint16_t parent[]={0,1}, refined[]={0,3,2,3,1,2};out.write((const char*)parent,4);out.write((const char*)refined,12);}
 auto& f=pack.files[orig.key];f.path=path;f.bytes=std::filesystem::file_size(path);f.is_terrain=true;pack.counts.insert(3);pack.enabled=true;
 app::Get().mesh_gpu_cache=true;
 auto first=a;Apply(first,true);assert(first.mesh_revision&&first.mesh_source_key==orig.key&&first.vertex_count==4&&first.index_count==6&&first.mesh_upload_id);
 const auto revision=first.mesh_revision, upload=first.mesh_upload_id;
 for(int i=0;i<100;++i){auto next=a;Apply(next,i%2==0);assert(next.mesh_revision==revision&&next.mesh_upload_id==upload&&next.index_count==6&&next.mesh_source_key==orig.key);}
 assert(!pack.identities.empty());
 source[16]=23;auto changed=a;Apply(changed,true);assert(changed.mesh_revision==revision&&changed.mesh_upload_id!=upload&&changed.index_count==6);
 app::Get().mesh_gpu_cache=false;auto uncached=a;Apply(uncached,true);assert(uncached.mesh_revision==revision&&uncached.index_count==6);
 // Different source geometry is not assumed to be the same native LOD.
 source[0]=1;auto missing=a;Apply(missing,true);assert(!missing.mesh_revision&&missing.index_count==3);
 std::cout<<"PASS: production Apply cold/cached paths, 100 repeated draws with alternating depth-write state, live channel changes, cache disabled and unmatched geometry\n";
}
