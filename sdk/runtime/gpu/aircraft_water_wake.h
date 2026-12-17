#pragma once
// Bounded, world-space flyby trails from stable mission-unit IDs. The unit source
// also includes non-aircraft, so only small, fast, low airborne units qualify.
#include "gpu/post_fx.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace gpu {
class AircraftWaterWake {
public:
    static constexpr uint32_t kMaxSegments = 16;
    static constexpr float kLife = 3.0f; // same lifetime as the water shader's other wakes
    void Clear() { tracks_.clear(); now_ = -1; }
    void Update(const Craft* units, size_t count, double now, float sea, const float eye[3],
                float height, float strength, float range) {
        if (!std::isfinite(now) || !(height > 0 && strength > 0 && range > 0)) { Clear(); return; }
        if (now_ < 0 || now < now_ || now - now_ > 0.5 || std::abs(sea-sea_) > 0.1f) Clear();
        now_ = now; sea_ = sea;
        for (auto& entry : tracks_) entry.second.seen = false;
        for (size_t i=0; i<count; ++i) {
            const auto& u = units[i];
            const float h = u.pos[1]-sea;
            if (!u.id || !std::isfinite(u.size) || u.size > 32.0f || u.size < 0 ||
                !std::isfinite(h) || h < 0.6f || h > height+4.0f ||
                !std::isfinite(u.pos[0]) || !std::isfinite(u.pos[2]) ||
                std::hypot(u.pos[0]-eye[0],u.pos[2]-eye[2]) > range) continue;
            auto it = tracks_.find(u.id);
            if (it == tracks_.end()) {
                if (tracks_.size() >= 64) continue;
                it = tracks_.emplace(u.id,Track{}).first;
            }
            auto& tr = it->second;
            if (tr.seen) continue; // duplicated unit in the list
            tr.seen = true;
            float dt = float(now-tr.t);
            float dx = u.pos[0]-tr.x, dz = u.pos[2]-tr.z;
            float step = std::hypot(dx,dz);
            if (tr.t < 0 || dt > 0.25f || dt < 0 || step > 400.0f*dt+3.0f) {
                tr.have_point=false; tr.speed=0; tr.segments.clear();
            } else if (dt > 0.0001f) {
                float speed = step/dt;
                tr.speed += (speed-tr.speed)*std::min(1.0f,dt*12.0f);
                float speed_gate = Smooth(30.0f,65.0f,tr.speed);
                if (u.size == 0) speed_gate *= Smooth(40.0f,75.0f,tr.speed);
                float power = speed_gate * (1-Smooth(1.0f,height,h)) * std::clamp(strength,0.0f,2.0f);
                float width = std::clamp((u.size>0 ? u.size : 10.0f)*0.32f + h*0.19f,2.5f,10.0f);
                if (power < 0.025f || speed > 400.0f || h > height) tr.have_point=false;
                else if (!tr.have_point) {
                    tr.anchor={u.pos[0],u.pos[2],now,power,width}; tr.have_point=true;
                } else {
                    float len = std::hypot(u.pos[0]-tr.anchor.x,u.pos[2]-tr.anchor.z);
                    if (len > 50.0f || now-tr.anchor.t > 0.5) {
                        tr.anchor={u.pos[0],u.pos[2],now,power,width};
                    } else if (len >= 6.0f && (len >= 14.0f || now-tr.anchor.t >= 0.15)) {
                        Point end{u.pos[0],u.pos[2],now,power,width};
                        tr.segments.push_back({tr.anchor,end}); tr.anchor=end;
                        if (tr.segments.size()>24) tr.segments.erase(tr.segments.begin());
                    }
                }
            }
            if (dt > 0 || tr.t < 0) { tr.x=u.pos[0]; tr.z=u.pos[2]; tr.t=now; }
        }
        for (auto it=tracks_.begin();it!=tracks_.end();) {
            auto& tr=it->second;
            if (!tr.seen) tr.have_point=false;
            auto& seg=tr.segments;
            seg.erase(std::remove_if(seg.begin(),seg.end(),[&](const Segment& s){return now-s.b.t >= kLife;}),seg.end());
            if (!tr.seen && seg.empty()) it=tracks_.erase(it); else ++it;
        }
    }
    // Same two float4s as Spray::Wakes. Negative width marks a flyby (positive width is a boat/legacy wake).
    uint32_t Pack(float* out, uint32_t budget, const float eye[3]) const {
        struct Candidate { const Segment* s; float score; uint32_t id; };
        std::vector<Candidate> candidates;
        for (const auto& [id,tr] : tracks_) for (const auto& s : tr.segments) {
            float age=float(now_-s.b.t);
            if (age<0 || age>=kLife) continue;
            float d=std::hypot((s.a.x+s.b.x)*0.5f-eye[0],(s.a.z+s.b.z)*0.5f-eye[2]);
            float score=std::min(s.a.power,s.b.power)*(1-age/kLife)/(1+d/180.0f);
            candidates.push_back({&s,score,id});
        }
        budget=std::min({budget,kMaxSegments,uint32_t(candidates.size())});
        std::partial_sort(candidates.begin(),candidates.begin()+budget,candidates.end(),[](const Candidate& a,const Candidate& b){
            if(a.score!=b.score) return a.score>b.score;
            if(a.id!=b.id) return a.id<b.id;
            return a.s->b.t>b.s->b.t;
        });
        for(uint32_t i=0;i<budget;++i) {
            const auto& s=*candidates[i].s;
            float* f=out+i*8;
            f[0]=s.a.x; f[1]=s.a.z; f[2]=s.b.x; f[3]=s.b.z;
            f[4]=float(now_-s.a.t); f[5]=float(now_-s.b.t);
            f[6]=std::min(s.a.power,s.b.power); f[7]=-0.5f*(s.a.width+s.b.width);
        }
        return budget;
    }
private:
    static float Smooth(float lo,float hi,float x) {
        float t=std::clamp((x-lo)/std::max(hi-lo,0.001f),0.0f,1.0f); return t*t*(3-2*t);
    }
    struct Point { float x,z; double t; float power,width; };
    struct Segment { Point a,b; };
    struct Track { float x=0,z=0,speed=0; double t=-1; bool seen=false,have_point=false; Point anchor{}; std::vector<Segment> segments; };
    std::unordered_map<uint32_t,Track> tracks_;
    double now_=-1;
    float sea_=0;
};
} // namespace gpu
