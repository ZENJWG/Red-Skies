bool SpillFam(uint f) { return f==F_SMOKE || f==F_DUST || f==F_MIST || f==F_WATER; }
// our own smoke and dust puffs (not a trail's): drawn on a quad kSpill times their size, so that their billows are not
// cut by the circle inside it (flags: the family's bits over 8, 4 a tracer's smoke)
// (ours in a game particle's place, flags 0x1000: its spray and mist too, big puffs both)
bool GpuSpill(uint t, uint flags) {
    if ((flags&0x1000u)!=0 && ((flags>>4)&15u)!=0) return false;  // (a shape of its own keeps inside its sphere)
    return (flags&4u)==0 && (t==F_SMOKE || t==F_DUST || ((flags&0x1000u)!=0 && (t==F_WATER || t==F_MIST)));
}
// what the game's picture shows, for ours in its place (particle_effects.h PictureShape; in the material's bits, which a
// game particle does not use): each its own volume. All drawn as one soft puff, a splash's column, its drops and a
// blast's thrown dirt had been white and brown clouds
static const uint SH_BURST = 1u, SH_FAN = 2u, SH_DROP = 3u, SH_FLASH = 4u, SH_TONGUES = 5u, SH_FINE = 6u;
uint ShapeOf(uint flags) { return (flags&0x1000u)!=0 ? (flags>>4)&15u : 0u; }
// drops or clods thrown out from a middle (SH_BURST), up from a foot (SH_FAN: a narrow cone, from the bottom of its
// sphere), one torn drop (SH_DROP) or a cloud of fine drops (SH_FINE), at p in a sphere of radius 1: solid bits with
// clear air between them, drawn out along their flight and moving out as it ages, thick near where they are thrown
// from and sparse at the ends. 0 to 1
float SpeckDensity(float3 p, uint sh, float seed, float life) {
    float r = length(p);
    if (r>=1) return 0;
    float3 off = float3(seed*7.1,seed*3.7,seed*5.3);
    if (sh==SH_DROP) return smoothstep(.62,.45,r+(puffb.SampleLevel(wrap,p*.12+off,0).y-.5)*.5);
    float3 q = sh==SH_FAN ? p+float3(0,1,0) : p;
    float R = max(length(q),1e-3), rn = sh==SH_FAN ? R*.53 : R;
    float3 dir = q/R;
    float env = 1-rn;
    if (sh==SH_FAN) {
        // (its cone: half as wide as tall at the top, its edge ragged with the streaks)
        float side = length(dir.xz)/max(dir.y,1e-3);
        if (dir.y<=0 || side>.62) return 0;
        env = saturate(1.25-rn)*(1-smoothstep(.12,.6,side));
    }
    // the streaks along their flight, and the drops they break into (looked up askew: along the noise's own axes its
    // cells showed as a grid)
    static const float3x3 kAskew = float3x3(.36,.48,-.8,-.8,.6,0,.48,.64,.6);
    float3 sd = mul(kAskew,dir), sq = mul(kAskew,q);
    float streak = puffb.SampleLevel(wrap,sd*(sh==SH_FAN ? 1.15 : .55)+sd*(rn-life*.5)*.13+off,0).y;
    float2 drop = puffb.SampleLevel(wrap,sq*(sh==SH_FINE ? .62 : .7)-sd*life*.12+off.zxy,0);
    float big = puffa.SampleLevel(wrap,sq*.16+off.yzx,0).w;
    float n = sh==SH_FINE ? drop.y*.55+big*.75 : lerp(streak,drop.y,.25+.35*rn)+(big-.37)*.3;
    // (what is left of it thins out as it ages; soft edged, a drop smaller than a pixel at most distances)
    float cut = lerp(.74,sh==SH_FINE ? .3 : .34,saturate(pow(env,.7)*1.15))+.12*life;
    float d = smoothstep(cut,cut+.3,n);
    // the fine mist among them
    float haze = saturate(env*1.3-.25)*saturate(big*2.2-.3)*(sh==SH_FINE ? .3 : .16)*(1-.5*life);
    return max(d,haze)*smoothstep(1.,.85,r);
}
// its march through the sphere: its cover, and how deep in it what shows is (0 the near side, 1 the far)
void SpeckMarch(float2 loc, float th, uint sh, float seed, float life, float vs, float jo, out float cover, out float deep) {
    float dz0 = 2*th/vs, T = 1, zsum = 0, wsum = 0;
    [loop] for (float s=0; s<vs; ++s) {
        float part = min(vs-s,1.);
        float z = -th+(s+jo*part)*dz0;
        float d = SpeckDensity(float3(loc,z),sh,seed,life);
        if (d<=.002) continue;
        float a = saturate(d*part)*(sh==SH_FINE ? .3 : .7);
        wsum += T*a, zsum += T*a*(z*.5+.5);
        T *= 1-a;
        if (T<.01) break;
    }
    cover = min((1-T)/.99,1.);
    deep = wsum>1e-5 ? zsum/wsum : .5;
}
// a volume's march steps for a particle of size sz at dist: fewer the more of the screen it covers. Not a whole number:
// the last step is the part of one left (PuffMarch, FlameMarch). Whole, their number changed across one puff with the
// distance, each change a hard curved line through its smoke
float VolumeSteps(float want, float dist, float sz) { return want*saturate(180*dist*camu.w*2/max(sz,.1)); }
void PuffMarch(float2 loc, float th, float seed, float t, float3 sl, float ext, float vs, float jo, bool lit, float firm,
               out float cover, out float shade, out float height) {
    // (its light's shadow as deep as before the puffs were made thinner to see through: thinned with them, each billow
    // was lit near evenly and a puff read as a soft round ball, its cauliflower shape shown only by its shading)
    float lext = ext*2.17*(firm>0 ? 1.3 : 1);
    // (marched only where its smoke can be, within kReach of its middle: a spilled puff's sphere mostly empty)
    float reach2 = kReach*kReach-dot(loc*.97,loc*.97);
    if (reach2<=0) { cover = 0, shade = 1, height = .5; return; }
    th = min(th,sqrt(reach2));
    ext *= 1+.6*firm;
    float lfirm = firm>0 ? .5 : 0;
    float dz0 = 2*th/vs;
    float T = 1, lsum = 0, hsum = 0, wsum = 0;
    [loop] for (float s=0; s<vs; ++s) {
        float part = min(vs-s,1.), dz = dz0*part;
        float3 sp = float3(loc*.97,-th+(s+jo*part)*dz0);
        // (its wisps in both passes: left out of the moments' cover, a puff's edge had cover there but no smoke in the
        // colour pass to light it, a dark outline round every puff)
        // (and worn away before its reach's end, which had cut the furthest wisps along a round arc)
        float d = PuffBillows(saturate(SmokeDensity(sp,seed,t,true)-smoothstep(1.3,kReach*.98,length(sp))),firm);
        if (d<=.002) continue;
        float tl = 1;
        // (the smoke toward the sun from one sample half way, not two: a third of the march's cost)
        if (lit) tl = exp(-PuffBillows(SmokeDensity(sp+sl*.5,seed,t,false),lfirm)*.84*lext);
        float a = 1-exp(-d*ext*dz);
        float w = T*a;
        lsum += w*tl, hsum += w*(sp.y*.5+.5), wsum += w;
        T *= 1-a;
        if (T<.01) break;
    }
    cover = min((1-T)/.99,1.);  // (whole where the march stops, at 1% left: no jump there, a contour in the smoke)
    shade = wsum>1e-5 ? lsum/wsum : 1;
    height = wsum>1e-5 ? hsum/wsum : .5;
}
// a flame (fire's and an explosion's fireball): a puff of burning gas marched along the view, its temperature from
// how far into its life it is (a fireball from about 2400 K cooling to a dull 900 K) and how dense it is there (the
// hot core, the cooler wisps), each step's light the blackbody's at its temperature, brighter as its fourth power,
// seen through the soot in front of it, the soot thickening as it cools until the flame is smoke. e the light given
// (linear), the soot's cover and colour out
// (the colours of the game's own fireballs by their brightness, measured from its pictures: black crust, a deep red, a
// red orange, orange, a pale yellow; linear)
float3 FireColour(float v) {
    v = saturate(v)*4;
    float3 c = v<1 ? lerp(float3(.006,.001,0),float3(.19,.004,0),v) : v<2 ? lerp(float3(.19,.004,0),float3(.95,.05,.004),v-1)
             : v<3 ? lerp(float3(.95,.05,.004),float3(1,.35,.04),v-2) : lerp(float3(1,.35,.04),float3(1,.82,.27),v-3);
    return c;
}
// the shaped flames at sp in a sphere of radius 1: how much burns there (d) and how hot (v)
void FlameShape(float3 sp, float r, uint sh, float3 off, float t, float life, out float d, out float v) {
    if (sh==SH_FLASH) {
        // a blast's flash: white hot in the middle, through orange to a deep red, torn along its flight outward,
        // sparks of it flung out to its edge
        float3 dir = sp/max(r,1e-3);
        float st = puffb.SampleLevel(wrap,dir*.3+dir*(r-life*.4)*.1+off,0).y;
        float dr = puffb.SampleLevel(wrap,sp.yzx*.8-dir*life*.1+off.zxy,0).y;
        float body = 1.08-r*1.6+(st-.5)*.8+(dr-.5)*.5;
        float bits = smoothstep(.68,.8,dr)*smoothstep(1.,.7,r);
        d = max(saturate(body*body*.75)*step(0,body),bits*.8);
        v = max(saturate(body)*1.2,bits*(.95-.5*r));
    } else {
        // tongues of flame: tall, rising, each narrowing to its tip, yellow at their hearts and red at their edges
        float3 q = float3(sp.x*.13,(sp.y-life*2-t*.25)*.035,sp.z*.13)+off;
        q.xz += (puffa.SampleLevel(wrap,q*2+.3,0).xz-.5)*.03;
        float n = puffa.SampleLevel(wrap,q*2.6,0).w*1.35+(puffb.SampleLevel(wrap,q*3.4,0).x-.13)*1.6;
        float body = n-.32-.42*saturate(sp.y*.5+.5)-smoothstep(.45,1.,length(sp.xz))*.5;
        d = saturate(body*4)*smoothstep(1.,.8,r);
        v = .3+body*1.5;
    }
}
float3 FlameMarch(float2 loc, float th, float seed, float t, float life, bool hot, uint sh, float bias, float vs, float jo,
                  out float cover) {
    float dz0 = 2*th/vs;
    float T = 1;
    float3 e = 0;
    // burning most of its life (a fireball's glow lasts as long as it burns, as the game's flipbooks show it), cooling
    // to sooty red only near its end; its soot thickening late
    float cool = smoothstep(.3,1.,life);
    // thick with soot (a fireball is opaque: its glowing surface is seen, not light summed through it)
    float soot = 4+3*cool;
    float3 off = float3(seed*7.1,seed*3.7,seed*5.3);
    [loop] for (float s=0; s<vs; ++s) {
        float part = min(vs-s,1.), dz = dz0*part;
        float3 sp = float3(loc*.97,-th+(s+jo*part)*dz0);
        // flames lick upward: the noise stretched along the camera's up, rising through the puff
        // (the sphere where the point is, the noise rising through it over the flame's life: with the clock's shift
        // in the sphere's place too, a flame was empty once the clock passed a few seconds, and fires and fireballs
        // drew nothing)
        // (worn away before its sphere's edge, which had cut the flames along a round arc)
        // (worn away before its sphere's edge, which had cut the flames along a round arc)
        float r = length(sp), d, v;
        if (sh==SH_FLASH || sh==SH_TONGUES) FlameShape(sp,r,sh,off,t,life,d,v);
        else {
            d = SmokeDensityAt(sp,float3(sp.x,sp.y*.75-life*1.8,sp.z),seed,t*2.2,true)-smoothstep(.82,.97,r);
            // its heat in cells, as the game's own fireballs: bright pockets of burning gas rolling through a dark red
            // and black crust (one even glow had been a pale peach coloured ball)
            float3 q = sp*float3(.21,.18,.21)+off-float3(0,life*.22+t*.01,0);
            q += (puffa.SampleLevel(wrap,q*1.3,0).xyz-.5)*.07;
            v = .5+(puffa.SampleLevel(wrap,q,0).w-.37)*3.1+(puffb.SampleLevel(wrap,q*1.4,0).x-.13)*3.
                +(puffb.SampleLevel(wrap,q*1.1,0).y-.5)*.35;
        }
        if (d<=.002) continue;
        float3 glow = FireColour(v+bias-cool*.75)*(1-cool*.35);
        float a = 1-exp(-d*soot*dz*2.5);
        // its light as much as it absorbs (Kirchhoff: emissivity is absorptivity), so thick flames show their
        // surface and hide those behind, never summing to a flat white
        e += T*glow*a;
        T *= 1-a;
        if (T<.01) break;
    }
    cover = min((1-T)/.99,1.);  // (as PuffMarch's: a hard edged patch in a fireball's core)
    return e;
}
