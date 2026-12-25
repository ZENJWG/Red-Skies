// Red Skies' NVIDIA Flow export (gpu/flow_fluid.cpp): the constants FlowExportCS.hlsl shares with C++
#include "NvFlowShaderTypes.h"

// one fluid box, sampled into n cells a side
struct FlowExportCS_Box
{
    NvFlowFloat3 lo;          // the box's low corner (world units)
    float cell;               // a cell's size (world units)
    NvFlowFloat3 worldToVidx; // world units to Flow's virtual cells of the box's layer
    int layerAndLevel;        // the layer's packed layer and level, -1 when Flow has not made it yet
};

struct FlowExportCS_Params
{
    NvFlowUint n;             // cells a side, every box
    NvFlowUint boxCount;
    NvFlowUint pad1;
    NvFlowUint pad2;
    NvFlowSparseLevelParams table;  // the density level's sparse table
};
