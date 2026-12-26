#pragma once

#include "betteram/core/autoeq_importer.hpp"
#include "betteram/core/bookmarks_store.hpp"
#include "betteram/core/custom_theme_importer.hpp"
#include "betteram/core/exchange.hpp"
#include "betteram/core/extensions_engine.hpp"
#include "betteram/core/flagship_themes.hpp"
#include "betteram/core/i18n.hpp"
#include "betteram/core/listening_stats.hpp"
#include "betteram/core/mixtape_recorder.hpp"
#include "betteram/core/smart_dj_planner.hpp"
#include "betteram/core/smart_skip_store.hpp"
#include "betteram/core/state_store.hpp"
#include "betteram/core/tokens.hpp"
#include "win/audio_device_watch.hpp"
#include "win/desktop_lyrics_overlay.hpp"
#include "win/global_hotkeys_tray.hpp"
#include "win/presence_win32.hpp"
#include "win/sing_model_manager.hpp"
#include "win/updater.hpp"

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

namespace betteram::runtime {

// Native WinUI 3 in-app BetterAM Exchange (Marketplace) overlay & sidebar launcher
// hosted directly inside AppleMusic.exe without modifying Apple's MSIX files.
class LiveExchangeUi {
public:
    struct Callbacks {
        std::function<void(const std::string& theme_id, betteram::core::ColorScheme scheme)> on_apply_theme;
        std::function<void()> on_clear_theme;
        std::function<void(const std::string& dsp_profile_id)> on_apply_dsp;
        std::function<void(const std::string& key, const std::string& value)> on_save_setting;
        std::function<std::optional<std::string>(const std::string& key)> on_read_setting;
        std::function<void(std::uint64_t effects_mask)> on_effects_mask_changed;
        std::function<void(const std::string& msg)> on_log;
        std::filesystem::path data_root;
    };

    struct UxFeatureFlags {
        std::uint8_t playbar_position{0}; // 0=Top, 1=Bottom Dock, 2=Floating Pill
        bool lyrics_centered_focus{false};
        bool animated_covers{false};
        bool spinning_artwork{false};
        bool hover_time_preview{false};
        bool song_info_panel{false};
        std::uint8_t layout_style{0};     // 0=Standard, 1=Cover Art, 2=Cinema, 3=Cosy, 4=Console, 5=Liquid Glass
        bool artwork_backdrop{false};     // Full-window live song-artwork ambient backdrop
        bool dynamic_song_accent{false};  // Accent color follows playing song
        std::string custom_accent_hex;    // Empty = theme default; "#RRGGBB" = user override
    };

    struct CompatBadgeInfo {
        std::string version_string;
        std::string status_label{"Compatible"};
        bool verified{true};
    };

    struct LiveTrackBrief {
        std::string title;
        std::string artist;
        std::string album;
        double position_sec{0.0};
        double duration_sec{0.0};
        float bpm{0.0f};
        std::string key_label;
        bool is_playing{false};
    };

    struct RuntimeServices {
        // Social Presence (Discord Rich Presence + Last.fm Scrobbler)
        std::function<betteram::win::SocialConfig()> get_social_config;
        std::function<bool(const betteram::win::SocialConfig&)> save_social_config;
        std::function<betteram::win::SocialStatusSnapshot()> get_social_status;
        std::function<betteram::win::LastFmAuthResult(
            const std::string& username,
            const std::string& password,
            const std::string& api_key,
            const std::string& api_secret)> authenticate_lastfm_mobile;

        // Listening Stats & New Releases Radar
        std::function<betteram::core::StatsSummary(betteram::core::StatsRange)> query_stats_summary;
        std::function<std::vector<betteram::core::ReleaseItem>(int limit)> get_cached_releases;
        std::function<std::vector<betteram::core::ReleaseItem>(bool force_refresh, int limit)> refresh_releases_radar;

        // Live UX / Layout / Lyrics / Motion / Song Info Card toggles
        std::function<void(const UxFeatureFlags&)> on_ux_flags_changed;

        // Notify dllmain to reload custom user themes from %USERPROFILE%\.betteram\themes
        std::function<void()> on_custom_themes_reloaded;

        // Cinema Visualizer & Live Toast notifications
        std::function<void(std::uint8_t mode)> open_visualizer;
        std::function<void()> toggle_visualizer;
        std::function<bool()> is_visualizer_open;
        std::function<void(const std::string& title, const std::string& subtitle)> show_toast;

        // Floating Desktop Lyrics Overlay
        std::function<betteram::win::DesktopLyricsConfig()> get_desktop_lyrics_config;
        std::function<void(const betteram::win::DesktopLyricsConfig&)> set_desktop_lyrics_config;
        std::function<std::string()> get_desktop_lyrics_status;

        // Per-Device Auto-EQ Watcher & Profile Store
        std::function<std::optional<betteram::win::AudioEndpointInfo>()> get_active_audio_device;
        std::function<bool()> get_auto_device_eq_enabled;
        std::function<void(bool)> set_auto_device_eq_enabled;
        std::function<std::vector<betteram::win::DeviceAudioProfile>()> list_device_profiles;
        std::function<bool(const betteram::win::DeviceAudioProfile&)> save_device_profile;
        std::function<bool(const std::string& endpoint_id)> delete_device_profile;
        std::function<void(const betteram::win::DeviceAudioProfile&)> apply_device_profile;

