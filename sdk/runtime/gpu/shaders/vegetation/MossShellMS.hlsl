// Moss close by, its cushions: thin layers of the ground itself, each a little higher, the pixel shader keeping of each
// only what the moss reaches (MossShellPS). An entry of the list is a patch or a surface's slot as VegetationCullCS
// keeps them (bit 30: the second five of a very near one's ten layers). A group: five layers of 5 x 5 squares
struct SV { float4 pos : SV_Position; float3 p : TEXCOORD0; float3 n : TEXCOORD1; nointerpolation float2 layer : TEXCOORD2;
    float2 cov : TEXCOORD3; nointerpolation float4 cell : TEXCOORD4; float3 col : TEXCOORD5; };
groupshared float3 gp[36], gn[36], gl[36];
groupshared float2 gcov[36];
static const float kShellHigh = .038;
[outputtopology("triangle")]
[numthreads(125,1,1)]
void msmain(uint tid : SV_GroupThreadID, uint gid : SV_GroupID, out vertices SV verts[180], out indices uint3 tris[250]) {
    uint n, at = ListOf(gid,1,n);
    uint e = n>0 ? lists[at] : 0;
    bool onsurf = (e>>31)!=0, second = ((e>>30)&1u)!=0;
    float4 cell = 0;
    if (tid<36u && n>0) {
        float2 g = float2(tid%6u,tid/6u)/5.0;
        float3 P, N;
        float2 cv;
        float3 cl;
        bool ok = true;
        if (onsurf) {
            uint sid = e&0x3FFFFu;
            uint4 a = surf[sid*2], b = surf[sid*2+1];
            N = OctUnpack(b.y>>16);
            float cs = SurfCell(1,(b.w>>24)&15u);
            float3 T = normalize(cross(N,abs(N.y)<.9 ? float3(0,1,0) : float3(1,0,0))), B = cross(N,T);
            P = asfloat(a.yzw)+(T*(g.x*2-1)+B*(g.y*2-1))*cs*1.42;
            cv = float2((b.y&63u)/63.0,((b.y>>6)&63u)/63.0);
            cl = float3(b.x&255u,(b.x>>8)&255u,(b.x>>16)&255u)*(2.0/255.0)/max(ClassAlbedo((b.y>>12)&15u),.27);
        } else {
            uint side = 2*(uint)rings.x, idx = e&0x7FFFu;
            float S = kindc[1].x*exp2(float((e>>15)&15u));
            float2 xz = (float2(int2(round(eye.xz/(2*S)))*2-(int)rings.x+int2(idx%side,idx/side))+g)*S;
            Ground q;
            ok = FieldFrom(xz,0,q);
            P = float3(xz.x,q.h,xz.y);
            N = q.n;
            cv = float2(q.cov.y*FieldShare(q.n.y),q.wet);
            cl = q.col/max(ClassAlbedo(q.cls),.27);
            // (under the grass it stands in the grass' shade)
            float2 can = CanopyAt(xz);
            cl *= lerp(1,.62*lerp(.55,1,can.x),saturate(q.cov.x*1.4)*kindc[0].w);
        }
        // onto the very surface the frame shows there, where that is the same ground
        float d;
        float2 px;
        if (SceneAt(P,d,px) && d>0 && d<1) {
            float3 q = Unproject(px,d);
            float off = dot(q-P,N);
            if (length(q-P)<.6 && abs(off)<.3) P += N*off;
        }
        gp[tid] = P;
        gn[tid] = N;
        gl[tid] = cl;
        gcov[tid] = ok ? cv : 0;
    }
    SetMeshOutputCounts(n*180,n*250);
    GroupMemoryBarrierWithGroupSync();
    if (n==0) return;
    if (onsurf) {
        uint sid = e&0x3FFFFu;
        float cs = SurfCell(1,(surf[sid*2+1].w>>24)&15u);
        cell = float4(floor(asfloat(surf[sid*2].yzw)/cs),cs);
    }
    [unroll] for (uint r=0; r<2; ++r) {
        uint v = tid+125*r;
        if (v<180u) {
            uint l = v/36u, k = v%36u;
            // a very near one's ten: five, then the five between them
            float up = (l+(second ? .5 : 1.))/5.0;
            SV o;
            o.p = gp[k];
            o.n = gn[k];
            o.layer = float2(up,second ? 1 : 0);
            o.cov = gcov[k];
            o.cell = cell;
            o.col = gl[k];
            float4 q = ToClip(gp[k]+gn[k]*(.002+up*kShellHigh*sqrt(kindc[1].y)));
            q.xy += jit.xy*q.w;
            q.z = q.w-q.z;
            o.pos = q;
            verts[v] = o;
        }
        uint l2 = v/50u, t = v%50u, sq = t>>1, o2 = l2*36u+(sq/5u)*6u+sq%5u;
        tris[v] = (t&1u)!=0 ? uint3(o2+7,o2+6,o2+1) : uint3(o2,o2+1,o2+6);
    }
}
