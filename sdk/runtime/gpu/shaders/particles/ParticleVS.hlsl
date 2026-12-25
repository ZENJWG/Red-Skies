StructuredBuffer<PK> rparts : register(t1);
StructuredBuffer<uint> rlists : register(t2);
StructuredBuffer<float4> rtrails : register(t11);
StructuredBuffer<QV> quads : register(t5);
StructuredBuffer<E> heats : register(t6);
Texture2D<float4> tex : register(t3);
Texture2D<float4> tex2 : register(t4);
#ifdef BINDLESS
// Shader Model 6.6 (D3D12Backend mp_bindless_): a captured batch's texture straight from the descriptor heap, by the
// batch's number in its vertices' info (bits 16 up): its pair of views at qbase.x + 2 x the number (the texture, then
// the reactive mask), so a run of consecutive batches is drawn as one
cbuffer QB : register(b2) { uint4 qbase; };
Texture2D<float4> QuadTex(uint info) { return ResourceDescriptorHeap[NonUniformResourceIndex(qbase.x+2*(info>>16))]; }
Texture2D<float4> QuadTex2(uint info) { return ResourceDescriptorHeap[NonUniformResourceIndex(qbase.x+2*(info>>16)+1)]; }
#define QTEX(i) QuadTex(i)
#define QTEX2(i) QuadTex2(i)
#else
#define QTEX(i) tex
#define QTEX2(i) tex2
#endif

struct VO {
    float4 pos : SV_Position;
    float4 col : COLOR0;       // the colour and opacity before the light
    float2 uv : TEXCOORD0;     // the texture's
    float2 loc : TEXCOORD1;    // the place on its quad, -1 to 1
    float3 wp : TEXCOORD2;     // world position
    nointerpolation float4 par : TEXCOORD3;  // family, life (0 to 1), size, seed
    nointerpolation uint info : TEXCOORD4;   // the captured draw's family and blend
    nointerpolation float3 mv : TEXCOORD5;   // its velocity (units a second), for the motion pass
};
// the fragment being shaded (set first in each pixel shader): its pixel and world place, for the moments
static float4 g_pos;
static float3 g_wp;
// a fragment's colour c at opacity a (what it scatters) and the light e it gives off (fire): nothing broken into the
// sums (a NaN there showed as a black hole for as long as the history kept it), opacity no more than whole
#if defined(MOMENTS)
// the first pass: its absorbance and the absorbance's moments of its warped depth, summed (d3d12: R32F, RGBA32F)
struct PO { float b0 : SV_Target0; float4 b : SV_Target1; };
PO Out2(float3 c, float a, float3 e, float3 wp) {
    PO o;
    a = isfinite(a) ? saturate(a) : 0;
    float ab = -log(1-a*.999);
    float z = MomentZ(wp), z2 = z*z;
    o.b0 = ab;
    o.b = ab*float4(z,z2,z2*z,z2*z2);
    return o;
}
#elif defined(OIT)
// the second: seen through what lies in front of it (the moments, t7 t8 at this pixel), its scattered colour and
// cover summed (to be brought to the moments' whole cover), its light summed
struct PO { float4 acc : SV_Target0; float4 emit : SV_Target1; };
PO Out2(float3 c, float a, float3 e, float3 wp) {
    if (any(!isfinite(c)) || !isfinite(a) || any(!isfinite(e))) c = 0, a = 0, e = 0;
    a = saturate(a);
    c = clamp(c,0,64);
    e = clamp(e,0,256);
    int3 t = int3(g_pos.xy,0);
    float b0 = mb0.Load(t);
    float T = MomentT(b0,mbm.Load(t),MomentZ(wp));
    // (the quarter of its own absorbance MomentT counts in front of it given back: a dense puff with nothing before it
    // had been dimmed by itself, a fireball's core grey and a splash's core a hole)
    T = saturate(T*exp(-.25*log(1-a*.999)*min(1.,8./max(b0,1e-4))));
    PO o;
    o.acc = float4(c*a,a)*T;
    o.emit = float4(e*T,0);
    return o;
}
#else
struct PO { float4 c : SV_Target0; };
PO Out2(float3 c, float a, float3 e, float3 wp) {
    if (any(!isfinite(c)) || !isfinite(a) || any(!isfinite(e))) c = 0, a = 0, e = 0;
    a = saturate(a);
    PO o; o.c = float4(clamp(c,0,64)*a+clamp(e,0,256),a); return o;
}
#endif
PO Out(float3 c, float a, float dist) { return Out2(c,a,0,g_wp); }
// a fragment at wp with under 1% of it showing past what lies in front of it (the moments) left at once, before its
// march. Only the blend's pass knows. (Marched in fewer steps under 5%, a thick fireball's core had a hard edged patch)
void LeaveHidden(float3 wp) {
#if defined(OIT)
    int3 t = int3(g_pos.xy,0);
    if (MomentT(mb0.Load(t),mbm.Load(t),MomentZ(wp))<.01) discard;
#endif
}