        // Global Hotkeys & System Tray
        std::function<betteram::win::HotkeyTrayStatus()> get_hotkeys_tray_status;
        std::function<void(bool)> set_hotkeys_enabled;
        std::function<void(bool)> set_tray_enabled;

        // Smart DJ Library, Per-Track Cue Markers & A-B Loop
        std::function<LiveTrackBrief()> get_live_track_brief;
        std::function<std::vector<betteram::core::AnalyzedTrackEntry>()> list_analyzed_tracks;
        std::function<std::optional<betteram::core::TrackMemoryRecord>(const std::string& track_key)> get_track_memory;
        std::function<bool(
            const std::string& track_key,
            const std::string& title,
            const std::string& artist,
            const std::string& label,
            double time_sec)> add_track_cue;
        std::function<bool(const std::string& track_key, std::size_t index)> remove_track_cue;
        std::function<bool(
            const std::string& track_key,
            const std::string& title,
            const std::string& artist,
            const betteram::core::SavedAbLoop& loop)> set_track_ab_loop;
        std::function<void(double sec)> seek_to_seconds;
        std::function<void(bool active, double a_sec, double b_sec)> set_live_ab_loop;

        // Localization & Apple Music Compatibility Status
        std::function<void(const std::string& lang_code)> set_ui_language;
        std::function<CompatBadgeInfo()> get_compat_info;

        // BetterAM Sing Pro (Neural Model Manager & Playbar Popover)
        std::function<betteram::win::SingModelPackStatus()> get_sing_model_status;
        std::function<bool(bool include_inst_hq)> download_sing_models;
        std::function<void()> cancel_sing_download;
        std::function<void()> open_sing_popover;

        // Smart Skip & Exclusion List
        std::function<betteram::core::SmartSkipConfig()> get_smart_skip_config;
        std::function<void(const betteram::core::SmartSkipRules&)> set_smart_skip_rules;
        std::function<bool(const std::string& title, const std::string& artist, const std::string& album)> block_track;
        std::function<bool(const std::string& artist)> block_artist;
        std::function<bool(const std::string& album, const std::string& artist)> block_album;
        std::function<bool(const std::string& id)> remove_exclusion;
        std::function<void()> clear_exclusions;
        std::function<std::string()> export_exclusions_json;
        std::function<void()> skip_next_track;

        // Bookmarks & Moment Pins
        std::function<std::vector<betteram::core::BookmarkEntry>()> list_bookmarks;
        std::function<bool(const std::string& title, const std::string& artist, const std::string& album, double timestamp_sec, const std::string& note)> add_bookmark;
        std::function<bool(const std::string& id)> remove_bookmark;
        std::function<std::string()> export_bookmarks_json;

        // Local Declarative Extensions (with permission manifests & live hot-reload)
        std::function<std::vector<betteram::core::LocalExtension>()> list_extensions;
        std::function<bool(const std::string& id, bool enabled)> set_extension_enabled;
        std::function<int()> create_starter_extensions;
        std::function<void()> reload_extensions;

        // Built-in GitHub Auto-Updater & Diagnostics
        std::function<std::string()> get_update_repo;
        std::function<void(const std::string& repo_slug)> set_update_repo;
        std::function<betteram::win::UpdateCheckResult(const std::string& repo_slug)> check_for_updates;
        std::function<betteram::win::UpdateInstallResult(const betteram::win::UpdateCheckResult& rel)> install_update;
    };

    // Thread-safe runtime service bridge registered by dllmain.cpp on UiShell attach/detach.
    static void set_runtime_services(RuntimeServices services);
    static void clear_runtime_services();
    [[nodiscard]] static RuntimeServices get_runtime_services();

    explicit LiveExchangeUi(Callbacks callbacks);
    ~LiveExchangeUi();

    LiveExchangeUi(const LiveExchangeUi&) = delete;
    LiveExchangeUi& operator=(const LiveExchangeUi&) = delete;

    // Must be called strictly on MainWindow's UI thread.
    // Injects the BetterAM Exchange launcher button into Apple Music's sidebar & mounts the overlay host.
    bool attach_to_visual_tree(const winrt::Microsoft::UI::Xaml::FrameworkElement& root);

    // Show / hide the Exchange overlay on the UI thread.
    void toggle_open();
    void set_open(bool open);
    [[nodiscard]] bool is_open() const noexcept;

    // Self-healing guard: re-ensures the sidebar "BetterAM Exchange" button stays mounted and visible
    // after NavigationView PaneDisplayMode / Zen Focus Mode / window-resize visual-state transitions.
    void ensure_sidebar_button_visible(const winrt::Microsoft::UI::Xaml::FrameworkElement& root);

    // Update live Exchange colors when the active theme changes (zero rebuild flicker).
    void apply_theme_snapshot(const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& snap);

    // Tick active 30-second rehearsal countdown on UI thread (returns true if auto-reverted).
    void tick_rehearsal();

    // Stop all Exchange UI timers and release WinRT visual references cleanly on MainWindow.Closed.
    void shutdown_on_ui_thread();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace betteram::runtime
