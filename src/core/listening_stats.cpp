#include "betteram/core/listening_stats.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <limits>
#include <unordered_set>

namespace betteram::core {

namespace {

using json = nlohmann::json;

constexpr std::int64_t kSecondsPerDay = 86400;
constexpr double kMaxSameTrackTickDt = 300.0;
constexpr double kMaxTrackSwitchDt = 5.0;
constexpr double kPeriodicUpdateSec = 5.0;

std::int64_t current_unix_seconds() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(now).count();
}

std::int64_t resolve_now(std::int64_t now_unix) noexcept {
    return now_unix > 0 ? now_unix : current_unix_seconds();
}

struct StmtGuard {
    sqlite3_stmt* stmt{nullptr};
    ~StmtGuard() {
        if (stmt != nullptr) {
            sqlite3_finalize(stmt);
        }
    }
};

std::string col_text(sqlite3_stmt* stmt, int col) {
    const auto* raw = sqlite3_column_text(stmt, col);
    if (raw == nullptr) {
        return {};
    }
    const int bytes = sqlite3_column_bytes(stmt, col);
    if (bytes <= 0) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(raw), static_cast<std::size_t>(bytes));
}

void bind_text(sqlite3_stmt* stmt, int index, std::string_view text) noexcept {
    sqlite3_bind_text(
        stmt,
        index,
        text.empty() ? "" : text.data(),
        static_cast<int>(text.size()),
        SQLITE_TRANSIENT);
}

std::string trim_ascii(std::string_view input) {
    std::size_t begin = 0;
    std::size_t end = input.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(input[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1])) != 0) {
        --end;
    }
    return std::string(input.substr(begin, end - begin));
}

std::string normalize_key(std::string_view input) {
    std::size_t begin = 0;
    std::size_t end = input.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(input[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1])) != 0) {
        --end;
    }

    std::string out;
    out.reserve(end - begin);
    bool prev_space = false;
    for (std::size_t i = begin; i < end; ++i) {
        const unsigned char ch = static_cast<unsigned char>(input[i]);
        if (std::isspace(ch) != 0) {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(static_cast<char>(std::tolower(ch)));
            prev_space = false;
        }
    }
    return out;
}

std::string make_track_key(std::string_view title, std::string_view artist) {
    std::string out = normalize_key(title);
    out.push_back('\x1F');
    out += normalize_key(artist);
    return out;
}

bool to_local_tm(std::int64_t unix_sec, std::tm& out_tm) noexcept {
    const std::time_t tt = static_cast<std::time_t>(unix_sec);
#ifdef _WIN32
    return localtime_s(&out_tm, &tt) == 0;
#else
    return localtime_r(&tt, &out_tm) != nullptr;
#endif
}

// Howard Hinnant's civil-from-YMD calendar day index (1970-01-01 == 0).
std::int64_t days_from_civil(int year, unsigned month, unsigned day) noexcept {
    year -= (month <= 2u) ? 1 : 0;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned mp = (month > 2u) ? (month - 3u) : (month + 9u);
    const unsigned doy = (153u * mp + 2u) / 5u + day - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

std::int64_t local_day_number(std::int64_t unix_sec) noexcept {
    std::tm tm_buf{};
    if (to_local_tm(unix_sec, tm_buf)) {
        return days_from_civil(
            tm_buf.tm_year + 1900,
            static_cast<unsigned>(tm_buf.tm_mon + 1),
            static_cast<unsigned>(tm_buf.tm_mday));
    }
    return unix_sec / kSecondsPerDay;
}

int local_hour(std::int64_t unix_sec) noexcept {
    std::tm tm_buf{};
    if (to_local_tm(unix_sec, tm_buf)) {
        return std::clamp(tm_buf.tm_hour, 0, 23);
    }
    return 0;
}

std::int64_t range_min_started_at(StatsRange range, std::int64_t effective_now) noexcept {
    switch (range) {
        case StatsRange::Days7:
            return effective_now - 7 * kSecondsPerDay;
        case StatsRange::Days30:
            return effective_now - 30 * kSecondsPerDay;
        case StatsRange::AllTime:
            return std::numeric_limits<std::int64_t>::min();
    }
    return std::numeric_limits<std::int64_t>::min();
}

bool ends_with_icase(std::string_view text, std::string_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    const std::size_t offset = text.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        const auto a = static_cast<unsigned char>(text[offset + i]);
        const auto b = static_cast<unsigned char>(suffix[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

bool artist_matches(std::string_view expected_artist, std::string_view actual_artist) {
    const std::string norm_expected = normalize_key(expected_artist);
    if (norm_expected.empty()) {
        return true;
    }
    const std::string norm_actual = normalize_key(actual_artist);
    if (norm_actual.empty()) {
        return true;
    }
    return norm_actual == norm_expected ||
           norm_actual.find(norm_expected) != std::string::npos ||
           norm_expected.find(norm_actual) != std::string::npos;
}

std::string url_encode(std::string_view input) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size() * 3);
    for (char ch : input) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if ((u >= 'A' && u <= 'Z') ||
            (u >= 'a' && u <= 'z') ||
            (u >= '0' && u <= '9') ||
            u == '-' || u == '_' || u == '.' || u == '~') {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[(u >> 4) & 0x0Fu]);
            out.push_back(kHex[u & 0x0Fu]);
        }
    }
    return out;
}

std::string json_string_field(const json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return {};
}

