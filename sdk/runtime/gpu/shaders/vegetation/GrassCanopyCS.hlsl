// The vegetation's shadow on itself, kept in the bending's grid: how much sun reaches the roots of each texel (x) and
// how high it stands there (y). From each texel a few steps toward the sun over the ground and the canopy on it: what
// stands higher than the ray shades it. No blade is in any shadow map or acceleration structure; the scene's ray traced
// shadows fall on the blades as on anything drawn.
RWTexture2DArray<float2> canopyout : register(u12);
float CanopyHeight(Ground g, float2 xz, bool clumps) {
    float h = kindc[0].y*kindc[0].w*.8*saturate(g.cov.x*1.4*fieldc.w)*FieldShare(g.n.y);
    if (clumps) { Clump c = ClumpAt(xz); h *= ClumpHeight(c)*lerp(.55,1,smoothstep(0.,.5,c.edge)); }
    return h;
}
[numthreads(8,8,1)]
void cscanopy(uint3 id : SV_DispatchThreadID) {
    uint L = karg;
    float tx = SimTexel(L);
    int2 c = SimCell(id.xy,eye.xz,tx);
    float2 xz = (float2(c)+.5)*tx;
    Ground g;
    uint fl = 1+2*L;
    if (!FieldFrom(xz,fl,g)) { canopyout[uint3(id.xy,L)] = float2(1,0); return; }
    float mine = CanopyHeight(g,xz,L==0);
    float lit = 1;
    if (sun.y>.02 && kindc[0].w>0) {
        float2 dir = normalize(sun.xz+1e-5);
        float rise = min(sun.y/max(length(sun.xz),1e-3),20.);
        // as far as the tallest grass could shade
        float reach = min(kindc[0].y*1.7/rise,tx*24), step_ = max(reach/8,tx*.75);
        [loop] for (uint k=1; k<=8u; ++k) {
            float s = (k-.35)*step_;
            if (s>reach*1.2) break;
            Ground q;
            float2 at = xz+dir*s;
            if (!FieldFrom(at,fl,q)) break;
            float top = q.h+CanopyHeight(q,at,L==0), ray = g.h+.12*mine+s*rise;
            lit = min(lit,1-saturate((top-ray)/(.45*kindc[0].y+.02))*saturate(q.cov.x*2)*.85);
        }
    }
    canopyout[uint3(id.xy,L)] = float2(lit,saturate(mine/max(kindc[0].y*2,.01)));
}
