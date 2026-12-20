#!/usr/bin/env python3
"""Compile the actual CPU Gather method with a small portable test double.
Tests component revision decisions and index/mask stream construction, not DXR.
"""
import pathlib, subprocess, tempfile, os
root=pathlib.Path(__file__).resolve().parents[2]
s=(root/'sdk/runtime/gpu/rt_shadows.cpp').read_text()
start=s.index('RtShadows::MistSnapshot RtShadows::SnapshotMist(')
end=s.index('\nbool RtShadows::Ensure', start)
fn=s[start:end]
upload=s[s.index('        if (s.index_offset != ioff)'):s.index('        s.index_offset = ioff;')+len('        s.index_offset = ioff;')]
# The raster path stages the stream in a D3D12 buffer; this CPU double tests the upload slice only.
raster=upload.index('        if (raster_) {')
upload=upload[:raster]+upload[upload.index('        s.valid_vertices = vbytes;'):]
pre=r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <iostream>
namespace app { struct Settings {bool rt_cutout_geometry=true,rt_reuse_scene=true;}; Settings& Get(){static Settings s;return s;} }
struct CutoutMask {};
struct RtShadows {
 struct Entry {std::vector<float> pos,uv;std::vector<uint32_t> idx;std::shared_ptr<const CutoutMask> mask;float lo[3]{},hi[3]{};uint32_t first=0,last=1,frames=3,last_outside=0;uint64_t serial=0,lod_family=0;};
 uint32_t kept_=0,grace_draws_=0,frame_=1;size_t kept_tris_=0;static constexpr size_t kRetainTriangles=4; static constexpr uint32_t kStaticFrames=3; uint32_t retain_frames_=1800;
 std::unordered_map<uint64_t,std::shared_ptr<Entry>> cache_;
 struct MistSnapshot {
    std::vector<std::shared_ptr<const Entry>> meshes;
    size_t floats=0;
    std::vector<float> Expand() const;
 };
 MistSnapshot SnapshotMist(float,float,float) const;
 void StaticTriangles(float,float,float,std::vector<float>&,bool=false) const;
 std::vector<uint64_t> opaque_serials_,cutout_serials_;
 // the static/dynamic split of the opaque part (DXR: raster_ false)
 using UINT=unsigned; struct CasterRange{float center[3],extent[3];UINT first,count;}; std::vector<CasterRange> casters_;
 bool raster_=false; uint32_t kSettleFrames=0,kStaticRefresh=0,static_frame_=0;  // 0: every gather settles and refreshes, the original one-part contract
 std::vector<uint64_t> dynamic_serials_; uint64_t dynamic_revision_=0; size_t static_vertices_=0,static_indices_=0,static_casters_=0;
 uint64_t scene_revision_=0,opaque_revision_=0,cutout_revision_=0;
 std::vector<float> positions_,cpos_,cuv_;std::vector<uint32_t> indices_,cidx_,ctri_;std::vector<std::shared_ptr<const CutoutMask>> masks_;
 struct Slot { uint8_t* map=nullptr; uint64_t valid_vertices=0,valid_indices=0,index_offset=0; } slots_[3];
 void Upload(Slot& s) {
    uint64_t vbytes=positions_.size()*4,ibytes=indices_.size()*4,ioff=(vbytes+255)&~255ull;
''' + upload + r'''
    assert(!std::memcmp(s.map,positions_.data(),vbytes));
    assert(!std::memcmp(s.map+ioff,indices_.data(),ibytes));
 }
 bool Keep(Entry&,const float*);
 void Gather(const float vp[16]);
};
'''
post=r'''
int main(){
 RtShadows r;float vp[16]{};
 auto make=[](uint64_t serial,bool cut){RtShadows::Entry e;e.serial=serial;e.pos={0,0,0,1,0,0,0,1,0};e.idx={0,1,2};if(cut){e.mask=std::make_shared<CutoutMask>();e.uv={0,0,1,0,0,1};}return e;};
 r.cache_[1]=std::make_shared<RtShadows::Entry>(make(1,false));r.cache_[2]=std::make_shared<RtShadows::Entry>(make(2,true));r.Gather(vp);
 assert(r.scene_revision_==1&&r.opaque_revision_==1&&r.cutout_revision_==1);
 assert(r.indices_.size()==3&&r.cidx_.size()==3&&r.masks_.size()==1&&r.ctri_[0]==0);
 r.Gather(vp);assert(r.scene_revision_==1);
 auto saved=r.cpos_;auto mask=r.masks_[0];r.cache_[1]=std::make_shared<RtShadows::Entry>(make(3,false));r.cache_[1]->pos[0]=5;r.Gather(vp);
 assert(r.scene_revision_==2&&r.opaque_revision_==2&&r.cutout_revision_==1&&r.cpos_==saved&&r.masks_[0]==mask&&r.positions_[0]==5);
 r.cache_[4]=std::make_shared<RtShadows::Entry>(make(4,true));r.Gather(vp);assert(r.opaque_revision_==2&&r.cutout_revision_==2&&r.cidx_.size()==6&&r.cidx_[3]==3&&r.masks_.size()==2);
 app::Get().rt_cutout_geometry=false;r.Gather(vp);assert(r.cutout_revision_==3&&r.cidx_.empty()&&r.masks_.empty());
 app::Get().rt_cutout_geometry=true;r.Gather(vp);assert(r.cutout_revision_==4&&r.cidx_.size()==6);
 app::Get().rt_reuse_scene=false;r.Gather(vp);assert(r.opaque_revision_==3&&r.cutout_revision_==5);
 // Old off-screen LOD must disappear even if Keep would retain it.
 app::Get().rt_reuse_scene=true;
 RtShadows lod; lod.frame_=2;
 lod.cache_[1]=std::make_shared<RtShadows::Entry>(make(1,false));lod.cache_[1]->lod_family=99;lod.cache_[1]->last=1;
 lod.cache_[2]=std::make_shared<RtShadows::Entry>(make(2,false));lod.cache_[2]->lod_family=99;lod.cache_[2]->last=2;
 lod.cache_[3]=std::make_shared<RtShadows::Entry>(make(3,false));lod.cache_[3]->lod_family=77;lod.cache_[3]->last=1;
 lod.Gather(vp);assert(!lod.cache_.contains(1)&&lod.cache_.contains(2)&&lod.cache_.contains(3));
 assert(lod.indices_.size()==6&&lod.kept_==1);
 // Missing static refined casters survive short gaps in the visible region.
 float identity[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
 RtShadows gaps;gaps.frame_=10;auto rock=make(20,false);rock.lod_family=123;rock.last=9;
 rock.lo[2]=.3f;rock.hi[2]=.7f;
 assert(gaps.Keep(rock,identity));gaps.frame_=12;assert(gaps.Keep(rock,identity));
 gaps.frame_=13;assert(!gaps.Keep(rock,identity));
 gaps.frame_=10;rock.frames=1;assert(!gaps.Keep(rock,identity));
 rock.frames=3;rock.lod_family=0;assert(gaps.Keep(rock,identity));
 // Native static mesh leaves the camera for 120 frames. Only the three
 // missing frames after re-entry count towards the visible grace period.
 RtShadows turn;turn.cache_[1]=std::make_shared<RtShadows::Entry>(rock);
 for(turn.frame_=10;turn.frame_<130;turn.frame_++) {
    turn.Gather(vp);
    assert(turn.kept_==1 && turn.grace_draws_==0);
 }
 auto rev=turn.scene_revision_;
 for(;turn.frame_<133;turn.frame_++){
    turn.Gather(identity);
    assert(turn.grace_draws_==1 && turn.indices_.size()==3 && turn.scene_revision_==rev);
 }
 turn.cache_[1]->last=133;turn.Gather(identity);
 assert(turn.kept_==0 && turn.scene_revision_==rev && turn.grace_draws_==0);
 turn.frame_=137;turn.Gather(identity);
 assert(turn.cache_.empty() && turn.indices_.empty());
 // Absolute expiry still wins, even immediately after leaving the frustum.
 turn.frame_=1810;rock.last_outside=1809;
 assert(!turn.Keep(rock,identity));
 rock.last_outside=0;
 std::cout<<"PASS: native static caster re-entry, resubmission, expiry and transient rejection\n";
 rock.lod_family=123;rock.last=9;gaps.cache_[20]=std::make_shared<RtShadows::Entry>(rock);
 for(uint64_t k=30;k<36;k++){auto current=make(k,false);current.last=10;gaps.cache_[k]=std::make_shared<RtShadows::Entry>(current);}
 gaps.Gather(identity);assert(gaps.kept_==1&&gaps.indices_.size()==21);
 // The worker owns immutable streams even when the renderer evicts or replaces them.
 RtShadows mist;
 mist.cache_[1]=std::make_shared<RtShadows::Entry>(make(1,false));
 mist.cache_[2]=std::make_shared<RtShadows::Entry>(make(2,false));
 mist.cache_[2]->frames=1;
 mist.cache_[3]=std::make_shared<RtShadows::Entry>(make(3,false));
 mist.cache_[3]->lo[0]=mist.cache_[3]->hi[0]=500;
 std::vector<float> expected;
 mist.StaticTriangles(0,0,100,expected);
 auto snapshot=mist.SnapshotMist(0,0,100);
 mist.cache_.clear();
 assert(snapshot.floats==9 && snapshot.Expand()==expected);
 std::cout<<"PASS: deferred mist geometry after cache eviction\n";
 // Compare each rolling partial upload with a full rebuild. Include changes
 // to the middle, aligned index offset, and skipped frame slots.
 RtShadows rolling;
 uint8_t memory[3][4096]{};
 for(int i=0;i<3;i++)rolling.slots_[i].map=memory[i];
 rolling.cache_[1]=std::make_shared<RtShadows::Entry>(make(1,false));
 for(int frame=0;frame<80;frame++){
    if(frame%7==0)rolling.cache_.erase(2);
    else if(!rolling.cache_.contains(2))rolling.cache_[2]=std::make_shared<RtShadows::Entry>(make(10+frame*2,false));
    auto moving=std::make_shared<RtShadows::Entry>(make(11+frame*2,false));
    moving->pos[0]=float(frame);
    if(frame%5==0)moving->pos.resize(120);
    rolling.cache_[3]=moving;
    app::Get().rt_reuse_scene=true;rolling.Gather(vp);
    RtShadows rebuilt;rebuilt.cache_=rolling.cache_;
    app::Get().rt_reuse_scene=false;rebuilt.Gather(vp);
    assert(rolling.positions_==rebuilt.positions_ && rolling.indices_==rebuilt.indices_);
    if(frame%11!=0)rolling.Upload(rolling.slots_[frame%3]);
 }
 app::Get().rt_reuse_scene=true;
 std::cout<<"PASS: rolling opaque prefix and upload offsets across three frame slots\n";
 // Retain the mask allocation while the gathered stream refers to it.
 RtShadows life;life.cache_[1]=std::make_shared<RtShadows::Entry>(make(1,true));life.Gather(vp);
 std::weak_ptr<const CutoutMask> weak=life.cache_[1]->mask;life.cache_.clear();
 assert(!weak.expired());life.Gather(vp);assert(weak.expired());
 std::cout<<"PASS: LOD supersession and cutout mask lifetime\n";
 // The split: settled geometry joins the static part on a refresh; newer
 // geometry rides in the dynamic part without touching the static BLAS.
 RtShadows split;split.kSettleFrames=30;split.kStaticRefresh=30;split.frame_=100;
 auto old_rock=make(1,false);old_rock.first=0;old_rock.last=100;
 split.cache_[1]=std::make_shared<RtShadows::Entry>(old_rock);
 split.Gather(vp);
 assert(split.opaque_revision_==1&&split.static_indices_==3&&split.indices_.size()==3);
 auto fresh=make(2,false);fresh.first=100;fresh.last=100;fresh.pos[0]=7;
 split.cache_[2]=std::make_shared<RtShadows::Entry>(fresh);
 split.frame_=101;split.cache_[1]->last=101;split.cache_[2]->last=101;split.Gather(vp);
 assert(split.opaque_revision_==1&&split.dynamic_revision_==2&&split.static_indices_==3&&split.indices_.size()==6);
 assert(split.positions_[9]==7&&split.indices_[3]==3);
 split.frame_=131;split.cache_[1]->last=131;split.cache_[2]->last=131;split.Gather(vp);
 assert(split.opaque_revision_==2&&split.static_indices_==6&&split.dynamic_serials_.empty());
 std::cout<<"PASS: static part refresh with settled geometry, dynamic part for new geometry\n";
 std::cout<<"PASS: actual Keep/Gather component revisions, retained-only budget, refined caster grace, stable indices, mask reuse, cutout toggles and reuse-off fallback\n";
}
'''
with tempfile.TemporaryDirectory() as d:
 p=pathlib.Path(d);(p/'test.cpp').write_text(pre+fn+post)
 subprocess.run([os.environ.get('CXX','c++'),'-std=c++20','-O2',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
