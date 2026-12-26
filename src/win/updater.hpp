#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace betteram::win {

constexpr std::string_view kBetterAmCurrentVersion = "1.0.0";
constexpr std::string_view kDefaultUpdateRepo = "XoreDev/BetterAM";

struct SemVer {
    std::uint32_t major{0};
    std::uint32_t minor{0};
    std::uint32_t patch{0};

    bool operator==(const SemVer&) const noexcept = default;
};

struct UpdateCheckResult {
    bool ok{false};
    bool update_available{false};
    std::string current_version{std::string(kBetterAmCurrentVersion)};
    std::string latest_version;
    std::string tag_name;
    std::string release_url;
    std::string release_notes;
    std::string asset_name;
    std::string asset_download_url;
    std::string checksums_download_url;
    std::string expected_sha256;
    std::string status_message;
};

struct UpdateInstallResult {
    bool ok{false};
    bool sha256_verified{false};
    std::filesystem::path downloaded_zip;
    std::filesystem::path staged_dir;
    std::string message;
};

// Pure helpers (covered by offline unit tests).
[[nodiscard]] std::optional<SemVer> parse_semver(std::string_view text);
[[nodiscard]] bool is_newer_semver(std::string_view candidate, std::string_view current);
[[nodiscard]] bool is_valid_github_repo_slug(std::string_view slug);
[[nodiscard]] std::optional<std::string> find_sha256_in_sums_text(
    std::string_view sums_text,
    std::string_view asset_filename);

// Parses a GitHub Releases `/releases/latest` JSON payload into an UpdateCheckResult.
[[nodiscard]] UpdateCheckResult parse_github_release_json(
    std::string_view json_body,
    std::string_view current_version = kBetterAmCurrentVersion);

// Live HTTPS check against https://api.github.com/repos/<repo>/releases/latest.
// Safe to call on a background thread; never throws and uses strict timeouts.
[[nodiscard]] UpdateCheckResult check_github_latest_release(
    std::string_view repo_slug = kDefaultUpdateRepo,
    std::string_view current_version = kBetterAmCurrentVersion,
    std::uint32_t timeout_ms = 8000u);

// Downloads the release zip to <data_root>/updates/, verifies SHA-256 against SHA256SUMS.txt
// when present, extracts it, and launches staged betteram-setup.exe --install.
[[nodiscard]] UpdateInstallResult download_and_install_update(
    const UpdateCheckResult& release,
    const std::filesystem::path& data_root,
    std::uint32_t timeout_ms = 30000u);

} // namespace betteram::win
