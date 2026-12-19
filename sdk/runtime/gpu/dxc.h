#pragma once
// Microsoft's DirectX Shader Compiler (dxcompiler.dll, with dxil.dll to sign), loaded at run time: HLSL to DXIL for
// Shader Model 6. The DLLs sit beside the exe (the release copies them from the Windows SDK); without them, or on a
// device below Shader Model 6.0, the renderer keeps d3dcompiler_47 (FXC, Shader Model 5.0).
#include <d3dcommon.h>

#include <string>

namespace gpu::dxc {

// loads both DLLs once; false when either is missing or unusable
bool Available();
// "1.9.2602.17", empty when not loaded
const std::string& Version();
// profile like "ps_6_0"; the HLSL is the renderer's, written for FXC, so it is read as HLSL 2018 (vector && || ?:).
// Returns signed DXIL in a blob D3D12 takes, or null with err set
ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile, std::string& err, bool worker = false);
// the bytecode is DXIL (DXC) rather than DXBC (FXC): one pipeline must not mix them
bool IsDxil(const void* code, size_t size);

}  // namespace gpu::dxc
