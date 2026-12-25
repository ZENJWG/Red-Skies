// what of the volume is in use this frame: each particle written down as a blob, the bricks it reaches marked, each
// marked brick given a place in the atlas and the list of the blobs that reach it
RWStructuredBuffer<uint> vtable : register(u0);
RWByteAddressBuffer vargs : register(u1);   // V_ below
RWStructuredBuffer<uint2> vbricks : register(u2);
RWStructuredBuffer<uint2> vnodes : register(u3);
RWStructuredBuffer<uint> vheads : register(u4);
RWStructuredBuffer<Blob> vblobs : register(u5);
RWStructuredBuffer<uint> vtiles : register(u6);
StructuredBuffer<PK> vparts : register(t20);
StructuredBuffer<uint> vlist : register(t21);
ByteAddressBuffer vcount : register(t22);   // the particles' counts (A_VOL)
StructuredBuffer<Blob> vextra : register(t23);  // the CPU's own blobs: ribbons' lengths, fluid boxes
static const uint V_BLOBS = 0, V_NODES = 4, V_BRICKS = 8, V_LEVELS = 12, V_DBLOBS = 16, V_DBRICKS = 28, V_WANTED = 40, V_PARTS = 44;
StructuredBuffer<uint2> vfbricks : register(t37);  // the fluid's bricks and their count: each a blob of its own
ByteAddressBuffer vfargs : register(t38);

