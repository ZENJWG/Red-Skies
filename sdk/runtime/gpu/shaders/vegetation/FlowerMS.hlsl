// A wildflower: its stem, two leaves on it and its open head (the petals are cut out of the head by the pixel shader), 8
// a group: 28 vertices, 21 triangles each
groupshared Curve gc[8];
static const uint FV = 28, FT = 21;
V Part(Curve c, uint q) {
    float side = c.at&1u ? 1. : -1.;
    if (q<7u) return Ribbon(c,(q>>1)/3.0,q==6u ? 0. : (q&1u)!=0 ? 1. : -1.,1);
    float3 S = c.S;
    if (q<15u) {
        // a leaf: a strip out from the stem, low down
        uint l = (q-7u)>>2, k = (q-7u)&3u;
        float t = l==0 ? .22 : .42, L = c.h*(l==0 ? .30 : .22);
        float3 B = Bez(c.p0,c.p1,c.p2,c.p3,t), F = cross(S,c.U);
        float a = (l==0 ? 0 : 2.3)+c.twist*3;
        float3 D = normalize(S*cos(a)+F*sin(a)+c.U*.55), W = normalize(cross(D,c.U));
        float2 at = k==0 ? float2(-1,0) : k==1 ? float2(1,0) : k==2 ? float2(-1,1) : float2(1,1);
        float3 o = D*(at.y*L)+W*(at.x*L*.20)-c.U*(at.y*at.y*L*.25);
#ifdef MOTION
        float3 Q = Bez(c.q0,c.q1,c.q2,c.q3,t)+o;
#endif
        return VERT(B+o,Q,normalize(cross(W,D)+W*at.x*.5),float4(at,0,t),c.at,P_LEAF);
    }
    // the head: a shallow cup facing along the stem's end, turned a little to the sun
    float3 T = BezT(c.p0,c.p1,c.p2,c.p3,1);
    float3 A = normalize(T+sun.xyz*.5+float3(0,.35,0)), X = normalize(cross(A,S+T*.13)), Y = cross(A,X);
    float r = max(c.h*.115,1.4*c.pixel);
    float cup = .15+.5*frac(c.twist*7.13+(c.at&3u)*.25);
    float2 d = 0;
    if (q>15u) { float a = (q-16u)*(6.2831853/12); d = float2(cos(a),sin(a)); }
    float3 o = (X*d.x+Y*d.y)*r+A*(q>15u ? cup*r : -.05*r);
#ifdef MOTION
    float3 Q = c.q3+o;
#endif
    return VERT(c.p3+o,Q,normalize(A-(X*d.x+Y*d.y)*cup),float4(d,0,1),c.at,P_PETALS);
}
[outputtopology("triangle")]
[numthreads(112,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices V verts[224], out indices uint3 tris[168]) {
    uint n, at = ListOf(gid,8,n);
    if (tid<n) gc[tid] = CurveOf(lists[at+tid]);
    SetMeshOutputCounts(n*FV,n*FT);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint r=0; r<2; ++r) {
        uint v = tid+112*r;
        if (v<n*FV) verts[v] = Part(gc[v/FV],v%FV);
        if (v<n*FT) {
            uint t = v%FT, o = v/FT*FV;
            if (t<5u) { uint b = o+(t>>1)*2u; tris[v] = t==4u ? uint3(b,b+1,b+2) : (t&1u)!=0 ? uint3(b+3,b+2,b+1) : uint3(b,b+1,b+2); }
            else if (t<9u) { uint b = o+7+((t-5u)>>1)*4u; tris[v] = ((t-5u)&1u)!=0 ? uint3(b+3,b+2,b+1) : uint3(b,b+1,b+2); }
            else { uint k = t-9u; tris[v] = uint3(o+15,o+16+k,o+16+(k+1)%12u); }
        }
    }
}
