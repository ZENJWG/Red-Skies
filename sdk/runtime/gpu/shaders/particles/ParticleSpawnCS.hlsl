// the frame's counts (one thread, first): the draw lists empty, the pool the survivors go to empty; a level's first
// frame or a new budget (dt marked huge) the live pool emptied too
[numthreads(1,1,1)]
void csbegin(uint id : SV_DispatchThreadID) {
    args.Store4(A_ADD,uint4(6,0,0,0));
    args.Store4(A_BLEND,uint4(6,0,0,0));
    args.Store4(A_MESH,uint4(36,0,0,0));  // a fragment: 12 triangles (vsmesh)
    args.Store4(A_RIBBON,uint4(6*(TRAIL_PTS-1),0,0,0));  // a ribbon: its segments' quads (vsribbon)
    args.Store(A_VOL,0);
    args.Store(A_AREA,0);
    if (sim.x>1e5) args.Store(A_SHARE,0);
    args.Store(CountAt(1-PoolIn()),0);
    if (sim.x>1e5) args.Store(CountAt(PoolIn()),0);
}

// a thread a new particle (ParticleSpawnCS): its emitter found by its place among the emitters' firsts, appended to
// the live pool's end; past the pool's size it is not born
[numthreads(64,1,1)]
void csemit(uint id : SV_DispatchThreadID) {
    uint n = (uint)sim.w, ne = (uint)misc.x;
    if (id>=n || ne==0) return;
    uint lo = 0, hi = ne-1;
    [loop] while (lo<hi) {
        uint mid = (lo+hi+1)>>1;
        if (emitters[mid].first<=id) lo = mid; else hi = mid-1;
    }
    E e = emitters[lo];
    if (!Worth(e,id-e.first)) return;
    uint slot = Take(CountAt(PoolIn()));
    if (slot>=(uint)sim.y) return;
    P np = Born(e,id-e.first);
    // spray thrown up off the waves, from where their surface is and not the flat sea's height
    uint nt = np.fam&0xFFu;
    if (lim.y>.5 && e.heat<=9.5 && abs(e.pos.y)<1.5 && (nt==F_WATER || nt==F_MIST)) np.pos.y += SeaAt(e.pos.xz);
    if (WantsTrail(np)) np.pad = TrailTake(np.pos);
    parts[slot] = Pack(np);
}

