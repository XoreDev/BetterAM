#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::win {

struct ShaderCompileOutput {
    bool ok{false};
    std::vector<std::uint8_t> bytecode;
    std::string diagnostics;
};

// Validates HLSL against BetterAM's sandbox rules, then compiles to ps_5_0 DXBC bytecode via D3DCompile.
[[nodiscard]] ShaderCompileOutput compile_sandboxed_pixel_shader(
    std::string_view hlsl_source,
    std::string_view debug_name = "betteram_shader.hlsl");

} // namespace betteram::win
