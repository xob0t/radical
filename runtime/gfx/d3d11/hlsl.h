// Compile an engine-owned shader on demand. The player still runs asset shaders from their DXBC.
#pragma once

#include "gfx/device.h"

#ifdef _WIN32
#include <windows.h>
#include <d3dcompiler.h>
#include <cstring>
#include "core/log.h"
#endif

namespace radical::gfx {

inline std::unique_ptr<Program> compile_hlsl(Device* dev, Stage stage, const char* source) {
#ifdef _WIN32
    static HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
    static auto compile = dll ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(dll, "D3DCompile")))
                              : nullptr;
    if (!compile) return {};
    ID3DBlob *code = nullptr, *errors = nullptr;
    const char* profile = stage == Stage::Vertex ? "vs_4_0" : "ps_4_0";
    HRESULT hr = compile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", profile, 0, 0, &code, &errors);
    if (errors) {
        if (FAILED(hr)) RWARN("d3d11", "%s: %s", profile, static_cast<const char*>(errors->GetBufferPointer()));
        errors->Release();
    }
    if (!code) return {};
    auto result = dev->create_program(stage, code->GetBufferPointer(), code->GetBufferSize());
    code->Release();
    return result;
#else
    (void)dev;
    (void)stage;
    (void)source;
    return {};
#endif
}

}  // namespace radical::gfx
