#include "gpu/debris_world.h"
#include "gpu/post_fx.h"
#include <algorithm>
#include <atomic>
#include <cmath>

namespace gpu::shards {
namespace {
std::atomic<std::shared_ptr<const Scene>> current;
std::mutex splashMutex;
std::vector<Impact> impacts;
std::atomic<uint64_t> last_step{0};  // the snapshot frame a piece last moved in

float Length(Vec a) { return std::sqrt(Dot(a,a)); }
Vec Cross(Vec a,Vec b) { return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x}; }
Vec Low(Vec a,Vec b) { return {std::min(a.x,b.x),std::min(a.y,b.y),std::min(a.z,b.z)}; }
Vec High(Vec a,Vec b) { return {std::max(a.x,b.x),std::max(a.y,b.y),std::max(a.z,b.z)}; }
bool Overlap(Bounds a,Bounds b) {
    return a.lo.x<=b.hi.x && a.lo.y<=b.hi.y && a.lo.z<=b.hi.z &&
           b.lo.x<=a.hi.x && b.lo.y<=a.hi.y && b.lo.z<=a.hi.z;
}
const Mover* Nearest(const Scene& world,Vec p) {
    const Mover* best=nullptr;
    float score=1;
    for (const auto& m:world.movers) {
        Vec d=p-m.pos;
        float r=Dot(d,d)/(m.radius*m.radius);
        if (r<score) { score=r; best=&m; }
    }
    return best;
}
Vec Flow(const airflow::Volume& air,Vec wind,Vec p) {
    Vec flow=wind;
    for (uint32_t i=0;i<air.Count();++i) {
        const auto& row=air.rows[i];
        Vec a=Read(row[0]),axis=Read(row[1]);
        float len=Length(axis),radius=row[0][3];
        if (len<.001f) continue;
        Vec dir=axis*(1/len);
        Vec r=p-a-dir*std::clamp(Dot(p-a,dir),0.f,len);
        float f=1-Dot(r,r)/(radius*radius);
        if (f<=0) continue;
        Vec radial=r-dir*Dot(r,dir);
        Vec normal=radial*(1/std::max(.01f,Length(radial)));
        Vec side=Cross(dir,{0,1,0});
        side=side*(1/std::max(.01f,Length(side)));
        float swirl=std::clamp(Dot(normal,side)*2,-1.f,1.f)*row[2][0];
        flow=flow+(normal*(row[1][3]*std::min(1.f,Length(radial)/(.18f*radius)))+
                   Cross(dir,radial)*swirl+dir*row[2][1])*(f*f);
    }
    return flow;
}
struct Hit { float t=1.00001f; Vec n,velocity,at; };
void Sweep(const Mesh& mesh,Vec from,Vec to,float dt,Hit& hit) {
    // In the moving surface's frame, sweep against its most recent pose.
    from=from+mesh.velocity*dt;
    Bounds path{Low(from,to),High(from,to)};
    if (!Overlap(path,mesh.box)) return;
    const auto& ids=*mesh.indices;
    auto vertex=[&](size_t i){return Read(mesh.vertices+3ull*ids[i]);};
    constexpr size_t batch=96*3;
    if (mesh.blocks) {
        // Only build finer bounds on first contact. Immutable mesh streams and
        // their bounds survive eviction while a physics snapshot references them.
        std::call_once(mesh.blocks->ready,[&] {
            auto& boxes=mesh.blocks->boxes;
            boxes.reserve((ids.size()+batch-1)/batch);
            for (size_t i=0;i<ids.size();++i) {
                Vec p=vertex(i);
                if (i%batch==0) boxes.push_back({p,p});
                else { auto& b=boxes.back(); b.lo=Low(b.lo,p); b.hi=High(b.hi,p); }
            }
        });
    }
    Vec delta=to-from;
    for (size_t start=0;start<ids.size();start+=batch) {
        if (mesh.blocks && !Overlap(path,mesh.blocks->boxes[start/batch])) continue;
        const size_t end=std::min(start+batch,ids.size());
        for (size_t i=start;i+2<end;i+=3) {
            Vec a=vertex(i),u=vertex(i+1)-a,v=vertex(i+2)-a;
            Vec p=Cross(delta,v),r=from-a;
            float det=Dot(u,p);
            if (std::abs(det)<1e-8f) continue;
            float x=Dot(r,p)/det;
            if (x<0 || x>1) continue;
            Vec q=Cross(r,u);
            float y=Dot(delta,q)/det;
            if (y<0 || x+y>1) continue;
            float t=Dot(v,q)/det;
            if (!(t>.00001f && t<hit.t)) continue;
            Vec n=Cross(u,v);
            // The contact in world space at the end of the step: on the surface's current pose.
            hit={t,n*((det>0?1.f:-1.f)/std::max(Length(n),1e-9f)),mesh.velocity,from+delta*t};
        }
    }
}

// A fixed spatial hash for nearby guest fragments. Never dereference another
// game object or keep a pointer to its memory after its update.
struct Peer { Vec p,v; uint32_t id; float radius; uint64_t frame; };
void Contact(const Scene& s,uint32_t id,float radius,Vec& p,Vec& v) {
    static thread_local Peer cells[2048]{};
    auto key=[](int x,int y,int z){return (unsigned(x)*73856093u ^ unsigned(y)*19349663u ^ unsigned(z)*83492791u)&2047u;};
    int x=int(std::floor(p.x)),y=int(std::floor(p.y)),z=int(std::floor(p.z));
    for (int a=x-1;a<=x+1;++a) for(int b=y-1;b<=y+1;++b) for(int c=z-1;c<=z+1;++c) {
        const auto& other=cells[key(a,b,c)];
        if (!other.id || other.id==id || s.frame-other.frame>1) continue;
        Vec r=p-other.p;
        float sep=radius+other.radius;
        float d2=Dot(r,r);
        if (!(d2<sep*sep && d2>1e-8f)) continue;
        float d=std::sqrt(d2);
        Vec n=r*(1/d);
        float inward=Dot(v-other.v,n);
        if (inward<0) { v=v-n*(inward*.68f); p=p+n*((sep-d)*.5f); }
    }
    cells[key(x,y,z)]={p,v,id,radius,s.frame};
}
} // namespace