// soft particles (soft_particles, soft_particle_depth as camr.w), as the enhanced system has them: each particle taken
// as a round puff with depth behind its card, deepest through its middle (th: its thickness there, 1 at the middle,
// 0 at its rim) and thin at its fringe, so where a surface cuts through it the contact follows the puff's own shape and
// its wisps melt before its core, eased in; a puff the camera flies into fades too
// a puff faded out as the camera flies into it (gone with the camera half its size from its middle, whole at one
// and a half): close by, a camera facing card shows as one, a flat grey wall filling the view with its circle's edge
// a hard arc across it (the player's own smoke trail, a blast's cloud flown through). None in the sun's pass
float NearFade(float dist, float size) {
    if (mom.w>.5) return 1;
    float f = saturate((dist-size*.5)/max(size,.5));
    return f*f*(3-2*f);
}
// a spilled puff's swirl by a plane's wake at wp (in its quad's units, at most kSwirl), as its march takes it
float2 SpillSwirl(float3 wp, float size) {
    float4 wk = wind.w>.5 ? WakeAt(wp) : 0;
    float2 s = float2(dot(wk.xyz,camr.xyz),dot(wk.xyz,camu.xyz))/max(size,1.)*.7;
    return s*min(1.0,kSwirl/max(length(s),1e-4));
}
float SoftFade(float4 pos, float dist, float size, float th = 1) {
    if (mom.w>.5) return 1;  // the sun's pass: no scene to soften against
    float sd = SceneDist(pos.xy);
    float deep = max(size*camr.w*(.35+.65*th),.05);
    float f = saturate((sd-dist)/deep);
    return f*f*(3-2*f)*saturate((dist-.3)/max(deep,.3));
}

