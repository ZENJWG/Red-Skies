#pragma once
// Pipelines kept from earlier runs: the renderer's own passes (sky, water, shadows, reflections, post effects) are
// made again in every process (each level is one), each costing milliseconds of driver compiling on the frame that
// first needs it. Made through here, a pass's pipeline comes from the saved pipeline library (shadercache/
// pipelines.bin, D3D12Backend's PsoLibrary) when an earlier run made it, and is added to it when not.
#include <d3d12.h>

namespace gpu {

// as ID3D12Device::CreateGraphicsPipelineState, through the saved library when there is one
HRESULT CreatePipelineCached(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, ID3D12PipelineState** out);
// as ID3D12Device::CreateComputePipelineState, the same way
HRESULT CreateComputeCached(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d, ID3D12PipelineState** out);

}  // namespace gpu
