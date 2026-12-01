#pragma once

#include "common.h"

#include <d3dcommon.h>

namespace afsr {

// Compiles an entry point of the embedded fsr.hlsl (with AMD's embedded FSR headers) using the
// system d3dcompiler_47.dll. passDefine (e.g. "FSR_PASS_EASU") may be null. Logs and returns null
// on failure. The DXBC works for both D3D11 and D3D12.
ID3DBlob* CompileFsrShader(const char* entry, const char* target, const char* passDefine);

// False (and logged by the caller) when d3dcompiler_47.dll can't be loaded.
bool HaveShaderCompiler();

} // namespace afsr