std::string classify_collection_type(const json& item, std::string_view title) {
    if (ends_with_icase(title, " - single")) {
        return "Single";
    }
    if (ends_with_icase(title, " - ep")) {
        return "EP";
    }
    const auto tc_it = item.find("trackCount");
    if (tc_it != item.end() && tc_it->is_number_integer()) {
        const std::int64_t tracks = tc_it->get<std::int64_t>();
        if (tracks >= 1 && tracks <= 3) {
            return "Single";
        }
        if (tracks >= 4 && tracks <= 6) {
            return "EP";
        }
    }
    const std::string raw_type = trim_ascii(json_string_field(item, "collectionType"));
    if (!raw_type.empty()) {
        return raw_type;
    }
    return "Album";
}

void sort_releases_newest_first(std::vector<ReleaseItem>& items) {
    std::sort(items.begin(), items.end(), [](const ReleaseItem& a, const ReleaseItem& b) {
        if (a.release_date_iso != b.release_date_iso) {
            return a.release_date_iso > b.release_date_iso;
        }
        if (a.artist != b.artist) {
            return a.artist < b.artist;
        }
        return a.title < b.title;
    });
}

} // namespace

std::vector<ReleaseItem> parse_itunes_releases_json(
    std::string_view artist_name,
    std::string_view json_body,
    std::int64_t fetched_at_unix) {
    std::vector<ReleaseItem> out;
    if (json_body.empty()) {
        return out;
    }

    const json parsed = json::parse(json_body.begin(), json_body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return out;
    }

    const auto results_it = parsed.find("results");
    if (results_it == parsed.end() || !results_it->is_array()) {
        return out;
    }

    const std::string fallback_artist = trim_ascii(artist_name);
    std::unordered_set<std::string> seen;

    for (const auto& entry : *results_it) {
        if (!entry.is_object()) {
            continue;
        }

        const std::string wrapper = json_string_field(entry, "wrapperType");
        if (!wrapper.empty() && wrapper != "collection") {
            continue;
        }

        const std::string title = trim_ascii(json_string_field(entry, "collectionName"));
        const std::string release_date = trim_ascii(json_string_field(entry, "releaseDate"));
        if (title.empty() || release_date.empty()) {
            continue;
        }

        std::string artist = trim_ascii(json_string_field(entry, "artistName"));
        if (artist.empty()) {
            artist = fallback_artist;
        }
        if (!artist_matches(fallback_artist, artist)) {
            continue;
        }

        std::string artwork = trim_ascii(json_string_field(entry, "artworkUrl600"));
        if (artwork.empty()) {
            artwork = trim_ascii(json_string_field(entry, "artworkUrl100"));
        }
        if (artwork.empty()) {
            artwork = trim_ascii(json_string_field(entry, "artworkUrl60"));
        }

        std::string store_url = trim_ascii(json_string_field(entry, "collectionViewUrl"));
        if (store_url.empty()) {
            store_url = trim_ascii(json_string_field(entry, "artistViewUrl"));
        }

        std::string dedupe_key = normalize_key(artist);
        dedupe_key.push_back('\x1F');
        dedupe_key += normalize_key(title);
        dedupe_key.push_back('\x1F');
        dedupe_key += release_date;
        if (!seen.insert(dedupe_key).second) {
            continue;
        }

        out.push_back(ReleaseItem{
            .artist = std::move(artist),
            .title = title,
            .collection_type = classify_collection_type(entry, title),
            .release_date_iso = release_date,
            .artwork_url = std::move(artwork),
            .store_url = std::move(store_url),
            .fetched_at_unix = fetched_at_unix,
        });
    }

    sort_releases_newest_first(out);
    return out;
}

std::string ListeningStatsStore::default_db_path() {
    std::filesystem::path base;
#ifdef _WIN32
    char* raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, "USERPROFILE") == 0 && raw != nullptr) {
        if (raw[0] != '\0') {
            base = std::filesystem::path(raw);
        }
        std::free(raw);
    }
#else
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        base = std::filesystem::path(home);
    }
#endif
    if (base.empty()) {
        std::error_code ec;
        base = std::filesystem::temp_directory_path(ec);
    }
    return (base / ".betteram" / "listening_stats.db").string();
}

ListeningStatsStore::~ListeningStatsStore() {
    close();
}

bool ListeningStatsStore::open(const std::string& path, std::string* error_out) {
    close();

    const std::string target = path.empty() ? default_db_path() : path;
    if (target != ":memory:" && target.rfind("file:", 0) != 0) {
        std::error_code ec;
        const std::filesystem::path fs_path(target);
        if (fs_path.has_parent_path()) {
            std::filesystem::create_directories(fs_path.parent_path(), ec);
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const int rc = sqlite3_open_v2(
        target.c_str(),
        &db_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);
    if (rc != SQLITE_OK) {
        if (error_out != nullptr) {
            *error_out = db_ != nullptr ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
        }
        if (db_ != nullptr) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        return false;
    }

    if (!exec_sql_locked("PRAGMA foreign_keys = ON;", error_out) ||
        !exec_sql_locked("PRAGMA busy_timeout = 5000;", error_out)) {
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }

    // Prefer WAL mode; fall back to DELETE only if WAL is disallowed by sandbox ACLs.
    if (!exec_sql_locked("PRAGMA journal_mode = WAL;")) {
        if (!exec_sql_locked("PRAGMA journal_mode = DELETE;", error_out)) {
            sqlite3_close(db_);
            db_ = nullptr;
            return false;
        }
    }

    if (!exec_sql_locked("PRAGMA synchronous = NORMAL;", error_out) ||
        !apply_migrations_locked(error_out)) {
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }

    return true;
}

void ListeningStatsStore::close() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ != nullptr) {
        if (session_.active) {
            static_cast<void>(finalize_session_locked());
        }
        sqlite3_close(db_);
        db_ = nullptr;
    }
    session_ = ActiveSession{};
}

