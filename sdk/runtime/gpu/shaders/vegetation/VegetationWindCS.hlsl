// The wind over the vegetation, at three scales: fronts of gusts sweeping over the hills, eddies and waves carried
// through a field, and each blade's own flutter (Flutter, in the scatter).
// The wind's direction at a point: the level's, swirled across the ground by broad eddies drifting downwind, so the
// grass of one hillside leans another way than the next and the pattern sweeps on (wind_variation, wind2.w)
float2 WindDirAt(float2 xz, float t) {
    float var = wind2.w;
    if (var<=0) return windc.xy;
    float2 q = xz*.0045-windc.xy*windc.z*.0045*t;
    float a = .55*sin(q.x*1.3+sin(q.y*.9+t*.05)*1.7)+.35*sin(q.y*1.9-q.x*.7+t*.031)+.2*sin((q.x+q.y)*3.1+t*.11);
    return Turn(windc.xy,a*.8*var);
}
// how far the wind alone would hold meadow grass over at p, once settled; fine 0 leaves out what is too small for a
// coarse grid. speed: the wind there with its gusts
float2 WindLean(float2 xz, float t, float fine, out float speed) {
    float2 dir = WindDirAt(xz,t);
    // the gusts as fronts sweeping over the ground, each along its own direction (gusts[i].w off the wind's), uneven
    // across it; their push leans the grass their way
    float gust = 0;
    float2 push = 0;
    [unroll] for (uint i=0;i<3;++i) {
        float2 gd = Turn(windc.xy,gusts[i].w);
        float tau = t-dot(xz-eye.xz,gd)/max(wind2.x,1.);
        float u = (tau-gusts[i].x)/max(gusts[i].y,.1);
        if (u>0 && u<1) {
            float e = sin(3.14159*u);
            float g = gusts[i].z*e*e*(.7+.3*sin(dot(xz,float2(-gd.y,gd.x))*.045+gusts[i].x));
            gust += g;
            push += gd*g;
        }
    }
    // eddies carried along with the wind: a slow roll over the field, not a shimmer
    float2 q = xz-dir*windc.z*.42*t;
    float eddy = .5*sin(dot(q,float2(.1,.065)))+fine*(.3*sin(dot(q,float2(-.17,.13))+1.7)+.2*sin(dot(q,float2(.3,-.23))+t*.45));
    // waves running downwind through the grass, the sweep a meadow shows in the wind (stronger with the variation)
    float wave = fine*sin(dot(xz,dir)*.32-t*(1.1+windc.z*.1)+eddy*1.6)*.6+sin(dot(xz,dir)*.11-t*(.5+windc.z*.04)+q.y*.03)*.4;
    speed = windc.z*(1+gust)*(.85+.25*eddy)*(1+(.12+.18*saturate(wind2.w))*wave);
    float bend = .95*(1-exp(-max(speed,0)/11));
    return normalize(dir*(1+gust*.2)+push*.9+1e-5)*bend;
}
