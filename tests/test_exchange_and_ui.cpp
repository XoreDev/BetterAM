#include "betteram/core/command_palette.hpp"
#include "betteram/core/exchange.hpp"
#include "betteram/core/plugin_profiler.hpp"
#include "betteram/core/ui_bridge.hpp"
#include "test_framework.hpp"

#include <chrono>
#include <string>
#include <vector>

using namespace betteram::core;

BETTERAM_TEST(virtualized_ui_handles_5000_items_and_10kb_utf8_without_chunking) {
    const VirtualSlice slice = compute_virtual_slice(VirtualWindowSpec{
        .total_items = 5000,
        .first_visible = 1200,
        .visible_count = 16,
        .overscan = 4,
    });
    BETTERAM_CHECK_EQ(slice.start_index, 1196U);
    BETTERAM_CHECK_EQ(slice.end_index_exclusive, 1220U);

    // 10,000-byte single README node — zero 500-byte chunking hack needed!
    const std::string big_readme(10000, 'R');
    const std::vector<UiNode> v1 = {
        {"hero", "card", {{"title", "Atelier"}}, ""},
        {"readme", "richtext", {}, big_readme},
    };
    const std::vector<UiNode> v2 = {
        {"hero", "card", {{"title", "Atelier"}}, ""},
        {"readme", "richtext", {}, big_readme + " updated"},
        {"curtain", "diff-curtain", {{"split", "0.5"}}, ""},
    };

    const auto ops = diff_ui_trees(v1, v2);
    BETTERAM_CHECK_EQ(ops.size(), 2U); // Only 1 Update + 1 Insert; unchanged hero untouched!
}

BETTERAM_TEST(signed_exchange_catalog_conflicts_permissions_and_rehearsal_revert) {
    Ed25519Seed seed{};
    for (std::size_t i = 0; i < seed.size(); ++i) seed[i] = static_cast<std::uint8_t>(0x55 + i);

    PinnedTrustStore trust;
    trust.add_key("exchange-root-2026", ed25519_public_key_from_seed(seed));

    ExchangeCatalog cat{};
    cat.catalog_sequence = 7;
    cat.key_id = "exchange-root-2026";
    cat.entries = {
        ExchangeEntry{
            .id = "atelier",
            .name = "Atelier",
            .kind = PackageKind::Theme,
            .version = "1.0.0",
            .author = "betteram",
            .touched_zones = {"playbar.surface"},
            .wcag_verified = true,
            .zero_idle_gpu_verified = true,
        },
        ExchangeEntry{
            .id = "tweak-compact-bar",
            .name = "Compact Bar",
            .kind = PackageKind::Tweak,
            .version = "1.0.0",
            .author = "community",
            .touched_zones = {"playbar.surface"},
            .claimed_shortcuts = {"Ctrl+Shift+M"},
        },
        ExchangeEntry{
            .id = "ext-mix-now",
            .name = "Mix Now Cue",
            .kind = PackageKind::Extension,
            .version = "1.2.0",
            .author = "community",
            .permissions = {"player.read", "audio.mix", "network:api.example.com"},
            .claimed_shortcuts = {"ctrl+shift+m"},
        },
        ExchangeEntry{
            .id = "hd600-harman",
            .name = "HD 600 Harman AutoEQ",
            .kind = PackageKind::DspPreset,
            .version = "1.0.0",
            .author = "betteram",
        },
    };

    std::string signed_json = sign_exchange_catalog(cat, seed);
    const auto ver = verify_exchange_catalog(signed_json, trust, 7);
    BETTERAM_CHECK(ver.ok);
    BETTERAM_CHECK_EQ(ver.catalog->entries.size(), 4U);

    // Tampered catalog rejected
    std::string tampered = signed_json;
    const auto p = tampered.find("Atelier");
    tampered.replace(p, 7, "Hacked!");
    BETTERAM_CHECK(!verify_exchange_catalog(tampered, trust, 0).ok);

    // Downgrade rejected
    BETTERAM_CHECK(!verify_exchange_catalog(signed_json, trust, 8).ok);

    // Conflict detector catches both overlapping zone and case-insensitive shortcut collision
    const auto conflicts = detect_package_conflicts(ver.catalog->entries);
    BETTERAM_CHECK_EQ(conflicts.size(), 2U);

    // Permission diff surfaces newly added network host on update
    const auto added_perms = diff_added_permissions(
        {"player.read"},
        {"player.read", "audio.mix", "network:api.example.com"});
    BETTERAM_CHECK_EQ(added_perms.size(), 2U);

    // 30-second Live Rehearsal + Split-Curtain Comparator + automatic TTL expiry revert
    const ActiveSetupSnapshot baseline{"atelier", "monitors-neutral", {}, {}};
    const ActiveSetupSnapshot candidate{"rack-01", "autoeq-sennheiser-hd600", {"tweak-compact-bar"}, {}};
    RehearsalSession rehearsal;
    rehearsal.start(baseline, candidate, /*now=*/100.0, /*ttl=*/30.0);
    rehearsal.set_split_curtain(0.65);
    BETTERAM_CHECK_NEAR(rehearsal.split_curtain(), 0.65, 1e-6);
    BETTERAM_CHECK_EQ(rehearsal.effective_setup(115.0).theme_id, std::string("rack-01"));
    BETTERAM_CHECK_NEAR(rehearsal.remaining_seconds(115.0), 15.0, 1e-6);
    // Past TTL (t=131s) auto-reverts cleanly to baseline
    BETTERAM_CHECK_EQ(rehearsal.effective_setup(131.0).theme_id, std::string("atelier"));
    BETTERAM_CHECK(!rehearsal.is_active());
}

