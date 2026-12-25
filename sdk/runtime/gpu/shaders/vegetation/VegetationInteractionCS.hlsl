// What passes over the vegetation: the planes' wakes and their propellers' wash, airships by their size, the
// explosions. The push at p as a lean; flatten how far it is pressed to the ground
float2 PushAt(float3 p, float t, out float flatten) {
    float2 lean = 0;
    flatten = 0;
    if (simd.z>0) {
        // a ring running out from each explosion, then a push away from it that dies down
        uint nb = min((uint)wind2.z,8u);
        [loop] for (uint j=0;j<nb;++j) {
            float4 B = blasts[2*j];
            float age = blasts[2*j+1].x-(eye.w-t);
            float reach = 5+B.w*3.5;
            float2 d = p.xz-B.xz;
            float r = length(d)+1e-3;
            if (r>reach*1.6 || abs(p.y-B.y)>reach || age>4 || age<0) continue;
            float w = max(2.5,B.w*.8);
            float x = (r-age*75)/w;
            float ring = exp(-x*x)*exp(-age*1.2);
            float linger = (1-smoothstep(0,reach,r))*exp(-age/.7);
            lean += d/r*(ring*1.9+linger*.7)*saturate(B.w/3+.3);
            flatten = max(flatten,ring*.5);
        }
    }
    if (simd.y>0) {
        float4 wf = WakeAt(p);
        // the slipstream is rough: it shakes what it bends
        float ws = length(wf.xyz);
        float2 rough = ws>.5 ? (float2(ValueNoise(p.xz*.55+t*3.1,41u),ValueNoise(p.xz*.55-t*2.7,42u))-.5)*min(ws,14)*.11 : 0;
        lean += (wf.xz*.095+rough);
        flatten = max(flatten,saturate(abs(wf.y)*.05+wf.w));
        // the shared air (the wind apart, which is above): the slipstreams and the blasts' air as the wind carries them
        float4 af = GrassAir(p);
        float2 dev = af.xz;
        float dl = length(dev);
        if (dl>30) dev *= 30/dl;
        lean += dev*.045;
        flatten = max(flatten,saturate(af.w*.6)*saturate(dl/12));
    }
    flatten *= windc.w;
    return lean*windc.w;
}
// a step of the damped spring m x'' + c x' + k x = F every patch of vegetation hangs on, F the wind and all that pushes
// (as the lean it would settle at): solved at the step's end, so no step is too long for it. Meadow grass swings a
// little under once a second, taller grass slower; it overshoots and settles in two or three swings
void Spring(float2 force, float dt, inout float2 x, inout float2 v) {
    float w = 6.0/sqrt(sqrt(clamp(kindc[0].y,.25,16.)));
    float c = 2*.24*w;
    v = (v+dt*w*w*(force-x))/(1+dt*c+dt*dt*w*w);
    x += v*dt;
    float l = length(x);
    if (l>2.6) x *= 2.6/l, v *= .5;
}

// The bending: a grid of three levels round the camera (0.5, 2 and 8 units a texel), fixed in the world (toroidal), a
// step at a time at a set rate; the blades read it between its last two steps
RWTexture2DArray<float4> simout : register(u10);
RWTexture2DArray<float4> harmout : register(u11);
int2 SimCell(uint2 id, float2 at, float tx) {
    int N = (int)simc.y;
    int2 cc = int2(floor(at/tx)), s = int2(id);
    return cc+(((s-cc)+N/2)&(N-1))-N/2;
}
[numthreads(8,8,1)]
void cswind(uint3 id : SV_DispatchThreadID) {
    uint L = id.z;
    float tx = SimTexel(L);
    int2 c = SimCell(id.xy,eye.xz,tx);
    float2 xz = (float2(c)+.5)*tx;
    // new to the window: at rest in the wind there
    bool fresh = simp.y>0 || any(c!=SimCell(id.xy,simp.xz,tx));
    float4 s = simnow.Load(int4(id.xy,L,0));
    float4 g = harm.Load(int4(id.xy,L,0));
    float speed, flatten;
    float t = eye.w;
    float2 force = WindLean(xz,t,L<2u ? 1. : 0.,speed)*windc.w;
    if (fresh || any(!isfinite(s))) {
        simout[id] = float4(force,0,0);
        harmout[id] = 0;
        return;
    }
    Ground gr;
    float dt = simd.x;
    float y = FieldFrom(xz,2*L,gr) ? gr.h : 0;
    float3 p = float3(xz.x,y+.4*kindc[0].y,xz.y);
    force += PushAt(p,t,flatten);
    float2 x = s.xy, v = s.zw;
    Spring(force,dt,x,v);
    simout[id] = float4(x,v);
    harmout[id] = Harm(g,p,flatten,dt);
}

// the surfaces' own (a wall has many heights over one place): a spring a slot, stepped with the grid
RWStructuredBuffer<uint4> sstatew : register(u9);
[numthreads(64,1,1)]
void cswindsurf(uint id : SV_DispatchThreadID) {
    if (id>=kSurfSlots) return;
    uint4 a = surf[id*2], o = sstatew[id];
    if (a.x==0) {
        if (any(o!=0)) sstatew[id] = 0;
        return;
    }
    float3 P = asfloat(a.yzw);
    float speed, flatten;
    float2 force = WindLean(P.xz,eye.w,1,speed)*windc.w;
    // o: the lean now, the lean a step ago, how fast; the damage with the slot's own mark over it
    uint mark = a.x>>16;
    if ((o.w>>16)!=mark || simp.y>0) {
        sstatew[id] = uint4(Pack2(force),Pack2(force),0,mark<<16);
        return;
    }
    force += PushAt(P,eye.w,flatten);
    float2 x = Unpack2(o.x), v = Unpack2(o.z);
    Spring(force,simd.x,x,v);
    float4 g = Harm(float4(Unpack8(o.w).xy,0,0),P,flatten,simd.x);
    uint2 q = uint2(saturate(g.xy)*255+.5);
    sstatew[id] = uint4(Pack2(x),o.x,Pack2(v),q.x|(q.y<<8)|(mark<<16));
}

// the bending at a place, between the two steps: its lean, how fast (a second), the damage. False beyond the grid
bool SimAt(float2 xz, out float2 lean, out float2 rate, out float2 hurt) {
    lean = 0; rate = 0; hurt = 0;
    float N = simc.y, have = 0;
    [unroll] for (uint L=0; L<kSimLevels; ++L) {
        if (have>=1) break;
        float tx = SimTexel(L);
        float2 off = abs(xz-simw.xy)/(tx*N);
        // (well inside it: the step before had its window elsewhere)
        float in_ = 1-smoothstep(.36,.43,max(off.x,off.y));
        if (in_<=0) continue;
        float3 u = float3(xz/(tx*N),L);
        float4 a = simwas.SampleLevel(wrap,u,0), b = simnow.SampleLevel(wrap,u,0);
        float w = min(in_,1-have);
        lean += lerp(a.xy,b.xy,simc.w)*w;
        rate += (b.xy-a.xy)/max(simd.x,1e-3)*w;
        hurt += harm.SampleLevel(wrap,u,0).xy*w;
        have += w;
    }
    if (have<=0) return false;
    lean /= have, rate /= have, hurt /= have;
    return true;
}
