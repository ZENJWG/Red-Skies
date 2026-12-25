// The sparse fluid (sparse_fluid.h): fire and smoke simulated on the GPU in the world, in bricks of 8 x 8 x 8 cells that
// are there only where something is. Two grids round the camera, a fine one and a coarse one for the big blasts, their
// tables wrapping as the camera moves. A brick is stored 10 cells a side: its neighbours' nearest cells round its own,
// so a place anywhere in it is sampled by the hardware's filter with one look in the table.
static const uint fDomains = 2u, fSide = 64u, fTable = fSide*fSide*fSide;
cbuffer FC : register(b0) {
    float4 fgrid;      // the fine grid's cell, the coarse one's (units), the step (s), the time (s)
    int4 flo[2];       // each grid's window: its lowest brick
    int4 floo[2];      // the last step's
    float4 fair;       // the wind (units a second), the ground's height (cells under it are solid)
    float4 fset;       // buoyancy (units/s/s at heat 1), vorticity confinement, bricks at most, sources
    float4 fburn;      // fuel burnt a second, heat of a unit of fuel, its soot, its expansion
    float4 fcool;      // heat lost a second (as its fourth power), a second (plain), smoke thinned a second, damping
    float4 flow;       // the least smoke that keeps a brick awake (more as the bricks run out), its loss a second
    float4 fatlas;     // the atlas' size in bricks x, y, z; the sides stopped at (pressure sweeps past this residual)
    float4 fworld;     // the static world's distance field: its lowest corner, a cell's width (0: none)
    float4 fworlds;    // its cells
};
struct FSrc { float3 pos; float r; float3 vel; float push; float heat, fuel, soot, seed; uint domain; float burst; float2 pad; };
RWStructuredBuffer<uint> ftab : register(u0);     // this step's table: a brick's place in the lists + 1
RWByteAddressBuffer fargs : register(u1);         // F_ below
RWStructuredBuffer<uint2> fbricks : register(u2); // x its table entry, y its place in the window and its grid
RWStructuredBuffer<uint> fact : register(u3);     // what of it is awake: 1 it, 2 to 64 its faces
RWStructuredBuffer<float2> fpres : register(u4);  // the pressure, the divergence
RWStructuredBuffer<uint> fnear : register(u5);    // its 6 neighbours' places + 1
RWTexture3D<float4> fsn : register(u6);           // soot, heat, fuel, what burnt
RWTexture3D<float4> fvn : register(u7);           // velocity (units a second)
RWTexture3D<float4> fst : register(u8);           // the first guess of both
RWTexture3D<float4> fvt : register(u9);
RWTexture3D<float4> fcn : register(u10);          // the velocity's curl, its size
StructuredBuffer<uint> ftabo : register(t0);
ByteAddressBuffer fargso : register(t1);
StructuredBuffer<uint2> fbrickso : register(t2);
StructuredBuffer<uint> facto : register(t3);
StructuredBuffer<FSrc> fsrc : register(t4);
StructuredBuffer<float2> fpreso : register(t5);
Texture3D<float4> fso : register(t6);
Texture3D<float4> fvo : register(t7);
Texture3D<float4> fstr : register(t8);
Texture3D<float4> fvtr : register(t9);
Texture3D<float4> fcr : register(t10);
Texture3D<float> fsdf : register(t11);
SamplerState flin : register(s0);
float FWorld(float3 q) {
    float3 u = (q-fworld.xyz)/(fworld.w*fworlds.xyz);
    return any(u<0) || any(u>1) ? 1e6 : fsdf.SampleLevel(flin,u,0);
}
// the motion at q (units) kept from going into the world: near a surface its part toward it is taken away, and what is
// left drags along it. (The field tells no inside from outside: from either side the smoke is stopped at the surface)
float3 FAgainst(float3 q, float3 v, float h) {
    [branch] if (!(fworld.w>0)) return v;
    float d = FWorld(q), reach = max(fworld.w*.75,h*1.5);
    if (!(d<reach)) return v;
    float e = fworld.w*.5;
    float3 n = float3(FWorld(q+float3(e,0,0))-FWorld(q-float3(e,0,0)),FWorld(q+float3(0,e,0))-FWorld(q-float3(0,e,0)),
                      FWorld(q+float3(0,0,e))-FWorld(q-float3(0,0,e)));
    float l = length(n);
    if (!(l>1e-3) || l>1e5) return v;
    n /= l;
    v -= n*min(dot(v,n),0);
    return v*lerp(.8,1.,saturate(d/reach));
}
static const uint F_BRICKS = 0, F_DBRICKS = 4, F_WANTED = 16;
uint FTableAt(uint d, int3 b) { uint3 w = uint3(b)&(fSide-1); return d*fTable+w.x+fSide*(w.y+fSide*w.z); }
uint3 FAtlasOf(uint id) { uint3 n = uint3(fatlas.xyz); return uint3(id%n.x,(id/n.x)%n.y,id/(n.x*n.y))*10; }
int3 FBrickAt(uint2 k, out uint d) { d = k.y>>18; return flo[d].xyz+int3(k.y&63u,(k.y>>6)&63u,(k.y>>12)&63u); }
// a place (in the grid's cells) in a table's atlas, 0 to 1; false where no brick is
bool FFind(StructuredBuffer<uint> tab, int4 lo[2], uint d, float3 g, out float3 uvw) {
    int3 b = int3(floor(g/8));
    uvw = 0;
    if (any(b<lo[d].xyz) || any(b>=lo[d].xyz+(int)fSide)) return false;
    uint id = tab[FTableAt(d,b)];
    if (id==0) return false;
    uvw = (float3(FAtlasOf(id-1))+1+g-float3(b)*8)/(fatlas.xyz*10);
    return true;
}
bool FFindN(uint d, float3 g, out float3 uvw) {
    int3 b = int3(floor(g/8));
    uvw = 0;
    if (any(b<flo[d].xyz) || any(b>=flo[d].xyz+(int)fSide)) return false;
    uint id = ftab[FTableAt(d,b)];
    if (id==0) return false;
    uvw = (float3(FAtlasOf(id-1))+1+g-float3(b)*8)/(fatlas.xyz*10);
    return true;
}
float4 FAir() { return float4(fair.xyz,0); }
uint3 FHash(uint3 v) { v = v*1664525u+1013904223u; v.x += v.y*v.z; v.y += v.z*v.x; v.z += v.x*v.y; v ^= v>>16u; v.x += v.y*v.z; v.y += v.z*v.x; v.z += v.x*v.y; return v; }
float FNoise(float3 p) {
    int3 i = int3(floor(p));
    float3 f = p-i;
    f = f*f*(3-2*f);
    float r = 0;
    [unroll] for (uint k=0;k<8;++k) {
        int3 o = int3(k&1u,k>>1&1u,k>>2);
        float3 w = lerp(1-f,f,float3(o));
        r += w.x*w.y*w.z*float(FHash(uint3(i+o)).x>>8)/16777216.;
    }
    return r;
}
