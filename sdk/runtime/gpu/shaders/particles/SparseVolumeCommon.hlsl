// The shared volume (volume_fx.h): smoke, fire, dust, mist and spray of every effect in one sparse volume, marched once
// a pixel. Eight levels of bricks round the camera (a clipmap: each level's cells twice the last's), a brick only where
// something is. A brick is 8 x 8 x 8 samples over 7 cells: its last samples are its neighbour's first, so that it is
// sampled smoothly right across without looking its neighbours up.
static const uint kLevels = 8u, kSide = 64u, kTable = kSide*kSide*kSide, kAtlas = 16u;
static const float kCells = 7;
cbuffer VC : register(b1) {
    float4 vgrid;      // the finest level's cell (units), bricks at most, nodes at most, blobs at most
    int4 vlo[8];       // each level's window: its lowest brick
    int4 vlop[8];      // last frame's
    float4 vres;       // the march's size: w, h, 1/w, 1/h
    float4 vset;       // march steps, cells across a puff's radius, the light's steps, this frame's march offset (0 to 1)
    float4 vmisc;      // the colour's history kept, the light's history kept, the frame, tiles across
    float4 vpvp[4];    // last frame's world to clip
    float4 vprev;      // last frame's camera
    uint4 vin;         // the volume list's first entry, its entries at most, 1 all the light afresh, 0
    float4 vlook;      // the detail's strength, light added by fire on smoke, the sun's forward scattering, ambient
    float4 vsite[8];   // the sparse fluid (sparse_fluid.h): 0 its two grids' cells, how far between its last two steps,
                       // 1 when there is any; 1, 2 the grids' windows; 3, 4 the step's before; 5 its atlas in bricks
};
struct Blob { float3 pos; float r; float3 alb; float ext; float seed, life, cool, bias; uint kind; float reach; float2 pad; float4 c0; float4 c1; };
static const uint VK_SMOKE = 0u, VK_FIRE = 1u, VK_SITE = 2u, VK_CAPSULE = 3u;

uint TableAt(uint level, int3 b) { uint3 w = uint3(b)&(kSide-1); return level*kTable+w.x+kSide*(w.y+kSide*w.z); }
float CellOf(uint level) { return vgrid.x*float(1u<<level); }
float BrickOf(uint level) { return CellOf(level)*kCells; }
bool InWindow(uint level, int3 b) { return all(b>=vlo[level].xyz) && all(b<vlo[level].xyz+(int)kSide); }
// the blob's own axes: the noise is a lattice's, its lumps lined up with the axes it is looked up along
float3x3 TurnOf(float seed) {
    float4 h = frac(seed*float4(.7548,.5698,.3819,.2360)+float4(.13,.57,.29,.83))*2-1;
    float4 q = normalize(h+float4(0,0,0,.01));
    float3 a = q.xyz*2, b = a*q.xyz;
    float xy = a.x*q.y, xz = a.x*q.z, yz = a.y*q.z, wx = a.x*q.w, wy = a.y*q.w, wz = a.z*q.w;
    return float3x3(1-b.y-b.z,xy-wz,xz+wy,xy+wz,1-b.x-b.z,yz-wx,xz-wy,yz+wx,1-b.x-b.y);
}
// how far off a view's depth slice is (128 of them, each 7% farther than the last)
static const float kSlice = 14.7;
uint SliceOf(float d) { return (uint)clamp(log(max(d,.5)*2)*kSlice,0.,127.); }
float SliceNear(uint s) { return s==0 ? 0 : exp(float(s)/kSlice)*.5; }
static const uint kTileWords = 6;  // the nearest, the farthest, a bit for each slice that holds anything
uint3 AtlasOf(uint id) { return uint3(id%kAtlas,(id/kAtlas)%kAtlas,id/(kAtlas*kAtlas))*8; }
