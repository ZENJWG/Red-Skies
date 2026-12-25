// The field's passes. What the frame shows of the ground goes into it, a quarter of the pixels a frame (each of a 2x2 in
// turn): csfield twice, kind 0 finding each texel's pixel nearest its centre, kind 1 that pixel writing it. The keys in
// best carry the frame, newer below older, so nothing is cleared between frames.
RWStructuredBuffer<uint4> fieldw : register(u0);
RWStructuredBuffer<uint> best : register(u1);
RWStructuredBuffer<uint4> surfw : register(u2);
RWStructuredBuffer<uint> stag : register(u3);
RWStructuredBuffer<uint> sbest : register(u4);
Texture2D<float> capheight : register(t17);     // the terrain drawn from above (VegetationCaptureVS): its depth,
Texture2D<float4> capnormal : register(t18);    // its normal,
Texture2D<uint2> capcover : register(t19);      // its mask

uint FrameKey() { return (0xFFFu-((uint)surfc.x&0xFFFu))<<20; }

[numthreads(64,1,1)]
void csclear(uint id : SV_DispatchThreadID) {
    uint n = (uint)fieldc.y*(uint)fieldc.y*(uint)fieldc.z;
    if (id<n) {
        best[id] = 0xFFFFFFFFu;
        if (kind!=0) fieldw[id] = 0;
    }
    if (id<kSurfSlots) {
        sbest[id] = 0xFFFFFFFFu;
        if (kind!=0) stag[id] = 0, surfw[id*2] = 0;
    }
}

// a pixel of ground: its place, if the mask was written by what the frame still shows there (a plane drawn over the
// ground has another depth)
bool MaskPoint(int2 px, out float3 P, out uint2 m) {
    px = clamp(px,int2(0,0),int2(scr.xy)-1);
    m = mask.Load(int3(px,0));
    float d = sdepth.Load(int3(px,0));
    P = 0;
    if (!(d>0) || d>=1) return false;
    if (abs(int(f32tof16(d))-int(m.y&0xFFFFu))>2) return false;
    P = Unproject(float2(px)+.5,d);
    return all(isfinite(P));  // (a broken point taken nowhere: it fed the passes' loops)
}

// the surface's normal at a pixel: two pixels out each way on the same surface (one sided at an edge); 0 where it
// cannot tell. Either way round
float3 MaskNormal(int2 px, float3 P, float dist) {
    float lim = dist*.03+.3;
    float3 Pa, Pb;
    uint2 t;
    bool xr = MaskPoint(px+int2(2,0),Pa,t) && abs(length(Pa-eye.xyz)-dist)<lim;
    bool xl = MaskPoint(px-int2(2,0),Pb,t) && abs(length(Pb-eye.xyz)-dist)<lim;
    float3 a = xr && xl ? Pa-Pb : xr ? Pa-P : xl ? P-Pb : 0;
    bool yd = MaskPoint(px+int2(0,2),Pa,t) && abs(length(Pa-eye.xyz)-dist)<lim;
    bool yu = MaskPoint(px-int2(0,2),Pb,t) && abs(length(Pb-eye.xyz)-dist)<lim;
    float3 b = yd && yu ? Pa-Pb : yd ? Pa-P : yu ? P-Pb : 0;
    float3 c = cross(b,a);
    float len = length(c);
    return len>1e-8 ? c/len : 0;
}
// a kept value (levels of 1/n) eased toward a new sight of it: left alone while they agree within a few levels, as each
// frame's own pixels never quite do (the blades' colours shimmered), else by at least one level, so it gets there
float4 Ease(float4 was, float4 now, float al, float n) {
    float4 d = now-was;
    return abs(d)<=max(4/n,.04) ? was : was+sign(d)*max(abs(d)*al,1/n);
}
uint PackColour(float3 col, float grass) {
    uint3 c = uint3(saturate(col)*255+.5);
    return c.r|(c.g<<8)|(c.b<<16)|(uint(saturate(grass)*255+.5)<<24);
}
float3 HalfColour(uint v) { return float3(v&255u,(v>>8)&255u,(v>>16)&255u)/255.0; }

// which of the pixels of a sparse grid of them this frame reads
uint2 Skip() { return Pcg4(uint4((uint)surfc.x>>2,11u,12u,13u)).xy>>16; }

