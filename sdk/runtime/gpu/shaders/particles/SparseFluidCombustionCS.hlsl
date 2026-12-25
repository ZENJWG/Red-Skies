// the first guess set right, then what happens in each cell: the sources' fuel and heat, the fuel burning (heat, soot
// and gas that swells), the heat rising and radiated away, the smoke thinning, the eddies kept turning, the wind
[numthreads(8,8,8)]
void csfreact(uint3 g : SV_GroupID, uint3 c0 : SV_GroupThreadID) {
    uint d;
    int3 b = FBrickAt(fbricks[g.x],d);
    int3 c = int3(c0)+1, at = int3(FAtlasOf(g.x))+c;
    float h = fgrid[d], dt = fgrid.z, k = dt/h;
    float3 p = float3(b*8+int3(c0))+.5, wp = p*h;
    float4 s = fstr.Load(int4(at,0)), v = fvtr.Load(int4(at,0)), so, vo, sb = s, vb = v;
    FOld(d,p,so,vo);
    float3 u;
    if (FFindN(d,p+v.xyz*k,u)) sb = fstr.SampleLevel(flin,u,0), vb = fvtr.SampleLevel(flin,u,0);
    else sb = so, vb = vo;
    // held between the values round where it came from
    float3 q = p-v.xyz*k, qb = floor(q-.5)+.5;
    float4 s0 = 1e9, s1 = -1e9, v0 = 1e9, v1 = -1e9;
    [unroll] for (uint i=0;i<4;++i) {
        float4 a, e;
        FOld(d,qb+float3(i==1||i==2 ? 1 : 0,i==1||i==3 ? 1 : 0,i>=2 ? 1 : 0),a,e);
        s0 = min(s0,a), s1 = max(s1,a), v0 = min(v0,e), v1 = max(v1,e);
    }
    s0 = min(s0,s), s1 = max(s1,s), v0 = min(v0,v), v1 = max(v1,v);
    s = clamp(s+.5*(so-sb),s0,s1);
    v = clamp(v+.5*(vo-vb),v0,v1);
    s = max(s,0);
    // the sources
    [loop] for (uint n=0;n<(uint)fset.w;++n) {
        FSrc f = fsrc[n];
        float3 r = wp-f.pos;
        float l = length(r);
        if (l>=f.r*1.3) continue;
        if (f.push>0) {
            // an aircraft's wash: the air behind it dragged along and turned by its propeller
            float a = saturate(1.3-l/f.r);
            float3 ax = normalize(f.vel+float3(0,1e-4,0));
            v.xyz += (f.vel*.5+cross(ax,r/f.r)*length(f.vel)*.6-v.xyz)*saturate(a*f.push*dt);
            continue;
        }
        if (f.domain!=d) continue;
        // (torn by noise: a clean ball burned as a clean ball)
        float lump = FNoise(wp*2.6/f.r+f.seed)*.55+FNoise(wp*6.3/f.r+f.seed*1.7)*.45;
        lump = saturate((lump-.5)*2.2+.5);
        float a = saturate((1.05-l/f.r+(lump-.5)*1.5)*3);
        if (a<=0) continue;
        float e = saturate(a*dt*14);
        s.x = max(s.x,f.soot*a), s.y = lerp(s.y,max(s.y,f.heat*(.45+.9*lump)),e), s.z = lerp(s.z,max(s.z,f.fuel*a*(.3+1.4*lump)),e);
        float3 dir = r/max(l,1e-3);
        v.xyz = lerp(v.xyz,f.vel+dir*f.burst*(.4+1.2*lump),e);
    }
    // burning: where it is hot enough
    float burn = min(s.z,fburn.x*dt*smoothstep(.12,.35,s.y)*(.25+s.z));
    s.z -= burn;
    s.y += burn*fburn.y;
    s.x += burn*fburn.z;
    // radiated away by the fourth power: white heat gone at once, the dull red lingering
    s.y /= pow(1+3*fcool.x*dt*s.y*s.y*s.y,1./3.);
    s.y *= exp(-fcool.y*dt);
    s.x *= exp(-fcool.z*dt);
    // (its last trace gone, and its brick with it)
    s.x = max(s.x-flow.y*dt,0), s.y = max(s.y-.05*dt,0);
    s.z *= exp(-.4*dt);
    s.w = lerp(s.w*exp(-7*dt),burn/max(dt,1e-4),.5);
    // rising by its heat, a little held down by its soot
    v.y += (fset.x*min(s.y,1.6)-.6*min(s.x,2.))*dt;
    // the eddies the grid would lose, turned back in
    float4 w = fcr.Load(int4(at,0));
    float3 gr = float3(fcr.Load(int4(at+int3(1,0,0),0)).w-fcr.Load(int4(at-int3(1,0,0),0)).w,
                       fcr.Load(int4(at+int3(0,1,0),0)).w-fcr.Load(int4(at-int3(0,1,0),0)).w,
                       fcr.Load(int4(at+int3(0,0,1),0)).w-fcr.Load(int4(at-int3(0,0,1),0)).w);
    float held = saturate(s.x*3+s.y*2);
    v.xyz += cross(gr/max(length(gr),1e-4),w.xyz)*fset.y*dt*held*4;
    // the wind takes hold of it slowly
    v.xyz = lerp(FAir().xyz,v.xyz,exp(-fcool.w*dt));
    float sp = length(v.xyz), top = 3.5*h/dt;
    if (sp>top) v.xyz *= top/sp;
    v.xyz = FAgainst(wp,v.xyz,h);
    if (wp.y<fair.w) s = 0, v = 0;
    if (any(!isfinite(s)) || any(!isfinite(v))) s = 0, v = FAir();
    fsn[at] = s, fvn[at] = v;
}
