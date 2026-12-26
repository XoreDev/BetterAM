#include "betteram/core/listening_stats.hpp"
#include "betteram/core/state_store.hpp"
#include "test_framework.hpp"

#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

using namespace betteram::core;

namespace {

std::int64_t make_local_unix(int year, int month, int day, int hour, int minute = 0) {
    std::tm t{};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    return static_cast<std::int64_t>(std::mktime(&t));
}

} // namespace

BETTERAM_TEST(range_filtering_days7_days30_alltime) {
    ListeningStatsStore store;
    std::string err;
    BETTERAM_CHECK(store.open(":memory:", &err));
    BETTERAM_CHECK_EQ(store.schema_version(), 1);

    // Empty database check (no NaN / division by zero)
    const StatsSummary empty = store.query_summary(StatsRange::AllTime);
    BETTERAM_CHECK_EQ(empty.total_plays, 0);
    BETTERAM_CHECK_NEAR(empty.total_listened_seconds, 0.0, 1e-6);
    BETTERAM_CHECK_NEAR(empty.lossless_percent, 0.0, 1e-6);
    BETTERAM_CHECK_NEAR(empty.atmos_percent, 0.0, 1e-6);
    BETTERAM_CHECK_EQ(empty.current_day_streak, 0);
    BETTERAM_CHECK_EQ(empty.longest_day_streak, 0);

    const std::int64_t now = make_local_unix(2026, 4, 20, 18, 0);
    const std::int64_t day = 86400;

    // 1) Today (within 7d, 30d, AllTime)
    BETTERAM_CHECK(store.record_play(ListeningStatsStore::PlayEvent{
        .started_at_unix = now - 3600,
        .ended_at_unix = now - 3360,
        .title = "Instant Crush",
        .artist = "Daft Punk",
        .album = "Random Access Memories",
        .duration_sec = 337.0,
        .listened_sec = 240.0,
        .is_lossless = true,
        .is_atmos = false,
        .sample_rate_hz = 88200,
        .bpm = 110.0,
    }));

    // 2) 3 days ago (within 7d, 30d, AllTime)
    BETTERAM_CHECK(store.record_play(ListeningStatsStore::PlayEvent{
        .started_at_unix = now - 3 * day,
        .ended_at_unix = now - 3 * day + 200,
        .title = "Midnight City",
        .artist = "M83",
        .album = "Hurry Up, We're Dreaming",
        .duration_sec = 243.0,
        .listened_sec = 200.0,
        .is_lossless = true,
        .is_atmos = true,
        .sample_rate_hz = 48000,
        .bpm = 105.0,
    }));

    // 3) 14 days ago (outside 7d, within 30d & AllTime)
    BETTERAM_CHECK(store.record_play(ListeningStatsStore::PlayEvent{
        .started_at_unix = now - 14 * day,
        .ended_at_unix = now - 14 * day + 180,
        .title = "Nightcall",
        .artist = "Kavinsky",
        .album = "OutRun",
        .duration_sec = 258.0,
        .listened_sec = 180.0,
        .is_lossless = false,
        .is_atmos = false,
        .sample_rate_hz = 44100,
        .bpm = 91.0,
    }));

    // 4) 60 days ago (AllTime only)
    BETTERAM_CHECK(store.record_play(ListeningStatsStore::PlayEvent{
        .started_at_unix = now - 60 * day,
        .ended_at_unix = now - 60 * day + 300,
        .title = "Genesis",
        .artist = "Justice",
        .album = "Cross",
        .duration_sec = 234.0,
        .listened_sec = 300.0,
        .is_lossless = true,
        .is_atmos = false,
        .sample_rate_hz = 44100,
        .bpm = 117.0,
    }));

    const StatsSummary s7 = store.query_summary(StatsRange::Days7, now);
    BETTERAM_CHECK_EQ(s7.total_plays, 2);
    BETTERAM_CHECK_NEAR(s7.total_listened_seconds, 440.0, 1e-6);
    BETTERAM_CHECK_EQ(s7.unique_artists, 2);
    BETTERAM_CHECK_EQ(s7.unique_tracks, 2);
    BETTERAM_CHECK_EQ(s7.recent_plays.size(), 2U);
    BETTERAM_CHECK_EQ(s7.recent_plays[0].title, std::string("Instant Crush"));
    BETTERAM_CHECK_EQ(s7.recent_plays[1].title, std::string("Midnight City"));

    const StatsSummary s30 = store.query_summary(StatsRange::Days30, now);
    BETTERAM_CHECK_EQ(s30.total_plays, 3);
    BETTERAM_CHECK_NEAR(s30.total_listened_seconds, 620.0, 1e-6);
    BETTERAM_CHECK_EQ(s30.unique_artists, 3);
    BETTERAM_CHECK_EQ(s30.unique_tracks, 3);

    const StatsSummary s_all = store.query_summary(StatsRange::AllTime, now);
    BETTERAM_CHECK_EQ(s_all.total_plays, 4);
    BETTERAM_CHECK_NEAR(s_all.total_listened_seconds, 920.0, 1e-6);
    BETTERAM_CHECK_EQ(s_all.unique_artists, 4);
    BETTERAM_CHECK_EQ(s_all.unique_tracks, 4);
    BETTERAM_CHECK_NEAR(s_all.lossless_percent, 75.0, 1e-6);
    BETTERAM_CHECK_NEAR(s_all.atmos_percent, 25.0, 1e-6);
}

