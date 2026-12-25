// The blades of the patches kept, each worked out once a frame: where it stands, what it is, how it is coloured and
// how it leans; the mesh shaders (the blades, their soft edges, their motion) then only shape it.
RWStructuredBuffer<Inst> instw : register(u6);
RWStructuredBuffer<uint> listsw : register(u7);

// a blade: blade k of level M's cell ci. Each level's cell owns the ranks [4^-(M+1), 4^-M) (the top level [0, 4^-M)),
// 18 blades (24 at the top), spread evenly over the cell (the R2 sequence, shifted for each: any run of its points lies
// evenly, as blue noise does), so no smaller patch holds more than a few of a larger cell's blades
static const uint kOwn = 18, kTopOwn = 24;
void BladeAt(uint kd, uint M, int2 ci, uint k, out float2 xz, out float rank, out float4 s) {
    uint top = TopRing(kd);
    uint cnt = M==top ? kTopOwn : kOwn;
    float hi = exp2(-2.0*M), lo = M==top ? 0 : hi*.25;
    s = Hash01(uint4(uint(ci.x),uint(ci.y),M|(kd<<8),k));
    float4 cell = Hash01(uint4(uint(ci.x),uint(ci.y),M|(kd<<8)|(1u<<16),77u));
    rank = lo+(hi-lo)*(float(k)+s.w)/float(cnt);
    float2 r2 = frac(cell.xy+float2(.7548776662,.5698402910)*float(k)+(s.xy-.5)*.09);
    xz = (float2(ci)+r2)*PatchSize(kd,M);
}
// how much of the full density shows at distance d: all of it out to d0, then falling as 1/d^2 (as many blades a
// pixel far as near); the GPU budget's share of it (fadec.z) nearer
float Keep(uint kd, float d) {
    float d0 = rings.w*kindc[kd].x*fadec.z;
    return min(1.0,d0*d0/max(d*d,1e-6))*lerp(1,fadec.z,.6);
}

// the surfaces' level at a distance (the coarser of two shown there is not drawn as shells twice)
uint SurfNear(float d) { return (uint)max(0.,floor(log2(max(d,1e-3)/SurfD0(1)))); }

// a blade's height and fade from its weight (cover), its pass (thinning, the farthest), its distance; false when
// there is nothing to draw
bool Grow(uint kd, float full, float w, float pass, float dist, out float height, out float fade) {
    height = 0;
    fade = 0;
    if (w<.01 || pass<.004) return false;
    fade = smoothstep(0.,.55,pass);
    // shorter the farther it is, as a meadow looks toward the horizon: full by the camera, about half at the
    // farthest, without a step anywhere
    height = full*(.3+.7*smoothstep(.1,1.,pass))*(.45+.55*exp(-2.2*dist/kindc[kd].z))*w;
    // a few pixels tall at most: shrunk and faded out, not drawn as slivers that crawl over the pixels
    float px = smoothstep(.8,2.2,height/max(dist*wind2.y,1e-6));
    height *= .5+.5*px;
    fade *= px;
    return height>=.004 && fade>=.01;
}
// what else may stand in a blade's place: flowers, ferns, shrubs, reeds; none 0. Only blades of the larger cells (a
// rank low enough to be seen from as far as the plant should be) are asked, so each kind's number is its own, whatever
// the grass's density
uint PlantAt(uint cls, uint M, float2 xz, float h, float ny, float cov, float wet, Clump c, float4 s) {
    if (look.y<=0 || look.x<=0 || cov<.25) return 0;
    float cell = kindc[0].x*kindc[0].x/24;  // units squared a blade
    float broad = ValueNoise(xz*.033,61u), few = look.y;
    bool green = cls==C_JUNGLE || cls==C_ISLAND || cls==C_MEADOW || cls==C_RUIN || cls==C_UNKNOWN;
    if (M>=4u) {
        float each = cell*256, want = 0;
        if (green) want = .010*smoothstep(.45,.75,broad);
        if (cls==C_JUNGLE) want = .022*smoothstep(.3,.7,broad);
        if (cls==C_DESERT || cls==C_MESATOP) want = .008;
        if (s.x<want*each*few && ny>.5) return S_SHRUB;
    }
    if (M>=3u) {
        float each = cell*64;
        if (extra.x>0 && h<3.6 && (cls==C_JUNGLE || cls==C_MEADOW || cls==C_ISLAND) && s.y<.5*each*few && broad>.35) return S_REED;
        float want = cls==C_JUNGLE ? .10*smoothstep(.35,.6,ValueNoise(xz*.07,62u)) : cls==C_RUIN ? .05 : cls==C_ISLAND ? .02*wet*step(.6,broad) : 0;
        if (s.z<want*each*few) return S_FERN;
    }
    if (M>=2u) {
        // flowers in drifts
        float each = cell*16, drift = smoothstep(.60,.78,ValueNoise(xz*.055,63u));
        float want = cls==C_MEADOW ? .9 : cls==C_ISLAND || cls==C_UNKNOWN ? .5 : cls==C_JUNGLE ? .25 : cls==C_DESERT ? .10 : 0;
        if (amb.w>1.5) want *= .15;  // (autumn, winter)
        if (amb.w==1) want *= 1.6;
        if (s.w<want*drift*each*few && ny>.35) return S_FLOWER;
    }
    return 0;
}

