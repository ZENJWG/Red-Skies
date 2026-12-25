// each brick filled: at each of its samples what every blob reaching it holds there. Overlapping puffs add up to one
// body of smoke here, once, in place of each being marched over the same pixels
RWTexture3D<float4> vouta : register(u7);  // smoke: its colour times its extinction, its extinction (1/units)
RWTexture3D<float4> voutb : register(u8);  // fire's extinction, its heat times that, how solid (0 to 1), the fluid's share
// the sparse fluid's last two steps (soot, heat, fuel, what burns), drawn between them
Texture3D<float4> vfluid0 : register(t24);
Texture3D<float4> vfluid1 : register(t28);
StructuredBuffer<uint> vftab0 : register(t25);
StructuredBuffer<uint> vftab1 : register(t29);
float4 FluidStep(Texture3D<float4> tex, StructuredBuffer<uint> tab, float3 lo, uint d, float3 g) {
    float3 b = floor(g/8);
    if (any(b<lo) || any(b>=lo+64)) return 0;
    uint3 w = uint3(int3(b))&63u;
    uint id = tab[d*262144u+w.x+64u*(w.y+64u*w.z)];
    if (id==0) return 0;
    uint3 n = uint3(vsite[5].xyz);
    id--;
    float3 a = float3(id%n.x,(id/n.x)%n.y,id/(n.x*n.y))*10;
    return tex.SampleLevel(lin,(a+1+g-b*8)/(vsite[5].xyz*10),0);
}
float4 FluidAt(float3 p, uint d, out float vary) {
    float h = vsite[0][d];
    // the eddies finer than its cells: where it is looked up bent by noise that drifts and rises about as the smoke does
    float3 n = (p-(float3(wind.x,2.5,wind.z)*.6)*eye.w)/(h*26);
    float3 e = puffa.SampleLevel(wrap,n,0).xyz-.5;
    e += (puffa.SampleLevel(wrap,n.zxy*2.7+e*.15,0).xyz-.5)*.55;
    float3 g = p/h+e*4.2;
    vary = e.y;
    return lerp(FluidStep(vfluid0,vftab0,vsite[3+d].xyz,d,g),FluidStep(vfluid1,vftab1,vsite[1+d].xyz,d,g),vsite[0].z);
}