[numthreads(8,8,1)]
void csfield(uint3 id : SV_DispatchThreadID) {
    uint quad = (uint)surfc.z;
    int2 px = int2(id.xy*2+uint2(quad&1u,quad>>1));
    if (any(px>=int2(scr.xy))) return;
    float3 P;
    uint2 m;
    if (!MaskPoint(px,P,m) || P.y<-1) return;  // under the sea: the game's mirrored ground
    float dist = length(P-eye.xyz);
    float foot = max(dist*wind2.y*2,1e-5);
    if (!isfinite(dist) || !isfinite(foot)) return;
    // the ground's normal (up where it cannot tell). A wall, a cliff or an overhang is the surfaces' (cssurf), not a
    // height of the ground: left out, so the ground's heights by a wall stay the ground's
    float3 n = float3(0,1,0);
    float3 nc = MaskNormal(px,P,dist);
    if (dot(nc,nc)>.5) n = nc.y<0 ? -nc : nc;
    if (n.y<.55) return;
    uint N = (uint)fieldc.y, NL = min((uint)fieldc.z,16u), fk = FrameKey();
    float lie = max(abs(dot(n,eye.xyz-P))/dist,.02);
    uint2 skip = Skip();
    [loop] for (uint L=0; L<16u; ++L) {
        if (L>=NL) break;
        float tx = fieldc.x*exp2((float)L);
        // a level coarser than 64 pixels here is left to the finer ones (it would take thousands of pixels a texel);
        // one finer than half a pixel to the coarser
        if (L>0 && tx>64*foot) break;
        if (tx<.5*foot && L+1<NL) continue;
        // only some pixels where a texel covers many: a few candidates a texel, not thousands on one atomic. (Fewer left
        // out the flatter it is seen, and others each frame: a still camera sees every texel in time)
        int k = clamp((int)floor(log2(tx*lie/(2*foot))),0,5);
        if ((((id.x+skip.x)|(id.y+skip.y))&((1u<<k)-1u))!=0) continue;
        int2 c = int2(floor(P.xz/tx));
        // inside the level's window around the camera only: past it the slot belongs to a nearer cell
        int2 cc = int2(floor(eye.xz/tx));
        if (any(abs(c-cc)>=int(N/2)-1)) continue;
        float2 ctr = (float2(c)+.5)*tx;
        uint key = fk|min(uint(length(P.xz-ctr)/tx*1048575.0),0xFFFFFu);
        uint bi = FieldSlot(L,c);
        if (kind==0) {
            InterlockedMin(best[bi],key);
            continue;
        }
        if (best[bi]!=key) continue;
        uint4 a = fieldw[bi];
        float hc = P.y-(n.x*(ctr.x-P.x)+n.z*(ctr.y-P.z))/max(n.y,.25);
        hc = clamp(hc,P.y-2*tx,P.y+2*tx);
        float3 col = HalfColour(m.x);
        float gr = (m.x>>24)/255.0, mo = ((m.y>>16)&63u)/63.0, wet = ((m.y>>22)&63u)/63.0;
        uint cls = m.y>>28;
        float nd = dist;
        uint own = 0;
        if (CellIs(a,c)) {
            // eased toward each sight of it, faster from nearer: the ground under a blade never jumps
            float od = f16tof32(a.y);
            float al = dist<od*.8 ? .5 : dist<od*.97 ? .12 : .04;
            float oh = asfloat(a.x);
            // the terrain's own height stands while what is seen agrees with it (another model of it may be drawn now)
            bool agrees = (a.y>>31)!=0 && abs(oh-hc)<.3+tx*.35+foot*3;
            own = agrees ? 1u : 0u;
            hc = agrees ? oh : (a.y>>31)!=0 ? hc : lerp(oh,hc,al);
            // (a height from the triangles came with a guess at its light: the first sight takes its place)
            if (od<6e4) {
                nd = lerp(od,dist,al);
                float4 e = Ease(float4(HalfColour(a.z),(a.z>>24)/255.0),float4(col,gr),al,255);
                col = e.rgb, gr = e.a;
                e = Ease(float4((a.w&63u)/63.0,((a.w>>6)&63u)/63.0,0,0),float4(mo,wet,0,0),al,63);
                mo = e.x, wet = e.y;
            }
            float3 on = OctUnpack(a.w>>16);
            n = own || dot(on,n)>.985 ? on : normalize(lerp(on,n,max(al,.1))+1e-5);
        }
        fieldw[bi] = uint4(asuint(hc),f32tof16(min(nd,5e4))|(CellTag(c)<<16)|(own<<31),PackColour(col,gr),
                           PackCover(mo,wet,cls,n));
    }
}

