#pragma once
// World-space capsule wakes, packed as float4 rows. The first two rows are the
// union AABB and count; each segment retains the existing particle wake layout.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <array>
#include <vector>
#include <unordered_map>
namespace gpu::airflow {
inline constexpr uint32_t kMax = 12;
struct Volume {
    float lo[4] = {}, hi[4] = {};
    float rows[kMax][3][4] = {};
    uint32_t Count() const { return uint32_t(lo[3]); }
    bool Add(const float (&r)[3][4]) {
        const uint32_t n = Count();
        if (n >= kMax || !std::isfinite(r[0][3]) || r[0][3] <= 0) return false;
        for (const auto& row : r) for (float v : row) if (!std::isfinite(v)) return false;
        const float radius = r[0][3];
        for (int k=0; k<3; ++k) {
            const float a = r[0][k], b = a+r[1][k];
            if (!std::isfinite(b)) return false;
        }
        for (int k=0; k<3; ++k) {
            const float a = r[0][k], b = a+r[1][k];
            const float l = std::min(a,b)-radius, h = std::max(a,b)+radius;
            lo[k] = n ? std::min(lo[k],l) : l;
            hi[k] = n ? std::max(hi[k],h) : h;
        }
        std::memcpy(rows[n],r,sizeof(rows[n])); lo[3]=float(n+1); return true;
    }
};
static_assert(sizeof(Volume) == (2+3*kMax)*16);
inline float SpeedFactor(float speed, float size) {
    // Broad slow airships still displace air; small craft need real motion.
    const float big = std::clamp((size-22.f)/55.f,0.f,1.f);
    const float start = 10.f-7.f*big, span=65.f-47.f*big;
    return std::clamp((speed-start)/span,0.f,1.f);
}
inline float Radius(float size, float age) {
    return std::clamp(size>0 ? size*.75f : 9.f,6.f,65.f)*(1.f+.38f*age);
}
// felt at once behind the plane (its downwash and the air it shoves aside), strongest a fifth of a second on,
// settling over three and a half seconds
inline float Envelope(float age) {
    auto smooth=[](float a,float b,float x) { float t=std::clamp((x-a)/(b-a),0.f,1.f);return t*t*(3.f-2.f*t); };
    return (.4f+.6f*smooth(0.f,.18f,age))*(1.f-smooth(1.1f,3.5f,age));
}
// Optional render-observed rigid movers absent from the game's unit list.
// A shared mesh seen at multiple locations is ambiguous, so never infer velocity
// by matching such draws. Require three consecutive observations of real motion.
class Assets {
public:
    struct Sample { uint64_t id; float pos[3]; float size; };
    static constexpr size_t kLimit=64;
    void Observe(uint64_t key,const float p[3],float size,uint64_t frame) {
        if (!key || !(size>=6.f && size<=160.f)) return;
        for(int k=0;k<3;++k) if(!std::isfinite(p[k])) return;
        auto it=entries_.find(key);
        if (it==entries_.end()) {
            if(entries_.size()>=kLimit) {
                // Make room for newly visible movers after static candidates have
                // had a full observation window; do not churn confirmed movers.
                auto victim=entries_.end();
                for(auto v=entries_.begin();v!=entries_.end();++v)
                    if(v->second.still>=30 && (victim==entries_.end() || v->second.id<victim->second.id)) victim=v;
                if(victim==entries_.end()) return;
                entries_.erase(victim);
            }
            it=entries_.emplace(key,Entry{}).first;
            it->second.id=++serial_;
        }
        Entry& e=it->second;
        if(e.frame==frame) {
            float d=0; for(int k=0;k<3;++k) d+=(p[k]-e.pos[k])*(p[k]-e.pos[k]);
            if(d>4.f) e.ambiguous=true;
            return;
        }
        e.frame=frame; e.ambiguous=false; e.size=size;
        std::copy_n(p,3,e.pos);
    }
    // Same key, same frame: update ambiguity without walking the vertex buffer again.
    // Existing keys on later frames keep their measured extent; large static scenery
    // is inexpensive to observe and never creates a wake without real movement.
    bool ObserveKnown(uint64_t key,const float p[3],uint64_t frame) {
        auto it=entries_.find(key);if(it==entries_.end()) return false;
        Observe(key,p,it->second.size,frame);return true;
    }
    void Clear(){entries_.clear();}
    std::vector<Sample> Finish(uint64_t current,float dt) {
        std::vector<Sample> out;
        for(auto it=entries_.begin();it!=entries_.end();) {
            Entry& e=it->second;
            if(e.frame+1!=current) {it=entries_.erase(it);continue;}
            float d=0; for(int k=0;k<3;++k) d+=(e.pos[k]-e.last[k])*(e.pos[k]-e.last[k]);
            float speed=std::sqrt(d)/std::max(dt,.001f);
            bool continuous=e.last_frame!=UINT64_MAX && e.last_frame+1==e.frame && !e.ambiguous && !e.last_ambiguous;
            // A small minimum also rejects floating point noise from static transforms.
            if(continuous && speed>=3.f && speed<=300.f && d>.0025f) {e.moving=std::min(e.moving+1,100u);e.still=0;}
            else {e.moving=0;e.still=std::min(e.still+1,100u);}
            if(e.moving>=2) {Sample a{};a.id=e.id;a.size=e.size;std::copy_n(e.pos,3,a.pos);out.push_back(a);}
            e.last_frame=e.frame;e.last_ambiguous=e.ambiguous;std::copy_n(e.pos,3,e.last);++it;
        }
        return out;
    }
private:
    struct Entry {uint64_t id=0,frame=UINT64_MAX,last_frame=UINT64_MAX;float pos[3]={},last[3]={},size=0;bool ambiguous=false,last_ambiguous=false;uint32_t moving=0,still=0;};
    uint64_t serial_=0;
    std::unordered_map<uint64_t,Entry> entries_;
};
// Compact-support kernel: exactly zero outside the capsule. No global sky distortion.
// a: start, radius; b: the segment, its push out; e: swirl, drag along, clearing, the segment's age (s)
inline constexpr const char* kKernelHlsl = R"(
float AirHash(float3 c) {
    c = frac(c*.1031);
    c += dot(c,c.yzx+33.33);
    return frac((c.x+c.y)*c.z);
}
float AirNoise(float3 p) {
    float3 i = floor(p), f = frac(p);
    f = f*f*(3-2*f);
    return lerp(lerp(lerp(AirHash(i),AirHash(i+float3(1,0,0)),f.x),lerp(AirHash(i+float3(0,1,0)),AirHash(i+float3(1,1,0)),f.x),f.y),
                lerp(lerp(AirHash(i+float3(0,0,1)),AirHash(i+float3(1,0,1)),f.x),lerp(AirHash(i+float3(0,1,1)),AirHash(i+float3(1,1,1)),f.x),f.y),f.z);
}
float4 AirCapsule(float3 p, float4 a, float4 b, float4 e) {
    float l2 = dot(b.xyz,b.xyz);
    if (l2 < 1e-5 || a.w <= 0) return 0;
    float3 r = p-a.xyz-b.xyz*saturate(dot(p-a.xyz,b.xyz)/l2);
    float d2 = dot(r,r)/max(a.w*a.w,1e-4);
    if (d2 >= 1) return 0;
    float f = (1-d2)*(1-d2);
    float3 dir = b.xyz*rsqrt(l2);
    float3 radial = r-dir*dot(r,dir);
    float rl = length(radial);
    float3 normal = radial/max(rl,.01);
    float3 side = cross(dir,float3(0,1,0));
    side = dot(side,side) > 1e-4 ? normalize(side) : float3(1,0,0);
    // turbulence: noise about the wake's own size, rolling on as it ages, so no two stretches of it are alike
    float3 q = p/max(a.w,1.0)*2.3+e.w*.6;
    float n1 = AirNoise(q), n2 = AirNoise(q*2.7+5.3), n3 = AirNoise(q*1.9+17.1);
    float var = .55+.9*(n1*.65+n2*.35);
    // the wingtip vortices: two cores a wingspan apart, turning against each other (down between them, up outside),
    // what rolls smoke and cloud into curls behind a plane
    float span = .42*a.w, core = .16*a.w;
    float3 r1 = radial-side*span, r2 = radial+side*span;
    float3 vort = (cross(dir,r1)/(dot(r1,r1)+core*core)-cross(dir,r2)/(dot(r2,r2)+core*core))*a.w*a.w*e.x*.35;
    // the rim broken into wisps rather than a clean tunnel wall
    float3 frayed = (float3(n2,n3,n1)-.5)*a.w*.22*saturate(e.x+b.w/a.w);
    // Inverse-advection uses the negative of this displacement. Keep the core
    // softly cleared, with a rolling, ragged rim rather than a hard tunnel.
    float3 shift = (normal*b.w*saturate(rl/max(.18*a.w,.01))+vort+dir*e.y+frayed)*var;
    return float4(shift*f, f*saturate(e.z)*saturate(.55+.9*n1));
}
)";
// the planes' wakes at a point: every capsule of the wake rows summed (each effect's constants hold the rows as
// float4 wake[WAKE_ROWS]: a header, 3 rows a capsule, the union's bounds in the last two). One copy for every pass
// that reads them: the GPU particles, the grass, the world's blended draws and the shared air's probes
inline constexpr const char* kWakeAtHlsl = R"(
float4 WakeAt(float3 p) {
    uint n = min((uint)wake[0].w,12u);
    if (n==0 || any(p<wake[71].xyz) || any(p>wake[72].xyz)) return 0;
    float4 sum = 0;
    [loop] for(uint i=0;i<n;++i)
        sum += AirCapsule(p,wake[1+3*i],wake[2+3*i],wake[3+3*i]);
    sum.xyz *= min(1.0,45.0/max(length(sum.xyz),.001));
    sum.w = min(sum.w,.78);
    return sum;
}
)";
} // namespace gpu::airflow
