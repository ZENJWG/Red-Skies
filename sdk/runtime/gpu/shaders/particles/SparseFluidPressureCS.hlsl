// the motion made to neither pile up nor leave holes, but where the burning gas swells. Each brick is swept red and
// black in the group's own memory with its neighbours' last values round it; one already settled is left alone, so the
// sweeps go where the flow needs them
float4 FVelAt(uint id, int3 c) {
    uint k = 7;
    [unroll] for (uint a=0;a<3;++a) { if (c[a]<0) k = a*2, c[a] = 7; else if (c[a]>7) k = a*2+1, c[a] = 0; }
    if (k<7) { id = fnear[id*6+k]; if (id==0) return FAir(); id--; }
    return fvn[FAtlasOf(id)+uint3(c)+1];
}
uint FCell(int3 c) { return uint(c.x+8*(c.y+8*c.z)); }
[numthreads(8,8,8)]
void csfdiv(uint3 g : SV_GroupID, uint3 c0 : SV_GroupThreadID) {
    uint d;
    int3 b = FBrickAt(fbricks[g.x],d), c = int3(c0);
    float h = fgrid[d];
    float dv = (FVelAt(g.x,c+int3(1,0,0)).x-FVelAt(g.x,c-int3(1,0,0)).x+FVelAt(g.x,c+int3(0,1,0)).y-FVelAt(g.x,c-int3(0,1,0)).y
               +FVelAt(g.x,c+int3(0,0,1)).z-FVelAt(g.x,c-int3(0,0,1)).z)*.5/h;
    dv -= fburn.w*fsn[FAtlasOf(g.x)+c0+1].w;
    // from the last step's pressure
    float p = 0;
    if (all(b>=floo[d].xyz) && all(b<floo[d].xyz+(int)fSide)) { uint id = ftabo[FTableAt(d,b)]; if (id!=0) p = fpreso[(id-1)*512+FCell(c)].x*.8; }
    fpres[g.x*512+FCell(c)] = float2(p,dv*h*h);
}
groupshared float gp[1000];
groupshared float gd[512];
groupshared uint gworst;
uint GAt(int3 c) { return uint(c.x+1+10*(c.y+1+10*(c.z+1))); }
[numthreads(8,8,8)]
void csfpress(uint3 g : SV_GroupID, uint3 c0 : SV_GroupThreadID, uint i : SV_GroupIndex) {
    int3 c = int3(c0);
    float2 me = fpres[g.x*512+i];
    gp[GAt(c)] = me.x, gd[i] = me.y;
    if (i==0) gworst = 0;
    // the neighbours' cells against this brick's sides (none: open air, no pressure)
    [unroll] for (uint a=0;a<3;++a) {
        if (c[a]==0) { uint id = fnear[g.x*6+a*2]; int3 q = c; q[a] = 7; int3 o = c; o[a] = -1; float o_ = 0; [branch] if (id!=0) o_ = fpres[(id-1)*512+FCell(q)].x; gp[GAt(o)] = o_; }
        if (c[a]==7) { uint id = fnear[g.x*6+a*2+1]; int3 q = c; q[a] = 0; int3 o = c; o[a] = 8; float o_ = 0; [branch] if (id!=0) o_ = fpres[(id-1)*512+FCell(q)].x; gp[GAt(o)] = o_; }
    }
    GroupMemoryBarrierWithGroupSync();
    float n6 = gp[GAt(c+int3(1,0,0))]+gp[GAt(c-int3(1,0,0))]+gp[GAt(c+int3(0,1,0))]+gp[GAt(c-int3(0,1,0))]+gp[GAt(c+int3(0,0,1))]+gp[GAt(c-int3(0,0,1))];
    InterlockedMax(gworst,asuint(abs(n6-gd[i]-6*gp[GAt(c)])));
    GroupMemoryBarrierWithGroupSync();
    if (asfloat(gworst)<fatlas.w) return;
    bool red = ((c.x+c.y+c.z)&1)==0;
    [unroll] for (uint k=0;k<8;++k) {
        if (red==((k&1u)==0)) {
            float m = gp[GAt(c+int3(1,0,0))]+gp[GAt(c-int3(1,0,0))]+gp[GAt(c+int3(0,1,0))]+gp[GAt(c-int3(0,1,0))]+gp[GAt(c+int3(0,0,1))]+gp[GAt(c-int3(0,0,1))];
            gp[GAt(c)] = lerp(gp[GAt(c)],(m-gd[i])/6,1.35);
        }
        GroupMemoryBarrierWithGroupSync();
    }
    float r = gp[GAt(c)];
    fpres[g.x*512+i].x = isfinite(r) ? r : 0;
}
float FPresAt(uint id, int3 c) {
    uint k = 7;
    [unroll] for (uint a=0;a<3;++a) { if (c[a]<0) k = a*2, c[a] = 7; else if (c[a]>7) k = a*2+1, c[a] = 0; }
    if (k<7) { id = fnear[id*6+k]; if (id==0) return 0; id--; }
    return fpres[id*512+FCell(c)].x;
}
[numthreads(8,8,8)]
void csfproject(uint3 g : SV_GroupID, uint3 c0 : SV_GroupThreadID) {
    uint d;
    int3 b = FBrickAt(fbricks[g.x],d), c = int3(c0);
    uint3 at = FAtlasOf(g.x)+c0+1;
    float h = fgrid[d];
    float4 v = fvn[at], s = fsn[at];
    v.xyz -= float3(FPresAt(g.x,c+int3(1,0,0))-FPresAt(g.x,c-int3(1,0,0)),FPresAt(g.x,c+int3(0,1,0))-FPresAt(g.x,c-int3(0,1,0)),
                    FPresAt(g.x,c+int3(0,0,1))-FPresAt(g.x,c-int3(0,0,1)))*.5/h;
    v.xyz = FAgainst((float3(b*8+c)+.5)*h,v.xyz,h);
    float y = (float(b.y*8+c.y)+.5)*h-fair.w;
    if (y<h*1.5) v.y = max(v.y,0);  // (none into the ground)
    if (y<0) v = 0;
    if (any(!isfinite(v))) v = FAir();
    fvn[at] = v;
    // awake while it holds anything seen; which of its sides that is near
    if (max(s.x*.8,max(s.y,s.z))>flow.x) {
        uint a = 1;
        a |= c.x<2 ? 2u : c.x>5 ? 4u : 0u;
        a |= c.y<2 ? 8u : c.y>5 ? 16u : 0u;
        a |= c.z<2 ? 32u : c.z>5 ? 64u : 0u;
        InterlockedOr(fact[g.x],a);
    }
}
// each brick's rim filled with its neighbours' nearest cells
[numthreads(10,10,10)]
void csfborder(uint3 g : SV_GroupID, uint3 c0 : SV_GroupThreadID) {
    if (all(c0>0) && all(c0<9)) return;
    uint d;
    int3 cell = FBrickAt(fbricks[g.x],d)*8+int3(c0)-1;
    int3 b = int3(floor(float3(cell)/8));
    uint3 at = FAtlasOf(g.x)+c0;
    uint id = all(b>=flo[d].xyz) && all(b<flo[d].xyz+(int)fSide) ? ftab[FTableAt(d,b)] : 0;
    float4 s = 0, v = FAir();
    if (id!=0) { uint3 q = FAtlasOf(id-1)+uint3(cell-b*8)+1; s = fsn[q], v = fvn[q]; }
    fsn[at] = s, fvn[at] = v;
}
