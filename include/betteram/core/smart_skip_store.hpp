#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::core {

enum class ExclusionKind : std::uint8_t {
    Track = 0,
    Artist = 1,
    Album = 2,
};

struct ExclusionEntry {
    std::string id;
    ExclusionKind kind{ExclusionKind::Track};
    std::string title;
    std::string artist;
    std::string album;
    std::int64_t created_at_unix{0};
};

struct SmartSkipRules {
    bool enabled{true};
    bool skip_live_versions{false};
    bool skip_remixes{false};
    bool skip_intros_skits{false};
    bool skip_short_under_45s{false};
    bool skip_clean_edits{false};
};

struct SmartSkipConfig {
    SmartSkipRules rules{};
    std::vector<ExclusionEntry> entries;
};

struct SkipDecision {
    bool should_skip{false};
    std::string reason;
    bool paused_for_loop_guard{false};
};

// Persistent exclusion list & smart auto-skip engine (tracks, artists, albums, live/remix/skit/short rules)
// with built-in consecutive-skip loop protection and JSON import/export.
class SmartSkipStore {
public:
    explicit SmartSkipStore(std::filesystem::path file_path);

    [[nodiscard]] static std::filesystem::path default_store_path();

    bool load();
    bool save() const;

    [[nodiscard]] SmartSkipConfig snapshot() const;
    void set_rules(const SmartSkipRules& rules);

    bool add_track(std::string_view title, std::string_view artist, std::string_view album = {});
    bool add_artist(std::string_view artist);
    bool add_album(std::string_view album, std::string_view artist = {});
    bool remove_by_id(std::string_view id);
    void clear_entries();

    // Pure rule + list matcher (does not mutate loop-guard state).
    [[nodiscard]] SkipDecision evaluate_track(
        std::string_view title,
        std::string_view artist,
        std::string_view album,
        double duration_sec = 0.0) const;

    // Stateful playback evaluation with consecutive-skip loop protection
    // (stops skipping if >=5 tracks are auto-skipped within 15 seconds so playlists of blocked songs never spin).
    [[nodiscard]] SkipDecision evaluate_and_record_skip(
        std::string_view title,
        std::string_view artist,
        std::string_view album,
        double duration_sec,
        std::uint64_t now_ms);

    void notify_track_played_cleanly();

    [[nodiscard]] std::string export_json() const;
    bool import_json(std::string_view json_text, bool merge = true, std::string* out_error = nullptr);

private:
    bool save_unlocked() const;
    [[nodiscard]] SkipDecision evaluate_unlocked(
        std::string_view title,
        std::string_view artist,
        std::string_view album,
        double duration_sec) const;

    std::filesystem::path path_;
    mutable std::mutex mu_;
    SmartSkipConfig cfg_{};
    std::string last_skipped_sig_;
    std::uint64_t last_skip_ms_{0};
    std::uint32_t consecutive_skips_{0};
};

} // namespace betteram::core
