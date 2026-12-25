// Red Skies' NVIDIA Flow export (gpu/flow_fluid.cpp): each fluid box's cells, read from Flow's sparse density
// (temperature, fuel, burn, smoke) by point reads (trilinear by hand, so no sample crosses into another block of the
// atlas), softened a little (below), packed as half2 (smoke low, temperature high) into cellsOut: n*n*n a box, box after box, x fastest.
#include "NvFlowShader.hlsli"

#include "FlowExportParams.h"

ConstantBuffer<FlowExportCS_Params> paramsIn;
StructuredBuffer<FlowExportCS_Box> boxesIn;

StructuredBuffer<uint> tableIn;
Texture3D<float4> densityIn;

RWStructuredBuffer<uint> cellsOut;

[numthreads(128, 1, 1)]
void main(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    uint n = paramsIn.n;
    uint per = n * n * n;
    uint idx = dispatchThreadID.x;
    if (idx >= per * paramsIn.boxCount)
    {
        return;
    }
    uint boxIdx = idx / per;
    uint c = idx - boxIdx * per;
    FlowExportCS_Box box = boxesIn[boxIdx];
    if (box.layerAndLevel < 0)
    {
        cellsOut[idx] = 0u;
        return;
    }
    uint3 cc = uint3(c % n, (c / n) % n, c / (n * n));
    float3 world = box.lo + (float3(cc) + 0.5f) * box.cell;
    // Flow's cell v is centred at (v + 0.5) * vidxToWorld. Its fronts are about a cell sharp (its advection keeps
    // them), which the box's march steps, a little longer than a cell, drew as terraces: so eight trilinear samples
    // half a cell apart, averaged, spread a front over about two cells (a tent of three cells a side)
    float3 vc = world * box.worldToVidx - 0.5f;
    NvFlowGlobalAccessor accessor;
    NvFlowGlobalAccessorInit(accessor);
    float4 sum = float4(0.f, 0.f, 0.f, 0.f);
    for (uint j = 0u; j < 8u; j++)
    {
        float3 vf = vc + (float3(j & 1u, (j >> 1u) & 1u, (j >> 2u) & 1u) - 0.5f) * 0.5f;
        int3 v0 = NvFlowFloor_i(vf);
        float3 f = vf - float3(v0);
        for (uint k = 0u; k < 8u; k++)
        {
            int3 o = int3(k & 1u, (k >> 1u) & 1u, (k >> 2u) & 1u);
            float3 w3 = lerp(1.f - f, f, float3(o));
            float w = w3.x * w3.y * w3.z * 0.125f;
            sum += w * NvFlowGlobalAccessorRead4f(densityIn, tableIn, paramsIn.table, int4(v0 + o, box.layerAndLevel), accessor);
        }
    }
    cellsOut[idx] = f32tof16(max(sum.w, 0.f)) | (f32tof16(max(sum.x, 0.f)) << 16u);
}