void Publish(std::shared_ptr<Scene> s,const Craft* craft,size_t count) {
    auto old=current.load();
    float dt=old ? float(s->time-old->time) : 0;
    s->movers.reserve(count);
    for(size_t i=0;i<count;++i) {
        const Craft& c=craft[i];
        Mover m{c.id,Read(c.pos),{},std::clamp(c.size*.68f,8.f,100.f)};
        if (old && dt>=0 && dt<.2f) for(const auto& prev:old->movers) {
            if (prev.id!=m.id) continue;
            Vec vel=dt>.0001f ? (m.pos-prev.pos)*(1/dt) : prev.velocity;
            if (Length(vel)<600) m.velocity=vel;
            break;
        }
        s->movers.push_back(m);
    }
    for (auto& mesh:s->meshes) {
        if (mesh.moving) {
            if (auto m=Nearest(*s,(mesh.box.lo+mesh.box.hi)*.5f)) mesh.velocity=m->velocity;
        }
    }
    current.store(std::move(s));
}

Vec Eject(Vec p,Vec v) {
    auto s=current.load();
    if (s) if (const auto* m=Nearest(*s,p)) {
        // Keep the authored sideways throw. Supply missing forward momentum
        // only when the game did not already include it.
        float speed=Length(m->velocity);
        if (speed>3) v=v+m->velocity*std::clamp(.98f-Dot(v,m->velocity)/(speed*speed),0.f,1.f);
    }
    return v;
}

bool Busy(uint64_t frame) {
    // Two seconds or so at any frame rate: a new burst gets its world one frame late.
    return frame-last_step.load(std::memory_order_relaxed)<240;
}

bool Sea() {
    auto s=current.load();
    return s && s->sea;
}

bool OpenWater(Vec p) {
    auto s=current.load();
    if (!s) return true;
    Hit h;
    const Vec from{p.x,std::max(p.y,0.f)+8,p.z},to{p.x,std::min(p.y,0.f)-1.5f,p.z};
    for (const auto& mesh:s->meshes) Sweep(mesh,from,to,0,h);
    return !(h.t<=1 && h.at.y>-.75f);
}

bool Step(Vec from,Vec& to,Vec& velocity,float dt,Kind kind,uint32_t id) {
    auto s=current.load();
    if (!s || !(dt>0 && dt<=.2f) || !(Dot(from,from)<1e12f && Dot(to,to)<1e12f && Dot(velocity,velocity)<1e8f)) return false;
    last_step.store(s->frame,std::memory_order_relaxed);
    bool casing=kind==Kind::Casing;
    bool wet=s->sea && from.y<0;
    Vec v=velocity;
    if (wet) {
        Vec sink{0,casing?-.8f:-1.65f,0};
        v=sink+(v-sink)*std::exp(-dt*9);
    } else {
        // casings, fragments and sparks are heavy for their size: braked by still air, not carried by the wind or
        // the planes' wakes (the wakes' push and swirl, tuned for smoke and cloud, flung casings back past the camera)
        Vec rel=Vec{0,0,0}-v;
        // a casing drops away under its aircraft and falls behind it over a second or so
        float drag=casing ? .1f+.0022f*Length(rel) : kind==Kind::Spark ? .65f : .045f;
        v=v+rel*std::min(.8f,drag*dt);
    }
    to=from+v*dt;
    Hit h;
    for (const auto& mesh:s->meshes) Sweep(mesh,from,to,dt,h);
    if (s->sea && !wet && to.y<0 && from.y>=0 && from.y/(from.y-to.y)<h.t) {
        float t=from.y/(from.y-to.y);
        Vec surface=from+(to-from)*t;
        if (v.y<-.8f) {
            std::lock_guard lock(splashMutex);
            if (impacts.size()<32) impacts.push_back({surface,std::clamp(-v.y*(casing?.009f:.025f),.08f,1.f)});
        }
        v=v*.13f;
        v.y=std::clamp(v.y,-3.f,-.45f);
        to=surface+v*((1-t)*dt);
        to.y=std::min(-.002f,to.y);
        wet=true;
    } else if (h.t<=1) {
        Vec rel=v-h.velocity;
        float normal=Dot(rel,h.n);
        Vec tangent=rel-h.n*normal;
        float restitution=wet || normal> -1.1f ? 0.f : casing?.49f:.31f;
        v=h.velocity+tangent*(wet?.45f:.76f)-h.n*(normal*restitution);
        to=h.at+h.n*.008f;
    }
    const Vec before=v;
    if (id && Dot(to,to)<1e12f) Contact(*s,id,casing?.055f:.31f,to,v);
    velocity=v;
    return wet || h.t<=1 || Dot(v-before,v-before)>0;
}

std::vector<Impact> TakeImpacts() {
    std::lock_guard lock(splashMutex);
    std::vector<Impact> result;
    result.swap(impacts);
    return result;
}
Vec AirFlow(const airflow::Volume& air,Vec wind,Vec p) { return Flow(air,wind,p); }
} // namespace gpu::shards