// the GPU particles: camera facing quads, sparks stretched along their flight
VO vsgpu(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    VO o = (VO)0;
    uint cap = (uint)sim.y;
    uint id = rlists[(misc.w>.5 ? cap : 0)+iid];
    P p = Unpack(rparts[id]);
    uint t = p.fam&0xFFu;
    float life = saturate(p.age/max(p.life,1e-3));
    float sz = SizeNow(p.size,p.fam,life,p.grow);
    static const float2 kC[6] = {float2(-1,-1),float2(1,-1),float2(-1,1),float2(-1,1),float2(1,-1),float2(1,1)};
    float2 c = kC[vid%6u];
    float3 R = camr.xyz, U = camu.xyz;
    if (t==F_RAIN) {
        // a drop: a thin streak along its fall against the camera's motion, as a shutter sees it
        float3 mv = p.vel-camv.xyz, to = normalize(p.pos-eye.xyz);
        float3 vv = mv-to*dot(mv,to);
        float sp = max(length(vv),1e-3);
        if (length(vv)>1e-3) {  // (one falling straight at the camera keeps the camera's axes)
            U = vv/sp;
            R = normalize(cross(U,to));
        }
        float len = .25+min(sp*.03,1.5);
        o.wp = p.pos+R*c.x*sz-U*(c.y*.5+.5)*len;
    } else if (t==F_SPARK || t==F_EMBER) {
        // streaked along its motion; one moving as the game's particle does (Born: follow) along its motion against
        // the camera's, as a shutter would blur it: a tracer's ahead along the shot, a glint riding with a following
        // aircraft's guns hardly at all
        bool follow = (p.fam&0x200u)!=0;
        // (its whole motion: its own and what it was thrown with, which cssim brakes with it)
        float3 mv = follow ? p.carry-camv.xyz : p.vel+p.carry;
        float3 vv = mv-normalize(p.pos-eye.xyz)*dot(mv,normalize(p.pos-eye.xyz));
        float sp = length(vv);
        if (sp>.5) {
            U = vv/sp;
            R = normalize(cross(U,normalize(p.pos-eye.xyz)));
            float len = sz+min(sp*(follow ? .025 : t==F_SPARK ? .06 : .035),t==F_SPARK ? 6. : 3.);
            o.wp = p.pos+R*c.x*sz-U*(c.y*.5+.5)*len;
        } else {
            o.wp = p.pos+(R*c.x+U*c.y)*sz;
        }
    } else if (t==F_MIST && (p.fam&0x100u)!=0 && wisp.x>0) {
        // a cloud wisp (from the game's cloud puffs round the plane): drawn out into a streak along its motion against
        // the camera's, the way the plane flies through it (left, right, up, down or straight on), longer the faster
        float3 to = normalize(p.pos-eye.xyz), mv = p.vel-camv.xyz;
        float3 vv = mv-to*dot(mv,to);
        float sp = length(vv);
        if (sp>.5) {
            U = vv/sp;
            R = normalize(cross(U,to));
        }
        float len = sz*(1+min(sp*.02,6.)*wisp.x), w = sz*.45*wisp.y;
        o.wp = p.pos+R*c.x*w+U*c.y*len;
    } else if (t==F_FOAM) {
        // foam: lying flat on the water, turned by its seed
        float a = p.seed*6.2831853;
        float2 rc = float2(c.x*cos(a)-c.y*sin(a),c.x*sin(a)+c.y*cos(a));
        o.wp = p.pos+float3(rc.x,0,rc.y)*sz;
    } else if (t==F_LEAF || t==F_ASH || t==F_GRIT || t==F_SHARD) {
        // a leaf, flake, grain or (without the mesh pass) fragment: turned by its tumble, foreshortened as it flips
        float a = p.seed*6.2831853+p.grow;
        float flip = t==F_GRIT ? 1 : .15+.85*abs(cos(p.grow*.7+p.seed*3));
        float2 cc = float2(c.x*flip,c.y);
        float2 rc = float2(cc.x*cos(a)-cc.y*sin(a),cc.x*sin(a)+cc.y*cos(a));
        o.wp = p.pos+(R*rc.x+U*rc.y)*sz;
    } else {
        float a = p.seed*6.2831853+p.age*(p.seed-.5)*.6;
        // (a fan thrown up and tongues of flame stand upright in the world)
        uint sh = ShapeOf(p.fam>>8);
        if (sh==SH_FAN || sh==SH_TONGUES) {
            a = 0;
            float3 to = normalize(p.pos-eye.xyz), up = float3(0,1,0)-to*to.y;
            if (dot(up,up)>.02) U = normalize(up), R = normalize(cross(U,to));
        }
        float2 rc = float2(c.x*cos(a)-c.y*sin(a),c.x*sin(a)+c.y*cos(a));
        o.wp = p.pos+(R*rc.x+U*rc.y)*sz*(GpuSpill(t,p.fam>>8) ? kSpill : 1);
    }
    float4 q = ToClip(o.wp);
    q.z = q.w-q.z;
    o.pos = q;
    o.loc = c;
    o.uv = c*.5+.5;
    // (its flags alone, not a game particle's top speed above them: the seed's bits would be lost in the float)
    o.par = float4(float(t),life,sz,p.seed+float((p.fam>>8)&0x1FFFu));
    o.mv = p.vel+(t==F_SHARD || t==F_LEAF || t==F_ASH || (p.fam&P_GAME)!=0 ? 0 : p.carry);  // (its whole motion; a tumble is no motion)
    if ((p.fam&(P_BLADE|P_GAME))!=0) o.col = float4(UnpackTint(p.pad),1);  // a grass clipping's own colour, a puff's
    return o;
}