void Put(bool take, Inst v, uint list) {
    // the wave's own places first, then each its list's
    uint n = WaveActiveCountBits(take), at = 0;
    if (n==0) return;
    if (WaveIsFirstLane()) InterlockedAdd(counts[C_BLADES],n,at);
    at = WaveReadLaneFirst(at)+WavePrefixCountBits(take);
    take = take && at<(uint)caps.x;
    if (take) instw[at] = v;
    [loop] for (uint l=0; l<kLists; ++l) {
        bool mine = take && list==l;
        uint m = WaveActiveCountBits(mine), p = 0;
        if (m==0) continue;
        if (WaveIsFirstLane()) InterlockedAdd(counts[C_LIST+l],m,p);
        p = WaveReadLaneFirst(p)+WavePrefixCountBits(mine);
        if (mine && p<ListMost(l)) listsw[ListStartR(l)+p] = at;
    }
}

// a blade's colour: its species' own under the light the ground stands in (how bright the ground is there over how bright
// its picture is). Half of the picture's own dark and light carries over, all of it far away, so the field and the bare
// ground beside it are one place; its hue only a little (grass on purple rock is green)
float3 BladeColour(Species sp, Ground g, float s, Clump c, float t, float hurt, float away) {
    // (the sun's hue only where the sun is)
    float3 light = max(suncol.rgb*saturate(dot(g.n,sun.xyz)*1.2+.05)+amb.rgb,.05);
    light /= Lum(light);
    float L = max(Lum(g.col),.02);
    float3 own = Season(lerp(sp.root,sp.tip,t),s);
    own *= 1+.16*(c.r.y-.5)+.14*(s-.5);
    own.r *= 1+.22*(c.r.z-.5);
    float3 hue = own/max(Lum(own),.02)*light;
    float hold = g.cls==C_DESERT ? .30 : g.cls==C_UNKNOWN ? .45 : g.cls==C_JUNGLE ? .22 : .12;
    float mine = Lum(own)*L/ClassAlbedo(g.cls);
    float3 col = lerp(hue,g.col/L,hold)*exp2(lerp(log2(max(mine,1e-3)),log2(L*1.1),lerp(.45,.85,away)));
    // burnt: black at first, ash in it
    float burnt = saturate(hurt*1.25-.2*s);
    return lerp(col,L*lerp(float3(.26,.22,.19),float3(.62,.58,.54),smoothstep(.55,1.,s))*(.7+.5*s),burnt);
}

