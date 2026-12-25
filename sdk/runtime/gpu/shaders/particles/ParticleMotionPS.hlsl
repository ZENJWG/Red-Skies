float4 psquadmv(VO i) : SV_Target {
    uint fam = i.info&0xFFu;
    // sparks and tracers: fast thin streaks the game moves (their motion unknown here), left to the scene's
    if (fam==F_TRACER || fam==F_SPARK || fam==F_SHOCKWAVE) discard;
    // as strong as the shape psquad draws (a puff of ours over its quad, not the game's picture: its spikes and
    // corners had moved where nothing was drawn)
    float r2 = dot(i.loc,i.loc)*((i.info&0x8000u)!=0 ? kSpill*kSpill : 1);  // (on the game's quad)
    bool onquad = any(i.loc!=0);
    float4 c = (onquad ? QTEX(i.info).SampleLevel(wrap,i.uv,14) : QTEX(i.info).Sample(wrap,i.uv))*i.col;
    float a = (i.info&0x100u)!=0 ? max(c.r,max(c.g,c.b)) : c.a;
    if (onquad) a *= exp(-3.2*r2)*2;
    // only its dense middle: our puff's billows and gaps are not this round blob, and at three times its strength
    // (full motion out to most of its radius) every puff flying out of a blast had its outward motion over what
    // showed through its thin edges, which the upscaler and frame generator dragged outward into a star of pointed
    // white and dark blades round every explosion, splash and smoke burst (the Red Skies system alone writes it)
    float w = onquad ? smoothstep(.55,.95,a) : saturate(a*3)*.5;
    return EffectMotionR(i.pos,i.wp,i.mv,w,QTEX2(i.info).Load(int3(i.pos.xy,0)).r);
}
float4 psgpumv(VO i) : SV_Target {
    uint t = (uint)i.par.x;
    bool spill = GpuSpill(t,(uint)i.par.w);
    float2 loc = i.loc*(spill ? kSpill : 1);
    float r2 = dot(loc,loc);
    // sparks and embers: thin streaks of light over whatever lies behind them, left to the scene's motion (as the
    // game's sparks are, psquadmv). Their fast motion over their whole streak had the upscaler and frame generator
    // drag the smoke and the flash behind them along it, into straight black and white lines through the cloud
    // (drops and clods likewise: mostly gaps, what shows through them not theirs to move)
    if (t!=F_FLAME && ShapeOf((uint)i.par.w)!=0) discard;
    if (t==F_RAIN || t==F_SPARK || t==F_EMBER || r2>=(spill ? kSpill*kSpill : 1)) discard;
    // its motion as strong as it shows (its billowed shape and fade, as psgpu draws it): over its whole disc, an
    // explosion's puffs flying out of the blast had handed their outward motion to the fireball showing through their
    // thin edges and gaps, and the upscaler and frame generator dragged its light outward into spiked radial streaks
    float life = i.par.y, n;
    float dens = PuffDensity(loc,frac(i.par.w),life*8,n);
    float a = dens*smoothstep(0,.025,life)*(1-smoothstep(.45,1,life))*lerp(1,.5,life);
    // (only where it is thick: its thin edges and gaps keep the motion of what shows through them, see psquadmv)
    float w = smoothstep(.5,.9,a);
    return EffectMotion(i.pos,i.wp,i.mv,w);
}

// the fragments (F_SHARD), GPU instanced 3D meshes: each an irregular double pyramid of 12 triangles made here from its
// seed (no vertex buffer), shaped by its material (a thin bent plate of metal, a long wood splinter, a chunk of stone,
// a thin flake of glass), turned by its tumble about an axis of its own; lit as a material (the sun's light and a
// specular lobe by its roughness, the sky reflected by its Fresnel term, metal tinting its reflection), glowing as it
// burns; written to the depth where the frame's depth is this target's (else tested against it here)
float3 MeshCorner(uint k, float seed, uint m) {
    if (k>=8u) return 0;
    float3 c;
    if (k<6u) {
        float4 h = Hash01(uint4(asuint(seed),k,m,83u));
        float a = (float(k)+(h.x-.5)*.55)*1.0471976;
        float r = .55+.55*h.y;
        c = float3(cos(a)*r,(h.z-.5)*.25,sin(a)*r);
    } else {
        float4 h = Hash01(uint4(asuint(seed),k,m,84u));
        c = float3((h.x-.5)*.6,(k==6u ? 1 : -1)*(.5+.6*h.y),(h.z-.5)*.6);
    }
    float3 sc = m==M_WOOD ? float3(2.4,.2,.3) : m==M_STONE ? float3(1,.8,.9) : m==M_GLASS ? float3(1.1,.07,.85)
              : float3(1.15,.13,.8);  // metal (and a blast's fragments)
    return c*sc;
}
