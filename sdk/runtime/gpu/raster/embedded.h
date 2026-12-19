#pragma once
#include <d3dcompiler.h>
#include <cstring>
namespace gpu {
template <size_t N> ID3DBlob* RasterBlob(const unsigned char (&bytes)[N]) {
    ID3DBlob* result=nullptr;
    if (FAILED(D3DCreateBlob(N,&result))) return nullptr;
    std::memcpy(result->GetBufferPointer(),bytes,N);
    return result;
}
}