[numthreads(8,8,8)]
void csvinject(uint3 g : SV_GroupID, uint3 c : SV_GroupThreadID) {
    uint l;
    float3 lo = BrickLow(vbricks[g.x],l);
    float3 wp = lo+float3(c)*CellOf(l);
    float3 alb = 0;
    float sig = 0, fire = 0, heat = 0, clear = 1;
    uint sites = 0;
    uint n = vheads[g.x];
    [loop] for (uint k=0;k<96 && n!=~0u;++k) {
        uint2 nd = vnodes[n];
        n = nd.y;
        Blob b = vblobs[nd.x];
        uint kind = b.kind&15u, shp = b.kind>>4&15u;
        float3 d3 = wp-b.pos;
        if (kind==VK_CAPSULE) {
            // a length of a trail (fx_ribbons.h). Its noise is looked up where this smoke was born, so it is carried,
            // turned and spread with the smoke, and runs on unbroken from one length to the next
            float3 ax = float3(b.cool,b.bias,b.pad.x);
            float L = max(length(ax),1e-4), x = dot(d3,ax)/L, t = saturate(x/(2*L)+.5);
            float ra = lerp(b.c0.w,b.c1.w,t);
            // shared with the next length over the same stretch at each joint: the two add up to one
            float ov = min(b.r*.5,L);
            float join = saturate((L-abs(x))/(2*ov)+.5);
            float3 off = d3-ax*(x/L);
            if (join<=0 || dot(off,off)>ra*ra*1.8225) continue;
            float open = max(ra/max(b.pad.y,.05),.3);
            // (past an end as before it: held there, the smoke at each joint was drawn out into a slab)
            float3 born = lerp(b.c0.xyz,b.c1.xyz,x/(2*L)+.5);
            // (spread half as far as the smoke has: it widens but does not lengthen, and its lumps came out as slabs)
            float3 m = born+off/sqrt(open);
            float f = 1/max(b.pad.y,.05);
            float3 u = m*f*.055;
            // the line itself wanders as the air it was left in turns over
            float3 bend = puffa.SampleLevel(wrap,m*f*.021+.37,0).xyz-.5;
            float grown = saturate((open-1)*.8);
            off += (bend-ax*(dot(bend,ax)/(L*L)))*ra*1.5*grown;
            u += (puffa.SampleLevel(wrap,u*1.7+.11,0).xyz-.5)*.06*(.4+grown);
            float big = puffa.SampleLevel(wrap,u,0).w;
            float2 fine = puffb.SampleLevel(wrap,(born+off)*f*.085+(bend.zxy)*.12,0);
            float rr = length(off)/ra;
            float d = smoothstep(1.02,.3,rr+(.37-big)*1.6+(.13-fine.x)*1.7+(fine.y-.5)*.45*grown);
            float s = d*join*lerp(b.life,b.seed,t);
            if (s<=1e-5) continue;
            alb += s*b.alb, sig += s;
            clear *= 1-saturate(d*join);
            continue;
        }
        if (kind==VK_SITE) {
            sites |= 1u<<(uint)b.seed;
            continue;
        }
        float3 q = d3/b.r;
        float r2 = dot(q,q);
        if (r2>=b.reach*b.reach/(b.r*b.r)) continue;
        float3x3 turn = TurnOf(b.seed);
        if (kind==VK_FIRE) {
            float r = sqrt(r2);
            [branch] if (shp!=0) {
                if (r>=1) continue;
                float d, v;
                FlameShape(q,r,shp,float3(b.seed*7.1,b.seed*3.7,b.seed*5.3),eye.w*.35+b.seed*7,b.life,d,v);
                if (d<=.002) continue;
                float s = saturate(d)*b.ext;
                fire += s, heat += s*(v-b.cool*.75);
                clear *= 1-saturate(d);
                continue;
            }
            float3 off = float3(b.seed*7.1,b.seed*3.7,b.seed*5.3);
            float t = eye.w*.35+b.seed*7;
            float d = SmokeDensityAt(mul(turn,q),mul(turn,float3(q.x,q.y*.75-b.life*1.8,q.z)),b.seed,t*2.2,false)-smoothstep(.9,1.28,r)*1.5;
            if (d<=.002) continue;
            float3 u = mul(turn,q*float3(.21,.18,.21)-float3(0,b.life*.22+t*.01,0))+off;
            u += (puffa.SampleLevel(wrap,u*1.3,0).xyz-.5)*.07;
            float v = .5+(puffa.SampleLevel(wrap,u,0).w-.37)*3.1+(puffb.SampleLevel(wrap,u*1.4,0).x-.13)*3.;
            float s = saturate(d)*b.ext;
            fire += s, heat += s*(v+b.bias-b.cool*.75);
            clear *= 1-saturate(d);
        } else {
            float d = SmokeDensity(mul(turn,q),b.seed,eye.w,false);
            d = PuffBillows(saturate(d-smoothstep(1.3,kReach*.98,sqrt(r2))),b.bias);
            if (d<=.002) continue;
            float s = d*b.ext;
            alb += s*b.alb, sig += s;
            clear *= 1-saturate(d);
        }
    }
    // the simulated smoke and fire: its soot hides, and glows where it is hot
    [loop] for (uint d=0;d<2;++d) {
        if ((sites>>d&1u)==0) continue;
        // (as it cools it does so in patches: cracks of fire between crusts of soot)
        float vary;
        float4 f = FluidAt(wp,d,vary);
        f.y = max(f.y+vary*1.3*smoothstep(.05,.5,f.y)*smoothstep(1.2,.5,f.y),0);
        float e = f.x*.55/vsite[0][d], hot = smoothstep(.16,.5,f.y);
        float flame = saturate(f.w*.35)*.3/vsite[0][d]*hot;
        float s = e*(1-hot);
        float grey = lerp(.085,.2,saturate(1-f.x*.7));
        alb += s*float3(grey,grey*.96,grey*.91), sig += s;
        s = e*hot+flame;
        fire += s, heat += s*(f.y*.95-.22);
        clear *= 1-saturate(e*vsite[0][d]*2);
    }
    uint3 at = AtlasOf(g.x)+c;
    vouta[at] = float4(alb,sig);
    voutb[at] = float4(fire,heat,1-clear,0);
}
