// the order independent targets over the frame
float4 vsfull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id<<1)&2,id&2);
    return float4(uv*float2(2,-2)+float2(-1,1),0,1);
}
// up from the reduced size depth aware (a joint bilateral filter): of the four texels round it, those whose scene lies
// at this pixel's distance count, so smoke softened against a near edge does not halo over what is behind it
// the blended layer resolved at a texel of its own size, premultiplied: what the smoke scatters (its sums brought to
// the whole cover the moments give), the light the flames give, and the cover
float4 Resolved(int2 t) {
    float4 acc = tex.Load(int3(t,0));
    float3 e = tex2.Load(int3(t,0)).rgb;
    float a = 1-exp(-mb0.Load(int3(t,0)));
    if (any(!isfinite(acc)) || any(!isfinite(e)) || !isfinite(a)) return 0;
    // (its colour and cover brought up together: the colour's scaling held to 4 times where the two passes' covers
    // differ most, at a cloud's thin, noisy edge, and the cover kept whole there, the colour fell short of its
    // cover: black specks and a black rim round every cloud of smoke)
    float k = acc.a>1e-4 ? min(a/acc.a,4.) : 0;
    return float4(acc.rgb*k+e,acc.a*k);
}
float4 pscomposite(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy*scr.zw;
    uint lw, lh;
    tex.GetDimensions(lw,lh);
    float2 lsz = float2(lw,lh);
    float2 lp = uv*lsz-.5, b = floor(lp), f = lp-b;
    float dc = min(SceneDist(pos.xy),1e6);
    float4 acc = 0;
    float wsum = 0;
    [unroll] for (uint k=0;k<4;++k) {
        float2 o = float2(k&1u,k>>1);
        int2 at = clamp(int2(b+o),int2(0,0),int2(lsz)-1);
        float wb = (o.x>0 ? f.x : 1-f.x)*(o.y>0 ? f.y : 1-f.y);
        float di = min(SceneDist((float2(at)+.5)/lsz*scr.xy),1e6);
        float w = (wb+1e-4)*exp(-abs(di-dc)/max(dc*.03,.1));
        // (the temporal layer, camv.w: its history, already resolved)
        acc += (camv.w>.5 ? tex.Load(int3(at,0)) : Resolved(at))*w;
        wsum += w;
    }
    acc = wsum>1e-6 ? acc/wsum : (camv.w>.5 ? tex.SampleLevel(lin,uv,0) : Resolved(int2(uv*lsz)));
    // (broken sums: nothing drawn there rather than a black hole); premultiplied, over the frame
    if (any(!isfinite(acc)) || (acc.a<=.001 && all(acc.rgb<=.001))) discard;
    return float4(max(acc.rgb,0),saturate(acc.a));
}

// the blended layer's temporal accumulation (particle_temporal, after the upscale), at its reduced size: this frame
// resolved, premultiplied by its cover (tex the sums, tex2 what shows through)
float4 psoitresolve(float4 pos : SV_Position) : SV_Target { return Resolved(int2(pos.xy)); }
// then blended with the history (tex2) where this pixel's scene was last frame (pvp), the history clamped to this
// frame's 3x3 neighbours so that moving smoke leaves no trail; camv.w 0: no history (a cut, a new level)
float4 psoittemporal(float4 pos : SV_Position) : SV_Target {
    int2 at = int2(pos.xy);
    uint w, h;
    tex.GetDimensions(w,h);
    float4 cur = tex.Load(int3(at,0));
    if (any(!isfinite(cur))) cur = 0;
    if (camv.w<.5) return cur;
    float4 lo = cur, hi = cur;
    [unroll] for (int y=-1;y<=1;++y) {
        [unroll] for (int x=-1;x<=1;++x) {
            float4 n = tex.Load(int3(clamp(at+int2(x,y),int2(0,0),int2(w,h)-1),0));
            lo = min(lo,n);
            hi = max(hi,n);
        }
    }
    float2 ndc = float2(pos.x*scr.z*2-1,1-pos.y*scr.w*2);
    float3 dir = normalize(Unproject(ndc,.5)-eye.xyz);
    float3 wp = eye.xyz+dir*min(SceneDist(pos.xy),1500.);
    float4 q = float4(dot(pvp[0],float4(wp,1)),dot(pvp[1],float4(wp,1)),dot(pvp[2],float4(wp,1)),dot(pvp[3],float4(wp,1)));
    if (q.w<=1e-4) return cur;
    float2 uv = float2(q.x/q.w*.5+.5,.5-q.y/q.w*.5);
    if (any(uv<0) || any(uv>1)) return cur;
    float4 hist = tex2.SampleLevel(lin,uv,0);
    if (any(!isfinite(hist))) return cur;  // (a broken history is not carried on)
    hist = clamp(hist,lo,hi);
    return lerp(hist,cur,.25);
}

// heat distortion: a quad over each hot source, rising, bending the frame's copy behind it
struct HO {
    float4 pos : SV_Position;
    float2 loc : TEXCOORD0;
    nointerpolation float4 h : TEXCOORD1;  // strength, seed, size, 0
};
