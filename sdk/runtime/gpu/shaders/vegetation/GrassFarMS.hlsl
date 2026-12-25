// A far blade: one triangle, 64 a group
[outputtopology("triangle")]
[numthreads(64,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices V verts[192], out indices uint3 tris[64]) {
    uint n, at = ListOf(gid,64,n);
    SetMeshOutputCounts(n*3,n);
    if (tid>=n) return;
    Curve c = CurveOf(lists[at+tid]);
    c.morph = 0;
    verts[tid*3] = Ribbon(c,0,-1,1);
    verts[tid*3+1] = Ribbon(c,0,1,1);
    verts[tid*3+2] = Ribbon(c,1,0,1);
    tris[tid] = uint3(tid*3,tid*3+1,tid*3+2);
}
