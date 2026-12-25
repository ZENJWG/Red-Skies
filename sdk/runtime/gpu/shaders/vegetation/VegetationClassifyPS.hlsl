// The terrain's pixel shader: what grows on it. VEG_CLASS, defined before it, is the draw's class, from the texture the
// game draws it with (terrain_material.h Class): the colour then tells only which part of that one picture this is (the
// sand or the scrub of an Arizona map, the green foot or the bare rock of an island's cliff). Class 0, a texture not
// known, is told by its colour alone. (After the ground cover's HLSL, which has mossNoise.)
uint vegNormal(float3 n) {
    n /= abs(n.x)+abs(n.y)+abs(n.z)+1e-9;
    float2 e = n.xy;
    if (n.z<0) e = (1-abs(n.yx))*float2(n.x>=0 ? 1 : -1, n.y>=0 ? 1 : -1);
    uint2 q = uint2(saturate(e*.5+.5)*255+.5);
    return q.x|(q.y<<8);
}
// x grass, y moss, z wet: of a place P whose ground faces up (0 to 1) and is coloured albedo
float3 vegCover(float3 albedo, float3 P, float up) {
    float green = (albedo.g-.6*albedo.r-.4*albedo.b)/max(.06,albedo.g);
    float leafy = smoothstep(.04,.14,green)*smoothstep(.025,.08,albedo.g);
    float lum = dot(albedo,float3(.299,.587,.114));
    float mossy = smoothstep(.17,.70,mossNoise(P*.42)*.63+mossNoise(P*3.6)*.37);
    // the cracks and pockets of a rock face: where its picture is dark, in patches; its ledges
    float pocket = smoothstep(.46,.66,mossNoise(P*.31)*.55+mossNoise(P*1.9)*.45);
    float ledge = smoothstep(.45,.75,up);
    float grass = 0, moss = 0, wet = .3;
    const uint c = VEG_CLASS;
    if (c==1) {         // an Arizona map: red sand and washes, olive scrub
        float scrub = smoothstep(.835,.885,albedo.g/max(albedo.r,.02));
        grass = scrub*(.34+.30*mossNoise(P*.09))*smoothstep(.35,.7,up);
        wet = .02;
    } else if (c==2) {  // the Lost City's jungle floor, grey rock breaking through it
        float rock = smoothstep(.0,-.06,albedo.g-max(albedo.r,albedo.b))*smoothstep(.12,.3,lum);
        grass = leafy*(1-rock)*lerp(.35,1,smoothstep(.2,.6,up));
        moss = saturate(leafy*(.35+.65*mossy)+rock*mossy*.8);
        wet = .8;
    } else if (c==3) {  // an island's rock, green at its foot and on its ledges
        // upright rock keeps its green in clumps, thinner the steeper; the slopes are covered
        float steep = 1-smoothstep(.12,.5,up);
        grass = leafy*lerp(1,.35+.65*pocket,steep);
        moss = saturate(leafy*(.45+.55*mossy)+(1-leafy)*pocket*mossy*.55);
        wet = .55;
    } else if (c==4) {  // a mesa's wall: a tuft in a crack here and there
        grass = pocket*smoothstep(.42,.2,lum)*.22*smoothstep(.02,.3,up);
        wet = 0;
    } else if (c==5) {  // its top: bare rock, dry grass in the hollows
        grass = pocket*.32*ledge;
        wet = 0;
    } else if (c==6 || c==9) {  // grey cliffs and boulders: moss where it is damp, a little growing in pockets
        grass = max(leafy*(.4+.6*pocket),pocket*.30*ledge);
        moss = saturate(leafy+pocket*mossy*lerp(.45,.9,ledge));
        wet = .5;
    } else if (c==7) {  // ruins under ivy
        grass = leafy*.75;
        moss = saturate(leafy*.5+mossy*.4);
        wet = .65;
    } else if (c==8) {  // the meadow's tile: green, dry flecks in it
        grass = saturate(.72+.28*leafy)*smoothstep(.1,.4,up);
        moss = leafy*mossy*.35;
        wet = .4;
    } else {
        grass = leafy;
        moss = leafy*(.45+.55*mossy);
    }
    // nothing on the sand the waves wash; damper near the sea
    if (P.y<14 && c!=1 && c!=4 && c!=5) wet = max(wet,.75*(1-smoothstep(2.,14.,P.y)));
    return float3(grass,moss,wet);
}
// the ground under and beyond the vegetation takes something of its hue (its light and dark stay the picture's): where
// the blades end in the distance the hill goes on in their colour
float3 vegTint(float3 col, float grass) {
    const uint c = VEG_CLASS;
    float3 hue = c==1 || c==4 || c==5 ? float3(1.16,1.0,.62) : c==2 || c==7 ? float3(.72,1.20,.42) : c==8 ? float3(.92,1.14,.46) : float3(.88,1.15,.48);
    float l = dot(col,float3(.299,.587,.114));
    return lerp(col,l*hue/dot(hue,float3(.299,.587,.114)),saturate(grass)*.55);
}
uint2 vegMaskOut(float3 albedo, float3 P, float3 col, float z) {
    // The mirrored ground the game draws under the sea for its reflection writes none. Not by the fog: the game's fog
    // goes by the view's depth, so a turn of the camera changed how grassy the same ground read
    float3 face = cross(ddx(P),ddy(P));
    float area = dot(face,face);
    uint half_ = f32tof16(z);
    if (area<1e-18 || P.y<-1) return uint2(0,half_);
    float up = abs(face.y)*rsqrt(area);
    float3 g = saturate(vegCover(albedo,P,up));
    uint3 c = uint3(saturate(col*.5)*255+.5);
    return uint2(c.r|(c.g<<8)|(c.b<<16)|(uint(g.x*255+.5)<<24),
                 half_|(uint(g.y*63+.5)<<16)|(uint(g.z*63+.5)<<22)|(uint(VEG_CLASS)<<28));
}
