// the marched volume put among the blended particles (gpu_particles: the moments and the blended layer), brought up to
// their size: of the four march pixels round this one, those whose scene lies as far off as this pixel's count
Texture2D<float4> vfin : register(t34);
Texture2D<float2> vfinz : register(t35);
float4 vsvfull(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id<<1)&2,id&2); return float4(uv*float2(2,-2)+float2(-1,1),0,1); }
float4 VolumeAt(float2 px, out float2 z) {
    float2 uv = px*scr.zw, lp = uv*vres.xy-.5, b = floor(lp), f = lp-b;
    float dc = min(SceneDist(px),1e5);
    float4 c = 0;
    z = 0;
    float ws = 0, zw = 0;
    [unroll] for (uint k=0;k<4;++k) {
        float2 o = float2(k&1u,k>>1);
        int2 at = clamp(int2(b+o),int2(0,0),int2(vres.xy)-1);
        float di = min(SceneDist((float2(at)+.5)*vres.zw*scr.xy),1e5);
        float w = ((o.x>0 ? f.x : 1-f.x)*(o.y>0 ? f.y : 1-f.y)+1e-4)*exp(-abs(di-dc)/max(dc*.03,.1));
        float4 v = vfin.Load(int3(at,0));
        c += v*w, ws += w;
        z += vfinz.Load(int3(at,0))*w*v.a, zw += w*v.a;
    }
    if (!(ws>1e-6)) { c = vfin.SampleLevel(lin,uv,0); z = vfinz.Load(int3(int2(uv*vres.xy),0)); ws = 1, zw = 1; }
    z /= max(zw,1e-6);
    c /= ws;
    return c*Fog(z.x);
}
float WarpedZ(float d) { return saturate(log(max(d,mom.y)/mom.y)*mom.x)*2-1; }
struct VMom { float b0 : SV_Target0; float4 b : SV_Target1; };
VMom psvmom(float4 pos : SV_Position) {
    float2 z;
    float4 c = VolumeAt(pos.xy,z);
    if (!(c.a>.002)) discard;
    float ab = -log(1-min(c.a,1.)*.999);
    float z1 = WarpedZ(z.x-z.y), z2 = WarpedZ(z.x+z.y);
    VMom o;
    o.b0 = ab;
    o.b = ab*.5*(float4(z1,z1*z1,z1*z1*z1,z1*z1*z1*z1)+float4(z2,z2*z2,z2*z2*z2,z2*z2*z2*z2));
    return o;
}
struct VOit { float4 acc : SV_Target0; float4 emit : SV_Target1; };
VOit psvoit(float4 pos : SV_Position) {
    float2 z;
    float4 c = VolumeAt(pos.xy,z);
    if (!(c.a>.002)) discard;
    // (mb0, mbm: the other blended particles' moments alone, the volume's not yet in them)
    float T = MomentT(mb0.Load(int3(pos.xy,0)),mbm.Load(int3(pos.xy,0)),WarpedZ(z.x));
    VOit o;
    o.acc = float4(pow(saturate(c.rgb/max(c.a,1e-3)),1/2.2)*c.a,c.a)*T;
    o.emit = 0;
    return o;
}
// the volume's motion for the upscaler and the frame generator: its smoke moved as the camera moves past it at its own
// depth, not as the sky or sea behind it, where it covers enough (mb0: how much the effects changed the pixel, the
// constants the motion pass's: pvp this frame's clip space to last frame's, wind.xy the jitter)
float4 psvmv(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy*scr.zw;
    // whole or not at all: a motion half the smoke's and half the background's is neither's, and tore both. (mb0 only
    // keeps the smoke's edge off a plane or hill in front of it, where the effects changed nothing)
    if (vfin.SampleLevel(lin,uv,0).a<.3 || mb0.Load(int3(pos.xy,0))<.02) discard;
    // its depth over the pixels round this one, by their cover: one alone is as noisy as its march
    float z = 0, zw = 0;
    int2 mid = int2(uv*vres.xy);
    [unroll] for (int k=0;k<9;++k) {
        int2 at = clamp(mid+int2(k%3-1,k/3-1)*2,int2(0,0),int2(vres.xy)-1);
        float d = vfinz.Load(int3(at,0)).x, a1 = d<9e3 ? vfin.Load(int3(at,0)).a : 0;
        if (a1>0) z += a1/max(d,.01), zw += a1;
    }
    if (!(zw>.01)) discard;
    z = zw/z;
    float2 px = float2(uv.x*2-1,1-uv.y*2);
    float4 a = ToClip(eye.xyz+normalize(Unproject(px,.5)-eye.xyz)*z);
    float2 ndc = px-wind.xy;
    float4 h = float4(ndc,1-a.z/a.w,1);
    float4 q = float4(dot(pvp[0],h),dot(pvp[1],h),dot(pvp[2],h),dot(pvp[3],h));
    float2 mv = (q.w>1e-6 ? q.xy/q.w : ndc)-ndc;
    return float4(mv.x*.5*scr.x,-mv.y*.5*scr.y,0,1);
}
