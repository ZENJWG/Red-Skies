// the field at a world point: the finest level whose four texels around it are all known, blended bilinearly (a
// coarser one where the finer has only some). FIELD_BUF is where it is read from (a pass writing it reads its UAV)
#ifndef FIELD_BUF
#define FIELD_BUF field
#endif
struct Ground {
    float h;
    float2 cov;   // grass, moss
    float wet;
    uint cls;     // the terrain's class (VegetationClassifyPS)
    float3 n;
    float3 col;   // the ground as the game lit it
};
// how much of the grass (x) and moss (y) a height over the sea leaves: none on ground under it or that its waves wash
// (a shoal lying level with the water had grown a meadow standing in the sea)
float2 SeaLeaves(float h) { return extra.x>0 ? smoothstep(float2(1.2,.3),float2(2.4,1.1),h) : 1; }
bool FieldFrom(float2 xz, uint L0, out Ground g) {
    g.h = 0; g.cov = 0; g.wet = 0; g.cls = 0; g.n = float3(0,1,0); g.col = 0;
    uint NL = min((uint)fieldc.z,16u);
    if (any(!isfinite(xz))) return false;
    [loop] for (uint L=L0; L<16u; ++L) {
        if (L>=NL) break;
        float tx = fieldc.x*exp2((float)L);
        float2 u = xz/tx-.5;
        int2 i = int2(floor(u));
        float2 f = u-float2(i);
        float ws = 0, h = 0, wet = 0, best = -1, lo = 1e9, hi = -1e9;
        float2 cv = 0;
        float3 cl = 0, nn = 0;
        uint cls = 0;
        [unroll] for (uint q=0; q<4; ++q) {
            int2 o = int2(q&1u,q>>1);
            float w = (o.x!=0 ? f.x : 1-f.x)*(o.y!=0 ? f.y : 1-f.y);
            int2 c = i+o;
            uint4 a = FIELD_BUF[FieldSlot(L,c)];
            if (!CellIs(a,c)) continue;
            ws += w;
            h += asfloat(a.x)*w;
            lo = min(lo,asfloat(a.x)), hi = max(hi,asfloat(a.x));
            cv += float2((a.z>>24)/255.0,(a.w&63u)/63.0)*w;
            wet += ((a.w>>6)&63u)/63.0*w;
            nn += OctUnpack(a.w>>16)*w;
            cl += float3(a.z&255u,(a.z>>8)&255u,(a.z>>16)&255u)*w;
            if (w>best) best = w, cls = (a.w>>12)&15u;
        }
        if (ws>.999 || (ws>.3 && L+1==NL)) {
            float r = 1/ws;
            g.h = h*r;
            // ground near by is known finely (it was seen on the way there). Known only coarsely it is a gap, a cliff's
            // foot or its face, and the height a far texel lends it hangs in the air: beside the camera, or behind the
            // plane, where the frame cannot tell (GroundedN)
            if (tx>.6+.07*length(float3(xz.x,g.h,xz.y)-eye.xyz)) return false;
            g.cov = cv*r*SeaLeaves(g.h);
            // the foot and the top of a drop blended: no ground at that height (the steepest the field holds is 1.5)
            if (hi-lo>2.4*tx+.3) g.cov = 0;
            g.wet = wet*r;
            g.cls = cls;
            g.n = normalize(nn+float3(0,1e-4,0));
            g.col = cl*r*(2.0/255.0);  // kept halved
            return true;
        }
    }
    return false;
}
bool FieldAt(float2 xz, out Ground g) { return FieldFrom(xz,0,g); }
// the level whose texel is about px pixels wide where it is seen from d away: no finer one is worth reading
uint FieldLevel(float d, float px) {
    return (uint)clamp(floor(log2(max(d*wind2.y*px,1e-4)/fieldc.x)),0.,fieldc.z-1);
}

// a blade stands on the ground the frame shows: a point a little under its root must be behind that ground (or what
// hides it) from the camera. Where the frame shows the sky, the sea or a far valley past that point, the field's
// height there came from a nearby cliff, ridge or pillar and the blade would float beside it in the air. The sink
// covers the field's error (a few pixels' worth); a root off the screen is kept.
// The scene's nearest depth of the 2x2 pixels at q; false off the screen or too near to tell
bool SceneAt(float3 q, out float d, out float2 px) {
    float4 h = ToClip(q);
    d = 0; px = 0;
    if (h.w<.05) return false;
    float2 ndc = h.xy/h.w+jit.xy;
    if (any(abs(ndc)>=.995)) return false;
    int2 at = int2(float2(ndc.x*.5+.5,.5-ndc.y*.5)*scr.xy);
    d = hiz.Load(int3(at>>1,0)).y;
    px = float2((at>>1)*2)+1;
    return true;
}
// how tall a blade may stand (1 all of it) at root by the camera and the plane it follows: it bends under them, never
// through the plane or into the lens; 0 for one rooted as high as they fly
float Clear(float3 root, float height) {
    float keep = 1;
    if (craft.w>0) {
        float2 to = root.xz-craft.xz;
        float r = craft.w*1.15+.5, in_ = 1-smoothstep(r*.8,r*1.25,length(to));
        float room = craft.y-craft.w*.22-.3-root.y;
        if (root.y<craft.y+craft.w) keep = min(keep,lerp(1,saturate(room/max(height,1e-3)),in_));
    }
    float in2 = 1-smoothstep(2.5,5.,length(root.xz-eye.xz));
    if (root.y<eye.y+4) keep = min(keep,lerp(1,saturate((eye.y-.9-root.y)/max(height,1e-3)),in2));
    return keep<.08 ? 0 : keep;
}
bool GroundedN(float3 root, float3 n, float dist) {
    float pw = dist*wind2.y, d;
    float2 px;
    // on or under what is drawn there
    float3 q = root-n*(.15+3*pw);
    if (SceneAt(q,d,px)) {
        if (!(d>0) || d>=1) return false;
        float dq = length(q-eye.xyz);
        if (length(Unproject(px,d)-eye.xyz)>=dq+.05+dq*.004) return false;
    }
    // and not past a crest: the sky at it, or ground far beyond it (the next hill's, behind the ridge)
    q = root-n*(.04+.6*pw);
    if (SceneAt(q,d,px)) {
        if (!(d>0) || d>=1) return false;
        float dq = length(q-eye.xyz);
        if (length(Unproject(px,d)-eye.xyz)>dq+max(20.,dq*.3)) return false;
    }
    return true;
}
// the bending's levels (VegetationInteractionCS), and what the canopy, kept in the same grid, leaves of the sun at a place
static const uint kSimLevels = 3;
float SimTexel(uint L) { return simc.x*exp2(2.0*L); }
float2 CanopyAt(float2 xz) {
    if (simp.w<=0) return float2(1,-1);
    [unroll] for (uint L=0; L<kSimLevels; ++L) {
        float side = SimTexel(L)*simc.y;
        float2 off = abs(xz-(L==0 ? simw.zw : L==1 ? canw.xy : canw.zw))/side;
        if (max(off.x,off.y)<.48) return canopy.SampleLevel(wrap,float3(xz/side,L),0).xy;
    }
    return float2(1,-1);
}
