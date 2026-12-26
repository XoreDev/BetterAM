#include "dcomp_surface.hpp"

#include "betteram/core/shader_guard.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3dcompiler.h>

#include <cstring>

namespace betteram::win {

ShaderCompileOutput compile_sandboxed_pixel_shader(
    std::string_view hlsl_source,
    std::string_view debug_name) {
    ShaderCompileOutput out{};

    const auto guard = betteram::core::validate_hlsl_sandbox(hlsl_source);
    if (!guard.allowed) {
        for (const auto& e : guard.errors) {
            if (!out.diagnostics.empty()) out.diagnostics += "; ";
            out.diagnostics += e;
        }
        return out;
    }

    ID3DBlob* code_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    const std::string name_z(debug_name);

    const HRESULT hr = D3DCompile(
        hlsl_source.data(),
        hlsl_source.size(),
        name_z.c_str(),
        nullptr,
        nullptr, // No D3D_COMPILE_STANDARD_FILE_INCLUDE: sandbox forbids #include
        "main",
        "ps_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
        0,
        &code_blob,
        &err_blob);

    if (err_blob) {
        out.diagnostics.assign(
            static_cast<const char*>(err_blob->GetBufferPointer()),
            err_blob->GetBufferSize());
        err_blob->Release();
    }

    if (FAILED(hr) || !code_blob) {
        if (code_blob) code_blob->Release();
        if (out.diagnostics.empty()) out.diagnostics = "D3DCompile failed";
        return out;
    }

    out.bytecode.resize(code_blob->GetBufferSize());
    std::memcpy(out.bytecode.data(), code_blob->GetBufferPointer(), out.bytecode.size());
    code_blob->Release();
    out.ok = true;
    return out;
}

} // namespace betteram::win
