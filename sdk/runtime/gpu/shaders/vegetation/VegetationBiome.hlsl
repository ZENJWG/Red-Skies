// What grows where: the terrain's class (VegetationClassifyPS) and the place's height, slope and wetness choose the
// species, a clump at a time, so neighbours are alike and patches of one kind lie beside another's.
static const uint C_UNKNOWN = 0, C_DESERT = 1, C_JUNGLE = 2, C_ISLAND = 3, C_MESA = 4, C_MESATOP = 5, C_CLIFF = 6,
                  C_RUIN = 7, C_MEADOW = 8, C_ROCK = 9;
static const uint S_MEADOW = 0, S_COAST = 1, S_DRY = 2, S_BROAD = 3, S_TUFT = 4, S_JUNGLE = 5, S_STALK = 6, S_MOSS = 7,
                  S_FLOWER = 8, S_FERN = 9, S_SHRUB = 10, S_IVY = 11, S_REED = 12;
struct Species {
    float h, w;        // height and width, of the settings'
    float stiff;       // how little the wind moves it (1 meadow grass)
    float droop;       // how far its tip hangs over
    float curl, twist; // its tip's curl back, its turn about its own length (radians)
    float through;     // light through it
    float gloss;
    float3 root, tip;  // its colours, as shown on a screen
};
Species SpeciesOf(uint s) {
    static const Species t[13] = {
        {1.00,1.00,1.00,.34,.10, .55,.85,.35,float3(.13,.20,.07),float3(.46,.55,.20)},  // meadow
        {1.20, .50, .75,.52,.12, .90,.80,.45,float3(.30,.32,.17),float3(.70,.68,.41)},  // coast
        { .85, .55,1.15,.42,.75,1.60,.60,.30,float3(.36,.27,.14),float3(.78,.65,.38)},  // dry
        { .46,1.75,1.50,.85,.05, .35,.50,.45,float3(.09,.15,.06),float3(.29,.40,.17)},  // broad leaves
        { .50, .55,1.45,.50,.25, .70,.65,.30,float3(.19,.21,.10),float3(.52,.52,.28)},  // tufts on rock
        {1.12,1.45, .85,.62,.10, .45,.95,.55,float3(.06,.14,.05),float3(.29,.47,.15)},  // jungle
        {1.42, .34, .80,.20,.05, .20,.55,.25,float3(.32,.29,.14),float3(.80,.69,.42)},  // a stalk with its seeds
        {1.00,1.00,5.50,.40,.00, .10,.70,.40,float3(.12,.19,.05),float3(.42,.52,.17)},  // a moss leaf
        { .95, .30, .90,.15,.00, .20,.80,.30,float3(.14,.22,.08),float3(.40,.50,.20)},  // a flower's stem
        {1.10,1.00,1.60,.80,.10, .10,.95,.45,float3(.07,.16,.05),float3(.30,.48,.15)},  // a fern
        {1.60,1.00,3.50,.20,.00, .00,.55,.35,float3(.10,.13,.06),float3(.29,.36,.14)},  // a shrub
        { .30,1.00,6.00,.00,.00, .00,.80,.70,float3(.06,.14,.05),float3(.22,.40,.13)},  // an ivy leaf
        {2.00, .60,1.30,.18,.05, .30,.60,.40,float3(.18,.22,.09),float3(.55,.56,.27)}   // a reed
    };
    return t[min(s,12u)];
}
// how bright a class's own picture is: what the ground looks like over this is the light on it
float ClassAlbedo(uint cls) {
    static const float t[10] = {.36,.42,.17,.38,.40,.46,.40,.38,.47,.42};
    return t[min(cls,9u)];
}
// the year's turn on a colour (amb.w): spring fresher, autumn gold, winter dull and pale
float3 Season(float3 c, float n) {
    uint s = (uint)(amb.w+.5);
    if (s==1u) return c*float3(.92,1.10,.80);
    float g = saturate((c.g-c.r)/max(c.g,.05)*3);
    if (s==2u) return lerp(c,Lum(c)*lerp(float3(1.75,1.0,.32),float3(1.45,1.12,.42),n),.35+.5*g);
    if (s==3u) return lerp(c,Lum(c)*float3(1.12,1.03,.82)*1.05,.6);
    return c;
}

// the clump a place belongs to: the nearest of a jittered grid's points (Voronoi). Its number, where its middle is
struct Clump { float4 s, r; float2 to; float edge; };
float ClumpSize() { return 1.35*sqrt(max(kindc[0].y,.25)); }
Clump ClumpAt(float2 xz) {
    float g = ClumpSize();
    int2 i = int2(floor(xz/g));
    float b0 = 1e9, b1 = 1e9;
    int2 at = i;
    Clump o;
    o.to = 0;
    [unroll] for (int k=0; k<9; ++k) {
        int2 c = i+int2(k%3-1,k/3-1);
        float2 p = (float2(c)+.1+.8*Hash01(uint4(uint2(c),21u,5u)).xy)*g-xz;
        float d = dot(p,p);
        if (d<b0) b1 = b0, b0 = d, at = c, o.to = p;
        else b1 = min(b1,d);
    }
    o.s = Hash01(uint4(uint2(at),22u,5u));
    o.r = Hash01(uint4(uint2(at),23u,5u));
    o.edge = saturate((sqrt(b1)-sqrt(b0))/g*2.5);
    return o;
}

// the species of a clump: chosen by its number from the class's own mix, the mix leaning with broad patches of ground
uint SpeciesAt(uint cls, float2 xz, float h, float ny, float wet, Clump c) {
    if (look.x<=0) return S_MEADOW;
    float broad = ValueNoise(xz*.021,31u), r = c.s.x;
    float coast = extra.x>0 ? 1-smoothstep(3.,14.,h) : 0;  // near the sea's height
    if (cls==C_DESERT) return r<.80 ? S_DRY : r<.92 ? S_TUFT : S_STALK;
    if (cls==C_MESA || cls==C_MESATOP) return r<.55 ? S_TUFT : S_DRY;
    if (cls==C_CLIFF || cls==C_ROCK) return r<.66 ? S_TUFT : r<.92 ? S_COAST : S_BROAD;
    if (cls==C_RUIN) return r<.45 ? S_BROAD : r<.8 ? S_JUNGLE : S_TUFT;
    if (cls==C_JUNGLE) return r<.30+.35*broad ? S_JUNGLE : r<.72+.1*broad ? S_BROAD : S_MEADOW;
    // the islands and meadows: coast grass low by the sea and on the steep faces, meadow above it, dry patches between
    if (r<coast*.7) return S_COAST;
    if (ny<.55 && c.s.y<.45) return S_TUFT;
    float dry = smoothstep(.52,.82,broad)*(1-.6*wet);
    if (c.s.z<dry*.75) return c.s.w<.75 ? S_DRY : S_COAST;
    if (c.s.z>.95-.10*wet) return S_BROAD;
    return S_MEADOW;
}
// a clump's height, of its species'
float ClumpHeight(Clump c) { return .62+.62*c.r.x*c.r.x+.14*c.edge; }
