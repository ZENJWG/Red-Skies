// all of it carried along by its own motion: MacCormack's scheme (a step back for the first guess, a step forward from
// that to measure what was smeared, half of it given back, held to the values it came from): the billows stay crisp
// where the plain scheme had blurred them away in a second
void FOld(uint d, float3 g, out float4 s, out float4 v) {
    float3 u;
    if (FFind(ftabo,floo,d,g,u)) s = fso.SampleLevel(flin,u,0), v = fvo.SampleLevel(flin,u,0);
    else s = 0, v = FAir();
}
[numthreads(10,10,10)]
void csfadvect(uint3 g : SV_GroupID, uint3 c : SV_GroupThreadID) {
    uint d;
    int3 b = FBrickAt(fbricks[g.x],d);
    float3 p = float3(b*8+int3(c)-1)+.5;
    float k = fgrid.z/fgrid[d];
    float4 s, v, s1, v1;
    FOld(d,p,s,v);
    // (the way back by its middle)
    FOld(d,p-v.xyz*k*.5,s1,v1);
    FOld(d,p-v1.xyz*k,s,v);
    uint3 at = FAtlasOf(g.x)+c;
    fst[at] = s, fvt[at] = v;
}
// the curl of the motion, for the vorticity confinement
[numthreads(10,10,10)]
void csfcurl(uint3 g : SV_GroupID, uint3 c : SV_GroupThreadID) {
    int3 at = int3(FAtlasOf(g.x)), hi = min(int3(c)+1,9), lo = max(int3(c)-1,0);
    float3 q = 1./float3(hi-lo);
    float3 dx = (fvtr.Load(int4(at+int3(hi.x,c.yz),0)).xyz-fvtr.Load(int4(at+int3(lo.x,c.yz),0)).xyz)*q.x;
    float3 dy = (fvtr.Load(int4(at+int3(c.x,hi.y,c.z),0)).xyz-fvtr.Load(int4(at+int3(c.x,lo.y,c.z),0)).xyz)*q.y;
    float3 dz = (fvtr.Load(int4(at+int3(c.xy,hi.z),0)).xyz-fvtr.Load(int4(at+int3(c.xy,lo.z),0)).xyz)*q.z;
    float3 w = float3(dy.z-dz.y,dz.x-dx.z,dx.y-dy.x);
    fcn[at+c] = float4(w,length(w));
}
