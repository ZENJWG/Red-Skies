// A 32 x 16 x 32 camera-following lattice. Each probe remembers incoming
// diffuse radiance and confidence. Reindex in whole cells as the camera moves.
static const int3 probeDims=int3(32,16,32);
static const float spacing=24;
int3 originCell(float3 camera) { return int3(floor(camera/spacing))-probeDims/2; }
int2 atlasPixel(int3 cell) { return int2(cell.x+cell.y*32,cell.z); }
bool insideGrid(int3 cell) { return all(cell>=0) && all(cell<probeDims); }
float4 updateProbes(O i) : SV_Target {
    int2 at=int2(i.p.xy);
    int3 cell=int3(at.x%32,at.x/32,at.y);
    int3 absolute=originCell(eye.xyz)+cell;
    int3 old=absolute-originCell(prev_eye.xyz);
    float4 history=0;
    if(prev_eye.w>0 && insideGrid(old)) history=tc.Load(int3(atlasPixel(old),0));
    history.a*=0.993;
    if(misc.y<=0) return 0;
    // Refresh one quarter each frame, and initialize exposed cells immediately.
    if(history.a>0.05 && ((at.x+at.y+uint(eye.w))&3)!=0) return history;
    float3 center=float3(absolute)*spacing;
    float3 energy=0;
    float total=0;
    [unroll] for(uint k=0;k<4;k++) {
        float2 rand=Noise(uint2(at)+uint2(k*73,k*179),uint(eye.w));
        float angle=6.2831853*rand.x;
        float3 offset=float3(cos(angle),rand.y*2-1,sin(angle))*spacing*0.65;
        float4 h=mul(vp,float4(center+offset,1));
        if(h.w<=0) continue;
        float2 uv=h.xy/h.w*float2(0.5,-0.5)+0.5;
        if(any(uv<=0) || any(uv>=1)) continue;
        int2 q=int2(uv*size.zw);
        float d=DepthAt(q);
        if(d<=0) continue;
        float3 delta=center-WorldAt(q+0.5,d);
        float w=saturate(1-length(delta)/(spacing*1.55));
        if(w>0) {
            energy+=w*Lin(ta.Load(int3(q,0)).rgb);
            total+=w;
        }
    }
    if(total<0.02) return history;
    float confidence=saturate(total);
    float rate=history.a<0.02 ? 1 : 0.22*confidence;
    return float4(lerp(history.rgb,energy/total,rate),min(1,history.a+0.35*confidence));
}
float3 probeLight(float3 p,float3 normal) {
    float3 loc=p/spacing-originCell(eye.xyz)+normal*0.32;
    int3 base=int3(floor(loc));
    float3 f=frac(loc), light=0;
    if(any(base < -1) || any(base>=probeDims)) return 0;
    [unroll] for(int k=0;k<8;k++) {
        int3 off=int3(k&1,(k>>1)&1,k>>2);
        int3 cell=base+off;
        if(insideGrid(cell)) {
            float3 w=lerp(1-f,f,float3(off));
            float4 probe=tc.Load(int3(atlasPixel(cell),0));
            light+=w.x*w.y*w.z*probe.a*probe.rgb;
        }
    }
    return light;
}
float4 ambientAt(int2 p,float3 normal,float radius,float2 rand) {
    float3 forward=normalize(vp[3].xyz);
    float3 x=vp[0].xyz-dot(vp[0].xyz,forward)*forward;
    float3 y=vp[1].xyz-dot(vp[1].xyz,forward)*forward;
    float2 scale=length(vp[3].xyz)/max(float2(length(x),length(y)),0.001);
    float3 right=normalize(x), up=normalize(y);
    GTAOConstants c=(GTAOConstants)0;
    c.ViewportSize=int2(size.zw);
    c.ViewportPixelSize=1/size.zw;
    c.NDCToViewMul=scale*float2(2,-2);
    c.NDCToViewAdd=c.NDCToViewMul*(-0.5);
    c.NDCToViewMul_x_PixelSize=c.NDCToViewMul*c.ViewportPixelSize;
    c.EffectRadius=radius;
    c.EffectFalloffRange=XE_GTAO_DEFAULT_FALLOFF_RANGE;
    c.DepthMIPSamplingOffset=XE_GTAO_DEFAULT_DEPTH_MIP_SAMPLING_OFFSET;
    c.FinalValuePower=XE_GTAO_DEFAULT_FINAL_VALUE_POWER;
    float3 n=float3(dot(normal,right),dot(normal,up),dot(normal,forward));
    float4 term=XeGTAO_MainPass(p,3,3,rand,n,c,tdepth,pointClamp);
    float3 bent=term.x*right+term.y*up+term.z*forward;
    if(!all(isfinite(term))) return float4(normal,1);
    return float4(bent,saturate(term.w));
}
