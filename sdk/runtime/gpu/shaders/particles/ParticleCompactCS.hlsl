// places taken in a list by its counter: one atomic for a whole wave of threads, each its place among them, where the
// shaders are Shader Model 6 (else one a thread). Every thread that gets here must want a place in the same list
uint Take(uint at) {
    uint old = 0;
#if __SHADER_TARGET_MAJOR>=6
    uint n = WaveActiveCountBits(true), me = WavePrefixCountBits(true);
    if (WaveIsFirstLane()) args.InterlockedAdd(at,n,old);
    return WaveReadLaneFirst(old)+me;
#else
    args.InterlockedAdd(at,1,old);
    return old;
#endif
}
void Total(uint at, uint v) {
    uint old;
#if __SHADER_TARGET_MAJOR>=6
    v = WaveActiveSum(v);
    if (WaveIsFirstLane()) args.InterlockedAdd(at,v,old);
#else
    args.InterlockedAdd(at,v,old);
#endif
}