[numthreads(256,1,1)]
void csvclear(uint id : SV_DispatchThreadID) {
    if (id<kLevels*kTable) vtable[id] = 0;
    if (id<(uint)vmisc.w*(uint)ceil(vres.y/8)*kTileWords) vtiles[id] = id%kTileWords!=0 ? 0u : 0x7f7fffffu;
    if (id==0) {
        uint np = min(vcount.Load(128),vin.y)+asuint(vlook.w), n = np+(vsite[0].w>.5 ? vfargs.Load(0) : 0);
        n = min(n,(uint)vgrid.w);
        vargs.Store4(0,uint4(n,0,0,0));
        vargs.Store3(V_DBLOBS,uint3((n+63)/64,1,1));
        vargs.Store3(V_DBRICKS,uint3(0,1,1));
        vargs.Store2(V_WANTED,uint2(0,np));
    }
}
// the level whose cells suit a blob of radius r at dist: some cells across it, none finer than the march can show
uint LevelOf(float3 pos, float r, float reach) {
    float dist = length(pos-eye.xyz);
    float cell = max(r/vset.y,dist*camu.w*2*scr.y*vres.w*1.2);
    uint l = (uint)clamp(ceil(log2(max(cell/vgrid.x,1e-3))-.25),0.,float(kLevels-1));
    // (wholly inside its level's window)
    [loop] for (;l<kLevels-1;++l) if (max(max(abs(pos.x-eye.x),abs(pos.y-eye.y)),abs(pos.z-eye.z))+reach<BrickOf(l)*(kSide/2-1)) break;
    return l;
}
Blob BlobOf(uint i) {
    Blob b = (Blob)0;
    uint extra = asuint(vlook.w);
    if (i<extra) return vextra[i];
    uint np = vargs.Load(V_PARTS);
    if (i>=np) {
        // a brick of the fluid: a box, its smoke looked up by the bricks it reaches (csvinject)
        uint k = vfbricks[i-np].y, d = k>>18;
        float h = vsite[0][d];
        b.kind = VK_SITE;
        b.alb = h*4.5;
        b.pos = (vsite[1+d].xyz+float3(k&63u,(k>>6)&63u,(k>>12)&63u)+.5)*h*8;
        b.r = h*vset.y, b.reach = h*7, b.ext = 1, b.seed = d;
        b.cool = LevelOf(b.pos,b.r,b.reach);
        return b;
    }
    P p = Unpack(vparts[vlist[vin.x+i-extra]]);
    uint t = p.fam&0xFFu, fl = p.fam>>8;
    bool game = (p.fam&P_GAME)!=0, hot = (fl&3u)!=0, trail = (fl&4u)!=0;
    float life = saturate(p.age/max(p.life,1e-3));
    b.pos = p.pos, b.r = max(SizeNow(p.size,p.fam,life,p.grow),.05), b.seed = p.seed, b.life = life;
    b.pad.x = p.age;
    // (the camera may fly through it: a true volume needs no fading out as it does)
    float3 col = game ? UnpackTint(p.pad) : .5;
    if (t==F_FLAME) {
        b.kind = VK_FIRE;
        b.cool = smoothstep(.3,1.,life);
        float fade = smoothstep(0,.06,life)*(1-smoothstep(.7,1,life));
        b.ext = (4+3*b.cool)*2.5*fade/b.r;
        b.bias = game ? clamp((dot(col,float3(.3,.59,.11))-.45)*.8,-.15,.15) : 0;
        b.alb = .01;
        uint shp = game ? MaterialOf(p.fam) : 0;
        b.kind |= shp<<4;  // (its shape: SH_FLASH, SH_TONGUES)
        b.reach = b.r*1.3;
    } else {
        float fade = smoothstep(0,.025,life)*(1-smoothstep(.45,1,life))*lerp(1,.5,life);
        // smoke of a fire or a blast rolls out of the flames as they burn out
        if (hot && t==F_SMOKE && !trail) fade *= smoothstep(.12,.4,life);
        float ba = trail ? .26 : t==F_DUST ? (game ? .12 : .4) : t==F_WATER ? .55 : t==F_MIST ? .22 : .3;
        float firm = t==F_SMOKE || t==F_DUST ? .25 : 0;
        b.kind = VK_SMOKE;
        b.bias = firm;
        b.ext = 3*saturate(ba*2.6*fade)*(1+.6*firm)/b.r;
        b.alb = trail ? lerp(float3(.36,.36,.38),float3(.52,.52,.54),life)
              : game && (t==F_SMOKE || t==F_DUST) ? pow(max(col,.02),2.2)*1.15
              : t==F_DUST ? MaterialTint(game ? 0u : MaterialOf(p.fam)) : t==F_MIST ? float3(.84,.93,.95)
              : t==F_WATER ? float3(.8,.9,.93)
              : hot ? lerp(float3(.06,.05,.045),float3(.22,.21,.2),smoothstep(.1,.85,life)) : .5;
        b.reach = b.r*kReach;
    }
    return b;
}
void BrickRange(Blob b, uint level, out int3 lo, out int3 hi) {
    float w = BrickOf(level);
    float3 e = b.kind==VK_SITE ? b.alb : b.kind==VK_CAPSULE ? abs(float3(b.cool,b.bias,b.pad.x))+b.r*1.45 : b.reach;
    lo = max(int3(floor((b.pos-e)/w)),vlo[level].xyz);
    hi = min(int3(floor((b.pos+e)/w)),vlo[level].xyz+(int)kSide-1);
}
bool Reaches(Blob b, float w, int3 c) {
    if (b.kind==VK_SITE) return all(float3(c)*w<=b.pos+b.alb) && all(float3(c+1)*w>=b.pos-b.alb);
    if (b.kind==VK_CAPSULE) {
        // (the brick as its sphere against the trail's line)
        float3 ax = float3(b.cool,b.bias,b.pad.x), m = (float3(c)+.5)*w-b.pos;
        float L = max(length(ax),1e-4), t = clamp(dot(m,ax)/(L*L),-1-b.r*.6/L,1+b.r*.6/L), r = b.r*1.35+w*.8661;
        m -= ax*t;
        return dot(m,m)<r*r;
    }
    float3 lo = float3(c)*w, d = b.pos-clamp(b.pos,lo,lo+w);
    return dot(d,d)<b.reach*b.reach;
}
[numthreads(64,1,1)]
void csvblobs(uint id : SV_DispatchThreadID) {
    if (id>=vargs.Load(V_BLOBS)) return;
    Blob b = BlobOf(id);
    if (!(b.ext>1e-5)) b.ext = 0;
    // (a trail is long: fewer cells across it than a puff)
    uint l = b.kind==VK_SITE ? (uint)b.cool : LevelOf(b.pos,b.kind==VK_CAPSULE ? b.r*1.5 : b.r,b.reach);
    b.kind |= l<<8;
    vblobs[id] = b;
    if (b.ext<=0) return;
    b.kind &= 255u;
    int3 lo, hi;
    BrickRange(b,l,lo,hi);
    float w = BrickOf(l);
    uint was;
    vargs.InterlockedOr(V_LEVELS,1u<<l,was);
    int3 c;
    [loop] for (c.z=lo.z;c.z<=hi.z;++c.z) [loop] for (c.y=lo.y;c.y<=hi.y;++c.y) [loop] for (c.x=lo.x;c.x<=hi.x;++c.x)
        if (Reaches(b,w,c)) vtable[TableAt(l,c)] = 1u;
}
[numthreads(256,1,1)]
void csvalloc(uint id : SV_DispatchThreadID) {
    if (id>=kLevels*kTable || vtable[id]==0) return;
    uint n;
    vargs.InterlockedAdd(V_BRICKS,1,n);
    if (n>=(uint)vgrid.y) { vtable[id] = 0; return; }
    uint l = id/kTable, r = id%kTable;
    int3 w = int3(r%kSide,(r/kSide)%kSide,r/(kSide*kSide));
    int3 o = (w-vlo[l].xyz)&int(kSide-1);  // its place in the window
    vbricks[n] = uint2(id,l | uint(o.x)<<4 | uint(o.y)<<10 | uint(o.z)<<16);
    vheads[n] = ~0u;
    vtable[id] = n+1;
}
[numthreads(1,1,1)]
void csvargs(uint id : SV_DispatchThreadID) {
    uint n = vargs.Load(V_BRICKS);
    vargs.Store(V_WANTED,n);
    n = min(n,(uint)vgrid.y);
    vargs.Store(V_BRICKS,n);
    vargs.Store3(V_DBRICKS,uint3(n,1,1));
}
[numthreads(64,1,1)]
void csvlink(uint id : SV_DispatchThreadID) {
    if (id>=vargs.Load(V_BLOBS)) return;
    Blob b = vblobs[id];
    uint l = b.kind>>8;
    b.kind &= 255u;
    if (b.ext<=0) return;
    int3 lo, hi;
    BrickRange(b,l,lo,hi);
    float w = BrickOf(l);
    int3 c;
    [loop] for (c.z=lo.z;c.z<=hi.z;++c.z) [loop] for (c.y=lo.y;c.y<=hi.y;++c.y) [loop] for (c.x=lo.x;c.x<=hi.x;++c.x) {
        if (!Reaches(b,w,c)) continue;
        uint k = vtable[TableAt(l,c)];
        if (k==0) continue;
        uint n, was;
        vargs.InterlockedAdd(V_NODES,1,n);
        if (n>=(uint)vgrid.z) return;
        InterlockedExchange(vheads[k-1],n,was);
        vnodes[n] = uint2(id,was);
    }
}
float3 BrickLow(uint2 b, out uint level) {
    level = b.y&15u;
    int3 o = int3((b.y>>4)&63u,(b.y>>10)&63u,(b.y>>16)&63u);
    return float3(vlo[level].xyz+o)*BrickOf(level);
}
