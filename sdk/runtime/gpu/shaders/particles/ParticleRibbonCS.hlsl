// the trails' pool made anew (a new budget, a new level: every slot free), a thread a slot
[numthreads(64,1,1)]
void cstrailinit(uint id : SV_DispatchThreadID) {
    uint n = (uint)wisp.z;
    if (id==0) args.Store(A_TFREE,n);
    if (id>=n) return;
    tfree[id] = id;
    trails[id*(TRAIL_PTS+1)+TRAIL_PTS] = 0;
}
// a slot for a newborn's trail, if any is free (its index + 1 in pad; 0 none)
float TrailTake(float3 pos) {
    if (wisp.z<1) return 0;
    int old;
    args.InterlockedAdd(A_TFREE,-1,old);
    if (old<=0) { args.InterlockedAdd(A_TFREE,1); return 0; }
    uint slot = tfree[old-1];
    uint b = slot*(TRAIL_PTS+1);
    [unroll] for (uint k=0;k<TRAIL_PTS;++k) trails[b+k] = float4(pos,0);
    trails[b+TRAIL_PTS] = float4(0,0,1,0);  // head, time since its last point, points
    return float(slot+1);
}
void TrailGive(P p) {
    if (p.pad<.5 || (p.fam&0xFFu)==F_LEAF || (p.fam&P_GAME)!=0) return;  // (a leaf's, a game born puff's: its colour)
    uint i;
    args.InterlockedAdd(A_TFREE,1,i);
    tfree[i] = (uint)p.pad-1;
}
bool WantsTrail(P p) {
    uint t = p.fam&0xFFu;
    return (t==F_SPARK || t==F_EMBER) && (p.fam&(0x200u|P_CHILD))==0;
}

