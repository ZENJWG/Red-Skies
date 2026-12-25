// The scene's depth before any blade, halved again and again: x the farthest of what is under a texel (what a patch must
// be nearer than to be seen), y the nearest (whether a root stands on what is drawn). Level 0 is half the frame's size
RWTexture2D<float2> hizout : register(u13);
Texture2D<float2> hizin : register(t20);
[numthreads(8,8,1)]
void cshiz(uint3 id : SV_DispatchThreadID) {
    uint2 size;
    hizout.GetDimensions(size.x,size.y);
    if (any(id.xy>=size)) return;
    float2 r = float2(1,0);
    if (kind==0) {
        int2 lim = int2(scr.xy)-1;
        [unroll] for (uint k=0; k<4; ++k) {
            float d = sdepth.Load(int3(min(int2(id.xy*2+uint2(k&1u,k>>1)),lim),0));
            r = float2(min(r.x,d),max(r.y,d));
        }
    } else {
        // (an odd size above: its last row and column are under this one's last too)
        uint2 above;
        hizin.GetDimensions(above.x,above.y);
        uint2 n = uint2(id.x+1==size.x && (above.x&1u)!=0 ? 3 : 2, id.y+1==size.y && (above.y&1u)!=0 ? 3 : 2);
        [loop] for (uint y=0; y<n.y; ++y) [loop] for (uint x=0; x<n.x; ++x) {
            float2 d = hizin.Load(int3(min(id.xy*2+uint2(x,y),above-1),0));
            r = float2(min(r.x,d.x),max(r.y,d.y));
        }
    }
    hizout[id.xy] = r;
}
