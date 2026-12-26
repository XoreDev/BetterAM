#include "win/package_attach.hpp"
#include "win/pe_exports.hpp"
#include "test_framework.hpp"

#include <filesystem>
#include <string>
#include <unordered_set>

BETTERAM_TEST(pe_exports_reads_kernel32_cleanly) {
    std::unordered_set<std::string> exports;
    std::string err;
    const std::filesystem::path k32 = R"(C:\Windows\System32\kernel32.dll)";
    BETTERAM_CHECK(betteram::win::read_pe_exports(k32, exports, &err));
    BETTERAM_CHECK(exports.contains("LoadLibraryW"));
    BETTERAM_CHECK(exports.contains("CreateRemoteThread"));
    BETTERAM_CHECK(exports.size() > 500);
}

BETTERAM_TEST(pe_exports_rejects_nonexistent_file) {
    std::unordered_set<std::string> exports;
    std::string err;
    BETTERAM_CHECK(!betteram::win::read_pe_exports("C:\\nonexistent\\betteram_missing.dll", exports, &err));
    BETTERAM_CHECK(!err.empty());
}

BETTERAM_TEST(apple_music_package_discovery_when_installed) {
    std::string err;
    const auto pkg = betteram::win::find_apple_music_package(&err);
    if (!pkg) {
        // Machine without Apple Music installed still passes cleanly.
        BETTERAM_CHECK(!err.empty());
        return;
    }

    BETTERAM_CHECK(!pkg->package_full_name.empty());
    BETTERAM_CHECK(std::filesystem::exists(pkg->install_dir));

    const auto avf = pkg->install_dir / "AVFoundationCF.dll";
    if (std::filesystem::exists(avf)) {
        std::unordered_set<std::string> exports;
        BETTERAM_CHECK(betteram::win::read_pe_exports(avf, exports, &err));
        BETTERAM_CHECK(exports.size() > 500);
    }
}

int main() {
    return betteram::test::run_all("betteram_test_pe_exports");
}