BETTERAM_TEST(betteram_rig_export_scrubs_secrets_and_paths_and_previews_diff) {
    const ActiveSetupSnapshot profile_a{
        .theme_id = "prism",
        .dsp_profile_id = "autoeq-sennheiser-hd600",
        .enabled_tweak_ids = {"lyrics-focus"},
        .token_overrides = {
            {"accent.raw", "#E88B28"},
            {"lastfm_api_token", "SUPER_SECRET_TOKEN_123"},
            {"local_cache_dir", R"(C:\Users\ExampleUser\AppData\Secret)"},
        },
    };
    const std::string rig_json = export_betteram_rig_json(
        profile_a,
        {{"discord_secret", "DO_NOT_LEAK"}, {"playbar_density", "compact"}});

    BETTERAM_CHECK(rig_json.find("SUPER_SECRET_TOKEN_123") == std::string::npos);
    BETTERAM_CHECK(rig_json.find("DO_NOT_LEAK") == std::string::npos);
    BETTERAM_CHECK(rig_json.find(R"(C:\Users\ExampleUser)") == std::string::npos);

    const ActiveSetupSnapshot profile_b{"atelier", "monitors-neutral", {}, {}};
    const RigImportDiff diff = preview_betteram_rig_import(rig_json, profile_b);
    BETTERAM_CHECK(diff.valid);
    BETTERAM_CHECK_EQ(diff.proposed.theme_id, std::string("prism"));
    BETTERAM_CHECK_EQ(diff.changes_summary.size(), 3U);
}

BETTERAM_TEST(command_palette_fuzzy_search_250_commands_under_5ms_and_profiler_quarantine) {
    std::vector<PaletteCommand> cmds;
    cmds.reserve(250);
    cmds.push_back({"automix.now", "Mix to Next Track Now", "AutoMix", "Ctrl+Shift+X", 5});
    cmds.push_back({"theme.rack01", "Switch Theme: Rack 01", "Theme", "", 3});
    cmds.push_back({"dsp.hd600", "Apply AutoEQ: Sennheiser HD 600", "Audio DSP", "", 2});
    for (int i = 0; i < 247; ++i) {
        cmds.push_back({"item." + std::to_string(i), "Playlist Item Number " + std::to_string(i), "Navigation", "", 0});
    }

    CommandPaletteIndex palette;
    palette.set_commands(std::move(cmds));

    const auto t0 = std::chrono::steady_clock::now();
    const auto hits = palette.search("mix now", 5);
    const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();

    BETTERAM_CHECK(!hits.empty());
    BETTERAM_CHECK_EQ(hits[0].command->id, std::string("automix.now"));
    BETTERAM_CHECK(elapsed_us < 5000); // Well under 5 ms budget

    // Rogue plugin exceeding tick budget 3 times is automatically quarantined
    PluginProfiler profiler;
    BETTERAM_CHECK_EQ(profiler.record_sample("good-ext", {1.2, 0.0, 2u * 1024u * 1024u}).state, PluginHealthState::Healthy);
    BETTERAM_CHECK_EQ(profiler.record_sample("rogue-ext", {25.0, 0.0, 4u * 1024u * 1024u}).state, PluginHealthState::Throttled);
    BETTERAM_CHECK_EQ(profiler.record_sample("rogue-ext", {29.0, 0.0, 4u * 1024u * 1024u}).state, PluginHealthState::Throttled);
    BETTERAM_CHECK_EQ(profiler.record_sample("rogue-ext", {33.0, 0.0, 4u * 1024u * 1024u}).state, PluginHealthState::Quarantined);
    profiler.clear_quarantine("rogue-ext");
    BETTERAM_CHECK_EQ(profiler.inspect("rogue-ext").state, PluginHealthState::Healthy);
}

int main() {
    return betteram::test::run_all("betteram_test_exchange_and_ui");
}
