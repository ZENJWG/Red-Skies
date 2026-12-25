// the game's own particles, captured: its quads with its texture
VO vsquad(uint vid : SV_VertexID) {
    VO o = (VO)0;
    QV v = quads[vid];
    o.wp = v.pos;
    o.mv = v.vel;
    float gain = 1;
    if (v.hw>0) {
        // a tracer's streak, built here from its middle, axis and width: the game's is a flat strip fixed in the
        // world, gone to nothing seen edge on (from behind a plane flying straight, firing ahead). Its length kept
        // along its axis, its width turned to face the camera and at least three pixels across (camu.w is half a
        // pixel: the old minimum came out a pixel wide, which the texture's soft edges dimmed to nothing); seen end
        // on, a dot of light as long as it is wide (its head). Its place and motion are the game's own
        bool alu = (v.info&0x400u)!=0;
        float along = alu ? v.loc.x : v.loc.y, across = alu ? v.loc.y : v.loc.x;
        float3 A = v.vel, V = v.pos-eye.xyz;
        float dist = max(length(V),1e-3);
        V /= dist;
        float hw = max(v.hw,dist*camu.w*3.);
        float3 S = cross(A,V)+camr.xyz*(length(A)*.02+1e-5);
        float3 Ap = A-V*dot(A,V);
        float lp = length(Ap);
        float3 Ad = lp>1e-5 ? Ap/lp : camu.xyz;
        o.wp = v.pos+A*along+Ad*(along*max(hw-lp,0.))+normalize(S)*(across*hw);
        // as bright over the wider strip as the thin one was, but not dimmed below 80%: it is a light seen from far
        gain = max(v.hw/hw,.8);
        // seen end on (shorter on screen than wide, a dot): its near end, perspective's larger, covers the dot, and a
        // tracer's texture fades to nothing toward its tail (the end toward a camera behind the guns), so the dot
        // showed the faded tail alone. psquad then takes the brightest of its texture along its length: mv.x half
        // that span, mv.y how much a dot it is (the motion pass skips tracers: mv unused there)
        o.mv = float3(v.pad.y,1-smoothstep(hw,hw*3,lp),0);
    }
    // the sun's pass: a puff's quad turned to face the sun about its middle (the game built it facing the view)
    bool streak = (v.info&0x800u)!=0;  // (a long streak keeps its quad: turned about its middle by its size, a square)
    // (a puff's quad already grown kSpill times about its middle when captured, info 0x8000: its smoke's sphere the
    // same, its billows free to spill past the circle the game's quad holds)
    float ss = v.size*((v.info&0x8000u)!=0 ? kSpill : 1);
    if (mom.w>.5 && v.hw<=0 && any(v.loc!=0) && !streak)
        o.wp = v.pos+(camr.xyz-mcr.xyz)*v.loc.x*ss+(camu.xyz-mcu.xyz)*v.loc.y*ss;
    float4 q = ToClip(o.wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.uv = v.uv;
    o.loc = v.loc;
    o.col = float4(v.col&255u,(v.col>>8)&255u,(v.col>>16)&255u,v.col>>24)/255.0;
    // (par.y: a puff's own fade, what of it is missing (MpGhosts: pad[1]); a streak's pad[1] is its texture's span)
    o.par = float4(gain,(v.info&0x800u)!=0 || v.hw>0 ? 0 : saturate(v.pad.y),v.size,v.pad.x);
    o.info = v.info;
    return o;
}

PO psquad(VO i) {
    g_pos = i.pos, g_wp = i.wp;
    uint fam = i.info&0xFFu;
    bool add = (i.info&0x100u)!=0, premul = (i.info&0x200u)!=0;
    float4 tx = QTEX(i.info).Sample(wrap,i.uv);
    float4 c = tx*i.col;
    // premultiplied:, its colour taken back out of its alpha; additive (ONE, ONE), its alpha ignored as the blend did
    if (premul) { if (add) c.a = 1; else c.rgb = c.a>1e-3 ? c.rgb/c.a : 0; }
    float dist = length(i.wp-eye.xyz);
    float size = max(i.par.z,.1);
    g_sun_r = size;
    // a tracer is a thin streak: softened against the scene and the camera over its width, not its length
    // (which faded the tracers near the guns, and over water close below, out altogether)
    // (a puff's quad drawn kSpill times the game's: its place on the game's quad, its billows free to spill past its
    // sphere's edge to the larger quad's)
    bool streak = (i.info&0x800u)!=0, rib = (i.info&0x4000u)!=0;
    bool spill = (i.info&0x8000u)!=0;
    if (spill) i.loc *= kSpill;
    float r2 = dot(i.loc,i.loc);
    bool onquad = any(i.loc!=0);
    float rs2 = spill ? r2/(kSpill*kSpill) : r2;
    // (a spilled puff's quad mostly empty: left at once past kReach of its swirled middle, as psgpu's)
    if (spill && !streak && length(i.loc*.97-SpillSwirl(i.wp,size))>kReach) discard;
    // (a shock ring often lies on the water or the ground: softened over a little depth, not its size)
    float soft = SoftFade(i.pos,dist,fam==F_TRACER ? min(size,.5) : fam==F_SHOCKWAVE ? min(size,1.5) : size,
                          onquad && fam!=F_TRACER && fam!=F_SHOCKWAVE
                              ? sqrt(saturate(1-(spill ? r2/(kSpillDepth*kSpillDepth) : rs2))) : 1);
    float th = onquad ? sqrt(saturate((spill ? kSpill*kSpill : 1)-r2)) : 1;
    float seed = i.par.w;
    // no vanilla picture on a puff: smoke, dust, mist, spray and sparks take only the game's colour, fade and flipbook
    // from its texture (the average over it, the top of its mips) and draw a shape of ours. Their pictures (blast3's
    // dark starburst, the water drops' ragged white discs, the spark bursts) had read as balls of radial spikes
    float4 avg = QTEX(i.info).SampleLevel(wrap,i.uv,14)*i.col;
    if (premul) { if (add) avg.a = 1; else avg.rgb = avg.a>1e-3 ? avg.rgb/avg.a : 0; }
    if (onquad && fam!=F_FIRE && fam!=F_EXPLOSION && fam!=F_TRACER && fam!=F_SPARK) {
        // the game's colour; its shape and opacity are the volume's (below)
        if (add) c = float4(avg.rgb*2,1);
        else c = float4(avg.rgb,1);
    }
    if (fam==F_FIRE || fam==F_EXPLOSION) {
        // burning: the texture's light, hotter where it is bright, with a volume's turbulence when volumetric
        uint steps = dist>lim.z ? 0 : (uint)opts.z;
        // fewer steps the more of the screen it covers (a close fireball's every pixel marched had slowed the frame)
        steps = min(steps,(uint)max(1.,opts.z*saturate(180*dist*camu.w*2/max(size,.1))+.5));
        float flick = 1;
        if (steps>0 && !onquad) {
            float acc = 0;
            float jo = MarchOffset(i.pos.xy,.5);
            [loop] for (uint s=0; s<steps; ++s) {
                float z = (float(s)+jo)/float(steps)*2-1;
                acc += Fbm(float3(i.loc*2.2+seed*9,z*th*1.5+eye.w*1.7));
            }
            flick = .6+.8*acc/float(steps);
        }
        if (onquad) {
            // the game's fire and fireballs (its sprites, as the game moves them): burning gas of ours marched as a
            // volume through each one's sphere (FlameMarch, as our own flames), its light seen through its own soot,
            // not the game's picture on a flat card (its spiked starburst had drawn as white balls of radial spikes).
            // How bright and how far into its life from the picture's average (the top of its mips: the game's fade
            // and flipbook carried through): a fireball bright and young, cooling to soot as it fades
            if (r2>=1) discard;
            float amp = saturate(dot(avg.rgb,float3(.3,.59,.11))*(add ? 2.2 : 1.6));
            float lq = fam==F_EXPLOSION ? lerp(.8,.1,amp) : .3;
            float vs = clamp(VolumeSteps(opts.z,dist,size),3.,10.);
            float cover;
            // (its depth for the moments on its sphere, as the smoke's)
            g_wp = i.wp+normalize(eye.xyz-i.wp)*th*size*.5;
            LeaveHidden(g_wp);
            float3 e = FlameMarch(i.loc,th,seed,eye.w*.35+seed*7,lq,fam==F_EXPLOSION,0u,0.,vs,MarchOffset(i.pos.xy,.5),cover);
            float3 g = pow(max(e,0),1/2.2);
            if (add) c = float4(g*amp,1);
            else c = float4(min(g/max(cover,.05),4.),saturate(cover*saturate(avg.a*2)));
        } else {
        float lum = dot(c.rgb,float3(.3,.59,.11));
        // its temperature from how bright the texture burns there: the dim edges a deep red, an orange body, a
        // yellow orange core. The game's fireball sprites last seconds and stack, so the lift stays small: a hotter
        // core (3000 K, nearly doubled) had kept a cream white flash burning in the smoke
        float hot = saturate((lum-.25)/.75);
        float3 hotc = Blackbody(1000+1500*hot*hot);
        c.rgb = lerp(c.rgb,hotc*lum,.55)*(1.0+.35*hot*hot)*flick;
        }
        // faded to nothing before the sprite's edges: the brightening above lifted its texture's faint border, and a
        // gun's flame over a bright sky showed its quad as a square cut out of the air
        if (onquad) c *= 1-smoothstep(.72,.98,max(abs(i.loc.x),abs(i.loc.y)));
        // faded out as the camera flies into it: a large fireball (a blimp's) close by had covered the screen in its
        // added light, stacked sprite over sprite
        c *= smoothstep(0.,1.,saturate((dist-size*.5)/max(size*1.5,.5)));
    } else if (fam==F_TRACER) {
        // a pyrotechnic tracer (a pellet of magnesium and a strontium or barium salt burning in its base): white hot
        // where it burns, the salt's colour (the game's texture's tint) in the glow round it, the streak the
        // shutter's. Brighter with distance, as a real one reads for kilometres: far off it is under a pixel wide and
        // would otherwise fade to nothing. Its shape, place and motion are the game's own
        if (i.mv.y>0 && i.mv.x>0) {
            // a dot (end on): the brightest of the texture along the tracer's length, its head, where it burns
            bool alu = (i.info&0x400u)!=0;
            float ua = alu ? i.uv.x : i.uv.y, la = alu ? i.loc.x : i.loc.y;
            float mid = ua-la*i.mv.x;
            float4 best = c;
            float bl = max(c.r,max(c.g,c.b))*c.a;
            [unroll] for (int k=0; k<9; ++k) {
                float2 u2 = i.uv;
                float t = mid+(k/4.-1)*i.mv.x*.95;
                if (alu) u2.x = t; else u2.y = t;
                float4 s = QTEX(i.info).SampleLevel(wrap,u2,0)*i.col;
                if (premul) { if (add) s.a = 1; else s.rgb = s.a>1e-3 ? s.rgb/s.a : 0; }
                float sl = max(s.r,max(s.g,s.b))*s.a;
                if (sl>bl) best = s, bl = sl;
            }
            c = lerp(c,best,i.mv.y);
        }
        float lum = max(c.r,max(c.g,c.b));
        float3 tint = c.rgb/max(lum,1e-4);
        float core = smoothstep(.55,1.,lum);
        float reach = 1+smoothstep(150.,2500.,dist);
        // the burning pellet: magnesium white hot at its heart, the strontium salt's deep red orange in the flame round
        // it (most tracers of the time burned red; the game's own tint kept in it), flickering as the composition
        // burns unevenly
        float3 salt = normalize(lerp(tint,float3(1,.32,.12),.55)+1e-4)*1.6;
        float flick = .85+.15*sin(eye.w*55+i.par.w*23)*sin(eye.w*31+i.par.w*7);
        c.rgb = lerp(salt,float3(1,.95,.88),core*core)*lum*(1.6+3*core)*reach*flick*(i.par.x>0 ? i.par.x : 1.);
    } else if (fam==F_SPARK) {
        // sparks of ours, not the game's spark burst (a starburst on the explosion's large card): a few small hot
        // points scattered over the inner third of the card and a faint core, as bright as the picture was on average
        if (onquad) {
            float amp = saturate(dot(avg.rgb,float3(.3,.59,.11))*(add ? 3 : 2));
            float sp = .5*exp(-r2*160);
            [unroll] for (int k=0; k<6; ++k) {
                float2 h = frac(sin(float2(seed*91.7+k*12.9898,seed*47.3+k*78.233))*43758.5453);
                float2 d = i.loc-(h-.5)*.7;
                sp += exp(-dot(d,d)*2500);
            }
            c = float4(Blackbody(2300.)*1.25*3*amp*sp,1);
            if (!add) c.a = saturate(sp);
        } else c.rgb *= 2.2;
    } else if (fam==F_SHOCKWAVE) {
#ifdef MOMENTS
        return Out2(0,0,0,i.wp);  // (a thin front: no cover worth a moment, no shadow)
#endif
        // a blast's shock front, ours where the game puts its ring (its place, size, turn and fade; its picture of
        // radial streaks not used). In the air it shows only as the condensation it leaves for an instant (a Wilson
        // cloud: a thin white veil just behind the front, Glasstone and Dolan 2.47): a thin bright shell near the
        // card's edge, rippled and broken by noise round it, fine streaks of ours across it, a faint veil inside. A
        // ring of fire: the same front of burning gas, white yellow at the front through orange to a dull red behind
        // The game ring's own colour (its picture's average, the top of its mips): a blue ring bluish, a ring of
        // fire burning. Its noise over the card, not by angle alone: noise by angle had drawn rays from the middle
        // to the rim, a white starburst in place of the game's ring
        float3 tint = avg.rgb/max(max(avg.r,max(avg.g,avg.b)),1e-4);
        bool fire = (i.info&0x2000u)!=0 || (tint.b<.55 && tint.g>.3);
        float r = length(i.loc);
        float2 dir = i.loc/max(r,1e-4);
        float n = Fbm(float3(dir*2.3+seed*7.1,eye.w*.6));
        float rip = Noise3(float3(dir*9.+seed*3.3,eye.w*1.3));
        float fine = Fbm(float3(i.loc*6.+seed*11.,seed+eye.w*.3));
        float r0 = .8+(n-.5)*.08;
        // a volume, a thin spherical shell (the front), not a ring drawn on a card: the length of each view through
        // it worked out exactly (the sphere's chord less the hollow's), so it is brightest just inside its rim where
        // a view runs along the shell, as a real shock front seen from outside is
        float w = .05+.035*rip, ro = r0+w, ri = r0-w;
        float chord = sqrt(max(ro*ro-r*r,0))-sqrt(max(ri*ri-r*r,0));
        float front = saturate(chord/sqrt(ro*ro-ri*ri))*saturate(n*1.6-.15);
        float veil = smoothstep(.3,r0,r)*(1-smoothstep(r0-.02,r0+.06,r))*.3*(.5+Fbm(float3(i.loc*3.+seed*5.,eye.w*.4)));
        float streak = lerp(.55,1.25,fine);
        float edge = 1-smoothstep(.92,1.,r);
        // the game's fade: its colour's (added) or its alpha's (blended)
        float amp = saturate(add ? max(i.col.r,max(i.col.g,i.col.b))*1.3 : i.col.a*1.3);
        float a = saturate(front*.9+veil)*streak*edge*amp;
        if (fire) {
            float h = saturate(front*1.1+.2*fine);
            float3 hot = Blackbody(900+1500*h)*(.5+1.1*h*h)*(.9+.1*sin(eye.w*23+r*17));
            c = float4(hot,a);
        } else {
            float3 V = normalize(eye.xyz-i.wp);
            float3 lin = lerp(float3(.9,.92,.95),tint*.95,.6)*Lit(i.wp,V,1)*(.85+.5*front);
            c = float4(pow(saturate(lin),1/2.2),a);
        }
    } else {
        // smoke, dust, mist, spray: lit as a volume of the texture's shape that shades itself. Spray takes the sea's
        // white blue green whatever the texture's tint
        bool wet = fam==F_WATER || fam==F_MIST;
        if (fam==F_WATER) c.rgb = lerp(c.rgb,max(dot(c.rgb,float3(.3,.59,.11)),.55)*float3(.8,.95,1.),.75);
        // a trail ribbon (no place on a puff: a rocket's smoke stretched along its path): grey white whatever the
        // texture's tint, which the low sun's light had turned a muddy brown
        if (!onquad || rib) c.rgb = lerp(c.rgb,max(dot(c.rgb,float3(.3,.59,.11)),.5)*float3(.93,.94,.96),.8);
        // (a puff: nothing of it past its sphere, in its quad's corners, and nothing with the camera in it (NearFade):
        // left before the march, which had run for every pixel of them, a close one's over the whole screen, layer
        // on layer, an explosion's smoke taking 15 ms of the GPU)
        bool puff = onquad && !streak;
        // (its depth for the moments on its sphere, half way to its near surface, as psgpu's: on their flat cards a
        // cloud's puffs, all but on top of each other, flipped in front of and behind each other, flashing)
        if (puff) g_wp = i.wp+normalize(eye.xyz-i.wp)*min(th,kSpillDepth)*size*.5;
        float nf = puff ? NearFade(dist,size) : 1;
        if (puff && (nf<.003 || r2>=(spill ? kSpill*kSpill : 1))) discard;
        uint steps = dist>lim.z ? 0 : (uint)opts.y;
        // fewer steps the more of the screen it covers (close smoke after an explosion had slowed the frame)
        steps = min(steps,(uint)max(1.,opts.y*saturate(180*dist*camu.w*2/max(size,.1))+.5));
        float shade = 1;
        float3 nrm = normalize(eye.xyz-i.wp);
        if (streak) {
            // a long streak (a splash's jet thrown out of the water, smoke drawn out along its flight): streaming
            // filaments of ours along it, soft across, thinning toward both ends, broken into strands and drops; as
            // thick as the game's colour and fade say, lit flat as thin spray is (no volume to shade itself)
            bool alx = (i.info&0x1000u)!=0;
            float al = alx ? i.loc.x : i.loc.y, ac = alx ? i.loc.y : i.loc.x;
            // A volume, not a flat card: a long cylinder round its axis marched along the view through it (soft
            // across, thinning toward both ends), its 3D noise broken into strands and drops, each step lit by the
            // sun through the streak toward it. A smoke trail's ribbon (0x4000): no taper (its ends are the next
            // segment's), its billows fixed in the world and drifting up, so the segments run on into each other
            float tc = sqrt(saturate(1-ac*ac));
            float taper = rib ? 1 : pow(saturate(1-al*al),.7);
            float3 sl = float3(dot(sun.xyz,camr.xyz),dot(sun.xyz,camu.xyz),dot(sun.xyz,normalize(i.wp-eye.xyz)));
            float3 wq = i.wp*.32+float3(0,-eye.w*.25,0);
            const uint vss = 4;
            float dzs = 2*tc/float(vss), T = 1, lsum = 0, wsum = 0;
            float ext = 3.*(add ? 1 : saturate(avg.a*2.2));
            [loop] for (uint s=0; s<vss; ++s) {
                float z = -tc+(float(s)+.5)*dzs;
                float3 q = rib ? wq+float3(ac*.8,0,z*.8) : float3(ac*3.2,al*.6,z*3.2)+float3(seed*13,seed*29,eye.w*.3);
                float body = exp(-(ac*ac+z*z)*(rib ? 3. : 4.))*taper;
                float dd = saturate(body*(.45+1.1*Fbm(q))-.18)*(.55+.7*Fbm(q*2.3+7.1));
                if (dd<=.002) continue;
                float tl = exp(-saturate(body*(.45+1.1*Fbm(q+sl*.6))-.18)*1.5);
                float a = 1-exp(-dd*ext*dzs*3);
                lsum += T*a*tl, wsum += T*a;
                T *= 1-a;
            }
            float d = 1-T;
            shade = wsum>1e-5 ? lsum/wsum : 1;
            if (add) c.rgb *= d;
            else c.a = d;
            steps = 0;
        }
        if (onquad && !streak) nrm = normalize(i.loc.x*camr.xyz+i.loc.y*camu.xyz+nrm*th);
        float self = saturate(dot(nrm,sun.xyz)*.5+.5);
        if (onquad && !streak) {
            // a puff: a volume of smoke marched along the view through its sphere, front to back. Its opacity from its
            // density (as thick as the game's colour and fade say), lit by the sun through itself (the light left
            // after the smoke between each step and the sun): bright where the sun falls on it, dark in its core and
            // on its far side, thin wisps glowing. A plane's wake through it swirls it and clears a rolling tunnel
            float4 wk = wind.w>.5 ? WakeAt(i.wp) : 0;
            float2 swirl = float2(dot(wk.xyz,camr.xyz),dot(wk.xyz,camu.xyz))/max(size,1.)*.7;
            swirl *= min(1.0,(spill ? kSwirl : .3)/max(length(swirl),1e-4));
            float3 sl = float3(dot(sun.xyz,camr.xyz),dot(sun.xyz,camu.xyz),dot(sun.xyz,normalize(i.wp-eye.xyz)));
            float jo = MarchOffset(i.pos.xy,.5);
            // its opacity our own, not the game's sprite alpha: the family's density (as our own puffs', psgpu) and
            // its own fade in and out (MpGhosts). The sprite's alpha had made every puff all but equally thick
            float ba = fam==F_DUST ? .4 : fam==F_WATER ? .55 : fam==F_MIST ? .22 : .3;
            float thick = saturate(ba*2.6*(1-i.par.y))*(1-.95*saturate(wk.w*1.5));
            // (half as dense and firm as they were: all but opaque, hard edged, they were solid cutouts that blinked
            // on and off over each other as they moved)
            float ext = 3.*thick;
            float cover, height;
            float vs = dist>lim.z ? 3. : clamp(VolumeSteps(opts.y,dist,size),3.,12.);
#ifdef MOMENTS
            // (as few as 3 steps: at least 4 had undone the fewer for a puff over much of the screen, the budget's
            // halving and its far smoke drawn flat, so an explosion's smoke kept the frame slow at every step of it;
            // 2 left its march's noise showing as a grid of dots over the smoke)
            PuffMarch(i.loc-swirl/.97,th,seed,eye.w,sl,ext,vs,jo,false,wet ? 0. : .25,cover,shade,height);
#else
            LeaveHidden(g_wp);
            PuffMarch(i.loc-swirl/.97,th,seed,eye.w,sl,ext,vs,jo,true,wet ? 0. : .25,cover,shade,height);
#endif
            // the sky's light from above, less deep inside (the dense heart darker than its rim)
            shade = shade*saturate(suncol.w/2+.25)+(1-saturate(suncol.w/2+.25))*.6;
            c.rgb *= .7+.45*height;
            if (add) c.rgb *= cover;
            else c.a = cover;
        } else if (steps>0) {
            // marched toward the sun through the puff's sphere: the light left after its density
            float tr = 0;
            float3 sl = float3(dot(sun.xyz,camr.xyz),dot(sun.xyz,camu.xyz),dot(sun.xyz,normalize(i.wp-eye.xyz)));
            float jo = MarchOffset(i.pos.xy,1.);
            [loop] for (uint s=1; s<=steps; ++s) {
                float3 q = float3(i.loc,0)+sl*((float(s)-1+jo)/float(steps))*1.2;
                float rr = dot(q,q);
                if (rr<1) tr += (1-rr)*(.6+.8*Fbm(q*1.8+seed*11+eye.w*.05));
            }
            shade = exp(-tr*2.2/float(steps)*saturate(suncol.w/2+.25));
        } else if (!streak) {
            shade = lerp(1,.3+.7*self,saturate(suncol.w/4));
        }
        // the texture's colour into linear light, lit, and back to the frame's gamma (as the debris' smoke)
        if (wet) shade = lerp(shade,1,.6);
        if (sun.w>.5) c.rgb = pow(saturate(pow(max(c.rgb,0),2.2)*Lit(i.wp,nrm,shade)*(wet ? 1.5 : 1.15)),1/2.2);
        if (add) c.rgb *= nf; else c.a *= nf;
    }
    // a tracer is a light: the haze dims it far less than it hides a puff of smoke (faded out altogether toward the
    // fog's end, the tracers fired ahead were gone a short way past the guns)
    c.a *= soft*(fam==F_TRACER ? lerp(Fog(dist),1.,.8) : Fog(dist));
#if defined(OIT) || defined(MOMENTS)
    if (fam==F_FIRE || fam==F_EXPLOSION) {
        // burning: its light given off (seen through the smoke in front of it), a thin soot that hides what is behind
        float f = soft*Fog(dist);
        float lum = saturate(max(c.r,max(c.g,c.b)));
        // (a flame's ribbon, a rocket's motor flame trailed along its path (no place on a puff: loc 0), only its light:
        // its soot laid a second smooth brown trail along the rocket's whole path beside the smoke trail's puffs)
        float soota = onquad ? (add ? .18*lum : saturate(c.a)*.45)*f : 0;
        float3 e = (add ? c.rgb : c.rgb*saturate(c.a))*f;
        return Out2(float3(.06,.055,.05),soota,e,g_wp);
    }
#endif
    if (c.a<.003 && !add) discard;
#if defined(OIT) || defined(MOMENTS)
    return Out(c.rgb,c.a,dist);
#else
    if (any(!isfinite(c))) discard;
    PO o;
    o.c = float4(clamp(c.rgb,0,64)*saturate(c.a),add ? 0 : saturate(c.a));
    return o;
#endif
}

// the particle viewer's vanilla side: the game's own sprite as the game draws it, flat, its picture times its colour,
// blended as the game blends it (premultiplied over: alpha, or light added with no cover)
float4 psvanilla(VO i) : SV_Target {
    float4 c = QTEX(i.info).Sample(wrap,i.uv)*i.col;
    bool add = (i.info&0x100u)!=0;
    return float4(c.rgb*c.a,add ? 0 : c.a);
}

// the effects' own motion for the upscaler and the frame generator (D3D12Backend::EffectsMotion): a pixel an effect
// covers moved as the effect moves at its own depth (the camera's move, and the effect's velocity over the frame),
// not as the scene behind it, weighted by how much the effects changed it (the reactive mask, t4) and by the shape's
// cover. pvp holds this frame's clip space to last frame's (the upscaler's), wind.xy the jitter, sim.x the step
float4 EffectMotionR(float4 pos, float3 wp, float3 vel, float w, float react) {
    w *= saturate(react/.85);
    if (w<.01) discard;
    float2 ndc = float2(pos.x*scr.z*2-1,1-pos.y*scr.w*2)-wind.xy;
    float4 c = float4(ndc,pos.z,1);
    float4 q = float4(dot(pvp[0],c),dot(pvp[1],c),dot(pvp[2],c),dot(pvp[3],c));
    float2 prev = q.w>1e-6 ? q.xy/q.w : ndc;
    float4 a = ToClip(wp), b = ToClip(wp-vel*sim.x);
    // (its own motion at most a hundredth of the screen's width a frame: never a long drag, whatever the velocity)
    if (a.w>1e-3 && b.w>1e-3) {
        // (its length in the screen's width: x across is 2, y scaled by the height over the width)
        float2 own = b.xy/b.w-a.xy/a.w;
        prev += own*min(1.,.02/max(length(own*float2(1,scr.y*scr.z)),1e-6));
    }
    float2 mv = prev-ndc;
    return float4(mv.x*.5*scr.x,-mv.y*.5*scr.y,0,w);
}
float4 EffectMotion(float4 pos, float3 wp, float3 vel, float w) {
    return EffectMotionR(pos,wp,vel,w,tex2.Load(int3(pos.xy,0)).r);
}