// the terrain's own triangles, drawn from above into a window of one level (VegetationCaptureVS): the ground's height
// and slope there before it is ever seen, exact under each texel's centre. Its colour is a guess until the frame shows
// it (its distance says so). karg: the level; karg2, karg3 its window's corner, in texels
[numthreads(8,8,1)]
void cscapture(uint3 id : SV_DispatchThreadID) {
    uint N = (uint)fieldc.y;
    if (any(id.xy>=N)) return;
    float z = capheight.Load(int3(id.xy,0));
    if (!(z>0)) return;
    float4 nm = capnormal.Load(int3(id.xy,0));
    float3 n = normalize(nm.xyz*2-1);
    if (n.y<.55) return;
    float h = z*8192-4096;
    int2 c = int2(asint(karg2),asint(karg3))+int2(id.xy);
    float tx = fieldc.x*exp2((float)karg);
    uint bi = FieldSlot(karg,c);
    uint4 a = fieldw[bi];
    if (CellIs(a,c) && f16tof32(a.y)<6e4) {
        // seen already: its height alone, where the two agree
        if (abs(asfloat(a.x)-h)>.5+tx*.6) return;
        fieldw[bi] = uint4(asuint(h),a.y|(1u<<31),a.z,(a.w&0xFFFFu)|(OctPack(n)<<16));
        return;
    }
    uint2 m = capcover.Load(int3(id.xy,0));
    fieldw[bi] = uint4(asuint(h),f32tof16(65000.)|(CellTag(c)<<16)|(1u<<31),m.x,
                       PackCover(((m.y>>16)&63u)/63.0,((m.y>>22)&63u)/63.0,m.y>>28,n));
}

// after the writes, an eighth of the texels a frame checked against it: where the scene is seen well past the ground the
// field holds there (the sea, the sky or a valley behind it), that ground was taken from a wrong sight of it (a camera
// cut, a moving view) and the texel is emptied, so no grass floats in the air. Ground hidden behind something nearer stays
[numthreads(64,1,1)]
void csvalid(uint gid : SV_DispatchThreadID) {
    uint N = (uint)fieldc.y, NL = (uint)fieldc.z, id = gid*8+((uint)surfc.x&7u);
    if (id>=N*N*NL) return;
    uint4 a = fieldw[id];
    if (((a.y>>30)&1u)==0) return;
    uint L = id/(N*N);
    float tx = fieldc.x*exp2((float)L);
    // the slot's cell: the one of its window nearest the camera (a cell outside it is another's by now)
    int2 s = int2(id%N,(id/N)%N), cc = int2(floor(eye.xz/tx));
    int2 c = cc+(((s-cc)+int(N/2))&int(N-1))-int(N/2);
    if (!CellIs(a,c)) return;
    float3 P = float3((float(c.x)+.5)*tx,asfloat(a.x),(float(c.y)+.5)*tx);
    float4 h = ToClip(P);
    if (h.w<.5) return;
    float2 ndc = h.xy/h.w+jit.xy;
    if (any(abs(ndc)>.98)) return;
    int2 px = int2(float2(ndc.x*.5+.5,.5-ndc.y*.5)*scr.xy);
    // the nearest scene depth (reversed: the largest) round it, so a ridge's edge against the sky keeps its grass
    int2 lim = int2(scr.xy)-1;
    float d = 0;
    [unroll] for (int k=0; k<9; ++k)
        d = max(d,sdepth.Load(int3(clamp(px+int2(k%3-1,k/3-1)*3,0,lim),0)));
    float dp = length(P-eye.xyz);
    float ds = d>0 ? length(Unproject(float2(px)+.5,d)-eye.xyz) : 1e9;
    if (ds>dp+3*tx+.5+dp*.02) fieldw[id] = 0;
}

