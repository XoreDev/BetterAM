#pragma once

#include "betteram/core/crypto.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace betteram::core {

struct PackageVersion {
    std::uint32_t major{0};
    std::uint32_t minor{0};
    std::uint32_t build{0};
    std::uint32_t revision{0};

    constexpr auto operator<=>(const PackageVersion&) const noexcept = default;
    [[nodiscard]] std::string to_string() const;
};

[[nodiscard]] std::optional<PackageVersion> parse_package_version(std::string_view text) noexcept;

struct SupportedBuildRule {
    PackageVersion version{};
    std::unordered_map<std::string, std::vector<std::string>> required_exports;
};

struct CompatibilityManifest {
    std::uint32_t schema_version{1};
    std::uint64_t manifest_sequence{0};
    std::string min_betteram_version{"0.1.0"};
    std::string key_id;
    std::vector<SupportedBuildRule> supported_builds;
};

enum class GateStatus : std::uint8_t {
    Allowed = 0,
    MalformedManifest,
    UnknownKey,
    InvalidSignature,
    DowngradeRejected,
    UntestedVersion,
    MissingExports,
};

struct ManifestVerification {
    GateStatus status{GateStatus::MalformedManifest};
    std::optional<CompatibilityManifest> manifest;
    std::string detail;

    [[nodiscard]] bool ok() const noexcept { return status == GateStatus::Allowed && manifest.has_value(); }
};

struct ObservedHost {
    PackageVersion apple_music_version{};
    // Lowercase DLL filename -> set of observed exported symbol names.
    std::unordered_map<std::string, std::unordered_set<std::string>> exports_by_dll;
};

struct HostGateDecision {
    GateStatus status{GateStatus::UntestedVersion};
    std::string detail;
    std::vector<std::string> missing_exports;

    [[nodiscard]] bool allowed() const noexcept { return status == GateStatus::Allowed; }
};

// Verify Ed25519 signature and monotonic sequence number on a JSON compatibility manifest.
[[nodiscard]] ManifestVerification verify_compatibility_manifest(
    std::string_view manifest_json,
    const PinnedTrustStore& trust_store,
    std::uint64_t min_accepted_sequence = 0);

// Create a signed canonical compatibility manifest JSON string (used by CLI signing & tests).
[[nodiscard]] std::string sign_compatibility_manifest(
    const CompatibilityManifest& manifest,
    const Ed25519Seed& signing_seed);

// Evaluate an observed Apple Music installation against a verified manifest.
[[nodiscard]] HostGateDecision evaluate_host_compatibility(
    const CompatibilityManifest& manifest,
    const ObservedHost& host);

} // namespace betteram::core
