#include "betteram/core/bookmarks_store.hpp"
#include "betteram/core/custom_theme_importer.hpp"
#include "betteram/core/extensions_engine.hpp"
#include "betteram/core/smart_skip_store.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_failures;
    }
}

std::filesystem::path make_temp_dir(const char* suffix) {
    const auto base = std::filesystem::temp_directory_path() /
                      ("betteram_test_" + std::string(suffix) + "_" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(base);
    return base;
}

void test_smart_skip_store() {
    const auto dir = make_temp_dir("smart_skip");
    const auto fp = dir / "exclusions.json";

    betteram::core::SmartSkipStore store(fp);
    expect(store.add_track("Annoying Song", "Some Artist", "Some Album"), "add_track succeeds");
    expect(!store.add_track("annoying song", "SOME ARTIST", ""), "add_track deduplicates case-insensitively");
    expect(store.add_artist("Blocked Artist"), "add_artist succeeds");
    expect(store.add_album("Bad Album", "Whoever"), "add_album succeeds");

    betteram::core::SmartSkipRules rules{};
    rules.enabled = true;
    rules.skip_live_versions = true;
    rules.skip_remixes = true;
    rules.skip_intros_skits = true;
    rules.skip_short_under_45s = true;
    rules.skip_clean_edits = true;
    store.set_rules(rules);

    expect(store.evaluate_track("Annoying Song", "Some Artist", "X", 180.0).should_skip, "matches blocked track");
    expect(store.evaluate_track("Any Track", "feat. Blocked Artist", "X", 180.0).should_skip, "matches blocked artist");
    expect(store.evaluate_track("Normal Track", "Good Artist", "Bad Album", 180.0).should_skip, "matches blocked album");
    expect(store.evaluate_track("Song (Live at Red Rocks)", "Good Artist", "X", 210.0).should_skip, "matches live version");
    expect(store.evaluate_track("Track (Club Remix)", "Good Artist", "X", 200.0).should_skip, "matches remix");
    expect(store.evaluate_track("Album Interlude", "Good Artist", "X", 90.0).should_skip, "matches interlude");
    expect(store.evaluate_track("Quick Skit", "Good Artist", "X", 25.0).should_skip, "matches short track <45s");
    expect(store.evaluate_track("Hit Song (Clean)", "Good Artist", "X", 190.0).should_skip, "matches clean edit");
    expect(!store.evaluate_track("Great Studio Song", "Good Artist", "Good Album", 215.0).should_skip, "clean track allowed");

    // Loop protection: 5 skips succeed within 15s, 6th pauses
    for (int i = 0; i < 5; ++i) {
        const auto d = store.evaluate_and_record_skip(
            "Track " + std::to_string(i) + " (Remix)", "Good Artist", "X", 180.0, 10000ULL + static_cast<std::uint64_t>(i * 1000));
        expect(d.should_skip && !d.paused_for_loop_guard, "first 5 skips execute");
    }
    const auto d6 = store.evaluate_and_record_skip("Track 6 (Remix)", "Good Artist", "X", 180.0, 16000ULL);
    expect(!d6.should_skip && d6.paused_for_loop_guard, "6th consecutive skip triggers loop guard");

    // Persistence + JSON export/import
    const std::string exported = store.export_json();
    betteram::core::SmartSkipStore reloaded(fp);
    expect(reloaded.load(), "reloads saved exclusions.json");
    expect(reloaded.snapshot().entries.size() == 3u, "reloaded entry count matches");
    expect(reloaded.snapshot().rules.skip_remixes, "reloaded rule preserved");

    betteram::core::SmartSkipStore imported(dir / "imported.json");
    std::string err;
    expect(imported.import_json(exported, false, &err), "import_json succeeds");
    expect(imported.snapshot().entries.size() == 3u, "imported entry count matches");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_bookmarks_store() {
    const auto dir = make_temp_dir("bookmarks");
    const auto fp = dir / "bookmarks.json";

    expect(betteram::core::format_bookmark_timestamp(134.0) == "2:14", "format_bookmark_timestamp 2:14");
    expect(betteram::core::format_bookmark_timestamp(-1.0).empty(), "negative timestamp formats empty");

    betteram::core::BookmarksStore store(fp);
    expect(store.add_bookmark("Jungle", "A Boogie", "Artist", 74.3, "Beat drop"), "add moment bookmark");
    expect(!store.add_bookmark("jungle", "a boogie", "Artist", 75.0, "Dup"), "deduplicates moments within 2s");
    expect(store.add_bookmark("Jungle", "A Boogie", "Artist", -1.0, "Whole track"), "allows whole-track alongside moment");

    const auto items = store.list();
    expect(items.size() == 2u, "2 bookmarks stored");

    betteram::core::BookmarksStore reloaded(fp);
    expect(reloaded.load(), "bookmarks reload from disk");
    expect(reloaded.list().size() == 2u, "reloaded bookmark count matches");
    expect(reloaded.remove_by_id(items.front().id), "remove_by_id succeeds");
    expect(reloaded.list().size() == 1u, "1 bookmark remains after remove");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_extensions_and_theme_studio() {
    const auto dir = make_temp_dir("extensions");
    const auto ext_dir = dir / "extensions";
    const int created = betteram::core::write_starter_extensions(ext_dir);
    expect(created == 3, "write_starter_extensions creates 3 starters");

    auto exts = betteram::core::load_extensions_from_dir(ext_dir);
    expect(exts.size() == 3u, "loaded 3 starter extensions");

    // Disabled by default -> zero outcomes
    betteram::core::ExtensionEvalContext ctx{"Song (Acoustic)", "Artist", "Album", false, 23};
    expect(betteram::core::evaluate_extensions(exts, ctx).empty(), "disabled extensions do not fire");

    // Enable night-oled-auto and acoustic-vocal-eq
    for (auto& e : exts) {
        if (e.id == "night-oled-auto" || e.id == "acoustic-vocal-eq") {
            expect(betteram::core::save_extension_enabled(e.source_path, true), "save_extension_enabled succeeds");
        }
    }
    const auto reloaded = betteram::core::load_extensions_from_dir(ext_dir);
    const auto hits = betteram::core::evaluate_extensions(reloaded, ctx);
    expect(hits.size() == 2u, "enabled extensions fire for matching night + acoustic context");

    // Permission enforcement: extension claiming skip_track without playback.skip must NOT skip
    betteram::core::LocalExtension rogue{};
    rogue.id = "rogue";
    rogue.enabled = true;
    rogue.permissions = {"playback.read"}; // no playback.skip!
    betteram::core::ExtensionRule rr{};
    rr.title_contains = "acoustic";
    rr.skip_track = true;
    rogue.rules.push_back(rr);
    const auto rogue_hits = betteram::core::evaluate_extensions({rogue}, ctx);
    expect(rogue_hits.empty(), "permission gate blocks unauthorized skip_track");

    // Directory hot-reload fingerprint changes when a file is added
    const auto fp1 = betteram::core::compute_directory_fingerprint(ext_dir);
    {
        std::ofstream f(ext_dir / "extra.json", std::ios::binary);
        f << "{}";
    }
    const auto fp2 = betteram::core::compute_directory_fingerprint(ext_dir);
    expect(fp1 != fp2, "directory fingerprint changes on file addition");

    // Visual Theme Studio save_custom_theme_json
    const auto theme_dir = dir / "themes";
    const auto saved = betteram::core::save_custom_theme_json(
        theme_dir,
        "Studio Emerald",
        "Custom dark emerald desk theme.",
        betteram::core::ColorScheme::Dark,
        {10, 12, 16, 255},
        {18, 22, 29, 255},
        {28, 34, 44, 255},
        {52, 199, 138, 255});
    expect(saved.ok, "save_custom_theme_json compiles cleanly");
    expect(saved.preview.spec.id == "studio-emerald", "theme slug normalized cleanly");
    expect(std::filesystem::exists(saved.created_path), "saved theme json exists on disk");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main() {
    test_smart_skip_store();
    test_bookmarks_store();
    test_extensions_and_theme_studio();
    if (g_failures > 0) {
        std::cerr << g_failures << " test(s) failed.\n";
        return 1;
    }
    std::cout << "All Smart Skip, Bookmarks, Extensions, and Theme Studio tests passed.\n";
    return 0;
}
