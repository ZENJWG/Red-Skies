// Portable production meshpack::Apply test: native LOD and full draw share one refined mesh.
#include <cassert>
#include <cstring>
#include <strings.h>
#define _stricmp strcasecmp
#include <iostream>
#include "gpu/meshpack.cpp"
namespace app { Settings& Get(){static Settings st;return st;} std::filesystem::path ExeDir(){return {};}}
namespace logx{void Write(Level,const char*,...) {}}
using namespace gpu;
using namespace gpu::meshpack;
Assembled Make(std::vector<uint8_t>& data,const uint16_t* idx,uint32_t count) {
 Assembled a;a.vertex_count=uint32_t(data.size()/32);a.regs=63;a.buffer_count=1;a.buffers[0]={data.data(),uint32_t(data.size()),32};
 a.elements[0]={DXGI_FORMAT_R32G32B32_FLOAT,0,0};a.elements[1]={DXGI_FORMAT_R32_UINT,0,12};a.decode=uint64_t(kDecodePacked)<<4;
 for(int r=2;r<6;++r)a.elements[r]={DXGI_FORMAT_R16G16_SINT,0,uint16_t(8+4*r)};
 a.index_src=idx;a.index_count=count;a.index16=true;return a;
}
int main(int argc,char** argv){
 assert(argc==2);auto dir=std::filesystem::path(argv[1]);
 std::vector<uint8_t> low(3*32),high(4*32);
 const float p[4][3]={{0,0,0},{2,0,0},{0,2,0},{1,0,0}};
 Channels baselow[3]{},basehigh[4]{};
 for(int i=0;i<4;++i){basehigh[i][0]=10*i;std::memcpy(high.data()+32*i,p[i],12);std::memcpy(high.data()+32*i+16,basehigh[i].data(),16);if(i<3){baselow[i]=basehigh[i];std::memcpy(low.data()+32*i,high.data()+32*i,32);}}
 uint16_t lowix[]={0,1,2},highix[]={0,3,2,3,1,2};
 auto la=Make(low,lowix,3),ha=Make(high,highix,6);Layout l;Original lo,hi;assert(Attributes(la,l)&&lo.Identify(la,l,3)&&hi.Identify(ha,l,6));
 auto file=dir/"high.rsm";
 {std::ofstream o(file,std::ios::binary);o.write("RSM1",4);uint32_t h[]={4,5,9};o.write((char*)h,12);for(int i=0;i<4;++i)o.write((char*)high.data()+32*i,16);float newp[]={.5f,0,0};uint32_t norm=0;o.write((char*)newp,12);o.write((char*)&norm,4);uint16_t parent[]={0,3},idx[]={0,4,2,4,3,2,3,1,2};o.write((char*)parent,4);o.write((char*)idx,18);}
 auto table=dir/"NativeLodAliases.rla";
 {std::ofstream o(table,std::ios::binary);o.write("RLA2",4);uint32_t n=1;o.write((char*)&n,4);uint64_t keys[]={lo.key,hi.key};o.write((char*)keys,16);uint32_t sizes[]={3,3,4};o.write((char*)sizes,12);o.write((char*)baselow,sizeof(baselow));o.write((char*)basehigh,sizeof(basehigh));LodAnchor anchors[]={{{0,0,0},{65535,0,0}},{{1,1,1},{65535,0,0}},{{2,2,2},{65535,0,0}},{{0,1,2},{32768,32767,0}}};o.write((char*)anchors,sizeof(anchors));}
 assert(pack.aliases.Update(table)&&pack.aliases.items.size()==1&&pack.aliases.counts.contains(3));
 auto& f=pack.files[hi.key];f.path=file;f.bytes=std::filesystem::file_size(file);f.is_terrain=true;pack.counts.insert(6);pack.enabled=true;app::Get().mesh_gpu_cache=true;
 auto a=la;Apply(a,true);assert(a.mesh_alias_source_key==lo.key&&a.mesh_source_key==hi.key&&a.vertex_count==5&&a.index_count==9);auto rev=a.mesh_revision,upload=a.mesh_upload_id;assert(rev&&upload);
 for(int i=0;i<100;++i){auto b=i%2?ha:la;Apply(b,true);assert(b.mesh_source_key==hi.key&&b.mesh_revision==rev&&b.mesh_upload_id==upload&&b.index_count==9&&b.index_src==a.index_src);}
 int16_t change=30;std::memcpy(low.data()+32+16,&change,2);auto b=la;Apply(b,true);assert(b.mesh_upload_id!=upload&&b.mesh_revision==rev&&b.index_count==9);auto* v=reinterpret_cast<const Terrain::Vertex*>(b.buffers[0].src);assert(v[1].channels[0]==30&&v[3].channels[0]==40);
 app::Get().mesh_gpu_cache=false;auto c=la;Apply(c,true);assert(c.mesh_source_key==hi.key&&c.index_count==9);
 // Different key is not guessed, malformed table cannot replace valid aliases.
 low[0]=1;auto miss=la;Apply(miss,true);assert(!miss.mesh_revision);low[0]=0;
 {std::ofstream o(table,std::ios::binary|std::ios::trunc);o.write("RLA2",4);}
 assert(!pack.aliases.Update(table)&&pack.aliases.items.size()==1);
 std::filesystem::remove(table);assert(pack.aliases.Update(table)&&pack.aliases.items.empty());auto restored=la;Apply(restored,true);assert(!restored.mesh_revision);
 std::cout<<"PASS: native alias first/cached/uncached draws, 100 native/full alternations, shared geometry and RT identity, live channel transfer, malformed/missing manifest and unmatched key\n";
}
