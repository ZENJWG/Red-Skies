// What lasts: vegetation pressed flat (x) and burnt (y). An explosion or a crash burns what is near and lays flat what
// is round it; it stands up again over extra.z seconds, a burn greens over extra.y. A plane's wash lays grass down only
// for a moment
float4 Harm(float4 g, float3 p, float flatten, float dt) {
    float2 h = g.xy;
    if (simd.w>0 && simd.z>0) {
        uint nb = min((uint)wind2.z,8u);
        [loop] for (uint j=0;j<nb;++j) {
            float4 B = blasts[2*j];
            float age = blasts[2*j+1].x;
            if (age>.7 || age<0) continue;
            float r = length(p-B.xyz)/max(B.w,1);
            // (ragged: a burn's edge follows the ground's own patches)
            float rag = .75+.5*ValueNoise(p.xz*.45,51u);
            h.y = max(h.y,1-smoothstep(.55*rag,1.25*rag,r));
            h.x = max(h.x,.95*(1-smoothstep(.9*rag,2.3*rag,r)));
        }
    }
    // (steps of 1/255 at least: an 8 bit target would never forget)
    h.x = max(h.x,flatten*.35);
    h.x -= max(dt/max(extra.z,.5),h.x<.35 ? dt*.25 : 0);
    h.y -= dt/max(extra.y,1);
    return float4(saturate(h),0,0);
}
