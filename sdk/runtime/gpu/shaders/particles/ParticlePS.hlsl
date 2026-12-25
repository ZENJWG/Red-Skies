PO psgpu(VO i) {
    g_pos = i.pos, g_wp = i.wp;
    uint t = (uint)i.par.x;
    float life = i.par.y, sz = i.par.z, seed = frac(i.par.w);
    g_sun_r = sz;
    uint flags = (uint)i.par.w;  // its family's bits over 8: 1 hot, 2 following, 4 a tracer's smoke
    bool hot = (flags&3u)!=0, trail = (flags&4u)!=0;
    bool game = (flags&0x1000u)!=0;  // ours in one of the game's particles' place (P_GAME): its smoke's colour in col
    float dist = length(i.wp-eye.xyz);
    if (t==F_RAIN) {
        // a falling drop as a shutter sees it (Garg and Nayar): a tiny lens showing the sky all round it, so a faint
        // streak of the sky's own light, brightest looking toward the sun (its forward scattering), thin, tapered at
        // both ends, and fainter far off where the drops blur into the haze
        float across = exp(-i.loc.x*i.loc.x*3.5);
        float along = 1-smoothstep(.6,1.,abs(i.loc.y));
        float3 V = normalize(i.wp-eye.xyz);
        float fwd = HG(dot(V,sun.xyz),.8)*12.566;
        float3 c = amb.rgb*1.2+suncol.rgb*sun.w*(.06+.05*saturate(fwd));
        float a = .18*across*along*smoothstep(0,.08,life)*(1-smoothstep(.85,1,life))*SoftFade(i.pos,dist,.2)*Fog(dist)
                  *lerp(1.,.4,saturate(dist/80));
        return Out(pow(saturate(c),1/2.2),a,dist);
    }
    // (a smoke or dust puff's quad kSpill times its size: its place in its sphere, its billows free to spill past it)
    bool spill = GpuSpill(t,flags);
    if (spill) i.loc *= kSpill;
    float r2 = dot(i.loc,i.loc), ks2 = spill ? kSpill*kSpill : 1, rs2 = r2/ks2;
    if (rs2>=1) discard;
    // (with the camera in it, nothing: left before its march, as psquad's)
    if (t!=F_FOAM && NearFade(dist,sz)<.003) discard;
    // (a spilled puff's quad is mostly empty: past kReach of its swirled middle it is left at once, before anything
    // else is done for it. Done after, its quads' 3.5 times the pixels took 8 to 30 ms in an explosion)
    float4 wk = wind.w>.5 && (spill || t==F_MIST || t==F_WATER || t==F_SMOKE) ? WakeAt(i.wp) : 0;
    float2 swirl = float2(dot(wk.xyz,camr.xyz),dot(wk.xyz,camu.xyz))/max(sz,1.)*.7;
    swirl *= min(1.0,(spill ? kSwirl : .3)/max(length(swirl),1e-4));
    if (spill && length((i.loc-swirl)*.97)>kReach) discard;
    if (t==F_FOAM) {
        // foam on the water: bubbly patches (two scales of noise) thinning from the inside out as it spreads, lit by
        // the sky and the sun on a level surface
        float n = Fbm(float3(i.loc*2.6,seed*17+life*.6));
        float cells = Fbm(float3(i.loc*7.,seed*5+life*.3));
        float a = saturate((n*1.1+cells*.6-.55-life*.55)*3)*(1-r2)*(1-smoothstep(.7,1.,life))*smoothstep(0,.06,life)
                  *Fog(dist)*.85;
        float3 c = amb.rgb*.95+suncol.rgb*sun.w*saturate(sun.y)*.8;
        return Out(pow(saturate(c),1/2.2),a,dist);
    }
    float soft = SoftFade(i.pos,dist,sz,sqrt(saturate(1-(spill ? r2/(kSpillDepth*kSpillDepth) : rs2))));
    uint mat = game ? 0u : (flags>>4)&15u;
    uint shp = ShapeOf(flags);
    [branch] if (shp!=0 && t!=F_FLAME) {
        // drops and clods (SpeckMarch): solid bits lit by the sun and the sky, those deeper in a little darker; drops
        // white water, glowing with the sun behind them
        g_wp = i.wp+normalize(eye.xyz-i.wp)*sqrt(1-r2)*sz*.5;
        LeaveHidden(g_wp);
        float cover, deep;
        SpeckMarch(i.loc-swirl*.3,sqrt(saturate(1-dot(i.loc-swirl*.3,i.loc-swirl*.3))),shp,seed,life,
                   dist>lim.z ? 3. : clamp(VolumeSteps(opts.y,dist,sz),4.,8.),MarchOffset(i.pos.xy,.5),cover,deep);
        float a = cover*smoothstep(0,.02,life)*(1-smoothstep(.6,1.,life))*soft*Fog(dist)*NearFade(dist,sz);
        if (a<.003) discard;
#ifdef MOMENTS
        return Out2(0,a,0,g_wp);
#else
        bool wet = t==F_WATER || t==F_MIST;
        float3 V = normalize(eye.xyz-i.wp);
        float3 lin = (wet ? float3(.8,.9,.93) : pow(max(i.col.rgb,.02),2.2)*1.15)*Lit(i.wp,V,wet ? 1.-.25*deep : 1.-.5*deep)
                     *(wet ? 1.2 : 1);
        if (wet && sun.w>.5) lin += suncol.rgb*HG(dot(-V,sun.xyz),.85)*1.5;
        return Out(pow(saturate(lin),1/2.2),a,dist);
#endif
    }
    if (t==F_GRIT || t==F_LEAF || t==F_ASH || t==F_SHARD) {
        // solid bits (grit, torn leaves, ash flakes; fragments where the mesh pass is not drawn): opaque in their shape,
        // their material's colour lit by the sun and the sky; a leaf's outline pointed at both ends with a midrib, a
        // flake ragged, a grain round
        float shape;
        float3 base = MaterialTint(mat);
        if (t==F_LEAF && i.col.a>.5) {
            // a torn blade of the tall grass: a thin sliver, tapered to its tip, its grass's colour (a little paler on
            // its cut end)
            float w = .16*(1-.75*saturate(i.loc.y*.5+.5));
            shape = 1-smoothstep(w*.7,w,abs(i.loc.x));
            base = i.col.rgb*(.9+.25*saturate(-i.loc.y));
        } else if (t==F_LEAF) {
            float w = .55*(1-i.loc.y*i.loc.y);
            shape = 1-smoothstep(w*.8,w,abs(i.loc.x));
            base = lerp(float3(.24,.36,.12),float3(.42,.3,.14),frac(seed*5.7))*(.85+.3*smoothstep(.06,0.,abs(i.loc.x)));
        } else if (t==F_ASH) {
            shape = saturate((Noise3(float3(i.loc*3.5,seed*9))-.35)*4)*(1-smoothstep(.6,1.,sqrt(r2)));
            base = lerp(float3(.28,.27,.26),float3(.55,.54,.52),frac(seed*3.3));
        } else {
            shape = 1-smoothstep(.55,.9,sqrt(r2)+(Noise3(float3(i.loc*4,seed*11))-.5)*.35);
        }
        float fadeb = (1-smoothstep(.85,1,life))*Fog(dist);
        float3 V = normalize(eye.xyz-i.wp);
        float3 lin = base*Lit(i.wp,V,.75);
        // (a grass clipping's colour is its grass as the frame showed it: already lit)
        if (t==F_LEAF && i.col.a>.5) lin = pow(saturate(base),2.2);
        // ash still glowing as it leaves the fire
        float3 e = t==F_ASH ? Blackbody(1300)*.6*exp(-life*9) : 0;
        float a = shape*fadeb*soft;
        if (a<.003) discard;
        return Out2(pow(saturate(lin),1/2.2),a,pow(max(e,0),1/2.2),i.wp);
    }
    if (t==F_SPARK || t==F_EMBER) {
        // hot metal: its colour and brightness its temperature's (a blackbody, the light given as its fourth power),
        // white hot when thrown and cooling fast to a dull orange as it flies; a hot core in a thin glow. Embers
        // flicker as they burn, fading in and out over their flight
        // (embers are burning char and fuel, 800 to 1700 K: orange to deep red, not a spark's yellow white; as bright
        // as before at their birth)
        float T = t==F_SPARK ? lerp(hot ? 2700. : 2400.,950.,pow(life,.55)) : lerp(hot ? 1700. : 1450.,800.,life);
        float I = t==F_SPARK ? pow(T/2000.,4)*2.4 : pow(T/1500.,4)*1.6;
        float flick = t==F_EMBER ? .75+.25*sin(eye.w*(11+seed*9)+seed*40) : 1;
        float3 c = Blackbody(T)*I*flick;
        float fade = t==F_SPARK ? (1-smoothstep(.8,1,life))*smoothstep(0,.03,life) : sin(3.14159*sqrt(life));
        float a = (exp(-r2*7)+.2*exp(-r2*1.6))*fade*soft*Fog(dist);
#if defined(OIT) || defined(MOMENTS)
        return Out2(0,0,0,i.wp);  // (light alone: drawn in the additive pass)
#else
        PO o;
        o.c = float4(c*a,0);
        return o;
#endif
    }
    // (a flame is always burning gas marched as a volume (FlameMarch): with the game's explosion and fire pictures
    // loaded it had been their flipbook on a flat card)
    if (t==F_FLAME) {
        // burning gas (FlameMarch): its light seen through its own soot, the soot a dark brown grey lit dimly
        float th = sqrt(1-r2);
        float vs = dist>lim.z ? 3. : clamp(VolumeSteps(opts.z,dist,sz),3.,10.);
        LeaveHidden(i.wp);
        float cover;
        float3 e = FlameMarch(i.loc,th,seed,eye.w*.35+seed*7,life,hot,ShapeOf(flags),
                              // (its picture's own: a yellow fireball hotter, a dark red one cooler)
                              game && ShapeOf(flags)==0 ? clamp((dot(i.col.rgb,float3(.3,.59,.11))-.45)*.8,-.15,.15) : 0,vs,MarchOffset(i.pos.xy,.5),cover);
        if (ShapeOf(flags)==SH_FLASH) cover *= .75;
        float fade = smoothstep(0,.06,life)*(1-smoothstep(.7,1,life))*soft*Fog(dist);
        // the flames fade out as the camera flies into them (a fireball close by covering the screen in light)
        fade *= smoothstep(0.,1.,saturate((dist-sz*.4)/max(sz,.5)));
#ifdef MOMENTS
        return Out2(0,cover*fade,0,i.wp);
#else
        // (ours in a game's place: its crust all but black, a flash hiding less than it lights. Grey soot over the
        // whole of it had washed its red and orange out to pink)
        float3 soot = (game ? float3(.012,.009,.007) : float3(.03,.026,.022))*Lit(i.wp,normalize(eye.xyz-i.wp),.6);
        return Out2(pow(saturate(soot),1/2.2),cover*fade,pow(max(e,0),1/2.2)*fade,i.wp);
#endif
    }
    // a puff: a sphere's thickness eaten by its billows, which drift as it ages; where a plane's wake runs through
    // it, its billows are swirled along the wake's flow and its middle thinned (a tunnel with rolling edges)
    float th = sqrt(saturate(ks2-r2)), n;
    // its depth for the order independent blend (the moments: g_wp) on its sphere, half way to its near surface, not
    // its flat card's: a cloud's puffs lie at nearly one distance, their cards all but on top of each other, and which
    // was in front flipped with the least change, the puffs flashing as they fought to show. On their spheres they
    // sink softly into each other
    g_wp = i.wp+normalize(eye.xyz-i.wp)*min(th,kSpillDepth)*sz*.5;
    // smoke, dust, spray and mist: a volume marched through its sphere (PuffMarch), its cover and its light through
    // itself (every puff marched, the cloud wisps too (their stretched quads a long volume): none left a flat card)
    float vsteps = clamp(VolumeSteps(opts.y,dist,sz),3.,12.);
    bool marched = opts.y>=1 && (t==F_SMOKE || t==F_DUST || t==F_WATER || t==F_MIST);
    // (a flat puff's billows only for one not marched: worked out for all and thrown away, over 20 noises a pixel)
    float dens = 0;
    n = .5;
    [branch] if (!marched) dens = PuffDensity(i.loc-swirl,seed,i.par.y*8,n)*(1-.95*saturate(wk.w*1.5));
    // smoke from fire starts dark and greys as it cools and spreads; plain smoke is grey
    // spray and its mist: white water with the sea's blue green in it
    // a cloud wisp (mist marked hot: from the game's cloud puffs round the plane): grey white as a thin cloud is,
    // streaked along its flight past the camera (vsgpu): fine strands along it, thinning toward its ends
    bool cw = t==F_MIST && hot;
    [branch] if (cw && wisp.x>0 && !marched) {
        float strands = Fbm(float3(i.loc.x*3.2,i.loc.y*.35,seed*7.));
        dens = saturate(dens*.45+saturate(strands*1.5-.15)*.75)*(1-i.loc.y*i.loc.y*.6);
    }
    // the game's own picture of it (the particle atlas: smoke0 to 11, blast_dirt1 and duststorm, cloudpuff 1 to 3,
    // splash and bullet_water, or the texture pack's): its shape and thick and thin from the picture's cover, its
    // shade from the picture's, its relief toward the sun from the slope of its cover; lit, shadowed by the sun's
    // moments, swirled by the wakes and faded as the procedural puff is. Spray kept upright (its columns)
    // (none now: smoke, dust, spray and mist are marched as volumes whenever close enough, as the game's own puffs
    // are. With the game's pictures loaded, nearly always in a level, they had been flat picture cards among them)
    bool atl = false;
    float tlum = 1;
    float2 tgrad = 0;
    if (atl) {
        // (the set: its first cell, its cells, the cells it moves through over its life; spray keeps its picture)
        float3 fb = t==F_SMOKE ? float3(16,12,3.5) : t==F_DUST ? float3(28,2,1.5) : t==F_MIST ? float3(30,3,2)
                  : float3(33,4,0);
        float turn = t==F_WATER ? .3 : 3.14159;
        bool torn = t==F_SMOKE || t==F_DUST;
        float2 l0 = i.loc-swirl, lx = l0+float2(.05,0), ly = l0+float2(0,.05);
        if (torn) l0 = SmokeWarp(l0,seed,life), lx = SmokeWarp(lx,seed,life), ly = SmokeWarp(ly,seed,life);
        float4 tc = AtlasFlip(fb.x,fb.y,fb.z,seed,life,AtlasUv(AtlasLoc(l0,seed,life,turn)));
        // (the slope along the screen's axes, the picture turned as it is drawn)
        float ax = AtlasFlip(fb.x,fb.y,fb.z,seed,life,AtlasUv(AtlasLoc(lx,seed,life,turn))).a;
        float ay = AtlasFlip(fb.x,fb.y,fb.z,seed,life,AtlasUv(AtlasLoc(ly,seed,life,turn))).a;
        if (torn) {
            tc.a = SmokeErode(tc.a,l0,seed,life);
            ax = SmokeErode(ax,lx,seed,life), ay = SmokeErode(ay,ly,seed,life);
        }
        tgrad = float2(ax-tc.a,ay-tc.a)/.05;
        tlum = dot(tc.rgb,float3(.299,.587,.114));
        float ab = t==F_WATER ? .55 : t==F_MIST ? .22 : t==F_DUST ? .4 : .3;
        dens = tc.a/ab*(1-.95*saturate(wk.w*1.5))*(1-smoothstep(.85,1.,sqrt(r2)));
    }
    // dust heavier toward the ground (it settles out of the cloud's top), spray clumped into drops
    float sparkle = 0;
    if (t==F_DUST) dens *= lerp(1.3,.6,saturate(i.loc.y*.5+.5));
    [branch] if (t==F_WATER) {
        sparkle = pow(saturate(Noise3(float3(i.loc*26,seed*13+life*9))),14)*4*saturate(1-r2);
        [branch] if (!marched) {
            float drops = saturate(Fbm(float3(i.loc*6.5,seed*31+life*2))*1.8-.55);
            dens = saturate(dens*.55+drops*.8*(1-r2)*(1-life*.5));
        }
    }
    // (spray and mist soft (firm 0) and see through: marched when the puffs were all but opaque, a big spray puff had
    // been a solid sunlit dome)
    // (half as firm, half as dense as they were: each puff had come out all but opaque with hard edged billows, a
    // solid cutout, and overlapping ones blinked on and off over each other as they moved; now see through)
    float firm = t==F_SMOKE || t==F_DUST ? .25 : 0;
    float msh = 1, mheight = .5;
    if (marched) {
        float3 sl = float3(dot(sun.xyz,camr.xyz),dot(sun.xyz,camu.xyz),dot(sun.xyz,normalize(i.wp-eye.xyz)));
        float fade = smoothstep(0,.025,life)*(1-smoothstep(.45,1,life))*lerp(1,.5,life)*(1-.95*saturate(wk.w*1.5));
        float ba = trail ? .26 : t==F_DUST ? (game ? .12 : .4) : t==F_WATER ? .55 : t==F_MIST ? .22 : .3;
        float ext = 3.*saturate(ba*2.6*fade);
        float cover;
#ifdef MOMENTS
        PuffMarch(i.loc-swirl,th,seed,eye.w+seed*3,sl,ext,vsteps,MarchOffset(i.pos.xy,.5),false,firm,cover,msh,mheight);
#else
        LeaveHidden(g_wp);
        PuffMarch(i.loc-swirl,th,seed,eye.w+seed*3,sl,ext,vsteps,MarchOffset(i.pos.xy,.5),true,
                  firm,cover,msh,mheight);
#endif
        dens = cover/max(ba*fade,1e-3);  // (the alpha below: its base times dens times the fade)
    }
    float3 base = trail ? lerp(float3(.36,.36,.38),float3(.52,.52,.54),life)
                : game && (t==F_SMOKE || t==F_DUST) ? pow(max(i.col.rgb,.02),2.2)*1.15
                : cw ? float3(.8,.82,.86) : t==F_DUST ? MaterialTint(mat)
                : t==F_MIST ? float3(.84,.93,.95)
                : t==F_WATER ? float3(.74,.9,.92)
                : (hot ? lerp(float3(.06,.05,.045),float3(.22,.21,.2),smoothstep(.1,.85,life)) : float3(.5,.5,.51));
    // (its shade the picture's: the game's greys and browns over the family's colour)
    if (atl) base *= lerp(1.,saturate(tlum*1.8),.6);
    float alpha = trail ? .26 : t==F_WATER ? .55 : t==F_MIST ? .22 : t==F_DUST ? (game ? .12 : .4) : .3;
    // smoke of a fire or a blast (hot): rolling out of the flames as they burn out, not over them at once
    float fadein = hot && t==F_SMOKE && !trail ? smoothstep(.12,.4,life) : smoothstep(0,.025,life);
    // thinner as it spreads out
    alpha = saturate(alpha*dens*fadein*(1-smoothstep(.45,1,life))*lerp(1,.5,life))*soft*Fog(dist)*NearFade(dist,sz);
#ifdef MOMENTS
    return Out2(0,alpha,0,g_wp);  // (its sphere's depth, as the colour pass has it)
#endif
    // the billows' own shape in the normal: lumps catch the sun on their sunward side
    float3 V = normalize(eye.xyz-i.wp);
    float2 gl = 0;
    [branch] if (!marched)
        gl = float2(Billow(i.loc+float2(.06,0),seed,i.par.y*8)-n,Billow(i.loc+float2(0,.06),seed,i.par.y*8)-n)/.06;
    if (atl) gl = tgrad*.6;
    float3 nrm = normalize(float3((i.loc.x-gl.x*.35)*camr.xyz+(i.loc.y-gl.y*.35)*camu.xyz)+V*th);
    float self = saturate(dot(nrm,sun.xyz)*.5+.5);
    // thin edges let the light through, thick middles shade themselves; spray and mist scatter the light all
    // through them (white water, bright even away from the sun)
    float shade = lerp(1,.25+.75*self,saturate(suncol.w/4))*(.7+.3*(1-dens));
    if (marched) {
        shade = msh*saturate(suncol.w/2+.25)+(1-saturate(suncol.w/2+.25))*.6;
        shade *= .7+.45*mheight;
    }
    bool wet = (t==F_WATER || t==F_MIST) && !cw;
    if (wet) shade = lerp(shade,1,.6);
    // (its own shadow never near black: light scattered many times over fills it. The game's smoke runs from dark to
    // light by half again; ours by over twice had dark slabs in it)
    else if (marched) shade = lerp(.35,1,shade);
    // lit in linear light, written to the frame (gamma) as the debris' are: unconverted, every puff came out far
    // too dark and the low sun's orange turned it brown
    float3 lin = base*Lit(i.wp,nrm,shade)*(wet ? 1.3 : 1);
    // young smoke of a fire or a blast lit from inside by the flames it came from: orange, most in its thick middle
    if (hot && t==F_SMOKE && !trail) lin += float3(1.,.42,.1)*.8*exp(-life*12)*saturate(dens)*(.4+.6*th);
    if (t==F_WATER && sun.w>.5) {
        // drops scatter the sun forward strongly (Mie, g about .85): spray lit from behind glows; single drops glint
        float fwd = HG(dot(-V,sun.xyz),.85)*12.566;
        lin += suncol.rgb*(fwd*.12*saturate(dens)+sparkle*SunT(i.wp));
    }
    float3 c = pow(saturate(lin),1/2.2);
    if (alpha<.003) discard;
    return Out(c,alpha,dist);
}

