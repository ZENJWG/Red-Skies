// Moss and lichen as the rock's own surface, for every distance (the shells and leaves are only for close by): where it
// grows, how thick, its small bumps lit by the sun, the dark between its cushions, wet or dry. In the terrain's pixel
// shader, after VegetationClassifyPS. sunv: toward the sun, w wetness; sunl its light; skyl the sky's.
// Its height at P in the plane that faces the surface best (three planes blended by the normal: no stretched moss on a
// cliff), only the bumps a pixel can show
float mossHeight1(float3 P, float pixel) {
    float h = mossNoise(P*1.7)*.42+mossNoise(P*5.3+7.1)*.30*(1-smoothstep(.05,.2,pixel));
    if (pixel<.05) h += mossNoise(P*17+3.7)*.18*(1-smoothstep(.015,.05,pixel));
    if (pixel<.016) h += mossNoise(P*52)*.10*(1-smoothstep(.005,.016,pixel));
    return h;
}
float mossTri(float3 P, float3 w, float pixel) {
    // mossNoise reads P.xz: each plane given as one
    float h = 0;
    if (w.y>.02) h += w.y*mossHeight1(float3(P.x,0,P.z),pixel);
    if (w.x>.02) h += w.x*mossHeight1(float3(P.y+11.3,0,P.z),pixel);
    if (w.z>.02) h += w.z*mossHeight1(float3(P.x,0,P.y+23.9),pixel);
    return h;
}
float3 mossMaterial(float3 col, float3 albedo, float3 P, float3 N, float3 V, float cover, float3 sunv, float wet,
                    float3 sunl, float3 skyl, float pixel) {
    float3 w = pow(abs(N),4);
    w /= w.x+w.y+w.z;
    float lum = dot(col,float3(.299,.587,.114)), alum = dot(albedo,float3(.299,.587,.114));
    float light = lum/max(alum,.03);
    // lichen: pale crusts on the bare rock beside the moss
    #if VEG_CLASS==3 || VEG_CLASS==6 || VEG_CLASS==9 || VEG_CLASS==7 || VEG_CLASS==4
    if (cover<.6 && pixel<.35) {
        float q = mossNoise(P*.9+31)*.6+mossNoise(P*4.1+5)*.4;
        float crust = smoothstep(.58,.66,q)*(.55+.45*smoothstep(.4,.6,mossNoise(P*13)))*(1-cover)*(1-smoothstep(.12,.35,pixel));
        float3 hue = mossNoise(P*.23+9)>.55 ? float3(1.18,1.04,.62) : float3(.98,1.08,.93);
        col = lerp(col,lum*hue*1.22,crust*.42);
    }
    #endif
    if (cover<.01) return col;
    float h = mossTri(P,w,pixel);
    // it fills the hollows first: the rock's bright bumps stand out of thin moss (blended by height)
    float over = saturate((cover*1.35+h*.7-.35-.5*smoothstep(.25,.6,alum))/.28);
    if (over<.01) return col;
    // its small bumps' own normal, from the height's slope over the screen
    float3 dx = ddx(P), dy = ddy(P);
    float3 r1 = cross(dy,N), r2 = cross(N,dx);
    float det = dot(dx,r1);
    float depth = .085*(1-smoothstep(.08,.5,pixel));
    float3 g = (r1*ddx(h)+r2*ddy(h))*depth/(abs(det)>1e-9 ? det : 1e-9);
    float gl = length(g);
    if (gl>1.4) g *= 1.4/gl;
    float3 n = normalize(N-g);
    // lit against how the flat ground is: soft (light goes round and into moss), dark between the cushions
    float a = dot(sunl,float3(.3,.59,.11)), b = dot(skyl,float3(.3,.59,.11))+.05;
    float flat_ = a*saturate(dot(N,sunv)*.8+.2)+b;
    float soft = a*saturate(dot(n,sunv)*.72+.28)+b*(.75+.25*n.y);
    float occ = lerp(1,smoothstep(.18,.62,h),.62*(1-smoothstep(.1,.6,pixel)));
    float rel = clamp(soft/max(flat_,.05),.45,1.7)*occ;
    // the velvet edge of a cushion seen along its surface
    float rim = pow(1-saturate(dot(n,V)),3)*.35;
    float3 leaf = lerp(float3(.52,.74,.24),float3(.86,1.0,.38),smoothstep(.3,.75,h));
    leaf = lerp(leaf,float3(.95,.92,.45),smoothstep(.6,.8,mossNoise(P*.33+17))*(1-wet)*.6);
    // (a dark jungle floor's is as dark)
    #if VEG_CLASS==2
    leaf *= .62;
    #endif
    float3 m = leaf*light*lerp(.36,.27,wet)*(rel+rim);
    // wet moss: darker, and it glints
    float3 H = normalize(sunv+V);
    // (a share of the light it stands in, so none in a shadow)
    m *= 1+pow(saturate(dot(n,H)),lerp(12,70,wet))*(.1+.9*wet)*saturate(dot(N,sunv)*4);
    // never far brighter than the ground it lies on: over a dark picture the light worked out above comes out too strong
    float ml = dot(m,float3(.299,.587,.114)), top = lum*1.3+.015;
    if (ml>top*.6) m *= top*(.6+.4*(1-exp(-(ml/top-.6)/.4)))/ml;
    return lerp(col,saturate(m),over*.92);
}
