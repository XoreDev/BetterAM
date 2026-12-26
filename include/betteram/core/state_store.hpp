#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace betteram::core {

struct LaunchHealthState {
    std::uint32_t consecutive_unhealthy{0};
    bool safe_mode_active{false};
    std::string last_launch_id;
    std::string last_status;
};

struct InstalledPackage {
    std::string id;
    std::string kind;
    std::string version;
    std::string sha256_hex;
    bool enabled{false};
    std::string permissions_json{"[]"};
    std::int64_t installed_at_unix{0};
};

struct PlayEvent {
    std::string track_id;
    std::string title;
    std::string artist;
    std::string album;
    std::int64_t duration_ms{0};
    std::int64_t played_ms{0};
    bool completed{false};
    std::optional<std::int64_t> skipped_at_ms;
    std::optional<double> bpm;
    std::optional<std::string> camelot_key;
    std::optional<double> lufs;
    std::int64_t started_at_unix{0};
};

struct ListeningSummary {
    std::int64_t total_plays{0};
    std::int64_t completed_plays{0};
    std::int64_t total_played_ms{0};
};

struct TrackAnalysisRecord {
    std::string track_key;      // Normalized "title|artist" lookup key
    double bpm{0.0};
    double bpm_conf{0.0};
    int camelot_num{0};         // 1..12 (0 = unknown)
    std::string camelot_letter; // "A" (minor) or "B" (major), empty if unknown
    double key_conf{0.0};
    double intro_silence_sec{0.0};
    double first_beat_sec{0.0};
    double outro_drop_sec{0.0};
    double avg_lufs{-14.0};
    std::int64_t updated_at{0};
    double intro_lufs{-70.0};           // First-4s gated LUFS after intro silence (-70.0 = unknown)
    double intro_vocal_presence{0.0};   // [0..1] vocal presence estimate in first 6s
};

// Persisted BetterAM AutoMix toggle setting keys (stored in StateStore::settings, default "1" / ON).
inline constexpr std::string_view kSettingAutomixSkipSameAlbum = "automix.skip_same_album";
inline constexpr std::string_view kSettingAutomixHarmonicKeyLock = "automix.harmonic_key_lock";
inline constexpr std::string_view kSettingAutomixSpatialHandoff = "automix.spatial_handoff";
inline constexpr std::string_view kSettingAutomixBeatQuantizedMixNow = "automix.beat_quantized_mix_now";
inline constexpr std::string_view kSettingAutomixSmartOutroTrim = "automix.smart_outro_trim";
inline constexpr std::string_view kSettingAutomixAtmosMode = "automix.atmos_mode"; // "native" (0), "stereo" (1), "skip" (2)

// Normalizes title & artist into a stable lowercase "title|artist" track_analysis cache key.
[[nodiscard]] std::string make_track_analysis_key(std::string_view title, std::string_view artist);

class StateStore {
public:
    StateStore() = default;
    ~StateStore();

    StateStore(const StateStore&) = delete;
    StateStore& operator=(const StateStore&) = delete;
    StateStore(StateStore&& other) noexcept;
    StateStore& operator=(StateStore&& other) noexcept;

    // Open a SQLite database (file path or ":memory:") in WAL mode and apply migrations.
    [[nodiscard]] bool open(const std::string& path, std::string* error_out = nullptr);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return db_ != nullptr; }
    [[nodiscard]] int schema_version() const;

    // Atomic settings storage
    [[nodiscard]] bool set_setting(std::string_view key, std::string_view value, std::int64_t now_unix = 0);
    [[nodiscard]] std::optional<std::string> get_setting(std::string_view key) const;
    [[nodiscard]] bool delete_setting(std::string_view key);

    // 2-strike Safe Mode crash tripwire
    [[nodiscard]] LaunchHealthState launch_health() const;
    // Records a launch attempt. If prior attempt never reached healthy/clean_exit,
    // increments consecutive_unhealthy and activates safe_mode_active at threshold (2).
    [[nodiscard]] LaunchHealthState begin_launch(std::string_view launch_id);
    [[nodiscard]] bool mark_launch_healthy(std::string_view launch_id);
    [[nodiscard]] bool mark_clean_exit(std::string_view launch_id);
    [[nodiscard]] bool reset_safe_mode();

    // Installed Exchange packages
    [[nodiscard]] bool upsert_package(const InstalledPackage& pkg);
    [[nodiscard]] std::optional<InstalledPackage> get_package(std::string_view id) const;
    [[nodiscard]] std::vector<InstalledPackage> list_packages() const;
    [[nodiscard]] bool remove_package(std::string_view id);

    // Local Listening Journal
    [[nodiscard]] bool record_play(const PlayEvent& ev);
    [[nodiscard]] ListeningSummary listening_summary() const;

    // Analyzed track cache (BPM, Camelot Key, intro silence, first beat, outro drop, LUFS)
    [[nodiscard]] bool upsert_track_analysis(const TrackAnalysisRecord& record);
    [[nodiscard]] std::optional<TrackAnalysisRecord> get_track_analysis(std::string_view track_key) const;

private:
    [[nodiscard]] bool exec_sql(const char* sql, std::string* error_out = nullptr);
    [[nodiscard]] bool apply_migrations(std::string* error_out);

    sqlite3* db_{nullptr};
};

} // namespace betteram::core
