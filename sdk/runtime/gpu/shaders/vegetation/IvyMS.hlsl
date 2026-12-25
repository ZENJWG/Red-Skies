// Ivy on a steep face: three leaves lying out from it, one over the other as they hang, their lobes cut by the pixel
// shader, 16 a group: 12 vertices, 6 triangles each
groupshared Curve gc[16];
V Leaf(Curve c, uint l, uint k) {
    float4 r = Hash01(uint4(asuint(c.p0.x),asuint(c.p0.y),l,75u));
    float3 n = OctUnpack(inst[c.at].look);
    float3 down = normalize(float3(0,-1,0)+n*(n.y+.45)+1e-4), W = normalize(cross(down,n));
    float a = (r.x-.5)*1.5;
    float3 D = down*cos(a)+W*sin(a);
    W = normalize(cross(D,n)+n*(r.z-.5)*.5);
    float L = c.h*(.55+.4*r.y);
    float2 at = float2((k&1u)!=0 ? 1. : -1., (k>>1)!=0 ? 1. : -1.);
    float2 lift = (Unpack2(inst[c.at].lean))*.04;
    float3 P = inst[c.at].root+(W*(r.w-.5)*1.5+down*(l-1.)*.55)*c.h+n*(.02+.03*l+(at.y>0 ? .22 : 0)*L*r.z);
    float3 o = P+(W*at.x+D*at.y)*(L*.5);
#ifdef MOTION
    float3 Q = o+n*length(Unpack2(inst[c.at].plean))*.04*(at.y>0 ? 1. : 0.);
#endif
    o += n*length(lift)*(at.y>0 ? 1. : 0.);
    return VERT(o,Q,normalize(n+W*at.x*.25+D*at.y*.15),float4(at,0,.45+.25*l),c.at,P_IVY);
}
[outputtopology("triangle")]
[numthreads(96,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices V verts[192], out indices uint3 tris[96]) {
    uint n, at = ListOf(gid,16,n);
    if (tid<n) gc[tid] = CurveOf(lists[at+tid]);
    SetMeshOutputCounts(n*12,n*6);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint r=0; r<2; ++r) {
        uint v = tid+96*r;
        if (v<n*12) verts[v] = Leaf(gc[v/12u],(v>>2)%3u,v&3u);
    }
    if (tid<n*6) { uint o = (tid>>1)*4u; tris[tid] = (tid&1u)!=0 ? uint3(o+3,o+2,o+1) : uint3(o,o+1,o+2); }
}
