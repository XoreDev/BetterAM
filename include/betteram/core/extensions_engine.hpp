#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

struct ExtensionRule {
    // Match conditions (all specified non-empty conditions must match)
    std::string artist_contains;
    std::string title_contains;
    std::string album_contains;
    int start_hour{-1}; // 0..23, -1 = ignore time window
    int end_hour{-1};   // 0..23, wraps past midnight when start_hour > end_hour
    bool require_atmos{false};

    // Actions (each gated by the extension's declared permissions)
    std::string set_theme_id;
    std::string set_theme_scheme; // "dark" | "light" | ""
    std::string set_dsp_id;
    bool skip_track{false};
    std::string toast_message;
};

struct LocalExtension {
    std::string id;
    std::string name;
    std::string author;
    std::string version;
    std::string description;
    bool enabled{false};
    std::vector<std::string> permissions; // playback.read, playback.skip, audio.dsp, theme.write, ui.toast
    std::vector<ExtensionRule> rules;
    std::filesystem::path source_path;
};

struct ExtensionEvalContext {
    std::string title;
    std::string artist;
    std::string album;
    bool is_atmos{false};
    int local_hour{12}; // 0..23
};

struct ExtensionEvalOutcome {
    std::string matched_extension_id;
    std::string set_theme_id;
    std::string set_theme_scheme;
    std::string set_dsp_id;
    bool skip_track{false};
    std::string toast_message;
};

[[nodiscard]] std::filesystem::path default_user_extensions_dir();

// Computes a lightweight deterministic fingerprint of file names + sizes + mtimes in a directory
// so runtime hot-reload detects edited themes or extensions in <1s without needing a restart.
[[nodiscard]] std::uint64_t compute_directory_fingerprint(const std::filesystem::path& dir);

[[nodiscard]] bool extension_has_permission(const LocalExtension& ext, std::string_view perm);

[[nodiscard]] std::vector<LocalExtension> load_extensions_from_dir(const std::filesystem::path& dir);

bool save_extension_enabled(const std::filesystem::path& ext_file, bool enabled);

// Writes 3 clean ready-to-enable starter JSON extensions into dir (if they do not already exist).
int write_starter_extensions(const std::filesystem::path& dir);

// Evaluates all enabled extensions against current playback & clock context, enforcing declared permissions.
[[nodiscard]] std::vector<ExtensionEvalOutcome> evaluate_extensions(
    const std::vector<LocalExtension>& extensions,
    const ExtensionEvalContext& ctx);

} // namespace betteram::core