bool ListeningStatsStore::is_open() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return db_ != nullptr;
}

int ListeningStatsStore::schema_version() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return schema_version_locked();
}

int ListeningStatsStore::schema_version_locked() const {
    if (db_ == nullptr) {
        return 0;
    }
    StmtGuard g;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT COALESCE(MAX(version), 0) FROM schema_migrations;",
            -1,
            &g.stmt,
            nullptr) != SQLITE_OK) {
        return 0;
    }
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return sqlite3_column_int(g.stmt, 0);
    }
    return 0;
}

bool ListeningStatsStore::exec_sql_locked(const char* sql, std::string* error_out) {
    if (db_ == nullptr) {
        return false;
    }
    char* err = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        if (error_out != nullptr && err != nullptr) {
            *error_out = err;
        }
        if (err != nullptr) {
            sqlite3_free(err);
        }
        return false;
    }
    return true;
}

bool ListeningStatsStore::apply_migrations_locked(std::string* error_out) {
    if (!exec_sql_locked(
            "CREATE TABLE IF NOT EXISTS schema_migrations ("
            "  version INTEGER PRIMARY KEY,"
            "  applied_at INTEGER NOT NULL"
            ");",
            error_out)) {
        return false;
    }

    const int current = schema_version_locked();
    if (current < 1) {
        const char* v1_sql = R"SQL(
BEGIN IMMEDIATE;

CREATE TABLE IF NOT EXISTS play_events (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    started_at_unix INTEGER NOT NULL,
    ended_at_unix INTEGER NOT NULL,
    title TEXT NOT NULL,
    artist TEXT NOT NULL,
    album TEXT NOT NULL,
    duration_sec REAL NOT NULL DEFAULT 0.0,
    listened_sec REAL NOT NULL DEFAULT 0.0,
    is_lossless INTEGER NOT NULL DEFAULT 0,
    is_atmos INTEGER NOT NULL DEFAULT 0,
    sample_rate_hz INTEGER NOT NULL DEFAULT 0,
    bpm REAL NOT NULL DEFAULT 0.0
);

CREATE INDEX IF NOT EXISTS idx_play_events_started_at ON play_events(started_at_unix DESC);
CREATE INDEX IF NOT EXISTS idx_play_events_artist ON play_events(artist);
CREATE INDEX IF NOT EXISTS idx_play_events_album ON play_events(album, artist);

CREATE TABLE IF NOT EXISTS cached_releases (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    artist TEXT NOT NULL,
    title TEXT NOT NULL,
    collection_type TEXT NOT NULL DEFAULT 'Album',
    release_date_iso TEXT NOT NULL,
    artwork_url TEXT NOT NULL DEFAULT '',
    store_url TEXT NOT NULL DEFAULT '',
    fetched_at_unix INTEGER NOT NULL DEFAULT 0,
    UNIQUE(artist, title, release_date_iso)
);

CREATE INDEX IF NOT EXISTS idx_cached_releases_date ON cached_releases(release_date_iso DESC);
CREATE INDEX IF NOT EXISTS idx_cached_releases_artist ON cached_releases(artist);

CREATE TABLE IF NOT EXISTS release_fetch_log (
    artist_key TEXT PRIMARY KEY,
    fetched_at_unix INTEGER NOT NULL DEFAULT 0
);

INSERT INTO schema_migrations (version, applied_at) VALUES (1, strftime('%s', 'now'));
COMMIT;
)SQL";
        if (!exec_sql_locked(v1_sql, error_out)) {
            static_cast<void>(exec_sql_locked("ROLLBACK;"));
            return false;
        }
    }

    return true;
}

std::int64_t ListeningStatsStore::insert_play_locked(const PlayEvent& ev) {
    if (db_ == nullptr) {
        return 0;
    }
    StmtGuard g;
    const char* sql =
        "INSERT INTO play_events "
        "(started_at_unix, ended_at_unix, title, artist, album, duration_sec, "
        " listened_sec, is_lossless, is_atmos, sample_rate_hz, bpm) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return 0;
    }

    const std::int64_t ended = ev.ended_at_unix >= ev.started_at_unix
                                   ? ev.ended_at_unix
                                   : ev.started_at_unix + static_cast<std::int64_t>(std::llround(std::max(0.0, ev.listened_sec)));

    sqlite3_bind_int64(g.stmt, 1, ev.started_at_unix);
    sqlite3_bind_int64(g.stmt, 2, ended);
    bind_text(g.stmt, 3, ev.title);
    bind_text(g.stmt, 4, ev.artist);
    bind_text(g.stmt, 5, ev.album);
    sqlite3_bind_double(g.stmt, 6, std::max(0.0, ev.duration_sec));
    sqlite3_bind_double(g.stmt, 7, std::max(0.0, ev.listened_sec));
    sqlite3_bind_int(g.stmt, 8, ev.is_lossless ? 1 : 0);
    sqlite3_bind_int(g.stmt, 9, ev.is_atmos ? 1 : 0);
    sqlite3_bind_int(g.stmt, 10, static_cast<int>(ev.sample_rate_hz));
    sqlite3_bind_double(g.stmt, 11, std::max(0.0, ev.bpm));

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        return 0;
    }
    return sqlite3_last_insert_rowid(db_);
}

