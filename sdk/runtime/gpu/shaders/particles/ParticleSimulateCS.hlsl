// a live particle moved (ParticleUpdateCS); a survivor packed into the other pool by its counter
[numthreads(64,1,1)]
void cssim(uint id : SV_DispatchThreadID) {
    uint cap = (uint)sim.y;
    if (id>=args.Load(CountAt(PoolIn()))) return;
    P p = Unpack(parts[id]);
    if (!(p.age<p.life)) { TrailGive(p); return; }
    uint t = p.fam&0xFFu;
    // far ones feel the air every other frame, half of them each, twice as long; they move every frame all the same
    float step = sim.x, dt = step;
    bool half_rate = (p.fam&(P_GAME|0x200u))==0 && dot(p.pos-eye.xyz,p.pos-eye.xyz)>300.*300.;
    bool coast = half_rate && ((asuint(p.seed)>>9^PoolIn())&1u)!=0;
    if (half_rate) dt = coast ? 0 : dt*2;
    float3 v = p.vel;
    bool felt = opts.w>.5 && !coast;
    float3 air = 0;
    [branch] if (felt) air = WindAt(p.pos);
    // the shared air: the propellers' wash and the blasts' air move it with the wind (stirred air turning it more)
    float4 stir = 0;
    [branch] if (felt) stir = AirAt(p.pos);
    air += stir.xyz;
    // the game's own particle's spark or ember (Born): its motion alone
    bool follow = (p.fam&0x200u)!=0;
    // what pulls it: sparks and droplets fall and fly on; embers float on the fire's heat; smoke and dust rise and
    // drift with the air, slowing to it
    // (the faster through the air, the harder it brakes: a spark thrown at an aircraft's speed falls behind it)
    // (sparks fly through still air: shot and struck metal is not blown about by the wind)
    float4 hr = Hash01(uint4(asuint(p.seed),asuint(eye.w),id,77u));
    bool rest = (p.fam&P_REST)!=0;
    // ours in a game particle's place: its velocity the game's (its acceleration, held to its top speed), the air
    // moving it aside from that (push), more as it ages
    bool game = (p.fam&P_GAME)!=0;
    float3 push = 0;
    if (follow || t==F_RAIN || rest) {}
    else if (game) {
        v += p.carry*dt;
        uint ck = p.fam>>21;
        if (ck!=0) v *= min(1.,exp2(float(ck)/80.-6)/max(length(v),1e-4));
        if (opts.w>.5 && t!=F_WATER)
            push = (air*.5+Curl(p.pos*.06+float3(0,eye.w*.15,0)-air*eye.w*.02)*.8)*(1-exp(-p.age*.7));
        if (wind.w>.5) push += WakeAt(p.pos).xyz*.4;
    }
    // (braked through the air, not the ground: its whole motion, the struck thing's it was thrown with too, so a
    // spark off a hit plane falls behind it in a short streak, and a light one drifts on the wind)
    else if (t==F_SPARK) {
        float f = exp(-(.35+.055*length(v+p.carry-air))*dt);
        v = lerp(air,v,f), p.carry *= f;
        v.y -= 9.8*dt;
    }
    // fragments: falling, braked by the air by their size (a small one slows sooner), tumbling
    else if (t==F_SHARD) { v.y -= 9.8*dt; v *= exp(-(.08+.012*length(v)/max(p.size,.04))*dt); }
    // grit falls out of its cloud
    else if (t==F_GRIT) { v.y -= 9.8*dt; v = lerp(v,air,1-exp(-.6*dt)); }
    // leaves and ash: light, flutter down slowly, carried by the wind, rocking side to side as they fall
    else if (t==F_LEAF || t==F_ASH) {
        float sink = t==F_LEAF ? (p.size<.025 ? .07 : 1.6) : .35;  // (pollen hangs)
        v = lerp(v,air-float3(0,sink,0),1-exp(-(t==F_LEAF ? 1.8 : 1.2)*dt));
        float ph = p.age*(t==F_LEAF ? 5.5 : 3.)+p.seed*40;
        v.xz += float2(sin(ph),cos(ph*1.3))*(t==F_LEAF ? 2.2 : .8)*dt;
    }
    // (spray braked through the air: the wind carries its fine drops off)
    else if (t==F_WATER) { v = lerp(air,v,exp(-(.25+.04*length(v-air))*dt)); v.y -= 9.8*dt; }
    // foam: riding the waves (its height set on the surface below), drifting slowly with the wind
    else if (t==F_FOAM) { v = lerp(v,float3(air.x,0,air.z)*.15,1-exp(-.8*dt)); v.y = 0; }
    else if (t==F_EMBER) {
        v.y += (1.2*exp(-p.age)-1.5)*dt;
        float f = exp(-(1.2+.04*length(v+p.carry-air))*dt);
        v = lerp(air,v,f), p.carry *= f;  // (its source's motion braked with its own: it falls behind a moving fire)
    }
    else {
        // (a flame's hot gas the most buoyant of all, as it burns)
        // (a fire's or a blast's hot smoke a thermal: rising the faster the bigger it is, as the square root of its
        // size, and for longer as it cools by mixing; cool smoke barely)
        bool hotsmoke = t==F_SMOKE && (p.fam&0x100u)!=0;
        float rise = t==F_DUST ? .06 : t==F_MIST ? 0 : (p.fam&0x400u)!=0 ? .08 : t==F_FLAME ? 5.0*exp(-p.age*1.5)
                   : hotsmoke ? 2.2*sqrt(clamp(p.size,1.,25.))*exp(-p.age*.25) : 1.1*exp(-p.age*.5);
        v.y += rise*dt;
        // smoke thrown out by a blast brakes hard at first (the air it shoves), then drifts with the wind
        float drag = t==F_MIST ? .7 : t==F_SMOKE ? 1.1+3.5*exp(-p.age*2.5) : t==F_FLAME ? 2.2+3*exp(-p.age*3) : 1.1;
        v = lerp(v,air+float3(0,t==F_DUST ? -.15 : 0,0),1-exp(-drag*dt));
    }
    if (!follow && !rest && !game && felt && t!=F_SPARK && t!=F_WATER && t!=F_RAIN && t!=F_SHARD && t!=F_GRIT && t!=F_FOAM) {
        float3 c = Curl(p.pos*.06+float3(0,eye.w*.15,0)-air*eye.w*.02);
        v += c*(t==F_EMBER ? 3.0 : t==F_FLAME ? 2.4 : t==F_LEAF || t==F_ASH ? 3.5 : 1.6)*(1+2*stir.w)*dt;
    }
    // a fragment's tumble (its angle in grow, its rate in carry.x); a burning one sheds embers as it flies
    if (t==F_SHARD || t==F_LEAF || t==F_ASH) p.grow += p.carry.x*dt;
    if (t==F_SHARD && (p.fam&P_BURNING)!=0 && !rest && (p.fam&P_CHILD)==0 && hr.x<dt*5)
        SpawnChild(ChildOf(p,F_EMBER,p.pos,v*.3+(hr.yzw-.5)*1.5,.6+.8*hr.y,.05+.05*hr.z));
    // the planes' wakes stir it: smoke, mist and dust are carried round their vortices and shoved out of the path,
    // embers and drops less, sparks not at all
    if (!follow && !rest && !game && !coast && wind.w>.5 && t!=F_SPARK && t!=F_RAIN && t!=F_SHARD) {
        float4 w = WakeAt(p.pos);
        bool soft = t==F_SMOKE || t==F_MIST || t==F_DUST;
        v += w.xyz*(soft ? 4.0 : 1.0)*dt;
        if (soft) v = lerp(v,v+w.xyz*.35,saturate(w.w*4*dt));
    }
    // the explosions' blasts push it away (in the shared air's grid, what follows the air gets the blast's air from it:
    // pushed by both, it had been thrown twice as far)
    bool carried = t==F_SMOKE || t==F_DUST || t==F_MIST || t==F_FLAME || t==F_EMBER || t==F_LEAF || t==F_ASH || t==F_GRIT;
    if (!follow && !rest && !game && felt && t!=F_RAIN && !(carried && InAir(p.pos))) {
        uint nb = min((uint)misc.z,8u);
        [loop] for (uint j=0;j<nb;++j) {
            float4 B = blasts[2*j];
            float age = blasts[2*j+1].x;
            float3 d = p.pos-B.xyz;
            float r = length(d)+1e-3, reach = 5+B.w*3.5;
            if (r>reach || age>1.5) continue;
            v += d/r*(1-r/reach)*exp(-age*3)*B.w*6*dt;
        }
    }
    // (a fragment's, a leaf's and ash's carry is their tumble, not a motion)
    bool spins = t==F_SHARD || t==F_LEAF || t==F_ASH;
    float3 np = p.pos+(v+(game ? push : spins ? 0 : p.carry))*step;
    // into the sea (the simulated waves' surface where the sea is drawn): sparks, embers and grit go out, droplets
    // fall back in, a fragment sinks with a few drops thrown up, a leaf or ash floats on it; what strikes it hard
    // leaves a patch of foam spreading and fading on the water
    float hs = lim.y>.5 ? SeaAt(np.xz) : 0;
    if (t==F_FOAM) np.y = hs+.04;
    // (a game particle's puff goes through it, softened there: large, it would vanish whole as its middle met the sea)
    else if (!game && lim.y>.5 && np.y<hs && p.pos.y>=hs-.4) {
        bool first = (p.fam&P_CHILD)==0;
        float sp = length(v);
        if (t==F_WATER && first && sp>4 && hr.y<.35)
            SpawnChild(ChildOf(p,F_FOAM,float3(np.x,hs+.04,np.z),0,2.5+2*hr.z,.4+.5*hr.w));
        if (t==F_SPARK || t==F_EMBER || t==F_WATER || t==F_RAIN || t==F_GRIT) { TrailGive(p); return; }
        if (t==F_SHARD) {
            if (first && sp>3) {
                [unroll] for (uint k=0;k<3;++k) {
                    float4 h = Hash01(uint4(asuint(p.seed),k,id,78u));
                    SpawnChild(ChildOf(p,F_WATER,float3(np.x,hs,np.z),float3((h.x-.5)*2,2+3*h.y,(h.z-.5)*2),.6+.5*h.w,.08+.1*h.w));
                }
                SpawnChild(ChildOf(p,F_FOAM,float3(np.x,hs+.04,np.z),0,3+2*hr.z,.5+p.size*3));
            }
            TrailGive(p);
            return;
        }
        if (t==F_LEAF || t==F_ASH) { np.y = hs; v = float3(air.x,0,air.z)*.3; p.carry.x *= .9; }
    }
    // collision (opts.x): 1 depth, what the frame shows; 2 world, the ray traced scene; 3 hybrid, depth where the frame
    // shows what is ahead of it, the world elsewhere (off screen, behind the camera, behind what hides it)
    uint mode = (uint)(opts.x+.5);
    bool collides = !follow && !rest && !game && (t==F_SPARK || t==F_EMBER || t==F_WATER || t==F_DUST || t==F_RAIN || t==F_SHARD ||
                                         t==F_GRIT || t==F_LEAF || t==F_ASH);
    bool screened = false;  // the depth buffer showed what lies ahead of it
    // bounced off what the frame shows: the depth under it, when it went behind the surface there by little
    if (collides && (mode==1 || mode==3)) {
        float4 c = ToClip(np);
        if (c.w>.1) {
            float2 ndc = c.xy/c.w;
            if (all(abs(ndc)<1)) {
                float2 px = float2(ndc.x*.5+.5,.5-ndc.y*.5)*dsz.zw;
                int2 tx = int2(px);
                float d = depth.Load(int3(tx,0));
                if (d>0) {
                    float3 S = Unproject(ndc,d);
                    float ds = length(S-eye.xyz), dp = length(np-eye.xyz);
                    screened = length(p.pos-eye.xyz)<=ds+.05;
                    // (only when it came from in front of it: one behind a surface all along, as a spark born at a
                    // gun's muzzle seen past the wing, did not hit it)
                    if (dp>ds && dp<ds+max(1.0,p.size*4) && length(p.pos-eye.xyz)<=ds+.05) {
                        float3 Sx = Unproject(ndc+float2(4.0/dsz.z,0),depth.Load(int3(min(tx+int2(2,0),int2(dsz.zw)-1),0)));
                        float3 Sy = Unproject(ndc-float2(0,4.0/dsz.w),depth.Load(int3(min(tx+int2(0,2),int2(dsz.zw)-1),0)));
                        // (the neighbours at the same point, at the screen's edge or on the sky: no facing to take,
                        // and normalising nothing had made the particle NaN, drawn black and its rays endless)
                        float3 cn = cross(Sy-S,Sx-S);
                        float3 n = dot(cn,cn)>1e-12 ? normalize(cn) : normalize(eye.xyz-S+1e-5);
                        if (dot(n,eye.xyz-S)<0) n = -n;
                        if (t==F_RAIN) p.age = p.life;  // a drop ends where it lands
                        else Hit(p,v,np,t,S,n,id);
                    }
                }
            }
        }
    }
#ifdef WORLD
    // off the world itself (not in its first moments: one born inside a plane's or a gun's mesh flies out of it)
    if (collides && (mode==2 || (mode==3 && !screened)) && p.age>.05) {
        float3 S, n;
        if (WorldHit(p.pos,np,S,n)) {
            if (t==F_RAIN) p.age = p.life;
            else Hit(p,v,np,t,S,n,id);
        }
    }
#endif
    // off the world's distance field (particle_sdf.h), where the depth did not show what is ahead and no rays are
    // cast (a GPU without ray tracing, or collision by depth alone): within its reach of a surface it had been clear
    // of, it strikes it, the surface's facing the field's slope where it came from
    bool rays = false;
#ifdef WORLD
    rays = mode==2 || mode==3;
#endif
    if (collides && mode!=0 && !rays && !screened && tier.z>.5 && p.age>.05) {
        float reach = max(p.size*.3,.06);
        float dn = SdfAt(np);
        if (dn<reach) {
            float dp = SdfAt(p.pos);
            if (dp>=reach*.5) {
                float3 n = SdfAway(p.pos);
                float3 S = np-n*min(dn,reach);
                if (t==F_RAIN) p.age = p.life;
                else Hit(p,v,np,t,S+n*reach,n,id);
            }
        }
    }
    // a particle gone NaN or infinite (a broken bounce, a blast at its very centre) ends here
    if (any(!isfinite(np)) || any(!isfinite(v)) || any(!isfinite(p.carry))) { TrailGive(p); return; }
    p.pos = np;
    p.vel = v;
    p.age += step;
    if (!(p.age<p.life)) { TrailGive(p); return; }
    uint me = Take(CountAt(1-PoolIn()));
    if (me>=cap) { TrailGive(p); return; }
    outp[me] = Pack(p);
    // its trail: the head point on it, a new point every 25 ms (the oldest dropped)
    bool trailed = p.pad>.5 && WantsTrail(p);
    if (trailed) {
        uint b = ((uint)p.pad-1)*(TRAIL_PTS+1);
        float4 h = trails[b+TRAIL_PTS];
        h.y += step;
        if (h.y>=.025) {
            h.x = float(((uint)h.x+1)%TRAIL_PTS);
            h.y = 0;
            h.z = min(h.z+1,(float)TRAIL_PTS);
        }
        trails[b+(uint)h.x] = float4(p.pos,p.age);
        trails[b+TRAIL_PTS] = h;
    }
    // in view (with its size), and at least half a pixel across
    float sz = SizeNow(p.size,p.fam,saturate(p.age/p.life),p.grow);
    float4 c = ToClip(p.pos);
    // (a puff is drawn past its size, GpuSpill: hidden by its size alone, one had blinked out at the frame's edge or
    // beside a hill with its smoke still showing)
    float shown = sz*(t==F_SMOKE || t==F_DUST || (game && (t==F_WATER || t==F_MIST)) ? 3. : 1.);
    if (c.w<-shown) return;
    float k = shown*2/max(c.w,1e-3)+.02;
    if (abs(c.x)>c.w*(1+k)+shown || abs(c.y)>c.w*(1+k)+shown) return;
    float dist = length(p.pos-eye.xyz);
    if (dist>lim.x && !game) return;  // (the game's are seen as far as the game shows them)
    if (sz<dist*camu.w*.5 && t!=F_SPARK && t!=F_EMBER && t!=F_RAIN && t!=F_GRIT && t!=F_SHARD) return;
    // tiled occlusion culling: wholly behind the farthest surface the frame shows over every tile it covers (a hill,
    // a building, the plane in front of the camera): simulated, not drawn. Not one wider than a few tiles (a smoke
    // volume), nor one with a trail (its trail may show past what hides its head)
    if (tier.y>.5 && !trailed && c.w>.1) {
        float rpx = shown/max(dist*camu.w*2,1e-6);
        // (three sizes of tile, 16, 64 and 256 pixels: whatever its size, a handful of them: ParticleCullCS cshzb)
        uint lv = rpx<40 ? 0u : rpx<160 ? 1u : 2u;
        if (rpx<640) {
            float2 ndc = c.xy/c.w;
            float2 px = float2(ndc.x*.5+.5,.5-ndc.y*.5)*scr.xy;
            int2 tn = int2(TilesOf(lv));
            uint first = TilesFrom(lv);
            float side = float(16u<<(2*lv));
            int2 t0 = clamp(int2(floor((px-rpx)/side)),0,tn-1), t1 = clamp(int2(floor((px+rpx)/side)),0,tn-1);
            bool hidden = true;
            [loop] for (int ty=t0.y;ty<=t1.y && hidden;++ty)
                [loop] for (int tx=t0.x;tx<=t1.x && hidden;++tx)
                    hidden = dist-max(shown,sz*1.5)-.5>tiles[first+ty*tn.x+tx];
            if (hidden) return;
        }
    }
    bool add = t==F_SPARK || t==F_EMBER;
    // fragments to the mesh list (instanced 3D meshes, vsmesh), light to the additive, the rest blended
    if (t==F_SHARD && tier.x>.5) {
        lists[2*cap+Take(A_MESH+4)] = me;
        return;
    }
    // smoke, fire, dust, mist and spray into the shared volume: all of it lit once and marched once a pixel, however
    // many overlap. Drops and thrown clods (their shapes finer than its cells), the specks of a wake and the cloud
    // wisps' drawn out streaks stay particles
    uint shp = game ? MaterialOf(p.fam) : 0;
    bool soft = t==F_SMOKE || t==F_DUST || t==F_FLAME || t==F_WATER || (t==F_MIST && (p.fam&0x100u)==0);
    if (mcu.w>.5 && soft && sz>.35 && (shp==0 || shp==SH_FLASH || shp==SH_TONGUES)) {
        lists[4*cap+Take(A_VOL)] = me;
        return;
    }
    if (add) lists[Take(A_ADD+4)] = me;
    else {
        lists[cap+Take(A_BLEND+4)] = me;
        // (what of the screen it is drawn over, in sixteens of a pixel's square: ParticleBudgetCS)
        float px = min(shown/max(dist*camu.w*2,1e-6),scr.y*.5);
        Total(A_AREA,(uint)(px*px*.2));
    }
    if (trailed) lists[3*cap+Take(A_RIBBON+4)] = me;
}
