#include "betteram/core/state_store.hpp"

#include <sqlite3.h>

#include <cctype>
#include <utility>

namespace betteram::core {

namespace {

constexpr std::uint32_t kSafeModeThreshold = 2;

std::string normalize_key_part(std::string_view input) {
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

struct StmtGuard {
    sqlite3_stmt* stmt{nullptr};
    ~StmtGuard() {
        if (stmt) sqlite3_finalize(stmt);
    }
};

std::string col_text(sqlite3_stmt* stmt, int col) {
    const auto* raw = sqlite3_column_text(stmt, col);
    if (!raw) return {};
    const int bytes = sqlite3_column_bytes(stmt, col);
    return std::string(reinterpret_cast<const char*>(raw), static_cast<std::size_t>(bytes));
}

} // namespace

StateStore::~StateStore() {
    close();
}

StateStore::StateStore(StateStore&& other) noexcept : db_(std::exchange(other.db_, nullptr)) {}

StateStore& StateStore::operator=(StateStore&& other) noexcept {
    if (this != &other) {
        close();
        db_ = std::exchange(other.db_, nullptr);
    }
    return *this;
}

bool StateStore::open(const std::string& path, std::string* error_out) {
    close();
    const int rc = sqlite3_open_v2(
        path.c_str(),
        &db_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);
    if (rc != SQLITE_OK) {
        if (error_out) {
            *error_out = db_ ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
        }
        close();
        return false;
    }

    // Use DELETE rollback journal (not WAL) so Win32 host/CLI and MSIX packaged AppleMusic/AMPLibraryAgent
    // processes never collide on WAL -shm shared-memory ACLs / locks.
    if (!exec_sql("PRAGMA foreign_keys = ON;", error_out) ||
        !exec_sql("PRAGMA busy_timeout = 5000;", error_out) ||
        !exec_sql("PRAGMA journal_mode = DELETE;", error_out) ||
        !exec_sql("PRAGMA synchronous = NORMAL;", error_out)) {
        close();
        return false;
    }

    if (!apply_migrations(error_out)) {
        close();
        return false;
    }
    return true;
}

void StateStore::close() noexcept {
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool StateStore::exec_sql(const char* sql, std::string* error_out) {
    if (!db_) return false;
    char* err = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        if (error_out && err) *error_out = err;
        if (err) sqlite3_free(err);
        return false;
    }
    return true;
}

int StateStore::schema_version() const {
    if (!db_) return 0;
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, "SELECT COALESCE(MAX(version), 0) FROM schema_migrations;", -1, &g.stmt, nullptr) != SQLITE_OK) {
        return 0;
    }
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return sqlite3_column_int(g.stmt, 0);
    }
    return 0;
}