bool ListeningStatsStore::update_play_locked(std::int64_t row_id, const ActiveSession& session) {
    if (db_ == nullptr || row_id <= 0) {
        return false;
    }
    StmtGuard g;
    const char* sql =
        "UPDATE play_events SET "
        "ended_at_unix = ?1, album = ?2, duration_sec = ?3, listened_sec = ?4, "
        "is_lossless = ?5, is_atmos = ?6, sample_rate_hz = ?7, bpm = ?8 "
        "WHERE id = ?9;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return false;
    }

    const std::int64_t ended = std::max(session.started_at_unix, session.last_tick_unix);
    sqlite3_bind_int64(g.stmt, 1, ended);
    bind_text(g.stmt, 2, session.album);
    sqlite3_bind_double(g.stmt, 3, std::max(0.0, session.duration_sec));
    sqlite3_bind_double(g.stmt, 4, std::max(0.0, session.accumulated_sec));
    sqlite3_bind_int(g.stmt, 5, session.is_lossless ? 1 : 0);
    sqlite3_bind_int(g.stmt, 6, session.is_atmos ? 1 : 0);
    sqlite3_bind_int(g.stmt, 7, static_cast<int>(session.sample_rate_hz));
    sqlite3_bind_double(g.stmt, 8, std::max(0.0, session.bpm));
    sqlite3_bind_int64(g.stmt, 9, row_id);

    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

bool ListeningStatsStore::finalize_session_locked() {
    if (!session_.active || db_ == nullptr) {
        return false;
    }

    if (session_.committed_row_id > 0) {
        static_cast<void>(update_play_locked(session_.committed_row_id, session_));
        return false;
    }

    if (session_.accumulated_sec >= kMinPlaySeconds) {
        const PlayEvent ev{
            .started_at_unix = session_.started_at_unix,
            .ended_at_unix = std::max(session_.started_at_unix, session_.last_tick_unix),
            .title = session_.title,
            .artist = session_.artist,
            .album = session_.album,
            .duration_sec = session_.duration_sec,
            .listened_sec = session_.accumulated_sec,
            .is_lossless = session_.is_lossless,
            .is_atmos = session_.is_atmos,
            .sample_rate_hz = session_.sample_rate_hz,
            .bpm = session_.bpm,
        };
        const std::int64_t row_id = insert_play_locked(ev);
        if (row_id > 0) {
            session_.committed_row_id = row_id;
            session_.last_persisted_sec = session_.accumulated_sec;
            return true;
        }
    }

    return false;
}

bool ListeningStatsStore::on_playback_tick(const PlayTick& tick) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t now = resolve_now(tick.now_unix);
    const std::string title_trimmed = trim_ascii(tick.title);
    if (title_trimmed.empty()) {
        bool committed = false;
        if (session_.active) {
            committed = finalize_session_locked();
            session_ = ActiveSession{};
        }
        return committed;
    }

    const std::string artist_trimmed = trim_ascii(tick.artist);
    const std::string album_trimmed = trim_ascii(tick.album);
    const std::string key = make_track_key(title_trimmed, artist_trimmed);

    bool newly_committed = false;

    const bool is_replay = session_.active &&
                           session_.track_key == key &&
                           session_.last_position_sec >= kMinPlaySeconds &&
                           tick.position_sec >= 0.0 &&
                           tick.position_sec < 5.0 &&
                           (tick.position_sec + 10.0) < session_.last_position_sec;

    if (!session_.active || session_.track_key != key || is_replay) {
        if (session_.active) {
            if (session_.was_playing) {
                double switch_dt = 0.0;
                if (tick.elapsed_sec >= 0.0) {
                    switch_dt = std::min(tick.elapsed_sec, kMaxTrackSwitchDt);
                } else if (now > session_.last_tick_unix) {
                    switch_dt = std::min(static_cast<double>(now - session_.last_tick_unix), kMaxTrackSwitchDt);
                }
                session_.accumulated_sec += switch_dt;
                if (now > session_.last_tick_unix) {
                    session_.last_tick_unix = now;
                }
            }
            if (finalize_session_locked()) {
                newly_committed = true;
            }
        }

        session_ = ActiveSession{};
        session_.active = true;
        session_.track_key = key;
        session_.title = title_trimmed;
        session_.artist = artist_trimmed;
        session_.album = album_trimmed;
        session_.duration_sec = std::max(0.0, tick.duration_sec);
        session_.last_position_sec = std::max(0.0, tick.position_sec);
        session_.accumulated_sec = 0.0;
        session_.last_persisted_sec = 0.0;
        session_.started_at_unix = now;
        session_.last_tick_unix = now;
        session_.was_playing = tick.is_playing;
        session_.has_started_playing = tick.is_playing;
        session_.is_lossless = tick.is_lossless;
        session_.is_atmos = tick.is_atmos;
        session_.sample_rate_hz = tick.sample_rate_hz;
        session_.bpm = tick.bpm;
        session_.committed_row_id = 0;
        return newly_committed;
    }

    double dt = 0.0;
    if (tick.elapsed_sec >= 0.0) {
        dt = tick.elapsed_sec;
    } else if (now > session_.last_tick_unix) {
        dt = std::min(static_cast<double>(now - session_.last_tick_unix), kMaxSameTrackTickDt);
    }

    if (tick.is_playing && !session_.has_started_playing) {
        session_.started_at_unix = now;
        session_.has_started_playing = true;
    }

    if (session_.was_playing && dt > 0.0) {
        session_.accumulated_sec += dt;
    }

    if (!album_trimmed.empty() && session_.album.empty()) {
        session_.album = album_trimmed;
    }
    if (tick.duration_sec > 0.0 && session_.duration_sec <= 0.0) {
        session_.duration_sec = tick.duration_sec;
    }
    if (tick.is_lossless) {
        session_.is_lossless = true;
    }
    if (tick.is_atmos) {
        session_.is_atmos = true;
    }
    if (tick.sample_rate_hz > 0) {
        session_.sample_rate_hz = tick.sample_rate_hz;
    }
    if (tick.bpm > 0.0) {
        session_.bpm = tick.bpm;
    }

    session_.last_position_sec = std::max(0.0, tick.position_sec);
    if (now >= session_.last_tick_unix) {
        session_.last_tick_unix = now;
    }
    const bool just_paused = session_.was_playing && !tick.is_playing;
    session_.was_playing = tick.is_playing;

    if (db_ != nullptr) {
        if (session_.committed_row_id == 0 && session_.accumulated_sec >= kMinPlaySeconds) {
            const PlayEvent ev{
                .started_at_unix = session_.started_at_unix,
                .ended_at_unix = std::max(session_.started_at_unix, session_.last_tick_unix),
                .title = session_.title,
                .artist = session_.artist,
                .album = session_.album,
                .duration_sec = session_.duration_sec,
                .listened_sec = session_.accumulated_sec,
                .is_lossless = session_.is_lossless,
                .is_atmos = session_.is_atmos,
                .sample_rate_hz = session_.sample_rate_hz,
                .bpm = session_.bpm,
            };
            const std::int64_t row_id = insert_play_locked(ev);
            if (row_id > 0) {
                session_.committed_row_id = row_id;
                session_.last_persisted_sec = session_.accumulated_sec;
                newly_committed = true;
            }
        } else if (session_.committed_row_id > 0 &&
                   (just_paused || (session_.accumulated_sec - session_.last_persisted_sec) >= kPeriodicUpdateSec)) {
            if (update_play_locked(session_.committed_row_id, session_)) {
                session_.last_persisted_sec = session_.accumulated_sec;
            }
        }
    }

    return newly_committed;
}

