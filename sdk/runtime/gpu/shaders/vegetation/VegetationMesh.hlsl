// What the mesh shaders share: a blade's curve from what the scatter kept of it, its outline, a vertex of it. Each shape
// is then a file of its own (GrassNearMS and the rest), its entry msmain, karg the list it draws. MOTION: the motion
// pass, which shapes each blade as it stood last frame too.
StructuredBuffer<uint> args : register(t7);  // VegetationBudgetCS: how many each list holds
struct V {
    float4 pos : SV_Position;
    float4 a : TEXCOORD0;               // a ribbon: across it (pixels), its solid half width (pixels), how much of that it
                                        // truly is, how far up it (0 to 1). A cut shape: its place in it, 0, how far up
    nointerpolation uint2 id : TEXCOORD1;  // the instance; what part of it (P_*)
#ifdef MOTION
    float3 cur : TEXCOORD2;
    float3 prev : TEXCOORD3;
#else
    float3 n : TEXCOORD2;
    float3 p : TEXCOORD3;
#endif
};
static const uint P_BLADE = 0, P_PETALS = 1, P_FROND = 2, P_LEAF = 3, P_IVY = 4, P_HEAD = 5, P_WOOD = 6;
struct Curve {
    float3 p0, p1, p2, p3;
#ifdef MOTION
    float3 q0, q1, q2, q3;
#endif
    float3 U, S;     // up out of its ground; its side at the root
    float h, w, pixel, twist, morph;
    uint at, kind;
};
uint ListOf(uint group, uint each, out uint n) {
    uint most = args[7+karg*4], b = group*each;
    n = most>b ? min(most-b,each) : 0;
    return ListStartR(karg)+b;
}
// a stem's four points for a lean: stiff at its foot, the tip carried over and down by its own weight, as long as it
// was however far it leans
void Bend(float3 root, float3 U, float3 F, float h, float2 lean, float tilt, Species sp, bool moss, float curl,
          out float3 p0, out float3 p1, out float3 p2, out float3 p3) {
    float3 L = float3(lean.x,0,lean.y)+F*tilt;
    L -= U*dot(L,U);
    float l2 = dot(L,L);
    L *= rsqrt(1+.35*l2);
    l2 /= 1+.35*l2;
    float up = 1-.36*l2, over = sp.droop*saturate(.25+l2);
    float sag = (moss ? .25 : .55)*saturate(1-U.y);
    float3 T = U*(up-over*.55)+L*(1+over*.35)-float3(0,sag*.6,0);
    float3 M = U*(.70*up+.10*over)+L*.42-float3(0,sag*.15,0);
    p0 = root-U*(moss ? .01 : .02+.03*h);
    p1 = p0+U*(.36*h);
    p2 = p0+M*h;
    p3 = p0+T*h;
    p3 -= F*(curl*.28*h)*(1-.5*saturate(l2));
    p3 += U*(curl*.10*h);
    // the length kept: a curve is about halfway between its chord and its hull
    float len = .5*(length(p3-p0)+length(p1-p0)+length(p2-p1)+length(p3-p2));
    float k = clamp(h/max(len,1e-4),.6,1.15);
    p1 = p0+(p1-p0)*k, p2 = p0+(p2-p0)*k, p3 = p0+(p3-p0)*k;
}
Curve CurveOf(uint at) {
    Inst v = inst[at];
    Curve c;
    c.at = at;
    c.kind = (v.look>>16)&15u;
    Species sp = SpeciesOf(c.kind);
    bool moss = c.kind==S_MOSS;
    float2 hw = Unpack2(v.size);
    float4 ps = Unpack8(v.pose);
    float3 n = OctUnpack(v.look);
    c.h = hw.x;
    c.w = hw.y;
    c.pixel = max(length(v.root-eye.xyz)*wind2.y,1e-6);
    // out of its ground along the normal, turned toward the sky (grass much, moss hugging it): upright on the flat, out
    // and up from a wall, down from an overhang
    c.U = normalize(n+float3(0,moss ? .25 : 1.2,0)+1e-5);
    float a = ps.x*6.2831853;
    float3 F = float3(cos(a),0,sin(a));
    F = normalize(F-c.U*dot(F,c.U)+1e-5);
    c.S = normalize(cross(c.U,F));
    c.twist = sp.twist*(ps.x*37-floor(ps.x*37)>.5 ? 1 : -1);
    float curl = sp.curl*(.4+ps.y);
    float press = 1+1.2*ps.z;  // (flattened: it lies the way it was pushed)
    Bend(v.root,c.U,F,c.h,Unpack2(v.lean)*press,ps.y*2,sp,moss,curl,c.p0,c.p1,c.p2,c.p3);
#ifdef MOTION
    Bend(v.root,c.U,F,c.h,Unpack2(v.plean)*press,ps.y*2,sp,moss,curl,c.q0,c.q1,c.q2,c.q3);
#endif
    c.morph = 1;
    return c;
}
float3 Bez(float3 a, float3 b, float3 c, float3 d, float t) {
    float u = 1-t;
    return a*(u*u*u)+b*(3*u*u*t)+c*(3*u*t*t)+d*(t*t*t);
}
float3 BezT(float3 a, float3 b, float3 c, float3 d, float t) {
    float u = 1-t;
    return normalize((b-a)*(u*u)+(c-b)*(2*u*t)+(d-c)*(t*t)+1e-7);
}
// the outline: how wide at t up it, of its width
float Profile(uint k, float t) {
    float taper = 1-t;
    if (k==S_BROAD) return (.30+3.1*t*(1-.35*t))*pow(taper,.85);
    if (k==S_MOSS) return lerp(.45+1.9*t,1.45*sqrt(taper),smoothstep(.15,.55,t));
    if (k==S_STALK) return t<.70 ? .62 : 2.3*sqrt(saturate((1-t)*3.4))*(.75+.25*sin(t*90));
    if (k==S_FLOWER) return .8*(1-.3*t);
    if (k==S_JUNGLE || k==S_REED) return (.7+.55*t)*pow(taper,.62);
    return (1-t*t*.35)*pow(taper,.72)*(.92+.2*t);
}
#ifndef MOTION
V Vert(float3 p, float3 n, float4 a, uint at, uint part) {
    V o;
    float4 q = ToClip(p);
    o.a = a;
    o.id = uint2(at,part);
    o.n = n;
    o.p = p;
    q.xy += jit.xy*q.w;
    q.z = q.w-q.z;  // the frame's depth is reversed
    o.pos = q;
    return o;
}
#define VERT(p,q,n,a,at,part) Vert(p,n,a,at,part)
#else
V Vert(float3 p, float3 was, float4 a, uint at, uint part) {
    V o;
    float4 q = ToClip(p), c = float4(dot(pvp[0],float4(was,1)),dot(pvp[1],float4(was,1)),dot(pvp[2],float4(was,1)),dot(pvp[3],float4(was,1)));
    o.a = a;
    o.id = uint2(at,part);
    o.cur = q.xyw;
    o.prev = c.xyw;
    q.xy += jit.xy*q.w;
    q.z = q.w-q.z;
    o.pos = q;
    return o;
}
#define VERT(p,q,n,a,at,part) Vert(p,q,a,at,part)
#endif
// a point of the ribbon: t up it, side -1 or 1 (0 the tip). coarse: the rows of the simpler shape this one becomes as it
// goes farther, along whose straight pieces it lies when c.morph is 0
V Ribbon(Curve c, float t, float side, float coarse) {
    float t0 = floor(t*coarse)/coarse, t1 = min(t0+1/coarse,1), f = saturate((t-t0)*coarse);
    float3 B = Bez(c.p0,c.p1,c.p2,c.p3,t);
    float3 T = BezT(c.p0,c.p1,c.p2,c.p3,t);
    float width = Profile(c.kind,t);
    if (c.morph<1) {
        B = lerp(lerp(Bez(c.p0,c.p1,c.p2,c.p3,t0),Bez(c.p0,c.p1,c.p2,c.p3,t1),f),B,c.morph);
        float w1 = t1>=.999 ? 0 : Profile(c.kind,t1);
        width = lerp(coarse<=1 ? lerp(1.05,0,t) : lerp(Profile(c.kind,t0),w1,f),width,c.morph);
    }
    if (side==0) width = 0;
    width *= c.w;
    // turned about its own length as it rises
    float tw = c.twist*(t-.25);
    float3 S = c.S-T*dot(c.S,T);
    S = normalize(S+1e-6);
    float3 N = cross(S,T);
    S = S*cos(tw)+N*sin(tw);
    N = cross(S,T);
    // drawn a pixel wider on each side than it looks from here, never thinner than a pixel (however edge on it is
    // seen): the pixel shader fades its edge, and one thinner than a pixel covers it only by as much as it is wide, so
    // no far blade is a thick one
    float3 to = eye.xyz-B;
    float px = max(length(to)*wind2.y,1e-6);
    float3 W = normalize(cross(to,T)+1e-7);
    float sw = dot(S,W), half_ = .5*width*abs(sw)/px, solid = max(half_,.5);
    float3 off = S*(width*.5*side)+W*(((sw<0 ? -1. : 1.)*side)*(solid+1-half_)*px);
    // the blade's middle rib folds it a little: its two halves face apart
    float3 n = normalize(N+S*(side*.45));
#ifdef MOTION
    float3 Q = Bez(c.q0,c.q1,c.q2,c.q3,t);
    if (c.morph<1) Q = lerp(lerp(Bez(c.q0,c.q1,c.q2,c.q3,t0),Bez(c.q0,c.q1,c.q2,c.q3,t1),f),Q,c.morph);
    Q += off;
#endif
    return VERT(B+off,Q,n,float4(side*(solid+1),solid,half_/solid,t),c.at,P_BLADE);
}
