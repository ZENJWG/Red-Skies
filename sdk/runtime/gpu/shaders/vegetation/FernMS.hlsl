// A fern: seven fronds arching out of one crown, each a folded strip whose leaflets the pixel shader cuts, 2 a group: 91
// vertices, 98 triangles each
groupshared Curve gc[2];
static const uint FR = 13, FT = 14;
V Frond(Curve c, uint f, uint q) {
    float4 r = Hash01(uint4(asuint(c.p0.x),asuint(c.p0.z),f,71u));
    float a = (f+.6*r.x)*(6.2831853/7);
    float3 F = cross(c.S,c.U), D = c.S*cos(a)+F*sin(a), W = normalize(cross(c.U,D));
    float L = c.h*(.75+.45*r.y), t = q==12u ? 1. : (q/3u)*.25, s = q==12u ? 0. : float(q%3u)-1.;
    // up out of the crown, then over
    float x = L*(.95*t-.08*t*t), y = L*((.95+.35*r.z)*t-(1.0+.15*r.w)*t*t);
    float w = L*.22*(t<.999 ? 1. : 0.);
    float3 o = D*x+c.U*(y-abs(s)*w*.35)+W*(s*w);
    float3 sway = (c.p3-c.p0-c.U*dot(c.p3-c.p0,c.U))*(t*t*.35);
#ifdef MOTION
    float3 Q = c.q0+o+(c.q3-c.q0-c.U*dot(c.q3-c.q0,c.U))*(t*t*.35);
#endif
    float3 T = normalize(D*.9+c.U*(.95-2*t));
    float3 n = normalize(cross(T,W)*(dot(cross(T,W),c.U)<0 ? -1. : 1.)+W*s*.4);
    return VERT(c.p0+o+sway,Q,n,float4(s,t,0,.35+.65*t),c.at,P_FROND);
}
[outputtopology("triangle")]
[numthreads(98,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices V verts[182], out indices uint3 tris[196]) {
    uint n, at = ListOf(gid,2,n);
    if (tid<n) gc[tid] = CurveOf(lists[at+tid]);
    SetMeshOutputCounts(n*7*FR,n*7*FT);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint r=0; r<2; ++r) {
        uint v = tid+98*r;
        if (v<n*7*FR) verts[v] = Frond(gc[v/(7*FR)],(v/FR)%7u,v%FR);
        if (v<n*7*FT) {
            uint t = v%FT, o = v/FT*FR;
            if (t>=12u) tris[v] = uint3(o+9+(t-12u),o+10+(t-12u),o+12);
            else {
                uint b = o+(t>>2)*3u+((t>>1)&1u);
                tris[v] = (t&1u)!=0 ? uint3(b+1,b+4,b+3) : uint3(b,b+1,b+3);
            }
        }
    }
}
