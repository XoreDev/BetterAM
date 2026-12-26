#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace betteram::win {

struct SyncedLyricLine {
    double time_sec{0.0};
    std::string text;
};

struct ParsedSyncedLyrics {
    std::vector<SyncedLyricLine> lines;
    bool synced{false};
    std::string source;
    double timing_offset_sec{0.0}; // Per-track fine-tune sync delta persisted in lrc_cache.json
    double duration_sec{0.0};      // Track duration reported by source for mismatch detection
};

struct ActiveLyricPair {
    std::string current_line;
    std::string next_line;
    double line_progress{0.0};
    bool has_lyrics{false};
};

enum class DesktopLyricsAnchor : std::uint8_t {
    BottomCenter = 0,
    TopCenter = 1,
    TopLeft = 2,
    TopRight = 3,
    MiddleLeft = 4,
    MiddleCenter = 5,
    MiddleRight = 6,
    BottomLeft = 7,
    BottomRight = 8,
    Custom = 9,
};

enum class DesktopLyricsWidthMode : std::uint8_t {
    Auto = 0,     // Dynamically switches between Compact, Balanced, and Wide tiers by line length
    Compact = 1,  // Fixed 520 px (DPI-scaled)
    Balanced = 2, // Fixed 680 px (DPI-scaled)
    Wide = 3,     // Fixed 960 px (DPI-scaled)
};

struct DesktopLyricsMonitorInfo {
    int index{0};
    bool is_primary{false};
    int work_left{0};
    int work_top{0};
    int work_right{1920};
    int work_bottom{1040};
    std::string label;
};

struct DesktopLyricsConfig {
    bool enabled{false};
    bool click_through_locked{true};
    int pos_x{-1}; // Used when anchor == DesktopLyricsAnchor::Custom
    int pos_y{-1};
    int monitor_index{0}; // 0 = Primary (Monitor 1), 1 = Monitor 2, 2 = Monitor 3, ...
    DesktopLyricsAnchor anchor{DesktopLyricsAnchor::BottomCenter};
    DesktopLyricsWidthMode width_mode{DesktopLyricsWidthMode::Auto};
    int width{680};
    float font_size_pt{21.0f};
    float opacity{0.96f};
    std::uint32_t accent_rgba{0xFA4659FFu}; // 0xRRGGBBAA (Apple Music crimson default)
    bool show_backdrop{true};
    // Global visual lead-in (+seconds = show lines slightly earlier so they land on the
    // exact millisecond the singer begins, compensating for DWM VSync & LRC tap lag).
    float timing_offset_sec{0.22f};
};

// Enumerates active Windows display monitors (Primary first, then left-to-right, top-to-bottom).
[[nodiscard]] std::vector<DesktopLyricsMonitorInfo> enumerate_desktop_lyrics_monitors();

// Computes deterministic top-left (x, y) placement on a target monitor work area for any anchor preset.
[[nodiscard]] std::pair<int, int> compute_anchored_overlay_point(
    DesktopLyricsAnchor anchor,
    const DesktopLyricsMonitorInfo& monitor,
    int win_w,
    int win_h,
    int custom_x = -1,
    int custom_y = -1) noexcept;

[[nodiscard]] std::string_view desktop_lyrics_anchor_to_string(DesktopLyricsAnchor anchor) noexcept;
[[nodiscard]] DesktopLyricsAnchor parse_desktop_lyrics_anchor(std::string_view name) noexcept;

[[nodiscard]] std::string_view desktop_lyrics_width_mode_to_string(DesktopLyricsWidthMode mode) noexcept;
[[nodiscard]] DesktopLyricsWidthMode parse_desktop_lyrics_width_mode(std::string_view name) noexcept;

// Pure 3-tier Auto width resolver (Compact 500 / Balanced 680 / Wide 960, stretching up to 1160 for extra-long lines)
// with shrink hysteresis to avoid rapid oscillation between alternating short and long lines.
[[nodiscard]] int resolve_auto_lyrics_tier_width(
    float measured_content_px,
    float pad_total_px,
    float dpi_scale,
    int prev_tier_width = 0) noexcept;

// Resolves %USERPROFILE%\.betteram (falling back to current working directory\.betteram if unavailable).
[[nodiscard]] std::filesystem::path default_desktop_lyrics_data_dir();

// Returns true if the UTF-8 string contains right-to-left script codepoints (Arabic, Hebrew, Syriac).
[[nodiscard]] bool contains_rtl_script(std::string_view utf8) noexcept;

// Parses Apple Music official TTML XML (<p begin="..." end="...">...</p>, including word/syllable <span>
// children while ignoring x-roman/x-translation metadata spans) into chronologically sorted synced lyrics.
[[nodiscard]] ParsedSyncedLyrics parse_ttml_lyrics(std::string_view ttml_xml);

