// The culling and the scatter as a work graph (D3D12 Work Graphs, vegetation_backend work_graph): the GPU starts each
// patch's scatter as soon as its culling keeps it, with no list of patches in memory and no wait between the two. The
// same functions, so the same blades. Shader Model 6.8; the compute passes and their indirect dispatch stay the default.
struct VgRing { uint3 grid : SV_DispatchGrid; uint kind, ring; };  // kind 2: the surfaces
struct VgPatch { uint entry; };

[Shader("node")] [NodeLaunch("broadcasting")] [NodeIsProgramEntry] [NodeMaxDispatchGrid(4096,1,1)] [NumThreads(64,1,1)]
void vgcull(DispatchNodeInputRecord<VgRing> r, uint idx : SV_DispatchThreadID,
            [MaxRecords(64)] [NodeId("vgscatter")] NodeOutput<VgPatch> to) {
    uint k = r.Get().kind, lv = r.Get().ring;
    bool keep;
    uint entry;
    [branch] if (k==2) { keep = CullSurface(idx); entry = idx|(1u<<31); }
    else { keep = CullPatch(idx,k,lv); entry = PatchEntry(idx,k,lv); }
    // (counted, and held to as many patches as the other way has room for)
    uint n = WaveActiveCountBits(keep), at = 0;
    if (WaveIsFirstLane() && n>0) InterlockedAdd(counts[C_PATCH],n,at);
    at = WaveReadLaneFirst(at)+WavePrefixCountBits(keep);
    keep = keep && at<(uint)caps.y;
    ThreadNodeOutputRecords<VgPatch> o = to.GetThreadNodeOutputRecords(keep ? 1 : 0);
    if (keep) o.Get().entry = entry;
    o.OutputComplete();
}

[Shader("node")] [NodeLaunch("broadcasting")] [NodeDispatchGrid(1,1,1)] [NumThreads(64,1,1)]
void vgscatter(DispatchNodeInputRecord<VgPatch> r, uint tid : SV_GroupThreadID) { ScatterPatch(tid,r.Get().entry); }