BETTERAM_TEST(playback_tick_state_machine_skips_pause_resume_and_no_double_count) {
    ListeningStatsStore store;
    BETTERAM_CHECK(store.open(":memory:"));

    const std::int64_t t0 = make_local_unix(2026, 4, 20, 12, 0);

    // 1) Track A: skipped after 10 seconds (< 15s threshold) -> MUST be ignored
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Quick Skip",
        .artist = "Artist One",
        .album = "Album One",
        .duration_sec = 200.0,
        .position_sec = 0.0,
        .is_playing = true,
        .now_unix = t0,
    }));
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Quick Skip",
        .artist = "Artist One",
        .album = "Album One",
        .duration_sec = 200.0,
        .position_sec = 10.0,
        .is_playing = true,
        .now_unix = t0 + 10,
    }));
    // Switch to Track B after 1s -> Track A total is 11s (< 15s) -> still ignored
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Full Listen",
        .artist = "Artist Two",
        .album = "Album Two",
        .duration_sec = 240.0,
        .position_sec = 0.0,
        .is_playing = true,
        .is_lossless = true,
        .sample_rate_hz = 96000,
        .bpm = 124.0,
        .now_unix = t0 + 11,
    }));
    BETTERAM_CHECK_EQ(store.query_summary(StatsRange::AllTime, t0 + 11).total_plays, 0);

    // 2) Track B: play 8s -> pause 120s (must NOT count!) -> resume -> play 8s (total 16s >= 15s)
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Full Listen",
        .artist = "Artist Two",
        .album = "Album Two",
        .duration_sec = 240.0,
        .position_sec = 8.0,
        .is_playing = false, // paused right after 8s of playback
        .is_lossless = true,
        .now_unix = t0 + 19,
    }));
    // Still paused 120 seconds later -> must NOT commit
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Full Listen",
        .artist = "Artist Two",
        .album = "Album Two",
        .duration_sec = 240.0,
        .position_sec = 8.0,
        .is_playing = false,
        .is_lossless = true,
        .now_unix = t0 + 139,
    }));
    BETTERAM_CHECK_EQ(store.query_summary(StatsRange::AllTime, t0 + 139).total_plays, 0);

    // Resume playback (paused gap of 5s before resume still ignored)
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Full Listen",
        .artist = "Artist Two",
        .album = "Album Two",
        .duration_sec = 240.0,
        .position_sec = 8.0,
        .is_playing = true,
        .is_lossless = true,
        .now_unix = t0 + 144,
    }));
    // Play 8 more seconds -> 8 + 8 = 16s >= 15s -> COMMITS ONCE!
    BETTERAM_CHECK(store.on_playback_tick(PlayTick{
        .title = "Full Listen",
        .artist = "Artist Two",
        .album = "Album Two",
        .duration_sec = 240.0,
        .position_sec = 16.0,
        .is_playing = true,
        .is_lossless = true,
        .now_unix = t0 + 152,
    }));
    BETTERAM_CHECK_EQ(store.query_summary(StatsRange::AllTime, t0 + 152).total_plays, 1);

    // Continue playing another 20 seconds -> updates in place, NEVER double-counts!
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Full Listen",
        .artist = "Artist Two",
        .album = "Album Two",
        .duration_sec = 240.0,
        .position_sec = 36.0,
        .is_playing = true,
        .is_lossless = true,
        .now_unix = t0 + 172,
    }));

    // Switch to Track C 2 seconds later -> finalizes Track B to 38s without adding a 2nd row
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Switch Commit",
        .artist = "Artist Three",
        .album = "Album Three",
        .duration_sec = 180.0,
        .position_sec = 0.0,
        .is_playing = true,
        .now_unix = t0 + 174,
    }));

    const StatsSummary after_b = store.query_summary(StatsRange::AllTime, t0 + 174);
    BETTERAM_CHECK_EQ(after_b.total_plays, 1);
    BETTERAM_CHECK_NEAR(after_b.total_listened_seconds, 38.0, 1e-6);

    // 3) Track C: plays 13s, then switches to Track D 3s later (total 16s) -> commits on track switch!
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Switch Commit",
        .artist = "Artist Three",
        .album = "Album Three",
        .duration_sec = 180.0,
        .position_sec = 13.0,
        .is_playing = true,
        .now_unix = t0 + 187,
    }));
    BETTERAM_CHECK(store.on_playback_tick(PlayTick{
        .title = "Repeat Track",
        .artist = "Artist Four",
        .album = "Album Four",
        .duration_sec = 180.0,
        .position_sec = 0.0,
        .is_playing = true,
        .now_unix = t0 + 190,
    }));
    BETTERAM_CHECK_EQ(store.query_summary(StatsRange::AllTime, t0 + 190).total_plays, 2);

    // 4) Track D on Repeat One: plays to 170s, loops back to 1s, plays 16s -> counts as 2 distinct plays
    BETTERAM_CHECK(store.on_playback_tick(PlayTick{
        .title = "Repeat Track",
        .artist = "Artist Four",
        .album = "Album Four",
        .duration_sec = 180.0,
        .position_sec = 170.0,
        .is_playing = true,
        .now_unix = t0 + 360,
    }));
    // Loop back to 1.0s
    BETTERAM_CHECK(!store.on_playback_tick(PlayTick{
        .title = "Repeat Track",
        .artist = "Artist Four",
        .album = "Album Four",
        .duration_sec = 180.0,
        .position_sec = 1.0,
        .is_playing = true,
        .now_unix = t0 + 362,
    }));
    BETTERAM_CHECK(store.on_playback_tick(PlayTick{
        .title = "Repeat Track",
        .artist = "Artist Four",
        .album = "Album Four",
        .duration_sec = 180.0,
        .position_sec = 17.0,
        .is_playing = true,
        .now_unix = t0 + 378,
    }));
    store.flush_active_session();

    const StatsSummary final_sum = store.query_summary(StatsRange::AllTime, t0 + 378);
    BETTERAM_CHECK_EQ(final_sum.total_plays, 4);
}