// Parses newline-separated static/plain lyrics into a ParsedSyncedLyrics record (synced = false).
[[nodiscard]] ParsedSyncedLyrics parse_plain_lyrics_text(
    std::string_view plain_text,
    std::string_view source = "Apple Music");

// Parses standard and multi-timestamp .lrc text ([mm:ss], [mm:ss.x], [mm:ss.xx], [mm:ss.xxx],
// [mm:ss:xx]), honors [offset:ms] tags, strips other metadata tags ([ar:], [ti:], [al:], [by:], etc.),
// trims whitespace, and sorts chronologically while preserving relative order for equal timestamps.
[[nodiscard]] ParsedSyncedLyrics parse_lrc_text(std::string_view lrc_text);

// Resolves the currently active lyric line, the next upcoming line, and normalized [0..1]
// progression through the active line using binary search (or length-weighted proportional
// pacing across duration_sec when only plain unsynced lyrics exist).
[[nodiscard]] ActiveLyricPair resolve_active_lyric_line(
    const ParsedSyncedLyrics& lyrics,
    double position_sec,
    double duration_sec = 0.0);

// Builds an LRCLIB /api/get URL with RFC 3986 UTF-8 percent-encoding.
[[nodiscard]] std::string build_lrclib_url(
    std::string_view track,
    std::string_view artist,
    std::string_view album,
    double duration_sec);

// Builds an LRCLIB fallback /api/search?q=... URL with RFC 3986 UTF-8 percent-encoding.
[[nodiscard]] std::string build_lrclib_search_url(
    std::string_view track,
    std::string_view artist);

// Parses an LRCLIB JSON response (either a single object from /api/get or an array from /api/search),
// preferring syncedLyrics over plainLyrics and picking the closest duration/artist match when provided.
[[nodiscard]] std::optional<ParsedSyncedLyrics> parse_lrclib_json(
    std::string_view json_body,
    double target_duration_sec = 0.0,
    std::string_view expected_artist = {},
    std::string_view expected_title = {});

// Builds a normalized lowercase cache key for disk/memory LRC lookup.
[[nodiscard]] std::string make_lyrics_cache_key(
    std::string_view artist,
    std::string_view title,
    std::string_view album = {});

// DesktopLyricsConfig JSON serialization / deserialization (matching %USERPROFILE%\.betteram\desktop_lyrics.json).
[[nodiscard]] std::string serialize_desktop_lyrics_config_json(const DesktopLyricsConfig& cfg);

[[nodiscard]] bool deserialize_desktop_lyrics_config_json(
    std::string_view json_text,
    DesktopLyricsConfig& out,
    std::string* error_out = nullptr);

// Always-on-top translucent native Win32/GDI+ floating desktop lyrics overlay with automatic
// background LRCLIB synced .lrc lookup, local disk cache, click-through lock, drag-to-position,
// and optional live Apple Music lyric line override.
class DesktopLyricsOverlay {
public:
    explicit DesktopLyricsOverlay(std::filesystem::path data_dir = {});
    ~DesktopLyricsOverlay();

    DesktopLyricsOverlay(const DesktopLyricsOverlay&) = delete;
    DesktopLyricsOverlay& operator=(const DesktopLyricsOverlay&) = delete;
    DesktopLyricsOverlay(DesktopLyricsOverlay&&) = delete;
    DesktopLyricsOverlay& operator=(DesktopLyricsOverlay&&) = delete;

    void start();
    void stop();
    [[nodiscard]] bool is_running() const noexcept;

    void set_config(const DesktopLyricsConfig& cfg);
    [[nodiscard]] DesktopLyricsConfig get_config() const;
    bool load_config();
    bool save_config() const;
    bool save_config(const DesktopLyricsConfig& cfg);

    void set_accent_rgba(std::uint32_t rgba);

    // Non-blocking playback update. Smoothly interpolates position at 30 Hz while playing and
    // triggers async WinHTTP LRCLIB lookup on track change (cache hits resolve in <1 ms).
    void update_playback(
        std::string_view title,
        std::string_view artist,
        std::string_view album,
        double position_sec,
        double duration_sec,
        bool is_playing,
        double playback_rate = 1.0);

    // Optional direct override from Apple Music's live Lyrics panel. Pass empty strings to clear.
    void push_live_lyric_lines(std::string current_line, std::string next_line);

    [[nodiscard]] std::string get_status_text() const;
    [[nodiscard]] ActiveLyricPair get_current_lyric_pair() const;
    [[nodiscard]] bool is_fetch_in_flight() const noexcept;

