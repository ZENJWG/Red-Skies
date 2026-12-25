// A blade close by: six pieces along its curve (13 vertices, 11 triangles), 16 a group; as it goes farther its rows
// settle onto the three pieces it is drawn with next (GrassMediumMS), so nothing shows where one takes the other's place
groupshared Curve gc[16];
[outputtopology("triangle")]
[numthreads(128,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices V verts[208], out indices uint3 tris[176]) {
    uint n, at = ListOf(gid,16,n);
    if (tid<n) {
        Curve c = CurveOf(lists[at+tid]);
        c.morph = smoothstep(1.,1.6,c.h/c.pixel/max(look.z,1));
        gc[tid] = c;
    }
    SetMeshOutputCounts(n*13,n*11);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint r=0; r<2; ++r) {
        uint v = tid+128*r;
        if (v<n*13) {
            uint q = v%13u, row = q>>1;
            verts[v] = Ribbon(gc[v/13u],row/6.0,q==12u ? 0. : (q&1u)!=0 ? 1. : -1.,3);
        }
        if (v<n*11) {
            uint t = v%11u, o = v/11u*13u+(t>>1)*2u;
            tris[v] = t==10u ? uint3(o,o+1,o+2) : (t&1u)!=0 ? uint3(o+3,o+2,o+1) : uint3(o,o+1,o+2);
        }
    }
}
