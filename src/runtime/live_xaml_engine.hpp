#pragma once

#include "betteram/core/tokens.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace betteram::runtime {

// Visual, layout, and live HUD toggles applied non-destructively onto Apple Music's WinUI 3 shell
// and secondary windows (e.g. MiniPlayer), with clean 100% restoration when disabled.
struct LiveVisualEffectFlags {
    bool album_glow{false};          // vinyl-warmth / album glow tinted ambient gradient
    bool kinetic_lyrics{false};      // animated lyrics highlight/accent glow on Lyrics view
    bool optical_glass{false};       // frosted AcrylicBrush player bar
    bool paper_grain{false};         // soft warm low-glare paper tint on canvas
    bool signal_monitor{false};      // visible live audio-quality pill badge in TransportBar
    bool compact_sidebar{false};     // tighter sidebar row height/padding so more playlists fit
    bool miniplayer_theme{true};     // theme Apple Music MiniPlayer window automatically
    bool floating_pill_bar{false};   // floating rounded elevated TransportBar & LCD pill
    bool big_now_playing{false};     // larger bold track title in LCD bar
    bool accent_play_glow{false};    // crisp themed accent border highlight on LCD bar
    bool zen_focus_mode{false};      // hides/collapses sidebar clutter for distraction-free mode
    bool sharp_corners{false};       // crisp 2px architectural hardware corners
    bool ultra_round_corners{false}; // soft 18px pill corners across LCD & search
    bool high_contrast_text{false};  // brighter high-contrast ink across headers/text
    bool live_beat_bar{false};       // subtle animated audio-reactive energy bar along top LCD

    // Moveable playback bar, focused lyrics, motion artwork, hover time preview & studio song info card
    std::uint8_t playbar_position{0}; // 0=Top (default), 1=Bottom Dock, 2=Floating Pill
    bool lyrics_centered_focus{false}; // centered karaoke lyrics + active-line glow + dimmed inactive lines
    bool animated_covers{false};       // smooth sinusoidal breathing/parallax motion on artwork while playing
    bool spinning_artwork{false};      // circular 33 RPM vinyl rotation on Now Playing & MiniPlayer cover while playing
    bool hover_time_preview{false};    // live floating m:ss timestamp pill on progress scrubber hover
    bool song_info_panel{false};       // collapsible Studio Info / Audio Quality card in bottom-right corner

    // Structural theme layouts (0=Standard, 1=Cover Art, 2=Cinema, 3=Cosy, 4=Console, 5=Liquid Glass),
    // full-window live song-artwork ambient backdrop, and custom/dynamic accent overrides.
    std::uint8_t layout_style{0};
    bool artwork_backdrop{false};
    bool dynamic_song_accent{false};
    std::uint32_t custom_accent_argb{0}; // 0 = use theme default accent

    bool operator==(const LiveVisualEffectFlags&) const noexcept = default;
};

// Live playback & audio telemetry snapshot probed from Apple Music's LCD + AudioTelemetryShm
// (and optionally enriched via update_playback_metadata_async from SMTC).
struct LivePlaybackSnapshot {
    std::string title;
    std::string artist;
    std::string album;
    double position_sec{0.0};
    double duration_sec{0.0};
    bool is_playing{false};
    bool is_lossless{false};
    bool is_hi_res_lossless{false};
    bool is_atmos{false};
    std::uint32_t sample_rate_hz{0};
    std::uint32_t bit_depth{0};
    std::uint32_t channels{0};
    float bpm{0.0f};
    std::string key_label;
    std::uint32_t active_dsp_fx_count{0};
    std::uint64_t updated_tick_ms{0};
    std::string current_lyric_line;
    std::string next_lyric_line;

    bool operator==(const LivePlaybackSnapshot&) const noexcept = default;
};

// Action codes accepted by LiveXamlEngine::trigger_transport_action_async() and SHM v11 pending_action_code.
inline constexpr std::uint32_t kTransportActionPlayPause = 1u;
inline constexpr std::uint32_t kTransportActionNext = 2u;
inline constexpr std::uint32_t kTransportActionPrevious = 3u;

// Manages live WinUI 3 XAML visual tree attachment, zone discovery, OKLCH brush application,
// MiniPlayer live theming, visual/HUD effects, in-app BetterAM Exchange UI, and clean property restoration.
class LiveXamlEngine {
public:
    using VisualFxFlags = LiveVisualEffectFlags;
    struct LiveLyricFrame {
        std::string current_line;
        std::string next_line;
        double line_progress{0.0};
        bool has_lyrics{false};
        double sync_offset_sec{0.0};
    };

    using PlaybackObserver = std::function<void(const LivePlaybackSnapshot&)>;
    using SingChangeCallback = std::function<void()>;
    using LiveLyricQueryCallback = std::function<LiveLyricFrame()>;
    using LyricSyncAdjustCallback = std::function<double(double delta_sec, bool reset)>;

