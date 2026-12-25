RWTexture3D<float4> outa : register(u0);
RWTexture3D<float2> outb : register(u1);
uint Mix(uint x) { x ^= x>>16u; x *= 0x7feb352du; x ^= x>>15u; x *= 0x846ca68bu; return x^(x>>16u); }
float Cell(int3 c, int n, uint s) {
    c = ((c%n)+n)%n;
    return float(Mix(uint(c.x)*0x8da6b343u+uint(c.y)*0xd8163841u+uint(c.z)*0xcb1ab31fu+s*0x9e3779b9u)>>8u)*(1.0/16777216.0);
}
// value noise of n cells over u 0 to 1, repeating
float N(float3 u, int n, uint s) {
    float3 p = u*n, i = floor(p), f = p-i;
    f = f*f*(3-2*f);
    int3 c = int3(i);
    float4 a = float4(Cell(c,n,s),Cell(c+int3(1,0,0),n,s),Cell(c+int3(0,1,0),n,s),Cell(c+int3(1,1,0),n,s));
    float4 b = float4(Cell(c+int3(0,0,1),n,s),Cell(c+int3(1,0,1),n,s),Cell(c+int3(0,1,1),n,s),Cell(c+int3(1,1,1),n,s));
    float4 m = lerp(a,b,f.z);
    return lerp(lerp(m.x,m.y,f.x),lerp(m.z,m.w,f.x),f.y);
}
[numthreads(4,4,4)]
void csnoise(uint3 id : SV_DispatchThreadID) {
    float3 u = (float3(id)+.5)/NOISE_N;
    float3 w = float3(N(u,9,1),N(u,9,2),N(u,9,3));
    float3 v = u+(w-.5)*(.95/8);
    outa[id] = float4(w,N(v,8,4)*.47+N(v,17,5)*.27);
    outb[id] = float2(N(u,16,6)*.16+N(u,32,7)*.1,N(u,33,8)*.6+N(u,64,9)*.4);
}
