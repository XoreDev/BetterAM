#include "betteram/core/compat.hpp"
#include "test_framework.hpp"

using namespace betteram::core;

namespace {

Ed25519Seed test_seed() {
    Ed25519Seed seed{};
    for (std::size_t i = 0; i < seed.size(); ++i) {
        seed[i] = static_cast<std::uint8_t>(0x30 + i);
    }
    return seed;
}

CompatibilityManifest sample_manifest(std::uint64_t seq) {
    CompatibilityManifest m{};
    m.schema_version = 1;
    m.manifest_sequence = seq;
    m.min_betteram_version = "0.1.0";
    m.key_id = "betteram-root-v1";

    SupportedBuildRule rule{};
    rule.version = *parse_package_version("1.1792.39942.0");
    rule.required_exports["amp.utils.dll"] = {"SharedUtils_GetAppProperty"};
    rule.required_exports["avfoundationcf.dll"] = {"AVCFPlayerCreate"};
    m.supported_builds.push_back(std::move(rule));
    return m;
}

} // namespace

BETTERAM_TEST(signed_manifest_verifies_and_allows_matching_host) {
    const Ed25519Seed seed = test_seed();
    PinnedTrustStore store;
    store.add_key("betteram-root-v1", ed25519_public_key_from_seed(seed));

    const std::string signed_json = sign_compatibility_manifest(sample_manifest(10), seed);
    const ManifestVerification ver = verify_compatibility_manifest(signed_json, store, 10);
    BETTERAM_CHECK(ver.ok());

    ObservedHost host{};
    host.apple_music_version = *parse_package_version("1.1792.39942.0");
    host.exports_by_dll["amp.utils.dll"] = {"SharedUtils_GetAppProperty", "OtherExport"};
    host.exports_by_dll["avfoundationcf.dll"] = {"AVCFPlayerCreate"};

    const HostGateDecision dec = evaluate_host_compatibility(*ver.manifest, host);
    BETTERAM_CHECK(dec.allowed());
    BETTERAM_CHECK(dec.missing_exports.empty());
}

BETTERAM_TEST(tampered_manifest_and_downgrade_are_rejected) {
    const Ed25519Seed seed = test_seed();
    PinnedTrustStore store;
    store.add_key("betteram-root-v1", ed25519_public_key_from_seed(seed));

    std::string signed_json = sign_compatibility_manifest(sample_manifest(5), seed);

    // Anti-downgrade: minimum accepted sequence is 6, manifest has 5.
    const ManifestVerification downgrade = verify_compatibility_manifest(signed_json, store, 6);
    BETTERAM_CHECK(!downgrade.ok());
    BETTERAM_CHECK_EQ(downgrade.status, GateStatus::DowngradeRejected);

    // Tamper payload version string -> signature must fail.
    const auto pos = signed_json.find("1.1792.39942.0");
    BETTERAM_CHECK(pos != std::string::npos);
    signed_json.replace(pos, 14, "1.1792.39943.0");

    const ManifestVerification tampered = verify_compatibility_manifest(signed_json, store, 0);
    BETTERAM_CHECK(!tampered.ok());
    BETTERAM_CHECK_EQ(tampered.status, GateStatus::InvalidSignature);
}

BETTERAM_TEST(untested_version_and_missing_exports_fail_open) {
    const Ed25519Seed seed = test_seed();
    PinnedTrustStore store;
    store.add_key("betteram-root-v1", ed25519_public_key_from_seed(seed));

    const std::string signed_json = sign_compatibility_manifest(sample_manifest(1), seed);
    const ManifestVerification ver = verify_compatibility_manifest(signed_json, store, 0);
    BETTERAM_CHECK(ver.ok());

    ObservedHost newer_am{};
    newer_am.apple_music_version = *parse_package_version("1.1800.10000.0");
    const HostGateDecision untested = evaluate_host_compatibility(*ver.manifest, newer_am);
    BETTERAM_CHECK(!untested.allowed());
    BETTERAM_CHECK_EQ(untested.status, GateStatus::UntestedVersion);

    ObservedHost missing_sym{};
    missing_sym.apple_music_version = *parse_package_version("1.1792.39942.0");
    missing_sym.exports_by_dll["amp.utils.dll"] = {"SharedUtils_GetAppProperty"};
    // avfoundationcf.dll export omitted
    const HostGateDecision missing = evaluate_host_compatibility(*ver.manifest, missing_sym);
    BETTERAM_CHECK(!missing.allowed());
    BETTERAM_CHECK_EQ(missing.status, GateStatus::MissingExports);
    BETTERAM_CHECK_EQ(missing.missing_exports.size(), 1U);
    BETTERAM_CHECK_EQ(missing.missing_exports[0], std::string("avfoundationcf.dll!AVCFPlayerCreate"));
}

int main() {
    return betteram::test::run_all("betteram_test_compat");
}
