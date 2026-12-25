// A layer of a moss cushion (MossShellMS): the moss' own height at the place, its strands thinning toward their tips
struct G { float4 c : SV_Target0; float4 f : SV_Target1; };
struct SV { float4 pos : SV_Position; float3 p : TEXCOORD0; float3 n : TEXCOORD1; nointerpolation float2 layer : TEXCOORD2;
    float2 cov : TEXCOORD3; nointerpolation float4 cell : TEXCOORD4; float3 col : TEXCOORD5; };
float Strand(float3 p, float3 w, float f, out float r) {
    // points scattered in the plane that faces the surface best: how near the nearest strand's middle is
    float2 q = (w.y>=w.x && w.y>=w.z ? p.xz : w.x>=w.z ? p.zy : p.xy)*f;
    int2 i = int2(floor(q));
    float4 h = Hash01(uint4(uint2(i),81u,uint(f)));
    r = h.z;
    return length(q-float2(i)-.5-(h.xy-.5)*.5)*2;
}
G psshell(SV i) {
    if (i.cell.w>0 && any(floor(i.p/i.cell.w)!=i.cell.xyz)) discard;
    float dist = length(i.p-eye.xyz), pixel = dist*wind2.y;
    // lying on what the frame shows there: a layer of a patch that runs on past a corner or out from a wall is none
    float d = hiz.Load(int3(int2(i.pos.xy)>>1,0)).y;
    float3 v0 = (eye.xyz-i.p)/max(dist,1e-3);
    if (!(d>0) || (length(Unproject(float2(int2(i.pos.xy)>>1)*2+1,d)-eye.xyz)-dist)*max(dot(v0,i.n),.12)>.07*sqrt(kindc[1].y)+2*pixel) discard;
    float3 w = abs(i.n);
    float2 q = w.y>=w.x && w.y>=w.z ? i.p.xz : w.x>=w.z ? i.p.zy : i.p.xy;
    float r;
    // cushions, then the strands on them
    float h = ValueNoise(q*2.3,82u)*.6+ValueNoise(q*8.1,83u)*.4;
    // (the moss' own cover at the pixel, not only the cell's)
    float cov = min(i.cov.x*1.3+.1,((mask.Load(int3(i.pos.xy,0)).y>>16)&63u)/63.0);
    float high = saturate((cov*1.5+h-.95)*1.7)*(1-smoothstep(3.5,7.,dist/(caps.w>1.5 ? 2. : 1.)));
    float s = Strand(i.p,w,115,r);
    // strands finer than the pixels are left to the rock's own moss (MossMaterial)
    high *= 1-smoothstep(.22,.55,pixel*115);
    high *= .55+.45*r;
    float t = i.layer.x;
    if (high<t || s>1.35*sqrt(saturate(1-t/max(high,1e-3)))+.25) discard;
    float up = t/max(high,1e-3);
    // as MossMaterial has the moss between them
    float3 leaf = lerp(float3(.52,.74,.24),float3(.86,1.0,.38),saturate(.25+.5*h+.35*(r-.5)));
    float3 light = ToLin(Lum(i.col)*leaf*lerp(.36,.27,suncol.w));
    float ao = lerp(.35,1.25,up)*lerp(.72,1.05,smoothstep(.2,.7,h));
    G o;
    float3 v = normalize(eye.xyz-i.p);
    float back = pow(saturate(dot(-v,sun.xyz)),6)*sun.w*up*.5;
    float3 c = light*ao+light*suncol.rgb*back;
    float gl = pow(saturate(dot(normalize(v+sun.xyz),i.n)),48)*.12*suncol.w*up;
    o.c = float4(ToSrgb(c+gl*suncol.rgb),1);
    o.f = float4(i.n*.5+.5,1);
    return o;
}
