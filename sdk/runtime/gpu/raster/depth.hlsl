// Reversed Z. Each 16x16 group owns one 5-level subtree.
Texture2D<float> inputZ : register(t0);
RWTexture2D<float> level[5] : register(u0);
groupshared float tile[256];
[numthreads(16,16,1)]
void build(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID) {
    uint2 dims;
    inputZ.GetDimensions(dims.x,dims.y);
    uint index=local.x+16*local.y;
    float z=inputZ.Load(int3(min(id.xy,dims-1),0));
    tile[index]=z;
    if(all(id.xy<dims)) level[0][id.xy]=z;
    [unroll] for(uint k=1;k<=4;k++) {
        GroupMemoryBarrierWithGroupSync();
        uint stride=1u<<(k-1);
        if(all((local.xy&((stride<<1)-1))==0)) {
            float m=max(max(tile[index],tile[index+stride]),
                        max(tile[index+16*stride],tile[index+17*stride]));
            tile[index]=m;
            if(all((id.xy>>k)<(dims>>k))) level[k][id.xy>>k]=m;
        }
    }
}
