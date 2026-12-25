// this step's bricks: those of the last that hold anything still, the neighbours it is about to flow into, and those
// the sources reach. The rest are gone: the smoke asleep costs nothing, and nothing has to be freed
[numthreads(256,1,1)]
void csfclear(uint id : SV_DispatchThreadID) {
    ftab[id] = 0;
    if (id==0) fargs.Store4(0,uint4(0,0,1,1)), fargs.Store4(16,0);
}
void FMark(uint d, int3 b) { if (all(b>=flo[d].xyz) && all(b<flo[d].xyz+(int)fSide)) ftab[FTableAt(d,b)] = 1; }
[numthreads(64,1,1)]
void csfkeep(uint id : SV_DispatchThreadID) {
    if (id>=fargso.Load(F_BRICKS)) return;
    uint a = facto[id];
    if (a==0) return;
    uint2 k = fbrickso[id];
    uint d = k.y>>18;
    int3 b = floo[d].xyz+int3(k.y&63u,(k.y>>6)&63u,(k.y>>12)&63u);
    int3 o;
    [loop] for (o.z=-1;o.z<=1;++o.z) [loop] for (o.y=-1;o.y<=1;++o.y) [loop] for (o.x=-1;o.x<=1;++o.x) {
        uint need = 1;
        if (o.x!=0) need |= o.x<0 ? 2u : 4u;
        if (o.y!=0) need |= o.y<0 ? 8u : 16u;
        if (o.z!=0) need |= o.z<0 ? 32u : 64u;
        if ((a&need)==need) FMark(d,b+o);
    }
}
[numthreads(1,1,1)]
void csfsource(uint id : SV_DispatchThreadID) {
    if (id>=(uint)fset.w) return;
    FSrc s = fsrc[id];
    if (s.push>0) return;  // (it moves the smoke that is there)
    float w = fgrid[s.domain]*8;
    int3 lo = int3(floor((s.pos-s.r*1.3)/w)), hi = min(int3(floor((s.pos+s.r*1.3)/w)),lo+12), c;
    [loop] for (c.z=lo.z;c.z<=hi.z;++c.z) [loop] for (c.y=lo.y;c.y<=hi.y;++c.y) [loop] for (c.x=lo.x;c.x<=hi.x;++c.x)
        if (float(c.y+1)*w>fair.w) FMark(s.domain,c);
}
[numthreads(256,1,1)]
void csfalloc(uint id : SV_DispatchThreadID) {
    if (ftab[id]==0) return;
    uint n;
    fargs.InterlockedAdd(F_BRICKS,1,n);
    if (n>=(uint)fset.z) { ftab[id] = 0; return; }
    uint d = id/fTable, r = id%fTable;
    int3 o = (int3(r%fSide,(r/fSide)%fSide,r/(fSide*fSide))-flo[d].xyz)&int(fSide-1);
    fbricks[n] = uint2(id,uint(o.x)|uint(o.y)<<6|uint(o.z)<<12|d<<18);
    fact[n] = 0;
    ftab[id] = n+1;
}
[numthreads(1,1,1)]
void csfargs(uint id : SV_DispatchThreadID) {
    uint n = fargs.Load(F_BRICKS);
    fargs.Store(F_WANTED,n);
    n = min(n,(uint)fset.z);
    fargs.Store(F_BRICKS,n);
    fargs.Store3(F_DBRICKS,uint3(n,1,1));
}
[numthreads(64,1,1)]
void csfnear(uint3 g : SV_GroupID, uint t : SV_GroupThreadID) {
    if (t>=6) return;
    uint d;
    int3 b = FBrickAt(fbricks[g.x],d), o = 0;
    o[t>>1] = (t&1u)!=0 ? 1 : -1;
    b += o;
    fnear[g.x*6+t] = all(b>=flo[d].xyz) && all(b<flo[d].xyz+(int)fSide) ? ftab[FTableAt(d,b)] : 0;
}