// the tall grass shedding clippings, a GPU driven emitter (no emitters from the CPU): each thread a chance at one
// blade torn off this frame, where the field (GrassAt) says grass grows. Threads 0 to 127 sixteen to each fresh
// explosion (blasts: the first quarter second, scattered over its reach, thrown up and out), 128 to 191 under the
// planes' wakes (a point round the camera, the wake's air at the blades' height kicking them up as a low pass does),
// 192 to 255 in wind (gusts tearing a few loose), 256 to 319 pollen and seeds rising out of the grass in dry weather
[numthreads(64,1,1)]
void csgrass(uint id : SV_DispatchThreadID) {
    if (grassc.w<=0 || id>=320) return;
    float4 r = Hash01(uint4(id,asuint(eye.w),PoolIn(),81u));
    float4 q = Hash01(uint4(id,asuint(eye.w),PoolIn(),82u));
    float3 at, vel;
    float chance;
    if (id<128) {
        uint j = id/16;
        if (j>=min((uint)misc.z,8u)) return;
        float4 B = blasts[2*j];
        float age = blasts[2*j+1].x;
        if (age>.25) return;
        float a = r.x*6.2831853, d = sqrt(r.y)*(2+B.w*1.4);
        at = B.xyz+float3(cos(a)*d,0,sin(a)*d);
        float3 away = normalize(float3(cos(a),.9+q.x,sin(a)));
        vel = away*(4+10*q.y)*saturate(1.2-d/(2+B.w*1.4));
        chance = .9;
    } else {
        float a = r.x*6.2831853, d = id<256 ? 4+sqrt(r.y)*(id<192 ? 70. : 45.) : 1.5+sqrt(r.y)*22;
        at = eye.xyz+float3(cos(a)*d,0,sin(a)*d);
        vel = 0;
        chance = 0;
    }
    float gh, gc;
    float3 col;
    if (!GrassAt(at.xz,gh,gc,col) || gc<.15) return;
    at.y = gh+.15+.35*q.z;
    float3 air = opts.w>.5 ? wind.xyz : 0;
    if (id>=128 && id<192) {
        if (wind.w<.5) return;
        float4 w = WakeAt(at);
        float ws = length(w.xyz);
        chance = saturate(ws/14-.25);
        vel = w.xyz*.6+float3(0,2+3*q.y,0)*saturate(ws/10);
    } else if (id>=256) {
        // (grassc.z's fraction: how much of it, none in the rain)
        chance = frac(grassc.z)*.05;
        vel = air*.6+float3(0,.25+.35*q.y,0);
        at.y += .5*q.y;
    } else if (id>=192) {
        float ws = length(air.xz);
        chance = saturate((ws-4)/16)*.12;
        vel = air*(.5+.4*q.y)+float3(0,1+1.5*q.x,0);
    }
    if (r.z>chance*gc*grassc.w) return;
    uint slot = Take(CountAt(PoolIn()));
    if (slot>=(uint)sim.y) return;
    P p;
    p.pos = at;
    p.vel = vel;
    p.carry = float3((q.w-.5)*10,0,0);
    p.age = 0;
    p.life = 2.5+3*q.z;
    p.size = .05+.06*q.w;
    p.fam = F_LEAF | (M_GRASS<<12) | P_BLADE;
    p.seed = r.w;
    p.grow = 0;
    p.pad = PackTint(col);
    if (id>=256) {
        // a pale mote, a seed's tuft now and then; it hangs in the air (ParticleSimulateCS)
        p.life = 5+4*q.z;
        p.size = q.x>.85 ? .022 : .010+.005*q.w;
        p.pad = PackTint(saturate(lerp(float3(.95,.90,.62),float3(1,1,.96),step(.85,q.x))*(.35+dot(col,float3(.3,.59,.11))*1.2)));
    }
    parts[slot] = Pack(p);
}

// the live pool's count (over its size where births ran past it: brought back) as the update's thread groups
// (ParticleDispatchIndirectArgsCS)
[numthreads(1,1,1)]
void csargs(uint id : SV_DispatchThreadID) {
    uint n = min(args.Load(CountAt(PoolIn())),(uint)sim.y);
    args.Store(CountAt(PoolIn()),n);
    dargs.Store3(0,uint3((n+63)/64,1,1));
}

// the survivors' count left for the budget (read back), the pools' roles swapped by d3d12 after
[numthreads(1,1,1)]
void csfinal(uint id : SV_DispatchThreadID) {
    args.Store(A_ALIVE,min(args.Load(CountAt(1-PoolIn())),(uint)sim.y));
    BudgetStep();
}

// the blended list sorted farthest first (particle_sorted: drawn over the frame in that order, in place of the order
// independent layer): MiniEngine's bitonic sort. Keys (the distance's bits inverted) and the particles' places in a
// power of two n of at least 1024 (the list's count rounded up, the rest padded with keys sorting last); each 1024
// sorted in groupshared memory first, then merged: a pass over the whole for each step wider than a group, the narrow
// steps of each merge in groupshared memory. Every pass a group per 1024 (its thread groups from the count,
// cssortargs); the steps past n do nothing. sk: x the merge's width, y the step's, z where n is kept
cbuffer SortK : register(b3) { uint4 sk; };
RWStructuredBuffer<uint2> skeys : register(u7);
groupshared uint2 gsort[1024];
uint SortN() { return skeys[sk.z].x; }
void SortStep(inout uint2 a, inout uint2 b, bool up) {
    if ((a.x>b.x)==up) { uint2 t = a; a = b; b = t; }
}
void SortLocal(uint tid, uint base, uint k0, uint k1) {
    for (uint k=k0;k<=k1;k<<=1)
        for (uint j=min(k>>1,512u);j>0;j>>=1) {
            GroupMemoryBarrierWithGroupSync();
            uint lo = ((tid&~(j-1))<<1)|(tid&(j-1));
            uint2 a = gsort[lo], b = gsort[lo+j];
            SortStep(a,b,((base+lo)&k)==0);
            gsort[lo] = a, gsort[lo+j] = b;
        }
    GroupMemoryBarrierWithGroupSync();
}