// the particle atlas (D3D12Backend::ParticleAtlas, t3 of the GPU particles' draws): 8 x 8 cells of the game's own
// particle textures (or the texture pack's versions), wisp.w the sets made: 1 the explosion flipbook (cells 0 to 12),
// 2 fire (13, 14), 4 smoke (16 to 27), 8 dust (28, 29), 16 mist (30 to 32), 32 spray (33 to 36)
bool AtlasSet(uint b) { return (((uint)wisp.w)&b)!=0; }
float4 AtlasCell(float cell, float2 uv) {
    float2 c = float2(fmod(cell,8.),floor(cell/8.));
    return tex.SampleLevel(lin,(c+clamp(uv,.004,.996))*.125,0);
}
// a particle's place on its picture: turned (by up to turn radians, slowly as it ages) and mirrored by its seed
float2 AtlasLoc(float2 loc, float seed, float life, float turn) {
    float ang = (seed-.5)*2*turn+life*(frac(seed*3.1)-.5)*turn*.6;
    float ca = cos(ang), sa = sin(ang);
    float2 l = float2(loc.x*ca-loc.y*sa,loc.x*sa+loc.y*ca);
    if (frac(seed*7.31)>.5) l.x = -l.x;
    return l;
}
float2 AtlasUv(float2 l) { return float2(l.x*.5+.5,.5-l.y*.5); }
// a flipbook through a set's n cells (from base): a puff starts on its seed's cell and moves on through the set as it
// ages (rate cells over its life), each step cross-faded into the next so its shape changes as it rolls, in place of
// one still picture for the whole of its life
float4 AtlasFlip(float base, float n, float rate, float seed, float life, float2 uv) {
    float f = floor(frac(seed*5.3)*n)+life*rate;
    float c0 = fmod(floor(f),n), c1 = fmod(c0+1,n);
    float w = smoothstep(0.,1.,frac(f));
    float4 a = AtlasCell(base+c0,uv);
    return rate>0 && n>1 ? lerp(a,AtlasCell(base+c1,uv),w) : a;
}
// smoke and dust pictures looked up through a drifting warp: the game's smoke0 to 11 are soft round clouds, and drawn
// as they are every puff was the same disc. The warp grows as the puff ages (smoke torn as it spreads)
float2 SmokeWarp(float2 loc, float seed, float life) {
    float3 p = float3(loc*1.9,seed*23.7+life*1.4);
    float2 w = float2(Noise3(p),Noise3(p+float3(11.3,4.7,0)))-.5;
    p.xy *= 2.2;
    w += (float2(Noise3(p+3.1),Noise3(p+float3(7.9,1.3,0)))-.5)*.45;
    return loc+w*(.3+.35*life);
}
// its cover eaten at the edges by fine noise as it ages: wisps and holes in place of a disc fading as one
float SmokeErode(float a, float2 loc, float seed, float life) {
    float nf = Fbm(float3(loc*3.3,seed*19.1+life*.9));
    float k = lerp(.18,.55,smoothstep(0.,.9,life));
    return saturate((a-k*(1.3-nf))/(1-k*.5));
}

