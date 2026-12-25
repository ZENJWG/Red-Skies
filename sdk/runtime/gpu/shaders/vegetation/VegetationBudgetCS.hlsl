// The arguments of what the GPU sends itself, and what the frame needed (read back: gpu/vegetation.cpp thins the blades
// by the time they took, and by how full the buffers were). counts: 0 the patches, 1 the blades, 2 each list's.
// args: the scatter's groups, then each list's mesh groups
RWStructuredBuffer<uint> argsw : register(u14);
// (a shrub takes three groups: ShrubMS)
static const uint kEach[kLists] = {16u,32u,64u,32u,8u,2u,1u,16u,8u,1u};  // of a list's, what one mesh group draws
[numthreads(1,1,1)]
void csbegin(uint id : SV_DispatchThreadID) {
    [unroll] for (uint i=0; i<16u; ++i) counts[i] = 0;
}
[numthreads(1,1,1)]
void csargs(uint id : SV_DispatchThreadID) {
    if (kind==0) {
        argsw[0] = min(counts[C_PATCH],min((uint)caps.y,65535u)), argsw[1] = 1, argsw[2] = 1;
    } else {
        [unroll] for (uint l=0; l<kLists; ++l) {
            uint n = min(counts[C_LIST+l],ListMost(l)), e = kEach[l];
            argsw[4+l*4] = min((n+e-1)/e*(l==L_SHRUB ? 3u : 1u),65535u), argsw[5+l*4] = 1, argsw[6+l*4] = 1, argsw[7+l*4] = n;
        }
    }
}
