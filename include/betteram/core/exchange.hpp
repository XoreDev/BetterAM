#pragma once

#include "betteram/core/crypto.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace betteram::core {

enum class PackageKind : std::uint8_t {
    Theme = 0,
    Extension,
    App,
    Tweak,
    DspPreset,
    MixProfile,
    Shader,
    LyricsPack,
    Rig, // 1-click complete setup bundle
};

[[nodiscard]] std::optional<PackageKind> parse_package_kind(std::string_view s) noexcept;
[[nodiscard]] std::string_view package_kind_name(PackageKind k) noexcept;

struct ExchangeEntry {
    std::string id;
    std::string name;
    PackageKind kind{PackageKind::Theme};
    std::string version;
    std::string author;
    std::string description;
    std::string archive_url;
    std::string sha256_hex;
    std::vector<std::string> permissions;
    std::vector<std::string> touched_zones;
    std::vector<std::string> claimed_shortcuts;
    std::vector<std::string> tags;
    bool wcag_verified{false};
    bool zero_idle_gpu_verified{false};
};

struct ExchangeCatalog {
    std::uint32_t schema_version{1};
    std::uint64_t catalog_sequence{0};
    std::string key_id;
    std::vector<ExchangeEntry> entries;
};

struct CatalogVerifyResult {
    bool ok{false};
    std::optional<ExchangeCatalog> catalog;
    std::string error;
};

[[nodiscard]] std::string sign_exchange_catalog(
    const ExchangeCatalog& catalog,
    const Ed25519Seed& signing_seed);

[[nodiscard]] CatalogVerifyResult verify_exchange_catalog(
    std::string_view catalog_json,
    const PinnedTrustStore& trust_store,
    std::uint64_t min_sequence = 0);

// Returns permissions added in `next_permissions` that were not in `existing_permissions`.
[[nodiscard]] std::vector<std::string> diff_added_permissions(
    const std::vector<std::string>& existing_permissions,
    const std::vector<std::string>& next_permissions);

struct PackageConflict {
    std::string package_a;
    std::string package_b;
    std::string resource_kind; // "zone" or "shortcut"
    std::string resource_id;
};

[[nodiscard]] std::vector<PackageConflict> detect_package_conflicts(
    const std::vector<ExchangeEntry>& active_packages);

// Transient 30-second Live Rehearsal + Split-Curtain Comparator (zero permanent disk writes).
struct ActiveSetupSnapshot {
    std::string theme_id;
    std::string dsp_profile_id;
    std::vector<std::string> enabled_tweak_ids;
    std::unordered_map<std::string, std::string> token_overrides;
};

class RehearsalSession {
public:
    void start(
        const ActiveSetupSnapshot& baseline,
        const ActiveSetupSnapshot& candidate,
        double now_sec,
        double ttl_sec = 30.0);

    void set_split_curtain(double ratio) noexcept; // [0.0, 1.0]
    [[nodiscard]] double split_curtain() const noexcept { return split_ratio_; }
    [[nodiscard]] bool is_active() const noexcept { return active_; }
    [[nodiscard]] double remaining_seconds(double now_sec) const noexcept;

    // Returns current effective setup (automatically reverts to baseline if TTL expired).
    [[nodiscard]] ActiveSetupSnapshot effective_setup(double now_sec);

    // Explicitly revert to baseline or commit candidate.
    [[nodiscard]] ActiveSetupSnapshot revert();
    [[nodiscard]] ActiveSetupSnapshot commit();

private:
    bool active_{false};
    ActiveSetupSnapshot baseline_{};
    ActiveSetupSnapshot candidate_{};
    double expires_at_sec_{0.0};
    double split_ratio_{0.5};
};

// Shareable .betteram-rig recipe export/import with deterministic secret/path scrubbing.
struct RigImportDiff {
    bool valid{false};
    std::string error;
    ActiveSetupSnapshot proposed{};
    std::vector<std::string> changes_summary;
};

[[nodiscard]] std::string export_betteram_rig_json(
    const ActiveSetupSnapshot& setup,
    const std::unordered_map<std::string, std::string>& raw_extra_settings = {});

[[nodiscard]] RigImportDiff preview_betteram_rig_import(
    std::string_view rig_json,
    const ActiveSetupSnapshot& current_setup);

} // namespace betteram::core
