// a new particle of emitter e, its i-th: the family it throws off and how
P Born(E e, uint i) {
    // an impact's or a fragment's material (emitter fam bits 8 up), the family itself below
    uint mat = (e.fam>>8)&15u;
    e.fam &= 0xFFu;
    float4 r = Hash01(uint4(asuint(e.seed),i,e.fam,91u));
    float4 q = Hash01(uint4(asuint(e.seed),i,e.fam,92u));
    if (e.heat>9.5) {
        // one of the game's particles, ours from its birth: where it is, as fast, as large and for as long
        P g;
        uint gt = e.fam==F_FIRE || e.fam==F_EXPLOSION ? F_FLAME : e.fam;
        g.pos = e.pos, g.vel = e.vel, g.age = 0, g.life = max(e.life,.05), g.seed = q.x;
        g.carry = 0, g.pad = 0, g.grow = 0;
        if (gt==F_SPARK) {
            // (a spark flies, falls and bounces as ours do)
            g.fam = gt;
            g.life = clamp(e.life,.15,2.5);
            g.size = clamp(e.size*.25,.02,.09);
            return g;
        }
        uint cap = e.cap<0 ? 0u : (uint)clamp((log2(max(e.cap,1e-3))+6)*80,1.,2047.);
        g.fam = gt | P_GAME | (e.fam==F_EXPLOSION ? 0x900u : 0u) | (mat<<12) | (cap<<21);
        g.size = e.size, g.grow = e.grow, g.carry = e.accel, g.pad = e.tint;
        return g;
    }
    float z = r.x*2-1, a = r.y*6.2831853;
    float3 dir = float3(sqrt(saturate(1-z*z))*cos(a),z,sqrt(saturate(1-z*z))*sin(a));
    uint t = e.fam;
    // an explosion: a few dozen puffs of smoke whatever its size (hundreds piled into one dark ball), the rest
    // sparks and embers
    if (e.fam==F_EXPLOSION) {
        // mostly smoke: the debris throws the explosion's sparks and embers (d3d12 DebrisApply)
        // a fireball of flames first (they burn out into the smoke), then sparks and embers
        // the fireball first and most (as the game's own explosion flipbooks: an orange ball of flame), at least a
        // dozen flames whatever the count; its smoke a third or so, rolling out of it as it burns out
        // (each flame a whole fireball of the game's flipbook: about as many as the game's explosion draws)
        float pf = clamp(9.0/max(float(e.count),1.0),.15,.5);
        float ps = min(clamp(18.0/max(float(e.count),1.0),.2,.45),.95-pf);
        // (and burning fragments of what blew up: metal shards drawn as meshes, smoking and shedding embers)
        t = r.w<ps ? F_SMOKE : r.w<ps+pf ? F_FLAME : r.w<ps+pf+(1-ps-pf)*.15 ? F_SPARK : r.w<ps+pf+(1-ps-pf)*.22 ? F_SHARD : F_EMBER;
        if (t==F_SHARD) mat = M_METAL;
    }
    else if (e.fam==F_FIRE) t = r.w<.12 ? F_EMBER : r.w<.18 ? F_ASH : r.w<.6 ? F_FLAME : F_SMOKE;
    // an impact: its material's kinds by their shares
    uint fx = 0;
    if (e.fam==F_IMPACT) {
        float acc = 0;
        t = kImpact[mat*3].type, fx = mat*3;
        [unroll] for (uint k=0;k<3;++k) {
            acc += kImpact[mat*3+k].share;
            if (r.w<acc) { t = kImpact[mat*3+k].type; fx = mat*3+k; break; }
        }
    }
    else if (e.fam==F_TRACER) t = F_SPARK;
    else if (e.fam==F_GLOW) t = F_EMBER;
    float s = max(e.size,.2);
    P p;
    // heat -1 or -2: the spark or ember of one of the game's own particles (or of a sprite of its, on an aircraft):
    // born where it is, moving only as it moves (its velocity, nothing added: no scatter, fall, drag, wind or wake),
    // a brief glint on the game's own motion
    bool follow = e.heat<-.5 && (t==F_SPARK || t==F_EMBER);
    // heat 2 on smoke: a tracer's smoke (tracer_smoke), a thin trail of it left in the air along the shot
    bool trail = t==F_SMOKE && e.fam==F_SMOKE && e.heat>1.5 && e.heat<2.5;
    bool hot = (e.heat>.5 || e.heat<-1.5) && !trail;
    p.fam = t | (hot ? 0x100u : 0u) | (follow ? 0x200u : 0u) | (trail ? 0x400u : 0u) | (mat<<12);
    p.seed = q.x;
    p.age = 0;
    p.grow = 0;
    p.carry = 0;
    p.pad = 0;
    p.pos = e.pos+dir*s*.35*q.y;
    if (follow) {
        p.pos = e.pos;
        p.carry = e.vel;
        p.vel = 0;
        p.life = .15+.25*q.w;
        p.size = t==F_SPARK ? .04+.08*q.z*sqrt(s) : .05+.1*q.z*sqrt(s);
        return p;
    }
    // rain: anywhere in the box of half size s round the camera (e.pos, its top at the camera's height and above),
    // falling as the emitter's velocity says (the drops' speed with the wind's drift)
    if (t==F_RAIN) {
        p.pos = e.pos+float3((r.z*2-1)*s,(q.y*1.2-.2)*s,(r.w*2-1)*s);
        p.vel = e.vel*(.9+.2*q.z);
        p.life = 2.5+q.w;
        p.size = .012+.01*q.z;
        return p;
    }
    // an impact's kind (kImpact): its speed, life and size from its table entry, thrown out of the surface's side (up
    // here: the impact's facing is not told) and spread round it; sparks still carried by the struck thing's motion
    if (e.fam==F_IMPACT && t!=F_WATER && t!=F_MIST) {
        FxPart f = kImpact[fx];
        float3 d = normalize(float3(dir.x,abs(dir.y)*(1-f.up)+f.up*(.5+.5*q.y),dir.z));
        p.pos = e.pos+dir*s*.08*q.y;
        p.vel = e.vel*(t==F_SPARK ? 0 : .1)+d*lerp(f.v0,f.v1,q.z*q.z)*sqrt(max(s,.25));
        p.carry = t==F_SPARK ? e.vel : 0;
        p.life = lerp(f.l0,f.l1,q.w);
        p.size = lerp(f.s0,f.s1,frac(q.x*7.31))*(t==F_DUST || t==F_SMOKE ? max(s,1.) : sqrt(max(s,.25)));
        p.grow = t==F_DUST || t==F_SMOKE ? 1.4+1.6*q.y : 0;
        if (t==F_SHARD || t==F_LEAF) p.carry = float3((q.y-.5)*(t==F_LEAF ? 9 : 26),0,0);  // its tumble (radians a second)
        // torn vegetation over the tall grass: blades of it, its own colour
        float gh, gc; float3 gcol;
        if (t==F_LEAF && GrassAt(e.pos.xz,gh,gc,gcol) && gc>.15) { p.fam |= P_BLADE; p.pad = PackTint(gcol); }
        return p;
    }
    // a blast's burning fragment (metal): flung far, tumbling, smoking as it falls
    if (t==F_SHARD) {
        float se = clamp(s,1.,40.);
        p.fam |= P_BURNING*(q.y<.6 ? 1u : 0u);
        p.pos = e.pos+dir*se*.15*q.y;
        p.vel = e.vel*.3+float3(dir.x,abs(dir.y)*.8+.35,dir.z)*(6+18*q.z)*sqrt(se)*.35;
        p.life = 2.5+3*q.w;
        p.size = (.08+.22*q.z*q.z)*sqrt(se)*.6;
        p.carry = float3((q.y-.5)*22,0,0);
        return p;
    }
    // ash: grey flakes lifted off a fire, drifting far downwind
    if (t==F_ASH) {
        float se = min(s,8.);
        p.pos = e.pos+float3(dir.x,abs(dir.y),dir.z)*se*.3*q.y;
        p.vel = e.vel*.2+float3(dir.x*.6,1.5+2.5*q.z,dir.z*.6);
        p.life = 4+5*q.w;
        p.size = .025+.04*q.z;
        p.carry = float3((q.y-.5)*8,0,0);
        return p;
    }
    // sparks and embers move on as their source does: its velocity carried unchanged, their own scatter braked and
    // falling on top of it
    if (t==F_SPARK) {
        p.carry = e.vel;
        // fragments of hot metal: most slow and short lived, a few fast and long (a skewed spread, as a grinding
        // wheel's or a shell's are), small whatever the blast
        p.vel = dir*(5+34*q.z*q.z)*sqrt(s);
        p.life = .25+1.1*q.w*q.w;
        p.size = .025+.05*q.z*sqrt(min(s,4.));
    } else if (t==F_EMBER) {
        p.carry = e.vel;
        p.vel = dir*(2+6*q.z)*sqrt(s)+float3(0,2.5,0);
        p.life = 1.4+2.2*q.w;
        p.size = .05+.1*q.z*sqrt(s);
    } else if (t==F_WATER) {
        // a splash's sheet and column: thrown up steeply, the faster the more it breaks into fine drops (smaller,
        // longer lived, drifting as mist)
        p.vel = e.vel*.25+float3(dir.x*1.4,4+11*q.z*q.z,dir.z*1.4)*sqrt(s);
        p.life = .8+1.2*q.w;
        p.size = (.1+.22*q.z)*sqrt(s);
        p.grow = .6+.8*q.y;
    } else if (t==F_DUST) {
        // kicked up dust: thrown out wide along the ground (a base surge) with a column lifted over a blast's middle
        // (a quarter of it thrown up steeply), settling slowly
        float up = q.y<.25 ? .9+abs(dir.y) : abs(dir.y)*.4;
        p.vel = e.vel*.1+float3(dir.x,up,dir.z)*(1+3*q.z)*sqrt(s)+float3(0,.35,0);
        p.life = 3+4*q.w;
        p.size = s*(.35+.4*q.z);
        p.grow = 1.6+2*q.y;
    } else if (t==F_MIST) {
        p.vel = e.vel*.1+dir*(.3+q.z);
        p.life = 4+4*q.w;
        p.size = s*(.5+.5*q.z);
        p.grow = .8+q.y;
    } else if (t==F_FLAME && e.fam==F_EXPLOSION) {
        // the fireball: burning gas thrown out of the blast and braked by the air, rising as it burns out (about a
        // second), from the blast's middle (the hotter, flagged hot)
        float se = clamp(s,2.,60.);
        p.fam |= 0x900u;  // hot, and a fireball (drawn from the game's own flipbook when its atlas is made)
        p.pos = e.pos+dir*se*(.05+.3*q.y);
        p.vel = e.vel*.15+dir*(2+4*q.z)*sqrt(se)+float3(0,1.5,0);
        p.life = 1.0+1.3*q.w;
        p.size = se*(.2+.24*q.z);
        p.grow = .9+.9*q.y;
    } else if (t==F_FLAME) {
        // a fire's flames: tongues of burning gas from the burning thing's base, rising fast, short lived
        float se = min(s,8.);
        p.pos = e.pos+float3(dir.x,dir.y*.3,dir.z)*se*.3*q.y;
        p.vel = e.vel*.2+float3(dir.x,0,dir.z)*.4*sqrt(se)+float3(0,(1.5+2*q.z)*sqrt(se)*.6,0);
        p.life = .45+.6*q.w;
        p.size = se*(.18+.22*q.z);
        p.grow = .4+.5*q.y;
    } else if (e.fam==F_EXPLOSION) {
        // thrown out of the blast in every direction and braked hard by the air (cssim), sizes from small to large,
        // then rising, spreading and going: an uneven, billowing cloud about the blast's own size, for a few seconds
        float se = clamp(s,2.,60.);
        p.pos = e.pos+dir*se*(.1+.45*q.y);
        p.vel = e.vel*.15+dir*(1.5+3.5*q.z)*sqrt(se)+float3(0,1,0);
        p.life = 3+3.5*q.w;
        p.size = se*(.12+.16*q.z*q.z);
        p.grow = 1.3+1.4*q.y;
    } else if (trail) {
        // a tracer's smoke: small puffs left where it passed, hardly moving, spreading a little and thinning as the
        // air takes them (the curl noise below bends the line into the wavering trail a burning tracer leaves)
        p.pos = e.pos+dir*s*.08*q.y;
        p.vel = dir*(.1+.3*q.z);
        p.life = 3+3*q.w;
        p.size = s*(.55+.45*q.z);
        p.grow = .7+.6*q.y;
    } else {  // smoke
        bool fiery = e.fam==F_FIRE;
        float se = min(s,fiery ? 4. : 6.);
        p.vel = e.vel*.15+dir*(.5+1.8*q.z)*sqrt(se)+float3(0,fiery ? 1.5 : .4,0);
        p.life = 2.5+2.5*q.w;
        p.size = se*(fiery ? .25+.3*q.z*q.z : .22+.28*q.z);
        p.grow = 1+1.2*q.y;
    }
    return p;
}