BETTERAM_TEST(top_rankings_streaks_peak_hour_and_quality_percentages) {
    ListeningStatsStore store;
    BETTERAM_CHECK(store.open(":memory:"));

    // Build a 4-day historical streak (Apr 10-13), gap on Apr 14, and a 3-day current streak (Apr 15-17).
    // "Now" is Apr 17 at 23:30 local time.
    const std::int64_t now = make_local_unix(2026, 4, 17, 23, 30);

    auto add = [&](int day, int hour, std::string title, std::string artist, std::string album,
                   double sec, bool lossless, bool atmos) {
        const std::int64_t ts = make_local_unix(2026, 4, day, hour, 15);
        BETTERAM_CHECK(store.record_play(ListeningStatsStore::PlayEvent{
            .started_at_unix = ts,
            .ended_at_unix = ts + static_cast<std::int64_t>(sec),
            .title = std::move(title),
            .artist = std::move(artist),
            .album = std::move(album),
            .duration_sec = 240.0,
            .listened_sec = sec,
            .is_lossless = lossless,
            .is_atmos = atmos,
            .sample_rate_hz = lossless ? 48000 : 44100,
            .bpm = 120.0,
        }));
    };

    // Historical 4-day streak: Apr 10, 11, 12, 13
    add(10, 9,  "Track A", "Daft Punk", "Discovery", 200.0, true, false);
    add(11, 21, "Track A", "daft punk", "Discovery", 210.0, true, false); // case-insensitive merge
    add(12, 21, "Track B", "Daft Punk", "Discovery", 180.0, true, true);
    add(13, 21, "Track C", "Justice",   "Cross",     220.0, false, false);

    // Gap on Apr 14

    // Current 3-day streak: Apr 15, 16, 17 (heavy activity at local hour 21 -> peak hour = 21)
    add(15, 21, "Track A", "Daft Punk", "Discovery", 190.0, true, true);
    add(16, 14, "Track D", "Justice",   "Cross",     150.0, false, false);
    add(17, 21, "Track E", "M83",       "Saturdays", 250.0, true, false);
    add(17, 22, "Track F", "Daft Punk", "RAM",       200.0, true, false);

    const StatsSummary sum = store.query_summary(StatsRange::AllTime, now);
    BETTERAM_CHECK_EQ(sum.total_plays, 8);
    BETTERAM_CHECK_NEAR(sum.total_listened_seconds, 1600.0, 1e-6);
    BETTERAM_CHECK_EQ(sum.unique_artists, 3); // Daft Punk, Justice, M83
    BETTERAM_CHECK_EQ(sum.unique_tracks, 6);
    BETTERAM_CHECK_EQ(sum.longest_day_streak, 4);
    BETTERAM_CHECK_EQ(sum.current_day_streak, 3);
    BETTERAM_CHECK_EQ(sum.peak_hour_local, 21);
    BETTERAM_CHECK_EQ(sum.hourly_activity[21], 5);
    BETTERAM_CHECK_EQ(sum.hourly_activity[9], 1);
    BETTERAM_CHECK_EQ(sum.hourly_activity[14], 1);
    BETTERAM_CHECK_EQ(sum.hourly_activity[22], 1);
    BETTERAM_CHECK_NEAR(sum.lossless_percent, 75.0, 1e-6); // 6 / 8
    BETTERAM_CHECK_NEAR(sum.atmos_percent, 25.0, 1e-6);    // 2 / 8

    // Top artists: Daft Punk (5), Justice (2), M83 (1)
    BETTERAM_CHECK_EQ(sum.top_artists.size(), 3U);
    BETTERAM_CHECK_EQ(sum.top_artists[0].name, std::string("Daft Punk"));
    BETTERAM_CHECK_EQ(sum.top_artists[0].play_count, 5);
    BETTERAM_CHECK_NEAR(sum.top_artists[0].listened_seconds, 980.0, 1e-6);
    BETTERAM_CHECK_EQ(sum.top_artists[1].name, std::string("Justice"));
    BETTERAM_CHECK_EQ(sum.top_artists[1].play_count, 2);

    // Top track: Track A (3 plays)
    BETTERAM_CHECK(!sum.top_tracks.empty());
    BETTERAM_CHECK_EQ(sum.top_tracks[0].title, std::string("Track A"));
    BETTERAM_CHECK_EQ(sum.top_tracks[0].play_count, 3);
    BETTERAM_CHECK_NEAR(sum.top_tracks[0].listened_seconds, 600.0, 1e-6);

    // Top album: Discovery (4 plays)
    BETTERAM_CHECK(!sum.top_albums.empty());
    BETTERAM_CHECK_EQ(sum.top_albums[0].album, std::string("Discovery"));
    BETTERAM_CHECK_EQ(sum.top_albums[0].play_count, 4);

    // Streak still alive if queried next day (Apr 18) before listening today
    const StatsSummary next_day = store.query_summary(StatsRange::AllTime, make_local_unix(2026, 4, 18, 10, 0));
    BETTERAM_CHECK_EQ(next_day.current_day_streak, 3);

    // Streak resets to 0 if two days pass without listening (Apr 19)
    const StatsSummary broken = store.query_summary(StatsRange::AllTime, make_local_unix(2026, 4, 19, 10, 0));
    BETTERAM_CHECK_EQ(broken.current_day_streak, 0);
    BETTERAM_CHECK_EQ(broken.longest_day_streak, 4);
}

