// The terrain's own triangles drawn straight down into a window of the field (vegetation.h Terrain): the highest ground
// of each column, where it is, how it faces and what grows there, before any frame shows it. VEG_CLASS as the draw's.
struct CV { float4 pos : SV_Position; float3 P : TEXCOORD0; float2 uv : TEXCOORD1; };
CV vscapture(float3 P : POSITION, float2 uv : TEXCOORD) {
    CV o;
    float2 t = (P.xz-win.xy)*win.z;
    // (row 0 the window's low z; the depth a height from 4096 below to 4096 above)
    o.pos = float4(t.x*2-1,1-t.y*2,saturate((P.y+4096)/8192),1);
    o.P = P;
    o.uv = uv;
    return o;
}
struct CO { float4 n : SV_Target0; uint2 m : SV_Target1; };
CO pscapture(CV i) {
    float3 n = cross(ddx(i.P),ddy(i.P));
    n = normalize(n.y<0 ? -n : n);
    if (i.P.y<-1) discard;
    float3 albedo = win.w>0 ? ground.Sample(wraps,i.uv).rgb : float3(.35,.35,.33);
    CO o;
    o.n = float4(n*.5+.5,1);
    float3 col = saturate(albedo*(sunl.rgb*saturate(dot(n,sunc.xyz))+skyl.rgb));
    float3 g = saturate(vegCover(albedo,i.P,n.y));
    uint3 c = uint3(col*.5*255+.5);
    o.m = uint2(c.r|(c.g<<8)|(c.b<<16)|(uint(g.x*255+.5)<<24),
                (uint(g.y*63+.5)<<16)|(uint(g.z*63+.5)<<22)|(vegClass<<28));
    return o;
}
