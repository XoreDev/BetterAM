#include "live_exchange_ui.hpp"

#include "betteram/core/autoeq_importer.hpp"
#include "betteram/core/custom_theme_importer.hpp"
#include "betteram/core/dsp_graph.hpp"
#include "betteram/core/i18n.hpp"
#include "betteram/core/listening_stats.hpp"
#include "betteram/core/mixtape_recorder.hpp"
#include "betteram/core/playback_effects_dsp.hpp"
#include "betteram/core/smart_dj_planner.hpp"
#include "runtime/audio_telemetry_shm.hpp"
#include "runtime/live_audio_hook.hpp"
#include "win/package_attach.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <shellapi.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Navigation.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Windows.Media.Control.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace betteram::runtime {

namespace {

std::mutex g_services_mu;
LiveExchangeUi::RuntimeServices g_services{};

LiveExchangeUi::RuntimeServices copy_runtime_services() {
    std::scoped_lock lk(g_services_mu);
    return g_services;
}

namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxa = winrt::Microsoft::UI::Xaml::Automation;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxi = winrt::Microsoft::UI::Xaml::Input;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;
namespace wui = winrt::Windows::UI;

wui::Color to_color(betteram::core::Rgba8 c) noexcept {
    return wui::Color{c.a, c.r, c.g, c.b};
}

winrt::hstring to_hstr(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return winrt::hstring(w);
}

std::string from_hstr(const winrt::hstring& h) {
    const std::wstring_view w(h);
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return out;
}

double now_seconds() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration<double>(now).count();
}

struct ExchangeCatalogItem {
    std::string id;
    std::string name;
    std::string category;        // "theme", "audio", "feature", "bundle"
    std::string group;           // Sub-filter group (ThemeCatalogMeta::group / PlaybackEffectMeta::group)
    std::string kind_label;      // Plain-English label shown softly under title
    std::string description;
    std::string active_feedback; // Concrete live status shown on active pill & banner
    std::string tag;             // Optional quiet highlight (e.g. "Popular", "0.85x")
    std::string theme_id;
    std::string dsp_id;
    betteram::core::ColorScheme default_scheme{betteram::core::ColorScheme::Dark};
    std::optional<betteram::core::PlaybackEffectId> effect_id;
    float playback_rate_override{0.0f};
    bool is_custom_theme{false};
};

bool is_studio_or_ux_feature_id(const std::string& id) noexcept {
    return id == "betteram-sing-karaoke" ||
           id == "betteram-sing-isolate" ||
           id == "atmos-loudness-leveler" ||
           id == "moveable-playbar" ||
           id == "lyrics-centered-focus" ||
           id == "animated-covers" ||
           id == "spinning-artwork" ||
           id == "hover-time-preview" ||
           id == "song-info-panel";
}

std::string format_duration_friendly(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
    const auto total_min = static_cast<std::int64_t>(std::lround(seconds / 60.0));
    if (total_min < 60) {
        return std::to_string(total_min) + " min";
    }
    const double hrs = seconds / 3600.0;
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(hrs >= 100.0 ? 0 : 1) << hrs << " hrs";
    return oss.str();
}

std::string format_hour_12h(int hour24) {
    const int h = std::clamp(hour24, 0, 23);
    if (h == 0) return "12 AM";
    if (h < 12) return std::to_string(h) + " AM";
    if (h == 12) return "12 PM";
    return std::to_string(h - 12) + " PM";
}

std::string format_recent_timestamp(std::int64_t unix_sec) {
    if (unix_sec <= 0) return "";
    const std::time_t tt = static_cast<std::time_t>(unix_sec);
    std::tm tm_buf{};
    if (localtime_s(&tm_buf, &tt) != 0) return "";
    std::ostringstream oss;
    static constexpr const char* kMonths[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    const int mon = std::clamp(tm_buf.tm_mon, 0, 11);
    const int h12 = (tm_buf.tm_hour % 12 == 0) ? 12 : (tm_buf.tm_hour % 12);
    oss << kMonths[mon] << " " << tm_buf.tm_mday << ", "
        << h12 << ":" << std::setw(2) << std::setfill('0') << tm_buf.tm_min
        << (tm_buf.tm_hour >= 12 ? " PM" : " AM");
    return oss.str();
}

const char* playbar_position_label(std::uint8_t pos) noexcept {
    switch (pos) {
        case 1u: return "Bottom Dock";
        case 2u: return "Floating Pill";
        default: return "Top";
    }
}

const char* theme_format_label(betteram::core::ThemeSourceFormat fmt) noexcept {
    switch (fmt) {
        case betteram::core::ThemeSourceFormat::SpicetifyIni: return "Spicetify INI";
        case betteram::core::ThemeSourceFormat::CssVariables: return "CSS";
        default: return "JSON";
    }
}

std::string format_countdown_mm_ss(std::int32_t total_sec) {
    const std::int32_t clamped = std::max<std::int32_t>(0, total_sec);
    const std::int32_t mm = clamped / 60;
    const std::int32_t ss = clamped % 60;
    std::ostringstream oss;
    oss << mm << ":" << std::setw(2) << std::setfill('0') << ss << " left";
    return oss.str();
}

std::string format_time_mm_ss(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
    const auto total = static_cast<std::int64_t>(std::floor(seconds + 0.001));
    const auto mm = total / 60;
    const auto ss = total % 60;
    std::ostringstream oss;
    oss << std::setw(2) << std::setfill('0') << mm << ":" << std::setw(2) << std::setfill('0') << ss;
    return oss.str();
}

std::string format_bytes_friendly(std::uint64_t bytes) {
    std::ostringstream oss;
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        oss << std::fixed << std::setprecision(2) << (static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0)) << " GB";
    } else if (bytes >= 1024ULL * 1024ULL) {
        oss << std::fixed << std::setprecision(1) << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << " MB";
    } else if (bytes >= 1024ULL) {
        oss << std::fixed << std::setprecision(0) << (static_cast<double>(bytes) / 1024.0) << " KB";
    } else {
        oss << bytes << " B";
    }
    return oss.str();
}

std::string short_lang_badge(const std::string& code) {
    if (code.starts_with("zh") || code.starts_with("ZH")) return "ZH";
    std::string out;
    for (std::size_t i = 0; i < code.size() && i < 2u; ++i) {
        char c = code[i];
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        out.push_back(c);
    }
    return out.empty() ? "EN" : out;
}

std::string tr_ui(std::string_view key, std::string_view fallback_en) {
    return betteram::core::LocalizationManager::instance().tr(key, fallback_en);
}

std::vector<ExchangeCatalogItem> build_builtin_exchange_items() {
    std::vector<ExchangeCatalogItem> items;

    // 0. Essential Live Fix right at the very top of Playback & Effects (and featured in All)
    const auto* fix_meta = betteram::core::find_playback_effect_meta(betteram::core::PlaybackEffectId::SilentStartFix);
    items.push_back(ExchangeCatalogItem{
        .id = "silent-start-fix",
        .name = "Silent-Start Audio Fix",
        .category = "feature",
        .group = fix_meta ? fix_meta->group : "Playback & Timers",
        .kind_label = "Bug Fix",
        .description = "Fixes the bug where a song starts with no sound until you pause or click the progress bar. Automatically wakes the sound for you.",
        .active_feedback = fix_meta ? fix_meta->active_feedback : "Silent-start watchdog armed",
        .tag = "Essential Fix",
        .effect_id = betteram::core::PlaybackEffectId::SilentStartFix,
    });

    // 0.5. Layout, Lyrics & Motion Features (Studio-level engines like AutoMix, BetterAM Sing, Atmos Leveler,
    // and Night Volume live exclusively in Audio Studio & the Playbar Sing Popover — not duplicated here!)
    items.push_back(ExchangeCatalogItem{
        .id = "moveable-playbar",
        .name = "Moveable Playback Bar",
        .category = "feature",
        .group = "Layout, Lyrics & Motion",
        .kind_label = "Layout",
        .description = "Place Apple Music's playback bar at the top, docked at the bottom, or as a floating pill.",
        .active_feedback = "Custom playbar position active",
        .tag = "",
    });
    items.push_back(ExchangeCatalogItem{
        .id = "lyrics-centered-focus",
        .name = "Centered & Focused Lyrics",
        .category = "feature",
        .group = "Layout, Lyrics & Motion",
        .kind_label = "Lyrics",
        .description = "Centers time-synced lyrics, highlights the sung line, and dims surrounding lines in the main window and MiniPlayer.",
        .active_feedback = "Centered lyrics focus active",
        .tag = "",
    });
    items.push_back(ExchangeCatalogItem{
        .id = "animated-covers",
        .name = "Animated Album Covers",
        .category = "feature",
        .group = "Layout, Lyrics & Motion",
        .kind_label = "Motion",
        .description = "Adds slow breathing motion to album artwork while music is playing.",
        .active_feedback = "Breathing cover motion active",
        .tag = "",
    });
    items.push_back(ExchangeCatalogItem{
        .id = "spinning-artwork",
        .name = "Spinning Vinyl Artwork",
        .category = "feature",
        .group = "Layout, Lyrics & Motion",
        .kind_label = "Motion",
        .description = "Turns Now Playing and MiniPlayer artwork into a rotating 33 RPM disc that pauses with playback.",
        .active_feedback = "33 RPM vinyl spin active",
        .tag = "",
    });
    items.push_back(ExchangeCatalogItem{
        .id = "hover-time-preview",
        .name = "Hover-Time Progress Preview",
        .category = "feature",
        .group = "Layout, Lyrics & Motion",
        .kind_label = "Playback UX",
        .description = "Shows the exact m:ss timestamp above the progress bar as you move the pointer across it.",
        .active_feedback = "Hover timestamp pill armed",
        .tag = "",
    });
    items.push_back(ExchangeCatalogItem{
        .id = "song-info-panel",
        .name = "Live Song Info Card",
        .category = "feature",
        .group = "Layout, Lyrics & Motion",
        .kind_label = "Studio HUD",
        .description = "Shows a collapsible corner card with Lossless or Atmos format, sample rate, BPM, musical key, and active FX.",
        .active_feedback = "Corner Studio HUD visible",
        .tag = "",
    });

    // 1. All 56 Curated Flagship Themes — data-driven from flagship_theme_specs() + flagship_theme_catalog_meta()
    for (const auto& t : betteram::core::flagship_theme_specs()) {
        const auto* meta = betteram::core::find_flagship_theme_meta(t.id);
        items.push_back(ExchangeCatalogItem{
            .id = t.id,
            .name = t.name,
            .category = "theme",
            .group = (meta && !meta->group.empty()) ? meta->group : "Cinema & OLED",
            .kind_label = (meta && !meta->group.empty()) ? ("Theme · " + meta->group) : "Theme",
            .description = (meta && !meta->description.empty()) ? meta->description : "Curated WCAG-verified Apple Music theme.",
            .tag = meta ? meta->tag : "",
            .theme_id = t.id,
            .default_scheme = meta ? meta->default_scheme : betteram::core::ColorScheme::Dark,
        });
    }

    // 2. Playback & Effects — data-driven from builtin_playback_effects()
    // Exclude SilentStartFix (featured at top), plus Studio-owned engines & duplicates that belong exclusively
    // in Audio Studio / Playbar Sing Popover / Moveable Playback Bar:
    // - Automix ("DJ Automix Transitions") -> Audio Studio -> BetterAM AutoMix Studio
    // - KaraokeVocalCut ("Karaoke Vocal Remover") -> Audio Studio -> BetterAM Sing Pro Studio & Playbar Popover
    // - LateNightWhisper ("Night Volume Control") -> Audio Studio -> Live Audio Engine
    // - FloatingPillBar ("Floating Pill Transport Bar") -> Moveable Playback Bar selector
    for (const auto& fx : betteram::core::builtin_playback_effects()) {
        if (fx.id == betteram::core::PlaybackEffectId::SilentStartFix ||
            fx.id == betteram::core::PlaybackEffectId::Automix ||
            fx.id == betteram::core::PlaybackEffectId::KaraokeVocalCut ||
            fx.id == betteram::core::PlaybackEffectId::LateNightWhisper ||
            fx.id == betteram::core::PlaybackEffectId::FloatingPillBar) {
            continue;
        }
        items.push_back(ExchangeCatalogItem{
            .id = fx.key,
            .name = fx.name,
            .category = "feature",
            .group = fx.group,
            .kind_label = fx.kind_label,
            .description = fx.description,
            .active_feedback = fx.active_feedback,
            .tag = fx.tag,
            .effect_id = fx.id,
            .playback_rate_override = fx.playback_rate_override,
        });
    }

    // 3. Headphone, IEM & Sound Profiles (12 profiles — plain-English, Enable / Disable toggleable)
    for (const auto& p : betteram::core::builtin_autoeq_profiles()) {
        std::string friendly_desc;
        std::string kind = p.eq_enabled ? "Headphone EQ" : "Speaker Profile";
        if (p.id == "monitors-neutral") {
            friendly_desc = "Keeps your sound completely neutral with zero EQ changes, ideal for desktop speakers or studio monitors.";
        } else if (p.id == "eq-bass-boost") {
            kind = "Sound Profile";
            friendly_desc = "Adds deep, punchy sub-bass for hip-hop, trap, and electronic tracks while keeping vocals crisp and clean.";
        } else if (p.id == "eq-vocal-clarity") {
            kind = "Sound Profile";
            friendly_desc = "Brings singers, acoustic guitars, and podcasts forward with natural warmth and less muddiness.";
        } else if (p.id == "autoeq-gaming-headset") {
            friendly_desc = "Cleans up boomy bass and sharpens vocals on popular gaming headsets like HyperX Cloud and SteelSeries.";
        } else if (p.id == "autoeq-harman-iem") {
            kind = "Earbud / IEM EQ";
            friendly_desc = "Smooth, natural tuning for wired in-ear monitors and earbuds with clean sub-bass and relaxed treble.";
        } else {
            friendly_desc = "Tunes sound balance for " + p.name + " with smoother bass and clearer vocals" +
                            std::string(p.crossfeed_enabled ? ", plus natural headphone staging." : ".");
        }
        items.push_back(ExchangeCatalogItem{
            .id = p.id,
            .name = p.name,
            .category = "audio",
            .kind_label = kind,
            .description = friendly_desc,
            .dsp_id = p.id,
        });
    }

    // 4. 6 Curated 1-Click Starter Bundles (plain-English matching the simplified names!)
    items.push_back(ExchangeCatalogItem{
        .id = "bundle-cine-night",
        .name = "Cine Night Setup",
        .category = "bundle",
        .kind_label = "1-Click Bundle",
        .description = "Applies the Cine dark theme with Silent-Start Audio Fix, AutoMix, and Animated Lyrics in one click.",
        .tag = "Popular",
        .theme_id = "cine",
        .dsp_id = "monitors-neutral",
        .default_scheme = betteram::core::ColorScheme::Dark,
    });
    items.push_back(ExchangeCatalogItem{
        .id = "bundle-hiphop-bass",
        .name = "Hip-Hop & Trap Bass Setup",
        .category = "bundle",
        .kind_label = "1-Click Bundle",
        .description = "Pairs Pure OLED black theme with Deep Bass Boost, AutoMix, and Silent-Start Audio Fix.",
        .tag = "New",
        .theme_id = "pure-oled",
        .dsp_id = "eq-bass-boost",
        .default_scheme = betteram::core::ColorScheme::Dark,
    });
    items.push_back(ExchangeCatalogItem{
        .id = "bundle-cozy-study",
        .name = "Cozy Late-Night Study",
        .category = "bundle",
        .kind_label = "1-Click Bundle",
        .description = "Combines Catppuccin (Dark) with Night Volume Control, Study & Focus Timer, and Silent-Start Audio Fix.",
        .tag = "New",
        .theme_id = "catppuccin",
        .dsp_id = "eq-vocal-clarity",
        .default_scheme = betteram::core::ColorScheme::Dark,
    });
    items.push_back(ExchangeCatalogItem{
        .id = "bundle-tokyo-gaming",
        .name = "Tokyo Midnight Gaming",
        .category = "bundle",
        .kind_label = "1-Click Bundle",
        .description = "Applies Tokyo Night (Dark) with Gaming Headset EQ, Skip Silent Intros, and Silent-Start Audio Fix.",
        .theme_id = "tokyo-night",
        .dsp_id = "autoeq-gaming-headset",
        .default_scheme = betteram::core::ColorScheme::Dark,
    });
    items.push_back(ExchangeCatalogItem{
        .id = "bundle-mastering-desk",
        .name = "Hi-Fi Audiophile Desk",
        .category = "bundle",
        .kind_label = "1-Click Bundle",
        .description = "Applies Rack 01 (Dark) with Sennheiser HD 600 tuning, Lossless Quality Check, and Silent-Start Audio Fix.",
        .theme_id = "rack-01",
        .dsp_id = "autoeq-sennheiser-hd600",
        .default_scheme = betteram::core::ColorScheme::Dark,
    });
    items.push_back(ExchangeCatalogItem{
        .id = "bundle-sunday-vinyl",
        .name = "Sunday Editorial Setup",
        .category = "bundle",
        .kind_label = "1-Click Bundle",
        .description = "Applies Atelier (Light) with neutral speaker audio, Soft Paper Look, and Album Glow & Warm Sound.",
        .theme_id = "atelier",
        .dsp_id = "monitors-neutral",
        .default_scheme = betteram::core::ColorScheme::Light,
    });

    return items;
}

mux::FrameworkElement find_named_element(const mux::DependencyObject& root, std::wstring_view target_name) {
    if (!root) return nullptr;
    std::vector<mux::DependencyObject> stack{root};
    int visited = 0;
    while (!stack.empty() && visited < 1200) {
        auto cur = stack.back();
        stack.pop_back();
        ++visited;
        if (auto fe = cur.try_as<mux::FrameworkElement>()) {
            if (fe.Name() == target_name) return fe;
        }
        const int n = muxm::VisualTreeHelper::GetChildrenCount(cur);
        if (n > 0 && n <= 48) {
            for (int i = n - 1; i >= 0; --i) {
                if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) {
                    stack.push_back(ch);
                }
            }
        }
    }
    return nullptr;
}

muxc::Grid find_named_grid(const mux::DependencyObject& root, std::wstring_view target_name) {
    if (!root) return nullptr;
    std::vector<mux::DependencyObject> stack{root};
    int visited = 0;
    while (!stack.empty() && visited < 1600) {
        auto cur = stack.back();
        stack.pop_back();
        ++visited;
        if (auto grid = cur.try_as<muxc::Grid>()) {
            if (grid.Name() == target_name) return grid;
        }
        const int n = muxm::VisualTreeHelper::GetChildrenCount(cur);
        if (n > 0 && n <= 48) {
            for (int i = n - 1; i >= 0; --i) {
                if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) {
                    stack.push_back(ch);
                }
            }
        }
    }
    return nullptr;
}

bool parse_bool_setting(const std::optional<std::string>& val, bool default_val) noexcept {
    if (!val || val->empty()) return default_val;
    const std::string low = to_lower(*val);
    if (low == "0" || low == "false" || low == "disabled" || low == "off") return false;
    if (low == "1" || low == "true" || low == "enabled" || low == "on") return true;
    return default_val;
}

std::uint32_t parse_automix_style_setting(const std::string& val) noexcept {
    const std::string low = to_lower(val);
    if (low == "bass-swap" || low == "club-beatmatch") return 1u;
    if (low == "echo" || low == "echo-throw") return 2u;
    if (low == "smooth" || low == "smooth-blend") return 3u;
    if (low == "crossover-sweep" || low == "sweep") return 4u;
    if (low == "loop-drop" || low == "loop-roll") return 5u;
    return 0u;
}

const char* tap_archetype_display_name(std::uint32_t tap_arch) noexcept {
    switch (tap_arch) {
        case 1u: return "Club Beatmatch";
        case 2u: return "Crossover Sweep";
        case 3u: return "Echo Throw";
        case 4u: return "Loop Drop";
        case 5u: return "Rhythmic Tease";
        case 6u: return "Smooth Bloom";
        default: return "Smart Auto";
    }
}

} // namespace

struct LiveExchangeUi::Impl {
    Callbacks cb;
    bool attached{false};
    bool open{false};
    std::string active_category{"theme"};
    std::string search_query;
    std::string active_theme_id{"none"};
    betteram::core::ColorScheme active_scheme{betteram::core::ColorScheme::Dark};
    std::string active_dsp_id{"off"};
    std::unordered_map<std::string, bool> enabled_features;
    std::string status_banner_text{"Changes apply immediately. Click any playlist or tab on the left to return to Apple Music."};

    betteram::core::RehearsalSession rehearsal;
    std::string rehearsal_label;
    betteram::core::ColorScheme pre_rehearsal_scheme{betteram::core::ColorScheme::Dark};

    betteram::core::Rgba8 col_canvas{14, 16, 19, 255};
    betteram::core::Rgba8 col_surface{22, 26, 32, 255};
    betteram::core::Rgba8 col_elevated{31, 37, 46, 255};
    betteram::core::Rgba8 col_hairline{45, 53, 66, 255};
    betteram::core::Rgba8 col_ink{237, 242, 247, 255};
    betteram::core::Rgba8 col_ink_sub{154, 167, 184, 255};
    betteram::core::Rgba8 col_accent{250, 70, 89, 255};

    std::vector<ExchangeCatalogItem> catalog;
    std::unordered_map<std::string, betteram::core::ThemeSpec> theme_spec_map;
    struct CachedThemeSwatch {
        betteram::core::Rgba8 canvas;
        betteram::core::Rgba8 surface;
        betteram::core::Rgba8 elevated;
        betteram::core::Rgba8 hairline;
        betteram::core::Rgba8 ink;
        betteram::core::Rgba8 accent;
        betteram::core::Rgba8 oled;
        bool has_oled{false};
    };
    std::unordered_map<std::string, CachedThemeSwatch> swatch_cache;

    std::string active_theme_group{"All"};
    std::string active_feature_group{"All"};
    bool theme_studio_open{false};
    std::string studio_draft_name{"My Studio Palette"};
    bool studio_draft_light{false};
    int studio_base_preset{0}; // 0=Midnight, 1=Obsidian, 2=Warm Paper, 3=Slate Studio
    std::string studio_draft_accent{"#FA4659"};
    std::string ext_action_note;
    std::unordered_map<std::string, muxc::TextBlock> live_card_pill_txts;
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer card_live_timer{nullptr};
    std::uint64_t last_seen_effects_ui_sync_gen{0ULL};

    muxc::Button sidebar_btn{nullptr};
    muxc::Border sidebar_active_pill{nullptr};
    muxc::TextBlock sidebar_btn_lbl{nullptr};
    winrt::weak_ref<muxc::NavigationView> nav_view;
    winrt::weak_ref<mux::FrameworkElement> content_frame_el;
    winrt::weak_ref<muxc::ContentControl> pane_custom_host;
    muxc::Border overlay_root{nullptr};
    muxc::Border rehearsal_bar{nullptr};
    muxc::TextBlock rehearsal_text{nullptr};
    muxc::TextBlock header_title{nullptr};
    muxc::TextBlock status_text{nullptr};
    muxc::TextBox search_box{nullptr};
    muxc::Border tab_bar_border{nullptr};
    muxc::Button btn_lang_picker{nullptr};
    muxc::Button btn_stock{nullptr};
    muxc::Button btn_keep{nullptr};
    muxc::Button btn_revert{nullptr};
    muxc::StackPanel tabs_panel{nullptr};
    muxc::ScrollViewer subfilter_scroll{nullptr};
    muxc::StackPanel subfilter_panel{nullptr};
    muxc::StackPanel cards_host{nullptr};

    int overlay_stock_row{0};
    int overlay_stock_col{0};
    int overlay_stock_row_span{1};
    int overlay_stock_col_span{1};
    double overlay_stock_top_clearance{0.0};
    bool overlay_match_single_cell{false};

    double last_layout_width{0.0};
    std::size_t last_layout_cols{0};

    // Real-time audio shared memory + Advanced EQ Monitor & BetterAM AutoMix live controls
    AudioTelemetryShmHandle audio_shm;
    bool dsp_master_on{true};
    bool use_custom_eq{false};
    std::uint32_t crossfeed_override{0}; // 0=auto, 1=off, 2=on
    std::uint32_t automix_style{0};      // 0=SmartAuto, 1=ClubBeatmatch, 2=EchoThrow, 3=SmoothBlend, 4=CrossoverSweep, 5=LoopDrop
    float automix_blend_sec{7.0f};       // 5.0 / 7.0 / 9.5
    bool automix_skip_same_album{true};
    bool automix_harmonic_key_lock{true};
    bool automix_spatial_handoff{true};
    bool automix_beat_quantized_mix_now{true};
    bool automix_smart_outro_trim{true};
    std::uint32_t automix_atmos_mode{0u}; // 0=Native Atmos Mix, 1=Mix Atmos in Stereo, 2=Skip Atmos
    std::array<float, kEqBandCount> custom_gains_db{};

    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer meter_timer{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer lcd_mix_timer{nullptr};
    bool lcd_mix_fast_mode{false};
    double lcd_mix_shimmer_phase{0.0};
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager smtc_mgr{nullptr};
    bool smtc_requested{false};
    int smtc_poll_div{0};
    std::string live_now_playing{"No song playing"};
    std::string live_play_state{"Idle"};

    // Apple-style live "Mixing" progress bar glow & archetype badge mounted on Apple Music's top LCD play-bar
    muxc::Border lcd_mixing_glow_bar{nullptr};
    muxm::LinearGradientBrush lcd_mixing_glow_brush{nullptr};
    muxc::Border lcd_mixing_pill{nullptr};
    muxc::TextBlock lcd_mixing_pill_txt{nullptr};
    muxc::Border adv_mix_badge{nullptr};
    muxc::TextBlock adv_mix_badge_txt{nullptr};

    // Live Advanced EQ Monitor & DJ AutoMix widget references (empty vectors — populated strictly on UI thread!)
    muxc::TextBlock adv_now_playing_txt{nullptr};
    muxc::TextBlock adv_engine_badge_txt{nullptr};
    muxc::Border adv_engine_badge{nullptr};
    muxc::TextBlock adv_stream_meta_txt{nullptr};
    muxc::TextBlock adv_levels_txt{nullptr};
    muxc::Border adv_vu_l_bar{nullptr};
    muxc::Border adv_vu_r_bar{nullptr};
    muxc::TextBlock adv_dj_status_txt{nullptr};
    muxc::TextBlock adv_up_next_txt{nullptr};
    muxc::Border adv_deck_a_bar{nullptr};
    muxc::Border adv_deck_b_bar{nullptr};
    muxc::Border adv_mix_prog_bar{nullptr};
    std::vector<muxc::Border> adv_spec_bars;
    std::vector<muxc::Border> adv_eq_curve_bars;
    std::vector<muxc::TextBlock> adv_eq_val_txts;

    // BetterAM Sing Pro (Neural GPU / Instant DSP / Key Transpose / Live Mic) & Atmos Leveler state (persisted + SHM v12)
    bool sing_karaoke_enabled{false};
    float sing_vocal_level{0.15f};        // [0.0..1.5]
    bool sing_vocal_isolate{false};
    bool atmos_leveler_enabled{false};
    std::uint8_t sing_engine_mode{0};     // 0=Instant DSP, 1=Neural Studio GPU (Voc_FT), 2=Neural Inst HQ (Inst_HQ_3)
    float sing_inst_level{1.0f};          // [0.0..1.5]
    std::int8_t sing_pitch_semitones{0};  // [-6..+6]
    bool sing_mic_enabled{false};         // Default false on cold launch (mic privacy)
    float sing_mic_gain{1.0f};            // [0.0..2.0]
    float sing_mic_reverb{0.35f};         // [0.0..1.0]
    float sing_mic_echo{0.15f};           // [0.0..0.6]

    // Layout / Lyrics / Motion / Song Info UX state (persisted + SHM v10 + LiveXamlEngine)
    UxFeatureFlags ux_flags{};

    // Stats & Social tab state
    std::shared_ptr<std::atomic<bool>> alive{std::make_shared<std::atomic<bool>>(true)};
    betteram::core::StatsRange stats_range{betteram::core::StatsRange::Days7};
    bool radar_refreshing{false};
    bool lastfm_authenticating{false};
    std::string social_action_note;
    std::string radar_action_note;
    muxc::TextBlock social_discord_pill_txt{nullptr};
    muxc::TextBlock social_lastfm_pill_txt{nullptr};
    muxc::Border studio_sing_badge{nullptr};
    muxc::TextBlock studio_sing_level_txt{nullptr};
    muxc::TextBlock studio_sing_inst_txt{nullptr};
    muxc::TextBlock studio_sing_pitch_txt{nullptr};
    muxc::TextBlock studio_sing_badge_txt{nullptr};
    muxc::TextBlock studio_sing_mic_gain_txt{nullptr};
    muxc::TextBlock studio_sing_mic_reverb_txt{nullptr};
    muxc::TextBlock studio_sing_mic_echo_txt{nullptr};
    muxc::TextBlock studio_sing_pitch_meter_txt{nullptr};
    muxc::Border studio_sing_mic_bar{nullptr};
    muxc::TextBlock studio_sing_models_status_txt{nullptr};
    muxc::Border studio_sing_dl_track{nullptr};
    muxc::Border studio_sing_dl_bar{nullptr};
    muxc::TextBlock studio_sing_dl_txt{nullptr};
    muxc::Button studio_sing_dl_voc_btn{nullptr};
    muxc::Button studio_sing_dl_inst_btn{nullptr};
    muxc::Button studio_sing_dl_cancel_btn{nullptr};
    int sing_model_poll_div{0};
    bool sing_model_was_downloading{false};
    std::size_t loaded_custom_theme_count{0};
    bool welcome_dismissed{false};
    bool customize_drawer_open{false};
    std::string sound_subtab{"effects"}; // "effects" | "eq" | "studio" | "dj"
    std::string lyrics_subtab{"lyrics"}; // "lyrics" | "sing"
    std::string more_subtab{"presets"};  // "presets" | "stats" | "extensions" | "about"
    bool update_checking{false};
    bool update_installing{false};
    betteram::win::UpdateCheckResult last_update_check{};
    std::string update_status_note;
    std::string update_repo_draft;

    // DJ Lab & Pro tab state and live in-place widget handles
    betteram::core::DjSetCurve dj_set_curve{betteram::core::DjSetCurve::WarmUpBuild};
    betteram::core::DjSetOrderResult dj_built_set{};
    std::vector<betteram::core::ImportedEqProfile> loaded_autoeq_profiles;
    std::string dj_lab_note;
    double draft_loop_a_sec{-1.0};
    double draft_loop_b_sec{-1.0};
    std::string draft_loop_track_key;
    muxc::TextBlock dj_lyrics_status_txt{nullptr};
    muxc::TextBlock dj_rec_badge_txt{nullptr};
    muxc::TextBlock dj_rec_readout_txt{nullptr};
    muxc::Button dj_rec_toggle_btn{nullptr};
    muxc::TextBlock dj_cue_track_txt{nullptr};
    muxc::TextBlock dj_loop_range_txt{nullptr};

    Impl(Callbacks callbacks) : cb(std::move(callbacks)), catalog(build_builtin_exchange_items()) {
        for (auto& spec : betteram::core::flagship_theme_specs()) {
            std::string key = spec.id;
            theme_spec_map.emplace(std::move(key), std::move(spec));
        }
        reload_custom_themes(false);
        if (!cb.data_root.empty()) {
            static_cast<void>(audio_shm.open(cb.data_root));
        }
        load_persisted_state();
        push_audio_controls_to_shm();
        notify_ux_flags_changed();
        if (cb.on_effects_mask_changed) {
            cb.on_effects_mask_changed(compute_effects_mask());
        }
    }

    ~Impl() {
        if (alive) {
            alive->store(false, std::memory_order_release);
        }
    }

    void reload_custom_themes(bool notify_runtime = true) {
        // Remove previous custom theme items & specs cleanly before rescanning.
        std::vector<std::string> old_ids;
        for (const auto& it : catalog) {
            if (it.is_custom_theme) {
                old_ids.push_back(it.theme_id);
            }
        }
        catalog.erase(
            std::remove_if(catalog.begin(), catalog.end(),
                           [](const ExchangeCatalogItem& it) { return it.is_custom_theme; }),
            catalog.end());
        for (const auto& id : old_ids) {
            theme_spec_map.erase(id);
            swatch_cache.erase(id + ":D");
            swatch_cache.erase(id + ":L");
        }

        const auto custom_dir = betteram::core::default_user_themes_dir();
        const auto imported = betteram::core::load_user_themes_from_dir(custom_dir);
        loaded_custom_theme_count = 0;

        // Insert custom themes right before built-in themes so they are easy to spot in Themes tab.
        auto insert_pos = std::find_if(catalog.begin(), catalog.end(), [](const ExchangeCatalogItem& it) {
            return it.category == "theme";
        });
        std::vector<ExchangeCatalogItem> new_items;
        for (const auto& res : imported) {
            if (!res.ok()) continue;
            const std::string tid = res.spec.id;
            theme_spec_map[tid] = res.spec;
            swatch_cache.erase(tid + ":D");
            swatch_cache.erase(tid + ":L");

            const std::string fmt_lbl = theme_format_label(res.format);
            std::string desc = !res.meta.description.empty()
                ? res.meta.description
                : ("Imported user theme (" + fmt_lbl + ") from " + res.source_path.filename().string() + ".");
            new_items.push_back(ExchangeCatalogItem{
                .id = tid,
                .name = res.spec.name.empty() ? tid : res.spec.name,
                .category = "theme",
                .group = "Custom",
                .kind_label = "Custom Theme · " + fmt_lbl,
                .description = std::move(desc),
                .tag = "Custom",
                .theme_id = tid,
                .default_scheme = res.default_scheme,
                .is_custom_theme = true,
            });
            ++loaded_custom_theme_count;
        }
        if (!new_items.empty()) {
            catalog.insert(insert_pos, new_items.begin(), new_items.end());
        }
        if (notify_runtime) {
            const auto svc = copy_runtime_services();
            if (svc.on_custom_themes_reloaded) {
                svc.on_custom_themes_reloaded();
            }
        }
    }

    void notify_ux_flags_changed() {
        if (auto* shm = audio_shm.get()) {
            shm->playbar_position.store(ux_flags.playbar_position <= 2u ? ux_flags.playbar_position : 0u, std::memory_order_release);
            shm->lyrics_centered_focus.store(ux_flags.lyrics_centered_focus ? 1u : 0u, std::memory_order_release);
            shm->animated_covers.store(ux_flags.animated_covers ? 1u : 0u, std::memory_order_release);
            shm->spinning_artwork.store(ux_flags.spinning_artwork ? 1u : 0u, std::memory_order_release);
            shm->hover_time_preview.store(ux_flags.hover_time_preview ? 1u : 0u, std::memory_order_release);
            shm->song_info_panel.store(ux_flags.song_info_panel ? 1u : 0u, std::memory_order_release);
        }
        sync_overlay_playbar_layout();
        const auto svc = copy_runtime_services();
        if (svc.on_ux_flags_changed) {
            svc.on_ux_flags_changed(ux_flags);
        }
    }

    void save_sing_and_atmos_settings() {
        if (!cb.on_save_setting) return;
        auto fmt_f2 = [](float v) {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2) << v;
            return oss.str();
        };
        cb.on_save_setting("audio.sing_karaoke_enabled", sing_karaoke_enabled ? "1" : "0");
        cb.on_save_setting("audio.sing_vocal_isolate", sing_vocal_isolate ? "1" : "0");
        cb.on_save_setting("audio.atmos_leveler_enabled", atmos_leveler_enabled ? "1" : "0");
        const std::string voc_s = fmt_f2(std::clamp(sing_vocal_level, 0.0f, 1.5f));
        cb.on_save_setting("audio.sing_vocal_level", voc_s);
        cb.on_save_setting("sing.vocal_level", voc_s);
        cb.on_save_setting("sing.engine_mode", std::to_string(static_cast<int>(std::min<std::uint8_t>(sing_engine_mode, 2u))));
        cb.on_save_setting("sing.inst_level", fmt_f2(std::clamp(sing_inst_level, 0.0f, 1.5f)));
        cb.on_save_setting("sing.pitch_semitones", std::to_string(static_cast<int>(std::clamp<int>(sing_pitch_semitones, -6, 6))));
        cb.on_save_setting("sing.mic_gain", fmt_f2(std::clamp(sing_mic_gain, 0.0f, 2.0f)));
        cb.on_save_setting("sing.mic_reverb", fmt_f2(std::clamp(sing_mic_reverb, 0.0f, 1.0f)));
        cb.on_save_setting("sing.mic_echo", fmt_f2(std::clamp(sing_mic_echo, 0.0f, 0.6f)));
    }

    void save_ux_settings() {
        if (!cb.on_save_setting) return;
        cb.on_save_setting("ux.playbar_position", std::to_string(static_cast<int>(ux_flags.playbar_position)));
        cb.on_save_setting("ux.lyrics_centered_focus", ux_flags.lyrics_centered_focus ? "1" : "0");
        cb.on_save_setting("ux.animated_covers", ux_flags.animated_covers ? "1" : "0");
        cb.on_save_setting("ux.spinning_artwork", ux_flags.spinning_artwork ? "1" : "0");
        cb.on_save_setting("ux.hover_time_preview", ux_flags.hover_time_preview ? "1" : "0");
        cb.on_save_setting("ux.song_info_panel", ux_flags.song_info_panel ? "1" : "0");
        cb.on_save_setting("ux.layout_style", std::to_string(static_cast<int>(ux_flags.layout_style)));
        cb.on_save_setting("ux.artwork_backdrop", ux_flags.artwork_backdrop ? "1" : "0");
        cb.on_save_setting("ux.dynamic_song_accent", ux_flags.dynamic_song_accent ? "1" : "0");
        cb.on_save_setting("ux.custom_accent_hex", ux_flags.custom_accent_hex);
    }

    std::uint64_t compute_effects_mask() const {
        std::uint64_t mask = 0ULL;
        for (const auto& fx : betteram::core::builtin_playback_effects()) {
            if (is_feature_enabled(fx.key)) {
                mask |= betteram::core::playback_effect_bit(fx.id);
            }
        }
        return mask;
    }

    std::string serialize_custom_gains() const {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1);
        for (std::size_t i = 0; i < kEqBandCount; ++i) {
            if (i > 0) oss << ",";
            oss << custom_gains_db[i];
        }
        return oss.str();
    }

    void push_audio_controls_to_shm() {
        auto* shm = audio_shm.get();
        if (!shm) return;
        const std::uint64_t effects_mask = compute_effects_mask();
        const float req_rate = betteram::core::resolve_playback_rate_override(effects_mask);
        shm->dsp_master_enabled.store(dsp_master_on ? 1u : 0u, std::memory_order_relaxed);
        shm->use_custom_eq.store(use_custom_eq ? 1u : 0u, std::memory_order_relaxed);
        shm->crossfeed_override.store(crossfeed_override, std::memory_order_relaxed);
        shm->night_mode_enabled.store(is_feature_enabled("late-night-whisper") ? 1u : 0u, std::memory_order_relaxed);
        shm->automix_enabled.store(is_feature_enabled("automix") ? 1u : 0u, std::memory_order_relaxed);
        shm->automix_style.store(automix_style, std::memory_order_relaxed);
        shm->automix_blend_seconds.store(automix_blend_sec, std::memory_order_relaxed);
        shm->automix_skip_same_album.store(automix_skip_same_album ? 1u : 0u, std::memory_order_relaxed);
        shm->automix_harmonic_key_lock.store(automix_harmonic_key_lock ? 1u : 0u, std::memory_order_relaxed);
        shm->automix_spatial_handoff.store(automix_spatial_handoff ? 1u : 0u, std::memory_order_relaxed);
        shm->automix_beat_quantized_mix_now.store(automix_beat_quantized_mix_now ? 1u : 0u, std::memory_order_relaxed);
        shm->automix_smart_outro_trim.store(automix_smart_outro_trim ? 1u : 0u, std::memory_order_relaxed);
        shm->automix_atmos_mode.store(automix_atmos_mode, std::memory_order_relaxed);
        shm->effects_enabled_mask.store(effects_mask, std::memory_order_release);
        shm->requested_playback_rate.store(req_rate, std::memory_order_release);
        // SHM v10/v12: BetterAM Sing Pro, Atmos Leveler & Layout/Lyrics/Motion flags
        shm->sing_karaoke_enabled.store(sing_karaoke_enabled ? 1u : 0u, std::memory_order_release);
        shm->sing_vocal_level.store(std::clamp(sing_vocal_level, 0.0f, 1.5f), std::memory_order_release);
        shm->sing_vocal_isolate.store(sing_vocal_isolate ? 1u : 0u, std::memory_order_release);
        shm->atmos_leveler_enabled.store(atmos_leveler_enabled ? 1u : 0u, std::memory_order_release);
        shm->sing_engine_mode.store(std::min<std::uint8_t>(sing_engine_mode, 2u), std::memory_order_release);
        shm->sing_inst_level.store(std::clamp(sing_inst_level, 0.0f, 1.5f), std::memory_order_release);
        shm->sing_pitch_semitones.store(
            static_cast<std::int8_t>(std::clamp<int>(sing_pitch_semitones, -6, 6)),
            std::memory_order_release);
        shm->sing_mic_enabled.store(sing_mic_enabled ? 1u : 0u, std::memory_order_release);
        shm->sing_mic_gain.store(std::clamp(sing_mic_gain, 0.0f, 2.0f), std::memory_order_release);
        shm->sing_mic_reverb.store(std::clamp(sing_mic_reverb, 0.0f, 1.0f), std::memory_order_release);
        shm->sing_mic_echo.store(std::clamp(sing_mic_echo, 0.0f, 0.6f), std::memory_order_release);
        shm->playbar_position.store(ux_flags.playbar_position <= 2u ? ux_flags.playbar_position : 0u, std::memory_order_release);
        shm->lyrics_centered_focus.store(ux_flags.lyrics_centered_focus ? 1u : 0u, std::memory_order_release);
        shm->animated_covers.store(ux_flags.animated_covers ? 1u : 0u, std::memory_order_release);
        shm->spinning_artwork.store(ux_flags.spinning_artwork ? 1u : 0u, std::memory_order_release);
        shm->hover_time_preview.store(ux_flags.hover_time_preview ? 1u : 0u, std::memory_order_release);
        shm->song_info_panel.store(ux_flags.song_info_panel ? 1u : 0u, std::memory_order_release);
        shm->custom_gains_db = custom_gains_db;
        copy_cstr(shm->requested_preset_id, sizeof(shm->requested_preset_id), active_dsp_id.c_str());
        shm->control_generation.fetch_add(1u, std::memory_order_release);
    }

    void load_persisted_state() {
        if (!cb.on_read_setting) return;
        if (auto v = cb.on_read_setting("dsp.profile")) {
            active_dsp_id = *v;
            use_custom_eq = (active_dsp_id == "custom-10band");
        }
        if (auto v = cb.on_read_setting("dsp.custom_eq"); v && !v->empty()) {
            std::stringstream ss(*v);
            std::string tok;
            std::size_t idx = 0;
            while (std::getline(ss, tok, ',') && idx < kEqBandCount) {
                try { custom_gains_db[idx] = std::clamp(std::stof(tok), -12.0f, 12.0f); } catch (...) {}
                ++idx;
            }
        }
        if (auto v = cb.on_read_setting("theme.active")) active_theme_id = *v;
        if (auto v = cb.on_read_setting("theme.scheme")) {
            active_scheme = (*v == "light") ? betteram::core::ColorScheme::Light : betteram::core::ColorScheme::Dark;
        }
        if (auto v = cb.on_read_setting("automix.style")) {
            automix_style = parse_automix_style_setting(*v);
        }
        if (auto v = cb.on_read_setting("automix.blend_sec")) {
            try { automix_blend_sec = std::clamp(std::stof(*v), 3.0f, 12.0f); } catch (...) {}
        }
        automix_skip_same_album = parse_bool_setting(
            cb.on_read_setting(std::string(betteram::core::kSettingAutomixSkipSameAlbum)), true);
        automix_harmonic_key_lock = parse_bool_setting(
            cb.on_read_setting(std::string(betteram::core::kSettingAutomixHarmonicKeyLock)), true);
        automix_spatial_handoff = parse_bool_setting(
            cb.on_read_setting(std::string(betteram::core::kSettingAutomixSpatialHandoff)), true);
        automix_beat_quantized_mix_now = parse_bool_setting(
            cb.on_read_setting(std::string(betteram::core::kSettingAutomixBeatQuantizedMixNow)), true);
        automix_smart_outro_trim = parse_bool_setting(
            cb.on_read_setting(std::string(betteram::core::kSettingAutomixSmartOutroTrim)), true);
        if (auto av = cb.on_read_setting(std::string(betteram::core::kSettingAutomixAtmosMode))) {
            if (*av == "stereo" || *av == "prefer-stereo" || *av == "1") automix_atmos_mode = 1u;
            else if (*av == "skip" || *av == "skip-atmos" || *av == "2") automix_atmos_mode = 2u;
            else automix_atmos_mode = 0u;
        } else {
            automix_atmos_mode = 0u;
        }
        for (const auto& fx : betteram::core::builtin_playback_effects()) {
            const std::string key(fx.key);
            const auto v = cb.on_read_setting("module." + key);
            const bool default_on = (fx.id == betteram::core::PlaybackEffectId::SilentStartFix);
            enabled_features[key] = v.has_value() ? (*v == "enabled") : default_on;
        }
        // Load persisted BetterAM Sing Pro, Atmos Leveler, and Layout/Lyrics/Motion settings
        sing_karaoke_enabled = parse_bool_setting(cb.on_read_setting("audio.sing_karaoke_enabled"), false);
        sing_vocal_isolate = parse_bool_setting(cb.on_read_setting("audio.sing_vocal_isolate"), false);
        atmos_leveler_enabled = parse_bool_setting(cb.on_read_setting("audio.atmos_leveler_enabled"), false);
        if (auto v = cb.on_read_setting("sing.vocal_level"); v && !v->empty()) {
            try { sing_vocal_level = std::clamp(std::stof(*v), 0.0f, 1.5f); } catch (...) {}
        } else if (auto v2 = cb.on_read_setting("audio.sing_vocal_level"); v2 && !v2->empty()) {
            try { sing_vocal_level = std::clamp(std::stof(*v2), 0.0f, 1.5f); } catch (...) {}
        }
        if (auto v = cb.on_read_setting("sing.engine_mode"); v && !v->empty()) {
            try {
                const int m = std::stoi(*v);
                sing_engine_mode = (m >= 0 && m <= 2) ? static_cast<std::uint8_t>(m) : 0u;
            } catch (...) { sing_engine_mode = 0u; }
        }
        if (auto v = cb.on_read_setting("sing.inst_level"); v && !v->empty()) {
            try { sing_inst_level = std::clamp(std::stof(*v), 0.0f, 1.5f); } catch (...) {}
        }
        if (auto v = cb.on_read_setting("sing.pitch_semitones"); v && !v->empty()) {
            try { sing_pitch_semitones = static_cast<std::int8_t>(std::clamp(std::stoi(*v), -6, 6)); } catch (...) {}
        }
        if (auto v = cb.on_read_setting("sing.mic_gain"); v && !v->empty()) {
            try { sing_mic_gain = std::clamp(std::stof(*v), 0.0f, 2.0f); } catch (...) {}
        }
        if (auto v = cb.on_read_setting("sing.mic_reverb"); v && !v->empty()) {
            try { sing_mic_reverb = std::clamp(std::stof(*v), 0.0f, 1.0f); } catch (...) {}
        }
        if (auto v = cb.on_read_setting("sing.mic_echo"); v && !v->empty()) {
            try { sing_mic_echo = std::clamp(std::stof(*v), 0.0f, 0.6f); } catch (...) {}
        }
        // Keep live session mic toggle synced with SHM (never persisted across cold launches for mic privacy).
        if (const auto* shm = audio_shm.get()) {
            sing_mic_enabled = (shm->sing_mic_enabled.load(std::memory_order_acquire) != 0u);
        }
        if (auto v = cb.on_read_setting("ux.playbar_position"); v && !v->empty()) {
            try {
                const int p = std::stoi(*v);
                ux_flags.playbar_position = (p >= 0 && p <= 2) ? static_cast<std::uint8_t>(p) : 0u;
            } catch (...) {
                ux_flags.playbar_position = 0u;
            }
        }
        ux_flags.lyrics_centered_focus = parse_bool_setting(cb.on_read_setting("ux.lyrics_centered_focus"), false);
        ux_flags.animated_covers = parse_bool_setting(cb.on_read_setting("ux.animated_covers"), false);
        ux_flags.spinning_artwork = parse_bool_setting(cb.on_read_setting("ux.spinning_artwork"), false);
        ux_flags.hover_time_preview = parse_bool_setting(cb.on_read_setting("ux.hover_time_preview"), false);
        ux_flags.song_info_panel = parse_bool_setting(cb.on_read_setting("ux.song_info_panel"), false);
        if (auto v = cb.on_read_setting("ux.layout_style"); v && !v->empty()) {
            try {
                const int ls = std::stoi(*v);
                ux_flags.layout_style = (ls >= 0 && ls <= 5) ? static_cast<std::uint8_t>(ls) : 0u;
            } catch (...) {
                ux_flags.layout_style = 0u;
            }
        }
        ux_flags.artwork_backdrop = parse_bool_setting(cb.on_read_setting("ux.artwork_backdrop"), false);
        ux_flags.dynamic_song_accent = parse_bool_setting(cb.on_read_setting("ux.dynamic_song_accent"), false);
        if (auto v = cb.on_read_setting("ux.custom_accent_hex")) {
            ux_flags.custom_accent_hex = *v;
        }
        welcome_dismissed = parse_bool_setting(cb.on_read_setting("ux.welcome_dismissed"), false);

        if (const auto* shm = audio_shm.get()) {
            last_seen_effects_ui_sync_gen = shm->effects_ui_sync_gen.load(std::memory_order_acquire);
        }
    }

    bool is_feature_enabled(const std::string& id) const {
        if (id == "betteram-sing-karaoke") return sing_karaoke_enabled;
        if (id == "betteram-sing-isolate") return sing_vocal_isolate;
        if (id == "atmos-loudness-leveler") return atmos_leveler_enabled;
        if (id == "moveable-playbar") return ux_flags.playbar_position != 0u;
        if (id == "lyrics-centered-focus") return ux_flags.lyrics_centered_focus;
        if (id == "animated-covers") return ux_flags.animated_covers;
        if (id == "spinning-artwork") return ux_flags.spinning_artwork;
        if (id == "hover-time-preview") return ux_flags.hover_time_preview;
        if (id == "song-info-panel") return ux_flags.song_info_panel;
        const auto it = enabled_features.find(id);
        return it != enabled_features.end() && it->second;
    }

    void set_feature_enabled(const std::string& id, bool enabled, bool notify = true) {
        if (is_studio_or_ux_feature_id(id)) {
            if (id == "betteram-sing-karaoke") {
                sing_karaoke_enabled = enabled;
                if (enabled) {
                    sing_vocal_isolate = false;
                    if (sing_inst_level < 0.05f) sing_inst_level = 1.0f;
                }
                if (notify) push_audio_controls_to_shm();
                save_sing_and_atmos_settings();
            } else if (id == "betteram-sing-isolate") {
                sing_vocal_isolate = enabled;
                if (enabled) {
                    sing_karaoke_enabled = false;
                    sing_vocal_level = 1.0f;
                    sing_inst_level = 0.0f;
                } else if (sing_inst_level < 0.05f) {
                    sing_inst_level = 1.0f;
                }
                if (notify) push_audio_controls_to_shm();
                save_sing_and_atmos_settings();
            } else if (id == "atmos-loudness-leveler") {
                atmos_leveler_enabled = enabled;
                if (notify) push_audio_controls_to_shm();
                save_sing_and_atmos_settings();
            } else if (id == "moveable-playbar") {
                ux_flags.playbar_position = enabled ? 2u : 0u;
                save_ux_settings();
            } else if (id == "lyrics-centered-focus") {
                ux_flags.lyrics_centered_focus = enabled;
                save_ux_settings();
            } else if (id == "animated-covers") {
                ux_flags.animated_covers = enabled;
                save_ux_settings();
            } else if (id == "spinning-artwork") {
                ux_flags.spinning_artwork = enabled;
                save_ux_settings();
            } else if (id == "hover-time-preview") {
                ux_flags.hover_time_preview = enabled;
                save_ux_settings();
            } else if (id == "song-info-panel") {
                ux_flags.song_info_panel = enabled;
                save_ux_settings();
            }
            if (notify) {
                push_audio_controls_to_shm();
                notify_ux_flags_changed();
            }
            return;
        }
        if (enabled) {
            // Mutually exclusive toggle groups:
            // 1. Playback speed / rate-override effects (only one speed at a time)
            const auto fx_id = betteram::core::find_playback_effect_by_key(id);
            const auto* fx_meta = fx_id ? betteram::core::find_playback_effect_meta(*fx_id) : nullptr;
            if (fx_meta && fx_meta->playback_rate_override > 0.0f &&
                std::abs(fx_meta->playback_rate_override - 1.0f) >= 0.005f) {
                for (const auto& other : betteram::core::builtin_playback_effects()) {
                    if (other.key != id && other.playback_rate_override > 0.0f &&
                        std::abs(other.playback_rate_override - 1.0f) >= 0.005f &&
                        is_feature_enabled(other.key)) {
                        enabled_features[other.key] = false;
                        if (cb.on_save_setting) cb.on_save_setting("module." + other.key, "disabled");
                    }
                }
            }
            // 2. Sleep timers (20m <-> 10m)
            if (id == "sleep-fade" && is_feature_enabled("quick-sleep-10m")) {
                enabled_features["quick-sleep-10m"] = false;
                if (cb.on_save_setting) cb.on_save_setting("module.quick-sleep-10m", "disabled");
            } else if (id == "quick-sleep-10m" && is_feature_enabled("sleep-fade")) {
                enabled_features["sleep-fade"] = false;
                if (cb.on_save_setting) cb.on_save_setting("module.sleep-fade", "disabled");
            }
            // 3. Corner geometry (sharp <-> ultra-round)
            if (id == "sharp-studio-corners" && is_feature_enabled("ultra-round-corners")) {
                enabled_features["ultra-round-corners"] = false;
                if (cb.on_save_setting) cb.on_save_setting("module.ultra-round-corners", "disabled");
            } else if (id == "ultra-round-corners" && is_feature_enabled("sharp-studio-corners")) {
                enabled_features["sharp-studio-corners"] = false;
                if (cb.on_save_setting) cb.on_save_setting("module.sharp-studio-corners", "disabled");
            }
        }

        enabled_features[id] = enabled;
        if (notify) {
            // Push audio controls to lock-free SHM FIRST (< 1 ms) before synchronous SQLite/JSON writes!
            push_audio_controls_to_shm();
        }
        if (cb.on_save_setting) {
            cb.on_save_setting("module." + id, enabled ? "enabled" : "disabled");
        }
        if (notify) {
            if (cb.on_effects_mask_changed) {
                cb.on_effects_mask_changed(compute_effects_mask());
            }
        }
    }

    const ExchangeCatalogItem* find_catalog_item(const std::string& id) const {
        for (const auto& item : catalog) {
            if (item.id == id) return &item;
        }
        return nullptr;
    }

    std::string format_sing_status_pill() const {
        const auto* shm = audio_shm.get();
        const bool neural_active = shm && (shm->sing_neural_active.load(std::memory_order_acquire) != 0u);
        const bool gpu_dml = shm && (shm->sing_gpu_directml.load(std::memory_order_acquire) != 0u);
        const float inf_ms = shm ? shm->sing_inference_ms.load(std::memory_order_relaxed) : 0.0f;
        const bool voc_ready = shm && (shm->sing_model_voc_ft_ready.load(std::memory_order_acquire) != 0u);
        const bool inst_ready = shm && (shm->sing_model_inst_hq_ready.load(std::memory_order_acquire) != 0u);

        if (sing_karaoke_enabled || sing_vocal_isolate) {
            if (sing_engine_mode != 0u) {
                const int ms_i = static_cast<int>(std::lround(std::max(0.0f, inf_ms)));
                if (neural_active && gpu_dml) {
                    return (ms_i > 0) ? ("DirectML GPU · " + std::to_string(ms_i) + " ms") : "DirectML GPU";
                }
                if (neural_active) {
                    return (ms_i > 0) ? ("Neural CPU · " + std::to_string(ms_i) + " ms") : "Neural CPU";
                }
                const bool req_ready = (sing_engine_mode == 2u) ? inst_ready : voc_ready;
                return req_ready ? "Neural Ready" : "Instant DSP (Model Needed)";
            }
            return "Instant DSP";
        }
        if (sing_pitch_semitones != 0) {
            return std::string("Key ") + (sing_pitch_semitones > 0 ? "+" : "") +
                   std::to_string(static_cast<int>(sing_pitch_semitones)) + " st";
        }
        if (sing_mic_enabled) {
            return "Mic Sing-Along Live";
        }
        if (atmos_leveler_enabled) {
            return "Atmos Leveler (-14 LUFS)";
        }
        return "Bypassed";
    }

    std::string format_live_feature_pill(const ExchangeCatalogItem& item) const {
        const auto* shm = audio_shm.get();
        if (item.id == "betteram-sing-karaoke") {
            const int pct = static_cast<int>(std::lround(std::clamp(sing_vocal_level, 0.0f, 1.5f) * 100.0f));
            return format_sing_status_pill() + " · " + std::to_string(pct) + "% voc";
        }
        if (item.id == "betteram-sing-isolate") {
            return "Acapella Isolate";
        }
        if (item.id == "atmos-loudness-leveler") {
            return "-14 LUFS Leveler";
        }
        if (item.id == "moveable-playbar") {
            return playbar_position_label(ux_flags.playbar_position);
        }
        if (item.id == "lyrics-centered-focus") {
            return "Centered Focus";
        }
        if (item.id == "animated-covers") {
            return "Breathing Covers";
        }
        if (item.id == "spinning-artwork") {
            return "33 RPM Vinyl";
        }
        if (item.id == "hover-time-preview") {
            return "Scrubber Preview";
        }
        if (item.id == "song-info-panel") {
            return "Corner Info HUD";
        }
        if (item.id == "silent-start-fix") {
            if (cb.on_read_setting) {
                const auto fixed = cb.on_read_setting("stats.silent_starts_fixed");
                if (fixed && !fixed->empty() && *fixed != "0") {
                    return "On (" + *fixed + " fixed)";
                }
            }
            return "Watching";
        }
        if (item.id == "sleep-fade") {
            const std::int32_t rem = shm ? shm->sleep_timer_remaining_sec.load(std::memory_order_acquire) : -1;
            return (rem >= 0) ? format_countdown_mm_ss(rem) : "20:00 left";
        }
        if (item.id == "quick-sleep-10m") {
            const std::int32_t rem = shm ? shm->sleep_timer_remaining_sec.load(std::memory_order_acquire) : -1;
            return (rem >= 0) ? format_countdown_mm_ss(rem) : "10:00 left";
        }
        if (item.id == "focus-flow-timer") {
            const std::int32_t rem = shm ? shm->focus_timer_remaining_sec.load(std::memory_order_acquire) : -1;
            return (rem >= 0) ? format_countdown_mm_ss(rem) : "25:00 left";
        }
        if (item.id == "stop-after-song") {
            return "Armed · Current Song";
        }
        if (item.id == "signal-monitor") {
            if (shm && shm->engine_attached.load(std::memory_order_acquire) != 0u) {
                const auto sr = shm->sample_rate_hz.load(std::memory_order_relaxed);
                const auto bd = shm->bit_depth.load(std::memory_order_relaxed);
                const auto ch = shm->channels.load(std::memory_order_relaxed);
                const bool flt = shm->is_ieee_float.load(std::memory_order_relaxed) != 0u;
                if (ch > 2u || shm->track_a_is_atmos.load(std::memory_order_relaxed) != 0u) {
                    return "Dolby Atmos";
                }
                if (sr > 0u) {
                    std::ostringstream oss;
                    if (sr % 1000u == 0u) {
                        oss << (sr / 1000u) << " kHz";
                    } else {
                        oss << std::fixed << std::setprecision(1) << (static_cast<double>(sr) / 1000.0) << " kHz";
                    }
                    if (bd > 0u) {
                        oss << " " << bd << "-bit" << (flt ? " float" : "");
                    }
                    return oss.str();
                }
            }
            return "Live Signal HUD";
        }
        if (item.playback_rate_override > 0.0f && std::abs(item.playback_rate_override - 1.0f) >= 0.005f) {
            std::string base;
            if (item.id == "slowed-reverb-fx") base = "0.85x + Hall";
            else if (item.id == "nightcore-energy-fx") base = "1.18x + Bright";
            else if (item.id == "vaporwave-dream-fx") base = "0.82x + Chorus";
            else {
                std::ostringstream oss;
                oss << std::fixed << std::setprecision(2) << item.playback_rate_override << "x";
                base = oss.str();
            }
            if (shm && shm->avcf_native_overlap_active.load(std::memory_order_acquire) != 0u) {
                const float app = shm->applied_playback_rate.load(std::memory_order_acquire);
                if (app <= 0.01f) return base + " (Queued)";
                if (std::abs(app - item.playback_rate_override) <= 0.02f) return base + " (Live)";
            }
            return base;
        }
        return !item.active_feedback.empty() ? item.active_feedback : "On";
    }

    void update_live_card_pills_tick() {
        if (!open) return;
        if (const auto* shm = audio_shm.get()) {
            const std::uint64_t sync_gen = shm->effects_ui_sync_gen.load(std::memory_order_acquire);
            if (sync_gen != last_seen_effects_ui_sync_gen) {
                last_seen_effects_ui_sync_gen = sync_gen;
                load_persisted_state();
                if (cb.on_effects_mask_changed) {
                    cb.on_effects_mask_changed(compute_effects_mask());
                }
                rebuild_subfilters();
                rebuild_cards();
                return;
            }
        }
        for (const auto& [id, txt] : live_card_pill_txts) {
            if (!txt) continue;
            if (const auto* item = find_catalog_item(id)) {
                txt.Text(to_hstr(format_live_feature_pill(*item)));
            }
        }
        if (active_category == "more" && more_subtab == "stats") {
            update_social_status_pills_in_place();
        } else if ((active_category == "sound" && sound_subtab == "dj") ||
                   (active_category == "lyrics_sing" && lyrics_subtab == "lyrics")) {
            update_dj_lab_live_readouts_in_place();
        }
    }

    void update_dj_lab_live_readouts_in_place() {
        const auto svc = copy_runtime_services();
        if (dj_lyrics_status_txt && svc.get_desktop_lyrics_status) {
            dj_lyrics_status_txt.Text(to_hstr(svc.get_desktop_lyrics_status()));
        }
        const auto* shm = audio_shm.get();
        const bool is_rec = shm && (shm->mixtape_is_recording.load(std::memory_order_acquire) != 0u);
        const bool req_rec = shm && (shm->mixtape_record_requested.load(std::memory_order_acquire) != 0u);
        const float elapsed_s = shm ? shm->mixtape_elapsed_sec.load(std::memory_order_relaxed) : 0.0f;
        const std::uint64_t bytes_w = shm ? shm->mixtape_bytes_written.load(std::memory_order_relaxed) : 0ULL;
        const float peak_lin = shm ? std::max(std::abs(shm->post_peak_l), std::abs(shm->post_peak_r)) : 0.0f;
        if (dj_rec_badge_txt) {
            if (is_rec) {
                dj_rec_badge_txt.Text(to_hstr(tr_ui("status.recording", "Recording")));
                dj_rec_badge_txt.Foreground(brush(col_accent));
            } else if (req_rec) {
                dj_rec_badge_txt.Text(L"Starting...");
                dj_rec_badge_txt.Foreground(brush(col_accent));
            } else {
                dj_rec_badge_txt.Text(to_hstr(tr_ui("status.ready", "Ready")));
                dj_rec_badge_txt.Foreground(brush(col_ink_sub));
            }
        }
        if (dj_rec_readout_txt) {
            std::ostringstream oss;
            oss << "Elapsed: " << format_time_mm_ss(static_cast<double>(elapsed_s))
                << "   |   Size: " << format_bytes_friendly(bytes_w)
                << "   |   Live Peak: " << fmt_db(peak_lin);
            dj_rec_readout_txt.Text(to_hstr(oss.str()));
        }
        if (dj_rec_toggle_btn) {
            const bool active_or_req = is_rec || req_rec;
            dj_rec_toggle_btn.Content(winrt::box_value(to_hstr(
                active_or_req ? tr_ui("btn.stop_rec", "Stop Recording") : "Start Recording (24-bit WAV)")));
            style_action_button(dj_rec_toggle_btn, active_or_req);
        }
        if (dj_cue_track_txt && svc.get_live_track_brief) {
            const auto trk = svc.get_live_track_brief();
            if (!trk.title.empty()) {
                std::string label = trk.title;
                if (!trk.artist.empty()) label += " · " + trk.artist;
                label += "   ·   " + format_time_mm_ss(trk.position_sec) + " / " + format_time_mm_ss(trk.duration_sec);
                dj_cue_track_txt.Text(to_hstr(label));
            } else {
                dj_cue_track_txt.Text(L"Play a song in Apple Music to drop cues or set an A-B loop.");
            }
        }
    }

    void update_social_status_pills_in_place() {
        const auto svc = copy_runtime_services();
        if (!svc.get_social_status) return;
        const auto st = svc.get_social_status();
        if (social_discord_pill_txt) {
            social_discord_pill_txt.Text(to_hstr(st.discord_status_text));
        }
        if (social_lastfm_pill_txt) {
            std::string lfm = st.lastfm_status_text;
            if (st.lastfm_scrobble_count > 0 || st.lastfm_pending_queue_count > 0) {
                std::ostringstream oss;
                oss << st.lastfm_scrobble_count << " scrobbled";
                if (st.lastfm_pending_queue_count > 0) {
                    oss << " · " << st.lastfm_pending_queue_count << " queued";
                }
                lfm = oss.str();
            }
            social_lastfm_pill_txt.Text(to_hstr(lfm));
        }
    }

    static std::string fmt_db(float linear) {
        if (linear < 1e-4f) return "-inf dB";
        const float db = 20.0f * std::log10(linear);
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1) << db << " dB";
        return oss.str();
    }

    static std::string fmt_signed_db(float db) {
        std::ostringstream oss;
        oss << (db > 0.05f ? "+" : "") << std::fixed << std::setprecision(1) << db << " dB";
        return oss.str();
    }

    void refresh_now_playing_smtc() {
        namespace wmc = winrt::Windows::Media::Control;
        if (!smtc_mgr && !smtc_requested) {
            smtc_requested = true;
            try {
                auto op = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
                op.Completed([this](auto const& async_op, winrt::Windows::Foundation::AsyncStatus st) {
                    if (st == winrt::Windows::Foundation::AsyncStatus::Completed) {
                        try { smtc_mgr = async_op.GetResults(); } catch (...) {}
                    }
                });
            } catch (...) {}
            return;
        }
        if (!smtc_mgr) return;
        try {
            wmc::GlobalSystemMediaTransportControlsSession target{nullptr};
            for (const auto& s : smtc_mgr.GetSessions()) {
                const std::string id = from_hstr(s.SourceAppUserModelId());
                if (to_lower(id).find("applemusic") != std::string::npos) {
                    target = s;
                    break;
                }
            }
            if (!target) target = smtc_mgr.GetCurrentSession();
            if (!target) {
                live_now_playing = "No song playing";
                live_play_state = "Idle";
                return;
            }
            const auto info = target.GetPlaybackInfo();
            if (info) {
                const auto st = info.PlaybackStatus();
                if (st == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing) live_play_state = "Playing";
                else if (st == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Paused) live_play_state = "Paused";
                else live_play_state = "Stopped";
            }
            auto pop = target.TryGetMediaPropertiesAsync();
            pop.Completed([this](auto const& aop, winrt::Windows::Foundation::AsyncStatus st) {
                if (st == winrt::Windows::Foundation::AsyncStatus::Completed) {
                    try {
                        if (auto props = aop.GetResults()) {
                            const std::string t = from_hstr(props.Title());
                            const std::string a = from_hstr(props.Artist());
                            if (!t.empty()) {
                                live_now_playing = a.empty() ? t : (t + "  -  " + a);
                            }
                        }
                    } catch (...) {}
                }
            });
        } catch (...) {}
    }

    void update_advanced_monitor_tick() {
        if (!open || active_category != "advanced" || !adv_now_playing_txt) return;

        if (++smtc_poll_div >= 10) {
            smtc_poll_div = 0;
            refresh_now_playing_smtc();
        }

        const auto* shm = audio_shm.get();
        const bool engine_ok = shm && shm->engine_attached.load(std::memory_order_acquire) != 0;
        const std::uint64_t now_ms = GetTickCount64();
        const std::uint64_t last_ms = shm ? shm->last_audio_tick_ms.load(std::memory_order_acquire) : 0;
        const bool flowing = engine_ok && last_ms > 0 && (now_ms >= last_ms) && ((now_ms - last_ms) < 600);

        adv_now_playing_txt.Text(to_hstr(live_now_playing + "   (" + live_play_state + ")"));

        if (adv_engine_badge_txt) {
            if (flowing) adv_engine_badge_txt.Text(L"LIVE AUDIO ENGINE ACTIVE");
            else if (engine_ok) adv_engine_badge_txt.Text(L"AUDIO ENGINE READY (Play a song)");
            else adv_engine_badge_txt.Text(L"CONNECTING TO AUDIO ENGINE...");
        }

        if (shm && adv_stream_meta_txt) {
            const auto sr = shm->sample_rate_hz.load(std::memory_order_relaxed);
            const auto bits = shm->bit_depth.load(std::memory_order_relaxed);
            const auto ch = shm->channels.load(std::memory_order_relaxed);
            const auto dsp_us = shm->last_dsp_us.load(std::memory_order_relaxed);
            const auto bufs = shm->buffers_processed.load(std::memory_order_relaxed);
            const bool is_flt = shm->is_ieee_float.load(std::memory_order_relaxed) != 0;
            const bool atmos = shm->spatial_bypassed.load(std::memory_order_relaxed) != 0;
            char pname[65]{};
            std::memcpy(pname, shm->active_profile_name, 64);
            char amstat[65]{};
            std::memcpy(amstat, shm->live_automix_status, 64);

            std::string fixes = "0";
            if (cb.on_read_setting) {
                if (auto fx = cb.on_read_setting("stats.silent_starts_fixed"); fx && !fx->empty()) fixes = *fx;
            }

            std::ostringstream meta;
            meta << "Active EQ: " << (pname[0] ? pname : "Bypass (Flat)")
                 << "   |   Format: " << (sr ? std::to_string(sr) : "48000") << " Hz "
                 << (bits ? std::to_string(bits) : "32") << "-bit " << (is_flt ? "float" : "PCM")
                 << " " << (atmos ? "Spatial/Atmos (Passthrough)" : (ch == 2 ? "Stereo" : std::to_string(ch) + "ch"))
                 << "   |   DSP: " << dsp_us << " us"
                 << "   |   Live Buffers: " << bufs
                 << "   |   AutoMix: " << (amstat[0] ? amstat : "Idle")
                 << "   |   Silent Starts Fixed: " << fixes;
            if (sr > 48000u) {
                meta << "\nTip: Setting 48 kHz in Windows Sound Settings prevents Apple Music silent starts.";
            }
            adv_stream_meta_txt.Text(to_hstr(meta.str()));
        }

        const float pre_l = flowing ? shm->pre_peak_l : 0.0f;
        const float pre_r = flowing ? shm->pre_peak_r : 0.0f;
        const float post_l = flowing ? shm->post_peak_l : 0.0f;
        const float post_r = flowing ? shm->post_peak_r : 0.0f;
        const float lufs = flowing ? shm->momentary_lufs : -70.0f;

        if (adv_levels_txt) {
            std::ostringstream lv;
            lv << "Pre-EQ Peak: " << fmt_db(std::max(pre_l, pre_r))
               << "     Post-EQ Peak: " << fmt_db(std::max(post_l, post_r))
               << "     Loudness: " << std::fixed << std::setprecision(1) << lufs << " LUFS"
               << "     Preamp: " << fmt_signed_db(shm ? shm->active_preamp_db : 0.0f);
            adv_levels_txt.Text(to_hstr(lv.str()));
        }

        // Update animated L / R VU bars cleanly (max width 340 px)
        if (adv_vu_l_bar) {
            const double wl = std::clamp(static_cast<double>(post_l), 0.0, 1.0) * 340.0;
            adv_vu_l_bar.Width(std::max(4.0, wl));
        }
        if (adv_vu_r_bar) {
            const double wr = std::clamp(static_cast<double>(post_r), 0.0, 1.0) * 340.0;
            adv_vu_r_bar.Width(std::max(4.0, wr));
        }

        // Update BetterAM Sing Pro Studio status badge, live mic pitch meter, and model download progress in place!
        if (studio_sing_badge_txt) {
            const bool any_sing_on = sing_karaoke_enabled || sing_vocal_isolate ||
                                     sing_pitch_semitones != 0 || sing_mic_enabled || atmos_leveler_enabled;
            studio_sing_badge_txt.Text(to_hstr(format_sing_status_pill()));
            studio_sing_badge_txt.Foreground(brush(any_sing_on ? col_accent : col_ink_sub));
            if (studio_sing_badge) {
                studio_sing_badge.BorderBrush(brush(any_sing_on ? col_accent : col_hairline));
            }
        }
        if (shm && (studio_sing_pitch_meter_txt || studio_sing_mic_bar)) {
            const float mic_db = shm->sing_mic_level_db.load(std::memory_order_relaxed);
            const float pitch_hz = shm->sing_pitch_hz.load(std::memory_order_relaxed);
            const float pitch_cents = shm->sing_pitch_cents.load(std::memory_order_relaxed);
            const auto note_arr = unpack_sing_note4(shm->sing_pitch_note_packed.load(std::memory_order_relaxed));
            const std::string note_str(note_arr.data());
            if (studio_sing_pitch_meter_txt) {
                std::ostringstream pm;
                if (sing_mic_enabled && pitch_hz > 20.0f && note_str != "--" && !note_str.empty()) {
                    const int c_i = static_cast<int>(std::lround(pitch_cents));
                    pm << "Note: " << note_str << " (" << (c_i >= 0 ? "+" : "") << c_i << "c · "
                       << static_cast<int>(std::lround(pitch_hz)) << " Hz)  |  Mic: "
                       << std::fixed << std::setprecision(1) << std::clamp(mic_db, -96.0f, 0.0f) << " dB";
                } else {
                    const int db_i = static_cast<int>(std::lround(std::clamp(mic_db, -96.0f, 0.0f)));
                    pm << "Note: --  |  Mic: " << db_i << " dB";
                }
                studio_sing_pitch_meter_txt.Text(to_hstr(pm.str()));
            }
            if (studio_sing_mic_bar) {
                const double norm = sing_mic_enabled
                    ? std::clamp((static_cast<double>(mic_db) + 60.0) / 60.0, 0.0, 1.0)
                    : 0.0;
                studio_sing_mic_bar.Width(std::max(4.0, norm * 220.0));
            }
        }
        if (studio_sing_models_status_txt) {
            if (++sing_model_poll_div >= (sing_model_was_downloading ? 1 : 4)) {
                sing_model_poll_div = 0;
                const auto svc = copy_runtime_services();
                if (svc.get_sing_model_status) {
                    const auto st = svc.get_sing_model_status();
                    sing_model_was_downloading = st.downloading;
                    std::ostringstream ms;
                    ms << "onnxruntime.dll: " << (st.onnxruntime_ready ? "Ready" : "Missing")
                       << "   |   Voc_FT: " << (st.voc_ft_ready ? "Ready" : "Not Installed")
                       << "   |   Inst_HQ_3: " << (st.inst_hq_ready ? "Ready" : "Not Installed");
                    studio_sing_models_status_txt.Text(to_hstr(ms.str()));
                    if (studio_sing_dl_track) {
                        studio_sing_dl_track.Visibility(st.downloading ? mux::Visibility::Visible : mux::Visibility::Collapsed);
                    }
                    if (studio_sing_dl_bar) {
                        studio_sing_dl_bar.Width(std::max(4.0, std::clamp(static_cast<double>(st.download_progress), 0.0, 1.0) * 320.0));
                    }
                    if (studio_sing_dl_txt) {
                        if (st.downloading) {
                            const int pct = static_cast<int>(std::lround(std::clamp(st.download_progress, 0.0f, 1.0f) * 100.0f));
                            std::ostringstream ds;
                            ds << (st.status_text.empty() ? "Downloading neural models..." : st.status_text)
                               << " (" << pct << "%)";
                            if (st.bytes_total > 0u) {
                                const double dl_mb = static_cast<double>(st.bytes_downloaded) / (1024.0 * 1024.0);
                                const double tot_mb = static_cast<double>(st.bytes_total) / (1024.0 * 1024.0);
                                ds << " · " << std::fixed << std::setprecision(1) << dl_mb << " / " << tot_mb << " MB";
                            }
                            studio_sing_dl_txt.Text(to_hstr(ds.str()));
                            studio_sing_dl_txt.Visibility(mux::Visibility::Visible);
                        } else if (!st.status_text.empty() && (!st.voc_ft_ready || !st.onnxruntime_ready)) {
                            studio_sing_dl_txt.Text(to_hstr(st.status_text));
                            studio_sing_dl_txt.Visibility(mux::Visibility::Visible);
                        } else {
                            studio_sing_dl_txt.Visibility(mux::Visibility::Collapsed);
                        }
                    }
                    if (studio_sing_dl_voc_btn) {
                        studio_sing_dl_voc_btn.IsEnabled(!st.downloading && !st.voc_ft_ready);
                        studio_sing_dl_voc_btn.Content(winrt::box_value(
                            st.voc_ft_ready ? L"Vocal Studio Model Ready" : L"Download Vocal Studio Model"));
                    }
                    if (studio_sing_dl_inst_btn) {
                        studio_sing_dl_inst_btn.IsEnabled(!st.downloading && !st.inst_hq_ready);
                        studio_sing_dl_inst_btn.Content(winrt::box_value(
                            st.inst_hq_ready ? L"Inst HQ Model Ready" : L"Download Inst HQ Model"));
                    }
                    if (studio_sing_dl_cancel_btn) {
                        studio_sing_dl_cancel_btn.Visibility(st.downloading ? mux::Visibility::Visible : mux::Visibility::Collapsed);
                    }
                }
            }
        }

        // Update Live BetterAM AutoMix Deck A / Deck B meters, Key, BPM, Stretch, Key-Lock & Live Badge!
        if (shm) {
            const float bpm = shm->live_bpm.load(std::memory_order_relaxed);
            const std::uint32_t phase = shm->automix_phase.load(std::memory_order_relaxed);
            const std::uint32_t arch = shm->automix_archetype.load(std::memory_order_relaxed);
            const std::uint32_t tap_arch = shm->avcf_transition_archetype.load(std::memory_order_relaxed);
            const float prog = shm->automix_progress.load(std::memory_order_relaxed);
            const float stretch = shm->wsola_stretch_ratio.load(std::memory_order_relaxed);
            const float req_tempo = shm->avcf_requested_tempo_ratio.load(std::memory_order_relaxed);
            const float pitch_st = shm->avcf_pitch_semitones.load(std::memory_order_relaxed);
            const float vduck = shm->vocal_duck_db.load(std::memory_order_relaxed);
            const float lvl_a = flowing ? shm->deck_a_level.load(std::memory_order_relaxed) : 0.0f;
            const float lvl_b = flowing ? shm->deck_b_level.load(std::memory_order_relaxed) : 0.0f;
            const bool native_avcf = shm->avcf_native_overlap_active.load(std::memory_order_acquire) != 0;
            const std::uint32_t dual_streams = shm->dual_wasapi_streams_active.load(std::memory_order_relaxed);
            const bool overlap_now =
                (shm->avcf_overlap_in_progress.load(std::memory_order_relaxed) != 0) || (dual_streams >= 2u);
            const float up_bpm = shm->up_next_bpm.load(std::memory_order_relaxed);
            const float up_dur = shm->up_next_duration_sec.load(std::memory_order_relaxed);
            const float plan_adv = shm->planned_advance_sec.load(std::memory_order_relaxed);
            char keybuf[25]{};
            std::memcpy(keybuf, shm->live_key_label, 24);
            char un_title[65]{};
            std::memcpy(un_title, shm->up_next_title, 64);
            char un_artist[65]{};
            std::memcpy(un_artist, shm->up_next_artist, 64);
            char un_key[25]{};
            std::memcpy(un_key, shm->up_next_key_label, 24);
            char un_harm[33]{};
            std::memcpy(un_harm, shm->up_next_harmonic_label, 32);
            char plan_arch[33]{};
            std::memcpy(plan_arch, shm->planned_archetype_label, 32);
            char mix_badge[97]{};
            std::memcpy(mix_badge, shm->live_mix_badge, 96);

            if (adv_mix_badge && adv_mix_badge_txt) {
                if (overlap_now || phase == 3u) {
                    const int pct = static_cast<int>(std::lround(std::clamp(prog, 0.0f, 1.0f) * 100.0f));
                    std::string badge_str = "MIXING  •  ";
                    if (mix_badge[0]) badge_str += mix_badge;
                    else if (plan_arch[0]) badge_str += plan_arch;
                    else badge_str += tap_archetype_display_name(tap_arch);
                    badge_str += "  (" + std::to_string(pct) + "%)";
                    adv_mix_badge_txt.Text(to_hstr(badge_str));
                    adv_mix_badge_txt.Foreground(brush(betteram::core::Rgba8{255, 255, 255, 255}));
                    adv_mix_badge.Background(brush(betteram::core::Rgba8{250, 45, 85, 235}));
                    adv_mix_badge.BorderBrush(brush(betteram::core::Rgba8{255, 130, 165, 255}));
                    adv_mix_badge.Visibility(mux::Visibility::Visible);
                } else if (mix_badge[0]) {
                    adv_mix_badge_txt.Text(to_hstr(std::string("NEXT: ") + mix_badge));
                    adv_mix_badge_txt.Foreground(brush(col_accent));
                    adv_mix_badge.Background(brush(col_elevated));
                    adv_mix_badge.BorderBrush(brush(col_hairline));
                    adv_mix_badge.Visibility(mux::Visibility::Visible);
                } else {
                    adv_mix_badge.Visibility(mux::Visibility::Collapsed);
                }
            }

            if (adv_dj_status_txt) {
                const char* arch_name = (tap_arch >= 1u && tap_arch <= 6u)
                    ? tap_archetype_display_name(tap_arch)
                    : ((arch == 1u) ? "Club Beatmatch"
                     : (arch == 2u) ? "Crossover Sweep"
                     : (arch == 3u) ? "Echo Throw"
                     : (arch == 4u) ? "Smooth Blend"
                                    : "Smart Auto");
                std::ostringstream dj;
                if (overlap_now) {
                    dj << "MIXING [" << (plan_arch[0] ? plan_arch : arch_name) << "] "
                       << static_cast<int>(std::lround(std::clamp(prog, 0.0f, 1.0f) * 100.0f)) << "%";
                } else if (phase == 1u) {
                    dj << "Pre-Mix Reverb Bloom";
                } else if (phase == 2u) {
                    dj << "Holding Tail -> Cueing Next Song";
                } else if (phase == 3u) {
                    dj << "MIXING [" << arch_name << "] " << static_cast<int>(std::lround(prog * 100.0f)) << "%";
                } else {
                    dj << (is_feature_enabled("automix")
                               ? (native_avcf ? "BetterAM AutoMix ON (Native Dual-Deck)" : "BetterAM AutoMix ON")
                               : "BetterAM AutoMix OFF (Mix Now ready)");
                }
                dj << "   |   Tempo: ~" << static_cast<int>(std::lround(bpm)) << " BPM"
                   << "   |   Key: " << (keybuf[0] ? keybuf : "Analyzing...");
                const float eff_ratio = (overlap_now && std::abs(req_tempo - 1.0f) > 0.002f) ? req_tempo : stretch;
                const float stretch_pct = (eff_ratio - 1.0f) * 100.0f;
                if (std::abs(stretch_pct) >= 0.3f) {
                    dj << "   |   Tempo Lock: " << (stretch_pct > 0 ? "+" : "")
                       << std::fixed << std::setprecision(1) << stretch_pct << "%";
                }
                if (std::abs(pitch_st) >= 0.5f && automix_harmonic_key_lock) {
                    dj << "   |   Key-Lock: " << (pitch_st > 0.0f ? "+1 st" : "-1 st");
                }
                if (vduck < -0.5f) {
                    dj << "   |   Vocal Carve: " << std::fixed << std::setprecision(1) << vduck << " dB";
                }
                const bool a_atmos = (shm->track_a_is_atmos.load(std::memory_order_relaxed) != 0u);
                const std::uint32_t a_ch = shm->track_a_tap_channels.load(std::memory_order_relaxed);
                const float a_sc = shm->track_a_soundcheck_lufs.load(std::memory_order_relaxed);
                const float atrim = shm->avcf_atmos_gain_trim_db.load(std::memory_order_relaxed);
                if (a_atmos) {
                    dj << "   |   Dolby Atmos" << (a_ch >= 6u ? (" (" + std::to_string(a_ch) + "ch)") : "");
                }
                if (a_sc > -55.0f && a_sc < -1.0f) {
                    dj << "   |   SoundCheck: " << std::fixed << std::setprecision(1) << a_sc << " LUFS";
                }
                if (std::abs(atrim) >= 0.3f) {
                    dj << "   |   Level Trim: " << (atrim > 0.0f ? "+" : "")
                       << std::fixed << std::setprecision(1) << atrim << " dB";
                }
                adv_dj_status_txt.Text(to_hstr(dj.str()));
            }
            if (adv_up_next_txt) {
                const char* engine_mode = overlap_now ? "Active Dual-Deck Tap"
                                        : native_avcf ? "Native Dual-Deck"
                                                      : "Fallback";
                std::ostringstream un;
                un << "Engine: " << engine_mode << "   |   ";
                if (un_title[0]) {
                    un << "Up Next: " << un_title;
                    if (un_artist[0]) un << " - " << un_artist;
                    if (up_bpm >= 40.0f) {
                        un << " (~" << static_cast<int>(std::lround(up_bpm)) << " BPM";
                        if (un_key[0]) un << ", " << un_key;
                        un << ")";
                    } else if (un_key[0]) {
                        un << " (" << un_key << ")";
                    }
                    if (un_harm[0]) {
                        un << " [" << un_harm << "]";
                    }
                } else if (up_dur > 1.0f) {
                    const int total_s = static_cast<int>(std::lround(up_dur));
                    const int mins = total_s / 60;
                    const int secs = total_s % 60;
                    un << "Next: Queued in Apple Music (" << mins << ":"
                       << std::setw(2) << std::setfill('0') << secs << ")";
                } else {
                    un << "Up Next: Waiting for next song";
                }
                if (plan_arch[0]) {
                    un << "   |   Next Mix: ";
                    if (plan_adv >= 1.0f && std::strcmp(plan_arch, "Album Gapless") != 0 &&
                        std::strcmp(plan_arch, "Gapless Album Continuity") != 0) {
                        un << std::fixed << std::setprecision(1) << plan_adv << "s " << plan_arch;
                    } else {
                        un << plan_arch;
                    }
                }
                adv_up_next_txt.Text(to_hstr(un.str()));
            }
            if (adv_deck_a_bar) {
                adv_deck_a_bar.Width(std::max(4.0, std::clamp(static_cast<double>(lvl_a), 0.0, 1.0) * 340.0));
            }
            if (adv_deck_b_bar) {
                adv_deck_b_bar.Width(std::max(4.0, std::clamp(static_cast<double>(lvl_b), 0.0, 1.0) * 340.0));
            }
            if (adv_mix_prog_bar) {
                const double wp = (phase == 1u) ? 28.0 : (std::clamp(static_cast<double>(prog), 0.0, 1.0) * 340.0);
                adv_mix_prog_bar.Width(std::max(4.0, wp));
            }
        }

        // Compute displayed EQ curve (live SHM applied curve or instant local preview if paused)
        std::array<float, kEqBandCount> eq_db{};
        if (dsp_master_on) {
            if (use_custom_eq) {
                eq_db = custom_gains_db;
            } else if (shm && active_dsp_id != "off" && !active_dsp_id.empty()) {
                eq_db = shm->applied_eq_db;
                bool all_zero = true;
                for (float v : eq_db) if (std::abs(v) > 0.05f) all_zero = false;
                if (all_zero) {
                    for (const auto& p : betteram::core::builtin_autoeq_profiles()) {
                        if (p.id == active_dsp_id) {
                            eq_db = compute_profile_10band_response_db(p, 48000.0);
                            break;
                        }
                    }
                }
            }
        }

        // Update 10 live spectrum bars + EQ gain curve bars!
        for (std::size_t i = 0; i < kEqBandCount; ++i) {
            if (i < adv_spec_bars.size() && adv_spec_bars[i]) {
                const float e = flowing ? std::clamp(shm->band_energy[i], 0.0f, 1.0f) : 0.04f;
                adv_spec_bars[i].Height(std::max(4.0, static_cast<double>(e) * 110.0));
            }
            if (i < adv_eq_curve_bars.size() && adv_eq_curve_bars[i]) {
                // Map [-12..+12 dB] -> bar height [4..110 px] centered at 55 px
                const double norm = std::clamp((static_cast<double>(eq_db[i]) + 12.0) / 24.0, 0.0, 1.0);
                adv_eq_curve_bars[i].Height(std::max(4.0, norm * 110.0));
            }
            if (i < adv_eq_val_txts.size() && adv_eq_val_txts[i]) {
                adv_eq_val_txts[i].Text(to_hstr(fmt_signed_db(eq_db[i])));
            }
        }
    }

    void update_lcd_mixing_visuals_tick() {
        const auto* shm = audio_shm.get();
        if (!shm || !lcd_mixing_glow_bar) return;

        const bool engine_ok = shm->engine_attached.load(std::memory_order_acquire) != 0;
        const std::uint64_t now_ms = GetTickCount64();
        const std::uint64_t last_ms = shm->last_audio_tick_ms.load(std::memory_order_acquire);
        const bool flowing = engine_ok && last_ms > 0u && (now_ms >= last_ms) && ((now_ms - last_ms) < 800u);
        const std::uint32_t phase = shm->automix_phase.load(std::memory_order_relaxed);
        const bool mixing_now = flowing &&
            ((shm->avcf_overlap_in_progress.load(std::memory_order_acquire) != 0u) || (phase == 3u));

        if (!mixing_now) {
            if (lcd_mixing_glow_bar.Visibility() != mux::Visibility::Collapsed) {
                lcd_mixing_glow_bar.Visibility(mux::Visibility::Collapsed);
            }
            if (lcd_mix_fast_mode && lcd_mix_timer) {
                lcd_mix_fast_mode = false;
                lcd_mix_timer.Interval(std::chrono::milliseconds(200));
            }
            return;
        }

        if (!lcd_mix_fast_mode && lcd_mix_timer) {
            lcd_mix_fast_mode = true;
            lcd_mix_timer.Interval(std::chrono::milliseconds(50)); // Smooth 20 fps shimmer ONLY while mixing!
        }

        lcd_mix_shimmer_phase += 0.065;
        if (lcd_mix_shimmer_phase >= 1.0) lcd_mix_shimmer_phase -= 1.0;

        if (lcd_mixing_glow_brush) {
            const double p = lcd_mix_shimmer_phase;
            lcd_mixing_glow_brush.StartPoint(winrt::Windows::Foundation::Point{static_cast<float>(p - 0.35), 0.5f});
            lcd_mixing_glow_brush.EndPoint(winrt::Windows::Foundation::Point{static_cast<float>(p + 0.95), 0.5f});
        }

        const double pulse = 0.78 + 0.22 * std::sin(lcd_mix_shimmer_phase * 6.28318530718);
        lcd_mixing_glow_bar.Opacity(pulse);
        if (lcd_mixing_glow_bar.Visibility() != mux::Visibility::Visible) {
            lcd_mixing_glow_bar.Visibility(mux::Visibility::Visible);
        }
    }

    void mount_lcd_mixing_visuals(const mux::FrameworkElement& root) {
        if (lcd_mixing_glow_bar || !root) return;
        auto lcd_grid = find_named_grid(root, L"LCD");
        if (!lcd_grid) return;

        // Animated Apple-style pink/coral/violet gradient progress-bar glow along the bottom edge of #LCD.
        muxm::LinearGradientBrush grad;
        grad.StartPoint(winrt::Windows::Foundation::Point{0.0f, 0.5f});
        grad.EndPoint(winrt::Windows::Foundation::Point{1.0f, 0.5f});
        grad.SpreadMethod(muxm::GradientSpreadMethod::Reflect);
        auto add_stop = [&](double off, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
            muxm::GradientStop gs;
            gs.Offset(off);
            gs.Color(wui::Color{a, r, g, b});
            grad.GradientStops().Append(gs);
        };
        add_stop(0.00, 250, 45, 85, 255);   // Apple Music Pink
        add_stop(0.35, 255, 118, 138, 255); // Luminous Coral
        add_stop(0.68, 191, 90, 242, 255);  // Electric Violet
        add_stop(1.00, 250, 45, 85, 255);   // Loop seamless
        lcd_mixing_glow_brush = grad;

        lcd_mixing_glow_bar = muxc::Border();
        lcd_mixing_glow_bar.Name(L"BETTERAM_LiveMixingGlowBar");
        lcd_mixing_glow_bar.Height(3.5);
        lcd_mixing_glow_bar.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
        lcd_mixing_glow_bar.VerticalAlignment(mux::VerticalAlignment::Bottom);
        lcd_mixing_glow_bar.CornerRadius(mux::CornerRadius{2, 2, 2, 2});
        lcd_mixing_glow_bar.Background(grad);
        lcd_mixing_glow_bar.IsHitTestVisible(false);
        lcd_mixing_glow_bar.Visibility(mux::Visibility::Collapsed);
        muxc::Canvas::SetZIndex(lcd_mixing_glow_bar, 60);

        const auto cols = lcd_grid.ColumnDefinitions().Size();
        const auto rows = lcd_grid.RowDefinitions().Size();
        if (cols > 1) muxc::Grid::SetColumnSpan(lcd_mixing_glow_bar, static_cast<int>(cols));
        if (rows > 1) muxc::Grid::SetRow(lcd_mixing_glow_bar, static_cast<int>(rows - 1));

        lcd_grid.Children().Append(lcd_mixing_glow_bar);

        if (auto dq = lcd_grid.DispatcherQueue()) {
            lcd_mix_timer = dq.CreateTimer();
            lcd_mix_timer.Interval(std::chrono::milliseconds(200));
            lcd_mix_timer.IsRepeating(true);
            lcd_mix_timer.Tick([this](auto const&, auto const&) {
                try { update_lcd_mixing_visuals_tick(); } catch (...) {}
            });
            lcd_mix_timer.Start();
        }
    }

    void sync_meter_timer() {
        const bool should_run =
            open && ((active_category == "sound" && sound_subtab == "studio") ||
                     (active_category == "lyrics_sing" && lyrics_subtab == "sing"));
        if (should_run) {
            if (!meter_timer && overlay_root) {
                if (auto dq = overlay_root.DispatcherQueue()) {
                    meter_timer = dq.CreateTimer();
                    meter_timer.Interval(std::chrono::milliseconds(66)); // ~15 fps only while Studio/Sing meter is visible
                    meter_timer.IsRepeating(true);
                    meter_timer.Tick([this](auto const&, auto const&) { update_advanced_monitor_tick(); });
                }
            }
            if (meter_timer && !meter_timer.IsRunning()) {
                smtc_poll_div = 10;
                meter_timer.Start();
            }
        } else if (meter_timer && meter_timer.IsRunning()) {
            meter_timer.Stop();
        }

        // Lightweight 1 Hz timer for live per-card feedback pills, Social status pills & Lyrics/DJ live readouts
        const bool should_run_cards =
            open && ((active_category == "sound" && (sound_subtab == "effects" || sound_subtab == "dj")) ||
                     (active_category == "lyrics_sing" && lyrics_subtab == "lyrics") ||
                     (active_category == "more" && more_subtab == "stats"));
        if (should_run_cards) {
            if (!card_live_timer && overlay_root) {
                if (auto dq = overlay_root.DispatcherQueue()) {
                    card_live_timer = dq.CreateTimer();
                    card_live_timer.Interval(std::chrono::milliseconds(1000));
                    card_live_timer.IsRepeating(true);
                    card_live_timer.Tick([this](auto const&, auto const&) { update_live_card_pills_tick(); });
                }
            }
            if (card_live_timer && !card_live_timer.IsRunning()) {
                card_live_timer.Start();
            }
        } else if (card_live_timer && card_live_timer.IsRunning()) {
            card_live_timer.Stop();
        }
    }

    void build_advanced_monitor_view() {
        if (!cards_host) return;
        cards_host.Children().Clear();
        adv_spec_bars.assign(kEqBandCount, muxc::Border{nullptr});
        adv_eq_curve_bars.assign(kEqBandCount, muxc::Border{nullptr});
        adv_eq_val_txts.assign(kEqBandCount, muxc::TextBlock{nullptr});

        const bool sing_only_mode = (active_category == "lyrics_sing" && lyrics_subtab == "sing");
        const bool audio_studio_mode = !sing_only_mode;
        const double cr = active_card_radius();

        // --- Card 1: Live Now Playing & Audio Engine Status (Audio Studio mode) ---
        muxc::Border status_card;
        status_card.Background(surface_fill());
        status_card.BorderThickness(mux::Thickness{0, 0, 0, 0});
        status_card.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
        status_card.Padding(mux::Thickness{18, 16, 18, 16});

        muxc::StackPanel sc_body;
        sc_body.Spacing(10.0);

        muxc::Grid sc_top;
        muxc::ColumnDefinition sc0, sc1;
        sc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        sc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        sc_top.ColumnDefinitions().Append(sc0);
        sc_top.ColumnDefinitions().Append(sc1);

        muxc::StackPanel np_col;
        np_col.Spacing(2.0);
        muxc::TextBlock np_lbl;
        np_lbl.Text(L"Now playing and audio engine");
        np_lbl.FontSize(12.0);
        np_lbl.Foreground(brush(col_ink_sub));
        np_col.Children().Append(np_lbl);

        adv_now_playing_txt = muxc::TextBlock();
        adv_now_playing_txt.Text(to_hstr(live_now_playing + "   (" + live_play_state + ")"));
        adv_now_playing_txt.FontSize(17.0);
        adv_now_playing_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        adv_now_playing_txt.Foreground(brush(col_ink));
        np_col.Children().Append(adv_now_playing_txt);
        muxc::Grid::SetColumn(np_col, 0);
        sc_top.Children().Append(np_col);

        adv_engine_badge = muxc::Border();
        adv_engine_badge.Background(brush(col_elevated));
        adv_engine_badge.BorderBrush(brush(col_hairline));
        adv_engine_badge.BorderThickness(mux::Thickness{0, 0, 0, 0});
        adv_engine_badge.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
        adv_engine_badge.Padding(mux::Thickness{10, 4, 10, 4});
        adv_engine_badge.VerticalAlignment(mux::VerticalAlignment::Top);
        adv_engine_badge_txt = muxc::TextBlock();
        adv_engine_badge_txt.Text(L"Checking engine...");
        adv_engine_badge_txt.FontSize(11.5);
        adv_engine_badge_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        adv_engine_badge_txt.Foreground(brush(col_accent));
        adv_engine_badge.Child(adv_engine_badge_txt);
        muxc::Grid::SetColumn(adv_engine_badge, 1);
        sc_top.Children().Append(adv_engine_badge);
        sc_body.Children().Append(sc_top);

        adv_stream_meta_txt = muxc::TextBlock();
        adv_stream_meta_txt.Text(L"Play any song in Apple Music to watch live sample rate, DSP load, and EQ changes in real time.");
        adv_stream_meta_txt.FontSize(12.5);
        adv_stream_meta_txt.TextWrapping(mux::TextWrapping::Wrap);
        adv_stream_meta_txt.Foreground(brush(col_ink_sub));
        sc_body.Children().Append(adv_stream_meta_txt);

        // Live L/R VU Meter Bars + Pre/Post Peak readout
        muxc::StackPanel vu_block;
        vu_block.Spacing(6.0);
        vu_block.Margin(mux::Thickness{0, 4, 0, 2});

        auto make_vu_row = [&](const wchar_t* label, muxc::Border& out_bar) {
            muxc::StackPanel r;
            r.Orientation(muxc::Orientation::Horizontal);
            r.Spacing(10.0);
            muxc::TextBlock lt;
            lt.Text(label);
            lt.Width(18.0);
            lt.FontSize(12.0);
            lt.Foreground(brush(col_ink_sub));
            lt.VerticalAlignment(mux::VerticalAlignment::Center);
            r.Children().Append(lt);

            muxc::Border track;
            track.Width(340.0);
            track.Height(10.0);
            track.CornerRadius(mux::CornerRadius{5, 5, 5, 5});
            track.Background(brush(col_canvas));
            track.BorderBrush(brush(col_hairline));
            track.BorderThickness(mux::Thickness{0, 0, 0, 0});

            out_bar = muxc::Border();
            out_bar.Width(6.0);
            out_bar.Height(8.0);
            out_bar.CornerRadius(mux::CornerRadius{4, 4, 4, 4});
            out_bar.HorizontalAlignment(mux::HorizontalAlignment::Left);
            out_bar.Background(brush(col_accent));
            track.Child(out_bar);
            r.Children().Append(track);
            return r;
        };
        vu_block.Children().Append(make_vu_row(L"L", adv_vu_l_bar));
        vu_block.Children().Append(make_vu_row(L"R", adv_vu_r_bar));

        adv_levels_txt = muxc::TextBlock();
        adv_levels_txt.Text(L"Pre-EQ Peak: -inf dB     Post-EQ Peak: -inf dB     Loudness: -70.0 LUFS");
        adv_levels_txt.FontSize(12.0);
        adv_levels_txt.Foreground(brush(col_ink));
        vu_block.Children().Append(adv_levels_txt);
        sc_body.Children().Append(vu_block);

        // Quick master switches row
        muxc::StackPanel master_btns;
        master_btns.Orientation(muxc::Orientation::Horizontal);
        master_btns.Spacing(10.0);

        muxc::Button btn_master;
        btn_master.Content(winrt::box_value(dsp_master_on ? L"EQ Engine: ON (Click to Bypass)" : L"EQ Engine: BYPASSED (Click to Turn On)"));
        style_action_button(btn_master, dsp_master_on);
        btn_master.Click([this](auto const&, auto const&) {
            dsp_master_on = !dsp_master_on;
            push_audio_controls_to_shm();
            build_advanced_monitor_view();
        });
        master_btns.Children().Append(btn_master);

        muxc::Button btn_xf;
        const wchar_t* xf_lbl = (crossfeed_override == 2) ? L"Headphone Crossfeed: ON"
                              : (crossfeed_override == 1) ? L"Headphone Crossfeed: OFF"
                                                          : L"Headphone Crossfeed: Auto";
        btn_xf.Content(winrt::box_value(xf_lbl));
        style_action_button(btn_xf, crossfeed_override == 2);
        btn_xf.Click([this](auto const&, auto const&) {
            crossfeed_override = (crossfeed_override + 1u) % 3u;
            push_audio_controls_to_shm();
            build_advanced_monitor_view();
        });
        master_btns.Children().Append(btn_xf);

        muxc::Button btn_night;
        const bool night_on = is_feature_enabled("late-night-whisper");
        btn_night.Content(winrt::box_value(night_on ? L"Night Volume: ON" : L"Night Volume: OFF"));
        style_action_button(btn_night, night_on);
        btn_night.Click([this, night_on](auto const&, auto const&) {
            set_feature_enabled("late-night-whisper", !night_on);
            build_advanced_monitor_view();
        });
        master_btns.Children().Append(btn_night);

        muxc::Button btn_flat;
        btn_flat.Content(winrt::box_value(L"Reset Flat (0 dB)"));
        style_action_button(btn_flat, false);
        btn_flat.Click([this](auto const&, auto const&) {
            custom_gains_db.fill(0.0f);
            use_custom_eq = false;
            active_dsp_id = "off";
            if (cb.on_apply_dsp) cb.on_apply_dsp("off");
            if (cb.on_save_setting) cb.on_save_setting("dsp.custom_eq", serialize_custom_gains());
            push_audio_controls_to_shm();
            build_advanced_monitor_view();
        });
        master_btns.Children().Append(btn_flat);
        sc_body.Children().Append(master_btns);

        status_card.Child(sc_body);
        if (audio_studio_mode) {
            cards_host.Children().Append(status_card);
        }

        // --- Card 1.25: BetterAM Sing Pro Studio & Atmos Loudness Leveler (shown in Lyrics & Sing -> Karaoke & Sing) ---
        if (sing_only_mode) {
            const bool any_sing_active =
                sing_karaoke_enabled || sing_vocal_isolate ||
                sing_pitch_semitones != 0 || sing_mic_enabled || atmos_leveler_enabled;

            muxc::Border sing_card;
            sing_card.Background(surface_fill());
            sing_card.BorderThickness(mux::Thickness{0, 0, 0, 0});
            sing_card.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
            sing_card.Padding(mux::Thickness{18, 16, 18, 16});

            muxc::StackPanel sing_body;
            sing_body.Spacing(10.0);

            // Header: Title + Live Status Pill + Open Playbar Popover button
            muxc::Grid sing_hdr_row;
            muxc::ColumnDefinition sgc0, sgc1, sgc2;
            sgc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            sgc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            sgc2.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            sing_hdr_row.ColumnDefinitions().Append(sgc0);
            sing_hdr_row.ColumnDefinitions().Append(sgc1);
            sing_hdr_row.ColumnDefinitions().Append(sgc2);
            sing_hdr_row.ColumnSpacing(8.0);

            muxc::TextBlock sing_hdr;
            sing_hdr.Text(L"BetterAM Sing Studio");
            sing_hdr.FontSize(16.0);
            sing_hdr.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            sing_hdr.Foreground(brush(col_ink));
            sing_hdr.VerticalAlignment(mux::VerticalAlignment::Center);
            muxc::Grid::SetColumn(sing_hdr, 0);
            sing_hdr_row.Children().Append(sing_hdr);

            studio_sing_badge = muxc::Border();
            studio_sing_badge.Background(brush(col_elevated));
            studio_sing_badge.BorderThickness(mux::Thickness{0, 0, 0, 0});
            studio_sing_badge.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            studio_sing_badge.Padding(mux::Thickness{10, 4, 10, 4});
            studio_sing_badge.VerticalAlignment(mux::VerticalAlignment::Center);
            studio_sing_badge_txt = muxc::TextBlock();
            studio_sing_badge_txt.Text(to_hstr(format_sing_status_pill()));
            studio_sing_badge_txt.FontSize(11.5);
            studio_sing_badge_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            studio_sing_badge_txt.Foreground(brush(any_sing_active ? col_accent : col_ink_sub));
            studio_sing_badge.Child(studio_sing_badge_txt);
            muxc::Grid::SetColumn(studio_sing_badge, 1);
            sing_hdr_row.Children().Append(studio_sing_badge);

            muxc::Button btn_open_pop;
            btn_open_pop.Content(winrt::box_value(L"Open Playbar Popover"));
            style_action_button(btn_open_pop, false);
            btn_open_pop.Click([this](auto const&, auto const&) {
                open = false;
                if (overlay_root) overlay_root.Visibility(mux::Visibility::Collapsed);
                sync_content_frame_visibility();
                sync_meter_timer();
                const auto svc = copy_runtime_services();
                if (svc.open_sing_popover) svc.open_sing_popover();
            });
            muxc::Grid::SetColumn(btn_open_pop, 2);
            sing_hdr_row.Children().Append(btn_open_pop);
            sing_body.Children().Append(sing_hdr_row);

            muxc::TextBlock sing_sub;
            sing_sub.Text(L"Lower or isolate vocals for karaoke, shift song key without changing speed, sing along with your microphone, and balance volume across songs.");
            sing_sub.FontSize(12.5);
            sing_sub.TextWrapping(mux::TextWrapping::Wrap);
            sing_sub.Foreground(brush(col_ink_sub));
            sing_body.Children().Append(sing_sub);

            // Row 1: Master Switches
            muxc::StackPanel sing_btns;
            sing_btns.Orientation(muxc::Orientation::Horizontal);
            sing_btns.Spacing(10.0);

            muxc::Button btn_karaoke;
            btn_karaoke.Content(winrt::box_value(sing_karaoke_enabled ? L"BetterAM Sing (Karaoke): ON" : L"BetterAM Sing (Karaoke): OFF"));
            style_action_button(btn_karaoke, sing_karaoke_enabled);
            btn_karaoke.Click([this](auto const&, auto const&) {
                const bool next_on = !sing_karaoke_enabled;
                if (next_on && sing_engine_mode == 0u) {
                    const auto* shm = audio_shm.get();
                    if (shm && shm->sing_model_voc_ft_ready.load(std::memory_order_acquire) != 0u) {
                        sing_engine_mode = 1u;
                    }
                }
                set_feature_enabled("betteram-sing-karaoke", next_on);
                build_advanced_monitor_view();
            });
            sing_btns.Children().Append(btn_karaoke);

            muxc::Button btn_isolate;
            btn_isolate.Content(winrt::box_value(sing_vocal_isolate ? L"Vocal Isolate (Acapella): ON" : L"Vocal Isolate (Acapella): OFF"));
            style_action_button(btn_isolate, sing_vocal_isolate);
            btn_isolate.Click([this](auto const&, auto const&) {
                const bool next_on = !sing_vocal_isolate;
                if (next_on && sing_engine_mode == 0u) {
                    const auto* shm = audio_shm.get();
                    if (shm && shm->sing_model_voc_ft_ready.load(std::memory_order_acquire) != 0u) {
                        sing_engine_mode = 1u;
                    }
                }
                if (next_on) {
                    sing_vocal_level = std::max(sing_vocal_level, 1.0f);
                    sing_inst_level = 0.0f;
                }
                set_feature_enabled("betteram-sing-isolate", next_on);
                build_advanced_monitor_view();
            });
            sing_btns.Children().Append(btn_isolate);

            muxc::Button btn_atmos_lvl;
            btn_atmos_lvl.Content(winrt::box_value(atmos_leveler_enabled ? L"Atmos Loudness Leveler: ON" : L"Atmos Loudness Leveler: OFF"));
            style_action_button(btn_atmos_lvl, atmos_leveler_enabled);
            btn_atmos_lvl.Click([this](auto const&, auto const&) {
                set_feature_enabled("atmos-loudness-leveler", !atmos_leveler_enabled);
                build_advanced_monitor_view();
            });
            sing_btns.Children().Append(btn_atmos_lvl);
            sing_body.Children().Append(sing_btns);

            // Row 2: Engine Mode Pills
            muxc::TextBlock mode_lbl;
            mode_lbl.Text(L"Separation Engine Mode");
            mode_lbl.FontSize(11.5);
            mode_lbl.Foreground(brush(col_ink_sub));
            sing_body.Children().Append(mode_lbl);

            muxc::StackPanel mode_row;
            mode_row.Orientation(muxc::Orientation::Horizontal);
            mode_row.Spacing(8.0);
            auto add_engine_btn = [&](std::uint8_t mode_val, const wchar_t* label) {
                muxc::Button b;
                b.Content(winrt::box_value(label));
                style_option_chip(b, sing_engine_mode == mode_val);
                b.Click([this, mode_val](auto const&, auto const&) {
                    sing_engine_mode = mode_val;
                    save_sing_and_atmos_settings();
                    push_audio_controls_to_shm();
                    build_advanced_monitor_view();
                });
                mode_row.Children().Append(b);
            };
            add_engine_btn(0u, L"Instant DSP (0 ms)");
            add_engine_btn(1u, L"Neural Studio GPU (Voc_FT)");
            add_engine_btn(2u, L"Neural Inst HQ (Inst_HQ_3)");
            sing_body.Children().Append(mode_row);

            // Row 3: Quick Presets (Pure Karaoke | Guide Vocal | AI Acapella | Vocal Boost | Karaoke Night)
            muxc::TextBlock preset_lbl;
            preset_lbl.Text(L"Quick Sing Presets");
            preset_lbl.FontSize(11.5);
            preset_lbl.Foreground(brush(col_ink_sub));
            sing_body.Children().Append(preset_lbl);

            muxc::StackPanel preset_row;
            preset_row.Orientation(muxc::Orientation::Horizontal);
            preset_row.Spacing(8.0);
            auto add_sing_preset_btn = [&](const wchar_t* label, float voc, float inst, bool iso, bool enable_lyrics) {
                muxc::Button b;
                b.Content(winrt::box_value(label));
                const bool is_active = !enable_lyrics &&
                    ((iso && sing_vocal_isolate) || (!iso && sing_karaoke_enabled && !sing_vocal_isolate)) &&
                    std::abs(sing_vocal_level - voc) < 0.03f &&
                    std::abs(sing_inst_level - inst) < 0.03f;
                style_action_button(b, is_active);
                b.Click([this, voc, inst, iso, enable_lyrics](auto const&, auto const&) {
                    sing_karaoke_enabled = !iso;
                    sing_vocal_isolate = iso;
                    sing_vocal_level = voc;
                    sing_inst_level = inst;
                    // Auto-upgrade to DirectML GPU Neural Studio whenever Voc_FT is ready so
                    // AI Acapella / Pure Karaoke / Guide Vocal use true neural separation instead of M/S DSP.
                    if (sing_engine_mode == 0u) {
                        const auto* shm = audio_shm.get();
                        const bool voc_ready = shm && (shm->sing_model_voc_ft_ready.load(std::memory_order_acquire) != 0u);
                        if (voc_ready) {
                            sing_engine_mode = 1u;
                        }
                    }
                    if (enable_lyrics) {
                        ux_flags.lyrics_centered_focus = true;
                        save_ux_settings();
                        notify_ux_flags_changed();
                    }
                    save_sing_and_atmos_settings();
                    push_audio_controls_to_shm();
                    build_advanced_monitor_view();
                });
                preset_row.Children().Append(b);
            };
            add_sing_preset_btn(L"Pure Karaoke", 0.0f, 1.0f, false, false);
            add_sing_preset_btn(L"Guide Vocal", 0.20f, 1.0f, false, false);
            add_sing_preset_btn(L"AI Acapella", 1.0f, 0.0f, true, false);
            add_sing_preset_btn(L"Vocal Boost", 1.35f, 0.85f, false, false);
            add_sing_preset_btn(L"Karaoke Night", 0.15f, 1.0f, false, true);
            sing_body.Children().Append(preset_row);

            // Row 4: Dual Stem Sliders — Vocals (0-150%) + Instrumental (0-150%)
            const int vocal_pct = static_cast<int>(std::lround(std::clamp(sing_vocal_level, 0.0f, 1.5f) * 100.0f));
            const int inst_pct = static_cast<int>(std::lround(std::clamp(sing_inst_level, 0.0f, 1.5f) * 100.0f));

            auto make_stem_slider = [&](
                const std::string& prefix,
                int init_pct,
                const wchar_t* hint,
                muxc::TextBlock& label_out,
                auto on_change) {
                muxc::Grid row;
                muxc::ColumnDefinition c0, c1, c2;
                c0.Width(mux::GridLength{140.0, mux::GridUnitType::Pixel});
                c1.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                c2.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                row.ColumnDefinitions().Append(c0);
                row.ColumnDefinitions().Append(c1);
                row.ColumnDefinitions().Append(c2);
                row.ColumnSpacing(12.0);

                label_out = muxc::TextBlock();
                label_out.Text(to_hstr(prefix + ": " + std::to_string(init_pct) + "%"));
                label_out.FontSize(12.5);
                label_out.Foreground(brush(col_ink));
                label_out.VerticalAlignment(mux::VerticalAlignment::Center);
                muxc::Grid::SetColumn(label_out, 0);
                row.Children().Append(label_out);

                muxc::Slider sl;
                sl.Minimum(0.0);
                sl.Maximum(150.0);
                sl.StepFrequency(1.0);
                sl.Value(static_cast<double>(init_pct));
                sl.VerticalAlignment(mux::VerticalAlignment::Center);
                sl.ValueChanged([on_change](auto const&, muxc::Primitives::RangeBaseValueChangedEventArgs const& e) {
                    on_change(static_cast<float>(e.NewValue() / 100.0));
                });
                muxc::Grid::SetColumn(sl, 1);
                row.Children().Append(sl);

                muxc::TextBlock ht;
                ht.Text(hint);
                ht.FontSize(11.5);
                ht.Foreground(brush(col_ink_sub));
                ht.VerticalAlignment(mux::VerticalAlignment::Center);
                muxc::Grid::SetColumn(ht, 2);
                row.Children().Append(ht);
                return row;
            };

            sing_body.Children().Append(make_stem_slider(
                "Vocals", vocal_pct, L"0% Cut · 100% Orig · 150% Boost", studio_sing_level_txt,
                [this](float raw) {
                    const float next_lvl = std::clamp(raw, 0.0f, 1.5f);
                    sing_vocal_level = next_lvl;
                    const int pct = static_cast<int>(std::lround(next_lvl * 100.0f));
                    if (studio_sing_level_txt) {
                        studio_sing_level_txt.Text(to_hstr("Vocals: " + std::to_string(pct) + "%"));
                    }
                    if (auto* shm = audio_shm.get()) {
                        shm->sing_vocal_level.store(next_lvl, std::memory_order_release);
                    }
                }));

            sing_body.Children().Append(make_stem_slider(
                "Instrumental", inst_pct, L"0% Acapella · 100% Orig · 150% Boost", studio_sing_inst_txt,
                [this](float raw) {
                    const float next_lvl = std::clamp(raw, 0.0f, 1.5f);
                    sing_inst_level = next_lvl;
                    const int pct = static_cast<int>(std::lround(next_lvl * 100.0f));
                    if (studio_sing_inst_txt) {
                        studio_sing_inst_txt.Text(to_hstr("Instrumental: " + std::to_string(pct) + "%"));
                    }
                    if (auto* shm = audio_shm.get()) {
                        shm->sing_inst_level.store(next_lvl, std::memory_order_release);
                    }
                }));

            // Row 5: Karaoke Key / Pitch Transposer (-6..+6 semitones, zero tempo change)
            muxc::StackPanel pitch_row;
            pitch_row.Orientation(muxc::Orientation::Horizontal);
            pitch_row.Spacing(10.0);

            muxc::TextBlock pitch_hdr;
            pitch_hdr.Text(L"Karaoke Key / Pitch:");
            pitch_hdr.FontSize(12.5);
            pitch_hdr.Foreground(brush(col_ink));
            pitch_hdr.VerticalAlignment(mux::VerticalAlignment::Center);
            pitch_row.Children().Append(pitch_hdr);

            auto format_pitch_str = [](std::int8_t st) {
                if (st > 0) return "+" + std::to_string(static_cast<int>(st)) + " st";
                return std::to_string(static_cast<int>(st)) + " st";
            };
            auto apply_pitch = [this, format_pitch_str](int next_st) {
                sing_pitch_semitones = static_cast<std::int8_t>(std::clamp(next_st, -6, 6));
                if (studio_sing_pitch_txt) {
                    studio_sing_pitch_txt.Text(to_hstr(format_pitch_str(sing_pitch_semitones)));
                }
                if (auto* shm = audio_shm.get()) {
                    shm->sing_pitch_semitones.store(sing_pitch_semitones, std::memory_order_release);
                    shm->control_generation.fetch_add(1u, std::memory_order_release);
                }
                save_sing_and_atmos_settings();
            };

            muxc::Button btn_pitch_dn;
            btn_pitch_dn.Content(winrt::box_value(L"-"));
            btn_pitch_dn.MinWidth(34.0);
            style_action_button(btn_pitch_dn, false);
            btn_pitch_dn.Click([this, apply_pitch](auto const&, auto const&) {
                apply_pitch(static_cast<int>(sing_pitch_semitones) - 1);
            });
            pitch_row.Children().Append(btn_pitch_dn);

            studio_sing_pitch_txt = muxc::TextBlock();
            studio_sing_pitch_txt.Text(to_hstr(format_pitch_str(sing_pitch_semitones)));
            studio_sing_pitch_txt.FontSize(13.0);
            studio_sing_pitch_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            studio_sing_pitch_txt.Foreground(brush(col_accent));
            studio_sing_pitch_txt.MinWidth(48.0);
            studio_sing_pitch_txt.TextAlignment(mux::TextAlignment::Center);
            studio_sing_pitch_txt.VerticalAlignment(mux::VerticalAlignment::Center);
            pitch_row.Children().Append(studio_sing_pitch_txt);

            muxc::Button btn_pitch_up;
            btn_pitch_up.Content(winrt::box_value(L"+"));
            btn_pitch_up.MinWidth(34.0);
            style_action_button(btn_pitch_up, false);
            btn_pitch_up.Click([this, apply_pitch](auto const&, auto const&) {
                apply_pitch(static_cast<int>(sing_pitch_semitones) + 1);
            });
            pitch_row.Children().Append(btn_pitch_up);

            muxc::Button btn_pitch_rst;
            btn_pitch_rst.Content(winrt::box_value(L"Reset"));
            style_action_button(btn_pitch_rst, false);
            btn_pitch_rst.Click([apply_pitch](auto const&, auto const&) {
                apply_pitch(0);
            });
            pitch_row.Children().Append(btn_pitch_rst);

            muxc::TextBlock pitch_hint;
            pitch_hint.Text(L"Range: -6..+6 semitones (zero tempo change)");
            pitch_hint.FontSize(11.5);
            pitch_hint.Foreground(brush(col_ink_sub));
            pitch_hint.VerticalAlignment(mux::VerticalAlignment::Center);
            pitch_row.Children().Append(pitch_hint);
            sing_body.Children().Append(pitch_row);

            // Row 6: Live Microphone Sing-Along Studio
            muxc::Border mic_box;
            mic_box.Background(brush(col_canvas));
            mic_box.BorderBrush(brush(sing_mic_enabled ? col_accent : col_hairline));
            mic_box.BorderThickness(mux::Thickness{0, 0, 0, 0});
            mic_box.CornerRadius(mux::CornerRadius{8, 8, 8, 8});
            mic_box.Padding(mux::Thickness{12, 10, 12, 10});

            muxc::StackPanel mic_stack;
            mic_stack.Spacing(8.0);

            muxc::StackPanel mic_top;
            mic_top.Orientation(muxc::Orientation::Horizontal);
            mic_top.Spacing(12.0);

            muxc::Button btn_mic_toggle;
            btn_mic_toggle.Content(winrt::box_value(sing_mic_enabled ? L"Mic Sing-Along: LIVE" : L"Enable Mic Sing-Along"));
            style_action_button(btn_mic_toggle, sing_mic_enabled);
            btn_mic_toggle.Click([this](auto const&, auto const&) {
                sing_mic_enabled = !sing_mic_enabled;
                push_audio_controls_to_shm();
                build_advanced_monitor_view();
            });
            mic_top.Children().Append(btn_mic_toggle);

            studio_sing_pitch_meter_txt = muxc::TextBlock();
            studio_sing_pitch_meter_txt.Text(L"Note: --  |  Mic: -96 dB");
            studio_sing_pitch_meter_txt.FontSize(12.5);
            studio_sing_pitch_meter_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            studio_sing_pitch_meter_txt.Foreground(brush(col_ink));
            studio_sing_pitch_meter_txt.VerticalAlignment(mux::VerticalAlignment::Center);
            mic_top.Children().Append(studio_sing_pitch_meter_txt);

            muxc::Border mic_meter_track;
            mic_meter_track.Width(220.0);
            mic_meter_track.Height(8.0);
            mic_meter_track.CornerRadius(mux::CornerRadius{4, 4, 4, 4});
            mic_meter_track.Background(brush(col_surface));
            mic_meter_track.BorderBrush(brush(col_hairline));
            mic_meter_track.BorderThickness(mux::Thickness{0, 0, 0, 0});
            mic_meter_track.VerticalAlignment(mux::VerticalAlignment::Center);

            studio_sing_mic_bar = muxc::Border();
            studio_sing_mic_bar.Width(4.0);
            studio_sing_mic_bar.Height(6.0);
            studio_sing_mic_bar.CornerRadius(mux::CornerRadius{3, 3, 3, 3});
            studio_sing_mic_bar.HorizontalAlignment(mux::HorizontalAlignment::Left);
            studio_sing_mic_bar.Background(brush(col_accent));
            mic_meter_track.Child(studio_sing_mic_bar);
            mic_top.Children().Append(mic_meter_track);
            mic_stack.Children().Append(mic_top);

            auto make_mic_slider = [&](
                const std::string& prefix,
                int init_pct,
                double max_pct,
                muxc::TextBlock& label_out,
                auto on_change) {
                muxc::Grid row;
                muxc::ColumnDefinition c0, c1;
                c0.Width(mux::GridLength{170.0, mux::GridUnitType::Pixel});
                c1.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                row.ColumnDefinitions().Append(c0);
                row.ColumnDefinitions().Append(c1);
                row.ColumnSpacing(10.0);

                label_out = muxc::TextBlock();
                label_out.Text(to_hstr(prefix + ": " + std::to_string(init_pct) + "%"));
                label_out.FontSize(12.0);
                label_out.Foreground(brush(col_ink_sub));
                label_out.VerticalAlignment(mux::VerticalAlignment::Center);
                muxc::Grid::SetColumn(label_out, 0);
                row.Children().Append(label_out);

                muxc::Slider sl;
                sl.Minimum(0.0);
                sl.Maximum(max_pct);
                sl.StepFrequency(1.0);
                sl.Value(static_cast<double>(init_pct));
                sl.VerticalAlignment(mux::VerticalAlignment::Center);
                sl.ValueChanged([on_change](auto const&, muxc::Primitives::RangeBaseValueChangedEventArgs const& e) {
                    on_change(static_cast<float>(e.NewValue() / 100.0));
                });
                muxc::Grid::SetColumn(sl, 1);
                row.Children().Append(sl);
                return row;
            };

            mic_stack.Children().Append(make_mic_slider(
                "Mic Gain",
                static_cast<int>(std::lround(std::clamp(sing_mic_gain, 0.0f, 2.0f) * 100.0f)),
                200.0, studio_sing_mic_gain_txt,
                [this](float raw) {
                    sing_mic_gain = std::clamp(raw, 0.0f, 2.0f);
                    const int pct = static_cast<int>(std::lround(sing_mic_gain * 100.0f));
                    if (studio_sing_mic_gain_txt) {
                        studio_sing_mic_gain_txt.Text(to_hstr("Mic Gain: " + std::to_string(pct) + "%"));
                    }
                    if (auto* shm = audio_shm.get()) {
                        shm->sing_mic_gain.store(sing_mic_gain, std::memory_order_release);
                        shm->control_generation.fetch_add(1u, std::memory_order_release);
                    }
                    save_sing_and_atmos_settings();
                }));

            mic_stack.Children().Append(make_mic_slider(
                "Hall Reverb",
                static_cast<int>(std::lround(std::clamp(sing_mic_reverb, 0.0f, 1.0f) * 100.0f)),
                100.0, studio_sing_mic_reverb_txt,
                [this](float raw) {
                    sing_mic_reverb = std::clamp(raw, 0.0f, 1.0f);
                    const int pct = static_cast<int>(std::lround(sing_mic_reverb * 100.0f));
                    if (studio_sing_mic_reverb_txt) {
                        studio_sing_mic_reverb_txt.Text(to_hstr("Hall Reverb: " + std::to_string(pct) + "%"));
                    }
                    if (auto* shm = audio_shm.get()) {
                        shm->sing_mic_reverb.store(sing_mic_reverb, std::memory_order_release);
                        shm->control_generation.fetch_add(1u, std::memory_order_release);
                    }
                    save_sing_and_atmos_settings();
                }));

            mic_stack.Children().Append(make_mic_slider(
                "Slapback Echo",
                static_cast<int>(std::lround(std::clamp(sing_mic_echo, 0.0f, 0.6f) * 100.0f)),
                60.0, studio_sing_mic_echo_txt,
                [this](float raw) {
                    sing_mic_echo = std::clamp(raw, 0.0f, 0.6f);
                    const int pct = static_cast<int>(std::lround(sing_mic_echo * 100.0f));
                    if (studio_sing_mic_echo_txt) {
                        studio_sing_mic_echo_txt.Text(to_hstr("Slapback Echo: " + std::to_string(pct) + "%"));
                    }
                    if (auto* shm = audio_shm.get()) {
                        shm->sing_mic_echo.store(sing_mic_echo, std::memory_order_release);
                        shm->control_generation.fetch_add(1u, std::memory_order_release);
                    }
                    save_sing_and_atmos_settings();
                }));

            mic_box.Child(mic_stack);
            sing_body.Children().Append(mic_box);

            // Row 7: Neural Model Manager Row (onnxruntime.dll, Voc_FT, Inst_HQ_3 + 1-click download + progress bar)
            muxc::Border model_box;
            model_box.Background(brush(col_canvas));
            model_box.BorderBrush(brush(col_hairline));
            model_box.BorderThickness(mux::Thickness{0, 0, 0, 0});
            model_box.CornerRadius(mux::CornerRadius{8, 8, 8, 8});
            model_box.Padding(mux::Thickness{12, 10, 12, 10});

            muxc::StackPanel model_stack;
            model_stack.Spacing(8.0);

            const auto svc_init = copy_runtime_services();
            const betteram::win::SingModelPackStatus init_mstat =
                svc_init.get_sing_model_status ? svc_init.get_sing_model_status() : betteram::win::SingModelPackStatus{};
            sing_model_was_downloading = init_mstat.downloading;
            sing_model_poll_div = 0;

            std::ostringstream ms_init;
            ms_init << "onnxruntime.dll: " << (init_mstat.onnxruntime_ready ? "Ready" : "Missing")
                    << "   |   Voc_FT: " << (init_mstat.voc_ft_ready ? "Ready" : "Not Installed")
                    << "   |   Inst_HQ_3: " << (init_mstat.inst_hq_ready ? "Ready" : "Not Installed");
            studio_sing_models_status_txt = muxc::TextBlock();
            studio_sing_models_status_txt.Text(to_hstr(ms_init.str()));
            studio_sing_models_status_txt.FontSize(12.0);
            studio_sing_models_status_txt.Foreground(brush(col_ink));
            studio_sing_models_status_txt.TextWrapping(mux::TextWrapping::Wrap);
            model_stack.Children().Append(studio_sing_models_status_txt);

            muxc::StackPanel dl_btn_row;
            dl_btn_row.Orientation(muxc::Orientation::Horizontal);
            dl_btn_row.Spacing(8.0);

            studio_sing_dl_voc_btn = muxc::Button();
            studio_sing_dl_voc_btn.Content(winrt::box_value(
                init_mstat.voc_ft_ready ? L"Vocal Studio Model Ready" : L"Download Vocal Studio Model"));
            studio_sing_dl_voc_btn.IsEnabled(!init_mstat.downloading && !init_mstat.voc_ft_ready);
            style_action_button(studio_sing_dl_voc_btn, !init_mstat.voc_ft_ready);
            studio_sing_dl_voc_btn.Click([this](auto const&, auto const&) {
                const auto svc = copy_runtime_services();
                if (svc.download_sing_models && svc.download_sing_models(false)) {
                    sing_model_was_downloading = true;
                    sing_model_poll_div = 0;
                    if (studio_sing_dl_txt) {
                        studio_sing_dl_txt.Text(L"Starting UVR-MDX-NET-Voc_FT.onnx download...");
                        studio_sing_dl_txt.Visibility(mux::Visibility::Visible);
                    }
                    if (studio_sing_dl_track) studio_sing_dl_track.Visibility(mux::Visibility::Visible);
                    if (studio_sing_dl_cancel_btn) studio_sing_dl_cancel_btn.Visibility(mux::Visibility::Visible);
                }
            });
            dl_btn_row.Children().Append(studio_sing_dl_voc_btn);

            studio_sing_dl_inst_btn = muxc::Button();
            studio_sing_dl_inst_btn.Content(winrt::box_value(
                init_mstat.inst_hq_ready ? L"Inst HQ Model Ready" : L"Download Inst HQ Model"));
            studio_sing_dl_inst_btn.IsEnabled(!init_mstat.downloading && !init_mstat.inst_hq_ready);
            style_action_button(studio_sing_dl_inst_btn, false);
            studio_sing_dl_inst_btn.Click([this](auto const&, auto const&) {
                const auto svc = copy_runtime_services();
                if (svc.download_sing_models && svc.download_sing_models(true)) {
                    sing_model_was_downloading = true;
                    sing_model_poll_div = 0;
                    if (studio_sing_dl_txt) {
                        studio_sing_dl_txt.Text(L"Starting UVR-MDX-NET-Inst_HQ_3.onnx download...");
                        studio_sing_dl_txt.Visibility(mux::Visibility::Visible);
                    }
                    if (studio_sing_dl_track) studio_sing_dl_track.Visibility(mux::Visibility::Visible);
                    if (studio_sing_dl_cancel_btn) studio_sing_dl_cancel_btn.Visibility(mux::Visibility::Visible);
                }
            });
            dl_btn_row.Children().Append(studio_sing_dl_inst_btn);

            studio_sing_dl_cancel_btn = muxc::Button();
            studio_sing_dl_cancel_btn.Content(winrt::box_value(L"Cancel"));
            style_action_button(studio_sing_dl_cancel_btn, false);
            studio_sing_dl_cancel_btn.Visibility(init_mstat.downloading ? mux::Visibility::Visible : mux::Visibility::Collapsed);
            studio_sing_dl_cancel_btn.Click([this](auto const&, auto const&) {
                const auto svc = copy_runtime_services();
                if (svc.cancel_sing_download) svc.cancel_sing_download();
                sing_model_was_downloading = false;
                build_advanced_monitor_view();
            });
            dl_btn_row.Children().Append(studio_sing_dl_cancel_btn);
            model_stack.Children().Append(dl_btn_row);

            studio_sing_dl_track = muxc::Border();
            studio_sing_dl_track.Width(320.0);
            studio_sing_dl_track.Height(8.0);
            studio_sing_dl_track.HorizontalAlignment(mux::HorizontalAlignment::Left);
            studio_sing_dl_track.CornerRadius(mux::CornerRadius{4, 4, 4, 4});
            studio_sing_dl_track.Background(brush(col_surface));
            studio_sing_dl_track.BorderBrush(brush(col_hairline));
            studio_sing_dl_track.BorderThickness(mux::Thickness{0, 0, 0, 0});
            studio_sing_dl_track.Visibility(init_mstat.downloading ? mux::Visibility::Visible : mux::Visibility::Collapsed);

            studio_sing_dl_bar = muxc::Border();
            studio_sing_dl_bar.Width(std::max(4.0, std::clamp(static_cast<double>(init_mstat.download_progress), 0.0, 1.0) * 320.0));
            studio_sing_dl_bar.Height(6.0);
            studio_sing_dl_bar.HorizontalAlignment(mux::HorizontalAlignment::Left);
            studio_sing_dl_bar.CornerRadius(mux::CornerRadius{3, 3, 3, 3});
            studio_sing_dl_bar.Background(brush(col_accent));
            studio_sing_dl_track.Child(studio_sing_dl_bar);
            model_stack.Children().Append(studio_sing_dl_track);

            studio_sing_dl_txt = muxc::TextBlock();
            studio_sing_dl_txt.Text(to_hstr(init_mstat.status_text));
            studio_sing_dl_txt.FontSize(11.5);
            studio_sing_dl_txt.Foreground(brush(col_ink_sub));
            studio_sing_dl_txt.Visibility(init_mstat.downloading ? mux::Visibility::Visible : mux::Visibility::Collapsed);
            model_stack.Children().Append(studio_sing_dl_txt);

            model_box.Child(model_stack);
            sing_body.Children().Append(model_box);

            sing_card.Child(sing_body);
            cards_host.Children().Append(sing_card);
        }

        if (!audio_studio_mode) {
            return;
        }

        // --- Card 1.5: BetterAM AutoMix Studio ---
        muxc::Border dj_card;
        dj_card.Background(surface_fill());
        dj_card.BorderThickness(mux::Thickness{0, 0, 0, 0});
        dj_card.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
        dj_card.Padding(mux::Thickness{18, 16, 18, 16});

        muxc::StackPanel dj_body;
        dj_body.Spacing(10.0);

        muxc::Grid dj_hdr_row;
        muxc::ColumnDefinition djc0, djc1;
        djc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        djc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        dj_hdr_row.ColumnDefinitions().Append(djc0);
        dj_hdr_row.ColumnDefinitions().Append(djc1);

        muxc::TextBlock dj_hdr;
        dj_hdr.Text(L"BetterAM AutoMix Studio");
        dj_hdr.FontSize(16.0);
        dj_hdr.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        dj_hdr.Foreground(brush(col_ink));
        muxc::Grid::SetColumn(dj_hdr, 0);
        dj_hdr_row.Children().Append(dj_hdr);

        adv_mix_badge = muxc::Border();
        adv_mix_badge.Background(brush(col_elevated));
        adv_mix_badge.BorderBrush(brush(col_hairline));
        adv_mix_badge.BorderThickness(mux::Thickness{0, 0, 0, 0});
        adv_mix_badge.CornerRadius(mux::CornerRadius{8, 8, 8, 8});
        adv_mix_badge.Padding(mux::Thickness{10, 3, 10, 3});
        adv_mix_badge.VerticalAlignment(mux::VerticalAlignment::Center);
        adv_mix_badge.Visibility(mux::Visibility::Collapsed);
        adv_mix_badge_txt = muxc::TextBlock();
        adv_mix_badge_txt.FontSize(11.0);
        adv_mix_badge_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        adv_mix_badge_txt.Foreground(brush(col_accent));
        adv_mix_badge.Child(adv_mix_badge_txt);
        muxc::Grid::SetColumn(adv_mix_badge, 1);
        dj_hdr_row.Children().Append(adv_mix_badge);
        dj_body.Children().Append(dj_hdr_row);

        muxc::TextBlock dj_sub;
        dj_sub.Text(L"Seamlessly mixes songs with pitch-locked tempo matching, 4th-order bass swaps, beat-synced echo throws, spectral sweeps, loop drops, harmonic key-lock, and 3D stereo handoff. Tip: keep Apple Music's built-in Crossfade OFF in Settings.");
        dj_sub.FontSize(12.5);
        dj_sub.TextWrapping(mux::TextWrapping::Wrap);
        dj_sub.Foreground(brush(col_ink_sub));
        dj_body.Children().Append(dj_sub);

        adv_dj_status_txt = muxc::TextBlock();
        adv_dj_status_txt.Text(L"Status: Ready   |   Live Tempo: ~120 BPM");
        adv_dj_status_txt.FontSize(12.5);
        adv_dj_status_txt.Foreground(brush(col_ink));
        dj_body.Children().Append(adv_dj_status_txt);

        adv_up_next_txt = muxc::TextBlock();
        adv_up_next_txt.Text(L"Engine: Checking...   |   Up Next: Waiting for next song");
        adv_up_next_txt.FontSize(12.0);
        adv_up_next_txt.TextWrapping(mux::TextWrapping::Wrap);
        adv_up_next_txt.Foreground(brush(col_ink_sub));
        dj_body.Children().Append(adv_up_next_txt);

        // Deck A / Deck B / Blend Progress visual meters
        auto make_deck_meter = [&](const wchar_t* label, muxc::Border& out_bar, betteram::core::Rgba8 fill_col) {
            muxc::StackPanel r;
            r.Orientation(muxc::Orientation::Horizontal);
            r.Spacing(10.0);
            muxc::TextBlock lt;
            lt.Text(label);
            lt.Width(86.0);
            lt.FontSize(11.5);
            lt.Foreground(brush(col_ink_sub));
            lt.VerticalAlignment(mux::VerticalAlignment::Center);
            r.Children().Append(lt);

            muxc::Border track;
            track.Width(340.0);
            track.Height(9.0);
            track.CornerRadius(mux::CornerRadius{4.5, 4.5, 4.5, 4.5});
            track.Background(brush(col_canvas));
            track.BorderBrush(brush(col_hairline));
            track.BorderThickness(mux::Thickness{0, 0, 0, 0});

            out_bar = muxc::Border();
            out_bar.Width(4.0);
            out_bar.Height(7.0);
            out_bar.CornerRadius(mux::CornerRadius{3.5, 3.5, 3.5, 3.5});
            out_bar.HorizontalAlignment(mux::HorizontalAlignment::Left);
            out_bar.Background(brush(fill_col));
            track.Child(out_bar);
            r.Children().Append(track);
            return r;
        };

        muxc::StackPanel deck_meters;
        deck_meters.Spacing(5.0);
        deck_meters.Children().Append(make_deck_meter(L"Deck A (Out)", adv_deck_a_bar, col_accent));
        deck_meters.Children().Append(make_deck_meter(L"Deck B (In)", adv_deck_b_bar, col_ink));
        deck_meters.Children().Append(make_deck_meter(L"Mix Progress", adv_mix_prog_bar, col_accent));
        dj_body.Children().Append(deck_meters);

        // Controls Row 1: AutoMix ON/OFF + Instant "Mix Now -> Next Song" + Blend Lengths
        muxc::StackPanel dj_row1;
        dj_row1.Orientation(muxc::Orientation::Horizontal);
        dj_row1.Spacing(10.0);

        const bool am_on = is_feature_enabled("automix");
        muxc::Button btn_am_toggle;
        btn_am_toggle.Content(winrt::box_value(am_on ? L"BetterAM AutoMix: ON" : L"BetterAM AutoMix: OFF"));
        style_action_button(btn_am_toggle, am_on);
        btn_am_toggle.Click([this, am_on](auto const&, auto const&) {
            set_feature_enabled("automix", !am_on);
            build_advanced_monitor_view();
        });
        dj_row1.Children().Append(btn_am_toggle);

        muxc::Button btn_mix_now;
        btn_mix_now.Content(winrt::box_value(L"Mix Now -> Next Song"));
        style_action_button(btn_mix_now, true);
        btn_mix_now.Click([this](auto const&, auto const&) {
            if (!is_feature_enabled("automix")) {
                set_feature_enabled("automix", true);
            }
            push_audio_controls_to_shm();
            if (auto* s = audio_shm.get()) {
                s->automix_manual_mix_gen.fetch_add(1u, std::memory_order_release);
            }
            status_banner_text = "BetterAM AutoMix Mix Now triggered. Blending into the next song.";
            if (status_text) status_text.Text(to_hstr(status_banner_text));
        });
        dj_row1.Children().Append(btn_mix_now);

        auto add_len_btn = [&](float sec, const wchar_t* label) {
            muxc::Button b;
            b.Content(winrt::box_value(label));
            style_option_chip(b, std::abs(automix_blend_sec - sec) < 0.4f);
            b.Click([this, sec](auto const&, auto const&) {
                automix_blend_sec = sec;
                std::ostringstream os;
                os << std::fixed << std::setprecision(1) << sec;
                if (cb.on_save_setting) cb.on_save_setting("automix.blend_sec", os.str());
                push_audio_controls_to_shm();
                build_advanced_monitor_view();
            });
            dj_row1.Children().Append(b);
        };
        add_len_btn(5.0f, L"5s Quick");
        add_len_btn(7.0f, L"7s Club");
        add_len_btn(9.5f, L"9.5s Long");
        dj_body.Children().Append(dj_row1);

        // Controls Row 2: 6 Transition Style Selectors
        muxc::TextBlock style_lbl;
        style_lbl.Text(L"Transition Style");
        style_lbl.FontSize(11.5);
        style_lbl.Foreground(brush(col_ink_sub));
        dj_body.Children().Append(style_lbl);

        muxc::StackPanel dj_row2;
        dj_row2.Orientation(muxc::Orientation::Horizontal);
        dj_row2.Spacing(8.0);

        auto add_style_btn = [&](std::uint32_t st_val, const char* key_str, const wchar_t* label) {
            muxc::Button b;
            b.Content(winrt::box_value(label));
            style_action_button(b, automix_style == st_val);
            b.Click([this, st_val, key = std::string(key_str)](auto const&, auto const&) {
                automix_style = st_val;
                if (cb.on_save_setting) cb.on_save_setting("automix.style", key);
                push_audio_controls_to_shm();
                build_advanced_monitor_view();
            });
            dj_row2.Children().Append(b);
        };
        add_style_btn(0u, "smart-auto", L"Smart Auto");
        add_style_btn(1u, "club-beatmatch", L"Club Beatmatch");
        add_style_btn(2u, "echo-throw", L"Echo Throw");
        add_style_btn(4u, "crossover-sweep", L"Crossover Sweep");
        add_style_btn(5u, "loop-drop", L"Loop Drop");
        add_style_btn(3u, "smooth", L"Smooth Blend");
        dj_body.Children().Append(dj_row2);

        // Controls Row 3: Smart AutoMix Feature Toggles
        muxc::TextBlock toggles_lbl;
        toggles_lbl.Text(L"Smart Mixing Options");
        toggles_lbl.FontSize(11.5);
        toggles_lbl.Foreground(brush(col_ink_sub));
        dj_body.Children().Append(toggles_lbl);

        muxc::StackPanel dj_row3;
        dj_row3.Orientation(muxc::Orientation::Horizontal);
        dj_row3.Spacing(8.0);

        auto add_toggle_btn = [&](muxc::StackPanel& row, bool& state_ref, std::string_view setting_key, const wchar_t* label_on, const wchar_t* label_off) {
            muxc::Button b;
            b.Content(winrt::box_value(state_ref ? label_on : label_off));
            style_action_button(b, state_ref);
            b.Click([this, &state_ref, key = std::string(setting_key)](auto const&, auto const&) {
                state_ref = !state_ref;
                if (cb.on_save_setting) cb.on_save_setting(key, state_ref ? "1" : "0");
                push_audio_controls_to_shm();
                build_advanced_monitor_view();
            });
            row.Children().Append(b);
        };
        add_toggle_btn(dj_row3, automix_skip_same_album, betteram::core::kSettingAutomixSkipSameAlbum,
                       L"Keep Albums Gapless: ON", L"Keep Albums Gapless: OFF");
        add_toggle_btn(dj_row3, automix_harmonic_key_lock, betteram::core::kSettingAutomixHarmonicKeyLock,
                       L"Harmonic Key-Lock: ON", L"Harmonic Key-Lock: OFF");
        add_toggle_btn(dj_row3, automix_spatial_handoff, betteram::core::kSettingAutomixSpatialHandoff,
                       L"3D Spatial Handoff: ON", L"3D Spatial Handoff: OFF");
        dj_body.Children().Append(dj_row3);

        muxc::StackPanel dj_row4;
        dj_row4.Orientation(muxc::Orientation::Horizontal);
        dj_row4.Spacing(8.0);
        add_toggle_btn(dj_row4, automix_beat_quantized_mix_now, betteram::core::kSettingAutomixBeatQuantizedMixNow,
                       L"Beat-Locked Mix Now: ON", L"Beat-Locked Mix Now: OFF");
        add_toggle_btn(dj_row4, automix_smart_outro_trim, betteram::core::kSettingAutomixSmartOutroTrim,
                       L"Smart Outro Trim: ON", L"Smart Outro Trim: OFF");

        muxc::Button btn_atmos;
        const wchar_t* atmos_lbl =
            (automix_atmos_mode == 1u) ? L"Dolby Atmos: Mix in Stereo"
          : (automix_atmos_mode == 2u) ? L"Dolby Atmos: Skip Atmos"
                                       : L"Dolby Atmos: Native Mix";
        btn_atmos.Content(winrt::box_value(atmos_lbl));
        style_action_button(btn_atmos, automix_atmos_mode != 2u);
        btn_atmos.Click([this](auto const&, auto const&) {
            automix_atmos_mode = (automix_atmos_mode + 1u) % 3u;
            const char* val = (automix_atmos_mode == 1u) ? "stereo"
                            : (automix_atmos_mode == 2u) ? "skip"
                                                         : "native";
            if (cb.on_save_setting) {
                cb.on_save_setting(std::string(betteram::core::kSettingAutomixAtmosMode), val);
            }
            push_audio_controls_to_shm();
            build_advanced_monitor_view();
        });
        dj_row4.Children().Append(btn_atmos);
        dj_body.Children().Append(dj_row4);

        dj_card.Child(dj_body);
        cards_host.Children().Append(dj_card);

        // --- Card 2: Live 10-Band Spectrum & Interactive Equalizer ---
        muxc::Border eq_card;
        eq_card.Background(surface_fill());
        eq_card.BorderThickness(mux::Thickness{0, 0, 0, 0});
        eq_card.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
        eq_card.Padding(mux::Thickness{18, 16, 18, 16});

        muxc::StackPanel eq_body;
        eq_body.Spacing(12.0);

        muxc::TextBlock eq_hdr;
        eq_hdr.Text(L"Live 10-Band Equalizer & Spectrum Analyzer");
        eq_hdr.FontSize(16.0);
        eq_hdr.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        eq_hdr.Foreground(brush(col_ink));
        eq_body.Children().Append(eq_hdr);

        muxc::TextBlock eq_sub;
        eq_sub.Text(L"Left bar = live music energy in that frequency. Right bar = your EQ boost/cut. Tap + or - on any band to hear the change immediately.");
        eq_sub.FontSize(12.5);
        eq_sub.TextWrapping(mux::TextWrapping::Wrap);
        eq_sub.Foreground(brush(col_ink_sub));
        eq_body.Children().Append(eq_sub);

        // 10-column Equalizer grid
        muxc::Grid eq_grid;
        eq_grid.ColumnSpacing(8.0);
        for (std::size_t i = 0; i < kEqBandCount; ++i) {
            muxc::ColumnDefinition cd;
            cd.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            eq_grid.ColumnDefinitions().Append(cd);

            muxc::StackPanel col;
            col.Spacing(6.0);
            col.HorizontalAlignment(mux::HorizontalAlignment::Center);

            // Live gain text (+3.0 dB)
            adv_eq_val_txts[i] = muxc::TextBlock();
            adv_eq_val_txts[i].Text(L"0.0 dB");
            adv_eq_val_txts[i].FontSize(11.0);
            adv_eq_val_txts[i].HorizontalAlignment(mux::HorizontalAlignment::Center);
            adv_eq_val_txts[i].Foreground(brush(col_ink));
            col.Children().Append(adv_eq_val_txts[i]);

            // Dual bar well: live spectrum bar + EQ curve bar side by side (114 px tall)
            muxc::Border well;
            well.Height(116.0);
            well.Width(44.0);
            well.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            well.Background(brush(col_canvas));
            well.BorderThickness(mux::Thickness{0, 0, 0, 0});
            well.Padding(mux::Thickness{6, 2, 6, 2});

            muxc::StackPanel pair;
            pair.Orientation(muxc::Orientation::Horizontal);
            pair.Spacing(6.0);
            pair.HorizontalAlignment(mux::HorizontalAlignment::Center);
            pair.VerticalAlignment(mux::VerticalAlignment::Bottom);

            adv_spec_bars[i] = muxc::Border();
            adv_spec_bars[i].Width(12.0);
            adv_spec_bars[i].Height(8.0);
            adv_spec_bars[i].CornerRadius(mux::CornerRadius{3, 3, 2, 2});
            adv_spec_bars[i].VerticalAlignment(mux::VerticalAlignment::Bottom);
            adv_spec_bars[i].Background(brush(col_ink_sub));
            adv_spec_bars[i].Opacity(0.75);
            pair.Children().Append(adv_spec_bars[i]);

            adv_eq_curve_bars[i] = muxc::Border();
            adv_eq_curve_bars[i].Width(12.0);
            adv_eq_curve_bars[i].Height(55.0);
            adv_eq_curve_bars[i].CornerRadius(mux::CornerRadius{3, 3, 2, 2});
            adv_eq_curve_bars[i].VerticalAlignment(mux::VerticalAlignment::Bottom);
            adv_eq_curve_bars[i].Background(brush(col_accent));
            pair.Children().Append(adv_eq_curve_bars[i]);

            well.Child(pair);
            col.Children().Append(well);

            // Frequency label
            muxc::TextBlock flbl;
            flbl.Text(to_hstr(std::string(kStandardEqLabels[i]) + " Hz"));
            flbl.FontSize(11.0);
            flbl.HorizontalAlignment(mux::HorizontalAlignment::Center);
            flbl.Foreground(brush(col_ink_sub));
            col.Children().Append(flbl);

            // + / - interactive band tuning buttons!
            muxc::StackPanel pm;
            pm.Orientation(muxc::Orientation::Horizontal);
            pm.Spacing(4.0);
            pm.HorizontalAlignment(mux::HorizontalAlignment::Center);

            auto seed_custom_from_active_if_needed = [this]() {
                if (!use_custom_eq) {
                    if (auto* shm = audio_shm.get(); shm && active_dsp_id != "off") {
                        custom_gains_db = shm->applied_eq_db;
                    }
                    use_custom_eq = true;
                    dsp_master_on = true;
                    active_dsp_id = "custom-10band";
                }
            };

            muxc::Button b_minus;
            b_minus.Content(winrt::box_value(L"-"));
            style_action_button(b_minus, false);
            b_minus.Padding(mux::Thickness{8, 2, 8, 2});
            b_minus.Click([this, i, seed_custom_from_active_if_needed](auto const&, auto const&) {
                seed_custom_from_active_if_needed();
                custom_gains_db[i] = std::clamp(custom_gains_db[i] - 1.5f, -12.0f, 12.0f);
                if (cb.on_apply_dsp) cb.on_apply_dsp("custom-10band");
                if (cb.on_save_setting) cb.on_save_setting("dsp.custom_eq", serialize_custom_gains());
                push_audio_controls_to_shm();
                update_advanced_monitor_tick();
            });
            pm.Children().Append(b_minus);

            muxc::Button b_plus;
            b_plus.Content(winrt::box_value(L"+"));
            style_action_button(b_plus, false);
            b_plus.Padding(mux::Thickness{8, 2, 8, 2});
            b_plus.Click([this, i, seed_custom_from_active_if_needed](auto const&, auto const&) {
                seed_custom_from_active_if_needed();
                custom_gains_db[i] = std::clamp(custom_gains_db[i] + 1.5f, -12.0f, 12.0f);
                if (cb.on_apply_dsp) cb.on_apply_dsp("custom-10band");
                if (cb.on_save_setting) cb.on_save_setting("dsp.custom_eq", serialize_custom_gains());
                push_audio_controls_to_shm();
                update_advanced_monitor_tick();
            });
            pm.Children().Append(b_plus);

            col.Children().Append(pm);
            muxc::Grid::SetColumn(col, static_cast<int>(i));
            eq_grid.Children().Append(col);
        }
        eq_body.Children().Append(eq_grid);

        // Quick 1-click Live A/B Preset Bar
        muxc::TextBlock qlbl;
        qlbl.Text(L"Quick Live A/B Presets (click any to hear & see the EQ curve change instantly):");
        qlbl.FontSize(12.0);
        qlbl.Foreground(brush(col_ink_sub));
        qlbl.Margin(mux::Thickness{0, 6, 0, 0});
        eq_body.Children().Append(qlbl);

        muxc::ScrollViewer qscroll;
        qscroll.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Auto);
        qscroll.VerticalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
        muxc::StackPanel qrow;
        qrow.Orientation(muxc::Orientation::Horizontal);
        qrow.Spacing(8.0);

        const std::vector<std::pair<std::string, std::wstring>> quick_presets = {
            {"off", L"Flat / Off"},
            {"eq-bass-boost", L"Deep Bass Boost"},
            {"eq-vocal-clarity", L"Vocal Clarity"},
            {"autoeq-sennheiser-hd600", L"Sennheiser HD 600"},
            {"autoeq-sony-wh1000xm5", L"Sony WH-1000XM5"},
            {"autoeq-airpods-max", L"AirPods Max"},
            {"autoeq-gaming-headset", L"Gaming Headset"},
            {"autoeq-dt990-pro", L"DT 990 Pro"},
        };

        for (const auto& [pid, plabel] : quick_presets) {
            muxc::Button pb;
            pb.Content(winrt::box_value(plabel));
            const bool active = (!use_custom_eq && active_dsp_id == pid);
            style_action_button(pb, active);
            pb.Click([this, id = pid](auto const&, auto const&) {
                use_custom_eq = false;
                dsp_master_on = (id != "off");
                active_dsp_id = id;
                if (cb.on_apply_dsp) cb.on_apply_dsp(id);
                push_audio_controls_to_shm();
                build_advanced_monitor_view();
            });
            qrow.Children().Append(pb);
        }
        qscroll.Content(qrow);
        eq_body.Children().Append(qscroll);

        eq_card.Child(eq_body);
        cards_host.Children().Append(eq_card);

        update_advanced_monitor_tick();
    }

    void build_stats_and_social_view() {
        if (!cards_host) return;
        cards_host.Children().Clear();
        social_discord_pill_txt = nullptr;
        social_lastfm_pill_txt = nullptr;

        const auto svc = copy_runtime_services();
        const auto scfg = svc.get_social_config ? svc.get_social_config() : betteram::win::SocialConfig{};
        const auto sstat = svc.get_social_status ? svc.get_social_status() : betteram::win::SocialStatusSnapshot{};

        auto make_section_card = [&]() {
            const double cr = active_card_radius();
            muxc::Border c;
            c.Background(surface_fill());
            c.BorderThickness(mux::Thickness{0, 0, 0, 0});
            c.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
            c.Padding(mux::Thickness{18, 16, 18, 16});
            return c;
        };

        auto style_input_box = [&](const muxc::TextBox& tb, const wchar_t* placeholder, const std::string& val) {
            tb.PlaceholderText(placeholder);
            tb.Text(to_hstr(val));
            tb.Background(brush(col_canvas));
            tb.BorderThickness(mux::Thickness{0, 0, 0, 0});
            tb.Foreground(brush(col_ink));
            tb.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            tb.FontSize(12.5);
        };

        auto style_password_box = [&](const muxc::PasswordBox& pb, const wchar_t* placeholder, const std::string& val) {
            pb.PlaceholderText(placeholder);
            if (!val.empty()) pb.Password(to_hstr(val));
            pb.Background(brush(col_canvas));
            pb.BorderThickness(mux::Thickness{0, 0, 0, 0});
            pb.Foreground(brush(col_ink));
            pb.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            pb.FontSize(12.5);
        };

        // =====================================================================
        // Section 1: Social Integrations (Discord Rich Presence & Last.fm)
        // =====================================================================
        {
            muxc::Grid social_row;
            social_row.ColumnSpacing(16.0);
            muxc::ColumnDefinition sc0, sc1;
            sc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            sc1.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            social_row.ColumnDefinitions().Append(sc0);
            social_row.ColumnDefinitions().Append(sc1);

            // --- Left: Discord Rich Presence ---
            muxc::Border disc_card = make_section_card();
            muxc::StackPanel disc_body;
            disc_body.Spacing(10.0);

            muxc::Grid disc_hdr;
            muxc::ColumnDefinition dc0, dc1;
            dc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            dc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            disc_hdr.ColumnDefinitions().Append(dc0);
            disc_hdr.ColumnDefinitions().Append(dc1);

            muxc::TextBlock disc_title;
            disc_title.Text(L"Discord Rich Presence");
            disc_title.FontSize(16.0);
            disc_title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            disc_title.Foreground(brush(col_ink));
            muxc::Grid::SetColumn(disc_title, 0);
            disc_hdr.Children().Append(disc_title);

            muxc::Border disc_pill;
            disc_pill.Background(brush(col_elevated));
            disc_pill.BorderBrush(brush(col_hairline));
            disc_pill.BorderThickness(mux::Thickness{0, 0, 0, 0});
            disc_pill.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            disc_pill.Padding(mux::Thickness{9, 3, 9, 3});
            social_discord_pill_txt = muxc::TextBlock();
            social_discord_pill_txt.Text(to_hstr(sstat.discord_status_text));
            social_discord_pill_txt.FontSize(11.0);
            social_discord_pill_txt.Foreground(brush(sstat.discord_connected ? col_accent : col_ink_sub));
            disc_pill.Child(social_discord_pill_txt);
            muxc::Grid::SetColumn(disc_pill, 1);
            disc_hdr.Children().Append(disc_pill);
            disc_body.Children().Append(disc_hdr);

            muxc::TextBlock disc_desc;
            disc_desc.Text(L"Shows your live Apple Music song, artist, album art, and playback progress on your Discord profile automatically.");
            disc_desc.FontSize(12.5);
            disc_desc.TextWrapping(mux::TextWrapping::Wrap);
            disc_desc.Foreground(brush(col_ink_sub));
            disc_body.Children().Append(disc_desc);

            muxc::TextBox tb_client_id;
            style_input_box(tb_client_id, L"Optional Discord Client ID (leave default if unsure)", scfg.discord_client_id);
            disc_body.Children().Append(tb_client_id);

            muxc::StackPanel disc_actions;
            disc_actions.Orientation(muxc::Orientation::Horizontal);
            disc_actions.Spacing(8.0);

            muxc::Button btn_disc_toggle;
            btn_disc_toggle.Content(winrt::box_value(scfg.discord_enabled ? L"Disable Discord RPC" : L"Enable Discord RPC"));
            style_action_button(btn_disc_toggle, !scfg.discord_enabled);
            btn_disc_toggle.Click([this, tb_client_id](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.get_social_config && s.save_social_config) {
                    auto next = s.get_social_config();
                    next.discord_enabled = !next.discord_enabled;
                    const std::string cid = from_hstr(tb_client_id.Text());
                    if (!cid.empty()) next.discord_client_id = cid;
                    static_cast<void>(s.save_social_config(next));
                    if (status_text) {
                        status_text.Text(next.discord_enabled
                            ? L"Discord Rich Presence enabled. Connecting to Discord IPC."
                            : L"Discord Rich Presence disabled.");
                    }
                }
                build_stats_and_social_view();
            });
            disc_actions.Children().Append(btn_disc_toggle);

            muxc::Button btn_save_cid;
            btn_save_cid.Content(winrt::box_value(L"Save Client ID"));
            style_action_button(btn_save_cid, false);
            btn_save_cid.Click([this, tb_client_id](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.get_social_config && s.save_social_config) {
                    auto next = s.get_social_config();
                    const std::string cid = from_hstr(tb_client_id.Text());
                    next.discord_client_id = cid.empty() ? std::string(betteram::win::kDefaultDiscordClientId) : cid;
                    static_cast<void>(s.save_social_config(next));
                    if (status_text) status_text.Text(L"Saved Discord Client ID.");
                }
                build_stats_and_social_view();
            });
            disc_actions.Children().Append(btn_save_cid);
            disc_body.Children().Append(disc_actions);

            disc_card.Child(disc_body);
            muxc::Grid::SetColumn(disc_card, 0);
            social_row.Children().Append(disc_card);

            // --- Right: Last.fm Scrobbler ---
            muxc::Border lfm_card = make_section_card();
            muxc::StackPanel lfm_body;
            lfm_body.Spacing(8.0);

            muxc::Grid lfm_hdr;
            muxc::ColumnDefinition lc0, lc1;
            lc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            lc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            lfm_hdr.ColumnDefinitions().Append(lc0);
            lfm_hdr.ColumnDefinitions().Append(lc1);

            muxc::TextBlock lfm_title;
            lfm_title.Text(L"Last.fm Scrobbler");
            lfm_title.FontSize(16.0);
            lfm_title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            lfm_title.Foreground(brush(col_ink));
            muxc::Grid::SetColumn(lfm_title, 0);
            lfm_hdr.Children().Append(lfm_title);

            std::string lfm_pill_text = sstat.lastfm_status_text;
            if (sstat.lastfm_scrobble_count > 0 || sstat.lastfm_pending_queue_count > 0) {
                std::ostringstream oss;
                oss << sstat.lastfm_scrobble_count << " scrobbled";
                if (sstat.lastfm_pending_queue_count > 0) {
                    oss << " · " << sstat.lastfm_pending_queue_count << " queued";
                }
                lfm_pill_text = oss.str();
            }

            muxc::Border lfm_pill;
            lfm_pill.Background(brush(col_elevated));
            lfm_pill.BorderBrush(brush(scfg.lastfm_enabled ? col_accent : col_hairline));
            lfm_pill.BorderThickness(mux::Thickness{0, 0, 0, 0});
            lfm_pill.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            lfm_pill.Padding(mux::Thickness{9, 3, 9, 3});
            social_lastfm_pill_txt = muxc::TextBlock();
            social_lastfm_pill_txt.Text(to_hstr(lfm_pill_text));
            social_lastfm_pill_txt.FontSize(11.0);
            social_lastfm_pill_txt.Foreground(brush(scfg.lastfm_enabled ? col_accent : col_ink_sub));
            lfm_pill.Child(social_lastfm_pill_txt);
            muxc::Grid::SetColumn(lfm_pill, 1);
            lfm_hdr.Children().Append(lfm_pill);
            lfm_body.Children().Append(lfm_hdr);

            muxc::TextBlock lfm_desc;
            lfm_desc.Text(L"Updates Now Playing and scrobbles tracks automatically with an offline retry queue saved in ~/.betteram/scrobble_queue.json.");
            lfm_desc.FontSize(12.0);
            lfm_desc.TextWrapping(mux::TextWrapping::Wrap);
            lfm_desc.Foreground(brush(col_ink_sub));
            lfm_body.Children().Append(lfm_desc);

            // Compact 2x2 credential inputs (API Key / API Secret / Username / Password or Session Key)
            muxc::Grid cred_grid;
            cred_grid.ColumnSpacing(8.0);
            cred_grid.RowSpacing(6.0);
            muxc::ColumnDefinition cc0, cc1;
            cc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            cc1.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            cred_grid.ColumnDefinitions().Append(cc0);
            cred_grid.ColumnDefinitions().Append(cc1);
            muxc::RowDefinition cr0, cr1, cr2;
            cr0.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
            cr1.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
            cr2.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
            cred_grid.RowDefinitions().Append(cr0);
            cred_grid.RowDefinitions().Append(cr1);
            cred_grid.RowDefinitions().Append(cr2);

            muxc::TextBox tb_api_key;
            style_input_box(tb_api_key, L"Last.fm API Key", scfg.lastfm_api_key);
            muxc::Grid::SetRow(tb_api_key, 0);
            muxc::Grid::SetColumn(tb_api_key, 0);
            cred_grid.Children().Append(tb_api_key);

            muxc::PasswordBox pb_api_secret;
            style_password_box(pb_api_secret, L"Last.fm API Secret", scfg.lastfm_api_secret);
            muxc::Grid::SetRow(pb_api_secret, 0);
            muxc::Grid::SetColumn(pb_api_secret, 1);
            cred_grid.Children().Append(pb_api_secret);

            muxc::TextBox tb_user;
            style_input_box(tb_user, L"Last.fm Username", scfg.lastfm_username);
            muxc::Grid::SetRow(tb_user, 1);
            muxc::Grid::SetColumn(tb_user, 0);
            cred_grid.Children().Append(tb_user);

            muxc::PasswordBox pb_pass;
            style_password_box(pb_pass, L"Password (for Sign In)", "");
            muxc::Grid::SetRow(pb_pass, 1);
            muxc::Grid::SetColumn(pb_pass, 1);
            cred_grid.Children().Append(pb_pass);

            muxc::TextBox tb_session;
            style_input_box(tb_session, L"Session Key (auto-filled after Sign In)", scfg.lastfm_session_key);
            muxc::Grid::SetRow(tb_session, 2);
            muxc::Grid::SetColumn(tb_session, 0);
            muxc::Grid::SetColumnSpan(tb_session, 2);
            cred_grid.Children().Append(tb_session);

            lfm_body.Children().Append(cred_grid);

            if (!social_action_note.empty()) {
                muxc::TextBlock note;
                note.Text(to_hstr(social_action_note));
                note.FontSize(11.5);
                note.TextWrapping(mux::TextWrapping::Wrap);
                note.Foreground(brush(col_accent));
                lfm_body.Children().Append(note);
            }

            muxc::StackPanel lfm_actions;
            lfm_actions.Orientation(muxc::Orientation::Horizontal);
            lfm_actions.Spacing(8.0);

            muxc::Button btn_lfm_toggle;
            btn_lfm_toggle.Content(winrt::box_value(scfg.lastfm_enabled ? L"Disable Last.fm" : L"Enable Last.fm"));
            style_action_button(btn_lfm_toggle, !scfg.lastfm_enabled);
            btn_lfm_toggle.Click([this, tb_api_key, pb_api_secret, tb_user, tb_session](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.get_social_config && s.save_social_config) {
                    auto next = s.get_social_config();
                    next.lastfm_enabled = !next.lastfm_enabled;
                    next.lastfm_api_key = from_hstr(tb_api_key.Text());
                    next.lastfm_api_secret = from_hstr(pb_api_secret.Password());
                    next.lastfm_username = from_hstr(tb_user.Text());
                    next.lastfm_session_key = from_hstr(tb_session.Text());
                    static_cast<void>(s.save_social_config(next));
                    if (status_text) {
                        status_text.Text(next.lastfm_enabled
                            ? L"Last.fm scrobbling enabled."
                            : L"Last.fm scrobbling disabled.");
                    }
                }
                build_stats_and_social_view();
            });
            lfm_actions.Children().Append(btn_lfm_toggle);

            muxc::Button btn_lfm_signin;
            btn_lfm_signin.Content(winrt::box_value(lastfm_authenticating ? L"Signing In..." : L"Sign In & Save"));
            btn_lfm_signin.IsEnabled(!lastfm_authenticating);
            style_action_button(btn_lfm_signin, true);
            btn_lfm_signin.Click([this, tb_api_key, pb_api_secret, tb_user, pb_pass, tb_session](auto const&, auto const&) {
                const std::string api_key = from_hstr(tb_api_key.Text());
                const std::string api_secret = from_hstr(pb_api_secret.Password());
                const std::string username = from_hstr(tb_user.Text());
                const std::string password = from_hstr(pb_pass.Password());
                const std::string manual_sk = from_hstr(tb_session.Text());

                const auto s = copy_runtime_services();
                if (!s.save_social_config || !s.get_social_config) return;

                // If user supplied a session key directly without password, save immediately without network call.
                if (password.empty()) {
                    auto next = s.get_social_config();
                    next.lastfm_api_key = api_key;
                    next.lastfm_api_secret = api_secret;
                    next.lastfm_username = username;
                    next.lastfm_session_key = manual_sk;
                    if (!manual_sk.empty()) next.lastfm_enabled = true;
                    static_cast<void>(s.save_social_config(next));
                    social_action_note = manual_sk.empty()
                        ? "Saved Last.fm credentials. Enter your password or a session key to sign in."
                        : "Saved Last.fm session key and enabled scrobbling.";
                    build_stats_and_social_view();
                    return;
                }

                if (!s.authenticate_lastfm_mobile || !overlay_root) return;
                auto dq = overlay_root.DispatcherQueue();
                if (!dq) return;

                lastfm_authenticating = true;
                social_action_note = "Authenticating with Last.fm on background thread...";
                build_stats_and_social_view();

                auto alive_ref = alive;
                std::thread([this, alive_ref, dq, auth_fn = s.authenticate_lastfm_mobile,
                             get_fn = s.get_social_config, save_fn = s.save_social_config,
                             username, password, api_key, api_secret]() {
                    const auto res = auth_fn(username, password, api_key, api_secret);
                    if (res.ok && get_fn && save_fn) {
                        auto next = get_fn();
                        next.lastfm_api_key = api_key;
                        next.lastfm_api_secret = api_secret;
                        next.lastfm_username = res.username.empty() ? username : res.username;
                        next.lastfm_session_key = res.session_key;
                        next.lastfm_enabled = true;
                        static_cast<void>(save_fn(next));
                    }
                    dq.TryEnqueue([this, alive_ref, res]() {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        lastfm_authenticating = false;
                        if (res.ok) {
                            social_action_note = "Signed in as " + res.username + ". Last.fm scrobbling is live.";
                        } else {
                            social_action_note = "Last.fm sign-in failed: " + (res.error.empty() ? "Check credentials." : res.error);
                        }
                        if (status_text) status_text.Text(to_hstr(social_action_note));
                        if (open && active_category == "more" && more_subtab == "stats") {
                            build_stats_and_social_view();
                        }
                    });
                }).detach();
            });
            lfm_actions.Children().Append(btn_lfm_signin);
            lfm_body.Children().Append(lfm_actions);

            lfm_card.Child(lfm_body);
            muxc::Grid::SetColumn(lfm_card, 1);
            social_row.Children().Append(lfm_card);
            cards_host.Children().Append(social_row);
        }

        // =====================================================================
        // Section 2: Listening Stats (7 Days | 30 Days | All Time)
        // =====================================================================
        {
            const auto summary = svc.query_stats_summary
                ? svc.query_stats_summary(stats_range)
                : betteram::core::StatsSummary{};

            muxc::Border stats_card = make_section_card();
            muxc::StackPanel stats_body;
            stats_body.Spacing(14.0);

            muxc::Grid stats_hdr;
            muxc::ColumnDefinition stc0, stc1;
            stc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            stc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            stats_hdr.ColumnDefinitions().Append(stc0);
            stats_hdr.ColumnDefinitions().Append(stc1);

            muxc::StackPanel st_titles;
            st_titles.Spacing(2.0);
            muxc::TextBlock st_h;
            st_h.Text(L"Listening Stats");
            st_h.FontSize(17.0);
            st_h.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            st_h.Foreground(brush(col_ink));
            st_titles.Children().Append(st_h);

            muxc::TextBlock st_sub;
            st_sub.Text(L"100% local SQLite listening analytics tracked live from Apple Music (~/.betteram/listening_stats.db).");
            st_sub.FontSize(12.0);
            st_sub.Foreground(brush(col_ink_sub));
            st_titles.Children().Append(st_sub);
            muxc::Grid::SetColumn(st_titles, 0);
            stats_hdr.Children().Append(st_titles);

            muxc::StackPanel range_pills;
            range_pills.Orientation(muxc::Orientation::Horizontal);
            range_pills.Spacing(6.0);
            range_pills.VerticalAlignment(mux::VerticalAlignment::Center);
            auto add_range_btn = [&](betteram::core::StatsRange r, const wchar_t* lbl) {
                muxc::Button b;
                b.Content(winrt::box_value(lbl));
                style_action_button(b, stats_range == r);
                b.Click([this, r](auto const&, auto const&) {
                    stats_range = r;
                    build_stats_and_social_view();
                });
                range_pills.Children().Append(b);
            };
            add_range_btn(betteram::core::StatsRange::Days7, L"7 Days");
            add_range_btn(betteram::core::StatsRange::Days30, L"30 Days");
            add_range_btn(betteram::core::StatsRange::AllTime, L"All Time");
            muxc::Grid::SetColumn(range_pills, 1);
            stats_hdr.Children().Append(range_pills);
            stats_body.Children().Append(stats_hdr);

            // KPI Summary Row (5 clean tiles)
            muxc::Grid kpi_grid;
            kpi_grid.ColumnSpacing(10.0);
            for (int c = 0; c < 5; ++c) {
                muxc::ColumnDefinition kd;
                kd.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                kpi_grid.ColumnDefinitions().Append(kd);
            }
            auto add_kpi = [&](int col_idx, const std::string& label, const std::string& val, const std::string& sub) {
                muxc::Border tile;
                tile.Background(brush(col_canvas));
                tile.BorderBrush(brush(col_hairline));
                tile.BorderThickness(mux::Thickness{0, 0, 0, 0});
                tile.CornerRadius(mux::CornerRadius{8, 8, 8, 8});
                tile.Padding(mux::Thickness{12, 10, 12, 10});

                muxc::StackPanel tp;
                tp.Spacing(2.0);
                muxc::TextBlock tl;
                tl.Text(to_hstr(label));
                tl.FontSize(11.0);
                tl.Foreground(brush(col_ink_sub));
                tp.Children().Append(tl);

                muxc::TextBlock tv;
                tv.Text(to_hstr(val));
                tv.FontSize(19.0);
                tv.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                tv.Foreground(brush(col_ink));
                tp.Children().Append(tv);

                if (!sub.empty()) {
                    muxc::TextBlock ts;
                    ts.Text(to_hstr(sub));
                    ts.FontSize(11.0);
                    ts.Foreground(brush(col_accent));
                    tp.Children().Append(ts);
                }
                tile.Child(tp);
                muxc::Grid::SetColumn(tile, col_idx);
                kpi_grid.Children().Append(tile);
            };

            std::ostringstream qual_val;
            qual_val << static_cast<int>(std::lround(summary.lossless_percent)) << "% / "
                     << static_cast<int>(std::lround(summary.atmos_percent)) << "%";
            add_kpi(0, "LISTENING TIME", format_duration_friendly(summary.total_listened_seconds),
                    std::to_string(summary.unique_artists) + " artists");
            add_kpi(1, "TOTAL PLAYS", std::to_string(summary.total_plays),
                    std::to_string(summary.unique_tracks) + " tracks");
            add_kpi(2, "DAY STREAK", std::to_string(summary.current_day_streak) + "d",
                    "Best: " + std::to_string(summary.longest_day_streak) + "d");
            add_kpi(3, "LOSSLESS / ATMOS", qual_val.str(), "Audio quality");
            add_kpi(4, "PEAK HOUR", summary.total_plays > 0 ? format_hour_12h(summary.peak_hour_local) : "--",
                    "Local time");
            stats_body.Children().Append(kpi_grid);

            // 24-Bar Hourly Listening Activity Sparkline
            {
                muxc::Border spark_box;
                spark_box.Background(brush(col_canvas));
                spark_box.BorderBrush(brush(col_hairline));
                spark_box.BorderThickness(mux::Thickness{0, 0, 0, 0});
                spark_box.CornerRadius(mux::CornerRadius{8, 8, 8, 8});
                spark_box.Padding(mux::Thickness{14, 10, 14, 10});

                muxc::StackPanel sp_body;
                sp_body.Spacing(6.0);

                muxc::TextBlock sp_lbl;
                sp_lbl.Text(L"Hourly Listening Activity (24h Local)");
                sp_lbl.FontSize(11.5);
                sp_lbl.Foreground(brush(col_ink_sub));
                sp_body.Children().Append(sp_lbl);

                std::int64_t max_hr = 1;
                for (auto cnt : summary.hourly_activity) {
                    if (cnt > max_hr) max_hr = cnt;
                }

                muxc::Grid bars_grid;
                bars_grid.Height(58.0);
                bars_grid.ColumnSpacing(4.0);
                for (std::size_t h = 0; h < 24u; ++h) {
                    muxc::ColumnDefinition bd;
                    bd.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                    bars_grid.ColumnDefinitions().Append(bd);

                    const double ratio = static_cast<double>(summary.hourly_activity[h]) / static_cast<double>(max_hr);
                    muxc::Border bar;
                    bar.Height(std::max(4.0, ratio * 52.0));
                    bar.CornerRadius(mux::CornerRadius{2.5, 2.5, 1.5, 1.5});
                    bar.VerticalAlignment(mux::VerticalAlignment::Bottom);
                    const bool is_peak = (summary.total_plays > 0 && static_cast<int>(h) == summary.peak_hour_local);
                    bar.Background(brush(is_peak ? col_accent : (summary.hourly_activity[h] > 0 ? col_ink : col_hairline)));
                    bar.Opacity(is_peak ? 1.0 : (summary.hourly_activity[h] > 0 ? 0.65 : 0.45));
                    muxc::Grid::SetColumn(bar, static_cast<int>(h));
                    bars_grid.Children().Append(bar);
                }
                sp_body.Children().Append(bars_grid);

                muxc::Grid axis_row;
                for (int i = 0; i < 5; ++i) {
                    muxc::ColumnDefinition ad;
                    ad.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                    axis_row.ColumnDefinitions().Append(ad);
                }
                const std::array<const wchar_t*, 5> axis_lbls = {L"12 AM", L"6 AM", L"12 PM", L"6 PM", L"11 PM"};
                for (int i = 0; i < 5; ++i) {
                    muxc::TextBlock at;
                    at.Text(axis_lbls[static_cast<std::size_t>(i)]);
                    at.FontSize(10.5);
                    at.Foreground(brush(col_ink_sub));
                    at.HorizontalAlignment(i == 0 ? mux::HorizontalAlignment::Left
                                         : i == 4 ? mux::HorizontalAlignment::Right
                                                  : mux::HorizontalAlignment::Center);
                    muxc::Grid::SetColumn(at, i);
                    axis_row.Children().Append(at);
                }
                sp_body.Children().Append(axis_row);
                spark_box.Child(sp_body);
                stats_body.Children().Append(spark_box);
            }

            // Ranked Lists (2x2 Grid: Top Artists, Top Tracks, Top Albums, Recent Plays)
            if (summary.total_plays == 0) {
                muxc::TextBlock empty_st;
                empty_st.Text(L"No plays recorded in this range yet. Listen to any song for at least 15 seconds in Apple Music to populate your charts.");
                empty_st.FontSize(12.5);
                empty_st.TextWrapping(mux::TextWrapping::Wrap);
                empty_st.Foreground(brush(col_ink_sub));
                stats_body.Children().Append(empty_st);
            } else {
                auto make_rank_panel = [&](const wchar_t* heading, const std::vector<std::pair<std::string, std::string>>& rows) {
                    muxc::Border box;
                    box.Background(brush(col_canvas));
                    box.BorderBrush(brush(col_hairline));
                    box.BorderThickness(mux::Thickness{0, 0, 0, 0});
                    box.CornerRadius(mux::CornerRadius{8, 8, 8, 8});
                    box.Padding(mux::Thickness{12, 10, 12, 10});

                    muxc::StackPanel p;
                    p.Spacing(6.0);
                    muxc::TextBlock h;
                    h.Text(heading);
                    h.FontSize(13.0);
                    h.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                    h.Foreground(brush(col_ink));
                    p.Children().Append(h);

                    if (rows.empty()) {
                        muxc::TextBlock none;
                        none.Text(L"No entries yet.");
                        none.FontSize(12.0);
                        none.Foreground(brush(col_ink_sub));
                        p.Children().Append(none);
                    } else {
                        for (std::size_t i = 0; i < rows.size(); ++i) {
                            muxc::Grid rg;
                            muxc::ColumnDefinition r0, r1;
                            r0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                            r1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                            rg.ColumnDefinitions().Append(r0);
                            rg.ColumnDefinitions().Append(r1);
                            rg.ColumnSpacing(8.0);

                            muxc::TextBlock lt;
                            lt.Text(to_hstr(rows[i].first));
                            lt.FontSize(12.0);
                            lt.TextTrimming(mux::TextTrimming::CharacterEllipsis);
                            lt.Foreground(brush(col_ink));
                            muxc::Grid::SetColumn(lt, 0);
                            rg.Children().Append(lt);

                            muxc::TextBlock rt;
                            rt.Text(to_hstr(rows[i].second));
                            rt.FontSize(11.5);
                            rt.Foreground(brush(col_ink_sub));
                            muxc::Grid::SetColumn(rt, 1);
                            rg.Children().Append(rt);

                            p.Children().Append(rg);
                        }
                    }
                    box.Child(p);
                    return box;
                };

                std::vector<std::pair<std::string, std::string>> artist_rows;
                for (std::size_t i = 0; i < summary.top_artists.size() && i < 8u; ++i) {
                    const auto& a = summary.top_artists[i];
                    artist_rows.emplace_back(
                        std::to_string(i + 1) + ". " + a.name,
                        std::to_string(a.play_count) + " plays · " + format_duration_friendly(a.listened_seconds));
                }
                std::vector<std::pair<std::string, std::string>> track_rows;
                for (std::size_t i = 0; i < summary.top_tracks.size() && i < 8u; ++i) {
                    const auto& t = summary.top_tracks[i];
                    track_rows.emplace_back(
                        std::to_string(i + 1) + ". " + t.title + (t.artist.empty() ? "" : (" · " + t.artist)),
                        std::to_string(t.play_count) + " plays");
                }
                std::vector<std::pair<std::string, std::string>> album_rows;
                for (std::size_t i = 0; i < summary.top_albums.size() && i < 8u; ++i) {
                    const auto& al = summary.top_albums[i];
                    album_rows.emplace_back(
                        std::to_string(i + 1) + ". " + al.album + (al.artist.empty() ? "" : (" · " + al.artist)),
                        std::to_string(al.play_count) + " plays");
                }
                std::vector<std::pair<std::string, std::string>> recent_rows;
                for (std::size_t i = 0; i < summary.recent_plays.size() && i < 8u; ++i) {
                    const auto& rp = summary.recent_plays[i];
                    recent_rows.emplace_back(
                        rp.title + (rp.artist.empty() ? "" : (" · " + rp.artist)),
                        format_recent_timestamp(rp.started_at_unix));
                }

                muxc::Grid lists_grid;
                lists_grid.ColumnSpacing(12.0);
                lists_grid.RowSpacing(12.0);
                muxc::ColumnDefinition lgc0, lgc1;
                lgc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                lgc1.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                lists_grid.ColumnDefinitions().Append(lgc0);
                lists_grid.ColumnDefinitions().Append(lgc1);
                muxc::RowDefinition lgr0, lgr1;
                lgr0.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
                lgr1.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
                lists_grid.RowDefinitions().Append(lgr0);
                lists_grid.RowDefinitions().Append(lgr1);

                auto p_art = make_rank_panel(L"Top Artists", artist_rows);
                muxc::Grid::SetRow(p_art, 0);
                muxc::Grid::SetColumn(p_art, 0);
                lists_grid.Children().Append(p_art);

                auto p_trk = make_rank_panel(L"Top Tracks", track_rows);
                muxc::Grid::SetRow(p_trk, 0);
                muxc::Grid::SetColumn(p_trk, 1);
                lists_grid.Children().Append(p_trk);

                auto p_alb = make_rank_panel(L"Top Albums", album_rows);
                muxc::Grid::SetRow(p_alb, 1);
                muxc::Grid::SetColumn(p_alb, 0);
                lists_grid.Children().Append(p_alb);

                auto p_rec = make_rank_panel(L"Recent Plays", recent_rows);
                muxc::Grid::SetRow(p_rec, 1);
                muxc::Grid::SetColumn(p_rec, 1);
                lists_grid.Children().Append(p_rec);

                stats_body.Children().Append(lists_grid);
            }

            stats_card.Child(stats_body);
            cards_host.Children().Append(stats_card);
        }

        // =====================================================================
        // Section 3: New Releases Radar (Async WinHTTP iTunes Search API)
        // =====================================================================
        {
            const auto releases = svc.get_cached_releases
                ? svc.get_cached_releases(24)
                : std::vector<betteram::core::ReleaseItem>{};

            muxc::Border radar_card = make_section_card();
            muxc::StackPanel radar_body;
            radar_body.Spacing(12.0);

            muxc::Grid radar_hdr;
            muxc::ColumnDefinition rdc0, rdc1;
            rdc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            rdc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            radar_hdr.ColumnDefinitions().Append(rdc0);
            radar_hdr.ColumnDefinitions().Append(rdc1);

            muxc::StackPanel rd_titles;
            rd_titles.Spacing(2.0);
            muxc::TextBlock rd_h;
            rd_h.Text(L"New Releases Radar");
            rd_h.FontSize(17.0);
            rd_h.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            rd_h.Foreground(brush(col_ink));
            rd_titles.Children().Append(rd_h);

            muxc::TextBlock rd_sub;
            rd_sub.Text(L"Latest albums, EPs, and singles from your top artists, fetched asynchronously and cached locally.");
            rd_sub.FontSize(12.0);
            rd_sub.Foreground(brush(col_ink_sub));
            rd_titles.Children().Append(rd_sub);
            muxc::Grid::SetColumn(rd_titles, 0);
            radar_hdr.Children().Append(rd_titles);

            muxc::Button btn_refresh;
            btn_refresh.Content(winrt::box_value(radar_refreshing ? L"Refreshing..." : L"Refresh Radar"));
            btn_refresh.IsEnabled(!radar_refreshing);
            style_action_button(btn_refresh, true);
            btn_refresh.VerticalAlignment(mux::VerticalAlignment::Center);
            btn_refresh.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (!s.refresh_releases_radar || !overlay_root) return;
                auto dq = overlay_root.DispatcherQueue();
                if (!dq) return;

                radar_refreshing = true;
                radar_action_note = "Checking iTunes Search API for latest releases from your top artists...";
                build_stats_and_social_view();

                auto alive_ref = alive;
                std::thread([this, alive_ref, dq, fn = s.refresh_releases_radar]() {
                    const auto fetched = fn(true, 24);
                    const std::size_t count = fetched.size();
                    dq.TryEnqueue([this, alive_ref, count]() {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        radar_refreshing = false;
                        radar_action_note = (count > 0)
                            ? ("Radar updated: showing " + std::to_string(count) + " recent releases.")
                            : "No releases found yet. Play a few songs first so BetterAM knows your top artists!";
                        if (status_text) status_text.Text(to_hstr(radar_action_note));
                        if (open && active_category == "more" && more_subtab == "stats") {
                            build_stats_and_social_view();
                        }
                    });
                }).detach();
            });
            muxc::Grid::SetColumn(btn_refresh, 1);
            radar_hdr.Children().Append(btn_refresh);
            radar_body.Children().Append(radar_hdr);

            if (!radar_action_note.empty()) {
                muxc::TextBlock rnote;
                rnote.Text(to_hstr(radar_action_note));
                rnote.FontSize(12.0);
                rnote.Foreground(brush(col_accent));
                radar_body.Children().Append(rnote);
            }

            if (releases.empty()) {
                muxc::TextBlock empty_rd;
                empty_rd.Text(L"No cached releases yet. Click \"Refresh Radar\" after playing a few tracks to discover new releases from your favorite artists.");
                empty_rd.FontSize(12.5);
                empty_rd.TextWrapping(mux::TextWrapping::Wrap);
                empty_rd.Foreground(brush(col_ink_sub));
                radar_body.Children().Append(empty_rd);
            } else {
                const std::size_t cols = desired_columns();
                for (std::size_t i = 0; i < releases.size(); i += cols) {
                    muxc::Grid rrow;
                    rrow.ColumnSpacing(12.0);
                    for (std::size_t c = 0; c < cols; ++c) {
                        muxc::ColumnDefinition cd;
                        cd.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                        rrow.ColumnDefinitions().Append(cd);
                    }
                    for (std::size_t c = 0; c < cols && (i + c) < releases.size(); ++c) {
                        const auto& rel = releases[i + c];
                        muxc::Border tile;
                        tile.Background(brush(col_canvas));
                        tile.BorderBrush(brush(col_hairline));
                        tile.BorderThickness(mux::Thickness{0, 0, 0, 0});
                        tile.CornerRadius(mux::CornerRadius{8, 8, 8, 8});
                        tile.Padding(mux::Thickness{12, 10, 12, 10});

                        muxc::StackPanel tp;
                        tp.Spacing(4.0);

                        muxc::Grid thdr;
                        muxc::ColumnDefinition tc0, tc1;
                        tc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                        tc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                        thdr.ColumnDefinitions().Append(tc0);
                        thdr.ColumnDefinitions().Append(tc1);

                        muxc::TextBlock rtitle;
                        rtitle.Text(to_hstr(rel.title));
                        rtitle.FontSize(13.5);
                        rtitle.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                        rtitle.TextTrimming(mux::TextTrimming::CharacterEllipsis);
                        rtitle.Foreground(brush(col_ink));
                        muxc::Grid::SetColumn(rtitle, 0);
                        thdr.Children().Append(rtitle);

                        muxc::Border type_pill;
                        type_pill.Background(brush(col_elevated));
                        type_pill.BorderBrush(brush(col_hairline));
                        type_pill.BorderThickness(mux::Thickness{0, 0, 0, 0});
                        type_pill.CornerRadius(mux::CornerRadius{4, 4, 4, 4});
                        type_pill.Padding(mux::Thickness{6, 1, 6, 1});
                        muxc::TextBlock type_txt;
                        type_txt.Text(to_hstr(rel.collection_type.empty() ? "Release" : rel.collection_type));
                        type_txt.FontSize(10.5);
                        type_txt.Foreground(brush(col_accent));
                        type_pill.Child(type_txt);
                        muxc::Grid::SetColumn(type_pill, 1);
                        thdr.Children().Append(type_pill);
                        tp.Children().Append(thdr);

                        const std::string date_short = rel.release_date_iso.size() >= 10u
                            ? rel.release_date_iso.substr(0, 10)
                            : rel.release_date_iso;
                        muxc::TextBlock rmeta;
                        rmeta.Text(to_hstr(rel.artist + (date_short.empty() ? "" : ("  ·  " + date_short))));
                        rmeta.FontSize(11.5);
                        rmeta.TextTrimming(mux::TextTrimming::CharacterEllipsis);
                        rmeta.Foreground(brush(col_ink_sub));
                        tp.Children().Append(rmeta);

                        if (!rel.store_url.empty()) {
                            muxc::Button btn_open;
                            btn_open.Content(winrt::box_value(L"Open in Store"));
                            style_action_button(btn_open, false);
                            btn_open.Padding(mux::Thickness{9, 3, 9, 3});
                            btn_open.FontSize(11.0);
                            btn_open.Margin(mux::Thickness{0, 4, 0, 0});
                            btn_open.Click([url = rel.store_url](auto const&, auto const&) {
                                const auto wurl = to_hstr(url);
                                ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                            });
                            tp.Children().Append(btn_open);
                        }

                        tile.Child(tp);
                        muxc::Grid::SetColumn(tile, static_cast<int>(c));
                        rrow.Children().Append(tile);
                    }
                    radar_body.Children().Append(rrow);
                }
            }

            radar_card.Child(radar_body);
            cards_host.Children().Append(radar_card);
        }

        // Quiet one-line Apple Music version / compatibility footer (moved out of the top header)
        {
            const auto ci = svc.get_compat_info ? svc.get_compat_info() : CompatBadgeInfo{};
            muxc::TextBlock foot_meta;
            foot_meta.Text(to_hstr("Apple Music " + ci.version_string + " · " + ci.status_label));
            foot_meta.FontSize(12.0);
            foot_meta.Foreground(brush(col_ink_sub));
            foot_meta.Margin(mux::Thickness{4, 4, 4, 0});
            cards_host.Children().Append(foot_meta);
        }
    }

    void build_dj_lab_view() {
        if (!cards_host) return;
        cards_host.Children().Clear();
        dj_lyrics_status_txt = nullptr;
        dj_rec_badge_txt = nullptr;
        dj_rec_readout_txt = nullptr;
        dj_rec_toggle_btn = nullptr;
        dj_cue_track_txt = nullptr;
        dj_loop_range_txt = nullptr;

        const auto svc = copy_runtime_services();
        const auto cur_track = svc.get_live_track_brief ? svc.get_live_track_brief() : LiveTrackBrief{};
        const std::string cur_track_key = !cur_track.title.empty()
            ? betteram::core::TrackMemoryStore::make_track_key(cur_track.title, cur_track.artist)
            : std::string{};

        const bool lyrics_visuals_only = (active_category == "lyrics_sing" && lyrics_subtab == "lyrics");
        const bool dj_audio_only = (active_category == "sound" && sound_subtab == "dj");

        auto make_section_card = [&](bool /*highlight_border*/ = false) {
            const double cr = active_card_radius();
            muxc::Border c;
            c.Background(surface_fill());
            c.BorderThickness(mux::Thickness{0, 0, 0, 0});
            c.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
            c.Padding(mux::Thickness{18, 16, 18, 16});
            return c;
        };

        auto make_badge_pill = [&](const std::string& text, bool accent_text, muxc::TextBlock* out_txt = nullptr) {
            muxc::Border p;
            p.Background(brush(col_elevated));
            p.BorderThickness(mux::Thickness{0, 0, 0, 0});
            p.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            p.Padding(mux::Thickness{10, 3, 10, 3});
            p.VerticalAlignment(mux::VerticalAlignment::Center);
            muxc::TextBlock t;
            t.Text(to_hstr(text));
            t.FontSize(11.5);
            t.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            t.Foreground(brush(accent_text ? col_accent : col_ink_sub));
            p.Child(t);
            if (out_txt) *out_txt = t;
            return p;
        };

        auto make_card_header = [&](const std::string& title_str, const muxc::Border& right_pill) {
            muxc::Grid g;
            muxc::ColumnDefinition c0, c1;
            c0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            c1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            g.ColumnDefinitions().Append(c0);
            g.ColumnDefinitions().Append(c1);

            muxc::TextBlock title;
            title.Text(to_hstr(title_str));
            title.FontSize(16.0);
            title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            title.Foreground(brush(col_ink));
            title.VerticalAlignment(mux::VerticalAlignment::Center);
            muxc::Grid::SetColumn(title, 0);
            g.Children().Append(title);

            muxc::Grid::SetColumn(right_pill, 1);
            g.Children().Append(right_pill);
            return g;
        };

        if (!dj_lab_note.empty()) {
            muxc::Border note_banner = make_section_card(true);
            note_banner.Padding(mux::Thickness{14, 10, 14, 10});
            muxc::TextBlock nt;
            nt.Text(to_hstr(dj_lab_note));
            nt.FontSize(12.5);
            nt.TextWrapping(mux::TextWrapping::Wrap);
            nt.Foreground(brush(col_ink));
            note_banner.Child(nt);
            cards_host.Children().Append(note_banner);
        }

        // =====================================================================
        // Card 1: Full-Screen Cinema Visualizer (shown in Lyrics & Sing -> Lyrics & Visuals)
        // =====================================================================
        if (!dj_audio_only) {
            const bool vis_open = svc.is_visualizer_open ? svc.is_visualizer_open() : false;
            const auto* shm = audio_shm.get();
            const std::uint8_t cur_mode = shm ? shm->visualizer_mode.load(std::memory_order_acquire) : 0u;

            muxc::Border card = make_section_card(vis_open);
            muxc::StackPanel body;
            body.Spacing(10.0);

            body.Children().Append(make_card_header(
                tr_ui("sec.visualizer", "Full-Screen Cinema Visualizer"),
                make_badge_pill(vis_open ? "ACTIVE · Ctrl+Alt+V" : "Ctrl+Alt+V", vis_open)));

            muxc::TextBlock desc;
            desc.Text(L"Beat-reactive 45 fps visualizer driven by live 32-band FFT spectrum, 64-sample waveform scope, bass-onset pulse, and synchronized lyrics. Press Esc to close.");
            desc.FontSize(12.5);
            desc.TextWrapping(mux::TextWrapping::Wrap);
            desc.Foreground(brush(col_ink_sub));
            body.Children().Append(desc);

            muxc::StackPanel row;
            row.Orientation(muxc::Orientation::Horizontal);
            row.Spacing(8.0);

            const std::array<std::pair<std::uint8_t, const wchar_t*>, 4> modes = {{
                {0u, L"Cinema Bars"},
                {1u, L"Radial Halo"},
                {2u, L"Oscilloscope"},
                {3u, L"Lyrics Cinema"},
            }};
            for (const auto& [m, lbl] : modes) {
                muxc::Button b;
                b.Content(winrt::box_value(lbl));
                style_option_chip(b, vis_open && cur_mode == m);
                b.Click([this, m](auto const&, auto const&) {
                    const auto s = copy_runtime_services();
                    if (s.open_visualizer) {
                        s.open_visualizer(m);
                    }
                    dj_lab_note = "Launched Cinema Visualizer (press Esc or Ctrl+Alt+V anytime to close).";
                    build_dj_lab_view();
                });
                row.Children().Append(b);
            }
            if (vis_open) {
                muxc::Button b_close;
                b_close.Content(winrt::box_value(L"Close Visualizer"));
                style_action_button(b_close, false);
                b_close.Click([this](auto const&, auto const&) {
                    const auto s = copy_runtime_services();
                    if (s.toggle_visualizer) s.toggle_visualizer();
                    build_dj_lab_view();
                });
                row.Children().Append(b_close);
            }
            body.Children().Append(row);

            card.Child(body);
            cards_host.Children().Append(card);
        }

        // =====================================================================
        // Card 2: Floating Desktop Lyrics Overlay (shown in Lyrics & Sing -> Lyrics & Visuals)
        // =====================================================================
        if (!dj_audio_only) {
            const auto dcfg = svc.get_desktop_lyrics_config ? svc.get_desktop_lyrics_config() : betteram::win::DesktopLyricsConfig{};
            const std::string dstat = svc.get_desktop_lyrics_status ? svc.get_desktop_lyrics_status() : "Ready";

            muxc::Border card = make_section_card(dcfg.enabled);
            muxc::StackPanel body;
            body.Spacing(10.0);

            // Header with native ToggleSwitch (clean Apple Settings pattern, zero red button clutter)
            {
                muxc::Grid lyr_hdr;
                muxc::ColumnDefinition lc0, lc1, lc2;
                lc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                lc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                lc2.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                lyr_hdr.ColumnDefinitions().Append(lc0);
                lyr_hdr.ColumnDefinitions().Append(lc1);
                lyr_hdr.ColumnDefinitions().Append(lc2);
                lyr_hdr.ColumnSpacing(12.0);

                muxc::TextBlock lyr_t;
                lyr_t.Text(to_hstr(tr_ui("sec.desktop_lyrics", "Floating Desktop Lyrics")));
                lyr_t.FontSize(16.0);
                lyr_t.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                lyr_t.Foreground(brush(col_ink));
                lyr_t.VerticalAlignment(mux::VerticalAlignment::Center);
                muxc::Grid::SetColumn(lyr_t, 0);
                lyr_hdr.Children().Append(lyr_t);

                auto pill_el = make_badge_pill(dstat, dcfg.enabled, &dj_lyrics_status_txt);
                muxc::Grid::SetColumn(pill_el, 1);
                lyr_hdr.Children().Append(pill_el);

                muxc::ToggleSwitch ts_lyr;
                muxa::AutomationProperties::SetName(ts_lyr, L"Enable Floating Desktop Lyrics");
                style_toggle_switch(ts_lyr);
                ts_lyr.OnContent(winrt::box_value(L"On"));
                ts_lyr.OffContent(winrt::box_value(L"Off"));
                ts_lyr.MinWidth(0.0);
                ts_lyr.IsOn(dcfg.enabled);
                ts_lyr.Toggled([this](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                    auto sw = sender.try_as<muxc::ToggleSwitch>();
                    if (!sw) return;
                    const auto s = copy_runtime_services();
                    if (s.get_desktop_lyrics_config && s.set_desktop_lyrics_config) {
                        auto next = s.get_desktop_lyrics_config();
                        next.enabled = sw.IsOn();
                        s.set_desktop_lyrics_config(next);
                    }
                    build_dj_lab_view();
                });
                muxc::Grid::SetColumn(ts_lyr, 2);
                lyr_hdr.Children().Append(ts_lyr);
                body.Children().Append(lyr_hdr);
            }

            muxc::TextBlock desc;
            desc.Text(L"Borderless floating lyrics synced live to playback. Pick any monitor, snap to any corner, or unlock to drag freely.");
            desc.FontSize(12.5);
            desc.TextWrapping(mux::TextWrapping::Wrap);
            desc.Foreground(brush(col_ink_sub));
            body.Children().Append(desc);

            muxc::StackPanel row1;
            row1.Orientation(muxc::Orientation::Horizontal);
            row1.Spacing(8.0);

            muxc::Button btn_lock;
            btn_lock.Content(winrt::box_value(
                dcfg.click_through_locked ? L"Position: Locked" : L"Position: Draggable"));
            style_option_chip(btn_lock, !dcfg.click_through_locked);
            btn_lock.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.get_desktop_lyrics_config && s.set_desktop_lyrics_config) {
                    auto next = s.get_desktop_lyrics_config();
                    next.click_through_locked = !next.click_through_locked;
                    s.set_desktop_lyrics_config(next);
                }
                build_dj_lab_view();
            });
            row1.Children().Append(btn_lock);

            muxc::Button btn_bg;
            btn_bg.Content(winrt::box_value(dcfg.show_backdrop ? L"Style: Frosted Glass" : L"Style: Floating Text"));
            style_option_chip(btn_bg, dcfg.show_backdrop);
            btn_bg.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.get_desktop_lyrics_config && s.set_desktop_lyrics_config) {
                    auto next = s.get_desktop_lyrics_config();
                    next.show_backdrop = !next.show_backdrop;
                    s.set_desktop_lyrics_config(next);
                }
                build_dj_lab_view();
            });
            row1.Children().Append(btn_bg);
            body.Children().Append(row1);

            // Display / Multi-Monitor Selector Row (supports Primary, 2nd, 3rd+ monitors)
            {
                const auto monitors = betteram::win::enumerate_desktop_lyrics_monitors();
                const int active_mon = (dcfg.monitor_index >= 0 &&
                                        static_cast<std::size_t>(dcfg.monitor_index) < monitors.size())
                                           ? dcfg.monitor_index
                                           : 0;

                muxc::StackPanel mon_row;
                mon_row.Orientation(muxc::Orientation::Horizontal);
                mon_row.Spacing(8.0);

                muxc::TextBlock mon_lbl;
                mon_lbl.Text(L"Display:");
                mon_lbl.FontSize(12.0);
                mon_lbl.Foreground(brush(col_ink_sub));
                mon_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
                mon_row.Children().Append(mon_lbl);

                for (const auto& m : monitors) {
                    muxc::Button mb;
                    mb.Content(winrt::box_value(to_hstr(m.label)));
                    style_option_chip(mb, active_mon == m.index);
                    mb.Click([this, idx = m.index](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.get_desktop_lyrics_config && s.set_desktop_lyrics_config) {
                            auto next = s.get_desktop_lyrics_config();
                            next.monitor_index = idx;
                            // If previously dragged freely on another monitor, snap cleanly onto the newly chosen display.
                            if (next.anchor == betteram::win::DesktopLyricsAnchor::Custom) {
                                next.anchor = betteram::win::DesktopLyricsAnchor::BottomCenter;
                                next.pos_x = -1;
                                next.pos_y = -1;
                            }
                            s.set_desktop_lyrics_config(next);
                        }
                        build_dj_lab_view();
                    });
                    mon_row.Children().Append(mb);
                }

                muxc::Button btn_refresh_mon;
                btn_refresh_mon.Content(winrt::box_value(L"Detect Displays"));
                style_action_button(btn_refresh_mon, false);
                btn_refresh_mon.Click([this](auto const&, auto const&) {
                    build_dj_lab_view();
                });
                mon_row.Children().Append(btn_refresh_mon);
                body.Children().Append(mon_row);
            }

            // Placement 3x3 Screen Pad + Appearance / Width Controls side-by-side
            {
                muxc::StackPanel layout_row;
                layout_row.Orientation(muxc::Orientation::Horizontal);
                layout_row.Spacing(20.0);

                // Left: 3x3 Screen Position Pad (Top/Mid/Bottom x Left/Center/Right)
                muxc::StackPanel pad_wrap;
                pad_wrap.Spacing(6.0);

                muxc::TextBlock pad_lbl;
                pad_lbl.Text(dcfg.anchor == betteram::win::DesktopLyricsAnchor::Custom
                                 ? L"Screen Position (Custom drag: click a tile to snap):"
                                 : L"Screen Position:");
                pad_lbl.FontSize(12.0);
                pad_lbl.Foreground(brush(col_ink_sub));
                pad_wrap.Children().Append(pad_lbl);

                muxc::Border screen_frame;
                screen_frame.CornerRadius(mux::CornerRadius{10.0, 10.0, 10.0, 10.0});
                screen_frame.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                screen_frame.Background(brush(col_canvas));
                screen_frame.Padding(mux::Thickness{6.0, 6.0, 6.0, 6.0});

                muxc::Grid pos_grid;
                pos_grid.ColumnSpacing(5.0);
                pos_grid.RowSpacing(5.0);
                for (int i = 0; i < 3; ++i) {
                    muxc::ColumnDefinition cd;
                    cd.Width(mux::GridLength{108.0, mux::GridUnitType::Pixel});
                    pos_grid.ColumnDefinitions().Append(cd);
                    muxc::RowDefinition rd;
                    rd.Height(mux::GridLength{32.0, mux::GridUnitType::Pixel});
                    pos_grid.RowDefinitions().Append(rd);
                }

                struct PosTile {
                    int row;
                    int col;
                    betteram::win::DesktopLyricsAnchor anchor;
                    const wchar_t* label;
                };
                static constexpr PosTile kTiles[] = {
                    {0, 0, betteram::win::DesktopLyricsAnchor::TopLeft,      L"Top Left"},
                    {0, 1, betteram::win::DesktopLyricsAnchor::TopCenter,    L"Top"},
                    {0, 2, betteram::win::DesktopLyricsAnchor::TopRight,     L"Top Right"},
                    {1, 0, betteram::win::DesktopLyricsAnchor::MiddleLeft,   L"Left"},
                    {1, 1, betteram::win::DesktopLyricsAnchor::MiddleCenter, L"Center"},
                    {1, 2, betteram::win::DesktopLyricsAnchor::MiddleRight,  L"Right"},
                    {2, 0, betteram::win::DesktopLyricsAnchor::BottomLeft,   L"Bottom Left"},
                    {2, 1, betteram::win::DesktopLyricsAnchor::BottomCenter, L"Bottom"},
                    {2, 2, betteram::win::DesktopLyricsAnchor::BottomRight,  L"Bottom Right"},
                };

                for (const auto& t : kTiles) {
                    muxc::Button tb;
                    tb.Content(winrt::box_value(t.label));
                    tb.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                    tb.VerticalAlignment(mux::VerticalAlignment::Stretch);
                    tb.FontSize(11.5);
                    tb.Padding(mux::Thickness{4.0, 2.0, 4.0, 2.0});
                    style_option_chip(tb, dcfg.anchor == t.anchor);
                    tb.Click([this, anc = t.anchor](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.get_desktop_lyrics_config && s.set_desktop_lyrics_config) {
                            auto next = s.get_desktop_lyrics_config();
                            next.anchor = anc;
                            next.pos_x = -1;
                            next.pos_y = -1;
                            s.set_desktop_lyrics_config(next);
                        }
                        build_dj_lab_view();
                    });
                    muxc::Grid::SetRow(tb, t.row);
                    muxc::Grid::SetColumn(tb, t.col);
                    pos_grid.Children().Append(tb);
                }

                screen_frame.Child(pos_grid);
                pad_wrap.Children().Append(screen_frame);
                layout_row.Children().Append(pad_wrap);

                // Right: Font Size, Opacity & Bar Width rows neatly aligned
                muxc::StackPanel style_col;
                style_col.Spacing(8.0);
                style_col.VerticalAlignment(mux::VerticalAlignment::Bottom);

                // Font Size row
                muxc::StackPanel sz_row;
                sz_row.Orientation(muxc::Orientation::Horizontal);
                sz_row.Spacing(8.0);
                muxc::TextBlock sz_lbl;
                sz_lbl.Text(L"Font Size:");
                sz_lbl.Width(72.0);
                sz_lbl.FontSize(12.0);
                sz_lbl.Foreground(brush(col_ink_sub));
                sz_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
                sz_row.Children().Append(sz_lbl);
                for (const float pt : {18.0f, 24.0f, 30.0f}) {
                    muxc::Button b;
                    b.Content(winrt::box_value(to_hstr(std::to_string(static_cast<int>(pt)) + " pt")));
                    style_option_chip(b, std::abs(dcfg.font_size_pt - pt) < 1.5f);
                    b.Click([this, pt](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.get_desktop_lyrics_config && s.set_desktop_lyrics_config) {
                            auto next = s.get_desktop_lyrics_config();
                            next.font_size_pt = pt;
                            s.set_desktop_lyrics_config(next);
                        }
                        build_dj_lab_view();
                    });
                    sz_row.Children().Append(b);
                }
                style_col.Children().Append(sz_row);

                // Opacity row
                muxc::StackPanel op_row;
                op_row.Orientation(muxc::Orientation::Horizontal);
                op_row.Spacing(8.0);
                muxc::TextBlock op_lbl;
                op_lbl.Text(L"Opacity:");
                op_lbl.Width(72.0);
                op_lbl.FontSize(12.0);
                op_lbl.Foreground(brush(col_ink_sub));
                op_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
                op_row.Children().Append(op_lbl);
                for (const std::pair<float, const wchar_t*> op : {std::make_pair(0.75f, L"75%"), std::make_pair(0.90f, L"90%"), std::make_pair(1.0f, L"100%")}) {
                    muxc::Button b;
                    b.Content(winrt::box_value(op.second));
                    style_option_chip(b, std::abs(dcfg.opacity - op.first) < 0.06f);
                    b.Click([this, val = op.first](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.get_desktop_lyrics_config && s.set_desktop_lyrics_config) {
                            auto next = s.get_desktop_lyrics_config();
                            next.opacity = val;
                            s.set_desktop_lyrics_config(next);
                        }
                        build_dj_lab_view();
                    });
                    op_row.Children().Append(b);
                }
                style_col.Children().Append(op_row);

                // Width row (Auto 3-tier adaptive + Fixed Compact / Balanced / Wide)
                muxc::StackPanel w_row;
                w_row.Orientation(muxc::Orientation::Horizontal);
                w_row.Spacing(8.0);
                muxc::TextBlock w_lbl;
                w_lbl.Text(L"Bar Width:");
                w_lbl.Width(72.0);
                w_lbl.FontSize(12.0);
                w_lbl.Foreground(brush(col_ink_sub));
                w_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
                w_row.Children().Append(w_lbl);
                struct WidthOption {
                    betteram::win::DesktopLyricsWidthMode mode;
                    int width_px;
                    const wchar_t* label;
                };
                for (const WidthOption wo : {
                         WidthOption{betteram::win::DesktopLyricsWidthMode::Auto,     680, L"Auto"},
                         WidthOption{betteram::win::DesktopLyricsWidthMode::Compact,  520, L"Compact"},
                         WidthOption{betteram::win::DesktopLyricsWidthMode::Balanced, 680, L"Balanced"},
                         WidthOption{betteram::win::DesktopLyricsWidthMode::Wide,     960, L"Wide"}}) {
                    muxc::Button b;
                    b.Content(winrt::box_value(wo.label));
                    style_option_chip(b, dcfg.width_mode == wo.mode);
                    b.Click([this, mode = wo.mode, wval = wo.width_px](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.get_desktop_lyrics_config && s.set_desktop_lyrics_config) {
                            auto next = s.get_desktop_lyrics_config();
                            next.width_mode = mode;
                            if (mode != betteram::win::DesktopLyricsWidthMode::Auto) {
                                next.width = wval;
                            }
                            s.set_desktop_lyrics_config(next);
                        }
                        build_dj_lab_view();
                    });
                    w_row.Children().Append(b);
                }
                style_col.Children().Append(w_row);

                muxc::TextBlock w_hint;
                switch (dcfg.width_mode) {
                    case betteram::win::DesktopLyricsWidthMode::Auto:
                        w_hint.Text(L"Auto adapts smoothly between Compact, Balanced, and Wide to fit each line.");
                        break;
                    case betteram::win::DesktopLyricsWidthMode::Compact:
                        w_hint.Text(L"Fixed Compact (520 px). Best for corners or side placement.");
                        break;
                    case betteram::win::DesktopLyricsWidthMode::Balanced:
                        w_hint.Text(L"Fixed Balanced (680 px). Steady mid-width capsule.");
                        break;
                    case betteram::win::DesktopLyricsWidthMode::Wide:
                        w_hint.Text(L"Fixed Wide (960 px). Extra room for long verses.");
                        break;
                }
                w_hint.FontSize(11.0);
                w_hint.Foreground(brush(col_ink_sub));
                w_hint.Margin(mux::Thickness{80, -2, 0, 0});
                w_hint.TextWrapping(mux::TextWrapping::Wrap);
                style_col.Children().Append(w_hint);

                layout_row.Children().Append(style_col);
                body.Children().Append(layout_row);
            }

            card.Child(body);
            cards_host.Children().Append(card);
        }

        if (lyrics_visuals_only) {
            // Also show player visual/layout toggles right below Desktop Lyrics & Visualizer!
            std::vector<const ExchangeCatalogItem*> visual_items;
            for (const auto& item : catalog) {
                if (item.category == "feature" && item.group == "Layout, Lyrics & Motion") {
                    visual_items.push_back(&item);
                }
            }
            if (!visual_items.empty()) {
                append_grouped_settings_list(visual_items, [](const ExchangeCatalogItem&) -> std::string {
                    return "Player & Visual Controls";
                });
            }
            return;
        }

        // =====================================================================
        // Card 3: Per-Device Auto-EQ & AutoEq .txt Importer
        // =====================================================================
        {
            const auto active_dev = svc.get_active_audio_device ? svc.get_active_audio_device() : std::nullopt;
            const bool auto_eq_on = svc.get_auto_device_eq_enabled ? svc.get_auto_device_eq_enabled() : true;
            const auto saved_profiles = svc.list_device_profiles ? svc.list_device_profiles() : std::vector<betteram::win::DeviceAudioProfile>{};
            const std::string dev_name = active_dev ? active_dev->friendly_name : "No active output device detected";

            if (loaded_autoeq_profiles.empty()) {
                loaded_autoeq_profiles = betteram::core::load_user_eq_profiles_from_dir(
                    betteram::core::default_eq_presets_dir());
            }

            muxc::Border card = make_section_card(auto_eq_on);
            muxc::StackPanel body;
            body.Spacing(10.0);

            body.Children().Append(make_card_header(
                tr_ui("sec.device_auto_eq", "Per-Device Auto-EQ & AutoEq .txt Importer"),
                make_badge_pill("Output: " + dev_name, active_dev.has_value())));

            muxc::StackPanel dev_row;
            dev_row.Orientation(muxc::Orientation::Horizontal);
            dev_row.Spacing(8.0);

            muxc::Button btn_auto_sw;
            btn_auto_sw.Content(winrt::box_value(auto_eq_on ? L"Auto-Switch on Device Change: ON" : L"Auto-Switch on Device Change: OFF"));
            style_option_chip(btn_auto_sw, auto_eq_on);
            btn_auto_sw.Click([this, auto_eq_on](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.set_auto_device_eq_enabled) s.set_auto_device_eq_enabled(!auto_eq_on);
                build_dj_lab_view();
            });
            dev_row.Children().Append(btn_auto_sw);

            muxc::Button btn_save_dev;
            btn_save_dev.Content(winrt::box_value(L"Save Current EQ for Device"));
            style_action_button(btn_save_dev, true);
            btn_save_dev.Click([this, active_dev](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (!active_dev || !s.save_device_profile) {
                    dj_lab_note = "Could not detect active Windows audio output device.";
                    build_dj_lab_view();
                    return;
                }
                betteram::win::DeviceAudioProfile prof{};
                prof.endpoint_id = active_dev->endpoint_id;
                prof.friendly_name = active_dev->friendly_name;
                prof.eq_preset_id = use_custom_eq ? "custom-10band" : active_dsp_id;
                prof.band_gains_db = custom_gains_db;
                if (!use_custom_eq) {
                    if (const auto* shm = audio_shm.get()) {
                        prof.band_gains_db = shm->applied_eq_db;
                        prof.preamp_db = shm->active_preamp_db;
                    }
                }
                prof.crossfeed_enabled = (crossfeed_override == 2u);
                prof.night_volume_enabled = is_feature_enabled("late-night-whisper");
                prof.atmos_leveler_enabled = atmos_leveler_enabled;
                static_cast<void>(s.save_device_profile(prof));
                dj_lab_note = "Saved EQ profile (" + prof.eq_preset_id + ") for " + prof.friendly_name + ".";
                if (s.show_toast) s.show_toast("Device Profile Saved", prof.friendly_name + " -> " + prof.eq_preset_id);
                build_dj_lab_view();
            });
            dev_row.Children().Append(btn_save_dev);
            body.Children().Append(dev_row);

            if (!saved_profiles.empty()) {
                muxc::StackPanel prof_list;
                prof_list.Spacing(6.0);
                for (const auto& p : saved_profiles) {
                    muxc::Border row_box;
                    row_box.Background(brush(col_canvas));
                    row_box.BorderBrush(brush(col_hairline));
                    row_box.BorderThickness(mux::Thickness{0, 0, 0, 0});
                    row_box.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
                    row_box.Padding(mux::Thickness{12, 7, 12, 7});

                    muxc::Grid pg;
                    muxc::ColumnDefinition pc0, pc1;
                    pc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                    pc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                    pg.ColumnDefinitions().Append(pc0);
                    pg.ColumnDefinitions().Append(pc1);

                    muxc::TextBlock pt;
                    pt.Text(to_hstr(p.friendly_name + "   ->   " + p.eq_preset_id));
                    pt.FontSize(12.5);
                    pt.Foreground(brush(col_ink));
                    pt.VerticalAlignment(mux::VerticalAlignment::Center);
                    muxc::Grid::SetColumn(pt, 0);
                    pg.Children().Append(pt);

                    muxc::StackPanel pbtns;
                    pbtns.Orientation(muxc::Orientation::Horizontal);
                    pbtns.Spacing(6.0);

                    muxc::Button b_app;
                    b_app.Content(winrt::box_value(to_hstr(tr_ui("btn.apply", "Apply"))));
                    style_action_button(b_app, false);
                    b_app.Padding(mux::Thickness{10, 3, 10, 3});
                    b_app.Click([this, prof = p](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.apply_device_profile) s.apply_device_profile(prof);
                        load_persisted_state();
                        dj_lab_note = "Applied saved device profile for " + prof.friendly_name + ".";
                        build_dj_lab_view();
                    });
                    pbtns.Children().Append(b_app);

                    muxc::Button b_del;
                    b_del.Content(winrt::box_value(L"Delete"));
                    style_action_button(b_del, false);
                    b_del.Padding(mux::Thickness{10, 3, 10, 3});
                    b_del.Click([this, eid = p.endpoint_id, fname = p.friendly_name](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.delete_device_profile) static_cast<void>(s.delete_device_profile(eid));
                        dj_lab_note = "Removed saved device profile for " + fname + ".";
                        build_dj_lab_view();
                    });
                    pbtns.Children().Append(b_del);

                    muxc::Grid::SetColumn(pbtns, 1);
                    pg.Children().Append(pbtns);
                    row_box.Child(pg);
                    prof_list.Children().Append(row_box);
                }
                body.Children().Append(prof_list);
            }

            // AutoEq / EqualizerAPO .txt Importer row
            muxc::TextBlock aeq_hdr;
            aeq_hdr.Text(to_hstr(
                "AutoEq / EqualizerAPO .txt Importer (" + std::to_string(loaded_autoeq_profiles.size()) + " loaded from %USERPROFILE%\\.betteram\\eq_presets\\)"));
            aeq_hdr.FontSize(12.5);
            aeq_hdr.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            aeq_hdr.Foreground(brush(col_ink));
            aeq_hdr.Margin(mux::Thickness{0, 6, 0, 0});
            body.Children().Append(aeq_hdr);

            muxc::StackPanel aeq_btns;
            aeq_btns.Orientation(muxc::Orientation::Horizontal);
            aeq_btns.Spacing(8.0);

            muxc::Button btn_starter_aeq;
            btn_starter_aeq.Content(winrt::box_value(L"Create Starter AutoEq"));
            style_action_button(btn_starter_aeq, false);
            btn_starter_aeq.Click([this](auto const&, auto const&) {
                const auto dir = betteram::core::default_eq_presets_dir();
                std::filesystem::path created;
                if (betteram::core::write_starter_autoeq_template(dir, &created)) {
                    loaded_autoeq_profiles = betteram::core::load_user_eq_profiles_from_dir(dir);
                    dj_lab_note = "Created starter AutoEq template: " + created.filename().string();
                } else {
                    dj_lab_note = "Could not create starter AutoEq template.";
                }
                build_dj_lab_view();
            });
            aeq_btns.Children().Append(btn_starter_aeq);

            muxc::Button btn_open_eq;
            btn_open_eq.Content(winrt::box_value(L"Open EQ Folder"));
            style_action_button(btn_open_eq, false);
            btn_open_eq.Click([this](auto const&, auto const&) {
                const auto dir = betteram::core::default_eq_presets_dir();
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                dj_lab_note = "Opened %USERPROFILE%\\.betteram\\eq_presets\\. Drop any AutoEq or squig.link .txt file there.";
                build_dj_lab_view();
            });
            aeq_btns.Children().Append(btn_open_eq);

            muxc::Button btn_reload_aeq;
            btn_reload_aeq.Content(winrt::box_value(L"Reload & Apply AutoEq"));
            style_action_button(btn_reload_aeq, true);
            btn_reload_aeq.Click([this](auto const&, auto const&) {
                const auto dir = betteram::core::default_eq_presets_dir();
                loaded_autoeq_profiles = betteram::core::load_user_eq_profiles_from_dir(dir);
                if (!loaded_autoeq_profiles.empty()) {
                    const auto& first = loaded_autoeq_profiles.front();
                    custom_gains_db = first.band_gains_db;
                    use_custom_eq = true;
                    dsp_master_on = true;
                    active_dsp_id = "custom-10band";
                    if (cb.on_apply_dsp) cb.on_apply_dsp("custom-10band");
                    if (cb.on_save_setting) cb.on_save_setting("dsp.custom_eq", serialize_custom_gains());
                    push_audio_controls_to_shm();
                    dj_lab_note = "Loaded " + std::to_string(loaded_autoeq_profiles.size()) +
                                  " AutoEq file(s) and applied '" + first.name + "' (" + first.format_label + ").";
                } else {
                    dj_lab_note = "No .txt AutoEq profiles found in %USERPROFILE%\\.betteram\\eq_presets\\. Click 'Create Starter AutoEq' to get started.";
                }
                build_dj_lab_view();
            });
            aeq_btns.Children().Append(btn_reload_aeq);
            body.Children().Append(aeq_btns);

            if (!loaded_autoeq_profiles.empty()) {
                muxc::ScrollViewer aeq_scroll;
                aeq_scroll.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Auto);
                aeq_scroll.VerticalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
                muxc::StackPanel aeq_row;
                aeq_row.Orientation(muxc::Orientation::Horizontal);
                aeq_row.Spacing(6.0);
                for (const auto& prof : loaded_autoeq_profiles) {
                    muxc::Button pb;
                    pb.Content(winrt::box_value(to_hstr(prof.name + " (" + prof.format_label + ")")));
                    style_action_button(pb, false);
                    pb.Click([this, prof](auto const&, auto const&) {
                        custom_gains_db = prof.band_gains_db;
                        use_custom_eq = true;
                        dsp_master_on = true;
                        active_dsp_id = "custom-10band";
                        if (cb.on_apply_dsp) cb.on_apply_dsp("custom-10band");
                        if (cb.on_save_setting) cb.on_save_setting("dsp.custom_eq", serialize_custom_gains());
                        push_audio_controls_to_shm();
                        dj_lab_note = "Applied imported AutoEq profile '" + prof.name + "' onto 10-band live EQ.";
                        const auto s = copy_runtime_services();
                        if (s.show_toast) s.show_toast("AutoEq Applied", prof.name);
                        build_dj_lab_view();
                    });
                    aeq_row.Children().Append(pb);
                }
                aeq_scroll.Content(aeq_row);
                body.Children().Append(aeq_scroll);
            }

            card.Child(body);
            cards_host.Children().Append(card);
        }

        // =====================================================================
        // Card 4: 24-bit DJ Mix Tape Recorder
        // =====================================================================
        {
            const auto* shm = audio_shm.get();
            const bool is_rec = shm && (shm->mixtape_is_recording.load(std::memory_order_acquire) != 0u);
            const bool req_rec = shm && (shm->mixtape_record_requested.load(std::memory_order_acquire) != 0u);

            muxc::Border card = make_section_card(is_rec || req_rec);
            muxc::StackPanel body;
            body.Spacing(10.0);

            body.Children().Append(make_card_header(
                tr_ui("sec.mixtape_recorder", "24-bit DJ Mix Tape Recorder"),
                make_badge_pill(is_rec ? tr_ui("status.recording", "Recording") : tr_ui("status.ready", "Ready"), is_rec, &dj_rec_badge_txt)));

            muxc::TextBlock desc;
            desc.Text(L"Record your live Apple Music playback, AutoMix blends, and sound effects straight to 24-bit WAV audio files.");
            desc.FontSize(12.5);
            desc.TextWrapping(mux::TextWrapping::Wrap);
            desc.Foreground(brush(col_ink_sub));
            body.Children().Append(desc);

            dj_rec_readout_txt = muxc::TextBlock();
            dj_rec_readout_txt.Text(L"Elapsed: 00:00   |   Size: 0 B   |   Live Peak: -inf dB");
            dj_rec_readout_txt.FontSize(12.5);
            dj_rec_readout_txt.Foreground(brush(col_ink));
            body.Children().Append(dj_rec_readout_txt);

            muxc::StackPanel rec_row;
            rec_row.Orientation(muxc::Orientation::Horizontal);
            rec_row.Spacing(8.0);

            dj_rec_toggle_btn = muxc::Button();
            dj_rec_toggle_btn.Content(winrt::box_value(to_hstr(
                (is_rec || req_rec) ? tr_ui("btn.stop_rec", "Stop Recording") : "Start Recording (24-bit WAV)")));
            style_action_button(dj_rec_toggle_btn, is_rec || req_rec);
            dj_rec_toggle_btn.Click([this](auto const&, auto const&) {
                if (auto* s = audio_shm.get()) {
                    const bool cur = (s->mixtape_record_requested.load(std::memory_order_acquire) != 0u) ||
                                     (s->mixtape_is_recording.load(std::memory_order_acquire) != 0u);
                    const bool next = !cur;
                    s->mixtape_record_requested.store(next ? 1u : 0u, std::memory_order_release);
                    const auto rsvc = copy_runtime_services();
                    if (rsvc.show_toast) {
                        rsvc.show_toast("24-bit Mix Tape Recorder", next ? "Recording started..." : "Recording stopped & WAV finalized.");
                    }
                    dj_lab_note = next
                        ? "Started 24-bit WAV recording in %USERPROFILE%\\.betteram\\recordings\\."
                        : "Stopped recording. 24-bit WAV header finalized.";
                }
                update_dj_lab_live_readouts_in_place();
            });
            rec_row.Children().Append(dj_rec_toggle_btn);

            muxc::Button btn_open_rec;
            btn_open_rec.Content(winrt::box_value(L"Open Recordings Folder"));
            style_action_button(btn_open_rec, false);
            btn_open_rec.Click([](auto const&, auto const&) {
                const auto dir = betteram::core::MixtapeRecorder::default_recordings_dir();
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            });
            rec_row.Children().Append(btn_open_rec);
            body.Children().Append(rec_row);

            card.Child(body);
            cards_host.Children().Append(card);
        }

        // =====================================================================
        // Card 5: Global Hotkeys & System Tray
        // =====================================================================
        {
            const auto hstat = svc.get_hotkeys_tray_status ? svc.get_hotkeys_tray_status() : betteram::win::HotkeyTrayStatus{};
            const std::string hpill = std::to_string(hstat.registered_hotkey_count) + " Hotkeys Active" +
                                      (hstat.conflict_count > 0u ? (" · " + std::to_string(hstat.conflict_count) + " Conflicts") : "");

            muxc::Border card = make_section_card(hstat.hotkeys_enabled || hstat.tray_enabled);
            muxc::StackPanel body;
            body.Spacing(10.0);

            body.Children().Append(make_card_header(
                tr_ui("sec.hotkeys_tray", "Global Hotkeys & System Tray"),
                make_badge_pill(hpill, hstat.registered_hotkey_count > 0u)));

            muxc::StackPanel ht_row;
            ht_row.Orientation(muxc::Orientation::Horizontal);
            ht_row.Spacing(8.0);

            muxc::Button btn_hk;
            btn_hk.Content(winrt::box_value(hstat.hotkeys_enabled ? L"Global Hotkeys: ON" : L"Global Hotkeys: OFF"));
            style_action_button(btn_hk, hstat.hotkeys_enabled);
            btn_hk.Click([this, cur = hstat.hotkeys_enabled](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.set_hotkeys_enabled) s.set_hotkeys_enabled(!cur);
                build_dj_lab_view();
            });
            ht_row.Children().Append(btn_hk);

            muxc::Button btn_tray;
            btn_tray.Content(winrt::box_value(hstat.tray_enabled ? L"System Tray Icon: ON" : L"System Tray Icon: OFF"));
            style_action_button(btn_tray, hstat.tray_enabled);
            btn_tray.Click([this, cur = hstat.tray_enabled](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.set_tray_enabled) s.set_tray_enabled(!cur);
                build_dj_lab_view();
            });
            ht_row.Children().Append(btn_tray);
            body.Children().Append(ht_row);

            // Crisp shortcut reference grid (3 columns)
            const std::array<std::pair<const char*, const char*>, 9> shortcuts = {{
                {"Ctrl+Alt+M", "Mix Now"},
                {"Ctrl+Alt+A", "Toggle AutoMix"},
                {"Ctrl+Alt+S", "Toggle Sing (Karaoke)"},
                {"Ctrl+Alt+L", "Desktop Lyrics"},
                {"Ctrl+Alt+V", "Cinema Visualizer"},
                {"Ctrl+Alt+B", "Cycle Playbar"},
                {"Ctrl+Alt+Up / Down", "Volume Up / Down"},
                {"Ctrl+Alt+Space / ← / →", "Play, Prev, Next"},
                {"Ctrl+Alt+E", "Open Exchange"},
            }};

            muxc::Grid sc_grid;
            sc_grid.ColumnSpacing(10.0);
            sc_grid.RowSpacing(6.0);
            for (int c = 0; c < 3; ++c) {
                muxc::ColumnDefinition cd;
                cd.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                sc_grid.ColumnDefinitions().Append(cd);
            }
            for (int r = 0; r < 3; ++r) {
                muxc::RowDefinition rd;
                rd.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
                sc_grid.RowDefinitions().Append(rd);
            }
            for (std::size_t idx = 0; idx < shortcuts.size(); ++idx) {
                muxc::Border cell;
                cell.Background(brush(col_canvas));
                cell.BorderBrush(brush(col_hairline));
                cell.BorderThickness(mux::Thickness{0, 0, 0, 0});
                cell.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
                cell.Padding(mux::Thickness{10, 6, 10, 6});

                muxc::StackPanel cp;
                cp.Spacing(1.0);
                muxc::TextBlock ktxt;
                ktxt.Text(to_hstr(shortcuts[idx].first));
                ktxt.FontSize(11.5);
                ktxt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                ktxt.Foreground(brush(col_accent));
                cp.Children().Append(ktxt);

                muxc::TextBlock vtxt;
                vtxt.Text(to_hstr(shortcuts[idx].second));
                vtxt.FontSize(11.5);
                vtxt.Foreground(brush(col_ink_sub));
                cp.Children().Append(vtxt);

                cell.Child(cp);
                muxc::Grid::SetRow(cell, static_cast<int>(idx / 3u));
                muxc::Grid::SetColumn(cell, static_cast<int>(idx % 3u));
                sc_grid.Children().Append(cell);
            }
            body.Children().Append(sc_grid);

            card.Child(body);
            cards_host.Children().Append(card);
        }

        // =====================================================================
        // Card 6: Camelot Harmonic DJ Set Builder & Harmonic Matcher
        // =====================================================================
        {
            const auto analyzed_pool = svc.list_analyzed_tracks ? svc.list_analyzed_tracks() : std::vector<betteram::core::AnalyzedTrackEntry>{};

            muxc::Border card = make_section_card(!dj_built_set.ordered_tracks.empty());
            muxc::StackPanel body;
            body.Spacing(10.0);

            body.Children().Append(make_card_header(
                tr_ui("sec.dj_set_builder", "Camelot Harmonic DJ Set Builder & Harmonic Matcher"),
                make_badge_pill(std::to_string(analyzed_pool.size()) + " Analyzed Tracks", !analyzed_pool.empty())));

            muxc::TextBlock desc;
            desc.Text(L"Orders your analyzed tracks using the Camelot wheel, half/double-time tempo matching, and energy flow curves. Play tracks in Apple Music to automatically grow your analyzed BPM/Key library.");
            desc.FontSize(12.5);
            desc.TextWrapping(mux::TextWrapping::Wrap);
            desc.Foreground(brush(col_ink_sub));
            body.Children().Append(desc);

            // Curve selector + Build + Export row
            muxc::StackPanel ctrl_row;
            ctrl_row.Orientation(muxc::Orientation::Horizontal);
            ctrl_row.Spacing(8.0);

            const std::array<std::pair<betteram::core::DjSetCurve, std::string>, 3> curves = {{
                {betteram::core::DjSetCurve::WarmUpBuild, tr_ui("dj.curve.warmup", "Warm-Up Build")},
                {betteram::core::DjSetCurve::PeakTimeClub, tr_ui("dj.curve.peak", "Peak-Time Club")},
                {betteram::core::DjSetCurve::ChillWindDown, tr_ui("dj.curve.chill", "Chill Wind-Down")},
            }};
            for (const auto& [cv, clbl] : curves) {
                muxc::Button b;
                b.Content(winrt::box_value(to_hstr(clbl)));
                style_action_button(b, dj_set_curve == cv);
                b.Click([this, cv](auto const&, auto const&) {
                    dj_set_curve = cv;
                    build_dj_lab_view();
                });
                ctrl_row.Children().Append(b);
            }

            muxc::Button btn_build;
            btn_build.Content(winrt::box_value(to_hstr(tr_ui("btn.build_set", "Build Harmonic Set"))));
            style_action_button(btn_build, true);
            btn_build.Click([this, cur_track_key](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                const auto pool = s.list_analyzed_tracks ? s.list_analyzed_tracks() : std::vector<betteram::core::AnalyzedTrackEntry>{};
                if (pool.empty()) {
                    dj_lab_note = tr_ui("status.no_tracks", "No analyzed tracks yet. Play a few songs in Apple Music so BetterAM can detect BPM and Camelot key.");
                } else {
                    dj_built_set = betteram::core::build_optimal_dj_set(pool, dj_set_curve, cur_track_key);
                    dj_lab_note = "Built harmonic set of " + std::to_string(dj_built_set.ordered_tracks.size()) + " track(s).";
                }
                build_dj_lab_view();
            });
            ctrl_row.Children().Append(btn_build);
            body.Children().Append(ctrl_row);

            // Export buttons row
            muxc::StackPanel exp_row;
            exp_row.Orientation(muxc::Orientation::Horizontal);
            exp_row.Spacing(8.0);

            auto do_export = [this, analyzed_pool](const std::string& ext) {
                const auto& tracks = !dj_built_set.ordered_tracks.empty() ? dj_built_set.ordered_tracks : analyzed_pool;
                if (tracks.empty()) {
                    dj_lab_note = "Nothing to export yet. Play tracks or click 'Build Harmonic Set' first.";
                    build_dj_lab_view();
                    return;
                }
                const auto exports_dir = cb.data_root.empty()
                    ? (betteram::core::MixtapeRecorder::default_recordings_dir().parent_path() / "exports")
                    : (cb.data_root / "exports");
                const auto out_path = exports_dir / ("betteram_harmonic_set." + ext);
                std::string content;
                if (ext == "m3u8") content = betteram::core::export_dj_set_m3u8(tracks, "BetterAM Harmonic Set");
                else if (ext == "csv") content = betteram::core::export_dj_set_csv(tracks);
                else content = betteram::core::export_dj_set_json(tracks, "BetterAM Harmonic Set");
                std::string err;
                if (betteram::core::write_export_file(out_path, content, &err)) {
                    dj_lab_note = "Exported " + std::to_string(tracks.size()) + " tracks to " + out_path.string();
                    const auto s = copy_runtime_services();
                    if (s.show_toast) s.show_toast("DJ Set Exported", out_path.filename().string());
                } else {
                    dj_lab_note = "Export failed: " + err;
                }
                build_dj_lab_view();
            };

            for (const std::pair<const char*, const wchar_t*> ef : {
                     std::make_pair("m3u8", L"Export .m3u8"),
                     std::make_pair("csv", L"Export .csv"),
                     std::make_pair("json", L"Export .json")}) {
                muxc::Button b;
                b.Content(winrt::box_value(ef.second));
                style_action_button(b, false);
                b.Click([do_export, ext = std::string(ef.first)](auto const&, auto const&) { do_export(ext); });
                exp_row.Children().Append(b);
            }

            muxc::Button btn_open_exp;
            btn_open_exp.Content(winrt::box_value(L"Open Exports Folder"));
            style_action_button(btn_open_exp, false);
            btn_open_exp.Click([this](auto const&, auto const&) {
                const auto exports_dir = cb.data_root.empty()
                    ? (betteram::core::MixtapeRecorder::default_recordings_dir().parent_path() / "exports")
                    : (cb.data_root / "exports");
                std::error_code ec;
                std::filesystem::create_directories(exports_dir, ec);
                ShellExecuteW(nullptr, L"open", exports_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            });
            exp_row.Children().Append(btn_open_exp);
            body.Children().Append(exp_row);

            if (!dj_built_set.ordered_tracks.empty()) {
                std::ostringstream sum;
                sum << tr_ui("dj.avg_compat", "Avg Compatibility") << ": "
                    << static_cast<int>(std::lround(dj_built_set.avg_compatibility_score * 100.0)) << "%"
                    << "   |   " << tr_ui("dj.avg_bpm_jump", "Avg BPM Jump") << ": "
                    << std::fixed << std::setprecision(1) << dj_built_set.avg_bpm_jump << " BPM";
                muxc::TextBlock sum_txt;
                sum_txt.Text(to_hstr(sum.str()));
                sum_txt.FontSize(12.5);
                sum_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                sum_txt.Foreground(brush(col_accent));
                body.Children().Append(sum_txt);

                muxc::StackPanel set_list;
                set_list.Spacing(4.0);
                const std::size_t show_n = std::min<std::size_t>(dj_built_set.ordered_tracks.size(), 10u);
                for (std::size_t i = 0; i < show_n; ++i) {
                    const auto& t = dj_built_set.ordered_tracks[i];
                    std::ostringstream line;
                    line << (i + 1u) << ". " << t.title;
                    if (!t.artist.empty()) line << " · " << t.artist;
                    line << "   (" << static_cast<int>(std::lround(t.bpm)) << " BPM";
                    if (!t.camelot_key.empty()) line << " · " << t.camelot_key;
                    line << ")";
                    if (i > 0u && (i - 1u) < dj_built_set.pair_scores.size()) {
                        line << "   [" << static_cast<int>(std::lround(dj_built_set.pair_scores[i - 1u] * 100.0)) << "% mix]";
                    }
                    muxc::TextBlock lt;
                    lt.Text(to_hstr(line.str()));
                    lt.FontSize(12.0);
                    lt.Foreground(brush(col_ink));
                    set_list.Children().Append(lt);
                }
                body.Children().Append(set_list);
            }

            // "Mixes Well Right Now" harmonic matches for the current song
            if (!cur_track.title.empty() && analyzed_pool.size() >= 2u) {
                betteram::core::AnalyzedTrackEntry cur_entry{};
                cur_entry.track_id = cur_track_key;
                cur_entry.title = cur_track.title;
                cur_entry.artist = cur_track.artist;
                cur_entry.bpm = static_cast<double>(cur_track.bpm);
                const auto parsed_cam = betteram::core::parse_camelot_key(cur_track.key_label);
                cur_entry.camelot_key = parsed_cam.valid() ? parsed_cam.to_string() : cur_track.key_label;

                const auto matches = betteram::core::find_best_next_tracks(cur_entry, analyzed_pool, 5u);
                if (!matches.empty()) {
                    muxc::TextBlock mh;
                    mh.Text(to_hstr("Mixes Well Right Now (" + tr_ui("dj.best_next", "Best Next Tracks") + "):"));
                    mh.FontSize(12.5);
                    mh.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                    mh.Foreground(brush(col_ink));
                    mh.Margin(mux::Thickness{0, 6, 0, 0});
                    body.Children().Append(mh);

                    muxc::StackPanel mlist;
                    mlist.Spacing(4.0);
                    for (const auto& [mt, score] : matches) {
                        std::ostringstream ml;
                        ml << static_cast<int>(std::lround(score * 100.0)) << "%  ·  " << mt.title;
                        if (!mt.artist.empty()) ml << " · " << mt.artist;
                        ml << "  (" << static_cast<int>(std::lround(mt.bpm)) << " BPM";
                        if (!mt.camelot_key.empty()) ml << " · " << mt.camelot_key;
                        ml << ")";
                        muxc::TextBlock mtxt;
                        mtxt.Text(to_hstr(ml.str()));
                        mtxt.FontSize(12.0);
                        mtxt.Foreground(brush(col_ink_sub));
                        mlist.Children().Append(mtxt);
                    }
                    body.Children().Append(mlist);
                }
            }

            card.Child(body);
            cards_host.Children().Append(card);
        }

        // =====================================================================
        // Card 7: Per-Track Cue Markers & A-B Loop
        // =====================================================================
        {
            if (cur_track_key != draft_loop_track_key) {
                draft_loop_track_key = cur_track_key;
                draft_loop_a_sec = -1.0;
                draft_loop_b_sec = -1.0;
            }
            const auto rec = (!cur_track_key.empty() && svc.get_track_memory)
                ? svc.get_track_memory(cur_track_key)
                : std::nullopt;
            if (rec && draft_loop_a_sec < 0.0 && rec->ab_loop.b_sec > rec->ab_loop.a_sec) {
                draft_loop_a_sec = rec->ab_loop.a_sec;
                draft_loop_b_sec = rec->ab_loop.b_sec;
            }
            const auto* shm = audio_shm.get();
            const bool loop_live_on = shm && (shm->ab_loop_active.load(std::memory_order_acquire) != 0u);

            muxc::Border card = make_section_card(loop_live_on);
            muxc::StackPanel body;
            body.Spacing(10.0);

            body.Children().Append(make_card_header(
                tr_ui("sec.cue_ab_loops", "Per-Track Cue Markers & A-B Loop"),
                make_badge_pill(loop_live_on ? "A-B LOOP ACTIVE" : "Ready", loop_live_on)));

            dj_cue_track_txt = muxc::TextBlock();
            if (!cur_track.title.empty()) {
                std::string tline = cur_track.title + (cur_track.artist.empty() ? "" : (" · " + cur_track.artist)) +
                                    "   ·   " + format_time_mm_ss(cur_track.position_sec) + " / " + format_time_mm_ss(cur_track.duration_sec);
                dj_cue_track_txt.Text(to_hstr(tline));
            } else {
                dj_cue_track_txt.Text(L"Play a song in Apple Music to drop cue markers or set an A-B practice/DJ loop.");
            }
            dj_cue_track_txt.FontSize(12.5);
            dj_cue_track_txt.Foreground(brush(col_ink));
            body.Children().Append(dj_cue_track_txt);

            dj_loop_range_txt = muxc::TextBlock();
            {
                std::string lrange = "A-B Loop: ";
                lrange += (draft_loop_a_sec >= 0.0) ? format_time_mm_ss(draft_loop_a_sec) : "--:--";
                lrange += "  ->  ";
                lrange += (draft_loop_b_sec >= 0.0) ? format_time_mm_ss(draft_loop_b_sec) : "--:--";
                if (loop_live_on) lrange += "   (Looping)";
                dj_loop_range_txt.Text(to_hstr(lrange));
            }
            dj_loop_range_txt.FontSize(12.0);
            dj_loop_range_txt.Foreground(brush(loop_live_on ? col_accent : col_ink_sub));
            body.Children().Append(dj_loop_range_txt);

            muxc::StackPanel ab_row;
            ab_row.Orientation(muxc::Orientation::Horizontal);
            ab_row.Spacing(8.0);

            muxc::Button btn_set_a;
            btn_set_a.Content(winrt::box_value(L"Set A"));
            style_action_button(btn_set_a, draft_loop_a_sec >= 0.0);
            btn_set_a.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.get_live_track_brief) {
                    const auto t = s.get_live_track_brief();
                    if (!t.title.empty()) {
                        draft_loop_track_key = betteram::core::TrackMemoryStore::make_track_key(t.title, t.artist);
                        draft_loop_a_sec = t.position_sec;
                        if (draft_loop_b_sec <= draft_loop_a_sec + 0.5) draft_loop_b_sec = -1.0;
                    }
                }
                build_dj_lab_view();
            });
            ab_row.Children().Append(btn_set_a);

            muxc::Button btn_set_b;
            btn_set_b.Content(winrt::box_value(L"Set B"));
            style_action_button(btn_set_b, draft_loop_b_sec > draft_loop_a_sec && draft_loop_a_sec >= 0.0);
            btn_set_b.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.get_live_track_brief) {
                    const auto t = s.get_live_track_brief();
                    if (!t.title.empty()) {
                        draft_loop_track_key = betteram::core::TrackMemoryStore::make_track_key(t.title, t.artist);
                        if (draft_loop_a_sec < 0.0) draft_loop_a_sec = std::max(0.0, t.position_sec - 8.0);
                        if (t.position_sec > draft_loop_a_sec + 0.5) {
                            draft_loop_b_sec = t.position_sec;
                        } else {
                            dj_lab_note = "Point B must be after Point A.";
                        }
                    }
                }
                build_dj_lab_view();
            });
            ab_row.Children().Append(btn_set_b);

            muxc::Button btn_ab_toggle;
            btn_ab_toggle.Content(winrt::box_value(loop_live_on ? L"Stop A-B Loop" : L"Toggle A-B Loop"));
            style_action_button(btn_ab_toggle, loop_live_on);
            btn_ab_toggle.Click([this, loop_live_on](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                const auto t = s.get_live_track_brief ? s.get_live_track_brief() : LiveTrackBrief{};
                const std::string tkey = !t.title.empty()
                    ? betteram::core::TrackMemoryStore::make_track_key(t.title, t.artist)
                    : std::string{};
                if (loop_live_on) {
                    if (s.set_live_ab_loop) s.set_live_ab_loop(false, 0.0, 0.0);
                    if (!tkey.empty() && s.set_track_ab_loop) {
                        betteram::core::SavedAbLoop lp{
                            std::max(0.0, draft_loop_a_sec), std::max(0.0, draft_loop_b_sec), false, "Saved Loop"};
                        static_cast<void>(s.set_track_ab_loop(tkey, t.title, t.artist, lp));
                    }
                } else {
                    if (draft_loop_a_sec >= 0.0 && draft_loop_b_sec > draft_loop_a_sec + 0.5) {
                        if (s.set_live_ab_loop) s.set_live_ab_loop(true, draft_loop_a_sec, draft_loop_b_sec);
                        if (!tkey.empty() && s.set_track_ab_loop) {
                            betteram::core::SavedAbLoop lp{draft_loop_a_sec, draft_loop_b_sec, true, "Saved Loop"};
                            static_cast<void>(s.set_track_ab_loop(tkey, t.title, t.artist, lp));
                        }
                        if (s.show_toast) {
                            s.show_toast("A-B Loop Active", format_time_mm_ss(draft_loop_a_sec) + " -> " + format_time_mm_ss(draft_loop_b_sec));
                        }
                    } else {
                        dj_lab_note = "Set Point A and Point B (with B > A) before starting the A-B loop.";
                    }
                }
                build_dj_lab_view();
            });
            ab_row.Children().Append(btn_ab_toggle);

            muxc::Button btn_clear_loop;
            btn_clear_loop.Content(winrt::box_value(to_hstr(tr_ui("btn.clear", "Clear Loop"))));
            style_action_button(btn_clear_loop, false);
            btn_clear_loop.Click([this](auto const&, auto const&) {
                draft_loop_a_sec = -1.0;
                draft_loop_b_sec = -1.0;
                const auto s = copy_runtime_services();
                if (s.set_live_ab_loop) s.set_live_ab_loop(false, 0.0, 0.0);
                if (s.get_live_track_brief && s.set_track_ab_loop) {
                    const auto t = s.get_live_track_brief();
                    if (!t.title.empty()) {
                        const std::string tkey = betteram::core::TrackMemoryStore::make_track_key(t.title, t.artist);
                        static_cast<void>(s.set_track_ab_loop(tkey, t.title, t.artist, betteram::core::SavedAbLoop{}));
                    }
                }
                build_dj_lab_view();
            });
            ab_row.Children().Append(btn_clear_loop);

            muxc::Button btn_drop_cue;
            btn_drop_cue.Content(winrt::box_value(L"Drop Cue Here"));
            style_action_button(btn_drop_cue, true);
            btn_drop_cue.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.get_live_track_brief && s.add_track_cue) {
                    const auto t = s.get_live_track_brief();
                    if (t.title.empty()) {
                        dj_lab_note = "Play a song first to drop a cue marker.";
                    } else {
                        const std::string tkey = betteram::core::TrackMemoryStore::make_track_key(t.title, t.artist);
                        std::size_t next_idx = 1u;
                        if (s.get_track_memory) {
                            if (const auto existing = s.get_track_memory(tkey)) {
                                next_idx = existing->cues.size() + 1u;
                            }
                        }
                        const std::string lbl = "Cue " + std::to_string(next_idx) + " (" + format_time_mm_ss(t.position_sec) + ")";
                        static_cast<void>(s.add_track_cue(tkey, t.title, t.artist, lbl, t.position_sec));
                        if (s.show_toast) s.show_toast("Cue Dropped", lbl);
                    }
                }
                build_dj_lab_view();
            });
            ab_row.Children().Append(btn_drop_cue);
            body.Children().Append(ab_row);

            if (rec && !rec->cues.empty()) {
                muxc::ScrollViewer cue_scroll;
                cue_scroll.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Auto);
                cue_scroll.VerticalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
                muxc::StackPanel cue_row;
                cue_row.Orientation(muxc::Orientation::Horizontal);
                cue_row.Spacing(8.0);
                for (std::size_t ci = 0; ci < rec->cues.size(); ++ci) {
                    const auto& cue = rec->cues[ci];
                    muxc::StackPanel pill_pair;
                    pill_pair.Orientation(muxc::Orientation::Horizontal);
                    pill_pair.Spacing(2.0);

                    muxc::Button b_jump;
                    b_jump.Content(winrt::box_value(to_hstr(cue.label)));
                    style_action_button(b_jump, true);
                    b_jump.Click([sec = cue.time_sec](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.seek_to_seconds) s.seek_to_seconds(sec);
                    });
                    pill_pair.Children().Append(b_jump);

                    muxc::Button b_rm;
                    b_rm.Content(winrt::box_value(L"x"));
                    style_action_button(b_rm, false);
                    b_rm.Padding(mux::Thickness{7, 5, 7, 5});
                    b_rm.Click([this, tkey = cur_track_key, ci](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.remove_track_cue) static_cast<void>(s.remove_track_cue(tkey, ci));
                        build_dj_lab_view();
                    });
                    pill_pair.Children().Append(b_rm);

                    cue_row.Children().Append(pill_pair);
                }
                cue_scroll.Content(cue_row);
                body.Children().Append(cue_scroll);
            }

            card.Child(body);
            cards_host.Children().Append(card);
        }

        update_dj_lab_live_readouts_in_place();
    }

    muxm::SolidColorBrush brush(betteram::core::Rgba8 c) const {
        return muxm::SolidColorBrush(to_color(c));
    }

    double active_card_radius() const noexcept {
        if (const auto* meta = betteram::core::find_flagship_theme_meta(active_theme_id)) {
            return meta->card_radius;
        }
        return 10.0;
    }

    muxm::SolidColorBrush surface_fill() const {
        if (active_theme_id == "liquid-glass") {
            const bool is_light = (active_scheme == betteram::core::ColorScheme::Light);
            return muxm::SolidColorBrush(is_light
                ? wui::Color{142, 255, 255, 255}
                : wui::Color{22, 255, 255, 255});
        }
        return brush(col_surface);
    }

    static double relative_luminance(betteram::core::Rgba8 c) noexcept {
        const auto lin = [](std::uint8_t ch) -> double {
            const double v = static_cast<double>(ch) / 255.0;
            return (v <= 0.03928) ? (v / 12.92) : std::pow((v + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b);
    }

    static betteram::core::Rgba8 contrast_ink_on(betteram::core::Rgba8 bg) noexcept {
        // WCAG 2.x contrast ratio check: pick pure white or deep ink so primary buttons always exceed 4.5:1.
        const double l_bg = relative_luminance(bg);
        const double cr_white = (1.0 + 0.05) / (l_bg + 0.05);
        constexpr betteram::core::Rgba8 kDarkInk{14, 16, 20, 255};
        const double l_dark = relative_luminance(kDarkInk);
        const double cr_dark = (l_bg + 0.05) / (l_dark + 0.05);
        return (cr_white >= cr_dark) ? betteram::core::Rgba8{255, 255, 255, 255} : kDarkInk;
    }

    std::size_t desired_columns() const {
        double w = last_layout_width;
        if (w <= 0.0 && overlay_root) w = overlay_root.ActualWidth();
        return (w >= 1060.0) ? 3u : 2u;
    }

    void style_action_button(const muxc::Button& b, bool primary = false) const {
        if (!b) return;
        const double br = std::clamp(active_card_radius() * 0.65, 3.0, 9.0);
        if (primary) {
            // One deliberate accent: solid primary action button with WCAG-verified ink contrast, zero border clutter.
            b.Background(brush(col_accent));
            b.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            b.BorderThickness(mux::Thickness{0, 0, 0, 0});
            b.Foreground(brush(contrast_ink_on(col_accent)));
            b.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        } else {
            // Calm borderless tonal secondary button: neutral surface elevation, zero wireframe outline.
            b.Background(brush(col_elevated));
            b.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            b.BorderThickness(mux::Thickness{0, 0, 0, 0});
            b.Foreground(brush(col_ink));
            b.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Normal());
        }
        b.CornerRadius(mux::CornerRadius{br, br, br, br});
        b.Padding(mux::Thickness{13, 5, 13, 5});
        b.FontSize(12.5);
    }

    // Calm neutral tonal option chip (R-06: One Accent Used Deliberately — stops 6-8 screaming accent buttons per view)
    void style_option_chip(const muxc::Button& b, bool selected = false) const {
        if (!b) return;
        const double br = std::clamp(active_card_radius() * 0.6, 3.0, 8.0);
        b.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
        b.BorderThickness(mux::Thickness{0, 0, 0, 0});
        if (selected) {
            b.Background(brush(col_ink));
            b.Foreground(brush(contrast_ink_on(col_ink)));
            b.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        } else {
            b.Background(brush(col_elevated));
            b.Foreground(brush(col_ink_sub));
            b.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Normal());
        }
        b.CornerRadius(mux::CornerRadius{br, br, br, br});
        b.Padding(mux::Thickness{11, 5, 11, 5});
        b.FontSize(12.0);
    }

    void style_quiet_button(const muxc::Button& b, bool emphasized = false) const {
        if (!b) return;
        b.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
        b.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
        b.BorderThickness(mux::Thickness{0, 0, 0, 0});
        b.Foreground(brush(emphasized ? col_ink : col_ink_sub));
        b.FontWeight(emphasized ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                : winrt::Microsoft::UI::Text::FontWeights::Normal());
        b.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
        b.Padding(mux::Thickness{8, 5, 8, 5});
        b.FontSize(12.5);
    }

    void style_toggle_switch(const muxc::ToggleSwitch& ts) const {
        if (!ts) return;
        try {
            auto res = ts.Resources();
            const auto acc = brush(col_accent);
            const auto knob = brush(contrast_ink_on(col_accent));
            res.Insert(winrt::box_value(L"ToggleSwitchFillOn"), acc);
            res.Insert(winrt::box_value(L"ToggleSwitchFillOnPointerOver"), acc);
            res.Insert(winrt::box_value(L"ToggleSwitchFillOnPressed"), acc);
            res.Insert(winrt::box_value(L"ToggleSwitchKnobFillOn"), knob);
            res.Insert(winrt::box_value(L"ToggleSwitchKnobFillOnPointerOver"), knob);
            res.Insert(winrt::box_value(L"ToggleSwitchKnobFillOnPressed"), knob);
        } catch (...) {}
    }

    bool active_theme_uses_backdrop() const noexcept {
        if (active_theme_id == "liquid-glass") return true;
        if (const auto* meta = betteram::core::find_flagship_theme_meta(active_theme_id)) {
            return meta->material == betteram::core::ThemeMaterial::Mica ||
                   meta->material == betteram::core::ThemeMaterial::LiquidGlass;
        }
        return false;
    }

    void sync_content_frame_visibility() {
        if (auto cf = content_frame_el.get()) {
            try {
                const bool hide_for_backdrop = open && active_theme_uses_backdrop();
                cf.Opacity(hide_for_backdrop ? 0.0 : 1.0);
                cf.IsHitTestVisible(!hide_for_backdrop);
            } catch (...) {}
        }
    }

    void sync_static_chrome_colors() {
        sync_content_frame_visibility();
        const auto elem_theme = (active_scheme == betteram::core::ColorScheme::Light)
                                    ? mux::ElementTheme::Light
                                    : mux::ElementTheme::Dark;
        const bool is_lg = (active_theme_id == "liquid-glass");
        const bool is_backdrop_transparent = active_theme_uses_backdrop();
        const bool is_light = (active_scheme == betteram::core::ColorScheme::Light);
        const auto* active_meta = betteram::core::find_flagship_theme_meta(active_theme_id);
        const double active_r = active_meta ? active_meta->card_radius : 8.0;
        if (overlay_root) {
            overlay_root.RequestedTheme(elem_theme);
            if (is_backdrop_transparent) {
                // Transparent over MainWindow's live DesktopAcrylicBackdrop (Liquid Glass) or
                // MicaBackdrop (Mica Native) so Sidebar and BetterAM Exchange share one seamless plane.
                overlay_root.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            } else {
                overlay_root.Background(brush(col_canvas));
            }
        }
        if (rehearsal_bar) {
            rehearsal_bar.Background(brush(col_elevated));
            rehearsal_bar.BorderBrush(brush(col_hairline));
            rehearsal_bar.CornerRadius(mux::CornerRadius{active_r, active_r, active_r, active_r});
        }
        if (rehearsal_text) rehearsal_text.Foreground(brush(col_ink));
        if (header_title) header_title.Foreground(brush(col_ink));
        if (status_text) status_text.Foreground(brush(col_ink_sub));
        if (tab_bar_border) {
            tab_bar_border.BorderBrush(brush(col_hairline));
        }
        if (search_box) {
            search_box.Background(surface_fill());
            search_box.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            search_box.BorderThickness(mux::Thickness{0, 0, 0, 0});
            search_box.Foreground(brush(col_ink));
            const double sr = std::clamp(active_r * 0.75, 4.0, 12.0);
            search_box.CornerRadius(mux::CornerRadius{sr, sr, sr, sr});
        }
        style_action_button(btn_lang_picker, false);
        style_action_button(btn_stock, false);
        style_action_button(btn_keep, true);
        style_action_button(btn_revert, false);
        if (sidebar_btn) {
            sidebar_btn.RequestedTheme(elem_theme);
            using TM = betteram::core::ThemeMaterial;
            const TM mat = active_meta ? active_meta->material : TM::EditorMatte;
            double nav_r = 6.0;
            std::uint8_t sel_a = is_light ? 28u : 36u;
            switch (mat) {
                case TM::LiquidGlass:
                case TM::CinemaVelvet:   nav_r = 10.0; sel_a = is_light ? 30u : 40u; break;
                case TM::Atmospheric:    nav_r = 8.0;  sel_a = is_light ? 30u : 40u; break;
                case TM::PureOled:       nav_r = 8.0;  sel_a = is_light ? 34u : 44u; break;
                case TM::EditorialPaper: nav_r = 4.0;  sel_a = is_light ? 24u : 30u; break;
                case TM::HardwareRack:   nav_r = 4.0;  sel_a = is_light ? 28u : 36u; break;
                case TM::CyberHud:       nav_r = 4.0;  sel_a = is_light ? 34u : 44u; break;
                case TM::Mica:
                case TM::StealthMatte:
                case TM::EditorMatte:
                default:                 nav_r = 6.0;  sel_a = is_light ? 28u : 36u; break;
            }
            const bool has_theme = (active_theme_id != "none" && !active_theme_id.empty());
            const auto mk_rgba = [](betteram::core::Rgba8 c, std::uint8_t a) {
                return wui::Color{a, c.r, c.g, c.b};
            };
            const wui::Color clear_col{0, 0, 0, 0};
            wui::Color active_bg = is_light ? wui::Color{24, 0, 0, 0} : wui::Color{24, 255, 255, 255};
            wui::Color hover_bg = is_light ? wui::Color{14, 0, 0, 0} : wui::Color{16, 255, 255, 255};
            wui::Color press_bg = is_light ? wui::Color{20, 0, 0, 0} : wui::Color{12, 255, 255, 255};
            if (is_lg) {
                active_bg = is_light ? wui::Color{165, 255, 255, 255} : wui::Color{34, 255, 255, 255};
                hover_bg = is_light ? wui::Color{115, 255, 255, 255} : wui::Color{20, 255, 255, 255};
                press_bg = is_light ? wui::Color{90, 255, 255, 255} : wui::Color{14, 255, 255, 255};
            } else if (has_theme) {
                const std::uint8_t hov_a = static_cast<std::uint8_t>(std::max<int>(10, static_cast<int>(sel_a) / 2));
                const std::uint8_t prs_a = static_cast<std::uint8_t>(std::max<int>(12, (static_cast<int>(sel_a) * 3) / 4));
                active_bg = mk_rgba(col_accent, sel_a);
                hover_bg = mk_rgba(col_accent, hov_a);
                press_bg = mk_rgba(col_accent, prs_a);
            }
            const auto br_clear = muxm::SolidColorBrush(clear_col);
            sidebar_btn.Background(open ? muxm::SolidColorBrush(active_bg) : br_clear);
            sidebar_btn.BorderBrush(br_clear);
            sidebar_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            sidebar_btn.CornerRadius(mux::CornerRadius{nav_r, nav_r, nav_r, nav_r});
            try {
                auto bres = sidebar_btn.Resources();
                bres.Insert(winrt::box_value(L"ButtonBackgroundPointerOver"),
                            muxm::SolidColorBrush(open ? active_bg : hover_bg));
                bres.Insert(winrt::box_value(L"ButtonBackgroundPressed"),
                            muxm::SolidColorBrush(press_bg));
                bres.Insert(winrt::box_value(L"ButtonBorderBrushPointerOver"), br_clear);
                bres.Insert(winrt::box_value(L"ButtonBorderBrushPressed"), br_clear);
                bres.Insert(winrt::box_value(L"ButtonForegroundPointerOver"), brush(col_ink));
                bres.Insert(winrt::box_value(L"ButtonForegroundPressed"), brush(col_ink));
            } catch (...) {}
            sidebar_btn.Foreground(brush(col_ink));
            sidebar_btn.FontWeight(open ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                        : winrt::Microsoft::UI::Text::FontWeights::Normal());
            if (sidebar_btn_lbl) {
                sidebar_btn_lbl.Foreground(brush(col_ink));
                sidebar_btn_lbl.FontWeight(open ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                                : winrt::Microsoft::UI::Text::FontWeights::Normal());
            }
            if (sidebar_active_pill) {
                sidebar_active_pill.Background(brush(col_accent));
                sidebar_active_pill.Opacity(open ? 1.0 : 0.0);
            }
        }
    }

    mux::UIElement build_theme_swatch_preview(const std::string& theme_id, betteram::core::ColorScheme scheme) {
        const std::string cache_key = theme_id + (scheme == betteram::core::ColorScheme::Light ? ":L" : ":D");
        auto it_sw = swatch_cache.find(cache_key);
        if (it_sw == swatch_cache.end()) {
            const auto spec_it = theme_spec_map.find(theme_id);
            const betteram::core::ThemeSpec spec = (spec_it != theme_spec_map.end())
                                                      ? spec_it->second
                                                      : betteram::core::make_cine_theme_spec();
            const auto compiled = betteram::core::compile_theme(spec, scheme);
            const auto get_rgba = [&](std::string_view k, betteram::core::Rgba8 fb) {
                if (compiled.ok()) {
                    if (const auto tok = compiled.snapshot->find(k)) return tok->rgba;
                }
                return fb;
            };
            const auto oled_tok = compiled.ok() ? compiled.snapshot->find("oled.screen") : std::nullopt;
            CachedThemeSwatch sw{
                get_rgba("canvas", col_canvas),
                get_rgba("surface", col_surface),
                get_rgba("elevated", col_elevated),
                get_rgba("hairline", col_hairline),
                get_rgba("ink.primary", col_ink),
                get_rgba("accent.ink", col_accent),
                oled_tok ? oled_tok->rgba : betteram::core::Rgba8{0, 0, 0, 255},
                oled_tok.has_value(),
            };
            it_sw = swatch_cache.emplace(cache_key, sw).first;
        }
        const auto& sw = it_sw->second;
        const auto sw_canvas = sw.canvas;
        const auto sw_surface = sw.surface;
        const auto sw_elevated = sw.elevated;
        const auto sw_ink = sw.ink;
        const auto sw_accent = sw.accent;

        // Tactile Material & Typography Specimen (replaces generic wireframe skeleton previews):
        // showcases the theme's true canvas/surface/elevated tonal layering, real corner geometry,
        // actual display typography ("Aa"), and accent character with ZERO wireframe outlines.
        const auto* meta = betteram::core::find_flagship_theme_meta(theme_id);
        using TM = betteram::core::ThemeMaterial;
        const TM sw_mat = meta ? meta->material : TM::EditorMatte;
        const bool is_glass_look = (sw_mat == TM::LiquidGlass);
        const bool is_atmo_look = (sw_mat == TM::Atmospheric);
        const bool is_cinema_look = (sw_mat == TM::CinemaVelvet);
        const bool is_stealth_look = (sw_mat == TM::StealthMatte);
        const bool is_hardware_look = (sw_mat == TM::HardwareRack);
        const bool is_oled_look = (sw_mat == TM::PureOled);
        const bool is_sharp_look =
            (sw_mat == TM::EditorialPaper || sw_mat == TM::HardwareRack ||
             sw_mat == TM::StealthMatte || sw_mat == TM::CyberHud);
        const auto sw_sec = (meta && meta->accent_secondary.a > 0) ? meta->accent_secondary : sw_accent;

        const double tile_r = meta ? std::clamp(meta->card_radius, 2.0, 14.0) : 8.0;
        const double inner_r = is_sharp_look ? std::max(2.0, tile_r - 1.0) : std::max(6.0, tile_r - 2.0);

        muxc::Border frame;
        frame.Height(112.0);
        frame.CornerRadius(mux::CornerRadius{tile_r, tile_r, tile_r, tile_r});
        frame.BorderThickness(mux::Thickness{0, 0, 0, 0});

        if (is_glass_look || is_atmo_look || is_cinema_look) {
            muxm::LinearGradientBrush bg_lg;
            bg_lg.StartPoint({0.0f, 0.0f});
            bg_lg.EndPoint({1.0f, 1.0f});
            const auto tint_col = is_glass_look ? sw_accent : sw_sec;
            const int mix_w = is_glass_look ? 4 : (is_cinema_look ? 6 : 5);
            muxm::GradientStop gs0;
            gs0.Offset(0.0);
            gs0.Color(wui::Color{
                255,
                static_cast<std::uint8_t>((static_cast<int>(sw_canvas.r) * (mix_w - 1) + tint_col.r) / mix_w),
                static_cast<std::uint8_t>((static_cast<int>(sw_canvas.g) * (mix_w - 1) + tint_col.g) / mix_w),
                static_cast<std::uint8_t>((static_cast<int>(sw_canvas.b) * (mix_w - 1) + tint_col.b) / mix_w),
            });
            muxm::GradientStop gs1; gs1.Offset(0.6); gs1.Color(to_color(sw_canvas));
            muxm::GradientStop gs2; gs2.Offset(1.0); gs2.Color(to_color(is_glass_look ? sw_surface : sw_canvas));
            bg_lg.GradientStops().Append(gs0);
            bg_lg.GradientStops().Append(gs1);
            bg_lg.GradientStops().Append(gs2);
            frame.Background(bg_lg);
        } else if (is_stealth_look || is_hardware_look) {
            muxm::LinearGradientBrush bg_lg;
            bg_lg.StartPoint({0.0f, 0.0f});
            bg_lg.EndPoint({0.5f, 1.0f});
            muxm::GradientStop gs0; gs0.Offset(0.0); gs0.Color(to_color(sw_surface));
            muxm::GradientStop gs1; gs1.Offset(1.0); gs1.Color(to_color(sw_canvas));
            bg_lg.GradientStops().Append(gs0);
            bg_lg.GradientStops().Append(gs1);
            frame.Background(bg_lg);
        } else {
            frame.Background(brush(sw_canvas));
        }

        muxc::Grid root;
        root.Padding(mux::Thickness{14, 12, 14, 12});

        // Subtle architectural surface layer tucked neatly in middle-right (clean clearance from dots & bottom bar)
        muxc::Border layer_plane;
        layer_plane.HorizontalAlignment(mux::HorizontalAlignment::Right);
        layer_plane.VerticalAlignment(mux::VerticalAlignment::Stretch);
        layer_plane.Width(104.0);
        layer_plane.Margin(mux::Thickness{0, 24, 0, 20});
        layer_plane.CornerRadius(mux::CornerRadius{inner_r, inner_r, inner_r, inner_r});
        const bool use_recessed_sw = sw.has_oled && (is_stealth_look || is_hardware_look || is_oled_look);
        layer_plane.Background(brush(use_recessed_sw ? sw.oled : sw_surface));
        layer_plane.BorderThickness(mux::Thickness{0, 0, 0, 0});
        root.Children().Append(layer_plane);

        // Foreground composition: Left = Real Typography Specimen ("Aa") + Accent Progress Motif; Top-Right = Pure Palette Dots
        muxc::Grid fg;
        muxc::RowDefinition r0, r1;
        r0.Height(mux::GridLength{1.0, mux::GridUnitType::Star});
        r1.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
        fg.RowDefinitions().Append(r0);
        fg.RowDefinitions().Append(r1);

        muxc::Grid top_r;
        muxc::ColumnDefinition tc0, tc1;
        tc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        tc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        top_r.ColumnDefinitions().Append(tc0);
        top_r.ColumnDefinitions().Append(tc1);

        muxc::TextBlock specimen_aa;
        specimen_aa.Text(L"Aa");
        specimen_aa.FontSize(30.0);
        specimen_aa.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        if (meta && !meta->title_font.empty()) {
            specimen_aa.FontFamily(muxm::FontFamily(winrt::hstring(meta->title_font)));
        }
        specimen_aa.Foreground(brush(sw_ink));
        specimen_aa.VerticalAlignment(mux::VerticalAlignment::Top);
        muxc::Grid::SetColumn(specimen_aa, 0);
        top_r.Children().Append(specimen_aa);

        // 3 pure palette swatches (surface / elevated / accent)
        muxc::StackPanel dots;
        dots.Orientation(muxc::Orientation::Horizontal);
        dots.Spacing(5.0);
        dots.VerticalAlignment(mux::VerticalAlignment::Top);
        dots.Margin(mux::Thickness{0, 4, 0, 0});
        const double dot_r = is_sharp_look ? 2.0 : 5.5;
        for (const auto& col : {sw_surface, sw_elevated, sw_accent}) {
            muxc::Border d;
            d.Width(11.0);
            d.Height(11.0);
            d.CornerRadius(mux::CornerRadius{dot_r, dot_r, dot_r, dot_r});
            d.Background(brush(col));
            d.BorderThickness(mux::Thickness{0, 0, 0, 0});
            dots.Children().Append(d);
        }
        muxc::Grid::SetColumn(dots, 1);
        top_r.Children().Append(dots);
        muxc::Grid::SetRow(top_r, 0);
        fg.Children().Append(top_r);

        // Bottom track motif: real accent progress bar + sculpted time readout in theme's counter font
        muxc::Grid bot_r;
        muxc::ColumnDefinition bc0, bc1;
        bc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        bc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        bot_r.ColumnDefinitions().Append(bc0);
        bot_r.ColumnDefinitions().Append(bc1);
        bot_r.ColumnSpacing(10.0);

        muxc::Border prog_track;
        prog_track.Height(4.0);
        prog_track.VerticalAlignment(mux::VerticalAlignment::Center);
        const double pr_r = is_sharp_look ? 1.0 : 2.0;
        prog_track.CornerRadius(mux::CornerRadius{pr_r, pr_r, pr_r, pr_r});
        prog_track.Background(brush(sw_elevated));

        muxc::Border prog_fill;
        prog_fill.Height(4.0);
        prog_fill.Width(58.0);
        prog_fill.HorizontalAlignment(mux::HorizontalAlignment::Left);
        prog_fill.CornerRadius(mux::CornerRadius{pr_r, pr_r, pr_r, pr_r});
        prog_fill.Background(brush(sw_accent));
        prog_track.Child(prog_fill);
        muxc::Grid::SetColumn(prog_track, 0);
        bot_r.Children().Append(prog_track);

        muxc::TextBlock time_sample;
        time_sample.Text(L"3:24");
        time_sample.FontSize(11.0);
        if (meta && !meta->counter_font.empty()) {
            time_sample.FontFamily(muxm::FontFamily(winrt::hstring(meta->counter_font)));
        }
        time_sample.Foreground(brush(sw_ink));
        time_sample.Opacity(0.72);
        time_sample.VerticalAlignment(mux::VerticalAlignment::Center);
        muxc::Grid::SetColumn(time_sample, 1);
        bot_r.Children().Append(time_sample);

        muxc::Grid::SetRow(bot_r, 1);
        fg.Children().Append(bot_r);

        root.Children().Append(fg);
        frame.Child(root);
        return frame;
    }

    void update_rehearsal_bar_ui() {
        if (!rehearsal_bar || !rehearsal_text) return;
        if (!rehearsal.is_active()) {
            rehearsal_bar.Visibility(mux::Visibility::Collapsed);
            return;
        }
        const int rem = static_cast<int>(std::ceil(rehearsal.remaining_seconds(now_seconds())));
        rehearsal_text.Text(to_hstr(
            "Previewing " + rehearsal_label + ". Reverts automatically in " + std::to_string(rem) + "s."));
        rehearsal_bar.Visibility(mux::Visibility::Visible);
    }

    void reset_custom_accent_for_theme_switch() {
        if (!ux_flags.custom_accent_hex.empty()) {
            ux_flags.custom_accent_hex.clear();
            save_ux_settings();
            notify_ux_flags_changed();
        }
    }

    void start_live_rehearsal(const std::string& theme_id, betteram::core::ColorScheme scheme, const std::string& label) {
        reset_custom_accent_for_theme_switch();
        const betteram::core::ActiveSetupSnapshot baseline{active_theme_id, active_dsp_id, {}, {}};
        const betteram::core::ActiveSetupSnapshot candidate{theme_id, active_dsp_id, {}, {}};
        pre_rehearsal_scheme = active_scheme;
        rehearsal_label = label;
        rehearsal.start(baseline, candidate, now_seconds(), 30.0);
        update_rehearsal_bar_ui();
        if (cb.on_apply_theme) cb.on_apply_theme(theme_id, scheme);
        if (status_text) {
            status_text.Text(to_hstr("Previewing " + label + " for 30 seconds. Nothing saved yet."));
        }
    }

    // Open-canvas gallery item for Themes (no outer dark card wrapper — floats directly on canvas like Apple Music
    // album covers!) and calm borderless tonal panel for 1-Click Presets (Bundles).
    mux::UIElement build_card(const ExchangeCatalogItem& item) {
        bool is_active_item = false;
        const bool is_theme_item = (item.category == "theme");
        if (is_theme_item) {
            is_active_item = (item.theme_id == active_theme_id);
        }

        const auto* item_meta = betteram::core::find_flagship_theme_meta(item.theme_id);
        const double card_r = (is_theme_item && item_meta) ? item_meta->card_radius : active_card_radius();

        muxc::Border card;
        if (is_theme_item) {
            card.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            card.Padding(mux::Thickness{0, 0, 0, 6});
        } else {
            card.Background(surface_fill());
            card.Padding(mux::Thickness{16, 16, 16, 16});
        }
        card.BorderThickness(mux::Thickness{0, 0, 0, 0});
        card.CornerRadius(mux::CornerRadius{card_r, card_r, card_r, card_r});

        muxc::StackPanel body;
        body.Spacing(is_theme_item ? 8.0 : 10.0);

        if (!item.theme_id.empty()) {
            body.Children().Append(build_theme_swatch_preview(item.theme_id, item.default_scheme));
        }

        // Clean title row + quiet inline accent dot & "Active" label only when applied
        muxc::Grid head;
        muxc::ColumnDefinition hc0, hc1;
        hc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        hc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        head.ColumnDefinitions().Append(hc0);
        head.ColumnDefinitions().Append(hc1);

        muxc::StackPanel title_col;
        title_col.Spacing(2.0);
        muxc::TextBlock title;
        title.Text(to_hstr(item.name));
        title.FontSize(14.5);
        title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        title.Foreground(brush(col_ink));
        title_col.Children().Append(title);

        muxc::TextBlock kind;
        kind.Text(to_hstr(item.category == "theme" ? item.group : item.kind_label));
        kind.FontSize(11.5);
        kind.Foreground(brush(col_ink_sub));
        title_col.Children().Append(kind);

        muxc::Grid::SetColumn(title_col, 0);
        head.Children().Append(title_col);

        if (is_active_item) {
            muxc::StackPanel active_row;
            active_row.Orientation(muxc::Orientation::Horizontal);
            active_row.Spacing(5.0);
            active_row.VerticalAlignment(mux::VerticalAlignment::Top);
            active_row.Margin(mux::Thickness{8, 3, 0, 0});

            muxc::Border active_dot;
            active_dot.Width(6.0);
            active_dot.Height(6.0);
            active_dot.CornerRadius(mux::CornerRadius{3, 3, 3, 3});
            active_dot.VerticalAlignment(mux::VerticalAlignment::Center);
            active_dot.Background(brush(col_accent));
            active_row.Children().Append(active_dot);

            muxc::TextBlock active_lbl;
            active_lbl.Text(to_hstr(active_scheme == betteram::core::ColorScheme::Light ? "Active · Light" : "Active · Dark"));
            active_lbl.FontSize(11.5);
            active_lbl.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            active_lbl.Foreground(brush(col_accent));
            active_row.Children().Append(active_lbl);

            muxc::Grid::SetColumn(active_row, 1);
            head.Children().Append(active_row);
        }
        body.Children().Append(head);

        muxc::TextBlock desc;
        desc.Text(to_hstr(item.description));
        desc.FontSize(12.0);
        desc.TextWrapping(mux::TextWrapping::Wrap);
        desc.MaxLines(item.category == "theme" ? 1 : 2);
        desc.TextTrimming(mux::TextTrimming::CharacterEllipsis);
        desc.Foreground(brush(col_ink_sub));
        body.Children().Append(desc);

        // Footer action row: primary action on left, quiet preview on right
        muxc::Grid foot;
        muxc::ColumnDefinition fc0, fc1;
        fc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        fc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        foot.ColumnDefinitions().Append(fc0);
        foot.ColumnDefinitions().Append(fc1);
        foot.Margin(mux::Thickness{0, 2, 0, 0});

        muxc::StackPanel left_actions;
        left_actions.Orientation(muxc::Orientation::Horizontal);
        left_actions.Spacing(6.0);

        if (item.category == "theme") {
            const bool dark_on = (active_theme_id == item.theme_id && active_scheme == betteram::core::ColorScheme::Dark);
            const bool light_on = (active_theme_id == item.theme_id && active_scheme == betteram::core::ColorScheme::Light);
            const auto primary_scheme = item.default_scheme;
            const auto alt_scheme = (primary_scheme == betteram::core::ColorScheme::Dark)
                ? betteram::core::ColorScheme::Light
                : betteram::core::ColorScheme::Dark;
            const bool primary_is_active = (primary_scheme == betteram::core::ColorScheme::Dark) ? dark_on : light_on;
            const bool alt_is_active = (alt_scheme == betteram::core::ColorScheme::Dark) ? dark_on : light_on;

            muxc::Button btn_use;
            if (primary_is_active) {
                btn_use.Content(winrt::box_value(primary_scheme == betteram::core::ColorScheme::Dark ? L"Dark" : L"Light"));
                style_action_button(btn_use, true);
            } else {
                btn_use.Content(winrt::box_value(L"Use"));
                style_action_button(btn_use, false);
            }
            btn_use.Click([this, id = item.theme_id, name = item.name, primary_scheme](auto const&, auto const&) {
                static_cast<void>(rehearsal.commit());
                reset_custom_accent_for_theme_switch();
                active_theme_id = id;
                active_scheme = primary_scheme;
                update_rehearsal_bar_ui();
                if (cb.on_apply_theme) cb.on_apply_theme(id, primary_scheme);
                if (status_text) {
                    status_text.Text(to_hstr(
                        "Switched to " + name + (primary_scheme == betteram::core::ColorScheme::Light ? " (Light)." : " (Dark).")));
                }
            });
            left_actions.Children().Append(btn_use);

            muxc::Button btn_alt;
            btn_alt.Content(winrt::box_value(alt_scheme == betteram::core::ColorScheme::Light ? L"Light" : L"Dark"));
            style_action_button(btn_alt, false);
            if (alt_is_active) {
                btn_alt.Foreground(brush(col_accent));
            }
            btn_alt.Click([this, id = item.theme_id, name = item.name, alt_scheme](auto const&, auto const&) {
                static_cast<void>(rehearsal.commit());
                reset_custom_accent_for_theme_switch();
                active_theme_id = id;
                active_scheme = alt_scheme;
                update_rehearsal_bar_ui();
                if (cb.on_apply_theme) cb.on_apply_theme(id, alt_scheme);
                if (status_text) {
                    status_text.Text(to_hstr(
                        "Switched to " + name + (alt_scheme == betteram::core::ColorScheme::Light ? " (Light)." : " (Dark).")));
                }
            });
            left_actions.Children().Append(btn_alt);

            muxc::Button btn_try;
            btn_try.Content(winrt::box_value(L"Preview"));
            style_quiet_button(btn_try, false);
            btn_try.Click([this, id = item.theme_id, def = item.default_scheme, name = item.name](auto const&, auto const&) {
                start_live_rehearsal(id, def, name + (def == betteram::core::ColorScheme::Light ? " (Light)" : " (Dark)"));
            });
            muxc::Grid::SetColumn(btn_try, 1);
            foot.Children().Append(btn_try);
        } else if (item.category == "bundle") {
            muxc::Button btn_rig;
            btn_rig.Content(winrt::box_value(L"Apply Setup"));
            style_action_button(btn_rig, true);
            btn_rig.Click([this, bid = item.id, tid = item.theme_id, did = item.dsp_id, def = item.default_scheme, name = item.name](auto const&, auto const&) {
                static_cast<void>(rehearsal.commit());
                reset_custom_accent_for_theme_switch();
                active_theme_id = tid;
                active_scheme = def;
                active_dsp_id = did;
                if (bid == "bundle-cine-night") {
                    set_feature_enabled("silent-start-fix", true);
                    set_feature_enabled("automix", true);
                    set_feature_enabled("kinetic-lyrics", true);
                } else if (bid == "bundle-hiphop-bass") {
                    set_feature_enabled("silent-start-fix", true);
                    set_feature_enabled("automix", true);
                } else if (bid == "bundle-cozy-study") {
                    set_feature_enabled("silent-start-fix", true);
                    set_feature_enabled("late-night-whisper", true);
                    set_feature_enabled("focus-flow-timer", true);
                } else if (bid == "bundle-tokyo-gaming") {
                    set_feature_enabled("silent-start-fix", true);
                    set_feature_enabled("smart-intro-skip", true);
                } else if (bid == "bundle-mastering-desk") {
                    set_feature_enabled("silent-start-fix", true);
                    set_feature_enabled("signal-monitor", true);
                } else if (bid == "bundle-sunday-vinyl") {
                    set_feature_enabled("paper-grain", true);
                    set_feature_enabled("vinyl-warmth", true);
                }
                update_rehearsal_bar_ui();
                use_custom_eq = false;
                dsp_master_on = (did != "off");
                if (cb.on_apply_theme) cb.on_apply_theme(tid, def);
                if (cb.on_apply_dsp) cb.on_apply_dsp(did);
                push_audio_controls_to_shm();
                if (status_text) status_text.Text(to_hstr("Applied " + name + "."));
                rebuild_cards();
            });
            left_actions.Children().Append(btn_rig);

            muxc::Button btn_try;
            btn_try.Content(winrt::box_value(L"Preview 30s"));
            style_quiet_button(btn_try, false);
            btn_try.Click([this, tid = item.theme_id, def = item.default_scheme, name = item.name](auto const&, auto const&) {
                start_live_rehearsal(tid, def, name);
            });
            muxc::Grid::SetColumn(btn_try, 1);
            foot.Children().Append(btn_try);
        }

        muxc::Grid::SetColumn(left_actions, 0);
        foot.Children().Append(left_actions);
        body.Children().Append(foot);
        card.Child(body);
        return card;
    }

    // Native grouped settings row (inspired by Ampify's calm settings panels): title + description on left,
    // real WinUI 3 ToggleSwitch or recessed segmented picker on right.
    mux::UIElement build_settings_row(const ExchangeCatalogItem& item, bool add_top_divider) {
        muxc::Border wrapper;
        wrapper.Padding(mux::Thickness{18, 13, 18, 13});
        if (add_top_divider) {
            wrapper.BorderBrush(brush(col_hairline));
            wrapper.BorderThickness(mux::Thickness{0, 1, 0, 0});
        }

        muxc::Grid row;
        muxc::ColumnDefinition rc0, rc1;
        rc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        rc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        row.ColumnDefinitions().Append(rc0);
        row.ColumnDefinitions().Append(rc1);

        muxc::StackPanel text_col;
        text_col.Spacing(2.0);
        text_col.VerticalAlignment(mux::VerticalAlignment::Center);

        muxc::StackPanel title_line;
        title_line.Orientation(muxc::Orientation::Horizontal);
        title_line.Spacing(8.0);

        muxc::TextBlock title;
        title.Text(to_hstr(item.name));
        title.FontSize(14.0);
        title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        title.Foreground(brush(col_ink));
        title_line.Children().Append(title);

        muxc::TextBlock live_txt;
        live_txt.FontSize(12.0);
        live_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        live_txt.Foreground(brush(col_accent));
        live_txt.VerticalAlignment(mux::VerticalAlignment::Center);

        if (item.category == "feature") {
            const bool is_on = is_feature_enabled(item.id);
            if (is_on && item.id != "moveable-playbar") {
                const std::string live_s = format_live_feature_pill(item);
                if (!live_s.empty() && live_s != "On") {
                    live_txt.Text(to_hstr(live_s));
                }
                live_card_pill_txts[item.id] = live_txt;
            }
        }
        title_line.Children().Append(live_txt);
        text_col.Children().Append(title_line);

        muxc::TextBlock desc;
        desc.Text(to_hstr(item.description));
        desc.FontSize(12.5);
        desc.TextWrapping(mux::TextWrapping::Wrap);
        desc.Foreground(brush(col_ink_sub));
        text_col.Children().Append(desc);

        muxc::Grid::SetColumn(text_col, 0);
        row.Children().Append(text_col);

        if (item.id == "moveable-playbar") {
            // Recessed 3-way segmented control: Top | Bottom | Floating Pill
            muxc::Border seg_track;
            seg_track.Background(brush(col_canvas));
            seg_track.BorderBrush(brush(col_hairline));
            seg_track.BorderThickness(mux::Thickness{0, 0, 0, 0});
            seg_track.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            seg_track.Padding(mux::Thickness{3, 3, 3, 3});
            seg_track.VerticalAlignment(mux::VerticalAlignment::Center);
            seg_track.Margin(mux::Thickness{20, 0, 0, 0});

            muxc::StackPanel seg_row;
            seg_row.Orientation(muxc::Orientation::Horizontal);
            seg_row.Spacing(2.0);

            auto add_seg = [&](std::uint8_t pos, const wchar_t* label) {
                const bool selected = (ux_flags.playbar_position == pos);
                muxc::Button b;
                b.Content(winrt::box_value(label));
                b.Background(selected ? brush(col_accent) : muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                b.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                b.BorderThickness(mux::Thickness{0, 0, 0, 0});
                b.Foreground(selected ? brush(contrast_ink_on(col_accent)) : brush(col_ink_sub));
                b.FontWeight(selected ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                      : winrt::Microsoft::UI::Text::FontWeights::Normal());
                b.CornerRadius(mux::CornerRadius{4, 4, 4, 4});
                b.Padding(mux::Thickness{11, 4, 11, 4});
                b.FontSize(12.0);
                b.Click([this, pos](auto const&, auto const&) {
                    ux_flags.playbar_position = pos;
                    save_ux_settings();
                    push_audio_controls_to_shm();
                    notify_ux_flags_changed();
                    sync_overlay_playbar_layout();
                    if (status_text) {
                        status_text.Text(to_hstr(std::string("Playback bar set to ") + playbar_position_label(pos) + "."));
                    }
                    rebuild_subfilters();
                    rebuild_cards();
                });
                seg_row.Children().Append(b);
            };
            add_seg(0u, L"Top");
            add_seg(1u, L"Bottom");
            add_seg(2u, L"Floating Pill");
            seg_track.Child(seg_row);
            muxc::Grid::SetColumn(seg_track, 1);
            row.Children().Append(seg_track);
        } else if (item.category == "audio") {
            const bool is_on = (item.dsp_id == active_dsp_id);
            muxc::ToggleSwitch ts;
            muxa::AutomationProperties::SetName(ts, to_hstr(item.name));
            style_toggle_switch(ts);
            ts.OnContent(winrt::box_value(L"On"));
            ts.OffContent(winrt::box_value(L"Off"));
            ts.MinWidth(0.0);
            ts.VerticalAlignment(mux::VerticalAlignment::Center);
            ts.Margin(mux::Thickness{20, 0, 0, 0});
            ts.IsOn(is_on);
            ts.Toggled([this, did = item.dsp_id, name = item.name](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                auto sw = sender.try_as<muxc::ToggleSwitch>();
                if (!sw) return;
                const bool next_on = sw.IsOn();
                use_custom_eq = false;
                if (!next_on) {
                    if (active_dsp_id == did) {
                        active_dsp_id = "off";
                        dsp_master_on = false;
                        if (cb.on_apply_dsp) cb.on_apply_dsp("off");
                        if (status_text) status_text.Text(to_hstr("Turned off " + name + "."));
                    }
                } else {
                    active_dsp_id = did;
                    dsp_master_on = true;
                    if (cb.on_apply_dsp) cb.on_apply_dsp(did);
                    if (status_text) status_text.Text(to_hstr("Enabled " + name + "."));
                }
                push_audio_controls_to_shm();
                if (overlay_root) {
                    if (auto dq = overlay_root.DispatcherQueue()) {
                        auto alive_ref = alive;
                        dq.TryEnqueue([this, alive_ref]() {
                            if (!alive_ref->load(std::memory_order_acquire)) return;
                            if (open && active_category == "audio") rebuild_cards();
                        });
                    }
                }
            });
            muxc::Grid::SetColumn(ts, 1);
            row.Children().Append(ts);
        } else {
            const bool is_on = is_feature_enabled(item.id);
            const bool is_speed_fx = (item.playback_rate_override > 0.0f);
            muxc::ToggleSwitch ts;
            muxa::AutomationProperties::SetName(ts, to_hstr(item.name));
            style_toggle_switch(ts);
            ts.OnContent(winrt::box_value(L"On"));
            ts.OffContent(winrt::box_value(L"Off"));
            ts.MinWidth(0.0);
            ts.VerticalAlignment(mux::VerticalAlignment::Center);
            ts.Margin(mux::Thickness{20, 0, 0, 0});
            ts.IsOn(is_on);
            ts.Toggled([this, id = item.id, name = item.name, fb = item.active_feedback, is_speed_fx, live_txt](
                           winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                auto sw = sender.try_as<muxc::ToggleSwitch>();
                if (!sw) return;
                const bool next_on = sw.IsOn();
                set_feature_enabled(id, next_on);
                if (status_text) {
                    if (next_on && !fb.empty()) {
                        status_text.Text(to_hstr(name + ": " + fb + "."));
                    } else {
                        status_text.Text(to_hstr(name + (next_on ? " turned on." : " turned off.")));
                    }
                }
                if (next_on) {
                    live_card_pill_txts[id] = live_txt;
                } else {
                    live_card_pill_txts.erase(id);
                    live_txt.Text(L"");
                }
                rebuild_subfilters();
                // Defer list rebuild only when turning off an item inside "Active Now" or switching mutually exclusive speed modes.
                if (is_speed_fx || active_feature_group == "Active Now") {
                    if (overlay_root) {
                        if (auto dq = overlay_root.DispatcherQueue()) {
                            auto alive_ref = alive;
                            dq.TryEnqueue([this, alive_ref]() {
                                if (!alive_ref->load(std::memory_order_acquire)) return;
                                if (open && active_category == "sound" && sound_subtab == "effects") rebuild_cards();
                            });
                        }
                    }
                }
            });
            muxc::Grid::SetColumn(ts, 1);
            row.Children().Append(ts);
        }

        wrapper.Child(row);
        return wrapper;
    }

    void append_grouped_settings_list(
        const std::vector<const ExchangeCatalogItem*>& items,
        const std::function<std::string(const ExchangeCatalogItem&)>& group_fn) {
        std::vector<std::string> group_order;
        std::unordered_map<std::string, std::vector<const ExchangeCatalogItem*>> grouped;
        for (const auto* it : items) {
            const std::string g = group_fn(*it);
            if (grouped.find(g) == grouped.end()) {
                group_order.push_back(g);
            }
            grouped[g].push_back(it);
        }

        for (std::size_t gi = 0; gi < group_order.size(); ++gi) {
            const auto& gname = group_order[gi];
            const auto& rows = grouped[gname];

            muxc::StackPanel section;
            section.Spacing(8.0);
            if (gi > 0u) {
                section.Margin(mux::Thickness{0, 8, 0, 0});
            }

            muxc::TextBlock hdr;
            hdr.Text(to_hstr(gname));
            hdr.FontSize(13.5);
            hdr.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            hdr.Foreground(brush(col_ink));
            section.Children().Append(hdr);

            const double panel_r = active_card_radius();
            muxc::Border panel;
            panel.Background(surface_fill());
            panel.BorderThickness(mux::Thickness{0, 0, 0, 0});
            panel.CornerRadius(mux::CornerRadius{panel_r, panel_r, panel_r, panel_r});

            muxc::StackPanel list_stack;
            list_stack.Spacing(0.0);
            for (std::size_t ri = 0; ri < rows.size(); ++ri) {
                list_stack.Children().Append(build_settings_row(*rows[ri], ri > 0u));
            }
            panel.Child(list_stack);
            section.Children().Append(panel);
            cards_host.Children().Append(section);
        }
    }

    void build_extensions_and_bookmarks_view() {
        if (!cards_host) return;
        cards_host.Children().Clear();

        const auto svc = copy_runtime_services();
        const auto cur_track = svc.get_live_track_brief ? svc.get_live_track_brief() : LiveTrackBrief{};
        const bool has_track = !cur_track.title.empty();

        auto make_group_panel = [&]() {
            const double panel_r = active_card_radius();
            muxc::Border p;
            p.Background(surface_fill());
            p.BorderThickness(mux::Thickness{0, 0, 0, 0});
            p.CornerRadius(mux::CornerRadius{panel_r, panel_r, panel_r, panel_r});
            return p;
        };

        auto make_section_heading = [&](const wchar_t* title_text, const wchar_t* subtitle_text) {
            muxc::StackPanel sp;
            sp.Spacing(2.0);
            muxc::TextBlock h;
            h.Text(title_text);
            h.FontSize(15.0);
            h.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            h.Foreground(brush(col_ink));
            sp.Children().Append(h);
            muxc::TextBlock sub;
            sub.Text(subtitle_text);
            sub.FontSize(12.5);
            sub.TextWrapping(mux::TextWrapping::Wrap);
            sub.Foreground(brush(col_ink_sub));
            sp.Children().Append(sub);
            return sp;
        };

        if (!ext_action_note.empty()) {
            muxc::TextBlock note;
            note.Text(to_hstr(ext_action_note));
            note.FontSize(12.5);
            note.Foreground(brush(col_accent));
            cards_host.Children().Append(note);
        }

        // =====================================================================
        // 1. Bookmarks & Moment Pins
        // =====================================================================
        {
            muxc::StackPanel sec;
            sec.Spacing(10.0);

            muxc::Grid hdr;
            muxc::ColumnDefinition c0, c1;
            c0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            c1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            hdr.ColumnDefinitions().Append(c0);
            hdr.ColumnDefinitions().Append(c1);

            auto heading = make_section_heading(
                L"Bookmarks & Moment Pins",
                L"Save favorite songs or pin an exact timestamp to jump straight back to a drop, verse, or solo.");
            muxc::Grid::SetColumn(heading, 0);
            hdr.Children().Append(heading);

            muxc::StackPanel pin_btns;
            pin_btns.Orientation(muxc::Orientation::Horizontal);
            pin_btns.Spacing(6.0);
            pin_btns.VerticalAlignment(mux::VerticalAlignment::Center);

            muxc::TextBox tb_bm_note;
            muxa::AutomationProperties::SetName(tb_bm_note, L"Bookmark note");
            tb_bm_note.PlaceholderText(L"Optional note...");
            tb_bm_note.Width(150.0);
            tb_bm_note.Background(surface_fill());
            tb_bm_note.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            tb_bm_note.BorderThickness(mux::Thickness{0, 0, 0, 0});
            tb_bm_note.Foreground(brush(col_ink));
            tb_bm_note.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            pin_btns.Children().Append(tb_bm_note);

            muxc::Button btn_pin_moment;
            btn_pin_moment.Content(winrt::box_value(
                has_track
                    ? to_hstr("Pin Moment (" + betteram::core::format_bookmark_timestamp(cur_track.position_sec) + ")")
                    : L"Pin Current Moment"));
            style_action_button(btn_pin_moment, true);
            btn_pin_moment.IsEnabled(has_track);
            btn_pin_moment.Click([this, tb_bm_note](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                const auto tr = s.get_live_track_brief ? s.get_live_track_brief() : LiveTrackBrief{};
                if (tr.title.empty() || !s.add_bookmark) return;
                const std::string note = from_hstr(tb_bm_note.Text());
                if (s.add_bookmark(tr.title, tr.artist, tr.album, tr.position_sec, note)) {
                    ext_action_note = "Pinned " + tr.title + " at " + betteram::core::format_bookmark_timestamp(tr.position_sec) + ".";
                    if (s.show_toast) s.show_toast("Moment Pinned", tr.title + " (" + betteram::core::format_bookmark_timestamp(tr.position_sec) + ")");
                } else {
                    ext_action_note = "That moment is already pinned.";
                }
                build_extensions_and_bookmarks_view();
            });
            pin_btns.Children().Append(btn_pin_moment);

            muxc::Button btn_pin_track;
            btn_pin_track.Content(winrt::box_value(L"Pin Track"));
            style_action_button(btn_pin_track, false);
            btn_pin_track.IsEnabled(has_track);
            btn_pin_track.Click([this, tb_bm_note](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                const auto tr = s.get_live_track_brief ? s.get_live_track_brief() : LiveTrackBrief{};
                if (tr.title.empty() || !s.add_bookmark) return;
                const std::string note = from_hstr(tb_bm_note.Text());
                if (s.add_bookmark(tr.title, tr.artist, tr.album, -1.0, note)) {
                    ext_action_note = "Bookmarked " + tr.title + ".";
                } else {
                    ext_action_note = "That track is already bookmarked.";
                }
                build_extensions_and_bookmarks_view();
            });
            pin_btns.Children().Append(btn_pin_track);

            muxc::Grid::SetColumn(pin_btns, 1);
            hdr.Children().Append(pin_btns);
            sec.Children().Append(hdr);

            const auto bookmarks = svc.list_bookmarks ? svc.list_bookmarks() : std::vector<betteram::core::BookmarkEntry>{};
            muxc::Border bm_panel = make_group_panel();
            muxc::StackPanel bm_list;
            if (bookmarks.empty()) {
                muxc::TextBlock empty;
                empty.Text(L"No bookmarks yet. Play a song in Apple Music and click Pin Current Moment to save a timestamp.");
                empty.FontSize(12.5);
                empty.Foreground(brush(col_ink_sub));
                empty.Padding(mux::Thickness{18, 16, 18, 16});
                bm_list.Children().Append(empty);
            } else {
                const std::size_t show_n = std::min<std::size_t>(bookmarks.size(), 15u);
                for (std::size_t i = 0; i < show_n; ++i) {
                    const auto& bm = bookmarks[i];
                    muxc::Border row_wrap;
                    row_wrap.Padding(mux::Thickness{18, 11, 18, 11});
                    if (i > 0u) {
                        row_wrap.BorderBrush(brush(col_hairline));
                        row_wrap.BorderThickness(mux::Thickness{0, 1, 0, 0});
                    }
                    muxc::Grid rg;
                    muxc::ColumnDefinition rc0, rc1;
                    rc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                    rc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                    rg.ColumnDefinitions().Append(rc0);
                    rg.ColumnDefinitions().Append(rc1);

                    muxc::StackPanel info;
                    info.Spacing(2.0);
                    info.VerticalAlignment(mux::VerticalAlignment::Center);
                    std::string headline = bm.title;
                    if (!bm.artist.empty()) headline += " · " + bm.artist;
                    muxc::TextBlock t1;
                    t1.Text(to_hstr(headline));
                    t1.FontSize(13.5);
                    t1.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                    t1.Foreground(brush(col_ink));
                    info.Children().Append(t1);

                    std::string meta_str;
                    if (bm.timestamp_sec >= 0.0) {
                        meta_str = "Moment " + betteram::core::format_bookmark_timestamp(bm.timestamp_sec);
                    } else {
                        meta_str = "Saved track";
                    }
                    if (!bm.note.empty()) meta_str += " · " + bm.note;
                    muxc::TextBlock t2;
                    t2.Text(to_hstr(meta_str));
                    t2.FontSize(12.0);
                    t2.Foreground(brush(col_ink_sub));
                    info.Children().Append(t2);
                    muxc::Grid::SetColumn(info, 0);
                    rg.Children().Append(info);

                    muxc::StackPanel rbtns;
                    rbtns.Orientation(muxc::Orientation::Horizontal);
                    rbtns.Spacing(6.0);
                    rbtns.VerticalAlignment(mux::VerticalAlignment::Center);

                    if (bm.timestamp_sec >= 0.0) {
                        muxc::Button btn_jump;
                        btn_jump.Content(winrt::box_value(
                            to_hstr("Jump " + betteram::core::format_bookmark_timestamp(bm.timestamp_sec))));
                        style_action_button(btn_jump, false);
                        btn_jump.Click([this, sec_val = bm.timestamp_sec, ttl = bm.title](auto const&, auto const&) {
                            const auto s = copy_runtime_services();
                            if (s.seek_to_seconds) s.seek_to_seconds(sec_val);
                            ext_action_note = "Jumped to " + betteram::core::format_bookmark_timestamp(sec_val) + " (" + ttl + ").";
                            if (status_text) status_text.Text(to_hstr(ext_action_note));
                        });
                        rbtns.Children().Append(btn_jump);
                    }

                    muxc::Button btn_rm;
                    btn_rm.Content(winrt::box_value(L"Remove"));
                    style_quiet_button(btn_rm, false);
                    btn_rm.Click([this, id = bm.id](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.remove_bookmark) static_cast<void>(s.remove_bookmark(id));
                        ext_action_note = "Removed bookmark.";
                        build_extensions_and_bookmarks_view();
                    });
                    rbtns.Children().Append(btn_rm);

                    muxc::Grid::SetColumn(rbtns, 1);
                    rg.Children().Append(rbtns);
                    row_wrap.Child(rg);
                    bm_list.Children().Append(row_wrap);
                }
            }
            bm_panel.Child(bm_list);
            sec.Children().Append(bm_panel);
            cards_host.Children().Append(sec);
        }

        // =====================================================================
        // 2. Smart Skip & Exclusion List
        // =====================================================================
        {
            const auto skip_cfg = svc.get_smart_skip_config
                ? svc.get_smart_skip_config()
                : betteram::core::SmartSkipConfig{};

            muxc::StackPanel sec;
            sec.Spacing(10.0);
            sec.Margin(mux::Thickness{0, 10, 0, 0});

            muxc::Grid hdr;
            muxc::ColumnDefinition c0, c1;
            c0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            c1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            hdr.ColumnDefinitions().Append(c0);
            hdr.ColumnDefinitions().Append(c1);

            auto heading = make_section_heading(
                L"Smart Skip & Exclusion List",
                L"Automatically skip blocked songs, artists, albums, live recordings, remixes, or short skits.");
            muxc::Grid::SetColumn(heading, 0);
            hdr.Children().Append(heading);

            muxc::StackPanel blk_btns;
            blk_btns.Orientation(muxc::Orientation::Horizontal);
            blk_btns.Spacing(6.0);
            blk_btns.VerticalAlignment(mux::VerticalAlignment::Center);

            muxc::Button btn_blk_trk;
            btn_blk_trk.Content(winrt::box_value(L"Block Current Track"));
            style_action_button(btn_blk_trk, false);
            btn_blk_trk.IsEnabled(has_track);
            btn_blk_trk.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                const auto tr = s.get_live_track_brief ? s.get_live_track_brief() : LiveTrackBrief{};
                if (tr.title.empty() || !s.block_track) return;
                static_cast<void>(s.block_track(tr.title, tr.artist, tr.album));
                if (s.skip_next_track && tr.is_playing) s.skip_next_track();
                ext_action_note = "Blocked track: " + tr.title + ".";
                build_extensions_and_bookmarks_view();
            });
            blk_btns.Children().Append(btn_blk_trk);

            muxc::Button btn_blk_art;
            btn_blk_art.Content(winrt::box_value(L"Block Current Artist"));
            style_action_button(btn_blk_art, false);
            btn_blk_art.IsEnabled(has_track && !cur_track.artist.empty());
            btn_blk_art.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                const auto tr = s.get_live_track_brief ? s.get_live_track_brief() : LiveTrackBrief{};
                if (tr.artist.empty() || !s.block_artist) return;
                static_cast<void>(s.block_artist(tr.artist));
                if (s.skip_next_track && tr.is_playing) s.skip_next_track();
                ext_action_note = "Blocked artist: " + tr.artist + ".";
                build_extensions_and_bookmarks_view();
            });
            blk_btns.Children().Append(btn_blk_art);

            muxc::Button btn_exp_skip;
            btn_exp_skip.Content(winrt::box_value(L"Export JSON"));
            style_quiet_button(btn_exp_skip, false);
            btn_exp_skip.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (!s.export_exclusions_json) return;
                const auto dir = betteram::core::SmartSkipStore::default_store_path().parent_path() / "exports";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                const auto out_p = dir / "betteram_exclusions.json";
                std::ofstream ofs(out_p, std::ios::binary | std::ios::trunc);
                if (ofs) {
                    ofs << s.export_exclusions_json();
                    ext_action_note = "Exported exclusions to " + out_p.string();
                    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                build_extensions_and_bookmarks_view();
            });
            blk_btns.Children().Append(btn_exp_skip);

            muxc::Grid::SetColumn(blk_btns, 1);
            hdr.Children().Append(blk_btns);
            sec.Children().Append(hdr);

            // Smart Skip rule switches
            muxc::Border rules_panel = make_group_panel();
            muxc::StackPanel rules_stack;
            struct SkipRuleRow {
                const wchar_t* title;
                const wchar_t* desc;
                bool value;
                std::function<void(betteram::core::SmartSkipRules&, bool)> setter;
            };
            const SkipRuleRow rule_rows[] = {
                {L"Enable Smart Skip", L"Master switch for automatic skipping of excluded items and version rules.",
                 skip_cfg.rules.enabled, [](auto& r, bool v) { r.enabled = v; }},
                {L"Skip live versions", L"Skips tracks labeled Live, Unplugged, or In Concert.",
                 skip_cfg.rules.skip_live_versions, [](auto& r, bool v) { r.skip_live_versions = v; }},
                {L"Skip remixes and edits", L"Skips Remix, Club Mix, VIP Mix, Sped Up, and Slowed versions.",
                 skip_cfg.rules.skip_remixes, [](auto& r, bool v) { r.skip_remixes = v; }},
                {L"Skip intros, skits, and interludes", L"Skips album intros, outros, interludes, and spoken skits.",
                 skip_cfg.rules.skip_intros_skits, [](auto& r, bool v) { r.skip_intros_skits = v; }},
                {L"Skip short tracks under 45 seconds", L"Automatically passes over tracks shorter than 45 seconds.",
                 skip_cfg.rules.skip_short_under_45s, [](auto& r, bool v) { r.skip_short_under_45s = v; }},
                {L"Skip clean and radio edits", L"Skips tracks marked Clean or Radio Edit.",
                 skip_cfg.rules.skip_clean_edits, [](auto& r, bool v) { r.skip_clean_edits = v; }},
            };
            for (std::size_t i = 0; i < std::size(rule_rows); ++i) {
                const auto& rr = rule_rows[i];
                muxc::Border rw;
                rw.Padding(mux::Thickness{18, 12, 18, 12});
                if (i > 0u) {
                    rw.BorderBrush(brush(col_hairline));
                    rw.BorderThickness(mux::Thickness{0, 1, 0, 0});
                }
                muxc::Grid rg;
                muxc::ColumnDefinition rc0, rc1;
                rc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                rc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                rg.ColumnDefinitions().Append(rc0);
                rg.ColumnDefinitions().Append(rc1);

                muxc::StackPanel tc;
                tc.Spacing(2.0);
                tc.VerticalAlignment(mux::VerticalAlignment::Center);
                muxc::TextBlock t1;
                t1.Text(rr.title);
                t1.FontSize(13.5);
                t1.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                t1.Foreground(brush(col_ink));
                tc.Children().Append(t1);
                muxc::TextBlock t2;
                t2.Text(rr.desc);
                t2.FontSize(12.0);
                t2.Foreground(brush(col_ink_sub));
                tc.Children().Append(t2);
                muxc::Grid::SetColumn(tc, 0);
                rg.Children().Append(tc);

                muxc::ToggleSwitch ts;
                muxa::AutomationProperties::SetName(ts, rr.title);
                style_toggle_switch(ts);
                ts.OnContent(winrt::box_value(L"On"));
                ts.OffContent(winrt::box_value(L"Off"));
                ts.MinWidth(0.0);
                ts.Margin(mux::Thickness{16, 0, 0, 0});
                ts.IsOn(rr.value);
                ts.Toggled([this, setter = rr.setter](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                    auto sw = sender.try_as<muxc::ToggleSwitch>();
                    if (!sw) return;
                    const auto s = copy_runtime_services();
                    if (s.get_smart_skip_config && s.set_smart_skip_rules) {
                        auto next = s.get_smart_skip_config().rules;
                        setter(next, sw.IsOn());
                        s.set_smart_skip_rules(next);
                        if (status_text) status_text.Text(L"Updated Smart Skip rules.");
                    }
                });
                muxc::Grid::SetColumn(ts, 1);
                rg.Children().Append(ts);
                rw.Child(rg);
                rules_stack.Children().Append(rw);
            }
            rules_panel.Child(rules_stack);
            sec.Children().Append(rules_panel);

            // Manual quick-add exclusion bar + blocked list
            muxc::StackPanel add_row;
            add_row.Orientation(muxc::Orientation::Horizontal);
            add_row.Spacing(8.0);
            muxc::TextBox tb_excl;
            muxa::AutomationProperties::SetName(tb_excl, L"Artist or track name to block");
            tb_excl.PlaceholderText(L"Type an artist or track title to block...");
            tb_excl.Width(280.0);
            tb_excl.Background(brush(col_surface));
            tb_excl.BorderBrush(brush(col_hairline));
            tb_excl.Foreground(brush(col_ink));
            tb_excl.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
            add_row.Children().Append(tb_excl);

            muxc::Button btn_add_art;
            btn_add_art.Content(winrt::box_value(L"Block Artist"));
            style_action_button(btn_add_art, false);
            btn_add_art.Click([this, tb_excl](auto const&, auto const&) {
                const std::string val = from_hstr(tb_excl.Text());
                const auto s = copy_runtime_services();
                if (!val.empty() && s.block_artist && s.block_artist(val)) {
                    ext_action_note = "Added blocked artist: " + val + ".";
                    build_extensions_and_bookmarks_view();
                }
            });
            add_row.Children().Append(btn_add_art);

            muxc::Button btn_add_trk;
            btn_add_trk.Content(winrt::box_value(L"Block Track"));
            style_action_button(btn_add_trk, false);
            btn_add_trk.Click([this, tb_excl](auto const&, auto const&) {
                const std::string val = from_hstr(tb_excl.Text());
                const auto s = copy_runtime_services();
                if (!val.empty() && s.block_track && s.block_track(val, "", "")) {
                    ext_action_note = "Added blocked track: " + val + ".";
                    build_extensions_and_bookmarks_view();
                }
            });
            add_row.Children().Append(btn_add_trk);
            sec.Children().Append(add_row);

            if (!skip_cfg.entries.empty()) {
                muxc::Border blk_panel = make_group_panel();
                muxc::StackPanel blk_list;
                const std::size_t show_n = std::min<std::size_t>(skip_cfg.entries.size(), 15u);
                for (std::size_t i = 0; i < show_n; ++i) {
                    const auto& e = skip_cfg.entries[i];
                    muxc::Border rw;
                    rw.Padding(mux::Thickness{18, 10, 18, 10});
                    if (i > 0u) {
                        rw.BorderBrush(brush(col_hairline));
                        rw.BorderThickness(mux::Thickness{0, 1, 0, 0});
                    }
                    muxc::Grid rg;
                    muxc::ColumnDefinition rc0, rc1;
                    rc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                    rc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                    rg.ColumnDefinitions().Append(rc0);
                    rg.ColumnDefinitions().Append(rc1);

                    std::string label;
                    if (e.kind == betteram::core::ExclusionKind::Artist) {
                        label = "Artist · " + e.artist;
                    } else if (e.kind == betteram::core::ExclusionKind::Album) {
                        label = "Album · " + e.album;
                    } else {
                        label = "Track · " + e.title + (e.artist.empty() ? "" : (" (" + e.artist + ")"));
                    }
                    muxc::TextBlock t;
                    t.Text(to_hstr(label));
                    t.FontSize(13.0);
                    t.Foreground(brush(col_ink));
                    t.VerticalAlignment(mux::VerticalAlignment::Center);
                    muxc::Grid::SetColumn(t, 0);
                    rg.Children().Append(t);

                    muxc::Button btn_unblk;
                    btn_unblk.Content(winrt::box_value(L"Unblock"));
                    style_quiet_button(btn_unblk, false);
                    btn_unblk.Click([this, id = e.id](auto const&, auto const&) {
                        const auto s = copy_runtime_services();
                        if (s.remove_exclusion) static_cast<void>(s.remove_exclusion(id));
                        ext_action_note = "Removed from exclusion list.";
                        build_extensions_and_bookmarks_view();
                    });
                    muxc::Grid::SetColumn(btn_unblk, 1);
                    rg.Children().Append(btn_unblk);
                    rw.Child(rg);
                    blk_list.Children().Append(rw);
                }
                blk_panel.Child(blk_list);
                sec.Children().Append(blk_panel);
            }
            cards_host.Children().Append(sec);
        }

        // =====================================================================
        // 3. Local Extensions (Hot-Reloadable JSON Rules with Explicit Permissions)
        // =====================================================================
        {
            muxc::StackPanel sec;
            sec.Spacing(10.0);
            sec.Margin(mux::Thickness{0, 10, 0, 0});

            muxc::Grid hdr;
            muxc::ColumnDefinition c0, c1;
            c0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            c1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            hdr.ColumnDefinitions().Append(c0);
            hdr.ColumnDefinitions().Append(c1);

            auto heading = make_section_heading(
                L"Local Extensions",
                L"Declarative JSON automation rules in %USERPROFILE%\\.betteram\\extensions\\. Every extension lists its permissions before you turn it on and reloads automatically when edited.");
            muxc::Grid::SetColumn(heading, 0);
            hdr.Children().Append(heading);

            muxc::StackPanel ebtns;
            ebtns.Orientation(muxc::Orientation::Horizontal);
            ebtns.Spacing(4.0);
            ebtns.VerticalAlignment(mux::VerticalAlignment::Center);

            muxc::Button btn_starters;
            btn_starters.Content(winrt::box_value(L"Create Starters"));
            style_quiet_button(btn_starters, true);
            btn_starters.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                const int n = s.create_starter_extensions ? s.create_starter_extensions() : 0;
                ext_action_note = (n > 0)
                    ? ("Created " + std::to_string(n) + " starter extensions. Enable any rule below.")
                    : "Starter extensions already exist in %USERPROFILE%\\.betteram\\extensions\\.";
                build_extensions_and_bookmarks_view();
            });
            ebtns.Children().Append(btn_starters);

            muxc::Button btn_open_ext;
            btn_open_ext.Content(winrt::box_value(L"Open Folder"));
            style_quiet_button(btn_open_ext, false);
            btn_open_ext.Click([this](auto const&, auto const&) {
                const auto dir = betteram::core::default_user_extensions_dir();
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                ext_action_note = "Opened %USERPROFILE%\\.betteram\\extensions\\ in File Explorer.";
                build_extensions_and_bookmarks_view();
            });
            ebtns.Children().Append(btn_open_ext);

            muxc::Button btn_rel_ext;
            btn_rel_ext.Content(winrt::box_value(L"Reload"));
            style_quiet_button(btn_rel_ext, false);
            btn_rel_ext.Click([this](auto const&, auto const&) {
                const auto s = copy_runtime_services();
                if (s.reload_extensions) s.reload_extensions();
                ext_action_note = "Reloaded local extensions.";
                build_extensions_and_bookmarks_view();
            });
            ebtns.Children().Append(btn_rel_ext);

            muxc::Grid::SetColumn(ebtns, 1);
            hdr.Children().Append(ebtns);
            sec.Children().Append(hdr);

            const auto exts = svc.list_extensions ? svc.list_extensions() : std::vector<betteram::core::LocalExtension>{};
            muxc::Border ext_panel = make_group_panel();
            muxc::StackPanel ext_list;
            if (exts.empty()) {
                muxc::StackPanel emp;
                emp.Spacing(10.0);
                emp.Padding(mux::Thickness{18, 16, 18, 16});
                muxc::TextBlock et;
                et.Text(L"No local extensions installed yet. Create the 3 starter extensions to try time-based themes, automatic vocal EQ, or edit skipping.");
                et.FontSize(12.5);
                et.TextWrapping(mux::TextWrapping::Wrap);
                et.Foreground(brush(col_ink_sub));
                emp.Children().Append(et);

                muxc::Button b_init;
                b_init.Content(winrt::box_value(L"Create 3 Starter Extensions"));
                style_action_button(b_init, false);
                b_init.HorizontalAlignment(mux::HorizontalAlignment::Left);
                b_init.Click([this](auto const&, auto const&) {
                    const auto s = copy_runtime_services();
                    const int n = s.create_starter_extensions ? s.create_starter_extensions() : 0;
                    ext_action_note = "Created " + std::to_string(n) + " starter extensions.";
                    build_extensions_and_bookmarks_view();
                });
                emp.Children().Append(b_init);
                ext_list.Children().Append(emp);
            } else {
                for (std::size_t i = 0; i < exts.size(); ++i) {
                    const auto& ext = exts[i];
                    muxc::Border rw;
                    rw.Padding(mux::Thickness{18, 13, 18, 13});
                    if (i > 0u) {
                        rw.BorderBrush(brush(col_hairline));
                        rw.BorderThickness(mux::Thickness{0, 1, 0, 0});
                    }
                    muxc::Grid rg;
                    muxc::ColumnDefinition rc0, rc1;
                    rc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                    rc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                    rg.ColumnDefinitions().Append(rc0);
                    rg.ColumnDefinitions().Append(rc1);

                    muxc::StackPanel info;
                    info.Spacing(3.0);
                    muxc::TextBlock t1;
                    t1.Text(to_hstr(ext.name + "  ·  v" + ext.version + " by " + ext.author));
                    t1.FontSize(13.5);
                    t1.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                    t1.Foreground(brush(col_ink));
                    info.Children().Append(t1);

                    if (!ext.description.empty()) {
                        muxc::TextBlock t2;
                        t2.Text(to_hstr(ext.description));
                        t2.FontSize(12.5);
                        t2.TextWrapping(mux::TextWrapping::Wrap);
                        t2.Foreground(brush(col_ink_sub));
                        info.Children().Append(t2);
                    }

                    std::string perms_str = "Permissions: ";
                    if (ext.permissions.empty()) {
                        perms_str += "none";
                    } else {
                        for (std::size_t pi = 0; pi < ext.permissions.size(); ++pi) {
                            if (pi > 0u) perms_str += ", ";
                            perms_str += ext.permissions[pi];
                        }
                    }
                    muxc::TextBlock tp;
                    tp.Text(to_hstr(perms_str));
                    tp.FontSize(11.5);
                    tp.Foreground(brush(col_ink_sub));
                    info.Children().Append(tp);
                    muxc::Grid::SetColumn(info, 0);
                    rg.Children().Append(info);

                    muxc::ToggleSwitch ts;
                    muxa::AutomationProperties::SetName(ts, to_hstr(ext.name));
                    style_toggle_switch(ts);
                    ts.OnContent(winrt::box_value(L"On"));
                    ts.OffContent(winrt::box_value(L"Off"));
                    ts.MinWidth(0.0);
                    ts.VerticalAlignment(mux::VerticalAlignment::Center);
                    ts.Margin(mux::Thickness{16, 0, 0, 0});
                    ts.IsOn(ext.enabled);
                    ts.Toggled([this, id = ext.id, name = ext.name](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                        auto sw = sender.try_as<muxc::ToggleSwitch>();
                        if (!sw) return;
                        const auto s = copy_runtime_services();
                        if (s.set_extension_enabled) {
                            static_cast<void>(s.set_extension_enabled(id, sw.IsOn()));
                            if (status_text) {
                                status_text.Text(to_hstr(name + (sw.IsOn() ? " enabled." : " disabled.")));
                            }
                        }
                    });
                    muxc::Grid::SetColumn(ts, 1);
                    rg.Children().Append(ts);
                    rw.Child(rg);
                    ext_list.Children().Append(rw);
                }
            }
            ext_panel.Child(ext_list);
            sec.Children().Append(ext_panel);
            cards_host.Children().Append(sec);
        }
    }

    static muxc::Border make_betteram_logo_mark(double size) {
        muxc::Border badge;
        badge.Width(size);
        badge.Height(size);
        const double cr = std::max(4.0, size * 0.235);
        badge.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
        badge.BorderThickness(mux::Thickness{0, 0, 0, 0});

        muxm::LinearGradientBrush bg;
        bg.StartPoint(winrt::Windows::Foundation::Point{0.15f, 0.0f});
        bg.EndPoint(winrt::Windows::Foundation::Point{0.85f, 1.0f});
        muxm::GradientStop s0, s1, s2;
        s0.Offset(0.0);  s0.Color(wui::Color{255, 255, 86, 110}); // #FF566E
        s1.Offset(0.48); s1.Color(wui::Color{255, 250, 35, 59});  // #FA233B
        s2.Offset(1.0);  s2.Color(wui::Color{255, 217, 18, 47});  // #D9122F
        bg.GradientStops().Append(s0);
        bg.GradientStops().Append(s1);
        bg.GradientStops().Append(s2);
        badge.Background(bg);

        muxc::Canvas cv;
        cv.Width(512.0);
        cv.Height(512.0);
        const muxm::SolidColorBrush white_br(wui::Color{255, 255, 255, 255});

        // 1. Tilted oval notehead (cx=152, cy=348, rx=48, ry=35, rot=-18)
        // Exact vertical right-edge tangency: x=199, y=341 (zero overhang/nub!)
        mux::Shapes::Ellipse head;
        head.Width(96.0);
        head.Height(70.0);
        head.Fill(white_br);
        muxm::RotateTransform rot;
        rot.Angle(-18.0);
        rot.CenterX(48.0);
        rot.CenterY(35.0);
        head.RenderTransform(rot);
        muxc::Canvas::SetLeft(head, 104.0);
        muxc::Canvas::SetTop(head, 313.0);
        cv.Children().Append(head);

        // 2. Flush C1-tangent left stem (x=163..199, y=140..341) + sleek slanted beam + hanging right cap
        mux::Shapes::Rectangle stem;
        stem.Width(36.0);
        stem.Height(197.0);
        stem.Fill(white_br);
        muxc::Canvas::SetLeft(stem, 163.0);
        muxc::Canvas::SetTop(stem, 144.0);
        cv.Children().Append(stem);

        mux::Shapes::Ellipse tl_cap;
        tl_cap.Width(32.0);
        tl_cap.Height(32.0);
        tl_cap.Fill(white_br);
        muxc::Canvas::SetLeft(tl_cap, 163.0);
        muxc::Canvas::SetTop(tl_cap, 124.0);
        cv.Children().Append(tl_cap);

        mux::Shapes::Polygon beam;
        muxm::PointCollection pts;
        pts.Append(winrt::Windows::Foundation::Point{178.0f, 124.0f});
        pts.Append(winrt::Windows::Foundation::Point{320.0f, 97.0f});
        pts.Append(winrt::Windows::Foundation::Point{338.0f, 113.0f});
        pts.Append(winrt::Windows::Foundation::Point{338.0f, 145.0f});
        pts.Append(winrt::Windows::Foundation::Point{199.0f, 172.0f});
        pts.Append(winrt::Windows::Foundation::Point{163.0f, 178.0f});
        pts.Append(winrt::Windows::Foundation::Point{163.0f, 140.0f});
        beam.Points(pts);
        beam.Fill(white_br);
        cv.Children().Append(beam);

        mux::Shapes::Rectangle beam_cap;
        beam_cap.Width(36.0);
        beam_cap.Height(80.0);
        beam_cap.RadiusX(18.0);
        beam_cap.RadiusY(18.0);
        beam_cap.Fill(white_br);
        muxc::Canvas::SetLeft(beam_cap, 302.0);
        muxc::Canvas::SetTop(beam_cap, 108.0);
        cv.Children().Append(beam_cap);

        // 3. Signature 3 rounded vertical soundwave bars on the right
        auto add_bar = [&](double x, double y, double w, double h) {
            mux::Shapes::Rectangle r;
            r.Width(w);
            r.Height(h);
            r.RadiusX(w * 0.5);
            r.RadiusY(w * 0.5);
            r.Fill(white_br);
            muxc::Canvas::SetLeft(r, x);
            muxc::Canvas::SetTop(r, y);
            cv.Children().Append(r);
        };
        add_bar(254.0, 262.0, 28.0, 94.0);
        add_bar(304.0, 216.0, 28.0, 158.0);
        add_bar(354.0, 272.0, 28.0, 76.0);

        muxc::Viewbox vb;
        vb.Stretch(muxm::Stretch::Uniform);
        vb.Child(cv);
        badge.Child(vb);
        return badge;
    }

    void build_updates_and_about_view() {
        if (!cards_host) return;
        cards_host.Children().Clear();

        const double cr = active_card_radius();
        const auto s = copy_runtime_services();
        if (update_repo_draft.empty() && s.get_update_repo) {
            update_repo_draft = s.get_update_repo();
        }
        if (update_repo_draft.empty()) {
            update_repo_draft = std::string(betteram::win::kDefaultUpdateRepo);
        }

        // 1. Better Apple Music Version & Health Summary (borderless tonal surface)
        {
            muxc::Border card;
            card.Background(surface_fill());
            card.BorderThickness(mux::Thickness{0, 0, 0, 0});
            card.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
            card.Padding(mux::Thickness{20, 18, 20, 18});

            muxc::StackPanel body;
            body.Spacing(10.0);

            muxc::StackPanel brand_row;
            brand_row.Orientation(muxc::Orientation::Horizontal);
            brand_row.Spacing(14.0);
            brand_row.VerticalAlignment(mux::VerticalAlignment::Center);
            brand_row.Children().Append(make_betteram_logo_mark(44.0));

            muxc::StackPanel brand_txts;
            brand_txts.Spacing(2.0);
            brand_txts.VerticalAlignment(mux::VerticalAlignment::Center);

            muxc::TextBlock title;
            title.Text(to_hstr("Better Apple Music v" + std::string(betteram::win::kBetterAmCurrentVersion)));
            title.FontSize(18.0);
            title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            title.Foreground(brush(col_ink));
            brand_txts.Children().Append(title);

            muxc::TextBlock tag;
            tag.Text(L"BetterAM  ·  Open-source companion for Apple Music on Windows");
            tag.FontSize(12.0);
            tag.Foreground(brush(col_ink_sub));
            brand_txts.Children().Append(tag);

            brand_row.Children().Append(brand_txts);
            body.Children().Append(brand_row);

            muxc::TextBlock sub;
            sub.Text(L"Short name: BetterAM. Independent, open-source visual, audio DSP, karaoke, and DJ companion for Apple Music on Windows. Never modifies Apple Music MSIX files.");
            sub.FontSize(12.5);
            sub.TextWrapping(mux::TextWrapping::Wrap);
            sub.Foreground(brush(col_ink_sub));
            body.Children().Append(sub);

            const auto compat = s.get_compat_info ? s.get_compat_info() : LiveExchangeUi::CompatBadgeInfo{};
            const bool logon_ok = betteram::win::is_logon_autoregister_installed();
            const std::string info_line =
                "Apple Music: " + (compat.version_string.empty() ? std::string("Detected") : compat.version_string) +
                "  ·  Sign-in persistence: " + (logon_ok ? "Enabled" : "Not set") +
                "  ·  Data folder: %USERPROFILE%\\.betteram";
            muxc::TextBlock meta;
            meta.Text(to_hstr(info_line));
            meta.FontSize(12.0);
            meta.TextWrapping(mux::TextWrapping::Wrap);
            meta.Foreground(brush(col_ink_sub));
            body.Children().Append(meta);

            muxc::StackPanel quick_row;
            quick_row.Orientation(muxc::Orientation::Horizontal);
            quick_row.Spacing(8.0);
            quick_row.Margin(mux::Thickness{0, 4, 0, 0});

            muxc::Button btn_data;
            btn_data.Content(winrt::box_value(L"Open Data Folder"));
            style_action_button(btn_data, false);
            btn_data.Click([this](auto const&, auto const&) {
                const auto root = cb.data_root.empty() ? betteram::win::betteram_data_root() : cb.data_root;
                std::error_code ec;
                std::filesystem::create_directories(root, ec);
                ShellExecuteW(nullptr, L"open", root.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            });
            quick_row.Children().Append(btn_data);

            muxc::Button btn_setup;
            btn_setup.Content(winrt::box_value(L"Open Setup / Uninstall"));
            style_action_button(btn_setup, false);
            btn_setup.Click([this](auto const&, auto const&) {
                const auto root = cb.data_root.empty() ? betteram::win::betteram_data_root() : cb.data_root;
                const auto setup_exe = root / "bin" / "betteram-setup.exe";
                if (std::filesystem::exists(setup_exe)) {
                    ShellExecuteW(nullptr, L"open", setup_exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                } else {
                    update_status_note = "Setup executable not found in %USERPROFILE%\\.betteram\\bin.";
                    build_updates_and_about_view();
                }
            });
            quick_row.Children().Append(btn_setup);
            body.Children().Append(quick_row);

            card.Child(body);
            cards_host.Children().Append(card);
        }

        // 2. Built-in GitHub Auto-Updater (borderless tonal surface)
        {
            muxc::Border card;
            card.Background(surface_fill());
            card.BorderThickness(mux::Thickness{0, 0, 0, 0});
            card.CornerRadius(mux::CornerRadius{cr, cr, cr, cr});
            card.Padding(mux::Thickness{20, 18, 20, 18});

            muxc::StackPanel body;
            body.Spacing(10.0);

            muxc::TextBlock hdr;
            hdr.Text(L"Updates");
            hdr.FontSize(15.5);
            hdr.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            hdr.Foreground(brush(col_ink));
            body.Children().Append(hdr);

            muxc::TextBlock desc;
            desc.Text(L"Keep Better Apple Music up to date with the latest themes, features, and fixes.");
            desc.FontSize(12.5);
            desc.TextWrapping(mux::TextWrapping::Wrap);
            desc.Foreground(brush(col_ink_sub));
            body.Children().Append(desc);

            muxc::StackPanel repo_row;
            repo_row.Orientation(muxc::Orientation::Horizontal);
            repo_row.Spacing(10.0);

            muxc::Button btn_check;
            btn_check.Content(winrt::box_value(update_checking ? L"Checking..." : L"Check for Updates"));
            btn_check.IsEnabled(!update_checking && !update_installing);
            style_action_button(btn_check, true);
            btn_check.Click([this](auto const&, auto const&) {
                if (update_checking || update_installing) return;
                const auto svc = copy_runtime_services();
                if (!svc.check_for_updates) return;
                const std::string repo = std::string(betteram::win::kDefaultUpdateRepo);
                update_checking = true;
                update_status_note = "Checking for updates...";
                build_updates_and_about_view();
                auto dq = overlay_root ? overlay_root.DispatcherQueue() : nullptr;
                auto alive_ref = alive;
                std::thread([this, svc, repo, dq, alive_ref]() {
                    const auto res = svc.check_for_updates(repo);
                    if (!dq) return;
                    dq.TryEnqueue([this, alive_ref, res]() {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        update_checking = false;
                        last_update_check = res;
                        update_status_note = res.status_message;
                        if (status_text) status_text.Text(to_hstr(update_status_note));
                        if (open && active_category == "more" && more_subtab == "about") {
                            build_updates_and_about_view();
                        }
                    });
                }).detach();
            });
            repo_row.Children().Append(btn_check);

            muxc::TextBlock ver_lbl;
            ver_lbl.Text(to_hstr("Installed: v" + std::string(betteram::win::kBetterAmCurrentVersion)));
            ver_lbl.FontSize(12.5);
            ver_lbl.Foreground(brush(col_ink_sub));
            ver_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
            repo_row.Children().Append(ver_lbl);

            if (last_update_check.ok && last_update_check.update_available && !last_update_check.asset_download_url.empty()) {
                muxc::Button btn_install;
                btn_install.Content(winrt::box_value(
                    update_installing
                        ? L"Downloading & Installing..."
                        : to_hstr("Install v" + last_update_check.latest_version)));
                btn_install.IsEnabled(!update_installing && !update_checking);
                style_action_button(btn_install, true);
                btn_install.Click([this](auto const&, auto const&) {
                    if (update_installing || update_checking) return;
                    const auto svc = copy_runtime_services();
                    if (!svc.install_update) return;
                    const auto rel = last_update_check;
                    update_installing = true;
                    update_status_note = "Downloading Better Apple Music v" + rel.latest_version + "...";
                    build_updates_and_about_view();
                    auto dq = overlay_root ? overlay_root.DispatcherQueue() : nullptr;
                    auto alive_ref = alive;
                    std::thread([this, svc, rel, dq, alive_ref]() {
                        const auto res = svc.install_update(rel);
                        if (!dq) return;
                        dq.TryEnqueue([this, alive_ref, res]() {
                            if (!alive_ref->load(std::memory_order_acquire)) return;
                            update_installing = false;
                            update_status_note = res.message;
                            if (status_text) status_text.Text(to_hstr(update_status_note));
                            if (open && active_category == "more" && more_subtab == "about") {
                                build_updates_and_about_view();
                            }
                        });
                    }).detach();
                });
                repo_row.Children().Append(btn_install);
            }
            body.Children().Append(repo_row);

            if (!update_status_note.empty()) {
                muxc::TextBlock st;
                st.Text(to_hstr(update_status_note));
                st.FontSize(12.5);
                st.TextWrapping(mux::TextWrapping::Wrap);
                st.Foreground(brush(last_update_check.update_available ? col_accent : col_ink));
                body.Children().Append(st);
            }
            if (last_update_check.ok && last_update_check.update_available && !last_update_check.release_notes.empty()) {
                muxc::TextBlock notes;
                notes.Text(to_hstr(last_update_check.release_notes));
                notes.FontSize(12.0);
                notes.TextWrapping(mux::TextWrapping::Wrap);
                notes.Foreground(brush(col_ink_sub));
                body.Children().Append(notes);
            }

            card.Child(body);
            cards_host.Children().Append(card);
        }
    }

    void rebuild_cards() {
        if (!cards_host) return;
        live_card_pill_txts.clear();
        sync_meter_timer();

        // Determine effective catalog mode for the active 4-tab view
        const bool is_look = (active_category == "theme");
        const bool is_sound_effects = (active_category == "sound" && sound_subtab == "effects");
        const bool is_sound_eq = (active_category == "sound" && sound_subtab == "eq");
        const bool is_sound_studio = (active_category == "sound" && sound_subtab == "studio");
        const bool is_sound_dj = (active_category == "sound" && sound_subtab == "dj");
        const bool is_lyrics_view = (active_category == "lyrics_sing" && lyrics_subtab == "lyrics");
        const bool is_sing_view = (active_category == "lyrics_sing" && lyrics_subtab == "sing");
        const bool is_more_presets = (active_category == "more" && more_subtab == "presets");
        const bool is_more_stats = (active_category == "more" && more_subtab == "stats");
        const bool is_more_ext = (active_category == "more" && more_subtab == "extensions");
        const bool is_more_about = (active_category == "more" && more_subtab == "about");

        // Hide search box on non-searchable studio/analytics views so there is never an inactive control (R-26).
        const bool searchable_tab = (is_look || is_sound_effects || is_sound_eq || is_more_presets);
        if (search_box) {
            search_box.Visibility(searchable_tab ? mux::Visibility::Visible : mux::Visibility::Collapsed);
            if (is_look) search_box.PlaceholderText(L"Search themes...");
            else if (is_sound_effects) search_box.PlaceholderText(L"Search sound effects...");
            else if (is_sound_eq) search_box.PlaceholderText(L"Search headphones or EQ...");
            else if (is_more_presets) search_box.PlaceholderText(L"Search 1-click presets...");
        }

        if (is_sound_studio || is_sing_view) {
            build_advanced_monitor_view();
            return;
        }
        if (is_more_stats) {
            build_stats_and_social_view();
            return;
        }
        if (is_sound_dj || is_lyrics_view) {
            build_dj_lab_view();
            return;
        }
        if (is_more_ext) {
            build_extensions_and_bookmarks_view();
            return;
        }
        if (is_more_about) {
            build_updates_and_about_view();
            return;
        }
        cards_host.Children().Clear();

        // First-open clarity bar + compact utility row on Look tab (themes start right at the top!)
        if (is_look) {
            if (!welcome_dismissed) {
                const double wr = active_card_radius();
                muxc::Border welcome_bar;
                welcome_bar.Background(surface_fill());
                welcome_bar.BorderThickness(mux::Thickness{0, 0, 0, 0});
                welcome_bar.CornerRadius(mux::CornerRadius{wr, wr, wr, wr});
                welcome_bar.Padding(mux::Thickness{16, 12, 16, 12});

                muxc::Grid wg;
                muxc::ColumnDefinition wc0, wc1;
                wc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                wc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                wg.ColumnDefinitions().Append(wc0);
                wg.ColumnDefinitions().Append(wc1);
                wg.ColumnSpacing(12.0);

                muxc::TextBlock wtxt;
                wtxt.Text(L"Welcome to Better Apple Music. Pick a theme below, tune sound and EQ in Sound, or turn on floating lyrics and karaoke in Lyrics & Sing.");
                wtxt.FontSize(12.5);
                wtxt.TextWrapping(mux::TextWrapping::Wrap);
                wtxt.Foreground(brush(col_ink));
                wtxt.VerticalAlignment(mux::VerticalAlignment::Center);
                muxc::Grid::SetColumn(wtxt, 0);
                wg.Children().Append(wtxt);

                muxc::StackPanel wbtns;
                wbtns.Orientation(muxc::Orientation::Horizontal);
                wbtns.Spacing(6.0);
                wbtns.VerticalAlignment(mux::VerticalAlignment::Center);

                muxc::Button btn_try_presets;
                btn_try_presets.Content(winrt::box_value(L"1-Click Presets"));
                style_action_button(btn_try_presets, true);
                btn_try_presets.Click([this](auto const&, auto const&) {
                    welcome_dismissed = true;
                    if (cb.on_save_setting) cb.on_save_setting("ux.welcome_dismissed", "1");
                    active_category = "more";
                    more_subtab = "presets";
                    rebuild_tabs();
                    rebuild_subfilters();
                    rebuild_cards();
                });
                wbtns.Children().Append(btn_try_presets);

                muxc::Button btn_got_it;
                btn_got_it.Content(winrt::box_value(L"Got it"));
                style_quiet_button(btn_got_it, false);
                btn_got_it.Click([this](auto const&, auto const&) {
                    welcome_dismissed = true;
                    if (cb.on_save_setting) cb.on_save_setting("ux.welcome_dismissed", "1");
                    rebuild_cards();
                });
                wbtns.Children().Append(btn_got_it);

                muxc::Grid::SetColumn(wbtns, 1);
                wg.Children().Append(wbtns);
                welcome_bar.Child(wg);
                cards_host.Children().Append(welcome_bar);
            }

            muxc::Grid meta_row;
            muxc::ColumnDefinition mc0, mc1;
            mc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            mc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            meta_row.ColumnDefinitions().Append(mc0);
            meta_row.ColumnDefinitions().Append(mc1);

            muxc::StackPanel left_meta;
            left_meta.Orientation(muxc::Orientation::Horizontal);
            left_meta.Spacing(10.0);
            left_meta.VerticalAlignment(mux::VerticalAlignment::Center);

            muxc::Button btn_default_look;
            btn_default_look.Content(winrt::box_value(
                active_theme_id == "none"
                    ? L"Using Apple Music's default look"
                    : L"Use Apple Music's default look"));
            style_quiet_button(btn_default_look, active_theme_id != "none");
            btn_default_look.Padding(mux::Thickness{0, 4, 4, 4});
            btn_default_look.IsEnabled(active_theme_id != "none");
            btn_default_look.Click([this](auto const&, auto const&) {
                static_cast<void>(rehearsal.revert());
                reset_custom_accent_for_theme_switch();
                active_theme_id = "none";
                update_rehearsal_bar_ui();
                if (cb.on_clear_theme) cb.on_clear_theme();
                if (status_text) status_text.Text(L"Restored Apple Music's default appearance.");
                rebuild_cards();
            });
            left_meta.Children().Append(btn_default_look);

            if (loaded_custom_theme_count > 0u) {
                muxc::TextBlock ccount;
                ccount.Text(to_hstr("·  " + std::to_string(loaded_custom_theme_count) + " custom"));
                ccount.FontSize(12.0);
                ccount.Foreground(brush(col_ink_sub));
                ccount.VerticalAlignment(mux::VerticalAlignment::Center);
                left_meta.Children().Append(ccount);
            }
            muxc::Grid::SetColumn(left_meta, 0);
            meta_row.Children().Append(left_meta);

            muxc::StackPanel cbtns;
            cbtns.Orientation(muxc::Orientation::Horizontal);
            cbtns.Spacing(6.0);
            cbtns.VerticalAlignment(mux::VerticalAlignment::Center);

            muxc::Button btn_customize;
            btn_customize.Content(winrt::box_value(customize_drawer_open ? L"Hide Customize ▴" : L"Customize Layout & Accent ▾"));
            style_action_button(btn_customize, customize_drawer_open);
            btn_customize.Click([this](auto const&, auto const&) {
                customize_drawer_open = !customize_drawer_open;
                rebuild_cards();
            });
            cbtns.Children().Append(btn_customize);

            muxc::Grid::SetColumn(cbtns, 1);
            meta_row.Children().Append(cbtns);
            cards_host.Children().Append(meta_row);

            // Collapsible borderless Layout / Accent / Song Backdrop / Custom Themes drawer
            if (customize_drawer_open) {
                const double strip_r = active_card_radius();
                muxc::Border strip;
                strip.Background(surface_fill());
                strip.BorderThickness(mux::Thickness{0, 0, 0, 0});
                strip.CornerRadius(mux::CornerRadius{strip_r, strip_r, strip_r, strip_r});
                strip.Padding(mux::Thickness{16, 12, 16, 12});

                muxc::StackPanel strip_rows;
                strip_rows.Spacing(10.0);

                // Row A: Layout Style + Full-Window Song Backdrop toggle
                muxc::Grid row_a;
                muxc::ColumnDefinition ra0, ra1;
                ra0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                ra1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                row_a.ColumnDefinitions().Append(ra0);
                row_a.ColumnDefinitions().Append(ra1);

                muxc::StackPanel layout_wrap;
                layout_wrap.Orientation(muxc::Orientation::Horizontal);
                layout_wrap.Spacing(8.0);
                layout_wrap.VerticalAlignment(mux::VerticalAlignment::Center);

                muxc::TextBlock l_lbl;
                l_lbl.Text(L"Layout");
                l_lbl.FontSize(12.5);
                l_lbl.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                l_lbl.Foreground(brush(col_ink_sub));
                l_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
                layout_wrap.Children().Append(l_lbl);

                muxc::Border seg_track;
                seg_track.Background(brush(col_canvas));
                seg_track.BorderThickness(mux::Thickness{0, 0, 0, 0});
                seg_track.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
                seg_track.Padding(mux::Thickness{3, 3, 3, 3});
                muxc::StackPanel seg_row;
                seg_row.Orientation(muxc::Orientation::Horizontal);
                seg_row.Spacing(2.0);
                const std::pair<std::uint8_t, const wchar_t*> layout_opts[] = {
                    {0u, L"Standard"},
                    {1u, L"Cover Art"},
                    {2u, L"Cinema"},
                    {3u, L"Cosy"},
                    {4u, L"Console"},
                    {5u, L"Glass"},
                };
                for (const auto& [code, lbl] : layout_opts) {
                    const bool sel = (ux_flags.layout_style == code);
                    muxc::Button b;
                    b.Content(winrt::box_value(lbl));
                    b.Background(sel ? brush(col_accent) : muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                    b.BorderThickness(mux::Thickness{0, 0, 0, 0});
                    b.Foreground(sel ? brush(contrast_ink_on(col_accent)) : brush(col_ink_sub));
                    b.FontWeight(sel ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                     : winrt::Microsoft::UI::Text::FontWeights::Normal());
                    b.CornerRadius(mux::CornerRadius{4, 4, 4, 4});
                    b.Padding(mux::Thickness{10, 4, 10, 4});
                    b.FontSize(12.0);
                    b.Click([this, code, lbl](auto const&, auto const&) {
                        ux_flags.layout_style = code;
                        save_ux_settings();
                        notify_ux_flags_changed();
                        if (status_text) {
                            status_text.Text(to_hstr("Layout style set to " + from_hstr(lbl) + "."));
                        }
                        rebuild_cards();
                    });
                    seg_row.Children().Append(b);
                }
                seg_track.Child(seg_row);
                layout_wrap.Children().Append(seg_track);
                muxc::Grid::SetColumn(layout_wrap, 0);
                row_a.Children().Append(layout_wrap);

                muxc::StackPanel backdrop_wrap;
                backdrop_wrap.Orientation(muxc::Orientation::Horizontal);
                backdrop_wrap.Spacing(8.0);
                backdrop_wrap.VerticalAlignment(mux::VerticalAlignment::Center);
                muxc::TextBlock bd_lbl;
                bd_lbl.Text(L"Song backdrop");
                bd_lbl.FontSize(12.5);
                bd_lbl.Foreground(brush(col_ink_sub));
                bd_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
                backdrop_wrap.Children().Append(bd_lbl);

                muxc::ToggleSwitch ts_bd;
                muxa::AutomationProperties::SetName(ts_bd, L"Song backdrop");
                style_toggle_switch(ts_bd);
                ts_bd.OnContent(winrt::box_value(L"On"));
                ts_bd.OffContent(winrt::box_value(L"Off"));
                ts_bd.MinWidth(0.0);
                ts_bd.IsOn(ux_flags.artwork_backdrop);
                ts_bd.Toggled([this](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                    auto sw = sender.try_as<muxc::ToggleSwitch>();
                    if (!sw) return;
                    ux_flags.artwork_backdrop = sw.IsOn();
                    save_ux_settings();
                    notify_ux_flags_changed();
                    if (status_text) {
                        status_text.Text(ux_flags.artwork_backdrop
                            ? L"Song ambient backdrop enabled."
                            : L"Song ambient backdrop disabled.");
                    }
                });
                backdrop_wrap.Children().Append(ts_bd);
                muxc::Grid::SetColumn(backdrop_wrap, 1);
                row_a.Children().Append(backdrop_wrap);
                strip_rows.Children().Append(row_a);

                // Row B: Accent Color Selector + Custom Themes tools
                muxc::Grid row_b;
                muxc::ColumnDefinition rb0, rb1;
                rb0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                rb1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                row_b.ColumnDefinitions().Append(rb0);
                row_b.ColumnDefinitions().Append(rb1);

                muxc::StackPanel accent_row;
                accent_row.Orientation(muxc::Orientation::Horizontal);
                accent_row.Spacing(6.0);
                accent_row.VerticalAlignment(mux::VerticalAlignment::Center);

                muxc::TextBlock a_lbl;
                a_lbl.Text(L"Accent");
                a_lbl.FontSize(12.5);
                a_lbl.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                a_lbl.Foreground(brush(col_ink_sub));
                a_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
                a_lbl.Margin(mux::Thickness{0, 0, 2, 0});
                accent_row.Children().Append(a_lbl);

                auto add_acc_mode = [&](const wchar_t* lbl, bool sel, std::function<void()> fn) {
                    muxc::Button b;
                    b.Content(winrt::box_value(lbl));
                    b.Background(sel ? brush(col_elevated) : muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                    b.BorderThickness(mux::Thickness{0, 0, 0, 0});
                    b.Foreground(brush(sel ? col_ink : col_ink_sub));
                    b.FontWeight(sel ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                     : winrt::Microsoft::UI::Text::FontWeights::Normal());
                    b.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
                    b.Padding(mux::Thickness{9, 4, 9, 4});
                    b.FontSize(12.0);
                    b.Click([f = std::move(fn)](auto const&, auto const&) { f(); });
                    accent_row.Children().Append(b);
                };

                const bool is_theme_default_acc = !ux_flags.dynamic_song_accent && ux_flags.custom_accent_hex.empty();
                add_acc_mode(L"Theme Default", is_theme_default_acc, [this]() {
                    ux_flags.dynamic_song_accent = false;
                    ux_flags.custom_accent_hex.clear();
                    save_ux_settings();
                    notify_ux_flags_changed();
                    if (status_text) status_text.Text(L"Accent color set to theme default.");
                    rebuild_cards();
                });
                add_acc_mode(L"Follow Song", ux_flags.dynamic_song_accent, [this]() {
                    ux_flags.dynamic_song_accent = true;
                    ux_flags.custom_accent_hex.clear();
                    save_ux_settings();
                    notify_ux_flags_changed();
                    if (status_text) status_text.Text(L"Accent color now adapts to each song.");
                    rebuild_cards();
                });

                struct SwatchOpt {
                    const char* hex;
                    const wchar_t* name;
                    betteram::core::Rgba8 rgba;
                };
                const SwatchOpt swatches[] = {
                    {"#FA4659", L"Crimson accent", {250, 70, 89, 255}},
                    {"#4E9AF1", L"Cobalt accent", {78, 154, 241, 255}},
                    {"#34C78A", L"Emerald accent", {52, 199, 138, 255}},
                    {"#E5A93B", L"Amber accent", {229, 169, 59, 255}},
                    {"#A87FFB", L"Violet accent", {168, 127, 251, 255}},
                    {"#EC7A4A", L"Tangerine accent", {236, 122, 74, 255}},
                };
                for (const auto& sw : swatches) {
                    const bool picked = !ux_flags.dynamic_song_accent && (ux_flags.custom_accent_hex == sw.hex);
                    muxc::Button dot_btn;
                    muxa::AutomationProperties::SetName(dot_btn, sw.name);
                    dot_btn.Width(20.0);
                    dot_btn.Height(20.0);
                    dot_btn.Padding(mux::Thickness{0, 0, 0, 0});
                    dot_btn.CornerRadius(mux::CornerRadius{10, 10, 10, 10});
                    dot_btn.Background(brush(sw.rgba));
                    dot_btn.BorderBrush(picked ? brush(col_ink) : muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                    dot_btn.BorderThickness(mux::Thickness{picked ? 2.0 : 0.0, picked ? 2.0 : 0.0, picked ? 2.0 : 0.0, picked ? 2.0 : 0.0});
                    dot_btn.Click([this, hex = std::string(sw.hex)](auto const&, auto const&) {
                        ux_flags.dynamic_song_accent = false;
                        ux_flags.custom_accent_hex = hex;
                        save_ux_settings();
                        notify_ux_flags_changed();
                        if (status_text) status_text.Text(to_hstr("Accent color set to " + hex + "."));
                        rebuild_cards();
                    });
                    accent_row.Children().Append(dot_btn);
                }
                muxc::Grid::SetColumn(accent_row, 0);
                row_b.Children().Append(accent_row);

                muxc::StackPanel custom_tools;
                custom_tools.Orientation(muxc::Orientation::Horizontal);
                custom_tools.Spacing(4.0);
                custom_tools.VerticalAlignment(mux::VerticalAlignment::Center);

                muxc::Button btn_studio_toggle;
                btn_studio_toggle.Content(winrt::box_value(theme_studio_open ? L"Close Studio" : L"Theme Studio"));
                style_quiet_button(btn_studio_toggle, theme_studio_open);
                btn_studio_toggle.Click([this](auto const&, auto const&) {
                    theme_studio_open = !theme_studio_open;
                    rebuild_cards();
                });
                custom_tools.Children().Append(btn_studio_toggle);

                muxc::Button btn_open_dir;
                btn_open_dir.Content(winrt::box_value(L"Themes Folder"));
                style_quiet_button(btn_open_dir, false);
                btn_open_dir.Click([this](auto const&, auto const&) {
                    const auto dir = betteram::core::default_user_themes_dir();
                    std::error_code ec;
                    std::filesystem::create_directories(dir, ec);
                    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    if (status_text) {
                        status_text.Text(L"Opened custom themes folder in File Explorer.");
                    }
                });
                custom_tools.Children().Append(btn_open_dir);

                muxc::Button btn_reload;
                btn_reload.Content(winrt::box_value(L"Reload"));
                style_quiet_button(btn_reload, false);
                btn_reload.Click([this](auto const&, auto const&) {
                    reload_custom_themes(true);
                    if (status_text) {
                        status_text.Text(to_hstr(
                            "Reloaded custom themes (" + std::to_string(loaded_custom_theme_count) + " found)."));
                    }
                    rebuild_subfilters();
                    rebuild_cards();
                });
                custom_tools.Children().Append(btn_reload);

                muxc::Grid::SetColumn(custom_tools, 1);
                row_b.Children().Append(custom_tools);
                strip_rows.Children().Append(row_b);

                strip.Child(strip_rows);
                cards_host.Children().Append(strip);
            }

            // Collapsible Zero-Code Visual Theme Studio Drawer
            if (customize_drawer_open && theme_studio_open) {
                const double sr = active_card_radius();
                muxc::Border studio_card;
                studio_card.Background(surface_fill());
                studio_card.BorderThickness(mux::Thickness{0, 0, 0, 0});
                studio_card.CornerRadius(mux::CornerRadius{sr, sr, sr, sr});
                studio_card.Padding(mux::Thickness{16, 14, 16, 14});

                muxc::StackPanel sb;
                sb.Spacing(10.0);

                muxc::TextBlock st_title;
                st_title.Text(L"Visual Theme Studio");
                st_title.FontSize(14.5);
                st_title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                st_title.Foreground(brush(col_ink));
                sb.Children().Append(st_title);

                muxc::TextBlock st_desc;
                st_desc.Text(L"Build and save a shareable custom theme without writing CSS. Saved files appear immediately in Custom themes and auto-reload on edits.");
                st_desc.FontSize(12.5);
                st_desc.TextWrapping(mux::TextWrapping::Wrap);
                st_desc.Foreground(brush(col_ink_sub));
                sb.Children().Append(st_desc);

                muxc::StackPanel row1;
                row1.Orientation(muxc::Orientation::Horizontal);
                row1.Spacing(8.0);

                muxc::TextBox tb_name;
                muxa::AutomationProperties::SetName(tb_name, L"Custom theme name");
                tb_name.PlaceholderText(L"Theme name...");
                tb_name.Text(to_hstr(studio_draft_name));
                tb_name.Width(220.0);
                tb_name.Background(brush(col_canvas));
                tb_name.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                tb_name.BorderThickness(mux::Thickness{0, 0, 0, 0});
                tb_name.Foreground(brush(col_ink));
                tb_name.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
                tb_name.TextChanged([this](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                    if (auto tb = sender.try_as<muxc::TextBox>()) studio_draft_name = from_hstr(tb.Text());
                });
                row1.Children().Append(tb_name);

                muxc::TextBox tb_acc;
                muxa::AutomationProperties::SetName(tb_acc, L"Accent hex color");
                tb_acc.PlaceholderText(L"#FA4659");
                tb_acc.Text(to_hstr(studio_draft_accent));
                tb_acc.Width(110.0);
                tb_acc.Background(brush(col_canvas));
                tb_acc.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                tb_acc.BorderThickness(mux::Thickness{0, 0, 0, 0});
                tb_acc.Foreground(brush(col_ink));
                tb_acc.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
                tb_acc.TextChanged([this](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                    if (auto tb = sender.try_as<muxc::TextBox>()) studio_draft_accent = from_hstr(tb.Text());
                });
                row1.Children().Append(tb_acc);

                struct BasePreset {
                    int id;
                    const wchar_t* label;
                    bool light;
                    betteram::core::Rgba8 canvas;
                    betteram::core::Rgba8 surface;
                    betteram::core::Rgba8 elevated;
                };
                const BasePreset bases[] = {
                    {0, L"Midnight", false, {12, 15, 22, 255}, {20, 25, 36, 255}, {30, 38, 54, 255}},
                    {1, L"Obsidian", false, {6, 7, 9, 255}, {15, 17, 21, 255}, {26, 29, 36, 255}},
                    {2, L"Warm Paper", true, {247, 243, 236, 255}, {239, 234, 224, 255}, {252, 250, 245, 255}},
                    {3, L"Slate Studio", false, {20, 22, 25, 255}, {30, 33, 38, 255}, {42, 46, 54, 255}},
                };
                for (const auto& bp : bases) {
                    muxc::Button b;
                    b.Content(winrt::box_value(bp.label));
                    style_action_button(b, studio_base_preset == bp.id);
                    b.Click([this, id = bp.id, light = bp.light](auto const&, auto const&) {
                        studio_base_preset = id;
                        studio_draft_light = light;
                        rebuild_cards();
                    });
                    row1.Children().Append(b);
                }
                sb.Children().Append(row1);

                muxc::StackPanel row2;
                row2.Orientation(muxc::Orientation::Horizontal);
                row2.Spacing(8.0);

                muxc::Button btn_save_theme;
                btn_save_theme.Content(winrt::box_value(L"Save & Apply Theme"));
                style_action_button(btn_save_theme, true);
                btn_save_theme.Click([this, bases](auto const&, auto const&) {
                    const int idx = std::clamp(studio_base_preset, 0, 3);
                    const auto& bp = bases[idx];
                    betteram::core::Rgba8 acc = col_accent;
                    std::string hex = studio_draft_accent;
                    if (!hex.empty() && hex.front() == '#') hex.erase(hex.begin());
                    if (hex.size() == 6u) {
                        try {
                            acc.r = static_cast<std::uint8_t>(std::stoul(hex.substr(0, 2), nullptr, 16));
                            acc.g = static_cast<std::uint8_t>(std::stoul(hex.substr(2, 2), nullptr, 16));
                            acc.b = static_cast<std::uint8_t>(std::stoul(hex.substr(4, 2), nullptr, 16));
                            acc.a = 255u;
                        } catch (...) {}
                    }
                    const auto scheme = bp.light ? betteram::core::ColorScheme::Light : betteram::core::ColorScheme::Dark;
                    const auto res = betteram::core::save_custom_theme_json(
                        betteram::core::default_user_themes_dir(),
                        studio_draft_name,
                        "Authored in BetterAM Visual Theme Studio.",
                        scheme,
                        bp.canvas,
                        bp.surface,
                        bp.elevated,
                        acc);
                    if (res.ok) {
                        reload_custom_themes(true);
                        active_theme_id = res.preview.spec.id;
                        active_scheme = scheme;
                        ux_flags.dynamic_song_accent = false;
                        ux_flags.custom_accent_hex.clear();
                        save_ux_settings();
                        notify_ux_flags_changed();
                        if (cb.on_apply_theme) cb.on_apply_theme(active_theme_id, scheme);
                        if (status_text) {
                            status_text.Text(to_hstr("Saved and applied " + studio_draft_name + " (" + res.created_path.filename().string() + ")."));
                        }
                        theme_studio_open = false;
                    } else if (status_text) {
                        status_text.Text(to_hstr("Could not save theme: " + res.error));
                    }
                    rebuild_subfilters();
                    rebuild_cards();
                });
                row2.Children().Append(btn_save_theme);
                sb.Children().Append(row2);

                studio_card.Child(sb);
                cards_host.Children().Append(studio_card);
            }
        }

        // Calm intro + link to 10-Band EQ Studio on EQ & Headphones view
        if (is_sound_eq) {
            muxc::Grid audio_intro;
            muxc::ColumnDefinition ac0, ac1;
            ac0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            ac1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            audio_intro.ColumnDefinitions().Append(ac0);
            audio_intro.ColumnDefinitions().Append(ac1);

            muxc::TextBlock a_sub;
            a_sub.Text(L"Pick a headphone or sound profile below. Only one profile is active at a time.");
            a_sub.FontSize(12.5);
            a_sub.Foreground(brush(col_ink_sub));
            a_sub.VerticalAlignment(mux::VerticalAlignment::Center);
            muxc::Grid::SetColumn(a_sub, 0);
            audio_intro.Children().Append(a_sub);

            muxc::Button btn_studio;
            btn_studio.Content(winrt::box_value(L"Open 10-Band EQ"));
            style_quiet_button(btn_studio, true);
            btn_studio.Click([this](auto const&, auto const&) {
                sound_subtab = "studio";
                rebuild_subfilters();
                rebuild_cards();
            });
            muxc::Grid::SetColumn(btn_studio, 1);
            audio_intro.Children().Append(btn_studio);
            cards_host.Children().Append(audio_intro);
        }

        const std::string target_cat =
            is_look ? "theme"
            : is_sound_effects ? "feature"
            : is_sound_eq ? "audio"
            : "bundle";

        const std::string q = to_lower(search_query);
        std::vector<const ExchangeCatalogItem*> matched;
        if (cb.on_read_setting) {
            if (auto v = cb.on_read_setting("automix.style")) {
                automix_style = parse_automix_style_setting(*v);
            }
            if (auto v = cb.on_read_setting("automix.blend_sec")) {
                try { automix_blend_sec = std::clamp(std::stof(*v), 3.0f, 12.0f); } catch (...) {}
            }
        }
        for (const auto& item : catalog) {
            if (item.category != target_cat) continue;
            // Visual/lyric controls live cleanly inside Lyrics & Sing instead of cluttering Sound Effects!
            if (is_sound_effects && item.group == "Layout, Lyrics & Motion") continue;
            if (is_look && active_theme_group != "All" && item.group != active_theme_group) {
                continue;
            }
            if (!q.empty()) {
                const std::string hay = to_lower(
                    item.name + " " + item.description + " " + item.kind_label + " " + item.group + " " + item.tag);
                if (hay.find(q) == std::string::npos) continue;
            }
            matched.push_back(&item);
        }

        if (matched.empty()) {
            muxc::StackPanel empty_box;
            empty_box.Spacing(10.0);
            empty_box.Margin(mux::Thickness{0, 28, 0, 28});

            muxc::TextBlock empty;
            if (!q.empty()) {
                empty.Text(to_hstr("No matches for \"" + search_query + "\" in this tab."));
            } else {
                empty.Text(L"Nothing to show in this filter.");
            }
            empty.FontSize(13.5);
            empty.Foreground(brush(col_ink_sub));
            empty_box.Children().Append(empty);

            muxc::Button btn_reset_filter;
            btn_reset_filter.Content(winrt::box_value(!q.empty() ? L"Clear search" : L"Show all"));
            style_action_button(btn_reset_filter, false);
            btn_reset_filter.HorizontalAlignment(mux::HorizontalAlignment::Left);
            btn_reset_filter.Click([this, has_q = !q.empty()](auto const&, auto const&) {
                if (has_q && search_box) {
                    search_box.Text(L"");
                    search_query.clear();
                } else {
                    active_theme_group = "All";
                }
                rebuild_subfilters();
                rebuild_cards();
            });
            empty_box.Children().Append(btn_reset_filter);
            cards_host.Children().Append(empty_box);
            return;
        }

        if (is_sound_effects) {
            append_grouped_settings_list(matched, [](const ExchangeCatalogItem& it) -> std::string {
                if (it.id == "silent-start-fix") return "Essential Fix";
                return it.group.empty() ? "General" : it.group;
            });
            return;
        }

        if (is_sound_eq) {
            append_grouped_settings_list(matched, [](const ExchangeCatalogItem& it) -> std::string {
                if (it.kind_label == "Sound Profile" || it.kind_label == "Speaker Profile") {
                    return "Sound & Speaker Profiles";
                }
                return "Headphone & IEM Profiles";
            });
            return;
        }

        const std::size_t cols = is_more_presets ? 2u : desired_columns();
        last_layout_cols = cols;

        for (std::size_t i = 0; i < matched.size(); i += cols) {
            muxc::Grid row;
            row.ColumnSpacing(16.0);
            for (std::size_t c = 0; c < cols; ++c) {
                muxc::ColumnDefinition cd;
                cd.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                row.ColumnDefinitions().Append(cd);
            }
            for (std::size_t c = 0; c < cols && (i + c) < matched.size(); ++c) {
                auto card = build_card(*matched[i + c]);
                muxc::Grid::SetColumn(card.as<mux::FrameworkElement>(), static_cast<int>(c));
                row.Children().Append(card);
            }
            cards_host.Children().Append(row);
        }
    }

    void rebuild_subfilters() {
        if (!subfilter_scroll || !subfilter_panel) return;
        subfilter_panel.Children().Clear();
        subfilter_scroll.Visibility(mux::Visibility::Visible);

        // Quiet borderless tonal sub-navigation strip
        auto add_pill = [&](const std::string& label, bool selected, std::function<void()> on_click) {
            muxc::Button b;
            b.Content(winrt::box_value(to_hstr(label)));
            b.Background(selected ? brush(col_elevated) : muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            b.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            b.BorderThickness(mux::Thickness{0, 0, 0, 0});
            b.Foreground(brush(selected ? col_ink : col_ink_sub));
            b.FontWeight(selected ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                  : winrt::Microsoft::UI::Text::FontWeights::Normal());
            b.Padding(mux::Thickness{11, 4, 11, 4});
            const double pr = std::clamp(active_card_radius() * 0.6, 3.0, 8.0);
            b.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
            b.FontSize(12.0);
            b.Click([fn = std::move(on_click)](auto const&, auto const&) { fn(); });
            subfilter_panel.Children().Append(b);
        };

        if (active_category == "theme") {
            std::vector<std::string> groups;
            for (const auto& item : catalog) {
                if (item.category == "theme" && !item.group.empty()) {
                    if (std::find(groups.begin(), groups.end(), item.group) == groups.end()) {
                        groups.push_back(item.group);
                    }
                }
            }
            add_pill("All", active_theme_group == "All", [this]() {
                active_theme_group = "All";
                rebuild_subfilters();
                rebuild_cards();
            });
            for (const auto& g : groups) {
                add_pill(g, active_theme_group == g, [this, g]() {
                    active_theme_group = g;
                    rebuild_subfilters();
                    rebuild_cards();
                });
            }
            return;
        }

        if (active_category == "sound") {
            const std::vector<std::pair<std::string, std::string>> opts = {
                {"effects", "Effects & Playback"},
                {"eq", "EQ & Headphones"},
                {"studio", "10-Band EQ & Studio"},
                {"dj", "DJ & Recorder"},
            };
            for (const auto& [k, lbl] : opts) {
                add_pill(lbl, sound_subtab == k, [this, k]() {
                    sound_subtab = k;
                    rebuild_subfilters();
                    rebuild_cards();
                });
            }
            return;
        }

        if (active_category == "lyrics_sing") {
            const std::vector<std::pair<std::string, std::string>> opts = {
                {"lyrics", "Lyrics & Visuals"},
                {"sing", "Karaoke & Sing"},
            };
            for (const auto& [k, lbl] : opts) {
                add_pill(lbl, lyrics_subtab == k, [this, k]() {
                    lyrics_subtab = k;
                    rebuild_subfilters();
                    rebuild_cards();
                });
            }
            return;
        }

        // active_category == "more"
        const std::vector<std::pair<std::string, std::string>> more_opts = {
            {"presets", "1-Click Presets"},
            {"stats", "Stats & Social"},
            {"extensions", "Bookmarks & Extensions"},
            {"about", "Updates & About"},
        };
        for (const auto& [k, lbl] : more_opts) {
            add_pill(lbl, more_subtab == k, [this, k]() {
                more_subtab = k;
                rebuild_subfilters();
                rebuild_cards();
            });
        }
    }

    void refresh_localized_chrome() {
        const auto& i18n = betteram::core::LocalizationManager::instance();
        const std::string cur_lang = i18n.current_language();
        if (header_title) {
            header_title.Text(to_hstr(cur_lang == "en" ? "Better Apple Music" : i18n.tr("app.title", "Better Apple Music")));
        }
        if (btn_stock) {
            btn_stock.Content(winrt::box_value(to_hstr(
                cur_lang == "en" ? "Reset" : i18n.tr("btn.reset", "Reset"))));
        }
        if (btn_lang_picker) {
            btn_lang_picker.Content(winrt::box_value(to_hstr(short_lang_badge(cur_lang) + " ▾")));
        }
        if (overlay_root) {
            overlay_root.FlowDirection(i18n.is_rtl() ? mux::FlowDirection::RightToLeft : mux::FlowDirection::LeftToRight);
        }
    }

    void rebuild_tabs() {
        if (!tabs_panel) return;
        tabs_panel.Children().Clear();

        const auto& i18n = betteram::core::LocalizationManager::instance();
        const bool is_en = (i18n.current_language() == "en");
        const std::vector<std::pair<std::string, std::string>> cats = {
            {"theme", is_en ? std::string("Look") : i18n.tr("tab.themes", "Look")},
            {"sound", is_en ? std::string("Sound") : i18n.tr("tab.eq", "Sound")},
            {"lyrics_sing", is_en ? std::string("Lyrics & Sing") : i18n.tr("sec.desktop_lyrics", "Lyrics & Sing")},
            {"more", is_en ? std::string("More") : i18n.tr("tab.bundles", "More")},
        };

        // Calm native underline tab bar (inspired by Ampify's settings tabs: zero boxed borders, zero clipped counts)
        for (const auto& [key, label] : cats) {
            const bool selected = (key == active_category);
            muxc::StackPanel tab_content;
            tab_content.Spacing(8.0);

            muxc::TextBlock lbl;
            lbl.Text(to_hstr(label));
            lbl.FontSize(13.5);
            lbl.FontWeight(selected ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                    : winrt::Microsoft::UI::Text::FontWeights::Normal());
            lbl.Foreground(brush(selected ? col_ink : col_ink_sub));
            tab_content.Children().Append(lbl);

            muxc::Border underline;
            underline.Height(2.0);
            underline.CornerRadius(mux::CornerRadius{1, 1, 1, 1});
            underline.Background(selected ? brush(col_accent) : muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            tab_content.Children().Append(underline);

            muxc::Button b;
            muxa::AutomationProperties::SetName(b, to_hstr(label));
            b.Content(tab_content);
            b.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            b.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            b.BorderThickness(mux::Thickness{0, 0, 0, 0});
            b.Padding(mux::Thickness{4, 6, 4, 0});
            b.CornerRadius(mux::CornerRadius{4, 4, 0, 0});
            b.Click([this, k = key](auto const&, auto const&) {
                active_category = k;
                rebuild_tabs();
                rebuild_subfilters();
                rebuild_cards();
            });
            tabs_panel.Children().Append(b);
        }
    }

    void build_overlay_surface(
        const muxc::Panel& content_host,
        int target_row = 0,
        int target_col = 0,
        int target_row_span = 1,
        int target_col_span = 1,
        double top_clearance = 0.0,
        bool match_single_cell = false) {
        overlay_root = muxc::Border();
        overlay_root.Name(L"BETTERAM_ExchangeOverlay");
        overlay_root.Background(brush(col_canvas));
        overlay_root.Visibility(mux::Visibility::Collapsed);
        overlay_root.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
        overlay_root.VerticalAlignment(mux::VerticalAlignment::Stretch);
        overlay_root.Margin(mux::Thickness{0, top_clearance, 0, 0});
        // ZIndex 50: cleanly above ContentSplitView (0), Side HUD Tray (15), and Studio Info Card (30),
        // while staying cleanly BELOW TransportBar (60) so the Floating Pill / Bottom Dock floats
        // seamlessly OVER BetterAM Exchange (just like over Apple Music pages), and below Cinema (150),
        // Sing Popover (165), and Toast Banner (180).
        muxc::Canvas::SetZIndex(overlay_root, 50);

        overlay_stock_row = target_row;
        overlay_stock_col = target_col;
        overlay_stock_row_span = std::max(1, target_row_span);
        overlay_stock_col_span = std::max(1, target_col_span);
        overlay_stock_top_clearance = top_clearance;
        overlay_match_single_cell = match_single_cell;

        if (auto host_grid = content_host.try_as<muxc::Grid>()) {
            if (match_single_cell) {
                muxc::Grid::SetRow(overlay_root, target_row);
                muxc::Grid::SetColumn(overlay_root, target_col);
                if (target_row_span > 1) muxc::Grid::SetRowSpan(overlay_root, target_row_span);
                if (target_col_span > 1) muxc::Grid::SetColumnSpan(overlay_root, target_col_span);
            } else {
                const auto rows = host_grid.RowDefinitions().Size();
                const auto cols = host_grid.ColumnDefinitions().Size();
                if (rows > 1) muxc::Grid::SetRowSpan(overlay_root, static_cast<int>(rows));
                if (cols > 1) muxc::Grid::SetColumnSpan(overlay_root, static_cast<int>(cols));
            }
        }

        muxc::Grid root_grid;
        muxc::RowDefinition r_rehearsal, r_header, r_scroll;
        r_rehearsal.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
        r_header.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
        r_scroll.Height(mux::GridLength{1.0, mux::GridUnitType::Star});
        root_grid.RowDefinitions().Append(r_rehearsal);
        root_grid.RowDefinitions().Append(r_header);
        root_grid.RowDefinitions().Append(r_scroll);

        // 1. Live 30s Preview Bar (borderless elevated tonal strip, hidden unless previewing)
        rehearsal_bar = muxc::Border();
        rehearsal_bar.Background(brush(col_elevated));
        rehearsal_bar.BorderThickness(mux::Thickness{0, 0, 0, 0});
        rehearsal_bar.Padding(mux::Thickness{32, 10, 32, 10});
        rehearsal_bar.Visibility(mux::Visibility::Collapsed);

        muxc::Grid rbar_grid;
        muxc::ColumnDefinition rc0, rc1;
        rc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        rc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        rbar_grid.ColumnDefinitions().Append(rc0);
        rbar_grid.ColumnDefinitions().Append(rc1);

        rehearsal_text = muxc::TextBlock();
        rehearsal_text.VerticalAlignment(mux::VerticalAlignment::Center);
        rehearsal_text.Foreground(brush(col_ink));
        muxc::Grid::SetColumn(rehearsal_text, 0);
        rbar_grid.Children().Append(rehearsal_text);

        muxc::StackPanel rbar_btns;
        rbar_btns.Orientation(muxc::Orientation::Horizontal);
        rbar_btns.Spacing(8.0);
        btn_keep = muxc::Button();
        btn_keep.Content(winrt::box_value(L"Keep"));
        btn_keep.Click([this](auto const&, auto const&) {
            const auto committed = rehearsal.commit();
            active_theme_id = committed.theme_id;
            update_rehearsal_bar_ui();
            if (status_text) status_text.Text(to_hstr("Saved " + rehearsal_label + "."));
        });
        btn_revert = muxc::Button();
        btn_revert.Content(winrt::box_value(L"Undo"));
        btn_revert.Click([this](auto const&, auto const&) {
            const auto prev = rehearsal.revert();
            update_rehearsal_bar_ui();
            if (prev.theme_id == "none" || prev.theme_id.empty()) {
                if (cb.on_clear_theme) cb.on_clear_theme();
            } else if (cb.on_apply_theme) {
                cb.on_apply_theme(prev.theme_id, pre_rehearsal_scheme);
            }
            if (status_text) status_text.Text(L"Reverted back to your previous theme.");
        });
        rbar_btns.Children().Append(btn_keep);
        rbar_btns.Children().Append(btn_revert);
        muxc::Grid::SetColumn(rbar_btns, 1);
        rbar_grid.Children().Append(rbar_btns);
        rehearsal_bar.Child(rbar_grid);
        muxc::Grid::SetRow(rehearsal_bar, 0);
        root_grid.Children().Append(rehearsal_bar);

        // 2. Calm Header + Inline Search + Clean Underline Tab Bar
        muxc::StackPanel header;
        header.Padding(mux::Thickness{32, 22, 32, 10});
        header.Spacing(14.0);

        muxc::Grid top_row;
        muxc::ColumnDefinition tc0, tc1;
        tc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
        tc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
        top_row.ColumnDefinitions().Append(tc0);
        top_row.ColumnDefinitions().Append(tc1);

        muxc::StackPanel title_block;
        title_block.Spacing(3.0);

        muxc::StackPanel title_brand_row;
        title_brand_row.Orientation(muxc::Orientation::Horizontal);
        title_brand_row.Spacing(11.0);
        title_brand_row.VerticalAlignment(mux::VerticalAlignment::Center);
        auto hdr_logo = make_betteram_logo_mark(28.0);
        hdr_logo.VerticalAlignment(mux::VerticalAlignment::Center);
        title_brand_row.Children().Append(hdr_logo);

        header_title = muxc::TextBlock();
        header_title.Text(L"Better Apple Music");
        header_title.FontSize(26.0);
        header_title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        header_title.Foreground(brush(col_ink));
        header_title.VerticalAlignment(mux::VerticalAlignment::Center);
        title_brand_row.Children().Append(header_title);
        title_block.Children().Append(title_brand_row);

        status_text = muxc::TextBlock();
        status_text.Text(to_hstr(status_banner_text));
        status_text.FontSize(13.0);
        status_text.Foreground(brush(col_ink_sub));
        title_block.Children().Append(status_text);
        muxc::Grid::SetColumn(title_block, 0);
        top_row.Children().Append(title_block);

        muxc::StackPanel header_right;
        header_right.Orientation(muxc::Orientation::Horizontal);
        header_right.Spacing(8.0);
        header_right.VerticalAlignment(mux::VerticalAlignment::Center);

        search_box = muxc::TextBox();
        muxa::AutomationProperties::SetName(search_box, L"Search Better Apple Music");
        search_box.PlaceholderText(L"Search themes...");
        search_box.Width(250.0);
        search_box.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
        search_box.TextChanged([this](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
            if (auto tb = sender.try_as<muxc::TextBox>()) {
                search_query = from_hstr(tb.Text());
                rebuild_cards();
            }
        });
        header_right.Children().Append(search_box);

        // Compact 11-Language Picker (EN | AR | ES | FR | DE | PT | IT | RU | JA | KO | ZH)
        btn_lang_picker = muxc::Button();
        muxa::AutomationProperties::SetName(btn_lang_picker, L"Interface language");
        btn_lang_picker.Content(winrt::box_value(to_hstr(
            short_lang_badge(betteram::core::LocalizationManager::instance().current_language()) + " ▾")));
        btn_lang_picker.VerticalAlignment(mux::VerticalAlignment::Center);
        {
            muxc::MenuFlyout lang_flyout;
            for (const auto& lang : betteram::core::LocalizationManager::instance().available_languages()) {
                muxc::MenuFlyoutItem mi;
                mi.Text(to_hstr(short_lang_badge(lang.code) + "  ·  " + lang.native_name));
                mi.Click([this, code = lang.code](auto const&, auto const&) {
                    static_cast<void>(betteram::core::LocalizationManager::instance().set_language(code));
                    const auto svc = copy_runtime_services();
                    if (svc.set_ui_language) {
                        svc.set_ui_language(code);
                    }
                    refresh_localized_chrome();
                    rebuild_tabs();
                    rebuild_subfilters();
                    rebuild_cards();
                });
                lang_flyout.Items().Append(mi);
            }
            btn_lang_picker.Flyout(lang_flyout);
        }
        header_right.Children().Append(btn_lang_picker);

        btn_stock = muxc::Button();
        btn_stock.Content(winrt::box_value(L"Reset"));
        btn_stock.VerticalAlignment(mux::VerticalAlignment::Center);
        btn_stock.Click([this](auto const&, auto const&) {
            static_cast<void>(rehearsal.revert());
            reset_custom_accent_for_theme_switch();
            active_theme_id = "none";
            update_rehearsal_bar_ui();
            if (cb.on_clear_theme) cb.on_clear_theme();
            if (status_text) status_text.Text(L"Restored Apple Music's default appearance.");
            rebuild_cards();
        });
        header_right.Children().Append(btn_stock);

        muxc::Grid::SetColumn(header_right, 1);
        top_row.Children().Append(header_right);
        header.Children().Append(top_row);

        // Full-width calm underline tab bar with a clean 1px bottom hairline divider
        tab_bar_border = muxc::Border();
        tab_bar_border.BorderBrush(brush(col_hairline));
        tab_bar_border.BorderThickness(mux::Thickness{0, 0, 0, 1});

        muxc::ScrollViewer tabs_scroll;
        tabs_scroll.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Auto);
        tabs_scroll.VerticalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
        tabs_panel = muxc::StackPanel();
        tabs_panel.Orientation(muxc::Orientation::Horizontal);
        tabs_panel.Spacing(18.0);
        tabs_scroll.Content(tabs_panel);
        tab_bar_border.Child(tabs_scroll);
        header.Children().Append(tab_bar_border);

        // Compact quiet subfilter row (visible on Themes and Features tabs)
        subfilter_scroll = muxc::ScrollViewer();
        subfilter_scroll.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Hidden);
        subfilter_scroll.VerticalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
        subfilter_scroll.Visibility(mux::Visibility::Collapsed);
        subfilter_panel = muxc::StackPanel();
        subfilter_panel.Orientation(muxc::Orientation::Horizontal);
        subfilter_panel.Spacing(4.0);
        subfilter_scroll.Content(subfilter_panel);
        header.Children().Append(subfilter_scroll);

        muxc::Grid::SetRow(header, 1);
        root_grid.Children().Append(header);

        // 3. Scrollable Gallery Cards
        muxc::ScrollViewer body_scroll;
        body_scroll.VerticalScrollBarVisibility(muxc::ScrollBarVisibility::Auto);
        cards_host = muxc::StackPanel();
        cards_host.Padding(mux::Thickness{32, 4, 32, 36});
        cards_host.Spacing(16.0);
        body_scroll.Content(cards_host);
        muxc::Grid::SetRow(body_scroll, 2);
        root_grid.Children().Append(body_scroll);

        overlay_root.Child(root_grid);
        last_layout_width = content_host.ActualWidth();
        overlay_root.SizeChanged([this](auto const&, mux::SizeChangedEventArgs const& e) {
            last_layout_width = e.NewSize().Width;
            if (open && desired_columns() != last_layout_cols) {
                rebuild_cards();
            }
        });
        content_host.Children().Append(overlay_root);

        sync_overlay_playbar_layout();
        sync_static_chrome_colors();
        refresh_localized_chrome();
        rebuild_tabs();
        rebuild_subfilters();
        rebuild_cards();
    }

    void sync_overlay_playbar_layout() {
        if (!overlay_root) return;
        try {
            const std::uint8_t pos = ux_flags.playbar_position;
            muxc::Canvas::SetZIndex(overlay_root, 50);

            auto parent_grid = muxm::VisualTreeHelper::GetParent(overlay_root).try_as<muxc::Grid>();
            if (pos == 1u || pos == 2u) {
                // Bottom Dock / Floating Pill: span 100% of host rows edge-to-edge (0 top/bottom margin)
                // so Apple Music's playlist NEVER peeks out underneath BetterAM Exchange, while TransportBar
                // (ZIndex 60) floats cleanly over BetterAM Exchange.
                overlay_root.Margin(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                if (parent_grid) {
                    const auto rows = parent_grid.RowDefinitions().Size();
                    if (rows >= 2u) {
                        muxc::Grid::SetRow(overlay_root, 0);
                        muxc::Grid::SetRowSpan(overlay_root, static_cast<int>(rows));
                    }
                }
                if (cards_host) {
                    cards_host.Padding(mux::Thickness{32.0, 4.0, 32.0, (pos == 2u) ? 112.0 : 92.0});
                }
            } else {
                // Stock Top Bar: sit cleanly below TransportBar with stock row/clearance
                overlay_root.Margin(mux::Thickness{0.0, overlay_stock_top_clearance, 0.0, 0.0});
                if (parent_grid && overlay_match_single_cell) {
                    muxc::Grid::SetRow(overlay_root, overlay_stock_row);
                    muxc::Grid::SetRowSpan(overlay_root, std::max(1, overlay_stock_row_span));
                }
                if (cards_host) {
                    cards_host.Padding(mux::Thickness{32.0, 4.0, 32.0, 36.0});
                }
            }
        } catch (...) {}
    }
};

void LiveExchangeUi::set_runtime_services(RuntimeServices services) {
    std::scoped_lock lk(g_services_mu);
    g_services = std::move(services);
}

void LiveExchangeUi::clear_runtime_services() {
    std::scoped_lock lk(g_services_mu);
    g_services = RuntimeServices{};
}

LiveExchangeUi::RuntimeServices LiveExchangeUi::get_runtime_services() {
    return copy_runtime_services();
}

LiveExchangeUi::LiveExchangeUi(Callbacks callbacks)
    : impl_(std::make_unique<Impl>(std::move(callbacks))) {}

LiveExchangeUi::~LiveExchangeUi() = default;

bool LiveExchangeUi::attach_to_visual_tree(const mux::FrameworkElement& root) {
    if (impl_->attached || !root) return impl_->attached;

    muxc::Panel content_panel{nullptr};
    int target_row = 0;
    int target_col = 0;
    int target_row_span = 1;
    int target_col_span = 1;
    double top_clearance = 0.0;
    bool match_single_cell = false;

    if (auto split = find_named_element(root, L"ContentSplitView")) {
        if (auto parent = muxm::VisualTreeHelper::GetParent(split)) {
            if (auto p = parent.try_as<muxc::Panel>()) {
                content_panel = p;
                target_row = muxc::Grid::GetRow(split);
                target_col = muxc::Grid::GetColumn(split);
                target_row_span = muxc::Grid::GetRowSpan(split);
                target_col_span = muxc::Grid::GetColumnSpan(split);
                match_single_cell = true;
                if (auto tbar = find_named_element(p, L"TransportBar")) {
                    if (muxc::Grid::GetRow(tbar) == target_row) {
                        const double th = tbar.ActualHeight();
                        top_clearance = (th > 20.0 && th < 140.0) ? th : 64.0;
                    }
                }
            }
        }
    }
    if (!content_panel) {
        if (auto content_frame = find_named_element(root, L"ContentFrame")) {
            if (auto parent = muxm::VisualTreeHelper::GetParent(content_frame)) {
                content_panel = parent.try_as<muxc::Panel>();
            }
        }
    }
    if (!content_panel) {
        if (impl_->cb.on_log) impl_->cb.on_log("Exchange UI: ContentSplitView / ContentFrame host panel not found yet.");
        return false;
    }

    impl_->build_overlay_surface(
        content_panel, target_row, target_col, target_row_span, target_col_span, top_clearance, match_single_cell);

    // Seamless auto-dismiss: clicking ANY playlist, album, Home, New, Radio, Library item, or Search
    // in Apple Music automatically closes BetterAM Exchange (no Close / X button needed!).
    auto dismiss_if_open = [this]() {
        if (impl_->open) {
            set_open(false);
        }
    };

    muxc::NavigationView nav_ctrl{nullptr};
    if (auto nav_fe = find_named_element(root, L"NavView")) {
        if (auto nav = nav_fe.try_as<muxc::NavigationView>()) {
            nav_ctrl = nav;
            impl_->nav_view = winrt::make_weak(nav);
            nav.ItemInvoked([dismiss_if_open](auto const&, auto const&) { dismiss_if_open(); });
            nav.SelectionChanged([dismiss_if_open](auto const&, auto const&) { dismiss_if_open(); });
        }
    }
    if (auto frame_fe = find_named_element(root, L"ContentFrame")) {
        impl_->content_frame_el = winrt::make_weak(frame_fe);
        if (auto frame = frame_fe.try_as<muxc::Frame>()) {
            frame.Navigated([dismiss_if_open](auto const&, auto const&) { dismiss_if_open(); });
        }
    }
    // Also listen for pointer clicks on the sidebar item list & search area (handledEventsToo = true)
    // so clicking even an already-selected item (like "Home" or your active playlist) instantly returns to it!
    const auto pointer_dismiss = winrt::box_value(
        muxi::PointerEventHandler([dismiss_if_open](auto const&, auto const&) { dismiss_if_open(); }));
    if (auto items_grid = find_named_element(root, L"ItemsContainerGrid")) {
        items_grid.AddHandler(mux::UIElement::PointerPressedEvent(), pointer_dismiss, true);
    }
    if (auto search_area = find_named_element(root, L"AutoSuggestArea")) {
        search_area.AddHandler(mux::UIElement::PointerPressedEvent(), pointer_dismiss, true);
    }

    // Mount clean, native-feeling "BetterAM" launcher with Soundwave Note logo via NavigationView.PaneCustomContent
    muxc::Grid sb_shell;
    sb_shell.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
    sb_shell.VerticalAlignment(mux::VerticalAlignment::Center);

    muxc::Border sb_pill;
    sb_pill.Width(3.0);
    sb_pill.Height(16.0);
    sb_pill.CornerRadius(mux::CornerRadius{1.5, 1.5, 1.5, 1.5});
    sb_pill.HorizontalAlignment(mux::HorizontalAlignment::Left);
    sb_pill.VerticalAlignment(mux::VerticalAlignment::Center);
    sb_pill.Margin(mux::Thickness{-11.0, 0.0, 0.0, 0.0});
    sb_pill.Opacity(0.0);
    sb_shell.Children().Append(sb_pill);
    impl_->sidebar_active_pill = sb_pill;

    muxc::StackPanel sb_row;
    sb_row.Orientation(muxc::Orientation::Horizontal);
    sb_row.Spacing(12.0);
    sb_row.VerticalAlignment(mux::VerticalAlignment::Center);
    auto sb_logo = LiveExchangeUi::Impl::make_betteram_logo_mark(18.0);
    sb_logo.VerticalAlignment(mux::VerticalAlignment::Center);
    sb_row.Children().Append(sb_logo);
    muxc::TextBlock sb_lbl;
    sb_lbl.Text(L"BetterAM");
    sb_lbl.FontSize(13.5);
    sb_lbl.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Normal());
    sb_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
    sb_row.Children().Append(sb_lbl);
    impl_->sidebar_btn_lbl = sb_lbl;
    sb_shell.Children().Append(sb_row);

    muxc::Button btn;
    btn.Name(L"BETTERAM_SidebarExchangeButton");
    muxa::AutomationProperties::SetName(btn, L"BetterAM");
    btn.Content(sb_shell);
    btn.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
    btn.HorizontalContentAlignment(mux::HorizontalAlignment::Left);
    btn.Padding(mux::Thickness{12, 8, 12, 8});
    btn.CornerRadius(mux::CornerRadius{6, 6, 6, 6});
    btn.Click([this](auto const&, auto const&) { toggle_open(); });

    bool mounted_btn = false;
    if (nav_ctrl) {
        try {
            if (!nav_ctrl.PaneCustomContent()) {
                btn.Margin(mux::Thickness{4, 2, 4, 2});
                nav_ctrl.PaneCustomContent(btn);
                impl_->sidebar_btn = btn;
                mounted_btn = true;
            }
        } catch (...) {}
    }
    if (auto custom_fe = find_named_element(root, L"PaneCustomContentBorder")) {
        if (auto custom_cc = custom_fe.try_as<muxc::ContentControl>()) {
            impl_->pane_custom_host = winrt::make_weak(custom_cc);
            if (!mounted_btn) {
                btn.Margin(mux::Thickness{4, 2, 4, 2});
                custom_cc.Visibility(mux::Visibility::Visible);
                custom_cc.Content(btn);
                impl_->sidebar_btn = btn;
                mounted_btn = true;
            } else {
                try { custom_cc.Visibility(mux::Visibility::Visible); } catch (...) {}
            }
        }
    }
    if (!mounted_btn) {
        if (auto pane_fe = find_named_element(root, L"PaneContentGrid")) {
            if (auto pane_grid = pane_fe.try_as<muxc::Grid>()) {
                btn.VerticalAlignment(mux::VerticalAlignment::Bottom);
                const auto row_count = pane_grid.RowDefinitions().Size();
                if (row_count > 0) {
                    muxc::Grid::SetRow(btn, static_cast<int>(row_count - 1));
                }
                btn.Margin(mux::Thickness{8, 0, 8, 92});
                pane_grid.Children().Append(btn);
                impl_->sidebar_btn = btn;
            }
        }
    }
    if (nav_ctrl) {
        auto w_root = winrt::make_weak(root);
        auto reensure = [this, w_root]() {
            if (auto r = w_root.get()) {
                ensure_sidebar_button_visible(r);
            }
        };
        try {
            nav_ctrl.DisplayModeChanged([reensure](auto const&, auto const&) { reensure(); });
            nav_ctrl.PaneOpened([reensure](auto const&, auto const&) { reensure(); });
        } catch (...) {}
    }

    impl_->mount_lcd_mixing_visuals(root);
    impl_->attached = true;
    impl_->sync_static_chrome_colors();
    if (impl_->cb.on_log) {
        std::size_t n_themes = 0, n_fx = 0;
        for (const auto& it : impl_->catalog) {
            if (it.category == "theme") ++n_themes;
            else if (it.category == "feature") ++n_fx;
        }
        impl_->cb.on_log(
            "BetterAM mounted (" + std::to_string(n_themes) + " themes, " +
            std::to_string(n_fx) + " Playback & Effects, live feedback pills, auto-dismiss on sidebar click).");
    }
    return true;
}

void LiveExchangeUi::toggle_open() {
    set_open(!impl_->open);
}

void LiveExchangeUi::ensure_sidebar_button_visible(const mux::FrameworkElement& root) {
    if (!impl_ || !impl_->sidebar_btn) return;
    try {
        impl_->sidebar_btn.Visibility(mux::Visibility::Visible);
        auto nav = impl_->nav_view.get();
        if (!nav && root) {
            if (auto nav_fe = find_named_element(root, L"NavView")) {
                nav = nav_fe.try_as<muxc::NavigationView>();
                if (nav) impl_->nav_view = winrt::make_weak(nav);
            }
        }
        if (nav) {
            auto cur = nav.PaneCustomContent();
            if (!cur) {
                if (auto old_cc = impl_->pane_custom_host.get()) {
                    try {
                        if (old_cc.Content()) old_cc.Content(nullptr);
                    } catch (...) {}
                }
                nav.PaneCustomContent(impl_->sidebar_btn);
            }
        }
        auto custom_cc = impl_->pane_custom_host.get();
        if (!custom_cc && root) {
            if (auto custom_fe = find_named_element(root, L"PaneCustomContentBorder")) {
                custom_cc = custom_fe.try_as<muxc::ContentControl>();
                if (custom_cc) impl_->pane_custom_host = winrt::make_weak(custom_cc);
            }
        }
        if (custom_cc) {
            if (custom_cc.Visibility() != mux::Visibility::Visible) {
                custom_cc.Visibility(mux::Visibility::Visible);
            }
            if (!custom_cc.Content()) {
                custom_cc.Content(impl_->sidebar_btn);
            }
        }
    } catch (...) {}
}

void LiveExchangeUi::set_open(bool open) {
    if (!impl_->overlay_root) return;
    impl_->open = open;
    impl_->overlay_root.Visibility(open ? mux::Visibility::Visible : mux::Visibility::Collapsed);
    impl_->sync_static_chrome_colors();
    impl_->sync_meter_timer();
    if (open) {
        impl_->load_persisted_state();
        impl_->sync_overlay_playbar_layout();
        impl_->refresh_localized_chrome();
        impl_->rebuild_tabs();
        impl_->rebuild_subfilters();
        impl_->rebuild_cards();
        impl_->update_rehearsal_bar_ui();
    } else {
        impl_->save_sing_and_atmos_settings();
    }
}

bool LiveExchangeUi::is_open() const noexcept {
    return impl_->open;
}

void LiveExchangeUi::apply_theme_snapshot(const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& snap) {
    if (snap) {
        impl_->active_theme_id = snap->theme_id;
        impl_->active_scheme = snap->scheme;
        if (auto t = snap->find("canvas")) impl_->col_canvas = t->rgba;
        if (auto t = snap->find("surface")) impl_->col_surface = t->rgba;
        if (auto t = snap->find("elevated")) impl_->col_elevated = t->rgba;
        if (auto t = snap->find("hairline")) impl_->col_hairline = t->rgba;
        if (auto t = snap->find("ink.primary")) impl_->col_ink = t->rgba;
        if (auto t = snap->find("ink.secondary")) impl_->col_ink_sub = t->rgba;
        if (auto t = snap->find("accent.ink")) impl_->col_accent = t->rgba;
        // Authentic Apple Liquid Glass translucent cards & specular edges across all Exchange tabs.
        if (snap->theme_id == "liquid-glass") {
            const bool is_lt = (snap->scheme == betteram::core::ColorScheme::Light);
            impl_->col_surface = is_lt ? betteram::core::Rgba8{255, 255, 255, 148}
                                       : betteram::core::Rgba8{255, 255, 255, 20};
            impl_->col_elevated = is_lt ? betteram::core::Rgba8{255, 255, 255, 196}
                                        : betteram::core::Rgba8{255, 255, 255, 34};
            impl_->col_hairline = is_lt ? betteram::core::Rgba8{255, 255, 255, 212}
                                        : betteram::core::Rgba8{255, 255, 255, 58};
        }
    } else {
        impl_->active_theme_id = "none";
        impl_->active_scheme = betteram::core::ColorScheme::Dark;
        impl_->col_canvas = betteram::core::Rgba8{14, 16, 19, 255};
        impl_->col_surface = betteram::core::Rgba8{22, 26, 32, 255};
        impl_->col_elevated = betteram::core::Rgba8{31, 37, 46, 255};
        impl_->col_hairline = betteram::core::Rgba8{45, 53, 66, 255};
        impl_->col_ink = betteram::core::Rgba8{237, 242, 247, 255};
        impl_->col_ink_sub = betteram::core::Rgba8{154, 167, 184, 255};
        impl_->col_accent = betteram::core::Rgba8{250, 70, 89, 255};
    }

    impl_->sync_static_chrome_colors();
    if (impl_->overlay_root && impl_->open) {
        impl_->rebuild_tabs();
        impl_->rebuild_subfilters();
        impl_->rebuild_cards();
    }
}

void LiveExchangeUi::tick_rehearsal() {
    if (!impl_->rehearsal.is_active()) return;
    const double now = now_seconds();
    if (impl_->rehearsal.remaining_seconds(now) <= 0.0) {
        const auto prev = impl_->rehearsal.effective_setup(now);
        impl_->update_rehearsal_bar_ui();
        if (prev.theme_id == "none" || prev.theme_id.empty()) {
            if (impl_->cb.on_clear_theme) impl_->cb.on_clear_theme();
        } else if (impl_->cb.on_apply_theme) {
            impl_->cb.on_apply_theme(prev.theme_id, impl_->pre_rehearsal_scheme);
        }
        if (impl_->status_text) {
            impl_->status_text.Text(L"30-second preview ended. Reverted back to your previous theme.");
        }
    } else {
        impl_->update_rehearsal_bar_ui();
    }
}

void LiveExchangeUi::shutdown_on_ui_thread() {
    if (!impl_) return;
    impl_->open = false;
    impl_->attached = false;
    auto stop_timer = [](auto& t) {
        if (t) {
            try { t.Stop(); } catch (...) {}
            t = nullptr;
        }
    };
    stop_timer(impl_->card_live_timer);
    stop_timer(impl_->meter_timer);
    stop_timer(impl_->lcd_mix_timer);
    impl_->overlay_root = nullptr;
    impl_->sidebar_btn = nullptr;
    impl_->sidebar_active_pill = nullptr;
    impl_->sidebar_btn_lbl = nullptr;
}

} // namespace betteram::runtime