void ScatterPatch(uint tid, uint e) {
    bool onsurf = (e>>31)!=0;
    uint lv = 0, k0 = 0, total = 0, own = 0, top = 0, hc = 0;
    int2 pc = 0;
    float2 plo = 0, phi = 0;
    float3 SP = 0, SN = float3(0,1,0);
    float cs = 0;
    int3 sc = 0;
    Ground sg;
    sg.h = 0; sg.cov = 0; sg.wet = 0; sg.cls = 0; sg.n = SN; sg.col = 0;
    uint sid = e&0x3FFFFu;
    [branch] if (onsurf) {
        uint4 a = surf[sid*2], b = surf[sid*2+1];
        k0 = (b.w>>28)&1u;
        lv = (b.w>>24)&15u;
        SP = asfloat(a.yzw);
        SN = OctUnpack(b.y>>16);
        cs = SurfCell(k0,lv);
        sc = int3(floor(SP/cs));
        hc = SurfHash(sc,lv,k0).z;
        sg.h = SP.y;
        sg.cov = float2((b.x>>24)/255.0,(b.y&63u)/63.0)*SeaLeaves(SP.y);
        sg.wet = ((b.y>>6)&63u)/63.0;
        sg.cls = (b.y>>12)&15u;
        sg.n = SN;
        sg.col = float3(b.x&255u,(b.x>>8)&255u,(b.x>>16)&255u)*(2.0/255.0);
        total = kSurfCand;
    } else {
        k0 = (e>>19)&1u;
        lv = (e>>15)&15u;
        uint side = 2*(uint)rings.x, idx = e&0x7FFFu;
        float S = PatchSize(k0,lv);
        pc = int2(round(eye.xz/(2*S)))*2-(int)rings.x+int2(idx%side,idx/side);
        plo = float2(pc)*S;
        phi = plo+S;
        // the candidates: the patch's own cell's blades, then each larger cell's around it (those that fall inside)
        top = TopRing(k0);
        own = lv==top ? kTopOwn : kOwn;
        total = own+(lv<top ? kOwn*(top-lv-1)+kTopOwn : 0u);
    }
    const bool moss = k0!=0;
    // moss close by: this patch's cushions, five layers of them, ten very near (MossShellMS)
    if (moss && caps.w>.5 && tid==0) {
        float3 mid = onsurf ? SP : float3(clamp(eye.x,plo.x,phi.x),0,clamp(eye.z,plo.y,phi.y));
        Ground q;
        if (!onsurf && FieldFrom(mid.xz,0,q)) mid.y = q.h;
        float dn = length(mid-eye.xyz);
        uint n = dn>min(caps.w>1.5 ? 14. : 7.,.0048/wind2.y) || (onsurf && lv>SurfNear(dn)) ? 0u : dn<(caps.w>1.5 ? 6. : 3.) ? 2u : 1u, p;
        if (n>0) {
            InterlockedAdd(counts[C_LIST+L_SHELL],n,p);
            [loop] for (uint q2=0; q2<n; ++q2)
                if (p+q2<ListMost(L_SHELL)) listsw[ListStartR(L_SHELL)+p+q2] = (e&0xBFFFFFFFu)|(q2<<30);
        }
    }
    const float far = kindc[k0].z;
    [loop] for (uint r=0; r<4u; ++r) {
        uint j = tid+64*r;
        if (!WaveActiveAnyTrue(j<total)) break;
        bool take = false;
        uint list = 0;
        Inst o = (Inst)0;
        [branch] if (j<total) {
            // (one way out, by ok: the appends below need the whole wave)
            bool ok = true;
            uint M = lv, k = j;
            int2 ci = 0;
            float3 root = 0;
            float rank = 0, dist = 0, kp = 1, pass = 0, w = 0;
            float4 s = 0, s2 = 0;
            uint4 id = 0;
            Ground g = sg;
            [branch] if (!onsurf) {
                if (j>=own) {
                    uint jj = j-own, a = jj/kOwn;
                    if (lv+1+a<top) M = lv+1+a, k = jj%kOwn;
                    else M = top, k = jj-kOwn*(top-lv-1);
                }
                ci = pc>>(M-lv);
                float2 xz;
                BladeAt(k0,M,ci,k,xz,rank,s);
                ok = all(xz>=plo) && all(xz<phi);
                [branch] if (ok) {
                    ok = FieldFrom(xz,FieldLevel(length(xz-eye.xz),2),g) && g.h>=-1;
                    root = float3(xz.x,g.h,xz.y);
                    dist = length(root-eye.xyz);
                    kp = Keep(k0,dist);
                    pass = saturate((kp-rank)/(.35*rank+1e-7))*(1-smoothstep(far*.8,far,dist));
                    s2 = Hash01(uint4(uint(ci.x),uint(ci.y),M|(k0<<8)|(2u<<16),k));
                    id = uint4(uint(ci.x),uint(ci.y),M|(k0<<8),k);
                    w = FieldShare(g.n.y);
                }
            } else {
                ok = SurfRoot(SP,SN,sc,cs,hc,j,root,s);
                [branch] if (ok) {
                    dist = length(root-eye.xyz);
                    s2 = Hash01(uint4(hc,j,8u,k0));
                    float d0 = SurfD0(k0);
                    kp = min(1.0,d0*d0/max(dist*dist,1e-6));
                    // its level's share at its distance past its rank (the next level's coming in as these go)
                    pass = saturate((SurfLevelW(k0,lv,dist)*lerp(1,fadec.z,.8)-s2.z)/.25)*(1-smoothstep(far*.8,far,dist));
                    id = uint4(hc,j,lv|(k0<<8)|(1u<<15),sid);
                    w = 1-FieldShare(SN.y);
                }
            }
            ok = ok && dist<=far && pass>.004;
            [branch] if (ok) {
                float cov = moss ? g.cov.y : g.cov.x;
                // the weight: on enough cover, on the field's share of the slope (steeper is the surfaces')
                w *= saturate((cov*1.4*fieldc.w-s2.x)/.2);
                // the clump it belongs to (a wall's by the height too, or a column of it would be one clump)
                float2 at = onsurf ? root.xz+root.y*float2(.83,-.57) : root.xz;
                Clump c = ClumpAt(at);
                Species sp;
                uint kindOf = S_MOSS, plant = 0;
                float full;
                bool flower = false;
                if (moss) {
                    sp = SpeciesOf(S_MOSS);
                    full = kindc[1].y*(.014+.022*s2.y)*(.65+.35*cov);
                } else {
                    kindOf = SpeciesAt(g.cls,at,root.y,g.n.y,g.wet,c);
                    float4 s3 = Hash01(uint4(id.x,id.y,id.z|(5u<<20),id.w));
                    plant = PlantAt(g.cls,onsurf ? 0u : M,root.xz,root.y,g.n.y,cov,g.wet,c,s3);
                    // ivy on the ruins' and rocks' steep faces
                    if (onsurf && look.y>0 && look.x>0 && (g.cls==C_RUIN || g.cls==C_JUNGLE || g.cls==C_CLIFF) && g.n.y<.45 &&
                        s3.x<(g.cls==C_RUIN ? .75 : .25)*look.y && ValueNoise(at*.21,64u)>.42) plant = S_IVY;
                    // a stalk gone to seed here and there in a meadow
                    if (plant==0 && look.x>0 && look.y>0 && (kindOf==S_MEADOW || kindOf==S_COAST || kindOf==S_DRY) && s3.y<.045) kindOf = S_STALK;
                    if (plant!=0) kindOf = plant;
                    sp = SpeciesOf(kindOf);
                    full = kindc[0].y*sp.h*(.62+.45*s2.y)*ClumpHeight(c)*(.6+.4*cov);
                    // a clump thins to its edge; the taller grass's gaps show the ground
                    w *= lerp(1,saturate(c.edge*2.4+1.25-s2.w*1.1),.75);
                    // big plants do not grow with the grass's own height setting, or not as fast
                    if (kindOf==S_SHRUB || kindOf==S_FERN || kindOf==S_IVY) full *= rsqrt(max(kindc[0].y,1));
                }
                if (plant!=0) w = saturate(w*3), pass = saturate(pass*2);
                float height, fade;
                ok = Grow(k0,full,w,pass,dist,height,fade) && GroundedN(root,g.n,dist);
                [branch] if (ok) {
                    height *= Clear(root,height);
                    ok = height>.004;
                }
                [branch] if (ok) {
                    float pixel = max(dist*wind2.y,1e-6);
                    float2 lean, rate, hurt;
                    float speed;
                    [branch] if (onsurf) {
                        uint4 q = sstate[sid];
                        lean = lerp(Unpack2(q.y),Unpack2(q.x),simc.w);
                        rate = (Unpack2(q.x)-Unpack2(q.y))/max(simd.x,1e-3);
                        hurt = Unpack8(q.w).xy;
                        speed = windc.z;
                    } else {
                        if (!SimAt(root.xz,lean,rate,hurt)) {
                            lean = WindLean(root.xz,eye.w,0,speed)*windc.w;
                            rate = (lean-WindLean(root.xz,eye.w-.05,0,speed)*windc.w)*20;
                        }
                        speed = windc.z;
                    }
                    // the blade's own flutter in the wind, across it and along
                    float ph = s2.y*6.2831853+c.r.w*2.4, f = 1.5+speed*.06, soft = 1/sp.stiff;
                    float amp = (.035+.085*saturate(speed/18))*windc.w;
                    float2 dir = windc.xy, perp = float2(-dir.y,dir.x);
                    float2 fl = perp*sin(eye.w*f*2.1+ph)*amp+dir*sin(eye.w*f*1.3+ph*1.7)*amp*.6;
                    float tp = eye.w-peye.w;
                    float2 fp = perp*sin(tp*f*2.1+ph)*amp+dir*sin(tp*f*1.3+ph*1.7)*amp*.6;
                    float2 now = (lean+fl)*soft, was = (lean-rate*peye.w+fp)*soft;
                    // how it stands with no wind: its clump's way, its own a little
                    float a = c.r.y*6.2831853;
                    float yaw = moss ? s2.z*6.2831853 : a+(s2.z-.5)*3.6;
                    float tilt = moss ? .8+.6*s2.w : .10+.30*s2.w+.22*c.r.z;
                    if (!moss && !onsurf && plant==0) {
                        // drawn in to the clump's middle, and leaning out of it
                        float cg = ClumpSize();
                        float2 outw = -c.to/cg;
                        now += outw*.22, was += outw*.22;
                    }
                    float wide;
                    float comp = plant!=0 ? 1 : min(rsqrt(max(kp,1e-4)),3.0);
                    if (moss) wide = min(.009*(.75+.5*s2.y)*sqrt(kindc[1].y)*jit.w,height*.7*jit.w)*comp;
                    else wide = min(.045*sqrt(kindc[0].y)*(.75+.5*s2.y)*jit.z*sp.w,height*.32*sp.w*jit.z)*comp;
                    float2 can = moss ? float2(1,-1) : CanopyAt(root.xz);
                    if (onsurf) can.x = 1;
                    // the colour half way up; the pixel shader darkens the root and lights the tip
                    float3 col = BladeColour(sp,g,s2.y,c,.72,hurt.y,smoothstep(.05,.6,dist/far));
                    if (moss) {
                        // (as MossMaterial has the moss it stands on)
                        col = Lum(g.col)/max(ClassAlbedo(g.cls),.27)*lerp(float3(.52,.74,.24),float3(.86,1.0,.38),s2.y)*lerp(.36,.27,suncol.w);
                        // a few in flower
                        float4 fl4 = Hash01(uint4(uint(int(floor(root.x*.4))),uint(int(floor(root.z*.4))),9u,1u));
                        flower = look.y>0 && fl4.x<.07 && s2.x>.72*cov;
                    }
                    float tall = height/pixel;
                    height *= 1-.62*saturate(hurt.y*1.2);
                    o.root = root;
                    o.size = Pack2(float2(height,wide));
                    o.look = OctPack(g.n)|(kindOf<<16)|((flower ? 1u : 0u)<<20)|(uint(saturate(fade)*255+.5)<<24);
                    o.col = Pack8(float4(col*.5,s2.x));
                    o.lean = Pack2(now);
                    o.plean = Pack2(was);
                    o.pose = Pack8(float4(frac(yaw/6.2831853),saturate(tilt*.5),max(hurt.x,0),hurt.y));
                    o.misc = Pack8(float4(can.x,saturate(.35*g.wet+.65*suncol.w),s2.z,s2.w));
                    list = moss ? L_MOSS : tall>=look.z ? L_NEAR : tall>=look.w ? L_MID : L_FAR;
                    if (plant==S_FLOWER && tall>5) list = L_FLOWER;
                    if (plant==S_FERN && tall>8) list = L_FERN;
                    if (plant==S_SHRUB && tall>5) list = L_SHRUB;
                    if (plant==S_IVY) list = L_IVY;
                    if (plant==S_REED && tall>9) list = L_REED;
                    take = true;
                }
            }
        }
        Put(take,o,list);
    }
}
[numthreads(64,1,1)]
void csscatter(uint tid : SV_GroupThreadID, uint3 gid : SV_GroupID) { ScatterPatch(tid,patches[gid.x]); }
