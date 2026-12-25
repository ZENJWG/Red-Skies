// the budget kept on the GPU, by what the last frame's particles really covered: how many times over the screen the
// blended ones were drawn (A_AREA, summed as they are listed) and how full the pool is, made into the share of our own
// extra particles born next frame (A_SHARE). The game's own, tracers and rockets are never thinned
static const uint A_SHARE = 36, A_LAYERS = 40, A_AREA = 140;
float ShareNow() {
    float s = asfloat(args.Load(A_SHARE));
    return s>0 && s<=1 ? s : 1;  // (none yet: all of them)
}
void BudgetStep() {
    float layers = args.Load(A_AREA)*16./max(scr.x*scr.y,1);
    float full = args.Load(A_ALIVE)/max(sim.y,1);
    float want = min(saturate(4/max(layers,1e-3)),saturate((1-full)*5));
    float s = ShareNow();
    // (down in a few frames, back up over a second or two)
    s = clamp(lerp(s,want,want<s ? .25 : .03),.1,1);
    args.Store(A_SHARE,asuint(s));
    args.Store(A_LAYERS,asuint(layers));
}
// whether emitter e's i-th particle is worth its birth: not one wholly behind the camera that will be gone before it is
// looked at, nor one too small to show from here, nor one over the share
bool Worth(E e, uint i) {
    uint t = e.fam&0xFFu;
    if (e.heat>1.5 || e.heat<-.5 || t==F_TRACER || t==F_RAIN) return true;  // the game's, a tracer's smoke, rain
    float3 d = e.pos-eye.xyz;
    float dist = length(d), size = max(e.size,.2);
    float ahead = dot(d,float3(vp[3].x,vp[3].y,vp[3].z));
    bool brief = t==F_SPARK || t==F_EMBER || t==F_WATER || t==F_IMPACT || t==F_GLOW;
    if (brief && ahead<-40-size*4) return false;
    if (size*3<dist*camu.w*2) return false;
    float share = ShareNow();
    return share>=1 || Hash01(uint4(asuint(e.seed),i,e.fam,93u)).x<share;
}
