// the march's noise averaged over frames: last frame's volume where this pixel's smoke was then, held to what this
// frame shows round the pixel so that nothing trails behind what moves
Texture2D<float4> vcur : register(t34);
Texture2D<float2> vcurz : register(t35);
Texture2D<float4> vhist : register(t36);
RWTexture2D<float4> vouth : register(u12);
[numthreads(8,8,1)]
void csvtemporal(uint3 id : SV_DispatchThreadID) {
    int2 p = int2(id.xy);
    if (any(p>=int2(vres.xy))) return;
    float4 cur = vcur.Load(int3(p,0));
    if (vmisc.x<.5) { vouth[p] = cur; return; }
    float4 m1 = 0, m2 = 0;
    float z = 1e4, wz = 0, zs = 0;
    [unroll] for (int y=-1;y<=1;++y) [unroll] for (int x=-1;x<=1;++x) {
        int3 q = int3(clamp(p+int2(x,y),0,int2(vres.xy)-1),0);
        float4 c = vcur.Load(q);
        m1 += c, m2 += c*c;
        zs += vcurz.Load(q).x*c.a, wz += c.a;
    }
    if (wz>1e-3) z = zs/wz;
    m1 /= 9;
    float4 sd = sqrt(max(m2/9-m1*m1,0));
    float3 un, wp = eye.xyz+RayOf(float2(p)+.5,un)*z;
    float4 c = float4(dot(vpvp[0],float4(wp,1)),dot(vpvp[1],float4(wp,1)),dot(vpvp[2],float4(wp,1)),dot(vpvp[3],float4(wp,1)));
    float2 uv = float2(c.x/c.w*.5+.5,.5-c.y/c.w*.5);
    if (c.w<=1e-3 || any(uv<0) || any(uv>1)) { vouth[p] = cur; return; }
    float4 h = vhist.SampleLevel(lin,uv,0);
    if (any(!isfinite(h))) h = cur;
    h = clamp(h,m1-sd*1.5-.004,m1+sd*1.5+.004);
    float4 o = lerp(h,cur,.12);
    vouth[p] = any(!isfinite(o)) ? 0 : max(o,0);
}
