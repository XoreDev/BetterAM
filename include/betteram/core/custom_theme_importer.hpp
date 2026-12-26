#pragma once

#include "betteram/core/flagship_themes.hpp"
#include "betteram/core/oklch.hpp"
#include "betteram/core/tokens.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

enum class ThemeSourceFormat : std::uint8_t {
    SpicetifyIni = 0,
    BetterAMJson = 1,
    CssVariables = 2,
};

// Native compiled theme result produced by importing a Spicetify color.ini section,
// a custom BetterAM .json palette, or a CSS :root { --betteram-*: ... } stylesheet.
struct ImportedThemeResult {
    ThemeSpec spec{};
    ThemeCatalogMeta meta{};
    ColorScheme default_scheme{ColorScheme::Dark};
    ThemeSourceFormat format{ThemeSourceFormat::BetterAMJson};
    std::filesystem::path source_path{};
    std::shared_ptr<const CompiledThemeSnapshot> compiled_dark{};
    std::shared_ptr<const CompiledThemeSnapshot> compiled_light{};
    std::vector<std::string> warnings{};
    std::vector<std::string> errors{};

    [[nodiscard]] bool ok() const noexcept {
        return errors.empty() &&
               !spec.id.empty() &&
               (compiled_dark != nullptr || compiled_light != nullptr);
    }

    [[nodiscard]] const CompiledThemeSnapshot* default_snapshot() const noexcept {
        if (default_scheme == ColorScheme::Light && compiled_light != nullptr) {
            return compiled_light.get();
        }
        if (compiled_dark != nullptr) {
            return compiled_dark.get();
        }
        return compiled_light.get();
    }
};

struct ThemeFileImportOutcome {
    bool ok{false};
    std::filesystem::path installed_path{};
    std::vector<ImportedThemeResult> themes{};
    std::string error{};
};

struct StarterTemplateOutcome {
    bool ok{false};
    std::filesystem::path created_path{};
    ImportedThemeResult preview{};
    std::string error{};
};

// Returns the default user custom themes directory (%USERPROFILE%\.betteram\themes).
[[nodiscard]] std::filesystem::path default_user_themes_dir();

// Parses a Spicetify color.ini file (one ImportedThemeResult per [Section]).
// Maps main, sidebar, player, card, shadow, selected-row, button, button-active,
// text, subtext, accent, and notification colors into BetterAM's OKLCH token schema
// with automatic WCAG AA contrast enforcement.
[[nodiscard]] std::vector<ImportedThemeResult> parse_spicetify_color_ini(
    std::string_view ini_text,
    std::string_view source_name = "color.ini");

// Parses a human-readable BetterAM custom palette .json theme file
// (supports id, name, description, mode, accent, canvas, surface, elevated, text, subtext, border,
// plus optional nested "dark" and "light" palette objects).
[[nodiscard]] ImportedThemeResult parse_custom_theme_json(
    std::string_view json_text,
    std::string_view source_name = "theme.json");

// Parses a CSS custom property file containing :root { --betteram-*: #hex; } variables.
[[nodiscard]] ImportedThemeResult parse_custom_theme_css(
    std::string_view css_text,
    std::string_view source_name = "theme.css");

// Loads and compiles a single .ini, .json, or .css theme file from disk.
[[nodiscard]] std::vector<ImportedThemeResult> load_theme_file(
    const std::filesystem::path& file_path);

// Scans a directory (e.g. %USERPROFILE%\.betteram\themes) for .ini, .json, and .css theme files,
// compiling every discovered theme into WCAG-verified BetterAM ThemeSpec + snapshots.
[[nodiscard]] std::vector<ImportedThemeResult> load_user_themes_from_dir(
    const std::filesystem::path& dir);

// Validates a theme file, copies it into dest_dir (creating dest_dir if needed),
// and returns the compiled imported theme(s).
[[nodiscard]] ThemeFileImportOutcome import_theme_file(
    const std::filesystem::path& src_path,
    const std::filesystem::path& dest_dir);

// Writes a ready-to-edit starter custom theme template into dest_dir (one-click authoring).
[[nodiscard]] StarterTemplateOutcome write_starter_template(
    const std::filesystem::path& dest_dir);

// Saves a custom visual theme authored inside BetterAM Theme Studio as a shareable .json file.
[[nodiscard]] StarterTemplateOutcome save_custom_theme_json(
    const std::filesystem::path& dest_dir,
    std::string_view name,
    std::string_view description,
    ColorScheme mode,
    Rgba8 canvas,
    Rgba8 surface,
    Rgba8 elevated,
    Rgba8 accent);

} // namespace betteram::core
