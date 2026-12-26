#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace betteram::core {

struct AnalyzedTrackEntry {
    std::string track_id;
    std::string title;
    std::string artist;
    std::string album;
    double bpm{0.0};
    std::string camelot_key;     // e.g. "8A", "9B"
    double energy{0.5};          // [0..1]
    double loudness_lufs{-14.0}; // Integrated loudness in LUFS
    double duration_sec{0.0};
};

struct CamelotCode {
    int number{0};  // 1..12 when valid
    char letter{0}; // 'A' (minor) or 'B' (major) when valid

    [[nodiscard]] bool valid() const noexcept {
        return number >= 1 && number <= 12 && (letter == 'A' || letter == 'B');
    }

    [[nodiscard]] std::string to_string() const;

    [[nodiscard]] bool operator==(const CamelotCode&) const noexcept = default;
};

// Parses both Camelot codes ("8A", "12B", "8A (Am)") and all 24 musical keys
// ("A minor", "C major", "F#m", "Db", "Bb min", "G#m", etc.) into Camelot 1A-12B.
[[nodiscard]] CamelotCode parse_camelot_key(std::string_view key_str) noexcept;

// Computes harmonic compatibility in [0..1]:
// - 1.00: same key
// - 0.92: adjacent (+/-1) same letter, or relative major/minor (A <-> B)
// - 0.78: energy boost (+2 or +7 same letter)
// - 0.50: diagonal (+/-1 opposite letter) or unknown key
// - lower for harmonic clashes
[[nodiscard]] double camelot_compatibility_score(const CamelotCode& a, const CamelotCode& b) noexcept;

// Computes overall DJ transition compatibility in [0..1], combining Camelot harmony,
// tempo match (including half-time 0.5x and double-time 2.0x), energy delta flow,
// and loudness continuity.
[[nodiscard]] double dj_transition_score(
    const AnalyzedTrackEntry& from,
    const AnalyzedTrackEntry& to,
    double target_energy_delta = 0.0) noexcept;

enum class DjSetCurve : std::uint8_t {
    WarmUpBuild = 0,
    PeakTimeClub = 1,
    ChillWindDown = 2,
};

struct DjSetOrderResult {
    std::vector<AnalyzedTrackEntry> ordered_tracks;
    double avg_compatibility_score{0.0};
    double avg_bpm_jump{0.0};
    std::vector<double> pair_scores;
};

// Orders a pool of tracks into a seamless DJ set following the requested energy curve
// using multi-start greedy construction followed by 2-opt local refinement.
// If seed_track_id matches a track in pool, that track is pinned as the opening track.
[[nodiscard]] DjSetOrderResult build_optimal_dj_set(
    const std::vector<AnalyzedTrackEntry>& pool,
    DjSetCurve curve,
    std::string_view seed_track_id = {});

// Ranks the best next tracks from pool that mix seamlessly after current.
[[nodiscard]] std::vector<std::pair<AnalyzedTrackEntry, double>> find_best_next_tracks(
    const AnalyzedTrackEntry& current,
    const std::vector<AnalyzedTrackEntry>& pool,
    std::size_t limit = 8);

// Playlist & set stats exporters.
[[nodiscard]] std::string export_dj_set_m3u8(
    const std::vector<AnalyzedTrackEntry>& tracks,
    std::string_view set_title);

[[nodiscard]] std::string export_dj_set_csv(
    const std::vector<AnalyzedTrackEntry>& tracks);

[[nodiscard]] std::string export_dj_set_json(
    const std::vector<AnalyzedTrackEntry>& tracks,
    std::string_view set_title);

// Atomically writes exported text content to disk (creates parent directories if needed).
[[nodiscard]] bool write_export_file(
    const std::filesystem::path& path,
    std::string_view content,
    std::string* error_out = nullptr);

struct TrackCueMarker {
    std::string label;
    double time_sec{0.0};
};

struct SavedAbLoop {
    double a_sec{0.0};
    double b_sec{0.0};
    bool enabled{false};
    std::string label;
};

struct TrackDspOverride {
    bool has_override{false};
    float speed_ratio{1.0f};
    float bass_boost_db{0.0f};
    std::string eq_preset_id;
};

struct TrackMemoryRecord {
    std::string track_key;
    std::string title;
    std::string artist;
    std::vector<TrackCueMarker> cues;
    SavedAbLoop ab_loop;
    TrackDspOverride dsp_override;
};

// Thread-safe persistent store for per-track cue markers, saved A-B loops,
// per-track DSP overrides (%USERPROFILE%\.betteram\track_memory.json), and
// the user's analyzed BPM/Key library (%USERPROFILE%\.betteram\analyzed_library.json).
class TrackMemoryStore {
public:
    TrackMemoryStore();
    explicit TrackMemoryStore(
        std::filesystem::path memory_json_path,
        std::filesystem::path analyzed_library_path = {});

    TrackMemoryStore(const TrackMemoryStore&) = delete;
    TrackMemoryStore& operator=(const TrackMemoryStore&) = delete;

    [[nodiscard]] static std::filesystem::path default_memory_path();
    [[nodiscard]] static std::filesystem::path default_analyzed_library_path();
    [[nodiscard]] static std::string make_track_key(std::string_view title, std::string_view artist);

    [[nodiscard]] bool load(std::string* error_out = nullptr);
    [[nodiscard]] bool save(std::string* error_out = nullptr) const;

    [[nodiscard]] std::optional<TrackMemoryRecord> get_record(std::string_view key) const;

    bool add_cue(
        std::string_view key,
        std::string_view title,
        std::string_view artist,
        std::string_view label,
        double time_sec);

    bool remove_cue(std::string_view key, std::size_t index);

    bool set_ab_loop(
        std::string_view key,
        std::string_view title,
        std::string_view artist,
        const SavedAbLoop& loop);

    bool set_dsp_override(
        std::string_view key,
        std::string_view title,
        std::string_view artist,
        const TrackDspOverride& ov);

    [[nodiscard]] std::vector<TrackMemoryRecord> list_all_records() const;

    bool upsert_analyzed_track(const AnalyzedTrackEntry& entry);
    [[nodiscard]] std::vector<AnalyzedTrackEntry> list_analyzed_tracks() const;

    [[nodiscard]] const std::filesystem::path& memory_path() const noexcept { return memory_path_; }
    [[nodiscard]] const std::filesystem::path& analyzed_library_path() const noexcept { return analyzed_library_path_; }

private:
    std::filesystem::path memory_path_;
    std::filesystem::path analyzed_library_path_;
    mutable std::mutex mutex_;
    std::map<std::string, TrackMemoryRecord, std::less<>> records_;
    std::map<std::string, AnalyzedTrackEntry, std::less<>> analyzed_library_;
};

} // namespace betteram::core