// The surfaces (walls, cliffs, overhangs: what no height of the ground can hold): a slot is (tag (0 empty), point) then
// (colour, grass; moss 6, wet 6, class 4, normal 16; the distance it was seen from; the frame it was last seen (24),
// level 4, kind). stag the slots' tags (claimed atomically), sbest the nearest pixel's key.
// A pixel of the mask on steep ground: its point, cover, normal (the side seen) and colour, false where it holds none
bool SurfPixel(int2 px, out float3 P, out uint2 m, out float gr, out float mo, out float dist, out float foot, out float3 n) {
    gr = 0, mo = 0, dist = 0, foot = 0, n = 0;
    if (!MaskPoint(px,P,m) || P.y<-1) return false;
    gr = (m.x>>24)/255.0, mo = ((m.y>>16)&63u)/63.0;
    if (max(gr*kindc[0].w,mo*kindc[1].w)<.02) return false;
    dist = length(P-eye.xyz);
    foot = max(dist*wind2.y*2,1e-5);
    if (!isfinite(dist) || !isfinite(foot)) return false;
    n = MaskNormal(px,P,dist);
    if (dot(n,n)<.5 || any(!isfinite(n))) return false;
    if (dot(n,eye.xyz-P)<0) n = -n;  // the side seen
    return FieldShare(n.y)<.999;
}

// a kind's levels at a distance: the level here and the next as it fades in (two at most)
uint SurfLevels(uint k, float dist, out uint L0) {
    float x = log2(max(dist,1e-3)/max(SurfD0(k),1e-6));
    L0 = 0;
    if (!isfinite(x)) return 0;
    x = clamp(x,0.,float(kSurfLevels-1));
    L0 = min((uint)x,kSurfLevels-1);
    return frac(x)>=.7 && L0+1<kSurfLevels ? 2u : 1u;
}

// a pixel's place in its frame's quarter in 23 bits
uint PixKey(uint2 id) { return id.y*(((uint)scr.x+1)/2)+id.x; }
uint2 PixOf(uint key) { uint W = ((uint)scr.x+1)/2; return uint2(key%W,key/W); }

// the mask's pixels on steep ground, walls, cliffs and overhangs into their cells: each claims its cell's slot and
// keeps the pixel nearest the cell's centre (the key: that distance's top 9 bits over the pixel's index), which cssurfw
// then writes from. (One pass a pixel, never writing the slot from it: that hung the GPU here until Windows removed it)
[numthreads(8,8,1)]
void cssurf(uint3 id : SV_DispatchThreadID) {
    uint quad = (uint)surfc.z;
    int2 px = int2(id.xy*2+uint2(quad&1u,quad>>1));
    if (any(px>=int2(scr.xy))) return;
    float3 P, n;
    float gr, mo, dist, foot;
    uint2 m;
    if (!SurfPixel(px,P,m,gr,mo,dist,foot,n)) return;
    uint2 skip = Skip();
    [unroll] for (uint k=0; k<2; ++k) {
        float cv = k==0 ? gr : mo;
        if (kindc[k].w<=0 || cv<.02 || dist>kindc[k].z*1.05) continue;
        uint L0;
        uint nl = SurfLevels(k,dist,L0);
        [unroll] for (uint li=0; li<2u; ++li) {
            if (li>=nl) break;
            uint L = L0+li;
            float cs = SurfCell(k,L);
            // a few pixels a cell, not hundreds on one atomic
            int sk = clamp((int)floor(log2(cs*max(dot(n,eye.xyz-P)/dist,.02)/(4*foot))),0,4);
            if ((((id.x+skip.x)|(id.y+skip.y))&((1u<<sk)-1u))!=0) continue;
            int3 c = int3(floor(P/cs));
            uint4 h = SurfHash(c,L,k);
            uint tag = h.x|1u, base = (h.y&(kSurfBuckets-1u))*kSurfWays, slot = 0xFFFFFFFFu;
            [unroll] for (uint w=0; w<kSurfWays; ++w) {
                if (slot==0xFFFFFFFFu) {
                    uint o;
                    InterlockedCompareExchange(stag[base+w],0u,tag,o);
                    if (o==0u || o==tag) slot = base+w;
                }
            }
            if (slot==0xFFFFFFFFu) continue;
            float rel = saturate(length(P-(float3(c)+.5)*cs)/(cs*.8661));
            InterlockedMin(sbest[slot],(min(uint(rel*511+.5),511u)<<23)|(PixKey(id.xy)&0x7FFFFFu));
        }
    }
}