    struct ExchangeActions {
        std::function<void(const std::string& theme_id, betteram::core::ColorScheme scheme)> on_apply_theme;
        std::function<void()> on_clear_theme;
        std::function<void(const std::string& dsp_profile_id)> on_apply_dsp;
        std::function<void(const std::string& key, const std::string& value)> on_save_setting;
        std::function<std::optional<std::string>(const std::string& key)> on_read_setting;
        std::function<void(std::uint64_t effects_mask)> on_effects_mask_changed;
    };

    LiveXamlEngine(std::filesystem::path log_dir, ExchangeActions actions = {});
    ~LiveXamlEngine();

    LiveXamlEngine(const LiveXamlEngine&) = delete;
    LiveXamlEngine& operator=(const LiveXamlEngine&) = delete;

    // Attempts to locate Apple Music's MainWindow via AMP.Utils.dll SharedUtils::GetAppProperty.
    [[nodiscard]] bool try_attach_main_window();
    [[nodiscard]] bool is_attached() const noexcept { return attached_.load(std::memory_order_acquire); }

    // Posts a compiled OKLCH theme snapshot onto MainWindow's DispatcherQueue (nullptr = restore original look).
    void apply_snapshot_async(std::shared_ptr<const betteram::core::CompiledThemeSnapshot> snapshot);

    // Applies live visual/layout/HUD effect flags onto MainWindow (and MiniPlayer) asynchronously.
    // Toggling any flag OFF cleanly restores the exact original Apple Music properties.
    void set_visual_effects_async(LiveVisualEffectFlags flags);
    [[nodiscard]] LiveVisualEffectFlags get_visual_effects() const;

    // Fine-grained live setters for layout, lyrics, motion & HUD features (thread-safe, async on UI thread).
    void set_playbar_position_async(std::uint8_t position);
    void set_lyrics_centered_focus_async(bool enabled);
    void set_animated_covers_async(bool enabled);
    void set_spinning_artwork_async(bool enabled);
    void set_hover_time_preview_async(bool enabled);
    void set_song_info_panel_async(bool enabled);
    void set_layout_style_async(std::uint8_t style);
    void set_artwork_backdrop_async(bool enabled);
    void set_accent_override_async(bool dynamic_song_accent, std::uint32_t custom_accent_argb);

    // Pushes live audio-quality badge text (for signal_monitor) and normalized beat energy [0..1]
    // (for live_beat_bar / ambient glow) onto the UI thread with automatic coalescing.
    void update_live_hud_async(std::string quality_badge_text, float energy_level);

    // Playback track-change observer & thread-safe snapshot getter for SocialPresenceManager & ListeningStatsStore.
    void set_playback_observer(PlaybackObserver observer);
    [[nodiscard]] LivePlaybackSnapshot get_live_playback_snapshot() const;

    // Optional external metadata feed (e.g. SMTC from dllmain/SilentStartFix) to enrich album & timeline.
    void update_playback_metadata_async(
        std::string title,
        std::string artist,
        std::string album,
        double position_sec,
        double duration_sec,
        bool is_playing);

    // Full-screen beat-reactive Cinema Visualizer (Mode 0=Cinema Bars, 1=Radial Halo, 2=Oscilloscope, 3=Lyrics Cinema).
    void set_visualizer_async(bool enabled, std::uint8_t mode = 0);
    void toggle_visualizer_async();
    void set_visualizer_mode_async(std::uint8_t mode);
    void push_visualizer_lyrics_async(std::string current_line, std::string next_line);
    void set_live_lyric_query_callback(LiveLyricQueryCallback cb);
    void set_lyric_sync_adjust_callback(LyricSyncAdjustCallback cb);
    [[nodiscard]] bool is_visualizer_open() const;

    // Native Playbar Sing Microphone button (#BETTERAM_PlaybarSingBtn) & Floating Quick Karaoke Popover (#BETTERAM_SingPopover).
    void set_sing_change_callback(SingChangeCallback cb);
    void toggle_sing_popover_async();
    void set_sing_popover_open_async(bool open);
    [[nodiscard]] bool is_sing_popover_open() const;

    // Non-blocking top-center themed pill toast banner (#BETTERAM_ToastBanner, auto-hides after duration_ms).
    void show_toast_async(std::string title, std::string subtitle, int duration_ms = 2800);

    // Live playback seek, A-B loop execution (600ms debounce), and Apple Music transport button dispatch.
    void seek_to_seconds_async(double sec);
    void set_ab_loop_async(bool active, double a_sec, double b_sec);
    void trigger_transport_action_async(std::uint32_t action_code);

    // Mounts the native in-app BetterAM Exchange sidebar button + overlay & controls visibility.
    void mount_exchange_async();
    [[nodiscard]] bool is_exchange_mounted() const noexcept { return exchange_mounted_.load(std::memory_order_acquire); }
    void set_exchange_open_async(bool open);
    void tick_exchange_rehearsal_async();

    // Dumps discovered live XAML elements (type + x:Name) to logs/xaml-tree.txt for clean-room mapping.
    void dump_xaml_tree_async();

    void log_line(const std::string& msg);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> attached_{false};
    std::atomic<bool> exchange_mounted_{false};
};

} // namespace betteram::runtime
