#pragma once
#include "gpu/pso_cache.h"
#include "depth.inc"
namespace gpu {
struct LightingDepth {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12Resource> map;
    ID3D12Resource* source = nullptr;
    uint64_t frame = ~0ull;

    bool Init(ID3D12Device* dev) {
        if (pipeline) return true;
        D3D12_DESCRIPTOR_RANGE ranges[] = {
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,5,0,0,1}};
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {2,ranges};
        D3D12_ROOT_SIGNATURE_DESC desc{1,&param};
        Microsoft::WRL::ComPtr<ID3DBlob> bytes;
        if (FAILED(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&bytes,nullptr)) ||
            FAILED(dev->CreateRootSignature(0,bytes->GetBufferPointer(),bytes->GetBufferSize(),IID_PPV_ARGS(&root)))) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = root.Get();
        pso.CS = {depth_build,sizeof(depth_build)};
        if (SUCCEEDED(CreateComputeCached(dev, pso, &pipeline))) return true;
        root.Reset();
        return false;
    }
};
}
