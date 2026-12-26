#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

struct ShaderValidationReport {
    bool allowed{false};
    std::size_t line_count{0};
    std::vector<std::string> errors;
};

// Static sandbox validator for community/first-party HLSL shaders before D3DCompile:
// forbids unbounded while/for loops, RW buffers/UAV writes, oversized source, and unsafe constructs.
[[nodiscard]] ShaderValidationReport validate_hlsl_sandbox(std::string_view hlsl_source);

} // namespace betteram::core