// each claimed slot written from its pixel, eased toward each new sight as the field is; a slot claimed and never
// written, or not seen for 30 s, is emptied, and one far off its level's distance, past the farthest, or seen through in
// the frame (the surface is not there) too
[numthreads(64,1,1)]
void cssurfw(uint id : SV_DispatchThreadID) {
    if (id>=kSurfSlots) return;
    uint tag = stag[id];
    if (tag==0) return;
    uint key = sbest[id], now = (uint)surfc.x&0xFFFFFFu;
    uint4 a = surfw[id*2], b = surfw[id*2+1];
    if (key!=0xFFFFFFFFu) {
        sbest[id] = 0xFFFFFFFFu;  // (ready for the next frame's)
        int2 px = int2(PixOf(key&0x7FFFFFu)*2+uint2((uint)surfc.z&1u,(uint)surfc.z>>1));
        float3 P, n;
        float gr, mo, dist, foot;
        uint2 m;
        if (all(px<int2(scr.xy)) && SurfPixel(px,P,m,gr,mo,dist,foot,n)) {
            // which of the pixel's kinds and levels this slot is
            uint fk = 2, fl = 0;
            [unroll] for (uint kk=0; kk<2; ++kk) {
                float cv = kk==0 ? gr : mo;
                if (kindc[kk].w<=0 || cv<.02 || dist>kindc[kk].z*1.05) continue;
                uint L0;
                uint nl = SurfLevels(kk,dist,L0);
                [unroll] for (uint li=0; li<2u; ++li) {
                    if (li>=nl) break;
                    uint lv = L0+li;
                    uint4 h = SurfHash(int3(floor(P/SurfCell(kk,lv))),lv,kk);
                    uint base = (h.y&(kSurfBuckets-1u))*kSurfWays;
                    if ((h.x|1u)==tag && id>=base && id<base+kSurfWays) fk = kk, fl = lv;
                }
            }
            if (fk<=1) {
                float3 q = P, nn = n, cl = HalfColour(m.x);
                float wet = ((m.y>>22)&63u)/63.0, nd = dist;
                if (a.x==tag) {
                    float od = asfloat(b.z);
                    float al = dist<od*.8 ? .5 : dist<od*.97 ? .15 : .05;
                    q = lerp(asfloat(a.yzw),P,al);
                    float3 on = OctUnpack(b.y>>16);
                    nn = dot(on,n)>.985 ? on : normalize(lerp(on,n,max(al,.1))+1e-5);
                    float4 e = Ease(float4(HalfColour(b.x),(b.x>>24)/255.0),float4(cl,gr),al,255);
                    cl = e.rgb, gr = e.a;
                    e = Ease(float4((b.y&63u)/63.0,((b.y>>6)&63u)/63.0,0,0),float4(mo,wet,0,0),al,63);
                    mo = e.x, wet = e.y;
                    nd = lerp(od,dist,al);
                }
                a = uint4(tag,asuint(q));
                b = uint4(PackColour(cl,gr),PackCover(mo,wet,m.y>>28,nn),asuint(nd),now|(fl<<24)|(fk<<28));
                surfw[id*2] = a;
                surfw[id*2+1] = b;
            }
        }
    }
    // an eighth of them checked a frame (and any claimed and not written)
    bool drop = a.x!=tag;
    if (!drop && ((id^now)&7u)==0) {
        uint L = (b.w>>24)&15u, k = (b.w>>28)&1u;
        float3 P = asfloat(a.yzw);
        float dp = length(P-eye.xyz);
        float x = log2(max(dp,1e-3)/SurfD0(k))-float(L);
        drop = ((now-b.w)&0xFFFFFFu)>1800u || x<-1.5 || x>2 || dp>kindc[k].z*1.15 || kindc[k].w<=0;
        if (!drop) {
            float4 h = ToClip(P);
            float2 ndc = h.xy/max(h.w,1e-6)+jit.xy;
            if (h.w>.5 && all(abs(ndc)<.98)) {
                int2 px = int2(float2(ndc.x*.5+.5,.5-ndc.y*.5)*scr.xy);
                int2 lim = int2(scr.xy)-1;
                float d = 0;
                [unroll] for (int q=0; q<9; ++q)
                    d = max(d,sdepth.Load(int3(clamp(px+int2(q%3-1,q/3-1)*3,0,lim),0)));
                float ds = d>0 ? length(Unproject(float2(px)+.5,d)-eye.xyz) : 1e9;
                if (ds>dp+3*SurfCell(k,L)+.5+dp*.02) drop = true;
            }
        }
    }
    if (drop) {
        stag[id] = 0;
        surfw[id*2] = 0;
    }
}
