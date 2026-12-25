// off a surface: a fragment's tumble slowed, its bounce by its material (metal livelier than stone), and at rest on
// ground once slow (lying there until its life is out)
void BounceFragment(inout P p, inout float3 v, inout float3 np, float3 S, float3 n) {
    uint m = MaterialOf(p.fam);
    float e = m==M_METAL ? .38 : m==M_WOOD ? .32 : m==M_GLASS ? .22 : .26;
    float vn = dot(v,n);
    if (vn<0) v -= n*vn*(1+e);
    v -= (v-n*dot(v,n))*.35;  // friction along it
    p.carry.x *= -.6;
    np = S+n*max(p.size*.3,.03);
    if (length(v)<1.2 && n.y>.55) { v = 0; p.carry.x = 0; p.fam |= P_REST; }
}

// a particle meeting a surface: a fragment bounces by its material; grit, leaves and ash settle; a spark striking hard
// throws off a smaller one or two (secondary sparks); the rest bounce as they did
void Hit(inout P p, inout float3 v, inout float3 np, uint t, float3 S, float3 n, uint id) {
    if (t==F_SHARD) { BounceFragment(p,v,np,S,n); return; }
    if (t==F_GRIT || t==F_LEAF || t==F_ASH) {
        np = S+n*.02;
        v = t==F_GRIT && length(v)>3 ? reflect(v,n)*.25 : 0;
        if (length(v)<.5) { v = 0; p.fam |= P_REST; p.carry.x = 0; }
        return;
    }
    float sp = length(v+p.carry);
    Bounce(v,p.carry,np,t,S,n);
    if (t==F_SPARK && sp>8 && (p.fam&P_CHILD)==0) {
        float4 h = Hash01(uint4(asuint(p.seed),asuint(eye.w),id,79u));
        uint k = h.x<.6 ? 1u : 2u;
        for (uint j=0;j<k;++j) {
            float3 jit = (Hash01(uint4(asuint(p.seed),j,id,80u)).xyz-.5)*2;
            float3 cv = normalize(reflect(normalize(v+1e-4),n)+jit*.7+n*.3)*sp*(.25+.25*h.y);
            SpawnChild(ChildOf(p,F_SPARK,np,cv,.15+.35*h.z,p.size*.6));
        }
    }
}

