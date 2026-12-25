// the light at every sample of every brick, once: how much of the sun gets there through the whole volume, the sky's
// light less what is above, the lamps' and explosions' and the glow of fire close by. The march only reads it. Kept
// from last frame where the brick was there then (its half of the bricks not worked out this frame)
RWTexture3D<float4> voutl : register(u9);
[numthreads(8,8,8)]
void csvlight(uint3 g : SV_GroupID, uint3 c : SV_GroupThreadID) {
    uint l;
    uint2 br = vbricks[g.x];
    float3 lo = BrickLow(br,l);
    float cell = CellOf(l);
    float3 wp = lo+float3(c)*cell;
    uint3 at = AtlasOf(g.x)+c;
    float4 last = 0;
    bool have = false;
    if (vmisc.y>.5) {
        int3 b = int3(floor(lo/BrickOf(l)+.5));
        if (all(b>=vlop[l].xyz) && all(b<vlop[l].xyz+(int)kSide)) {
            uint id = vtabp[TableAt(l,b)];
            if (id!=0) last = vlp.Load(int4(AtlasOf(id-1)+c,0)), have = true;
        }
    }
    uint turn = ((uint)vmisc.z+br.x)&1u;
    if (vin.z!=0) have = false;
    [branch] if (have && turn!=0) { voutl[at] = last; return; }
    float own = va.Load(int4(at,0)).a+vb.Load(int4(at,0)).x;
    uint levels = vargs.Load(V_LEVELS);
    float jit = frac(dot(float3(c),float3(.7548777,.5698403,.4301597))+vmisc.z*.3819660);
    float od = 0, up = 0, x = cell*.6;
    uint n = (uint)vset.z;
    [loop] for (uint i=0;i<n;++i) {
        float dx = x*.9;
        od += SigmaAt(wp+sun.xyz*(x+dx*jit),levels)*dx;
        x += dx;
    }
    up = SigmaAt(wp+float3(0,cell*2.5,0),levels)*cell*3+SigmaAt(wp+float3(0,cell*7,0),levels)*cell*6;
    // (light scattered many times over gets deeper than Beer and Lambert's straight line: Wrenninge's second octave)
    float T = exp(-od)*.75+exp(-od*.3)*.25;
    float3 li = amb.rgb*(.35+.65*(exp(-up)*.6+exp(-up*.3)*.4));
    [loop] for (uint k=0;k<8;++k) {
        float4 L = lights[2*k];
        if (L.w<=0) continue;
        float3 d = L.xyz-wp;
        float a = saturate(1-length(d)/L.w);
        if (a>0) li += lights[2*k+1].rgb*a*a*exp(-min(SigmaAt(wp+d*.25,levels)*length(d)*.4,4.));
    }
    // fire lights the smoke round it
    static const float3 kTet[4] = {float3(1,1,1),float3(-1,-1,1),float3(-1,1,-1),float3(1,-1,-1)};
    [loop] for (uint j=0;j<4;++j) {
        float3 u;
        if (!Find(l,wp+kTet[j]*cell*(2+2*jit),u)) continue;
        float2 f = vb.SampleLevel(lin,u,0).xy;
        if (f.x>1e-4) li += FireColour(f.y/f.x)*saturate(f.x*cell*2)*vlook.y;
    }
    float4 now = float4(li,T);
    voutl[at] = have ? lerp(last,now,.5) : now;
}
