#!/usr/bin/env python3
"""Compile the actual CPU Gather method with a small portable test double.
Tests component revision decisions and index/mask stream construction, not DXR.
"""
import pathlib, subprocess, tempfile, os
root=pathlib.Path(__file__).resolve().parents[2]
s=(root/'sdk/runtime/gpu/rt_shadows.cpp').read_text()
start=s.index('bool RtShadows::Keep(')
end=s.index('\nbool RtShadows::Ensure', start)
fn=s[start:end]
pre=r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <iostream>
namespace app { struct Settings {bool rt_cutout_geometry=true,rt_reuse_scene=true;}; Settings& Get(){static Settings s;return s;} }
struct CutoutMask {};
struct RtShadows {
 struct Entry {std::vector<float> pos,uv;std::vector<uint32_t> idx;std::shared_ptr<const CutoutMask> mask;float lo[3]{},hi[3]{};uint32_t last=1,frames=3;uint64_t serial=0,lod_family=0;};
 uint32_t kept_=0,frame_=1;size_t kept_tris_=0;static constexpr size_t kRetainTriangles=4; static constexpr uint32_t kStaticFrames=3; uint32_t retain_frames_=1800;
 std::unordered_map<uint64_t,Entry> cache_;
 std::vector<uint64_t> opaque_serials_,cutout_serials_;
 uint64_t scene_revision_=0,opaque_revision_=0,cutout_revision_=0;
 std::vector<float> positions_,cpos_,cuv_;std::vector<uint32_t> indices_,cidx_,ctri_;std::vector<std::shared_ptr<const CutoutMask>> masks_;
 bool Keep(const Entry&,const float*)const;
 void Gather(const float vp[16]);
};
'''
post=r'''
int main(){
 RtShadows r;float vp[16]{};
 auto make=[](uint64_t serial,bool cut){RtShadows::Entry e;e.serial=serial;e.pos={0,0,0,1,0,0,0,1,0};e.idx={0,1,2};if(cut){e.mask=std::make_shared<CutoutMask>();e.uv={0,0,1,0,0,1};}return e;};
 r.cache_[1]=make(1,false);r.cache_[2]=make(2,true);r.Gather(vp);
 assert(r.scene_revision_==1&&r.opaque_revision_==1&&r.cutout_revision_==1);
 assert(r.indices_.size()==3&&r.cidx_.size()==3&&r.masks_.size()==1&&r.ctri_[0]==0);
 r.Gather(vp);assert(r.scene_revision_==1);
 auto saved=r.cpos_;auto mask=r.masks_[0];r.cache_[1]=make(3,false);r.cache_[1].pos[0]=5;r.Gather(vp);
 assert(r.scene_revision_==2&&r.opaque_revision_==2&&r.cutout_revision_==1&&r.cpos_==saved&&r.masks_[0]==mask&&r.positions_[0]==5);
 r.cache_[4]=make(4,true);r.Gather(vp);assert(r.opaque_revision_==2&&r.cutout_revision_==2&&r.cidx_.size()==6&&r.cidx_[3]==3&&r.masks_.size()==2);
 app::Get().rt_cutout_geometry=false;r.Gather(vp);assert(r.cutout_revision_==3&&r.cidx_.empty()&&r.masks_.empty());
 app::Get().rt_cutout_geometry=true;r.Gather(vp);assert(r.cutout_revision_==4&&r.cidx_.size()==6);
 app::Get().rt_reuse_scene=false;r.Gather(vp);assert(r.opaque_revision_==3&&r.cutout_revision_==5);
 // Old off-screen LOD must disappear even if Keep would retain it.
 app::Get().rt_reuse_scene=true;
 RtShadows lod; lod.frame_=2;
 lod.cache_[1]=make(1,false);lod.cache_[1].lod_family=99;lod.cache_[1].last=1;
 lod.cache_[2]=make(2,false);lod.cache_[2].lod_family=99;lod.cache_[2].last=2;
 lod.cache_[3]=make(3,false);lod.cache_[3].lod_family=77;lod.cache_[3].last=1;
 lod.Gather(vp);assert(!lod.cache_.contains(1)&&lod.cache_.contains(2)&&lod.cache_.contains(3));
 assert(lod.indices_.size()==6&&lod.kept_==1);
 // Missing static refined casters survive short gaps in the visible region.
 float identity[16]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
 RtShadows gaps;gaps.frame_=10;auto rock=make(20,false);rock.lod_family=123;rock.last=9;
 rock.lo[2]=.3f;rock.hi[2]=.7f;
 assert(gaps.Keep(rock,identity));gaps.frame_=12;assert(gaps.Keep(rock,identity));
 gaps.frame_=13;assert(!gaps.Keep(rock,identity));
 gaps.frame_=10;rock.frames=1;assert(!gaps.Keep(rock,identity));
 rock.frames=3;rock.lod_family=0;assert(!gaps.Keep(rock,identity));
 rock.lod_family=123;rock.last=9;gaps.cache_[20]=rock;
 for(uint64_t k=30;k<36;k++){auto current=make(k,false);current.last=10;gaps.cache_[k]=current;}
 gaps.Gather(identity);assert(gaps.kept_==1&&gaps.indices_.size()==21);
 // Retain the mask allocation while the gathered stream refers to it.
 RtShadows life;life.cache_[1]=make(1,true);life.Gather(vp);
 std::weak_ptr<const CutoutMask> weak=life.cache_[1].mask;life.cache_.clear();
 assert(!weak.expired());life.Gather(vp);assert(weak.expired());
 std::cout<<"PASS: LOD supersession and cutout mask lifetime\n";
 std::cout<<"PASS: actual Keep/Gather component revisions, retained-only budget, refined caster grace, stable indices, mask reuse, cutout toggles and reuse-off fallback\n";
}
'''
with tempfile.TemporaryDirectory() as d:
 p=pathlib.Path(d);(p/'test.cpp').write_text(pre+fn+post)
 subprocess.run([os.environ.get('CXX','c++'),'-std=c++20','-O2',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
