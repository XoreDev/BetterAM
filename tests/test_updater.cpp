#include "test_framework.hpp"
#include "win/updater.hpp"

using namespace betteram::win;

BETTERAM_TEST(updater_semver_parsing_and_comparison) {
    const auto v1 = parse_semver("v1.0.0");
    BETTERAM_CHECK(v1.has_value());
    BETTERAM_CHECK_EQ(v1->major, 1u);
    BETTERAM_CHECK_EQ(v1->minor, 0u);
    BETTERAM_CHECK_EQ(v1->patch, 0u);

    const auto v2 = parse_semver("1.2.3-beta.1");
    BETTERAM_CHECK(v2.has_value());
    BETTERAM_CHECK_EQ(v2->major, 1u);
    BETTERAM_CHECK_EQ(v2->minor, 2u);
    BETTERAM_CHECK_EQ(v2->patch, 3u);

    BETTERAM_CHECK(!parse_semver("").has_value());
    BETTERAM_CHECK(!parse_semver("not-a-version").has_value());

    BETTERAM_CHECK(is_newer_semver("v1.0.1", "1.0.0"));
    BETTERAM_CHECK(is_newer_semver("1.1.0", "1.0.9"));
    BETTERAM_CHECK(is_newer_semver("2.0.0", "1.9.9"));
    BETTERAM_CHECK(!is_newer_semver("1.0.0", "1.0.0"));
    BETTERAM_CHECK(!is_newer_semver("0.9.9", "1.0.0"));
}

BETTERAM_TEST(updater_repo_slug_and_sha256sums_parsing) {
    BETTERAM_CHECK(is_valid_github_repo_slug("BetterAM/BetterAM"));
    BETTERAM_CHECK(is_valid_github_repo_slug("xore-dev/better-apple-music"));
    BETTERAM_CHECK(!is_valid_github_repo_slug("just-one-part"));
    BETTERAM_CHECK(!is_valid_github_repo_slug("a/b/c"));
    BETTERAM_CHECK(!is_valid_github_repo_slug("owner/repo with space"));

    const std::string sums =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  BetterAM-1.1.0-win64.zip\n"
        "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210 *BetterAMSetup-1.1.0.exe\n";
    const auto h1 = find_sha256_in_sums_text(sums, "BetterAM-1.1.0-win64.zip");
    BETTERAM_CHECK(h1.has_value());
    BETTERAM_CHECK_EQ(*h1, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");

    const auto h2 = find_sha256_in_sums_text(sums, "BetterAMSetup-1.1.0.exe");
    BETTERAM_CHECK(h2.has_value());
    BETTERAM_CHECK_EQ(*h2, "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210");

    BETTERAM_CHECK(!find_sha256_in_sums_text(sums, "missing.zip").has_value());
}

BETTERAM_TEST(updater_parses_github_release_json_safely) {
    const std::string sample = R"({
        "tag_name": "v1.2.0",
        "html_url": "https://github.com/BetterAM/BetterAM/releases/tag/v1.2.0",
        "body": "Faster neural karaoke and 3 new themes.",
        "assets": [
            {
                "name": "BetterAM-1.2.0-win64.zip",
                "browser_download_url": "https://github.com/BetterAM/BetterAM/releases/download/v1.2.0/BetterAM-1.2.0-win64.zip"
            },
            {
                "name": "SHA256SUMS.txt",
                "browser_download_url": "https://github.com/BetterAM/BetterAM/releases/download/v1.2.0/SHA256SUMS.txt"
            }
        ]
    })";
    const auto r = parse_github_release_json(sample, "1.0.0");
    BETTERAM_CHECK(r.ok);
    BETTERAM_CHECK(r.update_available);
    BETTERAM_CHECK_EQ(r.latest_version, "1.2.0");
    BETTERAM_CHECK_EQ(r.asset_name, "BetterAM-1.2.0-win64.zip");
    BETTERAM_CHECK(!r.asset_download_url.empty());
    BETTERAM_CHECK(!r.checksums_download_url.empty());

    const auto same = parse_github_release_json(sample, "1.2.0");
    BETTERAM_CHECK(same.ok);
    BETTERAM_CHECK(!same.update_available);
}

int main() {
    return betteram::test::run_all("updater");
}
