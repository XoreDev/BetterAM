#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

inline constexpr std::array<double, 10> kAutoEqIsoBandsHz = {
    31.0, 62.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0
};

struct ImportedEqProfile {
    std::string id;
    std::string name;
    std::string source_path;
    float preamp_db{0.0f};
    std::array<float, 10> band_gains_db{};
    int filter_count{0};
    std::string format_label;
    bool ok{false};
    std::string error;
};

// Returns the default user AutoEq / EqualizerAPO presets directory (%USERPROFILE%\.betteram\eq_presets).
[[nodiscard]] std::filesystem::path default_eq_presets_dir();

// Parses AutoEq / squig.link / EqualizerAPO ParametricEQ ("Preamp:" + "Filter N: ON PK/LSC/HSC/LS/HS ...")
// or GraphicEQ ("GraphicEQ: f1 g1; f2 g2; ...") text onto BetterAM's 10 ISO octave bands
// [31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 Hz].
[[nodiscard]] ImportedEqProfile parse_autoeq_text(
    std::string_view text,
    std::string_view profile_name = "Custom AutoEq");

// Loads and parses a single AutoEq / EqualizerAPO .txt profile from disk.
[[nodiscard]] ImportedEqProfile load_autoeq_file(const std::filesystem::path& path);

// Scans a directory for .txt AutoEq / EqualizerAPO profiles and returns all valid imported profiles.
[[nodiscard]] std::vector<ImportedEqProfile> load_user_eq_profiles_from_dir(
    const std::filesystem::path& dir);

// Writes a ready-to-edit starter AutoEq ParametricEQ template into dir (creating dir if needed).
bool write_starter_autoeq_template(
    const std::filesystem::path& dir,
    std::filesystem::path* created_path = nullptr);

} // namespace betteram::core
