#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace betteram::core {

enum class StatsRange {
    Days7,
    Days30,
    AllTime,
};

struct ListeningPlayEvent {
    std::int64_t started_at_unix{0};
    std::int64_t ended_at_unix{0};
    std::string title;
    std::string artist;
    std::string album;
    double duration_sec{0.0};
    double listened_sec{0.0};
    bool is_lossless{false};
    bool is_atmos{false};
    std::int32_t sample_rate_hz{0};
    double bpm{0.0};
};

struct PlayTick {
    std::string title;
    std::string artist;
    std::string album;
    double duration_sec{0.0};
    double position_sec{0.0};
    bool is_playing{false};
    bool is_lossless{false};
    bool is_atmos{false};
    std::int32_t sample_rate_hz{0};
    double bpm{0.0};
    // Optional Unix epoch seconds override; if <= 0, current wall-clock time is used.
    std::int64_t now_unix{0};
    // Optional explicit tick delta in seconds; if < 0, derived from now_unix difference.
    double elapsed_sec{-1.0};
};

struct TopArtistStat {
    std::string name;
    std::int64_t play_count{0};
    double listened_seconds{0.0};
};

struct TopTrackStat {
    std::string title;
    std::string artist;
    std::string album;
    std::int64_t play_count{0};
    double listened_seconds{0.0};
};

struct TopAlbumStat {
    std::string album;
    std::string artist;
    std::int64_t play_count{0};
    double listened_seconds{0.0};
};

struct RecentPlayStat {
    std::string title;
    std::string artist;
    std::string album;
    std::int64_t started_at_unix{0};
    double listened_sec{0.0};
};

struct StatsSummary {
    std::int64_t total_plays{0};
    double total_listened_seconds{0.0};
    std::int64_t unique_artists{0};
    std::int64_t unique_tracks{0};
    int current_day_streak{0};
    int longest_day_streak{0};
    int peak_hour_local{0}; // 0..23
    double lossless_percent{0.0};
    double atmos_percent{0.0};
    std::vector<TopArtistStat> top_artists;   // up to 10
    std::vector<TopTrackStat> top_tracks;     // up to 10
    std::vector<TopAlbumStat> top_albums;     // up to 10
    std::vector<RecentPlayStat> recent_plays; // up to 15
    std::array<std::int64_t, 24> hourly_activity{};
};

struct ReleaseItem {
    std::string artist;
    std::string title;
    std::string collection_type;  // "Album", "EP", "Single"
    std::string release_date_iso; // ISO-8601 date/timestamp, sortable newest-first
    std::string artwork_url;
    std::string store_url;
    std::int64_t fetched_at_unix{0};
};

using HttpGetFn = std::function<std::optional<std::string>(std::string_view url)>;

// Parses iTunes Search API album JSON (`https://itunes.apple.com/search?...&entity=album`)
// into deduplicated ReleaseItems sorted newest-first. Safe on malformed JSON (returns empty).
[[nodiscard]] std::vector<ReleaseItem> parse_itunes_releases_json(
    std::string_view artist_name,
    std::string_view json_body,
    std::int64_t fetched_at_unix = 0);

class ListeningStatsStore {
public:
    // Local alias avoids ODR collision with betteram::core::PlayEvent in state_store.hpp.
    using PlayEvent = ListeningPlayEvent;

    static constexpr double kMinPlaySeconds = 15.0;
    static constexpr std::int64_t kDefaultReleaseCacheTtlSeconds = 12 * 3600;

    ListeningStatsStore() = default;
    ~ListeningStatsStore();

    ListeningStatsStore(const ListeningStatsStore&) = delete;
    ListeningStatsStore& operator=(const ListeningStatsStore&) = delete;
    ListeningStatsStore(ListeningStatsStore&&) = delete;
    ListeningStatsStore& operator=(ListeningStatsStore&&) = delete;

    // Default persistence path: %USERPROFILE%\.betteram\listening_stats.db on Windows.
    [[nodiscard]] static std::string default_db_path();

