// The motion pass, into the upscalers' motion: each blade's place last frame less its place now, in render pixels
float2 psmotion(V i) : SV_Target {
    if (i.id.y!=P_BLADE && Coverage(i,(inst[i.id.x].misc>>24)/255.0)<.5) discard;
    float2 cur = i.cur.xy/max(i.cur.z,1e-6), prev = i.prev.z>1e-6 ? i.prev.xy/i.prev.z : cur;
    float2 mv = prev-cur;
    return float2(mv.x*.5*scr.x,-mv.y*.5*scr.y);
}