bool ListeningStatsStore::flush_active_session() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_.active) {
        return false;
    }
    const bool newly_committed = finalize_session_locked();
    session_ = ActiveSession{};
    return newly_committed;
}

bool ListeningStatsStore::record_play(const PlayEvent& ev) {
    std::lock_guard<std::mutex> lock(mutex_);
    return insert_play_locked(ev) > 0;
}

StatsSummary ListeningStatsStore::query_summary(StatsRange range, std::int64_t now_unix) const {
    StatsSummary summary{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return summary;
    }

    const std::int64_t effective_now = resolve_now(now_unix);
    const std::int64_t min_started = range_min_started_at(range, effective_now);

    // 1. Headline totals & quality percentages
    {
        StmtGuard g;
        const char* sql =
            "SELECT "
            "  COUNT(*), "
            "  COALESCE(SUM(listened_sec), 0.0), "
            "  COALESCE(SUM(CASE WHEN is_lossless != 0 THEN 1 ELSE 0 END), 0), "
            "  COALESCE(SUM(CASE WHEN is_atmos != 0 THEN 1 ELSE 0 END), 0), "
            "  COUNT(DISTINCT CASE WHEN TRIM(artist) != '' THEN LOWER(TRIM(artist)) END), "
            "  COUNT(DISTINCT CASE WHEN TRIM(title) != '' THEN LOWER(TRIM(title)) || char(31) || LOWER(TRIM(artist)) END) "
            "FROM play_events "
            "WHERE started_at_unix >= ?1;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(g.stmt, 1, min_started);
            if (sqlite3_step(g.stmt) == SQLITE_ROW) {
                summary.total_plays = sqlite3_column_int64(g.stmt, 0);
                summary.total_listened_seconds = sqlite3_column_double(g.stmt, 1);
                const std::int64_t lossless_plays = sqlite3_column_int64(g.stmt, 2);
                const std::int64_t atmos_plays = sqlite3_column_int64(g.stmt, 3);
                summary.unique_artists = sqlite3_column_int64(g.stmt, 4);
                summary.unique_tracks = sqlite3_column_int64(g.stmt, 5);
                if (summary.total_plays > 0) {
                    const double denom = static_cast<double>(summary.total_plays);
                    summary.lossless_percent = 100.0 * static_cast<double>(lossless_plays) / denom;
                    summary.atmos_percent = 100.0 * static_cast<double>(atmos_plays) / denom;
                }
            }
        }
    }

    if (summary.total_plays == 0) {
        return summary;
    }

    // 2. Local hourly activity, peak hour, and listening day streaks
    {
        StmtGuard g;
        const char* sql =
            "SELECT started_at_unix FROM play_events "
            "WHERE started_at_unix >= ?1 ORDER BY started_at_unix ASC;";
        std::vector<std::int64_t> active_days;
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(g.stmt, 1, min_started);
            while (sqlite3_step(g.stmt) == SQLITE_ROW) {
                const std::int64_t ts = sqlite3_column_int64(g.stmt, 0);
                const int hr = local_hour(ts);
                summary.hourly_activity[static_cast<std::size_t>(hr)] += 1;
                active_days.push_back(local_day_number(ts));
            }
        }

        std::int64_t peak_count = 0;
        for (int h = 0; h < 24; ++h) {
            const std::int64_t count = summary.hourly_activity[static_cast<std::size_t>(h)];
            if (count > peak_count) {
                peak_count = count;
                summary.peak_hour_local = h;
            }
        }

        if (!active_days.empty()) {
            std::sort(active_days.begin(), active_days.end());
            active_days.erase(std::unique(active_days.begin(), active_days.end()), active_days.end());

            int run = 1;
            int best = 1;
            for (std::size_t i = 1; i < active_days.size(); ++i) {
                if (active_days[i] == active_days[i - 1] + 1) {
                    ++run;
                    if (run > best) {
                        best = run;
                    }
                } else {
                    run = 1;
                }
            }
            summary.longest_day_streak = best;

            const std::int64_t today_day = local_day_number(effective_now);
            const std::int64_t last_day = active_days.back();
            if (last_day == today_day || last_day == today_day - 1) {
                int curr = 1;
                for (std::size_t i = active_days.size() - 1; i > 0; --i) {
                    if (active_days[i] == active_days[i - 1] + 1) {
                        ++curr;
                    } else {
                        break;
                    }
                }
                summary.current_day_streak = curr;
            }
        }
    }

    // 3. Top artists (up to 10)
    {
        StmtGuard g;
        const char* sql =
            "SELECT MIN(TRIM(artist)) AS name, COUNT(*) AS plays, COALESCE(SUM(listened_sec), 0.0) AS sec "
            "FROM play_events "
            "WHERE started_at_unix >= ?1 AND TRIM(artist) != '' "
            "GROUP BY LOWER(TRIM(artist)) "
            "ORDER BY plays DESC, sec DESC, name ASC "
            "LIMIT 10;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(g.stmt, 1, min_started);
            while (sqlite3_step(g.stmt) == SQLITE_ROW) {
                summary.top_artists.push_back(TopArtistStat{
                    .name = col_text(g.stmt, 0),
                    .play_count = sqlite3_column_int64(g.stmt, 1),
                    .listened_seconds = sqlite3_column_double(g.stmt, 2),
                });
            }
        }
    }

    // 4. Top tracks (up to 10)
    {
        StmtGuard g;
        const char* sql =
            "SELECT MIN(TRIM(title)) AS title, MIN(TRIM(artist)) AS artist, MAX(TRIM(album)) AS album, "
            "       COUNT(*) AS plays, COALESCE(SUM(listened_sec), 0.0) AS sec "
            "FROM play_events "
            "WHERE started_at_unix >= ?1 AND TRIM(title) != '' "
            "GROUP BY LOWER(TRIM(title)), LOWER(TRIM(artist)) "
            "ORDER BY plays DESC, sec DESC, title ASC "
            "LIMIT 10;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(g.stmt, 1, min_started);
            while (sqlite3_step(g.stmt) == SQLITE_ROW) {
                summary.top_tracks.push_back(TopTrackStat{
                    .title = col_text(g.stmt, 0),
                    .artist = col_text(g.stmt, 1),
                    .album = col_text(g.stmt, 2),
                    .play_count = sqlite3_column_int64(g.stmt, 3),
                    .listened_seconds = sqlite3_column_double(g.stmt, 4),
                });
            }
        }
    }

    // 5. Top albums (up to 10)
    {
        StmtGuard g;
        const char* sql =
            "SELECT MIN(TRIM(album)) AS album, MIN(TRIM(artist)) AS artist, "
            "       COUNT(*) AS plays, COALESCE(SUM(listened_sec), 0.0) AS sec "
            "FROM play_events "
            "WHERE started_at_unix >= ?1 AND TRIM(album) != '' "
            "GROUP BY LOWER(TRIM(album)), LOWER(TRIM(artist)) "
            "ORDER BY plays DESC, sec DESC, album ASC "
            "LIMIT 10;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(g.stmt, 1, min_started);
            while (sqlite3_step(g.stmt) == SQLITE_ROW) {
                summary.top_albums.push_back(TopAlbumStat{
                    .album = col_text(g.stmt, 0),
                    .artist = col_text(g.stmt, 1),
                    .play_count = sqlite3_column_int64(g.stmt, 2),
                    .listened_seconds = sqlite3_column_double(g.stmt, 3),
                });
            }
        }
    }

    // 6. Recent plays (up to 15)
    {
        StmtGuard g;
        const char* sql =
            "SELECT title, artist, album, started_at_unix, listened_sec "
            "FROM play_events "
            "WHERE started_at_unix >= ?1 "
            "ORDER BY started_at_unix DESC, id DESC "
            "LIMIT 15;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(g.stmt, 1, min_started);
            while (sqlite3_step(g.stmt) == SQLITE_ROW) {
                summary.recent_plays.push_back(RecentPlayStat{
                    .title = col_text(g.stmt, 0),
                    .artist = col_text(g.stmt, 1),
                    .album = col_text(g.stmt, 2),
                    .started_at_unix = sqlite3_column_int64(g.stmt, 3),
                    .listened_sec = sqlite3_column_double(g.stmt, 4),
                });
            }
        }
    }

    return summary;
}