BETTERAM_TEST(itunes_releases_parsing_caching_ttl_and_sorting) {
    // Malformed JSON safety
    BETTERAM_CHECK(parse_itunes_releases_json("Daft Punk", "{not valid json").empty());
    BETTERAM_CHECK(parse_itunes_releases_json("Daft Punk", "").empty());

    // URL builder and artwork upgrade helpers
    const std::string url = NewReleaseRadar::build_itunes_search_url("Daft Punk", 10);
    BETTERAM_CHECK(url.find("term=Daft%20Punk") != std::string::npos);
    BETTERAM_CHECK(url.find("entity=album") != std::string::npos);
    BETTERAM_CHECK_EQ(
        NewReleaseRadar::upgrade_artwork_url("https://is1-ssl.mzstatic.com/thumb/100x100bb.jpg", 600),
        std::string("https://is1-ssl.mzstatic.com/thumb/600x600bb.jpg"));

    const std::string daft_json = R"JSON({
        "resultCount": 5,
        "results": [
            {
                "wrapperType": "collection",
                "collectionType": "Album",
                "artistName": "Daft Punk",
                "collectionName": "Random Access Memories",
                "artworkUrl100": "https://img/ram/100x100bb.jpg",
                "collectionViewUrl": "https://music.apple.com/album/ram",
                "releaseDate": "2013-05-17T07:00:00Z",
                "trackCount": 13
            },
            {
                "wrapperType": "collection",
                "collectionType": "Album",
                "artistName": "Daft Punk",
                "collectionName": "Infinity Repeating - Single",
                "artworkUrl100": "https://img/inf/100x100bb.jpg",
                "collectionViewUrl": "https://music.apple.com/album/inf",
                "releaseDate": "2023-05-12T07:00:00Z",
                "trackCount": 1
            },
            {
                "wrapperType": "collection",
                "collectionType": "Album",
                "artistName": "Daft Punk",
                "collectionName": "Infinity Repeating - Single",
                "artworkUrl100": "https://img/inf/100x100bb.jpg",
                "collectionViewUrl": "https://music.apple.com/album/inf",
                "releaseDate": "2023-05-12T07:00:00Z",
                "trackCount": 1
            },
            {
                "wrapperType": "collection",
                "collectionType": "Album",
                "artistName": "Unrelated Cover Band",
                "collectionName": "Tribute Album",
                "releaseDate": "2025-01-01T00:00:00Z",
                "trackCount": 10
            },
            {
                "wrapperType": "track",
                "artistName": "Daft Punk",
                "collectionName": "Should Ignore Track Wrapper",
                "releaseDate": "2026-01-01T00:00:00Z"
            }
        ]
    })JSON";

    const std::string justice_json = R"JSON({
        "resultCount": 1,
        "results": [
            {
                "wrapperType": "collection",
                "collectionType": "Album",
                "artistName": "Justice",
                "collectionName": "Hyperdrama",
                "artworkUrl100": "https://img/hyper/100x100bb.jpg",
                "collectionViewUrl": "https://music.apple.com/album/hyperdrama",
                "releaseDate": "2024-04-26T07:00:00Z",
                "trackCount": 13
            }
        ]
    })JSON";

    const std::int64_t t_fetch = make_local_unix(2026, 4, 20, 10, 0);
    const auto parsed = parse_itunes_releases_json("Daft Punk", daft_json, t_fetch);
    BETTERAM_CHECK_EQ(parsed.size(), 2U); // deduped + unrelated artist & track wrapper filtered
    BETTERAM_CHECK_EQ(parsed[0].title, std::string("Infinity Repeating - Single"));
    BETTERAM_CHECK_EQ(parsed[0].collection_type, std::string("Single"));
    BETTERAM_CHECK_EQ(parsed[1].title, std::string("Random Access Memories"));
    BETTERAM_CHECK_EQ(parsed[1].collection_type, std::string("Album"));

    ListeningStatsStore store;
    BETTERAM_CHECK(store.open(":memory:"));

    // Seed plays so top_artist_names finds Daft Punk & Justice
    BETTERAM_CHECK(store.record_play(ListeningStatsStore::PlayEvent{
        .started_at_unix = t_fetch - 600,
        .ended_at_unix = t_fetch - 400,
        .title = "One More Time",
        .artist = "Daft Punk",
        .album = "Discovery",
        .duration_sec = 320.0,
        .listened_sec = 200.0,
    }));
    BETTERAM_CHECK(store.record_play(ListeningStatsStore::PlayEvent{
        .started_at_unix = t_fetch - 300,
        .ended_at_unix = t_fetch - 100,
        .title = "Generator",
        .artist = "Justice",
        .album = "Hyperdrama",
        .duration_sec = 280.0,
        .listened_sec = 200.0,
    }));

    NewReleaseRadar radar(store);
    int http_calls = 0;
    const HttpGetFn mock_http = [&](std::string_view req_url) -> std::optional<std::string> {
        ++http_calls;
        if (req_url.find("Daft%20Punk") != std::string_view::npos) {
            return daft_json;
        }
        if (req_url.find("Justice") != std::string_view::npos) {
            return justice_json;
        }
        return std::nullopt;
    };

    // First fetch: hits HTTP for both artists, stores in SQLite, sorted newest-first across all artists!
    const auto rel1 = radar.fetch_releases_for_top_artists(mock_http, StatsRange::AllTime, 5, t_fetch);
    BETTERAM_CHECK_EQ(http_calls, 2);
    BETTERAM_CHECK_EQ(rel1.size(), 3U);
    BETTERAM_CHECK_EQ(rel1[0].title, std::string("Hyperdrama"));                  // 2024-04-26
    BETTERAM_CHECK_EQ(rel1[1].title, std::string("Infinity Repeating - Single")); // 2023-05-12
    BETTERAM_CHECK_EQ(rel1[2].title, std::string("Random Access Memories"));      // 2013-05-17

    // Second fetch 6 hours later (within 12-hour TTL): ZERO HTTP calls!
    const auto rel2 = radar.fetch_releases_for_top_artists(mock_http, StatsRange::AllTime, 5, t_fetch + 6 * 3600);
    BETTERAM_CHECK_EQ(http_calls, 2);
    BETTERAM_CHECK_EQ(rel2.size(), 3U);

    // Third fetch 13 hours later (expired 12-hour TTL): refreshes both artists without duplicating rows!
    const auto rel3 = radar.fetch_releases_for_top_artists(mock_http, StatsRange::AllTime, 5, t_fetch + 13 * 3600);
    BETTERAM_CHECK_EQ(http_calls, 4);
    BETTERAM_CHECK_EQ(rel3.size(), 3U);
}

