#include "shader_compiler.h"

#include "log.h"

#include "embedded_shaders.h"

#include <d3dcompiler.h>

namespace afsr {

namespace {

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
                                        LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

const EmbeddedFile* FindEmbedded(const char* name)
{
    for (const EmbeddedFile& file : kEmbeddedFiles)
    {
        if (_stricmp(file.name, name) == 0)
            return &file;
    }
    return nullptr;
}

// Resolves #include "ffx_a.h" / "ffx_fsr1.h" from the copies embedded in the DLL.
class EmbeddedInclude final : public ID3DInclude
{
public:
    HRESULT STDMETHODCALLTYPE Open(D3D_INCLUDE_TYPE, LPCSTR fileName, LPCVOID, LPCVOID* data, UINT* bytes) override
    {
        const EmbeddedFile* file = FindEmbedded(fileName);
        if (!file)
            return E_FAIL;
        *data = file->data;
        *bytes = static_cast<UINT>(file->size);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Close(LPCVOID) override { return S_OK; }
};

PFN_D3DCompile LoadCompiler()
{
    static PFN_D3DCompile compile = [] {
        HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll");
        return GetProc<PFN_D3DCompile>(module, "D3DCompile");
    }();
    return compile;
}

} // namespace

bool HaveShaderCompiler()
{
    return LoadCompiler() != nullptr;
}

ID3DBlob* CompileFsrShader(const char* entry, const char* target, const char* passDefine)
{
    PFN_D3DCompile compile = LoadCompiler();
    if (!compile)
        return nullptr;

    const EmbeddedFile* source = FindEmbedded("fsr.hlsl");
    D3D_SHADER_MACRO defines[] = {{passDefine, "1"}, {nullptr, nullptr}};
    EmbeddedInclude includes;
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;

    HRESULT hr = compile(source->data, source->size, "fsr.hlsl", passDefine ? defines : nullptr, &includes,
                         entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr))
    {
        Log("Shader %s failed to compile (0x%08lX): %s", entry, static_cast<unsigned long>(hr),
            errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no compiler output");
        SafeRelease(code);
    }
    SafeRelease(errors);
    return code;
}

} // namespace afsr