std::vector<std::string> ListeningStatsStore::top_artist_names(
    StatsRange range,
    int limit,
    std::int64_t now_unix) const {
    std::vector<std::string> names;
    if (limit <= 0) {
        return names;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return names;
    }

    const std::int64_t effective_now = resolve_now(now_unix);
    const std::int64_t min_started = range_min_started_at(range, effective_now);

    StmtGuard g;
    const char* sql =
        "SELECT MIN(TRIM(artist)) AS name, COUNT(*) AS plays, COALESCE(SUM(listened_sec), 0.0) AS sec "
        "FROM play_events "
        "WHERE started_at_unix >= ?1 AND TRIM(artist) != '' "
        "GROUP BY LOWER(TRIM(artist)) "
        "ORDER BY plays DESC, sec DESC, name ASC "
        "LIMIT ?2;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return names;
    }
    sqlite3_bind_int64(g.stmt, 1, min_started);
    sqlite3_bind_int(g.stmt, 2, limit);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        names.push_back(col_text(g.stmt, 0));
    }
    return names;
}

bool ListeningStatsStore::upsert_cached_releases(const std::vector<ReleaseItem>& releases) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }
    if (releases.empty()) {
        return true;
    }

    if (!exec_sql_locked("BEGIN IMMEDIATE;")) {
        return false;
    }

    StmtGuard g;
    const char* sql =
        "INSERT INTO cached_releases "
        "(artist, title, collection_type, release_date_iso, artwork_url, store_url, fetched_at_unix) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) "
        "ON CONFLICT(artist, title, release_date_iso) DO UPDATE SET "
        "  collection_type = excluded.collection_type, "
        "  artwork_url = CASE WHEN excluded.artwork_url != '' THEN excluded.artwork_url ELSE cached_releases.artwork_url END, "
        "  store_url = CASE WHEN excluded.store_url != '' THEN excluded.store_url ELSE cached_releases.store_url END, "
        "  fetched_at_unix = excluded.fetched_at_unix;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        static_cast<void>(exec_sql_locked("ROLLBACK;"));
        return false;
    }

    bool ok = true;
    for (const auto& item : releases) {
        if (item.title.empty() || item.release_date_iso.empty()) {
            continue;
        }
        sqlite3_reset(g.stmt);
        sqlite3_clear_bindings(g.stmt);
        bind_text(g.stmt, 1, item.artist);
        bind_text(g.stmt, 2, item.title);
        bind_text(g.stmt, 3, item.collection_type.empty() ? std::string_view("Album") : std::string_view(item.collection_type));
        bind_text(g.stmt, 4, item.release_date_iso);
        bind_text(g.stmt, 5, item.artwork_url);
        bind_text(g.stmt, 6, item.store_url);
        sqlite3_bind_int64(g.stmt, 7, item.fetched_at_unix);
        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            ok = false;
            break;
        }
    }

    if (ok && exec_sql_locked("COMMIT;")) {
        return true;
    }
    static_cast<void>(exec_sql_locked("ROLLBACK;"));
    return false;
}