BETTERAM_TEST(wal_disk_persistence_across_reopen) {
    const auto temp_path = std::filesystem::temp_directory_path() / "betteram_test_listening_stats.db";
    std::error_code ec;
    std::filesystem::remove(temp_path, ec);
    std::filesystem::remove(temp_path.string() + "-wal", ec);
    std::filesystem::remove(temp_path.string() + "-shm", ec);

    const std::int64_t t0 = make_local_unix(2026, 4, 20, 15, 0);

    {
        ListeningStatsStore store;
        std::string err;
        BETTERAM_CHECK(store.open(temp_path.string(), &err));

        store.on_playback_tick(PlayTick{
            .title = "Persisted Track",
            .artist = "Persisted Artist",
            .album = "Persisted Album",
            .duration_sec = 210.0,
            .position_sec = 0.0,
            .is_playing = true,
            .is_lossless = true,
            .now_unix = t0,
        });
        store.on_playback_tick(PlayTick{
            .title = "Persisted Track",
            .artist = "Persisted Artist",
            .album = "Persisted Album",
            .duration_sec = 210.0,
            .position_sec = 25.0,
            .is_playing = true,
            .is_lossless = true,
            .now_unix = t0 + 25,
        });

        BETTERAM_CHECK(store.upsert_cached_releases({ReleaseItem{
            .artist = "Persisted Artist",
            .title = "Brand New LP",
            .collection_type = "Album",
            .release_date_iso = "2026-04-18T07:00:00Z",
            .artwork_url = "https://img/lp.jpg",
            .store_url = "https://music.apple.com/lp",
            .fetched_at_unix = t0,
        }}));
    }

    {
        ListeningStatsStore reopened;
        std::string err;
        BETTERAM_CHECK(reopened.open(temp_path.string(), &err));
        BETTERAM_CHECK_EQ(reopened.schema_version(), 1);

        const StatsSummary sum = reopened.query_summary(StatsRange::Days7, t0 + 60);
        BETTERAM_CHECK_EQ(sum.total_plays, 1);
        BETTERAM_CHECK_NEAR(sum.total_listened_seconds, 25.0, 1e-6);
        BETTERAM_CHECK_NEAR(sum.lossless_percent, 100.0, 1e-6);

        const auto cached = reopened.get_cached_releases();
        BETTERAM_CHECK_EQ(cached.size(), 1U);
        BETTERAM_CHECK_EQ(cached[0].title, std::string("Brand New LP"));
    }

    std::filesystem::remove(temp_path, ec);
    std::filesystem::remove(temp_path.string() + "-wal", ec);
    std::filesystem::remove(temp_path.string() + "-shm", ec);
}

int main() {
    return betteram::test::run_all("betteram_test_listening_stats");
}
