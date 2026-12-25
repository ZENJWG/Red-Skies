// the tiles' pyramid: 16 pixels a side, then 64 and 256, one after another in the same buffer
uint2 TilesOf(uint lv) { uint s = 16u<<(2*lv); return (uint2(scr.xy)+s-1)/s; }
uint TilesFrom(uint lv) {
    uint2 a = TilesOf(0), b = TilesOf(1);
    return lv==0 ? 0u : lv==1 ? a.x*a.y : a.x*a.y+b.x*b.y;
}
// each coarser tile the farthest of the finest ones under it: a group a 256 pixel tile, a thread a fine one
groupshared uint g_far[17];
[numthreads(16,16,1)]
void cshzb(uint3 id : SV_DispatchThreadID, uint3 g : SV_GroupID, uint3 l : SV_GroupThreadID, uint i : SV_GroupIndex) {
    if (i<17) g_far[i] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint2 n0 = TilesOf(0), n1 = TilesOf(1);
    [branch] if (all(id.xy<n0)) {
        uint d = asuint(max(tiles[id.y*n0.x+id.x],0.)), was;
        InterlockedMax(g_far[(l.y>>2)*4+(l.x>>2)],d,was);
        InterlockedMax(g_far[16],d,was);
    }
    GroupMemoryBarrierWithGroupSync();
    uint2 m = g.xy*4+l.xy;
    [branch] if (all(l.xy<4) && all(m<n1)) tiles[TilesFrom(1)+m.y*n1.x+m.x] = asfloat(g_far[l.y*4+l.x]);
    [branch] if (i==0) tiles[TilesFrom(2)+g.y*TilesOf(2).x+g.x] = asfloat(g_far[16]);
}
[numthreads(16,16,1)]
void cstiles(uint2 tid : SV_GroupThreadID, uint2 g : SV_GroupID) {
    if (all(tid==0)) gfar = 0;
    GroupMemoryBarrierWithGroupSync();
    float2 px = float2(g*16+tid)+.5;
    // (past the frame's edge: as near as can be, never hiding anything)
    float d = all(px<scr.xy) ? min(SceneDist(px),1e9) : 0;
    InterlockedMax(gfar,asuint(max(d,0)));
    GroupMemoryBarrierWithGroupSync();
    uint tw = ((uint)scr.x+15)/16;
    if (all(tid==0)) tiles[g.y*tw+g.x] = asfloat(gfar);
}

// the vegetation's world field (shaders/vegetation/VegetationField.hlsl: a uint4 a texel), t4 of the simulation
StructuredBuffer<uint4> gfield : register(t4);
// the tall grass at a world point (its finest known level, nearest texel): its ground's height,
// how grassy, its colour (linear-ish, as the grass mask keeps it)
bool GrassAt(float2 xz, out float h, out float cov, out float3 col) {
    h = 0; cov = 0; col = 0;
    if (grassc.w<=0 || any(!isfinite(xz))) return false;
    uint N = (uint)grassc.y, NL = min((uint)grassc.z,16u);
    [loop] for (uint L=0; L<16u; ++L) {
        if (L>=NL) break;
        int2 c = int2(floor(xz/(grassc.x*exp2((float)L))));
        uint sl = (L*N+(uint(c.y)&(N-1)))*N+(uint(c.x)&(N-1));
        uint4 a = gfield[sl];
        int2 q = c>>9;  // which window of the world owns the texel (CellTag)
        if (((a.y>>16)&0x7FFFu)!=((uint(q.x)&127u)|((uint(q.y)&127u)<<7)|(1u<<14))) continue;
        h = asfloat(a.x);
        cov = (a.z>>24)/255.0;
        col = float3(a.z&255u,(a.z>>8)&255u,(a.z>>16)&255u)*(2.0/255.0);
        return true;
    }
    return false;
}
// the args buffer's layout (bytes; d3d12 reads 32 back for the budget)
static const uint A_ADD = 0, A_BLEND = 16, A_ALIVE = 32, A_COUNT = 64, A_MESH = 80, A_RIBBON = 96, A_TFREE = 112,
                  A_VOL = 128;  // the ones the effects volume draws (volume_fx.h; their list the fifth)
uint PoolIn() { return (uint)sim.z; }
uint CountAt(uint pool) { return A_COUNT+pool*4; }

// an impact's response by its surface's material (MiniEngine's ParticleEffectProperties, a table on the GPU): up to
// three kinds, each its share of the particles, their speed, life and size ranges (a skew of 2 most at the low end),
// and how steeply up they are thrown
struct FxPart { uint type; float share, v0, v1, l0, l1, s0, s1, up; };
static const FxPart kImpact[8*3] = {
    // none: dust
    {F_DUST,1,.5,2,1.5,3,.4,.8,.5}, {F_DUST,0,0,0,0,0,0,0,0}, {F_DUST,0,0,0,0,0,0,0,0},
    // metal: bright sparks, a few shards, a wisp of smoke
    {F_SPARK,.72,6,30,.2,.9,.02,.05,.3}, {F_SHARD,.1,3,9,2,4,.05,.13,.5}, {F_SMOKE,.18,.3,1,1,2,.25,.5,.6},
    // wood: splinters, brown dust
    {F_SHARD,.35,3,8,2.5,4.5,.07,.2,.6}, {F_DUST,.5,.5,2,1.5,3,.35,.7,.5}, {F_GRIT,.15,2,6,.8,1.6,.02,.04,.7},
    // stone: chunks, grey dust, grit
    {F_SHARD,.3,3,9,2.5,4.5,.05,.15,.6}, {F_DUST,.5,.5,2,2,3.5,.4,.8,.5}, {F_GRIT,.2,2,7,.8,1.6,.02,.05,.7},
    // sand and dirt: a cloud of dust, grit falling out of it
    {F_DUST,.6,.6,2.5,2,4,.45,.9,.6}, {F_GRIT,.4,2,8,.8,1.8,.02,.05,.8}, {F_DUST,0,0,0,0,0,0,0,0},
    // water: droplets and spray
    {F_WATER,.6,0,0,0,0,0,0,0}, {F_MIST,.4,0,0,0,0,0,0,0}, {F_DUST,0,0,0,0,0,0,0,0},
    // glass: shards, glints
    {F_SHARD,.6,3,10,2,4,.035,.09,.5}, {F_GRIT,.4,2,8,.4,1,.015,.03,.5}, {F_DUST,0,0,0,0,0,0,0,0},
    // grass: dirt, torn vegetation, grit
    {F_DUST,.45,.5,2,1.5,3,.35,.7,.6}, {F_LEAF,.35,2,5,2,4,.05,.1,.9}, {F_GRIT,.2,2,6,.8,1.6,.02,.04,.7}};

