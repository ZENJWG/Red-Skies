// A reed at the water's edge: three long leaves and a stalk with its brown head, 8 a group: 29 vertices, 21 triangles
// each
groupshared Curve gc[8];
V Piece(Curve c, uint q) {
    if (q<21u) {
        // the leaves: the blade's own curve, each turned about the foot and of its own length
        uint l = q/7u, k = q%7u;
        float4 r = Hash01(uint4(asuint(c.p0.x),asuint(c.p0.z),l,76u));
        float a = l*2.1+r.x, s = .72+.3*r.y;
        float3 F = cross(c.S,c.U), W = c.S*cos(a)+F*sin(a), D = cross(W,c.U);
        Curve o = c;
        float3 out_ = D*(c.h*.20*(.5+r.z));
        o.S = W;
        o.p1 = c.p0+(c.p1-c.p0)*s, o.p2 = c.p0+(c.p2-c.p0)*s+out_*.35, o.p3 = c.p0+(c.p3-c.p0)*s+out_;
#ifdef MOTION
        o.q1 = c.q0+(c.q1-c.q0)*s, o.q2 = c.q0+(c.q2-c.q0)*s+out_*.35, o.q3 = c.q0+(c.q3-c.q0)*s+out_;
#endif
        return Ribbon(o,(k>>1)/3.0,k==6u ? 0. : (k&1u)!=0 ? 1. : -1.,1);
    }
    // the stalk and its head: a strip facing the camera, thick near its end
    uint k = q-21u, row = k>>1;
    static const float T[4] = {0,.80,.80,.95};
    bool head = row>=2u;
    float t = T[row];
    float3 B = Bez(c.p0,c.p1,c.p2,c.p3,t), Tn = BezT(c.p0,c.p1,c.p2,c.p3,t);
    float3 view = normalize(eye.xyz-B), W = normalize(cross(view,Tn)+1e-5);
    float width = c.h*(head ? .024 : .006), solid = max(width,c.pixel), drawn = solid+2*c.pixel;
    float e = (k&1u)!=0 ? .5 : -.5;
#ifdef MOTION
    float3 Q = Bez(c.q0,c.q1,c.q2,c.q3,t)+W*(drawn*e);
#endif
    return VERT(B+W*(drawn*e),Q,normalize(view+W*e*1.6),float4(drawn*e/c.pixel,solid*.5/c.pixel,width/solid,t),c.at,head ? P_HEAD : P_BLADE);
}
[outputtopology("triangle")]
[numthreads(116,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices V verts[232], out indices uint3 tris[152]) {
    uint n, at = ListOf(gid,8,n);
    if (tid<n) gc[tid] = CurveOf(lists[at+tid]);
    SetMeshOutputCounts(n*29,n*19);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint r=0; r<2; ++r) {
        uint v = tid+116*r;
        if (v<n*29) verts[v] = Piece(gc[v/29u],v%29u);
        if (v<n*19) {
            uint t = v%19u, b = v/19u*29u;
            if (t<15u) { uint q = t%5u, o = b+t/5u*7u+(q>>1)*2u; tris[v] = q==4u ? uint3(o,o+1,o+2) : (q&1u)!=0 ? uint3(o+3,o+2,o+1) : uint3(o,o+1,o+2); }
            else { uint q = t-15u, o = b+21+(q>>1)*4u; tris[v] = (q&1u)!=0 ? uint3(o+3,o+2,o+1) : uint3(o,o+1,o+2); }
        }
    }
}
