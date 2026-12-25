// A blade farther off: three pieces (7 vertices, 5 triangles), 32 a group, settling onto one triangle as it goes
groupshared Curve gc[32];
[outputtopology("triangle")]
[numthreads(128,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices V verts[224], out indices uint3 tris[160]) {
    uint n, at = ListOf(gid,32,n);
    if (tid<n) {
        Curve c = CurveOf(lists[at+tid]);
        c.morph = smoothstep(1.,1.7,c.h/c.pixel/max(look.w,1));
        gc[tid] = c;
    }
    SetMeshOutputCounts(n*7,n*5);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint r=0; r<2; ++r) {
        uint v = tid+128*r;
        if (v<n*7) {
            uint q = v%7u, row = q>>1;
            verts[v] = Ribbon(gc[v/7u],row/3.0,q==6u ? 0. : (q&1u)!=0 ? 1. : -1.,1);
        }
        if (v<n*5) {
            uint t = v%5u, o = v/5u*7u+(t>>1)*2u;
            tris[v] = t==4u ? uint3(o,o+1,o+2) : (t&1u)!=0 ? uint3(o+3,o+2,o+1) : uint3(o,o+1,o+2);
        }
    }
}
