#include "betteram/core/shader_guard.hpp"

#include <algorithm>
#include <cctype>

namespace betteram::core {

namespace {

std::string strip_hlsl_comments(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    std::size_t i = 0;
    while (i < src.size()) {
        if (i + 1 < src.size() && src[i] == '/' && src[i + 1] == '/') {
            i += 2;
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        if (i + 1 < src.size() && src[i] == '/' && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            if (i + 1 < src.size()) i += 2;
            out.push_back(' ');
            continue;
        }
        out.push_back(src[i++]);
    }
    return out;
}

bool contains_token(std::string_view haystack, std::string_view needle) {
    std::size_t pos = haystack.find(needle);
    while (pos != std::string_view::npos) {
        const bool left_ok = (pos == 0) || !(std::isalnum(static_cast<unsigned char>(haystack[pos - 1])) || haystack[pos - 1] == '_');
        const std::size_t end = pos + needle.size();
        const bool right_ok = (end == haystack.size()) || !(std::isalnum(static_cast<unsigned char>(haystack[end])) || haystack[end] == '_');
        if (left_ok && right_ok) return true;
        pos = haystack.find(needle, pos + 1);
    }
    return false;
}

} // namespace

ShaderValidationReport validate_hlsl_sandbox(std::string_view hlsl_source) {
    ShaderValidationReport r{};
    if (hlsl_source.empty()) {
        r.errors.push_back("HLSL source is empty");
        return r;
    }
    if (hlsl_source.size() > 64u * 1024u) {
        r.errors.push_back("HLSL source exceeds 64 KiB sandbox limit");
    }

    r.line_count = static_cast<std::size_t>(std::count(hlsl_source.begin(), hlsl_source.end(), '\n')) + 1;
    if (r.line_count > 600) {
        r.errors.push_back("HLSL source exceeds 600-line complexity cap");
    }

    const std::string code = strip_hlsl_comments(hlsl_source);

    if (!contains_token(code, "main")) {
        r.errors.push_back("HLSL pixel shader must declare a 'main' entry point");
    }

    // Disallow unbounded loops, UAV/compute side effects, and preprocessor file includes.
    const char* forbidden[] = {
        "while",
        "goto",
        "RWTexture2D",
        "RWStructuredBuffer",
        "RWByteAddressBuffer",
        "InterlockedAdd",
        "AllMemoryBarrier",
        "GroupMemoryBarrier",
    };
    for (const char* kw : forbidden) {
        if (contains_token(code, kw)) {
            r.errors.push_back(std::string("Forbidden HLSL sandbox construct: ") + kw);
        }
    }

    if (code.find("#include") != std::string::npos) {
        r.errors.push_back("Preprocessor #include is disallowed in sandboxed shaders");
    }

    // Require explicit [unroll] on any for-loop so GPU frame time remains strictly bounded.
    if (contains_token(code, "for") && code.find("[unroll") == std::string::npos) {
        r.errors.push_back("HLSL 'for' loops require an explicit [unroll(N)] bound");
    }

    r.allowed = r.errors.empty();
    return r;
}

} // namespace betteram::core
