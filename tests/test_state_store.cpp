#include "betteram/core/state_store.hpp"
#include "test_framework.hpp"

#include <filesystem>

using namespace betteram::core;

BETTERAM_TEST(settings_packages_and_listening_journal_round_trip) {
    StateStore store;
    std::string err;
    BETTERAM_CHECK(store.open(":memory:", &err));
    BETTERAM_CHECK_EQ(store.schema_version(), 1);

    // Settings CRUD
    BETTERAM_CHECK(store.set_setting("theme.active", "atelier", 1700000000));
    BETTERAM_CHECK_EQ(*store.get_setting("theme.active"), std::string("atelier"));
    BETTERAM_CHECK(store.set_setting("theme.active", "rack-01", 1700000010));
    BETTERAM_CHECK_EQ(*store.get_setting("theme.active"), std::string("rack-01"));
    BETTERAM_CHECK(store.delete_setting("theme.active"));
    BETTERAM_CHECK(!store.get_setting("theme.active").has_value());

    // Packages CRUD
    InstalledPackage pkg{
        .id = "atelier",
        .kind = "theme",
        .version = "1.0.0",
        .sha256_hex = "abcd1234",
        .enabled = true,
        .permissions_json = "[]",
        .installed_at_unix = 1700000100,
    };
    BETTERAM_CHECK(store.upsert_package(pkg));
    const auto fetched = store.get_package("atelier");
    BETTERAM_CHECK(fetched.has_value());
    BETTERAM_CHECK_EQ(fetched->version, std::string("1.0.0"));
    BETTERAM_CHECK(fetched->enabled);
    BETTERAM_CHECK_EQ(store.list_packages().size(), 1U);
    BETTERAM_CHECK(store.remove_package("atelier"));
    BETTERAM_CHECK(store.list_packages().empty());

    // Local Listening Journal
    BETTERAM_CHECK(store.record_play(PlayEvent{
        .track_id = "track-001",
        .title = "Moth To A Flame",
        .artist = "Swedish House Mafia & The Weeknd",
        .album = "Paradise Again",
        .duration_ms = 234000,
        .played_ms = 234000,
        .completed = true,
        .skipped_at_ms = std::nullopt,
        .bpm = 120.0,
        .camelot_key = "11A",
        .lufs = -8.4,
        .started_at_unix = 1700000200,
    }));
    BETTERAM_CHECK(store.record_play(PlayEvent{
        .track_id = "track-002",
        .title = "Short Skip",
        .artist = "Test Artist",
        .album = "Test Album",
        .duration_ms = 200000,
        .played_ms = 18000,
        .completed = false,
        .skipped_at_ms = 18000,
        .bpm = std::nullopt,
        .camelot_key = std::nullopt,
        .lufs = std::nullopt,
        .started_at_unix = 1700000500,
    }));

    const ListeningSummary sum = store.listening_summary();
    BETTERAM_CHECK_EQ(sum.total_plays, 2);
    BETTERAM_CHECK_EQ(sum.completed_plays, 1);
    BETTERAM_CHECK_EQ(sum.total_played_ms, 252000);
}

BETTERAM_TEST(safe_mode_two_strike_tripwire_and_wal_persistence) {
    const auto temp_path = std::filesystem::temp_directory_path() / "betteram_test_wal.db";
    std::error_code ec;
    std::filesystem::remove(temp_path, ec);
    std::filesystem::remove(temp_path.string() + "-wal", ec);
    std::filesystem::remove(temp_path.string() + "-shm", ec);

    {
        StateStore store;
        std::string err;
        BETTERAM_CHECK(store.open(temp_path.string(), &err));

        // Launch 1 crashes before reporting healthy
        const LaunchHealthState s1 = store.begin_launch("launch-1");
        BETTERAM_CHECK(!s1.safe_mode_active);
        BETTERAM_CHECK_EQ(s1.consecutive_unhealthy, 0U);

        // Launch 2 detects prior pending launch -> strike 1, then also crashes
        const LaunchHealthState s2 = store.begin_launch("launch-2");
        BETTERAM_CHECK(!s2.safe_mode_active);
        BETTERAM_CHECK_EQ(s2.consecutive_unhealthy, 1U);

        // Launch 3 detects second consecutive crash -> strike 2 -> Safe Mode activates!
        const LaunchHealthState s3 = store.begin_launch("launch-3");
        BETTERAM_CHECK(s3.safe_mode_active);
        BETTERAM_CHECK_EQ(s3.consecutive_unhealthy, 2U);
    }

    // Reopen from disk to prove WAL durability across process restarts
    {
        StateStore reopened;
        std::string err;
        BETTERAM_CHECK(reopened.open(temp_path.string(), &err));
        const LaunchHealthState persisted = reopened.launch_health();
        BETTERAM_CHECK(persisted.safe_mode_active);
        BETTERAM_CHECK_EQ(persisted.consecutive_unhealthy, 2U);

        // User clears Safe Mode -> healthy launch resets state
        BETTERAM_CHECK(reopened.reset_safe_mode());
        const LaunchHealthState s4 = reopened.begin_launch("launch-4");
        BETTERAM_CHECK(!s4.safe_mode_active);
        BETTERAM_CHECK(reopened.mark_launch_healthy("launch-4"));
        const LaunchHealthState healthy = reopened.launch_health();
        BETTERAM_CHECK_EQ(healthy.consecutive_unhealthy, 0U);
        BETTERAM_CHECK_EQ(healthy.last_status, std::string("healthy"));
    }

    std::filesystem::remove(temp_path, ec);
    std::filesystem::remove(temp_path.string() + "-wal", ec);
    std::filesystem::remove(temp_path.string() + "-shm", ec);
}

int main() {
    return betteram::test::run_all("betteram_test_state_store");
}
