// the air bent by heat and by blasts. Each source writes how far it bends what is behind it into a small buffer of its
// own (vsheat, psheat: half the frame's size, summed, whatever overlaps); then the part of the frame they cover, copied
// alone, is drawn back once through it (psheatbend)
static const uint F_FRONT = 99;  // a blast's pressure front: heat its strength, size its radius now
HO vsheat(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    HO o = (HO)0;
    E e = heats[iid];
    static const float2 kC[6] = {float2(-1,-1),float2(1,-1),float2(-1,1),float2(-1,1),float2(1,-1),float2(1,1)};
    float2 c = kC[vid%6u];
    bool front = e.fam==F_FRONT;
    float s = front ? e.size*1.15 : e.size*2.2;
    float3 wp = e.pos+(front ? 0 : float3(0,s*.6,0))+(camr.xyz*c.x+camu.xyz*c.y*(front ? 1. : 1.4))*s;
    float4 q = ToClip(wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.loc = c;
    o.h = float4(e.heat,e.seed,length(e.pos-eye.xyz)-s,front ? 1 : 0);
    return o;
}
float4 psheat(HO i) : SV_Target {
    // (what stands in front of the source is not bent by it)
    if (SceneDist(i.pos.xy*2)<i.h.z) discard;
    float r = length(i.loc);
    if (r>=1) discard;
    if (i.h.w>.5) {
        // squeezed air a little behind its edge, thinned air after it
        float x = (r-.87)/.07;
        float b = exp(-x*x)-.45*exp(-(x+2.2)*(x+2.2)*.4);
        return float4(float2(i.loc.x,-i.loc.y)/max(r,1e-3)*b*i.h.x*misc.y*.011,0,0);
    }
    float fall = (1-r*r)*(1-r*r)*saturate(i.loc.y*.5+.8);
    float t = eye.w;
    float2 n = float2(Noise3(float3(i.loc*3+float2(0,-t*2.5),i.h.y*9)),Noise3(float3(i.loc*3+float2(5.2,-t*2.5),i.h.y*9+3)))-.5;
    return float4(n*misc.y*.012*i.h.x*fall*saturate(i.h.x)*fall,0,0);
}
// the frame's copied part (t3) seen through what bends it (t4)
float4 psheatbend(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy*scr.zw;
    float2 b = clamp(tex2.SampleLevel(lin,uv,0).xy,-.02,.02);
    if (dot(b,b)<1e-9) discard;
    return float4(tex.SampleLevel(lin,uv+b,0).rgb,1);
}
