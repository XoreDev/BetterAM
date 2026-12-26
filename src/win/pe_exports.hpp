#pragma once

#include <filesystem>
#include <string>
#include <unordered_set>

namespace betteram::win {

// Read-only PE32 / PE32+ export table reader. Never loads or executes the target DLL.
[[nodiscard]] bool read_pe_exports(
    const std::filesystem::path& dll_path,
    std::unordered_set<std::string>& exports_out,
    std::string* error_out = nullptr);

} // namespace betteram::win
