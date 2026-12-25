// a grass clipping's colour kept in the particle (pad: 8 bits a channel as a whole number, exact in a float)
float PackTint(float3 c) { uint3 u = uint3(saturate(c)*255+.5); return float(u.r*65536+u.g*256+u.b); }
float3 UnpackTint(float f) { uint u = (uint)f; return float3((u>>16)&255u,(u>>8)&255u,u&255u)/255.0; }
uint4 Pcg4(uint4 v) {
    v = v*1664525u+1013904223u;
    v.x += v.y*v.w; v.y += v.z*v.x; v.z += v.x*v.y; v.w += v.y*v.z;
    v ^= v>>16u;
    v.x += v.y*v.w; v.y += v.z*v.x; v.z += v.x*v.y; v.w += v.y*v.z;
    return v;
}
float4 Hash01(uint4 v) { return float4(Pcg4(v)>>8)*(1.0/16777216.0); }
float4 ToClip(float3 p) {
    return float4(dot(vp[0],float4(p,1)),dot(vp[1],float4(p,1)),dot(vp[2],float4(p,1)),dot(vp[3],float4(p,1)));
}
float3 Unproject(float2 ndc, float d) {
    float4 h = float4(ndc,1-d,1);
    float4 w = float4(dot(inv[0],h),dot(inv[1],h),dot(inv[2],h),dot(inv[3],h));
    return w.xyz/w.w;
}
// value noise and its sum of octaves: the smoke's and the fire's detail, the air's turbulence
// (its corners' values: the lattice point folded into one number by odd constants, the same for all eight corners
// but for a constant each, then mixed (lowbias32), four corners at a time. Hashed one by one with Pcg4, of which three
// of the four results were thrown away, the noise had been most of the volumes' cost, an explosion's smoke dropping
// the frame rate to 15 fps)
uint4 LowBias4(uint4 x) {
    x ^= x>>16u; x *= 0x7feb352du;
    x ^= x>>15u; x *= 0x846ca68bu;
    return x^(x>>16u);
}
float Noise3(float3 p) {
    float3 i = floor(p), f = frac(p);
    f = f*f*(3-2*f);
    int3 ci = int3(i);
    const uint KX = 0x8da6b343u, KY = 0xd8163841u, KZ = 0xcb1ab31fu;
    uint L = uint(ci.x)*KX+uint(ci.y)*KY+uint(ci.z)*KZ;
    uint4 lo = uint4(L,L+KX,L+KY,L+KX+KY);
    float4 a = float4(LowBias4(lo)>>8u)*(1.0/16777216.0);
    float4 b = float4(LowBias4(lo+KZ)>>8u)*(1.0/16777216.0);
    float4 m = lerp(a,b,f.z);
    return lerp(lerp(m.x,m.y,f.x),lerp(m.z,m.w,f.x),f.y);
}
float Fbm(float3 p) { return Noise3(p)*.55+Noise3(p*2.03+17.1)*.3+Noise3(p*4.1+31.7)*.15; }
// the colour of what glows at temperature T kelvin (a fit of the blackbody's, 1000 to 12000 K), red brought to 1
float3 Blackbody(float T) {
    float t = clamp(T,1000.,12000.)/100.;
    float r = t<=66 ? 1 : saturate(1.292936*pow(max(t-60,1.),-.1332047592));
    float g = t<=66 ? saturate(.3900815788*log(t)-.6318414438) : saturate(1.129890861*pow(max(t-60,1.),-.0755148492));
    float b = t>=66 ? 1 : t<=19 ? 0 : saturate(.5432067891*log(t-10)-1.19625408914);
    return float3(r,g,b);
}
// a puff's billows over its quad (loc -1 to 1): warped octaves, drifting slowly with its age, so the edge breaks into
// rounded lumps and the inside into thick and thin, never one smooth ball. 0 to 1, about .5 on average
float Billow(float2 loc, float seed, float age) {
    float3 p = float3(loc*2.3,seed*17.3+age*.18);
    float2 w = float2(Noise3(p*1.2+5.1),Noise3(p*1.2+9.7))-.5;
    p.xy += w*1.1;
    return Noise3(p*1.5)*.5+Noise3(p*3.1+11.3)*.3+Noise3(p*6.3+23.9)*.2;
}
// a captured puff's smoke at p in its sphere (radius 1; x, y on its quad, z along the view): cauliflower billows (domain
// warped octaves, churning slowly), thinning out to the sphere's edge and eroded there into wisps by a fine detail
// octave. detail 0: the billows alone (the light's march). 0 to 1
// np: where in the noise (the flames' rising through it), p where in the sphere
float SmokeDensityAt(float3 p, float3 np, float seed, float t, bool detail) {
    float3 q = np*1.7+float3(0,-t*.05,seed*17.3);
    float4 a = puffa.SampleLevel(wrap,q/kNoiseA,0);
    float3 w = a.xyz-.5;
    q += w*.95;
    // (the sphere's own edge warped by the same swirl, and a fourth finer octave: a big puff had kept a round outline,
    // its few large lumps smooth balls)
    float r = length(p+w*.6);
    // (nothing there whatever the small billows, at most .26, add)
    float d = (1-r)*1.5+(a.w-.5)*2.2-.16;
    if (d<=-.572) return 0;
    float2 h = puffb.SampleLevel(wrap,q/kNoiseB,0);
    d = saturate(d+h.x*2.2);
    if (detail) d = saturate(d-h.y*.65*(1-saturate(d*1.3)));
    return d;
}
float SmokeDensity(float3 p, float seed, float t, bool detail) { return SmokeDensityAt(p,p,seed,t,detail); }
// a particle's size over its life (0 to 1) against its size at birth: it swells out (grow) over its first 45%, then
// shrinks by more than half as it thins and goes, never lingering at its largest
float PuffScale(float life, float grow) {
    return (1+grow*smoothstep(0.,.45,life))*(1-.6*smoothstep(.45,1.,life));
}
// a particle's size now: a puff swells and thins (PuffScale); a fragment, leaf, ash flake or grain keeps its size
// (grow is its tumble), shrinking away in its last moments
float SizeNow(float size, uint fam, float life, float grow) {
    uint t = fam&0xFFu;
    if ((fam&P_GAME)!=0) return size*(1+grow*(1-(1-life)*(1-life)));  // to its own end size, most of it early
    if (t==17u || t==18u || t==19u || t==20u) return size*(1-smoothstep(.85,1.,life));
    if (t==21u) return size*(1+.8*sqrt(life));  // foam spreading on the water
    return size*PuffScale(life,grow);
}
// how much of a puff is at loc: its sphere's thickness eaten from the edge by its billows
float PuffDensity(float2 loc, float seed, float age, out float n) {
    float r2 = dot(loc,loc);
    n = Billow(loc,seed,age);
    float th = sqrt(saturate(1-r2));
    return saturate((th*.85+(n-.5)*1.5-.12-.25*r2)*2.2);
}
// a volume's march offset at a pixel, 0 to 1: turning with the frame (lim.w, particle_temporal) so that its noise is
// accumulated over frames (by the upscaler before it, by the blended layer's history after it), else def
float MarchOffset(float2 px, float def) {
    if (lim.w<=0) return def;
    float2 q = px+5.588238*lim.w;
    return frac(52.9829189*frac(dot(q,float2(.06711056,.00583715))));
}
// the scene's depth (reversed) under a target pixel, as a distance from the camera
float SceneDist(float2 px) {
    int2 t = clamp(int2(px*dsz.xy),int2(0,0),int2(dsz.zw)-1);
    float d = depth.Load(int3(t,0));
    if (d<=0) return 1e9;
    float2 ndc = float2(px.x*scr.z*2-1,1-px.y*scr.w*2);
    return length(Unproject(ndc,d)-eye.xyz);
}
// the transmittance in front of depth z (-1 to 1) from the absorbance b0 and its four power moments bm (the sums of
// absorbance times z, z^2, z^3, z^4): the Hamburger four moment reconstruction of Muenstermann, Krumpen, Klein and
// Peters, "Moment-Based Order-Independent Transparency" (2018), biased against the float sums' rounding, a quarter of
// the fragment's own absorbance counted in front of it
float MomentT(float b0, float4 bm, float z) {
    if (!(b0>1e-4)) return 1;
    float4 b = lerp(bm/b0,float4(0,.375,0,.375),3e-6);
    float L21D11 = mad(-b.x,b.y,b.z);
    float D11 = max(mad(-b.x,b.x,b.y),1e-9);
    float InvD11 = 1/D11;
    float L21 = L21D11*InvD11;
    float D22 = max(mad(-L21D11,L21,mad(-b.y,b.y,b.w)),1e-9);
    float3 c = float3(1,z,z*z);
    c.y -= b.x;
    c.z -= b.y+L21*c.y;
    c.y *= InvD11;
    c.z /= D22;
    c.y -= L21*c.z;
    c.x -= dot(c.yz,b.xy);
    float p = c.y/c.z, q = c.x/c.z;
    float r = sqrt(max(p*p*.25-q,0));
    float z1 = -p*.5-r, z2 = -p*.5+r;
    float f0 = .25, f1 = z1<z ? 1 : 0, f2 = z2<z ? 1 : 0;
    float f01 = (f1-f0)/(z1-z), f12 = (f2-f1)/(z2-z1), f012 = (f12-f01)/(z2-z);
    float3 poly;
    poly.x = f012;
    poly.y = poly.x;
    poly.x = f01-poly.x*z1;
    poly.z = poly.y;
    poly.y = poly.x-poly.y*z;
    poly.x = f0-poly.x*z;
    // (the absorbance taken as at most 8, the cover all but whole: through a very dense volume, a rocket's spray off
    // the sea or an airship's smoke column, it ran to hundreds or thousands, the smallest error in the share in front
    // of a fragment hid even the front ones, and the resolve, its colour brought to a cover nothing had given, drew it
    // black inside a white rim. Higher (32) the black patches came back)
    float bc = min(b0,8.);
    float T = exp(-bc*(poly.x+dot(b.xy,poly.yz)));
    return isfinite(T) ? saturate(T) : exp(-bc*.5);
}
// a place's warped depth for the moments, -1 to 1: along the light in the sun's pass, else the log of its distance
float MomentZ(float3 wp) {
    if (mom.w>.5) return saturate(dot(wp-eye.xyz,-sun.xyz)*mom.x)*2-1;
    return saturate(log(max(length(wp-eye.xyz),mom.y)/mom.y)*mom.x)*2-1;
}
// the sun's light left at wp after the smoke and soot between it and the sun (the sun's moment shadow map); 1 outside
// the radius of the particle being lit (psquad, psgpu): the map's depths are each puff's card, flat through its middle,
// so a puff's own card would cut it in two along a straight line (lit before it, in shadow behind it). Its depth is
// read from in front of its own card, toward the sun, and averaged over three depths so neighbours' cards shade
// softly, not with an edge; its own shading inside is PuffMarch's
static float g_sun_r = 0;
float SunT(float3 wp) {
    if (mom.z<.5 || mom.w>.5) return 1;
    float4 h = float4(wp,1);
    float3 c = float3(dot(shm[0],h),dot(shm[1],h),dot(shm[2],h));
    float2 uv = float2(c.x*.5+.5,.5-c.y*.5);
    if (any(uv<0) || any(uv>1)) return 1;
    // fading to unshadowed toward the map's border: no straight edge where it ends
    float2 e = min(uv,1-uv);
    float edge = saturate(min(e.x,e.y)*12);
    float b0 = sb0.SampleLevel(lin,uv,0).r;
    float4 bm = sbm.SampleLevel(lin,uv,0);
    float3 sn = sun.xyz*max(g_sun_r,0);
    float T = 0;
    [unroll] for (int k=1; k<=3; ++k) {
        float z = dot(shm[2],float4(wp+sn*(.4*k),1));
        T += MomentT(b0,bm,saturate(z)*2-1);
    }
    return lerp(1,T/3,edge);
}
// the light on a particle at wp: the sky's from above, the sun's through it (forward scattering toward the sun:
// smoke glows when the sun is behind it), shade its self shadowing (1 lit), and the effects' lights near it
float HG(float c, float g) { float g2 = g*g; return (1-g2)/(12.566*pow(max(1+g2-2*g*c,1e-4),1.5)); }
float3 Lit(float3 wp, float3 n, float shade) {
    if (sun.w<.5) return amb.rgb*.6+suncol.rgb*.55;
    float3 V = normalize(wp-eye.xyz);
    // two lobes: forward (the silver lining with the sun behind it) and a weak back scatter; the sun's light through the
    // whole cloud (SunT), with a share of it scattered many times over (its square root: Wrenninge's octaves, roughly)
    float cv = dot(V,sun.xyz);
    float ph = lerp(HG(cv,-.2),HG(cv,.6),.7)*8.0;
    float ts = SunT(wp);
    ts = lerp(ts,sqrt(ts),.3);
    float3 c = amb.rgb*(.55+.45*saturate(n.y*.5+.5))+suncol.rgb*shade*ts*(.35+ph);
    [unroll] for (uint i=0;i<8;++i) {
        float4 L = lights[2*i];
        if (L.w<=0) continue;
        float d = length(L.xyz-wp);
        float a = saturate(1-d/L.w);
        c += lights[2*i+1].rgb*a*a;
    }
    return c;
}
// fog toward the far distance, as the world's (none in the sun's pass)
float Fog(float d) { return amb.w>0 && mom.w<.5 ? saturate(1-d/amb.w*.85) : 1; }
// a puff's volume marched along the view through its sphere (radius 1, loc on its quad, th its half thickness there),
// front to back: its cover, the share of the sun's light its steps keep after its own smoke toward the sun (lit; sl the
// sun in the puff's axes), and the cover's mean height in it
// (smoke and dust gathered part way into billows, firm 0 to 1: the thin smoke between them thinned and their bodies
// made denser. Spread thin as it was, a puff's billows averaged out along the view and what showed was its sphere's
// thickness, a soft round ball; gathered all the way (and 2.5 times as dense) each was a hard edged card. Spray and
// mist stay soft: firm 0)
float PuffBillows(float d, float firm) { return lerp(d,pow(saturate((d-.15)/.55),1.2),firm); }
// the game's own puffs (smoke, dust, mist, spray), redrawn as volumes: their quads drawn this many times the game's
// (vsquad), so their billows reach past the sphere the game's quad holds (the smoke's edge warped out to about 1.4,
// kReach at most) and a plane's wake can swirl them up to kSwirl aside without the sphere they are marched in
// cutting them. At 1.6 the wake pushed a puff into its sphere's edge, sliced along a hard round arc: domes and
// crescents of smoke beside a passing plane
static const float kSpill = 3.0;
static const float kReach = 1.75;
static const float kSwirl = kSpill-kReach;
// the depth and soft edge a puff's sphere had at 1.6 (its depth for the blend, its softening against the scene)
static const float kSpillDepth = 1.6;
