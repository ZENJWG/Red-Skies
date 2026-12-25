// A shrub: six stems spreading from its foot and a hundred and forty leaves about their ends, in three groups of at most
// 234 vertices and 126 triangles. Smaller on the screen its leaves are fewer and larger (its last two groups empty)
groupshared Curve gc[1];
V Stem(Curve c, uint b, float t, float side, out float3 P) {
    float4 r = Hash01(uint4(asuint(c.p0.x),asuint(c.p0.z),b,72u));
    float a = (b+r.x)*(6.2831853/6);
    float3 F = cross(c.S,c.U), D = c.S*cos(a)+F*sin(a);
    float L = c.h*(.7+.5*r.y);
    P = D*(L*.55*(t*.6+t*t*.4))+c.U*(L*(t-.18*t*t));
    float3 sway = (c.p3-c.p0-c.U*dot(c.p3-c.p0,c.U))*(t*t*.25);
#ifdef MOTION
    float3 Q0 = P+(c.q3-c.q0-c.U*dot(c.q3-c.q0,c.U))*(t*t*.25);
#endif
    P += sway;
    float width = c.h*.022*(1-.7*t), solid = max(width,c.pixel), drawn = solid+2*c.pixel;
    float3 view = normalize(eye.xyz-c.p0), W = normalize(cross(view,D*.55+c.U));
    float e = side*.5;
#ifdef MOTION
    float3 Q = c.q0+Q0+W*(drawn*e);
#endif
    return VERT(c.p0+P+W*(drawn*e),Q,normalize(view+W*side*.6),float4(drawn*e/c.pixel,solid*.5/c.pixel,width/solid,t*.6),c.at,P_WOOD);
}
V LeafV(Curve c, uint l, uint k, uint most) {
    float4 r = Hash01(uint4(asuint(c.p0.x),asuint(c.p0.z),l,73u)), r2 = Hash01(uint4(asuint(c.p0.x),asuint(c.p0.z),l,74u));
    float t = .30+.72*sqrt(r.x);
    float3 P;
    V s = Stem(c,l%6u,t,0,P);
    float3 d = normalize(r2.xyz*2-1+c.U*.5+1e-4), out_ = normalize(P-c.U*dot(P,c.U)+1e-4);
    d = normalize(d+out_*.6);
    float L = c.h*(.105+.05*r.y)*sqrt(140.0/most);
    P += (r2.yzw*2-1)*c.h*float3(.17,.13,.17);
    float3 W = normalize(cross(d,r2.zxy*2-1+1e-4)), N = cross(W,d);
    float2 at = k==0 ? float2(-1,0) : k==1 ? float2(1,0) : k==2 ? float2(-1,1) : float2(1,1);
    float3 o = P+d*(at.y*L)+W*(at.x*L*.34);
    // its light is the shrub's round shape's as much as its own
    float3 round_ = normalize(P-c.U*c.h*.35+1e-4);
    float3 n = normalize(round_+N*(dot(N,round_)<0 ? -.6 : .6)+W*at.x*.25);
    float3 sw = (c.p3-c.p0-c.U*dot(c.p3-c.p0,c.U))*(t*t*.25);
#ifdef MOTION
    float3 Q = c.q0+o-sw+(c.q3-c.q0-c.U*dot(c.q3-c.q0,c.U))*(t*t*.25);
#endif
    return VERT(c.p0+o,Q,n,float4(at,0,saturate(.12+.45*dot(P,c.U)/c.h+.75*length(P-c.U*c.h*.42)/c.h)),c.at,P_LEAF);
}
[outputtopology("triangle")]
[numthreads(117,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices V verts[234], out indices uint3 tris[126]) {
    uint n, third = gid%3u, at = ListOf(gid/3u,1,n);
    if (n>0 && tid==0) gc[0] = CurveOf(lists[at]);
    GroupMemoryBarrierWithGroupSync();
    // its leaves in all; this group's of them, after its stems in the first
    uint all_ = 0, leaves = 0, stems = third==0 ? 6u : 0u;
    if (n>0) {
        all_ = (uint)clamp(gc[0].h/gc[0].pixel*1.1,12.,140.);
        uint from = third==0 ? 0u : third==1u ? 44u : 92u, most = third==0 ? 44u : 48u;
        leaves = all_>from ? min(all_-from,most) : 0u;
    }
    if (leaves==0) n = 0;
    const uint sv = stems*7u, st = stems*5u, first = third==0 ? 0u : third==1u ? 44u : 92u;
    SetMeshOutputCounts(n*(sv+leaves*4),n*(st+leaves*2));
    if (n==0) return;
    [unroll] for (uint r=0; r<2; ++r) {
        uint v = tid+117*r;
        if (v<sv) {
            uint q = v%7u;
            float3 P;
            verts[v] = Stem(gc[0],v/7u,(q>>1)/3.0,q==6u ? 0. : (q&1u)!=0 ? 1. : -1.,P);
        } else if (v<sv+leaves*4) verts[v] = LeafV(gc[0],first+((v-sv)>>2),(v-sv)&3u,all_);
        if (v<st) {
            uint t = v%5u, o = v/5u*7u+(t>>1)*2u;
            tris[v] = t==4u ? uint3(o,o+1,o+2) : (t&1u)!=0 ? uint3(o+3,o+2,o+1) : uint3(o,o+1,o+2);
        } else if (v<st+leaves*2) {
            uint o = sv+((v-st)>>1)*4u;
            tris[v] = ((v-st)&1u)!=0 ? uint3(o+3,o+2,o+1) : uint3(o,o+1,o+2);
        }
    }
}
