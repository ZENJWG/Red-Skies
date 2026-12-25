// The ground under the vegetation, before a blade is drawn: dark among the roots, under the shade the canopy throws,
// scorched where it burnt. Multiplied onto what the game drew; the pixels the terrain's mask covers alone.
float4 vsfull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id<<1)&2,id&2);
    return float4(uv*float2(2,-2)+float2(-1,1),0,1);
}
float4 psground(float4 pos : SV_Position) : SV_Target {
    uint2 m = mask.Load(int3(pos.xy,0));
    float d = sdepth.Load(int3(pos.xy,0));
    if (!(d>0) || d>=1 || abs(int(f32tof16(d))-int(m.y&0xFFFFu))>2) discard;
    float3 P = Unproject(pos.xy,d);
    float dist = length(P-eye.xyz), far = kindc[0].z;
    float near = 1-smoothstep(far*.45,far*.9,dist);
    if (P.y<-1 || near<=0) discard;
    float grass = saturate((m.x>>24)/255.0*1.4*fieldc.w)*kindc[0].w;
    float2 lean, rate, hurt = 0;
    float3 mul = 1;
    float2 can = CanopyAt(P.xz);
    float3 up = normalize(cross(ddx(P),ddy(P))+1e-9);
    float flat_ = FieldShare(abs(up.y));
    float shade = can.y>=0 ? lerp(1,can.x,flat_) : 1;
    // the ultra setting: the clumps' own shade a pixel at a time close by
    if (simp.w>1.5 && dist<30 && sun.y>.03 && grass>.05) {
        float rise = min(sun.y/max(length(sun.xz),1e-3),20.), h = kindc[0].y*.8;
        float2 dir = normalize(sun.xz+1e-5);
        float s = 1;
        [unroll] for (uint k=1; k<=4u; ++k) {
            float x = k*.22*min(h*1.6/rise,2.5);
            Clump c = ClumpAt(P.xz+dir*x);
            s = min(s,1-.7*saturate((h*ClumpHeight(c)*lerp(.4,1,smoothstep(0.,.4,c.edge))-x*rise)/(.4*h+.02)));
        }
        shade = min(shade,lerp(1,s,flat_*(1-smoothstep(18.,30.,dist))*grass));
    }
    // the sky's part of the ground's light stays in the shade
    float a = Lum(suncol.rgb)*.75, b = Lum(amb.rgb)+.05, open = b/(a+b);
    mul *= lerp(1,lerp(open,1,shade),grass);
    mul *= lerp(1,.80,grass);  // among the roots
    mul = lerp(1,mul,near);
    if (SimAt(P.xz,lean,rate,hurt) && hurt.y>.01) {
        float ash = ValueNoise(P.xz*2.1,66u)*.5+ValueNoise(P.xz*9.3,67u)*.5;
        mul *= lerp(1,float3(.46,.42,.39)*(.55+1.*ash),saturate(hurt.y*1.5-.55*ash)*flat_);
    }
    return float4(mul,1);
}