bool StateStore::apply_migrations(std::string* error_out) {
    if (!exec_sql(
            "CREATE TABLE IF NOT EXISTS schema_migrations ("
            "  version INTEGER PRIMARY KEY,"
            "  applied_at INTEGER NOT NULL"
            ");",
            error_out)) {
        return false;
    }

    const int current = schema_version();
    if (current < 1) {
        const char* v1_sql = R"SQL(
BEGIN IMMEDIATE;
CREATE TABLE IF NOT EXISTS settings (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL,
    updated_at INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS launch_health (
    id INTEGER PRIMARY KEY CHECK (id = 1),
    consecutive_unhealthy INTEGER NOT NULL DEFAULT 0,
    safe_mode_active INTEGER NOT NULL DEFAULT 0,
    last_launch_id TEXT NOT NULL DEFAULT '',
    last_status TEXT NOT NULL DEFAULT 'idle'
);
INSERT OR IGNORE INTO launch_health (id, consecutive_unhealthy, safe_mode_active, last_launch_id, last_status)
VALUES (1, 0, 0, '', 'idle');

CREATE TABLE IF NOT EXISTS packages (
    id TEXT PRIMARY KEY,
    kind TEXT NOT NULL,
    version TEXT NOT NULL,
    sha256_hex TEXT NOT NULL,
    enabled INTEGER NOT NULL DEFAULT 0,
    permissions_json TEXT NOT NULL DEFAULT '[]',
    installed_at INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS play_history (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    track_id TEXT NOT NULL,
    title TEXT NOT NULL,
    artist TEXT NOT NULL,
    album TEXT NOT NULL,
    duration_ms INTEGER NOT NULL,
    played_ms INTEGER NOT NULL,
    completed INTEGER NOT NULL,
    skipped_at_ms INTEGER,
    bpm REAL,
    camelot_key TEXT,
    lufs REAL,
    started_at INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_play_history_started_at ON play_history(started_at);
CREATE INDEX IF NOT EXISTS idx_play_history_track_id ON play_history(track_id);

INSERT INTO schema_migrations (version, applied_at) VALUES (1, strftime('%s', 'now'));
COMMIT;
)SQL";
        if (!exec_sql(v1_sql, error_out)) {
            static_cast<void>(exec_sql("ROLLBACK;"));
            return false;
        }
    }

    // Auto-migrate track_analysis cache table idempotently (keeps existing schema_version = 1 compatibility).
    const char* track_analysis_sql = R"SQL(
CREATE TABLE IF NOT EXISTS track_analysis (
    track_key TEXT PRIMARY KEY,
    bpm REAL NOT NULL DEFAULT 0.0,
    bpm_conf REAL NOT NULL DEFAULT 0.0,
    camelot_num INTEGER NOT NULL DEFAULT 0,
    camelot_letter TEXT NOT NULL DEFAULT '',
    key_conf REAL NOT NULL DEFAULT 0.0,
    intro_silence_sec REAL NOT NULL DEFAULT 0.0,
    first_beat_sec REAL NOT NULL DEFAULT 0.0,
    outro_drop_sec REAL NOT NULL DEFAULT 0.0,
    avg_lufs REAL NOT NULL DEFAULT -14.0,
    updated_at INTEGER NOT NULL DEFAULT 0,
    intro_lufs REAL NOT NULL DEFAULT -70.0,
    intro_vocal_presence REAL NOT NULL DEFAULT 0.0
);
)SQL";
    if (!exec_sql(track_analysis_sql, error_out)) {
        return false;
    }

    // Backfill newer intro_lufs / intro_vocal_presence columns on pre-existing betteram.db files.
    bool has_intro_lufs = false;
    bool has_intro_vocal = false;
    {
        StmtGuard info_guard;
        if (sqlite3_prepare_v2(db_, "PRAGMA table_info(track_analysis);", -1, &info_guard.stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(info_guard.stmt) == SQLITE_ROW) {
                const std::string col = col_text(info_guard.stmt, 1);
                if (col == "intro_lufs") has_intro_lufs = true;
                else if (col == "intro_vocal_presence") has_intro_vocal = true;
            }
        }
    }
    if (!has_intro_lufs) {
        if (!exec_sql("ALTER TABLE track_analysis ADD COLUMN intro_lufs REAL NOT NULL DEFAULT -70.0;", error_out)) {
            return false;
        }
    }
    if (!has_intro_vocal) {
        if (!exec_sql("ALTER TABLE track_analysis ADD COLUMN intro_vocal_presence REAL NOT NULL DEFAULT 0.0;", error_out)) {
            return false;
        }
    }

    return true;
}

bool StateStore::set_setting(std::string_view key, std::string_view value, std::int64_t now_unix) {
    if (!db_) return false;
    StmtGuard g;
    const char* sql =
        "INSERT INTO settings (key, value, updated_at) VALUES (?1, ?2, ?3) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(g.stmt, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 2, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(g.stmt, 3, now_unix);
    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

std::optional<std::string> StateStore::get_setting(std::string_view key) const {
    if (!db_) return std::nullopt;
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, "SELECT value FROM settings WHERE key = ?1;", -1, &g.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(g.stmt, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return col_text(g.stmt, 0);
    }
    return std::nullopt;
}

bool StateStore::delete_setting(std::string_view key) {
    if (!db_) return false;
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, "DELETE FROM settings WHERE key = ?1;", -1, &g.stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(g.stmt, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

LaunchHealthState StateStore::launch_health() const {
    LaunchHealthState st{};
    if (!db_) return st;
    StmtGuard g;
    const char* sql =
        "SELECT consecutive_unhealthy, safe_mode_active, last_launch_id, last_status "
        "FROM launch_health WHERE id = 1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return st;
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        st.consecutive_unhealthy = static_cast<std::uint32_t>(sqlite3_column_int(g.stmt, 0));
        st.safe_mode_active = sqlite3_column_int(g.stmt, 1) != 0;
        st.last_launch_id = col_text(g.stmt, 2);
        st.last_status = col_text(g.stmt, 3);
    }
    return st;
}

LaunchHealthState StateStore::begin_launch(std::string_view launch_id) {
    if (!db_) return {};
    if (!exec_sql("BEGIN IMMEDIATE;")) return {};

    LaunchHealthState st = launch_health();
    if (st.last_status == "pending") {
        // Prior launch never reported healthy or clean exit -> count as unhealthy strike.
        st.consecutive_unhealthy += 1;
        if (st.consecutive_unhealthy >= kSafeModeThreshold) {
            st.safe_mode_active = true;
        }
    }

    if (!st.safe_mode_active) {
        st.last_launch_id = std::string(launch_id);
        st.last_status = "pending";
    } else {
        st.last_launch_id = std::string(launch_id);
        st.last_status = "safe_mode_bypass";
    }

    StmtGuard g;
    const char* sql =
        "UPDATE launch_health SET consecutive_unhealthy = ?1, safe_mode_active = ?2, "
        "last_launch_id = ?3, last_status = ?4 WHERE id = 1;";
    bool ok = false;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(g.stmt, 1, static_cast<int>(st.consecutive_unhealthy));
        sqlite3_bind_int(g.stmt, 2, st.safe_mode_active ? 1 : 0);
        sqlite3_bind_text(g.stmt, 3, st.last_launch_id.data(), static_cast<int>(st.last_launch_id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(g.stmt, 4, st.last_status.data(), static_cast<int>(st.last_status.size()), SQLITE_TRANSIENT);
        ok = (sqlite3_step(g.stmt) == SQLITE_DONE);
    }

    if (ok && exec_sql("COMMIT;")) {
        return st;
    }
    static_cast<void>(exec_sql("ROLLBACK;"));
    return launch_health();
}

bool StateStore::mark_launch_healthy(std::string_view launch_id) {
    if (!db_) return false;
    StmtGuard g;
    const char* sql =
        "UPDATE launch_health SET consecutive_unhealthy = 0, safe_mode_active = 0, "
        "last_status = 'healthy' WHERE id = 1 AND last_launch_id = ?1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(g.stmt, 1, launch_id.data(), static_cast<int>(launch_id.size()), SQLITE_TRANSIENT);
    return sqlite3_step(g.stmt) == SQLITE_DONE && sqlite3_changes(db_) > 0;
}

bool StateStore::mark_clean_exit(std::string_view launch_id) {
    if (!db_) return false;
    StmtGuard g;
    const char* sql =
        "UPDATE launch_health SET consecutive_unhealthy = 0, last_status = 'clean_exit' "
        "WHERE id = 1 AND last_launch_id = ?1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(g.stmt, 1, launch_id.data(), static_cast<int>(launch_id.size()), SQLITE_TRANSIENT);
    return sqlite3_step(g.stmt) == SQLITE_DONE && sqlite3_changes(db_) > 0;
}

bool StateStore::reset_safe_mode() {
    return exec_sql(
        "UPDATE launch_health SET consecutive_unhealthy = 0, safe_mode_active = 0, "
        "last_status = 'idle' WHERE id = 1;");
}

bool StateStore::upsert_package(const InstalledPackage& pkg) {
    if (!db_) return false;
    StmtGuard g;
    const char* sql =
        "INSERT INTO packages (id, kind, version, sha256_hex, enabled, permissions_json, installed_at) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) "
        "ON CONFLICT(id) DO UPDATE SET "
        "kind = excluded.kind, version = excluded.version, sha256_hex = excluded.sha256_hex, "
        "enabled = excluded.enabled, permissions_json = excluded.permissions_json, "
        "installed_at = excluded.installed_at;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(g.stmt, 1, pkg.id.data(), static_cast<int>(pkg.id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 2, pkg.kind.data(), static_cast<int>(pkg.kind.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 3, pkg.version.data(), static_cast<int>(pkg.version.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 4, pkg.sha256_hex.data(), static_cast<int>(pkg.sha256_hex.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(g.stmt, 5, pkg.enabled ? 1 : 0);
    sqlite3_bind_text(g.stmt, 6, pkg.permissions_json.data(), static_cast<int>(pkg.permissions_json.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(g.stmt, 7, pkg.installed_at_unix);
    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

std::optional<InstalledPackage> StateStore::get_package(std::string_view id) const {
    if (!db_) return std::nullopt;
    StmtGuard g;
    const char* sql =
        "SELECT id, kind, version, sha256_hex, enabled, permissions_json, installed_at "
        "FROM packages WHERE id = ?1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_text(g.stmt, 1, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return InstalledPackage{
            .id = col_text(g.stmt, 0),
            .kind = col_text(g.stmt, 1),
            .version = col_text(g.stmt, 2),
            .sha256_hex = col_text(g.stmt, 3),
            .enabled = sqlite3_column_int(g.stmt, 4) != 0,
            .permissions_json = col_text(g.stmt, 5),
            .installed_at_unix = sqlite3_column_int64(g.stmt, 6),
        };
    }
    return std::nullopt;
}

std::vector<InstalledPackage> StateStore::list_packages() const {
    std::vector<InstalledPackage> out;
    if (!db_) return out;
    StmtGuard g;
    const char* sql =
        "SELECT id, kind, version, sha256_hex, enabled, permissions_json, installed_at "
        "FROM packages ORDER BY kind, id;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        out.push_back(InstalledPackage{
            .id = col_text(g.stmt, 0),
            .kind = col_text(g.stmt, 1),
            .version = col_text(g.stmt, 2),
            .sha256_hex = col_text(g.stmt, 3),
            .enabled = sqlite3_column_int(g.stmt, 4) != 0,
            .permissions_json = col_text(g.stmt, 5),
            .installed_at_unix = sqlite3_column_int64(g.stmt, 6),
        });
    }
    return out;
}

bool StateStore::remove_package(std::string_view id) {
    if (!db_) return false;
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, "DELETE FROM packages WHERE id = ?1;", -1, &g.stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(g.stmt, 1, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

bool StateStore::record_play(const PlayEvent& ev) {
    if (!db_) return false;
    StmtGuard g;
    const char* sql =
        "INSERT INTO play_history "
        "(track_id, title, artist, album, duration_ms, played_ms, completed, skipped_at_ms, bpm, camelot_key, lufs, started_at) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12);";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;

    sqlite3_bind_text(g.stmt, 1, ev.track_id.data(), static_cast<int>(ev.track_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 2, ev.title.data(), static_cast<int>(ev.title.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 3, ev.artist.data(), static_cast<int>(ev.artist.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(g.stmt, 4, ev.album.data(), static_cast<int>(ev.album.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(g.stmt, 5, ev.duration_ms);
    sqlite3_bind_int64(g.stmt, 6, ev.played_ms);
    sqlite3_bind_int(g.stmt, 7, ev.completed ? 1 : 0);

    if (ev.skipped_at_ms) sqlite3_bind_int64(g.stmt, 8, *ev.skipped_at_ms);
    else sqlite3_bind_null(g.stmt, 8);

    if (ev.bpm) sqlite3_bind_double(g.stmt, 9, *ev.bpm);
    else sqlite3_bind_null(g.stmt, 9);

    if (ev.camelot_key) {
        sqlite3_bind_text(g.stmt, 10, ev.camelot_key->data(), static_cast<int>(ev.camelot_key->size()), SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(g.stmt, 10);
    }

    if (ev.lufs) sqlite3_bind_double(g.stmt, 11, *ev.lufs);
    else sqlite3_bind_null(g.stmt, 11);

    sqlite3_bind_int64(g.stmt, 12, ev.started_at_unix);
    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

ListeningSummary StateStore::listening_summary() const {
    ListeningSummary out{};
    if (!db_) return out;
    StmtGuard g;
    const char* sql =
        "SELECT COUNT(*), COALESCE(SUM(completed), 0), COALESCE(SUM(played_ms), 0) "
        "FROM play_history;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return out;
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        out.total_plays = sqlite3_column_int64(g.stmt, 0);
        out.completed_plays = sqlite3_column_int64(g.stmt, 1);
        out.total_played_ms = sqlite3_column_int64(g.stmt, 2);
    }
    return out;
}

std::string make_track_analysis_key(std::string_view title, std::string_view artist) {
    return normalize_key_part(title) + "|" + normalize_key_part(artist);
}

bool StateStore::upsert_track_analysis(const TrackAnalysisRecord& record) {
    if (!db_ || record.track_key.empty()) return false;
    StmtGuard g;
    const char* sql =
        "INSERT INTO track_analysis "
        "(track_key, bpm, bpm_conf, camelot_num, camelot_letter, key_conf, "
        " intro_silence_sec, first_beat_sec, outro_drop_sec, avg_lufs, updated_at, "
        " intro_lufs, intro_vocal_presence) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13) "
        "ON CONFLICT(track_key) DO UPDATE SET "
        "bpm = excluded.bpm, bpm_conf = excluded.bpm_conf, "
        "camelot_num = excluded.camelot_num, camelot_letter = excluded.camelot_letter, "
        "key_conf = excluded.key_conf, intro_silence_sec = excluded.intro_silence_sec, "
        "first_beat_sec = excluded.first_beat_sec, outro_drop_sec = excluded.outro_drop_sec, "
        "avg_lufs = excluded.avg_lufs, updated_at = excluded.updated_at, "
        "intro_lufs = excluded.intro_lufs, intro_vocal_presence = excluded.intro_vocal_presence;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;

    sqlite3_bind_text(g.stmt, 1, record.track_key.data(), static_cast<int>(record.track_key.size()), SQLITE_TRANSIENT);
    sqlite3_bind_double(g.stmt, 2, record.bpm);
    sqlite3_bind_double(g.stmt, 3, record.bpm_conf);
    sqlite3_bind_int(g.stmt, 4, record.camelot_num);
    sqlite3_bind_text(g.stmt, 5, record.camelot_letter.data(), static_cast<int>(record.camelot_letter.size()), SQLITE_TRANSIENT);
    sqlite3_bind_double(g.stmt, 6, record.key_conf);
    sqlite3_bind_double(g.stmt, 7, record.intro_silence_sec);
    sqlite3_bind_double(g.stmt, 8, record.first_beat_sec);
    sqlite3_bind_double(g.stmt, 9, record.outro_drop_sec);
    sqlite3_bind_double(g.stmt, 10, record.avg_lufs);
    sqlite3_bind_int64(g.stmt, 11, record.updated_at);
    sqlite3_bind_double(g.stmt, 12, record.intro_lufs);
    sqlite3_bind_double(g.stmt, 13, record.intro_vocal_presence);
    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

std::optional<TrackAnalysisRecord> StateStore::get_track_analysis(std::string_view track_key) const {
    if (!db_ || track_key.empty()) return std::nullopt;
    StmtGuard g;
    const char* sql =
        "SELECT track_key, bpm, bpm_conf, camelot_num, camelot_letter, key_conf, "
        "intro_silence_sec, first_beat_sec, outro_drop_sec, avg_lufs, updated_at, "
        "intro_lufs, intro_vocal_presence "
        "FROM track_analysis WHERE track_key = ?1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_text(g.stmt, 1, track_key.data(), static_cast<int>(track_key.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return TrackAnalysisRecord{
            .track_key = col_text(g.stmt, 0),
            .bpm = sqlite3_column_double(g.stmt, 1),
            .bpm_conf = sqlite3_column_double(g.stmt, 2),
            .camelot_num = sqlite3_column_int(g.stmt, 3),
            .camelot_letter = col_text(g.stmt, 4),
            .key_conf = sqlite3_column_double(g.stmt, 5),
            .intro_silence_sec = sqlite3_column_double(g.stmt, 6),
            .first_beat_sec = sqlite3_column_double(g.stmt, 7),
            .outro_drop_sec = sqlite3_column_double(g.stmt, 8),
            .avg_lufs = sqlite3_column_double(g.stmt, 9),
            .updated_at = sqlite3_column_int64(g.stmt, 10),
            .intro_lufs = sqlite3_column_double(g.stmt, 11),
            .intro_vocal_presence = sqlite3_column_double(g.stmt, 12),
        };
    }
    return std::nullopt;
}

} // namespace betteram::core
