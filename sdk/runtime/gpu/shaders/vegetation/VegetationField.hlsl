// integer hashing (PCG 4D): the blades' numbers from their cells, exact at any distance from the origin
uint4 Pcg4(uint4 v) {
    v = v*1664525u+1013904223u;
    v.x += v.y*v.w; v.y += v.z*v.x; v.z += v.x*v.y; v.w += v.y*v.z;
    v ^= v>>16u;
    v.x += v.y*v.w; v.y += v.z*v.x; v.z += v.x*v.y; v.w += v.y*v.z;
    return v;
}
float4 Hash01(uint4 v) { return float4(Pcg4(v)>>8)*(1.0/16777216.0); }
float Lum(float3 c) { return dot(c,float3(.299,.587,.114)); }
// the game's colours are as shown on a screen; light is added up in linear ones
float3 ToLin(float3 c) { return pow(max(c,0),2.2); }
float3 ToSrgb(float3 c) { return pow(max(c,0),1/2.2); }
uint Pack2(float2 v) { return f32tof16(v.x)|(f32tof16(v.y)<<16); }
float2 Unpack2(uint v) { return float2(f16tof32(v),f16tof32(v>>16)); }
uint Pack8(float4 v) { uint4 q = uint4(saturate(v)*255+.5); return q.x|(q.y<<8)|(q.z<<16)|(q.w<<24); }
float4 Unpack8(uint v) { return float4(v&255u,(v>>8)&255u,(v>>16)&255u,v>>24)/255.0; }
float2 Turn(float2 d, float a) { float c = cos(a), s = sin(a); return float2(d.x*c-d.y*s,d.x*s+d.y*c); }
float ValueNoise(float2 p, uint salt) {
    int2 i = int2(floor(p));
    float2 f = p-float2(i);
    f = f*f*(3-2*f);
    float a = Hash01(uint4(uint2(i),salt,3u)).x, b = Hash01(uint4(uint2(i+int2(1,0)),salt,3u)).x;
    float c = Hash01(uint4(uint2(i+int2(0,1)),salt,3u)).x, d = Hash01(uint4(uint2(i+int2(1,1)),salt,3u)).x;
    return lerp(lerp(a,b,f.x),lerp(c,d,f.x),f.y);
}

// the surfaces: kSurfWays slots a bucket of the hash, a kind's cell at level L its base cell x 2^L, the level by the
// distance (d0 = kKeep base cells, as the rings), the next level fading in over the last 30% of each
static const uint kSurfBuckets = 65536u, kSurfWays = 4u, kSurfLevels = 16u, kSurfCand = 192u;
static const uint kSurfSlots = kSurfBuckets*kSurfWays;
float SurfCell(uint k, uint L) { return kindc[k].x*exp2((float)L); }
float SurfD0(uint k) { return rings.w*kindc[k].x; }
float SurfLevelW(uint k, uint L, float d) {
    float x = log2(max(d,1e-3)/SurfD0(k))-float(L);
    return (L==0 ? 1 : smoothstep(-.3,0,x))*(1-smoothstep(.7,1,x));
}
uint4 SurfHash(int3 c, uint L, uint k) { return Pcg4(uint4(uint(c.x),uint(c.y),uint(c.z),L|(k<<8)|(5u<<16))); }
// how much of a place the field takes by its ground's up (the rest the surfaces')
float FieldShare(float ny) { return smoothstep(.62,.75,ny); }
// a unit normal in 16 bits (octahedral)
uint OctPack(float3 n) {
    n /= abs(n.x)+abs(n.y)+abs(n.z)+1e-9;
    float2 e = n.xy;
    if (n.z<0) e = (1-abs(n.yx))*float2(n.x>=0 ? 1 : -1, n.y>=0 ? 1 : -1);
    uint2 q = uint2(saturate(e*.5+.5)*255+.5);
    return q.x|(q.y<<8);
}
float3 OctUnpack(uint v) {
    float2 e = float2(v&255u,(v>>8)&255u)/255.0*2-1;
    float3 n = float3(e,1-abs(e.x)-abs(e.y));
    float t = saturate(-n.z);
    n.x += n.x>=0 ? -t : t;
    n.y += n.y>=0 ? -t : t;
    return normalize(n);
}
// candidate j of a surface sample's blades: a point of the sample's plane over a square round it, kept if it falls
// in the sample's own cell (the cells tile the surface; about 24 a cell's area kept)
bool SurfRoot(float3 P, float3 n, int3 c, float cs, uint hc, uint j, out float3 root, out float4 s) {
    s = Hash01(uint4(hc,j,7u,0u));
    float3 T = normalize(cross(n,abs(n.y)<.9 ? float3(0,1,0) : float3(1,0,0))), B = cross(n,T);
    float2 uv = (s.xy*2-1)*1.42*cs;
    root = P+T*uv.x+B*uv.y;
    return all(floor(root/cs)==float3(c));
}
float4 ToClip(float3 p) {
    return float4(dot(vp[0],float4(p,1)),dot(vp[1],float4(p,1)),dot(vp[2],float4(p,1)),dot(vp[3],float4(p,1)));
}
// a pixel of the frame back into the world, the render's jitter taken off
float3 Unproject(float2 px, float d) {
    float4 h = float4(px.x*scr.z*2-1-jit.x, 1-px.y*scr.w*2-jit.y, 1-d, 1);
    float4 w = float4(dot(inv[0],h),dot(inv[1],h),dot(inv[2],h),dot(inv[3],h));
    return w.xyz/w.w;
}

// the field: 16 bytes a texel. Its height; the distance it was seen from (half), its owner in the toroidal slot (which
// window of the world: 7 bits x, 7 bits z), a bit that says it is written and one that its height is the terrain's own
// triangles'; its colour and grass; its moss (6 bits), wetness (6), class (4) and normal (16)
uint CellTag(int2 c) { int2 q = c>>9; return (uint(q.x)&127u)|((uint(q.y)&127u)<<7)|(1u<<14); }
bool CellIs(uint4 a, int2 c) { return ((a.y>>16)&0x7FFFu)==CellTag(c); }
uint FieldSlot(uint L, int2 c) {
    uint N = (uint)fieldc.y;
    return (L*N+(uint(c.y)&(N-1)))*N+(uint(c.x)&(N-1));
}
struct Cover { float grass, moss, wet; uint cls; };
uint PackCover(float moss, float wet, uint cls, float3 n) {
    return uint(saturate(moss)*63+.5)|(uint(saturate(wet)*63+.5)<<6)|(cls<<12)|(OctPack(n)<<16);
}