bool ListeningStatsStore::mark_artist_releases_fetched(std::string_view artist, std::int64_t fetched_at_unix) {
    const std::string key = normalize_key(artist);
    if (key.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }

    StmtGuard g;
    const char* sql =
        "INSERT INTO release_fetch_log (artist_key, fetched_at_unix) VALUES (?1, ?2) "
        "ON CONFLICT(artist_key) DO UPDATE SET fetched_at_unix = excluded.fetched_at_unix;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    bind_text(g.stmt, 1, key);
    sqlite3_bind_int64(g.stmt, 2, resolve_now(fetched_at_unix));
    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

bool ListeningStatsStore::is_artist_cache_fresh(
    std::string_view artist,
    std::int64_t now_unix,
    std::int64_t ttl_seconds) const {
    const std::string key = normalize_key(artist);
    if (key.empty() || ttl_seconds <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }

    const std::int64_t effective_now = resolve_now(now_unix);
    std::int64_t latest_fetch = 0;

    {
        StmtGuard g;
        const char* sql = "SELECT fetched_at_unix FROM release_fetch_log WHERE artist_key = ?1;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            bind_text(g.stmt, 1, key);
            if (sqlite3_step(g.stmt) == SQLITE_ROW) {
                latest_fetch = std::max(latest_fetch, sqlite3_column_int64(g.stmt, 0));
            }
        }
    }

    {
        StmtGuard g;
        const char* sql =
            "SELECT COALESCE(MAX(fetched_at_unix), 0) FROM cached_releases "
            "WHERE LOWER(TRIM(artist)) = ?1;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            bind_text(g.stmt, 1, key);
            if (sqlite3_step(g.stmt) == SQLITE_ROW) {
                latest_fetch = std::max(latest_fetch, sqlite3_column_int64(g.stmt, 0));
            }
        }
    }

    return latest_fetch > 0 && (effective_now - latest_fetch) < ttl_seconds;
}

std::vector<ReleaseItem> ListeningStatsStore::get_cached_releases(int limit) const {
    std::vector<ReleaseItem> out;
    if (limit <= 0) {
        return out;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return out;
    }

    StmtGuard g;
    const char* sql =
        "SELECT artist, title, collection_type, release_date_iso, artwork_url, store_url, fetched_at_unix "
        "FROM cached_releases "
        "ORDER BY release_date_iso DESC, artist ASC, title ASC "
        "LIMIT ?1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    sqlite3_bind_int(g.stmt, 1, limit);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        out.push_back(ReleaseItem{
            .artist = col_text(g.stmt, 0),
            .title = col_text(g.stmt, 1),
            .collection_type = col_text(g.stmt, 2),
            .release_date_iso = col_text(g.stmt, 3),
            .artwork_url = col_text(g.stmt, 4),
            .store_url = col_text(g.stmt, 5),
            .fetched_at_unix = sqlite3_column_int64(g.stmt, 6),
        });
    }
    return out;
}

