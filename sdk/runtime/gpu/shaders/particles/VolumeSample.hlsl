// the finished volume read at a place in the world (units)
StructuredBuffer<uint> vtab : register(t26);
StructuredBuffer<uint> vtabp : register(t27);  // last frame's table
Texture3D<float4> va : register(t30);
Texture3D<float4> vb : register(t31);
Texture3D<float4> vl : register(t32);   // the light there: rgb the sky's, the lamps' and fires', a the share of the sun's left
Texture3D<float4> vlp : register(t33);  // last frame's light
// the level's place at p as an atlas coordinate (0 to 1), false where the level has nothing there
bool Find(uint level, float3 p, out float3 uvw) {
    float w = BrickOf(level);
    float3 f = p/w;
    int3 b = int3(floor(f));
    uvw = 0;
    if (!InWindow(level,b)) return false;
    uint id = vtab[TableAt(level,b)];
    if (id==0) return false;
    uvw = (float3(AtlasOf(id-1))+.5+(f-float3(b))*kCells)/128.;
    return true;
}
float SigmaAt(float3 p, uint levels) {
    float s = 0;
    [loop] for (uint l=0;l<kLevels;++l) {
        float3 u;
        if ((levels>>l&1u)!=0 && Find(l,p,u)) s += va.SampleLevel(lin,u,0).a+vb.SampleLevel(lin,u,0).x;
    }
    return s;
}
