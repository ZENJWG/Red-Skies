VO vsmesh(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    VO o = (VO)0;
    uint cap = (uint)sim.y;
    P p = Unpack(rparts[rlists[2*cap+iid]]);
    uint t = p.fam&0xFFu, m = MaterialOf(p.fam);
    float life = saturate(p.age/max(p.life,1e-3));
    float sz = SizeNow(p.size,p.fam,life,p.grow);
    // the triangle: 0 to 5 the top fan (pole 6), 6 to 11 the bottom (pole 7)
    uint tri = vid/3u, cn = vid%3u, k = tri%6u, k1 = (k+1u)%6u;
    bool top = tri<6u;
    float3 A = MeshCorner(top ? 6u : 7u,p.seed,m), B = MeshCorner(top ? k : k1,p.seed,m), C = MeshCorner(top ? k1 : k,p.seed,m);
    float3 n = normalize(cross(B-A,C-A));
    if (dot(n,A+B+C)<0) n = -n;
    float3 v = cn==0u ? A : cn==1u ? B : C;
    // its tumble: about an axis of its own by grow
    float3 ax = normalize(Hash01(uint4(asuint(p.seed),9u,m,85u)).xyz-.5+1e-3);
    float an = p.grow+p.seed*6.2831853, ca = cos(an), sa = sin(an);
    v = v*ca+cross(ax,v)*sa+ax*dot(ax,v)*(1-ca);
    n = n*ca+cross(ax,n)*sa+ax*dot(ax,n)*(1-ca);
    o.wp = p.pos+v*sz;
    float4 q = ToClip(o.wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.col = float4(n,1);
    o.par = float4(float(t),life,sz,p.seed);
    o.info = p.fam;
    o.mv = (p.fam&P_REST)!=0 ? 0 : p.vel;
    return o;
}
float4 psmesh(VO i) : SV_Target {
    float dist = length(i.wp-eye.xyz);
    // (without the frame's depth bound: behind what the frame shows, hidden)
#ifdef MESH_SCENE_TEST
    if (dist>SceneDist(i.pos.xy)+.05) discard;
#endif
    uint m = MaterialOf(i.info);
    float life = i.par.y;
    float3 n = normalize(i.col.xyz);
    float3 V = normalize(eye.xyz-i.wp);
    if (dot(n,V)<0) n = -n;
    float3 albedo = MaterialTint(m);
    float rough = m==M_METAL ? .38 : m==M_GLASS ? .05 : m==M_WOOD ? .8 : .9;
    float metal = m==M_METAL || m==M_NONE ? 1 : 0;
    if (m==M_NONE) albedo = float3(.5,.48,.46), rough = .45;  // a blast's fragment: scorched metal
    if (m==M_GLASS) albedo = float3(.04,.05,.05);
    // its own darker scorch where it burned
    bool burning = (i.info&P_BURNING)!=0;
    if (burning) albedo *= .45;
    float ndl = saturate(dot(n,sun.xyz));
    float3 lit = Lit(i.wp,n,ndl);
    float3 diff = albedo*(1-metal)*lit;
    // specular: a normalised Blinn-Phong lobe by roughness, Schlick's Fresnel; the sky reflected the same way
    float3 H = normalize(sun.xyz+V);
    float sp = exp2(10*(1-rough)+1);
    float3 F0 = metal>.5 ? albedo : float3(.04,.04,.04)*(m==M_GLASS ? 2 : 1);
    float fv = pow(1-saturate(dot(n,V)),5);
    float3 F = F0+(1-F0)*fv;
    float3 spec = sun.w>.5 ? F*pow(saturate(dot(n,H)),sp)*(sp+8)/25.13*suncol.rgb*ndl*SunT(i.wp) : 0;
    float3 env = F*amb.rgb*lerp(1.2,.35,rough)*(m==M_GLASS ? 2.2 : 1);
    float3 c = diff+spec+env;
    // burning: glowing as hot metal or embers do, cooling over the first half of its flight
    if (burning) c += Blackbody(lerp(1700.,850.,saturate(life*2)))*pow(1-saturate(life*2),1.5)*1.6;
    float a = Fog(dist);
    return float4(pow(saturate(c),1/2.2),a);
}
float4 psmeshmv(VO i) : SV_Target {
    return EffectMotion(i.pos,i.wp,i.mv,1);
}

// the wreckage panels (gpu/debris_physx.h: PhysX bodies, broken apart by Blast): world space triangles the CPU writes
// each frame, 3 float4 a vertex in t11 (place, heat; normal, seed, plus 2 on a broken edge's face; velocity). Scorched sheet
// metal lit as psmesh lights a fragment, sooted in patches, its torn edges glowing while it is hot; written to the
// depth where the frame's depth is this target's (else tested against it here)
VO vspanel(uint vid : SV_VertexID) {
    VO o = (VO)0;
    float4 a = rtrails[3*vid], b = rtrails[3*vid+1], c = rtrails[3*vid+2];
    o.wp = a.xyz;
    o.mv = c.xyz;
    float4 q = ToClip(o.wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.col = float4(b.xyz,1);
    o.par = float4(a.w,b.w,0,0);
    return o;
}
float4 pspanel(VO i) : SV_Target {
    float dist = length(i.wp-eye.xyz);
#ifdef MESH_SCENE_TEST
    if (dist>SceneDist(i.pos.xy)+.05) discard;
#endif
    float3 n = normalize(i.col.xyz);
    float3 V = normalize(eye.xyz-i.wp);
    if (dot(n,V)<0) n = -n;
    float heat = saturate(i.par.x), seed = frac(i.par.y);
    bool edge = i.par.y>=2;
    // soot in patches over bare grey metal (blacker where it burned and on the torn edges)
    float3 w = i.wp*1.7+seed*31;
    float soot = saturate(.5+.35*sin(w.x+1.3*sin(w.z*1.9))*sin(w.z*1.4+w.y*1.1)+.15*sin(w.x*5.3+w.y*4.1));
    float3 albedo = float3(.46,.44,.42)*lerp(1,.22,saturate(soot*.7+heat*.4+(edge ? .3 : 0)));
    float rough = lerp(.35,.85,soot);
    float ndl = saturate(dot(n,sun.xyz));
    float3 lit = Lit(i.wp,n,ndl);
    float3 H = normalize(sun.xyz+V);
    float sp = exp2(10*(1-rough)+1);
    float fv = pow(1-saturate(dot(n,V)),5);
    float3 F = albedo+(1-albedo)*fv;
    float3 spec = sun.w>.5 ? F*pow(saturate(dot(n,H)),sp)*(sp+8)/25.13*suncol.rgb*ndl*SunT(i.wp) : 0;
    float3 env = F*amb.rgb*lerp(1.2,.35,rough);
    float3 c = albedo*.15*lit+spec+env;
    // hot: glowing as hot metal does, its broken edges most
    if (heat>.01) c += Blackbody(lerp(800.,1500.,heat))*heat*heat*(edge ? 1.6 : .5);
    return float4(pow(saturate(c),1/2.2),Fog(dist));
}
// their motion for the upscaler and the frame generator (EffectsMotion): each vertex's own (the body's velocity and
// its turn), over the frame's
float4 pspanelmv(VO i) : SV_Target {
    return EffectMotion(i.pos,i.wp,i.mv,1);
}

// the ribbons: a spark's or ember's trail (its last TRAIL_PTS points, 25 ms apart) as a strip facing the camera,
// tapering and cooling toward its tail, light added
VO vsribbon(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    VO o = (VO)0;
    uint cap = (uint)sim.y;
    P p = Unpack(rparts[rlists[3*cap+iid]]);
    uint b = ((uint)p.pad-1)*(TRAIL_PTS+1);
    float4 h = rtrails[b+TRAIL_PTS];
    uint head = (uint)h.x, n = (uint)h.z;
    uint seg = vid/6u;
    static const float2 kC[6] = {float2(0,-1),float2(1,-1),float2(0,1),float2(0,1),float2(1,-1),float2(1,1)};
    float2 c = kC[vid%6u];
    uint j = min(seg+(uint)c.x,max(n,1u)-1);
    uint j0 = min(seg,max(n,1u)-1), j1 = min(seg+1,max(n,1u)-1);
    float3 P0 = rtrails[b+(head+TRAIL_PTS-j0)%TRAIL_PTS].xyz, P1 = rtrails[b+(head+TRAIL_PTS-j1)%TRAIL_PTS].xyz;
    float3 Pj = rtrails[b+(head+TRAIL_PTS-j)%TRAIL_PTS].xyz;
    float3 dir = P1-P0;
    float3 to = Pj-eye.xyz;
    float3 side = cross(dir,to);
    side = dot(side,side)>1e-10 ? normalize(side) : camr.xyz;
    float along = float(j)/float(TRAIL_PTS-1);
    float life = saturate(p.age/max(p.life,1e-3));
    uint t = p.fam&0xFFu;
    // (an ember's thinner: its glowing core's width, not its halo's)
    float w = p.size*(t==F_EMBER ? .45 : .8)*(1-along*.85);
    o.wp = Pj+side*c.y*w;
    float4 q = ToClip(o.wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.loc = float2(along,c.y);
    o.par = float4(float(t),life,w,p.seed+float(p.fam>>8));
    o.mv = p.vel+p.carry;  // (sparks: their whole motion)
    // (a segment past the trail's points: nothing)
    if (seg+1>=n) o.pos = float4(0,0,-1,1);
    return o;
}
float4 psribbon(VO i) : SV_Target {
    uint t = (uint)i.par.x;
    uint flags = (uint)i.par.w;
    bool hot = (flags&3u)!=0;
    float life = i.par.y, along = i.loc.x;
    float dist = length(i.wp-eye.xyz);
    // an ember's as the ember is drawn (psgpu): its temperature, brightness, flicker and fade, so its trail is its own
    // orange to deep red glow drawn out behind it (it had kept a spark's gold, brighter than the ember, and with its
    // near hard edge each rising ember dragged a lit gold cone)
    float seed = frac(i.par.w);
    float T = (t==F_SPARK ? lerp(hot ? 2700. : 2400.,950.,pow(saturate(life+along*.35),.55))
                          : lerp(hot ? 1700. : 1450.,800.,saturate(life+along*.3)));
    float I = t==F_SPARK ? pow(T/2000.,4)*1.6 : pow(T/1500.,4)*1.6*(.75+.25*sin(eye.w*(11+seed*9)+seed*40));
    float across = exp(-i.loc.y*i.loc.y*(t==F_SPARK ? 3 : 7));
    float fade = t==F_SPARK ? 1-smoothstep(.8,1,life) : sin(3.14159*sqrt(life))*.6;
    float a = across*pow(1-along,1.6)*fade*Fog(dist)*SoftFade(i.pos,dist,i.par.z);
    return float4(Blackbody(T)*I*a,0);
}