std::vector<ReleaseItem> ListeningStatsStore::get_cached_releases_for_artist(
    std::string_view artist,
    int limit) const {
    std::vector<ReleaseItem> out;
    const std::string key = normalize_key(artist);
    if (key.empty() || limit <= 0) {
        return out;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return out;
    }

    StmtGuard g;
    const char* sql =
        "SELECT artist, title, collection_type, release_date_iso, artwork_url, store_url, fetched_at_unix "
        "FROM cached_releases "
        "WHERE LOWER(TRIM(artist)) = ?1 "
        "ORDER BY release_date_iso DESC, title ASC "
        "LIMIT ?2;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    bind_text(g.stmt, 1, key);
    sqlite3_bind_int(g.stmt, 2, limit);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        out.push_back(ReleaseItem{
            .artist = col_text(g.stmt, 0),
            .title = col_text(g.stmt, 1),
            .collection_type = col_text(g.stmt, 2),
            .release_date_iso = col_text(g.stmt, 3),
            .artwork_url = col_text(g.stmt, 4),
            .store_url = col_text(g.stmt, 5),
            .fetched_at_unix = sqlite3_column_int64(g.stmt, 6),
        });
    }
    return out;
}

void ListeningStatsStore::prune_expired_releases(std::int64_t now_unix, std::int64_t max_age_seconds) {
    if (max_age_seconds <= 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return;
    }
    const std::int64_t cutoff = resolve_now(now_unix) - max_age_seconds;

    {
        StmtGuard g;
        const char* sql = "DELETE FROM cached_releases WHERE fetched_at_unix > 0 AND fetched_at_unix < ?1;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(g.stmt, 1, cutoff);
            static_cast<void>(sqlite3_step(g.stmt));
        }
    }
    {
        StmtGuard g;
        const char* sql = "DELETE FROM release_fetch_log WHERE fetched_at_unix > 0 AND fetched_at_unix < ?1;";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(g.stmt, 1, cutoff);
            static_cast<void>(sqlite3_step(g.stmt));
        }
    }
}

NewReleaseRadar::NewReleaseRadar(ListeningStatsStore& store, std::int64_t ttl_seconds) noexcept
    : store_(&store), ttl_seconds_(ttl_seconds > 0 ? ttl_seconds : kDefaultTtlSeconds) {}

std::string NewReleaseRadar::build_itunes_search_url(std::string_view artist_name, int limit) {
    const int clamped_limit = std::clamp(limit, 1, 200);
    std::string url = "https://itunes.apple.com/search?term=";
    url += url_encode(trim_ascii(artist_name));
    url += "&entity=album&attribute=artistTerm&limit=";
    url += std::to_string(clamped_limit);
    return url;
}

std::string NewReleaseRadar::upgrade_artwork_url(std::string_view url, int size_px) {
    const int clamped = std::clamp(size_px, 60, 3000);
    std::string out(url);
    const std::string replacement = "/" + std::to_string(clamped) + "x" + std::to_string(clamped) + "bb";
    for (const std::string_view needle : {"/100x100bb", "/60x60bb", "/30x30bb"}) {
        const std::size_t pos = out.rfind(needle);
        if (pos != std::string::npos) {
            out.replace(pos, needle.size(), replacement);
            break;
        }
    }
    return out;
}

std::vector<ReleaseItem> NewReleaseRadar::parse_itunes_releases_json(
    std::string_view artist_name,
    std::string_view json_body,
    std::int64_t fetched_at_unix) {
    return ::betteram::core::parse_itunes_releases_json(artist_name, json_body, fetched_at_unix);
}

std::vector<ReleaseItem> NewReleaseRadar::fetch_releases_with_http(
    const std::vector<std::string>& artists,
    const HttpGetFn& http_get,
    std::int64_t now_unix,
    bool force_refresh,
    int limit) {
    if (store_ == nullptr || !store_->is_open()) {
        return {};
    }

    const std::int64_t effective_now = resolve_now(now_unix);
    if (http_get) {
        std::unordered_set<std::string> seen_artists;
        for (const auto& artist : artists) {
            const std::string trimmed = trim_ascii(artist);
            const std::string norm = normalize_key(trimmed);
            if (norm.empty() || !seen_artists.insert(norm).second) {
                continue;
            }
            if (!force_refresh && store_->is_artist_cache_fresh(trimmed, effective_now, ttl_seconds_)) {
                continue;
            }

            const std::string url = build_itunes_search_url(trimmed);
            const std::optional<std::string> body = http_get(url);
            if (!body.has_value()) {
                continue;
            }

            const std::vector<ReleaseItem> parsed =
                parse_itunes_releases_json(trimmed, *body, effective_now);
            static_cast<void>(store_->upsert_cached_releases(parsed));
            static_cast<void>(store_->mark_artist_releases_fetched(trimmed, effective_now));
        }
    }

    return store_->get_cached_releases(limit);
}

std::vector<ReleaseItem> NewReleaseRadar::fetch_releases_for_top_artists(
    const HttpGetFn& http_get,
    StatsRange range,
    int top_artist_count,
    std::int64_t now_unix,
    bool force_refresh,
    int limit) {
    if (store_ == nullptr || !store_->is_open()) {
        return {};
    }
    const std::vector<std::string> artists = store_->top_artist_names(range, top_artist_count, now_unix);
    return fetch_releases_with_http(artists, http_get, now_unix, force_refresh, limit);
}

std::vector<ReleaseItem> NewReleaseRadar::cached_releases(int limit) const {
    if (store_ == nullptr || !store_->is_open()) {
        return {};
    }
    return store_->get_cached_releases(limit);
}

} // namespace betteram::core