    // Enables background LRCLIB fetching & live 30 Hz timeline tracking for external consumers
    // (such as Lyrics Cinema visualizer) even while the floating desktop overlay itself is hidden.
    void set_external_consumer_active(bool active);

    // Real-time 60 Hz callback fired immediately whenever the active lyric line changes while
    // either the desktop overlay or an external consumer (Lyrics Cinema) is active.
    using LineChangeCallback = std::function<void(std::string current_line, std::string next_line)>;
    void set_line_change_callback(LineChangeCallback cb);

    // Optional lock-free sub-millisecond hardware playback clock (CoreMedia AVCFPlayerItemGetCurrentTime + QPC).
    // Returns true with exact (pos_sec, dur_sec, rate) when fresh; eliminates 1-second UI slider lag completely!
    using HardwareClockProvider = std::function<bool(double& pos_sec, double& dur_sec, float& rate)>;
    void set_hardware_clock_provider(HardwareClockProvider provider);

    // Optional in-process native Apple Music lyrics provider (AMP.Services.Player::GetNowPlayingLyricsAsync -> TTML/Static).
    // Queried on the background fetch thread BEFORE LRCLIB so official Apple Music synced/static lyrics
    // (including Arabic & global tracks absent from or delayed on LRCLIB) resolve with 0 ms master sync.
    using NativeLyricsProvider = std::function<std::optional<ParsedSyncedLyrics>(
        std::string_view title,
        std::string_view artist,
        std::string_view album,
        const std::atomic<bool>& cancel_flag)>;
    void set_native_lyrics_provider(NativeLyricsProvider provider);

    // Live per-track sync nudge (+delta_sec = lyrics appear earlier, -delta_sec = later; reset = 0.0).
    // Returns the new effective total sync offset (global + per-track) and persists per-track to lrc_cache.json.
    double adjust_track_sync_offset(double delta_sec, bool reset = false);
    [[nodiscard]] double get_effective_sync_offset_sec() const noexcept;

private:
    struct UiWindowState;

    struct PendingFetchJob {
        std::uint64_t generation{0};
        std::string cache_key;
        std::string title;
        std::string artist;
        std::string album;
        double duration_sec{0.0};
    };

    void ui_thread_main();
    void fetch_thread_main();
    void notify_ui_update() noexcept;

    [[nodiscard]] double compute_live_position_sec_locked(
        std::chrono::steady_clock::time_point now) const noexcept;

    void load_lrc_cache_from_disk();
    void save_lrc_cache_to_disk(const std::unordered_map<std::string, ParsedSyncedLyrics>& cache_copy) const;

    std::filesystem::path data_dir_;
    std::filesystem::path config_path_;
    std::filesystem::path cache_path_;

    mutable std::mutex mutex_;
    std::condition_variable fetch_cv_;
    std::thread ui_thread_;
    std::thread fetch_thread_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::uintptr_t> ui_hwnd_raw_{0};
    std::atomic<std::uint32_t> ui_thread_id_{0};

    DesktopLyricsConfig config_{};
    bool config_loaded_{false};
    bool cache_loaded_{false};

    // Active playback snapshot (interpolated at 20 Hz on UI thread).
    std::string current_track_key_;
    std::string current_fallback_key_;
    std::string current_title_;
    std::string current_artist_;
    std::string current_album_;
    double anchor_position_sec_{0.0};
    double last_reported_pos_sec_{-1.0};
    double duration_sec_{0.0};
    double playback_rate_{1.0};
    bool is_playing_{false};
    std::chrono::steady_clock::time_point anchor_time_{};
    bool has_track_{false};

    // Active lyrics for current track.
    ParsedSyncedLyrics active_lyrics_{};
    std::uint64_t active_track_generation_{0};
    bool fetch_in_flight_{false};
    bool last_lookup_not_found_{false};
    bool external_consumer_active_{false};
    LineChangeCallback line_change_cb_;
    HardwareClockProvider hardware_clock_provider_;
    NativeLyricsProvider native_lyrics_provider_;
    std::string last_emitted_cur_;
    std::string last_emitted_next_;

    // Optional Apple Music live Lyrics panel override.
    std::string live_current_line_;
    std::string live_next_line_;
    std::chrono::steady_clock::time_point live_override_time_{};
    bool has_live_override_{false};

    // Pending async fetch job (latest-wins).
    std::optional<PendingFetchJob> pending_fetch_;

    // In-memory LRC cache + short negative-miss cooldown.
    std::unordered_map<std::string, ParsedSyncedLyrics> lrc_cache_;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> miss_cooldown_until_;
};

} // namespace betteram::win