    // Opens SQLite database (default_db_path() if empty, or ":memory:" for tests)
    // with WAL mode, busy timeout, and safe idempotent migrations.
    [[nodiscard]] bool open(const std::string& path = "", std::string* error_out = nullptr);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] int schema_version() const;

    // Thread-safe real-time playback tick tracker.
    // Accumulates active playing time (ignoring pauses), commits once >= 15s (or on track
    // switch after >= 15s), and updates the committed row in place without double-counting.
    // Returns true if a new play_events row was inserted on this tick.
    bool on_playback_tick(const PlayTick& tick);

    // Flushes any in-progress playback session (commits if >= 15s and uncommitted, or
    // persists final listened_sec/ended_at_unix if already committed).
    bool flush_active_session();

    // Direct insert for deterministic testing or manual backfill.
    [[nodiscard]] bool record_play(const PlayEvent& ev);

    // Rich analytics query for Days7, Days30, or AllTime.
    // If now_unix <= 0, uses current wall-clock Unix seconds.
    [[nodiscard]] StatsSummary query_summary(StatsRange range, std::int64_t now_unix = 0) const;

    // Convenience helper returning top artist names for New Releases Radar polling.
    [[nodiscard]] std::vector<std::string> top_artist_names(
        StatsRange range = StatsRange::AllTime,
        int limit = 10,
        std::int64_t now_unix = 0) const;

    // SQLite cached_releases storage (12-hour default TTL).
    [[nodiscard]] bool upsert_cached_releases(const std::vector<ReleaseItem>& releases);
    [[nodiscard]] bool mark_artist_releases_fetched(std::string_view artist, std::int64_t fetched_at_unix = 0);
    [[nodiscard]] bool is_artist_cache_fresh(
        std::string_view artist,
        std::int64_t now_unix = 0,
        std::int64_t ttl_seconds = kDefaultReleaseCacheTtlSeconds) const;
    [[nodiscard]] std::vector<ReleaseItem> get_cached_releases(int limit = 50) const;
    [[nodiscard]] std::vector<ReleaseItem> get_cached_releases_for_artist(
        std::string_view artist,
        int limit = 25) const;
    void prune_expired_releases(
        std::int64_t now_unix = 0,
        std::int64_t max_age_seconds = 30 * 86400);

private:
    struct ActiveSession {
        bool active{false};
        std::string track_key;
        std::string title;
        std::string artist;
        std::string album;
        double duration_sec{0.0};
        double last_position_sec{0.0};
        double accumulated_sec{0.0};
        double last_persisted_sec{0.0};
        std::int64_t started_at_unix{0};
        std::int64_t last_tick_unix{0};
        bool was_playing{false};
        bool has_started_playing{false};
        bool is_lossless{false};
        bool is_atmos{false};
        std::int32_t sample_rate_hz{0};
        double bpm{0.0};
        std::int64_t committed_row_id{0};
    };

    [[nodiscard]] bool exec_sql_locked(const char* sql, std::string* error_out = nullptr);
    [[nodiscard]] bool apply_migrations_locked(std::string* error_out);
    [[nodiscard]] int schema_version_locked() const;
    [[nodiscard]] std::int64_t insert_play_locked(const PlayEvent& ev);
    bool update_play_locked(std::int64_t row_id, const ActiveSession& session);
    bool finalize_session_locked();

    mutable std::mutex mutex_;
    sqlite3* db_{nullptr};
    ActiveSession session_;
};

class NewReleaseRadar {
public:
    static constexpr std::int64_t kDefaultTtlSeconds = ListeningStatsStore::kDefaultReleaseCacheTtlSeconds;

    explicit NewReleaseRadar(
        ListeningStatsStore& store,
        std::int64_t ttl_seconds = kDefaultTtlSeconds) noexcept;

    [[nodiscard]] static std::string build_itunes_search_url(std::string_view artist_name, int limit = 15);
    [[nodiscard]] static std::string upgrade_artwork_url(std::string_view url, int size_px = 600);
    [[nodiscard]] static std::vector<ReleaseItem> parse_itunes_releases_json(
        std::string_view artist_name,
        std::string_view json_body,
        std::int64_t fetched_at_unix = 0);

    // Fetches releases for any artist whose SQLite cache is older than ttl_seconds (or all
    // if force_refresh == true) using the caller-provided HTTP GET callback, persists them
    // to SQLite cached_releases, and returns cached releases sorted newest-first.
    [[nodiscard]] std::vector<ReleaseItem> fetch_releases_with_http(
        const std::vector<std::string>& artists,
        const HttpGetFn& http_get,
        std::int64_t now_unix = 0,
        bool force_refresh = false,
        int limit = 50);

    // Convenience overload: refreshes releases for the user's top artists from ListeningStatsStore.
    [[nodiscard]] std::vector<ReleaseItem> fetch_releases_for_top_artists(
        const HttpGetFn& http_get,
        StatsRange range = StatsRange::AllTime,
        int top_artist_count = 10,
        std::int64_t now_unix = 0,
        bool force_refresh = false,
        int limit = 50);

    // Reads cached releases directly from SQLite without performing any network calls.
    [[nodiscard]] std::vector<ReleaseItem> cached_releases(int limit = 50) const;

private:
    ListeningStatsStore* store_{nullptr};
    std::int64_t ttl_seconds_{kDefaultTtlSeconds};
};

} // namespace betteram::core
