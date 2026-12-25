// The patches: nested square rings of them round the camera, each ring's twice the size of the one inside it, and the
// surfaces' slots. Kept when within the distance, in view, not hidden behind the scene (the depth's pyramid) and where
// something grows; the scatter then works on those alone.
RWStructuredBuffer<uint> patchesw : register(u5);
RWStructuredBuffer<uint> counts : register(u8);     // see VegetationBudgetCS
static const uint C_PATCH = 0, C_BLADES = 1, C_LIST = 2, C_STEEP = 12;  // the counters; the lists' ten from C_LIST
float PatchSize(uint k, uint lv) { return kindc[k].x*exp2((float)lv); }
uint TopRing(uint k) { return (uint)(k==0 ? rings.y : rings.z); }
// a box: in view, and nearer than the farthest thing drawn over the whole of where it is
bool BoxSeen(float3 lo, float3 hi) {
    uint out0 = 0, out1 = 0, out2 = 0, out3 = 0, out4 = 0;
    float2 a = 1e9, b = -1e9;
    float zmax = 0;
    bool cut = false;
    [unroll] for (uint c=0; c<8; ++c) {
        float3 p = float3((c&1u)!=0 ? hi.x : lo.x, (c&2u)!=0 ? hi.y : lo.y, (c&4u)!=0 ? hi.z : lo.z);
        float4 h = ToClip(p);
        out0 += h.x<-h.w ? 1u : 0u;
        out1 += h.x>h.w ? 1u : 0u;
        out2 += h.y<-h.w ? 1u : 0u;
        out3 += h.y>h.w ? 1u : 0u;
        out4 += h.w<.01 ? 1u : 0u;
        if (h.w<.05) cut = true;
        else {
            float2 u = h.xy/h.w+jit.xy;
            a = min(a,u);
            b = max(b,u);
            zmax = max(zmax,1-h.z/h.w);  // (reversed: its nearest corner)
        }
    }
    if (out0==8u || out1==8u || out2==8u || out3==8u || out4==8u) return false;
    if (cut) return true;
    float2 p0 = saturate(float2(a.x*.5+.5,.5-b.y*.5))*scr.xy*.5, p1 = saturate(float2(b.x*.5+.5,.5-a.y*.5))*scr.xy*.5;
    float side = max(p1.x-p0.x,p1.y-p0.y);
    uint w, h_, mips;
    hiz.GetDimensions(0,w,h_,mips);
    uint m = (uint)clamp(ceil(log2(max(side,1))),0.,float(mips-1));
    if (exp2((float)m)<side) return true;  // (more than the pyramid's top covers)
    int2 lim = max(int2(w>>m,h_>>m),1)-1;
    int2 t0 = min(int2(p0)>>m,lim), t1 = min(int2(p1)>>m,lim);
    float far_ = min(min(hiz.Load(int3(t0,m)).x,hiz.Load(int3(t1,m)).x),
                     min(hiz.Load(int3(t0.x,t1.y,m)).x,hiz.Load(int3(t1.x,t0.y,m)).x));
    return zmax>=far_*.9995;
}
void KeepPatch(bool keep, uint entry) {
    uint n = WaveActiveCountBits(keep), at = 0;
    if (n==0) return;
    if (WaveIsFirstLane()) InterlockedAdd(counts[C_PATCH],n,at);
    at = WaveReadLaneFirst(at)+WavePrefixCountBits(keep);
    if (keep && at<(uint)caps.y) patchesw[at] = entry;
}
float Tall(uint k) { return k==0 ? kindc[0].y*2.4+.6 : kindc[1].y*.15; }
// patch idx of kind k's ring lv
bool CullPatch(uint idx, uint k, uint lv) {
    uint side = 2*(uint)rings.x;
    int R = (int)rings.x;
    bool keep = false;
    if (kindc[k].w>0 && lv<=TopRing(k) && idx<side*side) {
        float S = PatchSize(k,lv);
        int2 pc = int2(round(eye.xz/(2*S)))*2-R+int2(idx%side,idx/side);
        keep = true;
        if (lv>0) {
            int2 hb = int2(round(eye.xz/S));
            if (all(pc>=hb-R/2) && all(pc<hb+R/2)) keep = false;
        }
        float2 lo = float2(pc)*S, hi = lo+S;
        float dn = length(clamp(eye.xz,lo,hi)-eye.xz);
        if (dn>kindc[k].z) keep = false;
        if (keep) {
            // the field over the patch: a 3 x 3 of points for its cover and the height's range
            float cov = 0, hmin = 1e30, hmax = -1e30;
            uint L0 = min(FieldLevel(dn,3),(uint)max(0.,floor(log2(max(S*.5/fieldc.x,1)))));
            [loop] for (uint q=0; q<9; ++q) {
                Ground g;
                if (!FieldFrom(lo+float2(q%3u,q/3u)*.5*S,L0,g)) continue;
                cov = max(cov,k==0 ? g.cov.x : g.cov.y);
                hmin = min(hmin,g.h);
                hmax = max(hmax,g.h);
            }
            // the box: the patch over that range, the tallest blade (leaning) above it, sloping ground between the
            // points below it
            float t = Tall(k);
            keep = cov>=.02 && BoxSeen(float3(lo.x-t*.5,hmin-.35*S-.5,lo.y-t*.5),float3(hi.x+t*.5,hmax+.35*S+t+.5,hi.y+t*.5));
        }
    }
    return keep;
}
// a patch a thread: karg the ring. An entry: the patch's place in its ring's square (15 bits), the ring (4), the kind
uint PatchEntry(uint idx, uint k, uint lv) { return idx|(lv<<15)|(k<<19); }
[numthreads(64,1,1)]
void cscull(uint idx : SV_DispatchThreadID) { KeepPatch(CullPatch(idx,kind,karg),PatchEntry(idx,kind,karg)); }
// a surface's slot a thread: kept when its level shows at its distance too. An entry: the slot (18 bits), bit 31
bool CullSurface(uint id) {
    bool keep = false;
    if (id<kSurfSlots) {
        uint4 a = surf[id*2], b = surf[id*2+1];
        uint k = (b.w>>28)&1u;
        if (a.x!=0 && kindc[k].w>0) {
            uint L = (b.w>>24)&15u;
            float3 P = asfloat(a.yzw), n = OctUnpack(b.y>>16);
            float cs = SurfCell(k,L), cov = k==0 ? (b.x>>24)/255.0 : (b.y&63u)/63.0;
            int3 c = int3(floor(P/cs));
            float d = length((float3(c)+.5)*cs-eye.xyz);
            float dn = max(d-cs*.87,1e-3), dfar = d+cs*.87, d0 = SurfD0(k);
            float xs = log2(dn/d0)-float(L), xe = log2(dfar/d0)-float(L);
            keep = cov>=.02 && dn<=kindc[k].z && FieldShare(n.y)<.999 && xs<1 && (L==0 || xe>-.3);
            if (keep) {
                float t = Tall(k)*.7;
                keep = BoxSeen(float3(c)*cs-t-.3,float3(c+1)*cs+t+.3);
            }
        }
    }
    // (for the log: the slots held, and kept)
    uint held = WaveActiveCountBits(id<kSurfSlots && surf[id*2].x!=0), kept = WaveActiveCountBits(keep);
    if (WaveIsFirstLane() && held>0) { InterlockedAdd(counts[C_STEEP],held); InterlockedAdd(counts[C_STEEP+1],kept); }
    return keep;
}
[numthreads(64,1,1)]
void cscullsurf(uint id : SV_DispatchThreadID) { KeepPatch(CullSurface(id),id|(1u<<31)); }
