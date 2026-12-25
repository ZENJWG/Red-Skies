// The vegetation's light, on both sides of a thin leaf: the sun on it and through it, the sky, the dark at the roots,
// what the canopy leaves of the sun, a long gloss along the blade, wetness. All of it relative to the ground it stands
// on, whose light the game (and the renderer after it) worked out: a blade is never lit where its ground is not.
struct G { float4 c : SV_Target0; float4 f : SV_Target1; };

// a cut shape's edge: how far inside it a place is, in the shape's own units
float Shape(uint part, float2 a, float salt) {
    float r = length(a);
    if (part==P_PETALS) {
        float n = salt<.35 ? 5. : salt<.6 ? 13. : salt<.8 ? 4. : 6.;
        float th = atan2(a.y,a.x);
        return lerp(.48,.97,pow(abs(cos(th*n*.5)),n>8 ? .7 : .45))-r;
    }
    if (part==P_FROND) {
        float x = abs(a.x), t = saturate(a.y);
        float wide = saturate(min(t*5+.15,(1-t)*1.35));
        float s = frac(t*15-x*.9)*2-1;
        float leaflet = sqrt(saturate(1-s*s))*.9+.1;
        // (leaflets finer than the pixels: the strip they average to)
        float fine = saturate(fwidth(t)*15*1.6-.3);
        return min(wide*.97-x,(lerp(leaflet,.72,fine)-.45)*.6+(.10-x)*(fine<.5 ? 1. : 0.)*step(x,.10)*3);
    }
    if (part==P_LEAF) return (pow(saturate(sin(3.14159*pow(saturate(a.y),.8))),.85)*.95-abs(a.x)-.02)*.5;
    if (part==P_IVY) {
        float th = atan2(a.x,a.y);
        return .60+.32*pow(abs(cos(th*1.5)),1.4)*(abs(th)<2.4 ? 1. : .35)-r;
    }
    return 1;
}
// how much of the pixel it covers: its distance in pixels from the true edge, fully covered a half pixel inside
float Coverage(V i, float salt) {
    uint part = i.id.y;
    if (part==P_BLADE || part==P_WOOD || part==P_HEAD) {
        return saturate(i.a.y-abs(i.a.x)+.5)*i.a.z;
    }
    float s = Shape(part,i.a.xy,salt);
    return saturate(s/max(length(float2(ddx(s),ddy(s))),1e-6)+.5);
}
float Noise(float2 px) {
    float2 q = px+5.588238*float(uint(fadec.y)&63u);
    return frac(52.9829189*frac(dot(q,float2(.06711056,.00583715))));
}
#ifndef MOTION
float3 PetalHue(Inst v, float salt) {
    // of a drift all alike, mostly
    float d = ValueNoise(v.root.xz*.09,65u);
    uint cls = d<.36 ? 0u : d<.5 ? 1u : d<.64 ? 2u : 3u;
    if (salt>.93) cls = 3u-cls;
    return cls==0u ? float3(.95,.93,.86) : cls==1u ? float3(.93,.72,.12) : cls==2u ? float3(.52,.36,.80) : float3(.86,.26,.16);
}
float3 Light(V i, bool front, Inst v) {
    uint k = (v.look>>16)&15u, part = i.id.y;
    Species sp = SpeciesOf(k);
    float4 cw = Unpack8(v.col), m = Unpack8(v.misc), ps = Unpack8(v.pose);
    float t = saturate(i.a.w);
    float3 col = cw.rgb*2, G0 = OctUnpack(v.look);
    bool moss = k==S_MOSS;
    // up the blade: its root's hue to its tip's (the kept colour is that at .72)
    float3 a = lerp(sp.root,sp.tip,smoothstep(0.,1.,t)), b = lerp(sp.root,sp.tip,.72);
    float3 c = ToLin(col*lerp(a/b,1,ps.w));
    float through = sp.through*sun.w*(1-ps.w), L = max(Lum(col),.02);
    if (moss) {
        if (((v.look>>20)&1u)!=0 && t>.6) c = lerp(c,ToLin(float3(1,.76,.86)*L*2.3),.85);
    } else if (part==P_PETALS || (k==S_FLOWER && part==P_BLADE && t>.8 && v.size!=0 && i.a.z<1)) {
        // its petals; the middle's yellow
        float r = part==P_PETALS ? length(i.a.xy) : .7;
        float3 hue = lerp(PetalHue(v,m.w),float3(.93,.70,.12),1-smoothstep(.20,.28,r));
        c = ToLin(hue*L*2.1)*lerp(.75,1.08,saturate(r));
        through = .7*sun.w;
    } else if (part==P_WOOD) {
        c = ToLin(float3(.44,.34,.25)*L*1.5), through = 0;
    } else if (part==P_HEAD) {
        c = ToLin(float3(.45,.27,.14)*L*1.7), through = 0;
    } else if (k==S_STALK && t>.70) {
        c *= float3(1.12,1.0,.72)*1.12;
    } else if (part==P_BLADE) {
        // the midrib and the pale edge a wide one shows from close by
        float x = abs(i.a.x)/max(i.a.y,1e-6);
        float close = saturate(i.a.y*.35-.6);
        c *= 1+close*(.16*(1-smoothstep(.0,.22,x))-.07*smoothstep(.3,.5,x)+.05*smoothstep(.8,1.,x));
    }
    if (part==P_FROND || part==P_LEAF || part==P_IVY) c *= .88+.24*m.z+.12*smoothstep(.12,.0,abs(i.a.x));
    float3 S = sun.xyz, V_ = normalize(eye.xyz-i.p);
    float3 n = normalize(i.n);
    if (dot(n,V_)<0) n = -n;
    // a far blade's own facing is noise: toward its ground's as it thins below a pixel's width
    float small = part==P_BLADE ? 1-smoothstep(.6,2.2,i.a.y*2*i.a.z) : 0;
    n = normalize(lerp(n,normalize(G0+float3(0,.6,0)),small*.75));
    if (moss) n = normalize(lerp(n,G0,.7));
    float3 Ls = ToLin(suncol.rgb), Ln = ToLin(amb.rgb)+.012;
    float gl = saturate(dot(G0,S));
    // the sun over the ground's edge: blades stand clear of ground just turned from it, not of a cliff's far side
    float over = smoothstep(-.35,.10,dot(G0,S))*smoothstep(-.06,.02,S.y);
    float can = lerp(m.x,1,smoothstep(.25,1.,t));
    float vis = over*can;
    float ns = dot(n,S);
    float front_ = saturate((ns+.35)/1.35), back = saturate((-ns+.30)/1.30);
    float seen = pow(saturate(dot(-V_,S)),4);
    float3 lit = Ls*vis*front_;
    // through it: the light it does not reflect, warmer and more saturated
    float3 hueT = lerp(1,float3(1.25,1.18,.42),.75);
    float3 thr = Ls*vis*through*(back*.75+seen*1.1)*hueT*(.45+.55*t);
    // the sky: less of it down among the others
    float ao = moss ? lerp(.55,1.05,t) : lerp(.34,1.08,smoothstep(0.,.75,t));
    if (part==P_FROND || part==P_LEAF || part==P_IVY || part==P_PETALS) ao = lerp(.62,1.05,t);
    float3 sky = Ln*ao*(.72+.28*n.y);
    // the ground's own under the same light. (Whole ground in shadow has a dark colour already: only the ratio counts)
    float3 own = Ls*gl+Ln;
    float3 rel = (lit+thr+sky)/max(Lum(own),.02);
    rel *= lerp(.86,1,smoothstep(0.,.5,t));
    rel = min(rel,2.6);
    float wet = m.y;
    c *= lerp(1,.74,wet*wet);
    float3 r = c*rel;
    // the gloss: a long highlight across the blade (Kajiya and Kay's), sharper when wet
    if (part!=P_PETALS && part!=P_WOOD && !moss) {
        float3 T = normalize(cross(n,cross(float3(0,1,0),n))+1e-4), H = normalize(S+V_);
        float th = dot(T,H), sn = sqrt(saturate(1-th*th));
        float g = pow(sn,lerp(26,110,wet))*saturate(dot(n,H)*1.3)*sp.gloss*lerp(.10,.55,wet)*vis*smoothstep(.15,.7,t);
        r += Ls*g*L*(1-small*.7);
        // and the sky's sheen along it
        r += Ln*pow(1-saturate(dot(n,V_)),4)*.18*sp.gloss*L*t;
    }
    return ToSrgb(r);
}
// the blades' solid pixels: under an upscaler a covered share of them that changes each frame, which it resolves; else
// all that are at least half covered, the rest blended by the soft edges' pass
G psmain(V i, bool front : SV_IsFrontFace) {
    Inst v = inst[i.id.x];
    float fade = (v.look>>24)/255.0, c = Coverage(i,(v.misc>>24)/255.0);
    if (fadec.x>0) { if (sqrt(c)*fade<=.02+.96*Noise(i.pos.xy)) discard; }
    else if (c<.5 || fade<.999) discard;
    G o;
    o.c = float4(saturate(Light(i,front,v)),1);
    o.f = float4(OctUnpack(v.look)*.5+.5,1);
    return o;
}
// the edge passes, after: first the nearest of the soft edges at each pixel found (its depth), then that one blended over
// what is there by its coverage. (All of them blended as they came changed with the order the GPU made them in: a still
// meadow shimmered)
static const float kFaintest = .1;
void psedgez(V i) {
    Inst v = inst[i.id.x];
    if (Coverage(i,(v.misc>>24)/255.0)*((v.look>>24)/255.0)<kFaintest) discard;
}
G psedge(V i, bool front : SV_IsFrontFace) {
    Inst v = inst[i.id.x];
    float fade = (v.look>>24)/255.0, c = Coverage(i,(v.misc>>24)/255.0), a = c*fade;
    if (a<kFaintest || (c>=.5 && fade>=.999)) discard;
    G o;
    o.c = float4(saturate(Light(i,front,v)),a);
    o.f = float4(OctUnpack(v.look)*.5+.5,a);
    return o;
}
#endif
