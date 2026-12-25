// which part of each view ray holds anything (a tile of 8 x 8 march pixels: the nearest and farthest brick over it)
[numthreads(64,1,1)]
void csvbounds(uint id : SV_DispatchThreadID) {
    if (id>=vargs.Load(V_BRICKS)) return;
    uint l;
    float3 lo = BrickLow(vbricks[id],l);
    float w = BrickOf(l), rad = w*.8661;
    float3 m = lo+w*.5;
    float4 c = ToClip(m);
    float dist = length(m-eye.xyz);
    uint2 tn = uint2(vmisc.w,ceil(vres.y/8));
    int2 a = 0, b = int2(tn)-1;
    if (c.w>rad*1.2) {
        // (its sphere over the screen: its angle against the vertical field's)
        float px = rad/(c.w-rad)/max(camu.w*2*scr.y,1e-6)*vres.y*1.15+1;
        float2 at = float2(c.x/c.w*.5+.5,.5-c.y/c.w*.5)*vres.xy;
        a = max(int2(floor((at-px)/8)),0), b = min(int2(floor((at+px)/8)),int2(tn)-1);
    } else if (c.w<-rad) return;
    uint n = asuint(max(dist-rad,0)), f = asuint(dist+rad);
    uint s0 = SliceOf(dist-rad), s1 = SliceOf(dist+rad);
    uint4 bits = 0;
    [unroll] for (uint i=0;i<4;++i) {
        int lo_ = max(int(s0)-int(i*32),0), hi_ = min(int(s1)-int(i*32),31);
        if (lo_<=hi_) bits[i] = (~0u<<uint(lo_))&(~0u>>uint(31-hi_));
    }
    [loop] for (int y=a.y;y<=b.y;++y) [loop] for (int x=a.x;x<=b.x;++x) {
        uint k = (uint(y)*tn.x+uint(x))*kTileWords;
        InterlockedMin(vtiles[k],n);
        InterlockedMax(vtiles[k+1],f);
        [unroll] for (uint j=0;j<4;++j) if (bits[j]!=0) InterlockedOr(vtiles[k+2+j],bits[j]);
    }
}
RWTexture2D<float4> voutc : register(u10);  // the light toward the eye (linear), the cover
RWTexture2D<float2> voutz : register(u11);  // how far off what shows is, and how deep it runs
float3 RayOf(float2 px, out float3 fwd_unused) {
    float2 ndc = float2(px.x*vres.z*2-1,1-px.y*vres.w*2);
    fwd_unused = 0;
    return normalize(Unproject(ndc,.5)-eye.xyz);
}
[numthreads(8,8,1)]
void csvmarch(uint3 id : SV_DispatchThreadID) {
    uint2 p = id.xy;
    if (any(p>=(uint2)vres.xy)) return;
    uint tk = (p.y/8*(uint)vmisc.w+p.x/8)*kTileWords;
    float tn = asfloat(vtiles[tk]), tf = asfloat(vtiles[tk+1]);
    float4 none = 0;
    voutc[p] = none, voutz[p] = float2(1e4,0);
    if (tf<=tn) return;
    float3 un, rd = RayOf(float2(p)+.5,un), ro = eye.xyz;
    // (none along an axis: straight down one, its way out of an empty brick came out as nothing)
    rd = float3(abs(rd.x)<1e-5 ? 1e-5 : rd.x,abs(rd.y)<1e-5 ? 1e-5 : rd.y,abs(rd.z)<1e-5 ? 1e-5 : rd.z);
    float2 uv = (float2(p)+.5)*vres.zw;
    float dz = depth.Load(int3(int2(uv*dsz.zw),0));
    if (dz>0) tf = min(tf,length(Unproject(float2(uv.x*2-1,1-uv.y*2),dz)-ro));
    if (tf<=tn) return;
    uint levels = vargs.Load(V_LEVELS);
    // each pixel's steps from its own offset, turning with the frame: the history averages them
    float jit = frac(52.9829189*frac(dot(float2(p),float2(.06711056,.00583715)))+vset.w);
    // the sun's light scattered toward the eye: a strong forward lobe and a weak one back
    float cv = dot(rd,sun.xyz);
    float ph = lerp(HG(cv,-.2),HG(cv,vlook.z),.7)*8.0;
    // (toward the sun the lobe rose to five times the sun's light: dense smoke scatters it many times over, evened out)
    if (ph>1) ph = 1+(ph-1)/(1+(ph-1)*.8);
    float3 sunl = suncol.rgb*sun.w*(.35+ph);
    const uint4 slices = uint4(vtiles[tk+2],vtiles[tk+3],vtiles[tk+4],vtiles[tk+5]);
    float t = tn, T = 1, zs = 0, zz = 0, ws = 0;
    float3 col = 0;
    // the longest a step may be: what of the ray holds anything, over the steps (not its whole length: an effect far
    // behind a near one had made both coarse)
    float held = 0;
    [unroll] for (uint g=0;g<16;++g) {
        uint m = slices[g>>2]>>((g&3u)*8)&255u;
        if (m!=0) held += countbits(m)*.125*(SliceNear(g*8+8)-SliceNear(g*8));
    }
    float least = min(held,tf-tn)/max(vset.x,1.);
    bool in_ = false;
    [loop] for (uint i=0;i<160 && t<tf;++i) {
        float3 q = ro+rd*t;
        float4 a = 0;
        float3 b = 0;
        float4 L = 0;
        float cell = 1e9, skip = 1e9;
        [loop] for (uint l=0;l<kLevels;++l) {
            if ((levels>>l&1u)==0) continue;
            float3 u;
            if (Find(l,q,u)) {
                float4 a1 = va.SampleLevel(lin,u,0);
                float3 b1 = vb.SampleLevel(lin,u,0).xyz;
                float s1 = a1.a+b1.x;
                if (s1>1e-5) L += vl.SampleLevel(lin,u,0)*s1;
                a += a1, b.xy += b1.xy, b.z = max(b.z,b1.z);
                cell = min(cell,CellOf(l));
            } else {
                // (nothing of this level before its brick here ends)
                float w = BrickOf(l);
                float3 f = floor(q/w), e = (f+step(0,rd))*w;
                float3 tt = (e-q)/rd;
                skip = min(skip,max(min(min(tt.x,tt.y),tt.z),0)+w*.01);
            }
        }
        if (cell>1e8) {
            t += max(skip,vgrid.x*.5);
            in_ = false;
            // (on to the next slice of the tile's that holds anything)
            uint s = SliceOf(t), wd = s>>5, m = slices[wd]&(~0u<<(s&31u));
            [loop] while (m==0 && wd<3) m = slices[++wd];
            if (m==0) break;
            uint s2 = wd*32+firstbitlow(m);
            if (s2>s) t = max(t,SliceNear(s2));
            continue;
        }
        float ds = max(cell*.9,least);
        if (!in_) { t += ds*jit; in_ = true; if (jit>.01) continue; }
        float s = a.a+b.x;
        if (s>1e-4) {
            // the finest billows and wisps, below the cells: the thin smoke at an edge worn into shreds, its body kept
            float f = 1/(cell*22);
            float2 h = puffb.SampleLevel(wrap,q*f-float3(0,eye.w*.004,0),0);
            float h2 = puffb.SampleLevel(wrap,q.zxy*f*2.3,0).y;
            float body = saturate(b.z*1.25);
            float wear = saturate(1-(h.y*.6+h2*.4)*vlook.x*(1-body*body)*1.7)*(1+(h.x-.13)*1.2);
            s *= wear;
            float al = 1-exp(-s*ds);
            float inv = 1/max(a.a+b.x,1e-5);
            float3 lit = L.rgb*inv+sunl*L.a*inv;
            float v = b.x>1e-5 ? b.y/b.x+(h.y-.5)*.34+(h2-.5)*.14 : 0;
            // (soot takes the blue of a fire behind it first: seen through smoke it reddens)
            // (lit smoke eased under white, its hue kept: clipped, it showed as flat white patches with hard edges)
            float3 body_lit = a.rgb*inv*lit;
            float peak = max(body_lit.r,max(body_lit.g,body_lit.b));
            if (peak>.35) body_lit *= (.35+.4*(1-exp((.35-peak)/.4)))/peak;
            float3 src = body_lit+(b.x*inv)*FireColour(v)*float3(pow(T,-.2),pow(T,.25),pow(T,.8));
            float w = T*al;
            col += w*src, zs += w*t, zz += w*t*t, ws += w;
            T *= 1-al;
            if (T<.01) break;
        }
        t += ds;
    }
    if (ws<1e-4) return;
    float mean = zs/ws;
    voutc[p] = float4(col,min((1-T)/.99,1.));
    voutz[p] = float2(mean,sqrt(max(zz/ws-mean*mean,0)));
}
