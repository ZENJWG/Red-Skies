[numthreads(1,1,1)]
void cssortargs(uint id : SV_DispatchThreadID) {
    uint c = min(args.Load(A_BLEND+4),(uint)sim.y);
    uint n = c<=1024 ? 1024 : 1u<<(firstbithigh(c-1)+1);
    skeys[sk.z] = uint2(n,c);
    dargs.Store3(16,uint3(n/1024,1,1));
}
[numthreads(512,1,1)]
void cssortinit(uint tid : SV_GroupThreadID, uint g : SV_GroupID) {
    uint cap = (uint)sim.y, c = skeys[sk.z].y, base = g*1024;
    [unroll] for (uint h=0;h<2;++h) {
        uint e = tid+h*512, i = base+e;
        uint2 kv = uint2(0xFFFFFFFFu,0);
        if (i<c) {
            uint me = lists[cap+i];
            float d = length(outp[me].pos-eye.xyz);
            kv = uint2(~asuint(max(d,0.)),me);
        }
        gsort[e] = kv;
    }
    SortLocal(tid,base,2,1024);
    skeys[base+tid] = gsort[tid], skeys[base+tid+512] = gsort[tid+512];
}
[numthreads(512,1,1)]
void cssortouter(uint id : SV_DispatchThreadID) {
    uint k = sk.x, j = sk.y;
    if (k>SortN()) return;
    uint lo = ((id&~(j-1))<<1)|(id&(j-1));
    uint2 a = skeys[lo], b = skeys[lo+j];
    SortStep(a,b,(lo&k)==0);
    skeys[lo] = a, skeys[lo+j] = b;
}
[numthreads(512,1,1)]
void cssortinner(uint tid : SV_GroupThreadID, uint g : SV_GroupID) {
    uint k = sk.x;
    if (k>SortN()) return;
    uint base = g*1024;
    gsort[tid] = skeys[base+tid], gsort[tid+512] = skeys[base+tid+512];
    // (the merge's narrow steps alone: SortLocal from k with its steps capped at the group's)
    for (uint j=512;j>0;j>>=1) {
        GroupMemoryBarrierWithGroupSync();
        uint lo = ((tid&~(j-1))<<1)|(tid&(j-1));
        uint2 a = gsort[lo], b = gsort[lo+j];
        SortStep(a,b,((base+lo)&k)==0);
        gsort[lo] = a, gsort[lo+j] = b;
    }
    GroupMemoryBarrierWithGroupSync();
    skeys[base+tid] = gsort[tid], skeys[base+tid+512] = gsort[tid+512];
}
[numthreads(512,1,1)]
void cssortout(uint tid : SV_GroupThreadID, uint g : SV_GroupID) {
    uint cap = (uint)sim.y, c = skeys[sk.z].y;
    [unroll] for (uint h=0;h<2;++h) {
        uint i = g*1024+tid+h*512;
        if (i<c) lists[cap+i] = skeys[i].y;
    }
}

// the air's turbulence: a curl of three noises, a slow roll carried with the wind
float3 Curl(float3 p) {
    const float e = .5;
    float3 dx = float3(e,0,0), dy = float3(0,e,0), dz = float3(0,0,e);
    float a = Noise3(p+dy)-Noise3(p-dy), b = Noise3(p+dz+31.4)-Noise3(p-dz+31.4);
    float c = Noise3(p+dz+57.1)-Noise3(p-dz+57.1), d = Noise3(p+dx+71.9)-Noise3(p-dx+71.9);
    float f = Noise3(p+dx+13.7)-Noise3(p-dx+13.7), g = Noise3(p+dy+93.3)-Noise3(p-dy+93.3);
    return float3(a-b,c-d,f-g)/(2*e);
}

#ifdef WORLD
// the world as the ray traced scene holds it (world space, every opaque draw it took: land, ships, buildings, planes)
RaytracingAccelerationStructure world : register(t3);
bool WorldRay(float3 o, float3 d, float reach, out float t) {
    t = 0;
    // a ray from a broken place (NaN, infinity) can run on in the traversal until Windows removes the device
    if (any(!isfinite(o)) || any(!isfinite(d)) || !isfinite(reach) || !(reach>0) || dot(d,d)<.5) return false;
    reach = min(reach,1e5);
    RayDesc r;
    r.Origin = o;
    r.Direction = d;
    r.TMin = 0;
    r.TMax = reach;
    // the first hit, as the ray traced shadows take it: a step's ray is short, so the first is as good as the nearest,
    // and the search over the whole scene that a nearest hit needs is not made (one of those, after an explosion
    // broke something, ran on until Windows removed the device)
    RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline(world, 0, 0x01, r);
    q.Proceed();
    t = q.CommittedRayT();
    return q.CommittedStatus()==COMMITTED_TRIANGLE_HIT;
}
// the step from a to b met the world: where, and the surface's facing from two more rays beside the first
bool WorldHit(float3 a, float3 b, out float3 hit, out float3 n) {
    hit = b;
    n = float3(0,1,0);
    float3 d = b-a;
    float len = length(d);
    if (len<1e-4) return false;
    d /= len;
    float th;
    if (!WorldRay(a,d,len,th)) return false;
    hit = a+d*th;
    float3 side = normalize(cross(d,abs(d.y)<.9 ? float3(0,1,0) : float3(1,0,0))), lift = cross(side,d);
    float t1, t2;
    const float e = .15;
    if (WorldRay(a+side*e,d,len+2,t1) && WorldRay(a+lift*e,d,len+2,t2)) {
        float3 cn = cross(a+side*e+d*t1-hit,a+lift*e+d*t2-hit);
        n = dot(cn,cn)>1e-12 ? normalize(cn) : -d;  // (the three hits in a line: no facing to take)
        if (dot(n,d)>0) n = -n;
    } else {
        n = -d;
    }
    return true;
}
#endif

// off a surface at S facing n: what hits it stops moving with its source, bounces and loses most of its speed
void Bounce(inout float3 v, inout float3 carry, inout float3 np, uint t, float3 S, float3 n) {
    v += carry;
    carry = 0;
    float vn = dot(v,n);
    if (vn<0) v -= n*vn*(t==F_SPARK ? 1.45 : 1.2);
    v *= t==F_SPARK ? .6 : .35;
    np = S+n*.05;
}

// a particle thrown off another as it moves (a spark off a hard bounce, an ember off a burning fragment, a drop off
// a fragment into the sea): appended to the survivors' pool, simulated and drawn from the next frame (never itself
// throwing off more: P_CHILD)
void SpawnChild(P c) {
    uint k;
    args.InterlockedAdd(CountAt(1-PoolIn()),1,k);
    if (k<(uint)sim.y) outp[k] = Pack(c);
}
P ChildOf(P p, uint t, float3 pos, float3 vel, float life, float size) {
    P c;
    c.pos = pos;
    c.vel = vel;
    c.carry = 0;
    c.age = 0;
    c.life = life;
    c.size = size;
    c.grow = t==F_WATER ? 1 : 0;
    c.seed = frac(p.seed*7.131+.37);
    c.fam = t | (p.fam&0xF100u) | P_CHILD;
    c.pad = 0;
    return c;
}
