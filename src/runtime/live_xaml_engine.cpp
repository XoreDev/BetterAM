#include "live_xaml_engine.hpp"
#include "audio_telemetry_shm.hpp"
#include "live_exchange_ui.hpp"
#include "betteram/core/flagship_themes.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Provider.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Navigation.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace betteram::runtime {

namespace {

namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxa = winrt::Microsoft::UI::Xaml::Automation;
namespace muxap = winrt::Microsoft::UI::Xaml::Automation::Peers;
namespace muxapr = winrt::Microsoft::UI::Xaml::Automation::Provider;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;
namespace wui = winrt::Windows::UI;

constexpr char kGetAppPropertySymbol[] =
    "?GetAppProperty@SharedUtils@@YA?AUIInspectable@Foundation@Windows@winrt@@AEBUhstring@5@@Z";
constexpr char kTryGetAppPropertySymbol[] =
    "?TryGetAppProperty@SharedUtils@@YA?AUIInspectable@Foundation@Windows@winrt@@AEBUhstring@5@@Z";
constexpr char kHasAppPropertySymbol[] =
    "?HasAppProperty@SharedUtils@@YA_NAEBUhstring@winrt@@@Z";

using GetAppPropertyFn = winrt::Windows::Foundation::IInspectable (*)(const winrt::hstring&);
using TryGetAppPropertyFn = winrt::Windows::Foundation::IInspectable (*)(const winrt::hstring&);
using HasAppPropertyFn = bool (*)(const winrt::hstring&);

wui::Color to_winrt_color(betteram::core::Rgba8 c) noexcept {
    return wui::Color{c.a, c.r, c.g, c.b};
}

betteram::core::Rgba8 with_alpha(betteram::core::Rgba8 c, std::uint8_t a) noexcept {
    return betteram::core::Rgba8{c.r, c.g, c.b, a};
}

betteram::core::Rgba8 scale_rgb(betteram::core::Rgba8 c, float factor) noexcept {
    auto ch = [factor](std::uint8_t v) -> std::uint8_t {
        const float scaled = std::clamp(static_cast<float>(v) * factor, 0.0f, 255.0f);
        return static_cast<std::uint8_t>(std::lround(scaled));
    };
    return betteram::core::Rgba8{ch(c.r), ch(c.g), ch(c.b), c.a};
}

betteram::core::Rgba8 lighten_rgb(betteram::core::Rgba8 c, float amount) noexcept {
    auto ch = [amount](std::uint8_t v) -> std::uint8_t {
        const float out = static_cast<float>(v) + (255.0f - static_cast<float>(v)) * std::clamp(amount, 0.0f, 1.0f);
        return static_cast<std::uint8_t>(std::lround(std::clamp(out, 0.0f, 255.0f)));
    };
    return betteram::core::Rgba8{ch(c.r), ch(c.g), ch(c.b), c.a};
}

betteram::core::Rgba8 blend_rgb(betteram::core::Rgba8 a, betteram::core::Rgba8 b, float t) noexcept {
    const float k = std::clamp(t, 0.0f, 1.0f);
    auto ch = [k](std::uint8_t va, std::uint8_t vb) -> std::uint8_t {
        const float out = static_cast<float>(va) * (1.0f - k) + static_cast<float>(vb) * k;
        return static_cast<std::uint8_t>(std::lround(std::clamp(out, 0.0f, 255.0f)));
    };
    return betteram::core::Rgba8{ch(a.r, b.r), ch(a.g, b.g), ch(a.b, b.b), a.a};
}

wui::Color contrast_ink_for_bg(betteram::core::Rgba8 bg) noexcept {
    const double lum = (0.2126 * static_cast<double>(bg.r) +
                        0.7152 * static_cast<double>(bg.g) +
                        0.0722 * static_cast<double>(bg.b)) / 255.0;
    return (lum > 0.62) ? wui::Color{255, 22, 22, 26} : wui::Color{255, 255, 255, 255};
}

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool contains_icase(std::string_view hay, std::string_view needle) {
    if (needle.empty() || hay.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            const char a = hay[i + j];
            const char b = needle[j];
            const char la = (a >= 'A' && a <= 'Z') ? static_cast<char>(a - 'A' + 'a') : a;
            const char lb = (b >= 'A' && b <= 'Z') ? static_cast<char>(b - 'A' + 'a') : b;
            if (la != lb) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

bool is_betteram_injected_name(std::string_view name) noexcept {
    return name.starts_with("BETTERAM_");
}

bool is_betteram_fx_overlay_name(std::wstring_view name) noexcept {
    return name == L"BETTERAM_SideHudTray" ||
           name == L"BETTERAM_SignalMonitorPill" ||
           name == L"BETTERAM_LiveBeatBar" ||
           name == L"BETTERAM_AlbumGlowOverlay" ||
           name == L"BETTERAM_PaperGrainOverlay" ||
           name == L"BETTERAM_AccentPlayGlow" ||
           name == L"BETTERAM_OpticalGlassHighlight" ||
           name == L"BETTERAM_KineticLyricsWash" ||
           name == L"BETTERAM_ZenExitPill" ||
           name == L"BETTERAM_HoverTimePill" ||
           name == L"BETTERAM_SongInfoCard" ||
           name == L"BETTERAM_ArtworkBackdrop" ||
           name == L"BETTERAM_MaterialAmbientCanopy" ||
           name == L"BETTERAM_MaterialPillAccentBar" ||
           name == L"BETTERAM_MaterialLcdLedStrip";
}

template <std::size_t N>
std::string read_shm_cstr_safe(const char (&src)[N]) {
    char buf[N + 1u]{};
    std::memcpy(buf, src, N);
    buf[N] = '\0';
    return std::string(buf);
}

std::string format_time_mmss(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
    const auto total = static_cast<std::int64_t>(std::floor(seconds + 0.5));
    const std::int64_t hrs = total / 3600;
    const std::int64_t mins = (total % 3600) / 60;
    const std::int64_t secs = total % 60;
    std::ostringstream oss;
    if (hrs > 0) {
        oss << hrs << ':' << std::setw(2) << std::setfill('0') << mins << ':'
            << std::setw(2) << std::setfill('0') << secs;
    } else {
        oss << mins << ':' << std::setw(2) << std::setfill('0') << secs;
    }
    return oss.str();
}

std::optional<double> parse_time_mmss(std::string_view raw, bool& was_negative) {
    was_negative = false;
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1);
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.remove_suffix(1);
    if (raw.empty()) return std::nullopt;
    if (raw.front() == '-') {
        was_negative = true;
        raw.remove_prefix(1);
    } else if (raw.size() >= 3u &&
               static_cast<unsigned char>(raw[0]) == 0xE2u &&
               static_cast<unsigned char>(raw[1]) == 0x88u &&
               static_cast<unsigned char>(raw[2]) == 0x92u) {
        // Unicode minus sign U+2212
        was_negative = true;
        raw.remove_prefix(3);
    }
    if (raw.empty()) return std::nullopt;
    int parts[3]{};
    int part_count = 0;
    int cur = 0;
    bool has_digit = false;
    for (const char ch : raw) {
        if (ch >= '0' && ch <= '9') {
            if (cur > 100000) return std::nullopt;
            cur = cur * 10 + (ch - '0');
            has_digit = true;
        } else if (ch == ':') {
            if (!has_digit || part_count >= 2) return std::nullopt;
            parts[part_count++] = cur;
            cur = 0;
            has_digit = false;
        } else {
            return std::nullopt;
        }
    }
    if (!has_digit || part_count < 1) return std::nullopt;
    parts[part_count++] = cur;
    if (part_count == 2) {
        return static_cast<double>(parts[0] * 60 + parts[1]);
    }
    if (part_count == 3) {
        return static_cast<double>(parts[0] * 3600 + parts[1] * 60 + parts[2]);
    }
    return std::nullopt;
}

bool is_lcd_non_metadata_text(std::string_view raw) {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n')) {
        raw.remove_suffix(1);
    }
    if (raw.empty()) return true;
    bool was_neg = false;
    if (parse_time_mmss(raw, was_neg).has_value()) {
        return true;
    }
    bool has_colon = false;
    bool all_placeholder = true;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (ch == ':') {
            has_colon = true;
        } else if (ch == '-' || ch == ' ' || ch == '\t') {
            continue;
        } else if (i + 2u < raw.size() && ch == 0xE2u &&
                   static_cast<unsigned char>(raw[i + 1u]) == 0x88u &&
                   static_cast<unsigned char>(raw[i + 2u]) == 0x92u) {
            i += 2u; // Unicode minus U+2212
        } else if (i + 2u < raw.size() && ch == 0xE2u &&
                   static_cast<unsigned char>(raw[i + 1u]) == 0x80u &&
                   (static_cast<unsigned char>(raw[i + 2u]) == 0x93u ||
                    static_cast<unsigned char>(raw[i + 2u]) == 0x94u)) {
            i += 2u; // En-dash / Em-dash
        } else {
            all_placeholder = false;
            break;
        }
    }
    return has_colon && all_placeholder;
}

// Collapses repeated marquee text produced by Apple Music's TickerTapeControl (e.g. "Title   Title" -> "Title").
std::string deduplicate_ticker_text(std::string_view raw) {
    std::string norm;
    norm.reserve(raw.size());
    bool prev_ws = true;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        // Normalize UTF-8 non-breaking space (U+00A0: 0xC2 0xA0) and ASCII whitespace.
        if (c == 0xC2u && i + 1u < raw.size() && static_cast<unsigned char>(raw[i + 1u]) == 0xA0u) {
            ++i;
            if (!prev_ws) { norm.push_back(' '); prev_ws = true; }
            continue;
        }
        if (c <= 0x20u) {
            if (!prev_ws) { norm.push_back(' '); prev_ws = true; }
        } else {
            norm.push_back(static_cast<char>(c));
            prev_ws = false;
        }
    }
    if (!norm.empty() && norm.back() == ' ') {
        norm.pop_back();
    }
    if (norm.size() >= 3u && (norm.size() % 2u) == 1u) {
        const std::size_t half = norm.size() / 2u;
        if (norm[half] == ' ' &&
            std::string_view(norm.data(), half) == std::string_view(norm.data() + half + 1u, half)) {
            norm.resize(half);
        }
    }
    return norm;
}

void split_artist_and_album(std::string_view raw, std::string& artist_out, std::string& album_out) {
    // Apple Music LCD commonly formats subtitle as "Artist — Album" (UTF-8 em-dash U+2014 or en-dash U+2013).
    constexpr std::string_view kEmDash = " \xE2\x80\x94 ";
    constexpr std::string_view kEnDash = " \xE2\x80\x93 ";
    constexpr std::string_view kHyphen = " - ";
    if (const auto pos = raw.find(kEmDash); pos != std::string_view::npos) {
        artist_out = std::string(raw.substr(0, pos));
        album_out = std::string(raw.substr(pos + kEmDash.size()));
        return;
    }
    if (const auto pos = raw.find(kEnDash); pos != std::string_view::npos) {
        artist_out = std::string(raw.substr(0, pos));
        album_out = std::string(raw.substr(pos + kEnDash.size()));
        return;
    }
    if (const auto pos = raw.find(kHyphen); pos != std::string_view::npos) {
        artist_out = std::string(raw.substr(0, pos));
        album_out = std::string(raw.substr(pos + kHyphen.size()));
        return;
    }
    artist_out = std::string(raw);
    album_out.clear();
}

std::string format_rgba_hex(betteram::core::Rgba8 c) {
    std::ostringstream oss;
    oss << '#' << std::uppercase << std::hex << std::setfill('0')
        << std::setw(2) << static_cast<unsigned>(c.r)
        << std::setw(2) << static_cast<unsigned>(c.g)
        << std::setw(2) << static_cast<unsigned>(c.b);
    return oss.str();
}

std::string format_studio_audio_quality(const LivePlaybackSnapshot& snap) {
    if (snap.is_atmos) {
        if (snap.channels > 2u) {
            return "Dolby Atmos " + std::to_string(snap.channels) + "ch";
        }
        return "Dolby Atmos Spatial";
    }
    if (snap.sample_rate_hz == 0u) {
        return "Audio Standby";
    }
    std::ostringstream oss;
    if (snap.is_hi_res_lossless) {
        oss << "Hi-Res Lossless ";
    } else if (snap.is_lossless) {
        oss << "Lossless ";
    }
    if (snap.bit_depth > 0u) {
        oss << snap.bit_depth << "-bit / ";
    }
    if (snap.sample_rate_hz % 1000u == 0u) {
        oss << (snap.sample_rate_hz / 1000u) << " kHz";
    } else {
        oss << std::fixed << std::setprecision(1)
            << (static_cast<double>(snap.sample_rate_hz) / 1000.0) << " kHz";
    }
    return oss.str();
}

struct ThemeVisualProfile {
    std::wstring title_font;     // Empty = keep Apple Music default
    std::wstring counter_font;   // Monospace for hardware counters
    double lcd_corner_radius{6.0};
    double pane_border_width{1.0};
    bool recessed_oled_lcd{false};
    betteram::core::ThemeMaterial material{betteram::core::ThemeMaterial::EditorMatte};
    double pill_radius{12.0};
    double card_radius{8.0};
    double pill_border_width{1.0};
    betteram::core::Rgba8 accent_secondary{0, 0, 0, 0};
    bool ambient_frost{false};
};

struct EffectivePalette {
    bool is_light{false};
    betteram::core::Rgba8 canvas{31, 31, 31, 255};
    betteram::core::Rgba8 surface{40, 40, 40, 255};
    betteram::core::Rgba8 elevated{52, 52, 56, 255};
    betteram::core::Rgba8 hairline{72, 72, 78, 255};
    betteram::core::Rgba8 ink_primary{245, 245, 247, 255};
    betteram::core::Rgba8 ink_secondary{161, 161, 166, 255};
    betteram::core::Rgba8 accent{250, 35, 59, 255};
    betteram::core::Rgba8 oled_screen{0, 0, 0, 0};
    bool has_oled_screen{false};
};

bool is_neutral_stock_brush(const muxm::Brush& b) {
    if (!b) return false;
    if (b.try_as<muxm::AcrylicBrush>() || b.try_as<muxm::XamlCompositionBrushBase>()) {
        return true; // Sticky headers (e.g. playlist search/filter bar) use WinUI Acrylic or custom Composition brush!
    }
    if (auto lg = b.try_as<muxm::LinearGradientBrush>()) {
        // Also catch neutral dark-grey gradient sticky header bars!
        const auto stops = lg.GradientStops();
        if (stops.Size() > 0) {
            bool all_neutral = true;
            for (std::uint32_t i = 0; i < stops.Size(); ++i) {
                const auto c = stops.GetAt(i).Color();
                const int rg = std::abs(static_cast<int>(c.R) - static_cast<int>(c.G));
                const int gb = std::abs(static_cast<int>(c.G) - static_cast<int>(c.B));
                if (rg > 14 || gb > 14) { all_neutral = false; break; }
            }
            if (all_neutral) return true;
        }
    }
    auto sb = b.try_as<muxm::SolidColorBrush>();
    if (!sb) return false;
    const auto c = sb.Color();
    if (c.A < 80) return false;
    const int rg = std::abs(static_cast<int>(c.R) - static_cast<int>(c.G));
    const int gb = std::abs(static_cast<int>(c.G) - static_cast<int>(c.B));
    const int rb = std::abs(static_cast<int>(c.R) - static_cast<int>(c.B));
    // Neutral grey/white/black stock page background (never recolor vibrant hero cards or red/gold tiles!)
    return rg <= 14 && gb <= 14 && rb <= 14;
}

ThemeVisualProfile visual_profile_for_theme(std::string_view theme_id) {
    // Prefer the centralized 56-theme catalog metadata in betteram-core!
    if (const auto* meta = betteram::core::find_flagship_theme_meta(theme_id)) {
        return ThemeVisualProfile{
            meta->title_font,
            meta->counter_font,
            meta->lcd_radius,
            meta->pane_border,
            meta->recessed_lcd,
            meta->material,
            meta->pill_radius,
            meta->card_radius,
            meta->pill_border,
            meta->accent_secondary,
            meta->ambient_frost,
        };
    }
    // Clean fallback for any custom/user theme IDs
    using TM = betteram::core::ThemeMaterial;
    if (theme_id == "cine") return ThemeVisualProfile{L"Segoe UI Variable Display", L"", 12.0, 0.0, false, TM::CinemaVelvet, 16.0, 10.0, 1.0};
    if (theme_id == "liquid-glass") return ThemeVisualProfile{L"Segoe UI Variable Display", L"", 16.0, 1.0, false, TM::LiquidGlass, 26.0, 14.0, 1.25};
    if (theme_id == "pure-oled") return ThemeVisualProfile{L"Segoe UI Variable Display", L"", 8.0, 1.0, true, TM::PureOled, 10.0, 8.0, 1.0};
    if (theme_id == "catppuccin" || theme_id == "rose-pine") return ThemeVisualProfile{L"Segoe UI Variable Display", L"", 10.0, 1.0, false, TM::EditorMatte, 12.0, 10.0, 1.0};
    if (theme_id == "tokyo-night" || theme_id == "dracula") return ThemeVisualProfile{L"Segoe UI Variable Display", L"Cascadia Mono, Consolas", 8.0, 1.0, false, TM::EditorMatte, 10.0, 8.0, 1.0};
    if (theme_id == "nord" || theme_id == "solarized") return ThemeVisualProfile{L"Segoe UI Variable Display", L"", 6.0, 1.0, false, TM::EditorMatte, 8.0, 6.0, 1.0};
    if (theme_id == "gruvbox") return ThemeVisualProfile{L"Georgia", L"Cascadia Mono, Consolas", 4.0, 1.0, false, TM::EditorMatte, 5.0, 4.0, 1.0};
    if (theme_id == "atelier") return ThemeVisualProfile{L"Georgia", L"", 4.0, 1.0, false, TM::EditorialPaper, 6.0, 4.0, 1.0};
    if (theme_id == "rack-01") return ThemeVisualProfile{L"Segoe UI Variable Display", L"Cascadia Mono, Consolas", 4.0, 1.5, true, TM::HardwareRack, 6.0, 4.0, 1.5};
    if (theme_id == "kino") return ThemeVisualProfile{L"Segoe UI Variable Display", L"", 12.0, 0.0, false, TM::CinemaVelvet, 16.0, 10.0, 1.0};
    if (theme_id == "prism") return ThemeVisualProfile{L"Segoe UI Variable Display", L"", 12.0, 1.0, false, TM::Atmospheric, 16.0, 10.0, 1.0, {}, true};
    if (theme_id == "studio-deck") return ThemeVisualProfile{L"Segoe UI Variable Text", L"Cascadia Mono, Consolas", 4.0, 1.5, true, TM::HardwareRack, 6.0, 5.0, 1.5};
    if (theme_id == "mica-native") return ThemeVisualProfile{L"", L"", 8.0, 1.0, false, TM::Mica, 12.0, 8.0, 1.0};
    return ThemeVisualProfile{L"", L"", 8.0, 1.0, false, TM::EditorMatte, 10.0, 8.0, 1.0};
}

mux::FrameworkElement find_named_element(const mux::DependencyObject& root, std::wstring_view target_name, int max_nodes = 2500) {
    if (!root) return nullptr;
    std::vector<mux::DependencyObject> st{root};
    int seen = 0;
    while (!st.empty() && seen < max_nodes) {
        auto cur = st.back();
        st.pop_back();
        ++seen;
        if (auto fe = cur.try_as<mux::FrameworkElement>()) {
            if (fe.Name() == target_name) {
                return fe;
            }
        }
        const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
        if (cc > 0 && cc <= 80) {
            for (int i = cc - 1; i >= 0; --i) {
                if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) {
                    st.push_back(ch);
                }
            }
        }
    }
    return nullptr;
}

muxc::Grid find_lcd_inner_grid(const mux::DependencyObject& root, int max_nodes = 2000) {
    if (!root) return nullptr;
    std::vector<mux::DependencyObject> st{root};
    int seen = 0;
    while (!st.empty() && seen < max_nodes) {
        auto cur = st.back();
        st.pop_back();
        ++seen;
        if (auto g = cur.try_as<muxc::Grid>()) {
            if (g.Name() == L"LCD") {
                return g;
            }
        }
        const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
        if (cc > 0 && cc <= 80) {
            for (int i = cc - 1; i >= 0; --i) {
                if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) {
                    st.push_back(ch);
                }
            }
        }
    }
    return nullptr;
}

std::string trim_utf8_copy(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

muxc::Grid find_main_window_root_grid(const mux::Window& win) {
    if (!win) return nullptr;
    try {
        auto root = win.Content();
        if (!root) return nullptr;
        if (auto g = root.try_as<muxc::Grid>()) {
            return g;
        }
        if (auto dep = root.try_as<mux::DependencyObject>()) {
            if (auto pr = find_named_element(dep, L"PageRoot", 300)) {
                if (auto g = pr.try_as<muxc::Grid>()) {
                    return g;
                }
            }
            if (auto tb = find_named_element(dep, L"TransportBar", 2000)) {
                if (auto parent = muxm::VisualTreeHelper::GetParent(tb).try_as<muxc::Grid>()) {
                    return parent;
                }
            }
            if (auto cg = find_named_element(dep, L"ContentGrid", 1200)) {
                if (auto g = cg.try_as<muxc::Grid>()) {
                    return g;
                }
            }
        }
    } catch (...) {}
    return nullptr;
}

void remove_named_children_from_panel(const muxc::Panel& p, std::wstring_view target_name) {
    if (!p) return;
    try {
        auto children = p.Children();
        const std::uint32_t count = children.Size();
        for (std::int64_t i = static_cast<std::int64_t>(count) - 1; i >= 0; --i) {
            if (auto ch = children.GetAt(static_cast<std::uint32_t>(i))) {
                if (auto fe = ch.try_as<mux::FrameworkElement>()) {
                    if (fe.Name() == target_name) {
                        children.RemoveAt(static_cast<std::uint32_t>(i));
                    }
                }
            }
        }
    } catch (...) {}
}

void span_all_grid_cells(const muxc::Grid& grid, const mux::FrameworkElement& child) {
    if (!grid || !child) return;
    try {
        const auto rows = grid.RowDefinitions().Size();
        const auto cols = grid.ColumnDefinitions().Size();
        if (rows > 1) muxc::Grid::SetRowSpan(child, static_cast<int>(rows));
        if (cols > 1) muxc::Grid::SetColumnSpan(child, static_cast<int>(cols));
    } catch (...) {}
}

struct SecondaryHwndProbe {
    DWORD thread_id{0};
    HWND main_hwnd{nullptr};
    std::vector<std::pair<HWND, std::string>> secondary_windows;
};

BOOL CALLBACK enum_thread_windows_cb(HWND hwnd, LPARAM lparam) {
    auto* probe = reinterpret_cast<SecondaryHwndProbe*>(lparam);
    if (!probe || hwnd == probe->main_hwnd || !IsWindowVisible(hwnd)) {
        return TRUE;
    }
    wchar_t title[256]{};
    const int len = GetWindowTextW(hwnd, title, 255);
    if (len > 0) {
        probe->secondary_windows.emplace_back(hwnd, wide_to_utf8(std::wstring_view(title, static_cast<std::size_t>(len))));
    }
    return TRUE;
}

} // namespace

struct LiveXamlEngine::Impl {
    std::shared_ptr<std::atomic<bool>> alive{std::make_shared<std::atomic<bool>>(true)};
    std::filesystem::path log_dir;
    std::mutex log_mu;
    mux::Window main_window{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueue dispatcher{nullptr};
    std::unique_ptr<LiveExchangeUi> exchange_ui;

    // Cached AMP.Utils.dll exports for MainWindow & MiniPlayerWindow discovery
    HasAppPropertyFn has_app_prop_fn{nullptr};
    TryGetAppPropertyFn try_get_app_prop_fn{nullptr};
    GetAppPropertyFn get_app_prop_fn{nullptr};

    struct SavedPanel {
        winrt::weak_ref<muxc::Panel> panel;
        muxm::Brush original_bg{nullptr};
    };
    struct SavedBorder {
        winrt::weak_ref<muxc::Border> border;
        muxm::Brush original_bg{nullptr};
        muxm::Brush original_stroke{nullptr};
        mux::Thickness original_thickness{};
        mux::CornerRadius original_radius{};
    };
    struct SavedText {
        winrt::weak_ref<muxc::TextBlock> tb;
        muxm::Brush original_fg{nullptr};
        muxm::FontFamily original_font{nullptr};
    };
    struct SavedControl {
        winrt::weak_ref<muxc::Control> ctrl;
        muxm::Brush original_bg{nullptr};
        muxm::Brush original_fg{nullptr};
        mux::CornerRadius original_radius{};
        bool restore_bg{true};
        bool restore_fg{true};
        bool restore_radius{true};
        bool clear_radius_on_restore{false};
    };
    struct SavedContentPresenter {
        winrt::weak_ref<muxc::ContentPresenter> cp;
        muxm::Brush original_bg{nullptr};
    };
    struct SavedShapeFill {
        winrt::weak_ref<mux::Shapes::Shape> shape;
        muxm::Brush original_fill{nullptr};
    };
    struct SavedOpacity {
        winrt::weak_ref<mux::FrameworkElement> fe;
        double original_opacity{1.0};
    };
    struct SavedBrushColor {
        winrt::weak_ref<muxm::SolidColorBrush> brush;
        wui::Color original_color{};
    };
    struct SavedAcrylicBrush {
        winrt::weak_ref<muxm::AcrylicBrush> brush;
        wui::Color original_tint{};
        wui::Color original_fallback{};
    };
    struct SavedDictEntry {
        winrt::weak_ref<mux::ResourceDictionary> dict;
        std::wstring key;
        bool existed{false};
        winrt::Windows::Foundation::IInspectable original_val{nullptr};
    };

    // Authentic Apple Liquid Glass (iOS 26 / macOS Tahoe) optical material helpers.
    [[nodiscard]] static muxm::LinearGradientBrush make_liquid_glass_rim_brush(bool is_light, double intensity = 1.0) {
        auto clamp_a = [&](double v) -> std::uint8_t {
            return static_cast<std::uint8_t>(std::clamp(std::lround(v * intensity), 0L, 255L));
        };
        muxm::LinearGradientBrush lg;
        lg.StartPoint({0.0f, 0.0f});
        lg.EndPoint({1.0f, 1.0f});
        if (is_light) {
            muxm::GradientStop s0; s0.Offset(0.00); s0.Color(wui::Color{clamp_a(240.0), 255, 255, 255});
            muxm::GradientStop s1; s1.Offset(0.24); s1.Color(wui::Color{clamp_a(115.0), 255, 255, 255});
            muxm::GradientStop s2; s2.Offset(0.55); s2.Color(wui::Color{clamp_a(48.0), 175, 192, 218});
            muxm::GradientStop s3; s3.Offset(0.84); s3.Color(wui::Color{clamp_a(145.0), 255, 255, 255});
            muxm::GradientStop s4; s4.Offset(1.00); s4.Color(wui::Color{clamp_a(225.0), 255, 255, 255});
            lg.GradientStops().Append(s0);
            lg.GradientStops().Append(s1);
            lg.GradientStops().Append(s2);
            lg.GradientStops().Append(s3);
            lg.GradientStops().Append(s4);
        } else {
            muxm::GradientStop s0; s0.Offset(0.00); s0.Color(wui::Color{clamp_a(180.0), 255, 255, 255});
            muxm::GradientStop s1; s1.Offset(0.22); s1.Color(wui::Color{clamp_a(52.0), 255, 255, 255});
            muxm::GradientStop s2; s2.Offset(0.54); s2.Color(wui::Color{clamp_a(14.0), 255, 255, 255});
            muxm::GradientStop s3; s3.Offset(0.84); s3.Color(wui::Color{clamp_a(62.0), 215, 238, 255});
            muxm::GradientStop s4; s4.Offset(1.00); s4.Color(wui::Color{clamp_a(128.0), 255, 255, 255});
            lg.GradientStops().Append(s0);
            lg.GradientStops().Append(s1);
            lg.GradientStops().Append(s2);
            lg.GradientStops().Append(s3);
            lg.GradientStops().Append(s4);
        }
        return lg;
    }

    [[nodiscard]] static muxm::LinearGradientBrush make_liquid_glass_sheen_brush(bool is_light, double intensity = 1.0) {
        auto clamp_a = [&](double v) -> std::uint8_t {
            return static_cast<std::uint8_t>(std::clamp(std::lround(v * intensity), 0L, 255L));
        };
        muxm::LinearGradientBrush lg;
        lg.StartPoint({0.5f, 0.0f});
        lg.EndPoint({0.5f, 1.0f});
        muxm::GradientStop s0; s0.Offset(0.00); s0.Color(wui::Color{clamp_a(is_light ? 92.0 : 34.0), 255, 255, 255});
        muxm::GradientStop s1; s1.Offset(0.36); s1.Color(wui::Color{0, 255, 255, 255});
        muxm::GradientStop s2; s2.Offset(0.84); s2.Color(wui::Color{0, 255, 255, 255});
        muxm::GradientStop s3; s3.Offset(1.00); s3.Color(wui::Color{clamp_a(is_light ? 42.0 : 14.0), 255, 255, 255});
        lg.GradientStops().Append(s0);
        lg.GradientStops().Append(s1);
        lg.GradientStops().Append(s2);
        lg.GradientStops().Append(s3);
        return lg;
    }

    [[nodiscard]] static muxm::AcrylicBrush make_liquid_glass_acrylic(
        bool is_light,
        double tint_opacity,
        double lum_opacity,
        std::uint8_t fallback_alpha) {
        muxm::AcrylicBrush ac;
        const wui::Color tint = is_light ? wui::Color{255, 248, 250, 255} : wui::Color{255, 22, 24, 30};
        ac.TintColor(tint);
        ac.TintOpacity(tint_opacity);
        ac.TintLuminosityOpacity(lum_opacity);
        ac.FallbackColor(wui::Color{fallback_alpha, tint.R, tint.G, tint.B});
        return ac;
    }

    // Matte diagonal carbon-graphite machined finish (zero glass blur) for StealthMatte themes.
    [[nodiscard]] static muxm::LinearGradientBrush make_stealth_carbon_brush(
        const EffectivePalette& pal,
        bool is_elevated) {
        muxm::LinearGradientBrush lg;
        lg.StartPoint({0.0f, 0.0f});
        lg.EndPoint({1.0f, 1.0f});
        const auto base = is_elevated ? pal.elevated : pal.surface;
        const auto hi = pal.is_light ? lighten_rgb(base, 0.14f) : lighten_rgb(base, 0.06f);
        const auto lo = pal.is_light ? scale_rgb(base, 0.94f) : scale_rgb(base, 0.78f);
        muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(hi, 255)));
        muxm::GradientStop s1; s1.Offset(0.48); s1.Color(to_winrt_color(with_alpha(base, 255)));
        muxm::GradientStop s2; s2.Offset(1.00); s2.Color(to_winrt_color(with_alpha(lo, 255)));
        lg.GradientStops().Append(s0);
        lg.GradientStops().Append(s1);
        lg.GradientStops().Append(s2);
        return lg;
    }

    // Subtle vertical anodized / brushed faceplate gradient for HardwareRack themes.
    [[nodiscard]] static muxm::LinearGradientBrush make_hardware_faceplate_brush(
        const EffectivePalette& pal,
        bool is_elevated) {
        muxm::LinearGradientBrush lg;
        lg.StartPoint({0.5f, 0.0f});
        lg.EndPoint({0.5f, 1.0f});
        const auto base = is_elevated ? pal.elevated : pal.surface;
        const auto top = pal.is_light ? lighten_rgb(base, 0.18f) : lighten_rgb(base, 0.08f);
        const auto bot = pal.is_light ? scale_rgb(base, 0.92f) : scale_rgb(base, 0.80f);
        muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(top, 255)));
        muxm::GradientStop s1; s1.Offset(0.28); s1.Color(to_winrt_color(with_alpha(base, 255)));
        muxm::GradientStop s2; s2.Offset(1.00); s2.Color(to_winrt_color(with_alpha(bot, 255)));
        lg.GradientStops().Append(s0);
        lg.GradientStops().Append(s1);
        lg.GradientStops().Append(s2);
        return lg;
    }

    // Top-lit machined metallic / stealth bevel border (bright top chamfer -> hairline -> deep bottom shadow).
    [[nodiscard]] static muxm::LinearGradientBrush make_machined_bevel_rim_brush(
        const EffectivePalette& pal,
        betteram::core::Rgba8 secondary,
        bool stealth) {
        muxm::LinearGradientBrush lg;
        lg.StartPoint({0.5f, 0.0f});
        lg.EndPoint({0.5f, 1.0f});
        const auto top_col = stealth
            ? blend_rgb(pal.hairline, secondary.a > 0 ? secondary : pal.accent, pal.is_light ? 0.30f : 0.42f)
            : (pal.is_light ? lighten_rgb(pal.hairline, 0.55f) : lighten_rgb(pal.hairline, 0.28f));
        const auto mid_col = pal.hairline;
        const auto bot_col = pal.is_light ? scale_rgb(pal.hairline, 0.78f) : scale_rgb(pal.hairline, 0.45f);
        muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(top_col, 255)));
        muxm::GradientStop s1; s1.Offset(0.32); s1.Color(to_winrt_color(with_alpha(mid_col, 255)));
        muxm::GradientStop s2; s2.Offset(1.00); s2.Color(to_winrt_color(with_alpha(bot_col, 255)));
        lg.GradientStops().Append(s0);
        lg.GradientStops().Append(s1);
        lg.GradientStops().Append(s2);
        return lg;
    }

    // Dual-tone diagonal neon / atmospheric rim border.
    [[nodiscard]] static muxm::LinearGradientBrush make_accent_rim_brush(
        betteram::core::Rgba8 primary,
        betteram::core::Rgba8 secondary,
        std::uint8_t alpha) {
        muxm::LinearGradientBrush lg;
        lg.StartPoint({0.0f, 0.0f});
        lg.EndPoint({1.0f, 1.0f});
        const auto col_b = (secondary.a > 0) ? secondary : lighten_rgb(primary, 0.22f);
        muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(primary, alpha)));
        muxm::GradientStop s1; s1.Offset(0.55); s1.Color(to_winrt_color(with_alpha(blend_rgb(primary, col_b, 0.5f), static_cast<std::uint8_t>(alpha * 0.72))));
        muxm::GradientStop s2; s2.Offset(1.00); s2.Color(to_winrt_color(with_alpha(col_b, alpha)));
        lg.GradientStops().Append(s0);
        lg.GradientStops().Append(s1);
        lg.GradientStops().Append(s2);
        return lg;
    }

    // Subtle non-intrusive overhead theater spotlight (CinemaVelvet) or environmental horizon canopy (Atmospheric).
    [[nodiscard]] static muxm::LinearGradientBrush make_ambient_canopy_brush(
        const EffectivePalette& pal,
        const ThemeVisualProfile& prof) {
        muxm::LinearGradientBrush lg;
        const bool is_cinema = (prof.material == betteram::core::ThemeMaterial::CinemaVelvet);
        lg.StartPoint(is_cinema ? winrt::Windows::Foundation::Point{0.5f, 0.0f}
                                : winrt::Windows::Foundation::Point{0.0f, 0.0f});
        lg.EndPoint(is_cinema ? winrt::Windows::Foundation::Point{0.5f, 0.65f}
                              : winrt::Windows::Foundation::Point{1.0f, 0.78f});
        const auto col_a = (prof.accent_secondary.a > 0) ? prof.accent_secondary : pal.accent;
        const auto col_b = pal.accent;
        const std::uint8_t a0 = pal.is_light ? (is_cinema ? 18u : 28u) : (is_cinema ? 34u : 46u);
        const std::uint8_t a1 = pal.is_light ? (is_cinema ? 6u : 12u) : (is_cinema ? 10u : 18u);
        muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(col_a, a0)));
        muxm::GradientStop s1; s1.Offset(0.42); s1.Color(to_winrt_color(with_alpha(col_b, a1)));
        muxm::GradientStop s2; s2.Offset(1.00); s2.Color(wui::Color{0, col_b.r, col_b.g, col_b.b});
        lg.GradientStops().Append(s0);
        lg.GradientStops().Append(s1);
        lg.GradientStops().Append(s2);
        return lg;
    }

    // Material-native sidebar surface, divider, and corner geometry helpers across all 10 ThemeMaterial archetypes.
    [[nodiscard]] static double sidebar_nav_corner_radius(betteram::core::ThemeMaterial mat) noexcept {
        using TM = betteram::core::ThemeMaterial;
        switch (mat) {
            case TM::LiquidGlass:
            case TM::CinemaVelvet: return 10.0;
            case TM::Atmospheric:
            case TM::PureOled:     return 8.0;
            case TM::EditorialPaper:
            case TM::HardwareRack:
            case TM::CyberHud:     return 4.0;
            case TM::Mica:
            case TM::StealthMatte:
            case TM::EditorMatte:
            default:               return 6.0;
        }
    }

    [[nodiscard]] static double sidebar_search_corner_radius(betteram::core::ThemeMaterial mat) noexcept {
        using TM = betteram::core::ThemeMaterial;
        switch (mat) {
            case TM::LiquidGlass:
            case TM::CinemaVelvet:   return 16.0;
            case TM::Atmospheric:    return 14.0;
            case TM::PureOled:       return 12.0;
            case TM::Mica:           return 10.0;
            case TM::EditorialPaper: return 6.0;
            case TM::HardwareRack:
            case TM::CyberHud:       return 4.0;
            case TM::StealthMatte:
            case TM::EditorMatte:
            default:                 return 8.0;
        }
    }

    [[nodiscard]] static std::uint8_t sidebar_nav_selected_alpha(
        betteram::core::ThemeMaterial mat,
        bool is_light) noexcept {
        using TM = betteram::core::ThemeMaterial;
        switch (mat) {
            case TM::PureOled:
            case TM::CyberHud:       return is_light ? 34u : 44u;
            case TM::CinemaVelvet:
            case TM::Atmospheric:    return is_light ? 30u : 40u;
            case TM::EditorialPaper: return is_light ? 24u : 30u;
            case TM::HardwareRack:
            case TM::StealthMatte:
            case TM::EditorMatte:
            default:                 return is_light ? 28u : 36u;
        }
    }

    [[nodiscard]] static muxm::Brush make_sidebar_material_brush(
        const EffectivePalette& pal,
        const ThemeVisualProfile& prof,
        bool is_backdrop_transparent) {
        if (is_backdrop_transparent) {
            return muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}).as<muxm::Brush>();
        }
        using TM = betteram::core::ThemeMaterial;
        switch (prof.material) {
            case TM::StealthMatte:
                return make_stealth_carbon_brush(pal, false).as<muxm::Brush>();
            case TM::HardwareRack:
                return make_hardware_faceplate_brush(pal, false).as<muxm::Brush>();
            case TM::PureOled:
                return muxm::SolidColorBrush(to_winrt_color(pal.surface)).as<muxm::Brush>();
            case TM::CinemaVelvet: {
                // Soft directional stage-spill along top-right seam melting into deep theater velvet.
                muxm::LinearGradientBrush lg;
                lg.StartPoint({1.0f, 0.0f});
                lg.EndPoint({0.12f, 0.92f});
                const auto spill_hi = blend_rgb(pal.surface, pal.accent, pal.is_light ? 0.08f : 0.14f);
                const auto spill_mid = blend_rgb(pal.surface, pal.accent, pal.is_light ? 0.03f : 0.05f);
                const auto velvet_bot = pal.is_light ? scale_rgb(pal.surface, 0.97f) : scale_rgb(pal.surface, 0.86f);
                muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(spill_hi, 255)));
                muxm::GradientStop s1; s1.Offset(0.36); s1.Color(to_winrt_color(with_alpha(spill_mid, 255)));
                muxm::GradientStop s2; s2.Offset(0.72); s2.Color(to_winrt_color(with_alpha(pal.surface, 255)));
                muxm::GradientStop s3; s3.Offset(1.00); s3.Color(to_winrt_color(with_alpha(velvet_bot, 255)));
                lg.GradientStops().Append(s0);
                lg.GradientStops().Append(s1);
                lg.GradientStops().Append(s2);
                lg.GradientStops().Append(s3);
                return lg.as<muxm::Brush>();
            }
            case TM::Atmospheric: {
                // Soft environmental horizon wash blending primary and secondary accents into surface.
                muxm::LinearGradientBrush lg;
                lg.StartPoint({0.15f, 0.0f});
                lg.EndPoint({0.85f, 1.0f});
                const auto col_bot = (prof.accent_secondary.a > 0) ? prof.accent_secondary : pal.accent;
                const auto top_wash = blend_rgb(pal.surface, pal.accent, pal.is_light ? 0.09f : 0.13f);
                const auto mid_wash = blend_rgb(pal.surface, pal.accent, pal.is_light ? 0.03f : 0.04f);
                const auto bot_wash = blend_rgb(pal.surface, col_bot, pal.is_light ? 0.06f : 0.09f);
                muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(top_wash, 255)));
                muxm::GradientStop s1; s1.Offset(0.48); s1.Color(to_winrt_color(with_alpha(mid_wash, 255)));
                muxm::GradientStop s2; s2.Offset(1.00); s2.Color(to_winrt_color(with_alpha(bot_wash, 255)));
                lg.GradientStops().Append(s0);
                lg.GradientStops().Append(s1);
                lg.GradientStops().Append(s2);
                return lg.as<muxm::Brush>();
            }
            case TM::EditorialPaper: {
                // Archival paper rail with delicate top-to-bottom natural stock shading.
                muxm::LinearGradientBrush lg;
                lg.StartPoint({0.5f, 0.0f});
                lg.EndPoint({0.5f, 1.0f});
                const auto top_paper = pal.is_light ? lighten_rgb(pal.surface, 0.08f) : lighten_rgb(pal.surface, 0.03f);
                const auto bot_paper = pal.is_light ? scale_rgb(pal.surface, 0.97f) : scale_rgb(pal.surface, 0.92f);
                muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(top_paper, 255)));
                muxm::GradientStop s1; s1.Offset(0.55); s1.Color(to_winrt_color(with_alpha(pal.surface, 255)));
                muxm::GradientStop s2; s2.Offset(1.00); s2.Color(to_winrt_color(with_alpha(bot_paper, 255)));
                lg.GradientStops().Append(s0);
                lg.GradientStops().Append(s1);
                lg.GradientStops().Append(s2);
                return lg.as<muxm::Brush>();
            }
            case TM::CyberHud: {
                // Crisp matte HUD rail with restrained top-left accent emission and bottom secondary counter-glow.
                muxm::LinearGradientBrush lg;
                lg.StartPoint({0.0f, 0.0f});
                lg.EndPoint({0.75f, 0.88f});
                const auto col_sec = (prof.accent_secondary.a > 0) ? prof.accent_secondary : pal.accent;
                const auto top_hud = blend_rgb(pal.surface, pal.accent, pal.is_light ? 0.09f : 0.14f);
                const auto mid_hud = blend_rgb(pal.surface, pal.accent, pal.is_light ? 0.02f : 0.04f);
                const auto bot_hud = blend_rgb(pal.surface, col_sec, pal.is_light ? 0.05f : 0.08f);
                muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(top_hud, 255)));
                muxm::GradientStop s1; s1.Offset(0.34); s1.Color(to_winrt_color(with_alpha(mid_hud, 255)));
                muxm::GradientStop s2; s2.Offset(0.80); s2.Color(to_winrt_color(with_alpha(pal.surface, 255)));
                muxm::GradientStop s3; s3.Offset(1.00); s3.Color(to_winrt_color(with_alpha(bot_hud, 255)));
                lg.GradientStops().Append(s0);
                lg.GradientStops().Append(s1);
                lg.GradientStops().Append(s2);
                lg.GradientStops().Append(s3);
                return lg.as<muxm::Brush>();
            }
            case TM::EditorMatte:
            default: {
                // Authentic IDE explorer rail: subtle top accent whisper fading into calm matte depth.
                muxm::LinearGradientBrush lg;
                lg.StartPoint({0.5f, 0.0f});
                lg.EndPoint({0.5f, 1.0f});
                const auto top_ed = blend_rgb(pal.surface, pal.accent, pal.is_light ? 0.05f : 0.08f);
                const auto bot_ed = pal.is_light ? scale_rgb(pal.surface, 0.98f) : scale_rgb(pal.surface, 0.92f);
                muxm::GradientStop s0; s0.Offset(0.00); s0.Color(to_winrt_color(with_alpha(top_ed, 255)));
                muxm::GradientStop s1; s1.Offset(0.38); s1.Color(to_winrt_color(with_alpha(pal.surface, 255)));
                muxm::GradientStop s2; s2.Offset(1.00); s2.Color(to_winrt_color(with_alpha(bot_ed, 255)));
                lg.GradientStops().Append(s0);
                lg.GradientStops().Append(s1);
                lg.GradientStops().Append(s2);
                return lg.as<muxm::Brush>();
            }
        }
    }

    [[nodiscard]] static muxm::Brush make_sidebar_seam_brush(
        const EffectivePalette& pal,
        const ThemeVisualProfile& prof) {
        using TM = betteram::core::ThemeMaterial;
        if (prof.material == TM::StealthMatte || prof.material == TM::HardwareRack) {
            return make_machined_bevel_rim_brush(pal, prof.accent_secondary, prof.material == TM::StealthMatte).as<muxm::Brush>();
        }
        muxm::LinearGradientBrush lg;
        lg.StartPoint({0.5f, 0.0f});
        lg.EndPoint({0.5f, 1.0f});
        if (prof.material == TM::CyberHud) {
            const auto col_b = (prof.accent_secondary.a > 0) ? prof.accent_secondary : pal.accent;
            const std::uint8_t a = pal.is_light ? 74u : 88u;
            muxm::GradientStop s0; s0.Offset(0.00); s0.Color(wui::Color{0, pal.accent.r, pal.accent.g, pal.accent.b});
            muxm::GradientStop s1; s1.Offset(0.14); s1.Color(to_winrt_color(with_alpha(pal.accent, a)));
            muxm::GradientStop s2; s2.Offset(0.86); s2.Color(to_winrt_color(with_alpha(col_b, a)));
            muxm::GradientStop s3; s3.Offset(1.00); s3.Color(wui::Color{0, col_b.r, col_b.g, col_b.b});
            lg.GradientStops().Append(s0);
            lg.GradientStops().Append(s1);
            lg.GradientStops().Append(s2);
            lg.GradientStops().Append(s3);
            return lg.as<muxm::Brush>();
        }
        const auto seam_col = blend_rgb(pal.hairline, pal.accent, prof.material == TM::Atmospheric ? 0.24f : 0.14f);
        const std::uint8_t seam_a = pal.is_light ? 145u : 130u;
        muxm::GradientStop s0; s0.Offset(0.00); s0.Color(wui::Color{0, seam_col.r, seam_col.g, seam_col.b});
        muxm::GradientStop s1; s1.Offset(0.10); s1.Color(to_winrt_color(with_alpha(seam_col, seam_a)));
        muxm::GradientStop s2; s2.Offset(0.90); s2.Color(to_winrt_color(with_alpha(seam_col, seam_a)));
        muxm::GradientStop s3; s3.Offset(1.00); s3.Color(wui::Color{0, seam_col.r, seam_col.g, seam_col.b});
        lg.GradientStops().Append(s0);
        lg.GradientStops().Append(s1);
        lg.GradientStops().Append(s2);
        lg.GradientStops().Append(s3);
        return lg.as<muxm::Brush>();
    }

    [[nodiscard]] static muxm::LinearGradientBrush make_sidebar_footer_divider_brush(
        const EffectivePalette& pal,
        bool is_liquid_glass) {
        muxm::LinearGradientBrush lg;
        lg.StartPoint({0.0f, 0.5f});
        lg.EndPoint({1.0f, 0.5f});
        const auto base_col = is_liquid_glass
            ? betteram::core::Rgba8{255, 255, 255, 255}
            : blend_rgb(pal.hairline, pal.accent, 0.16f);
        const std::uint8_t mid_a = is_liquid_glass
            ? (pal.is_light ? 120u : 56u)
            : (pal.is_light ? 115u : 95u);
        muxm::GradientStop s0; s0.Offset(0.00); s0.Color(wui::Color{0, base_col.r, base_col.g, base_col.b});
        muxm::GradientStop s1; s1.Offset(0.16); s1.Color(to_winrt_color(with_alpha(base_col, mid_a)));
        muxm::GradientStop s2; s2.Offset(0.84); s2.Color(to_winrt_color(with_alpha(base_col, mid_a)));
        muxm::GradientStop s3; s3.Offset(1.00); s3.Color(wui::Color{0, base_col.r, base_col.g, base_col.b});
        lg.GradientStops().Append(s0);
        lg.GradientStops().Append(s1);
        lg.GradientStops().Append(s2);
        lg.GradientStops().Append(s3);
        return lg;
    }

    struct ThemeRestoreBag {
        std::vector<SavedPanel> saved_panels;
        std::vector<SavedBorder> saved_borders;
        std::vector<SavedText> saved_texts;
        std::vector<SavedControl> saved_controls;
        std::vector<SavedContentPresenter> saved_content_presenters;
        std::vector<SavedShapeFill> saved_shape_fills;
        std::vector<SavedOpacity> saved_opacities;
        std::vector<SavedBrushColor> saved_brush_colors;
        std::vector<SavedAcrylicBrush> saved_acrylic_brushes;
        std::vector<SavedDictEntry> saved_dict_entries;
        std::vector<winrt::weak_ref<mux::FrameworkElement>> theme_refresh_targets;
        mux::ElementTheme original_root_theme{mux::ElementTheme::Default};
        bool has_saved_root_theme{false};
        muxm::SystemBackdrop original_system_backdrop{nullptr};
        bool has_saved_system_backdrop{false};

        void restore(const mux::Window& target_win) {
            for (auto it = saved_panels.rbegin(); it != saved_panels.rend(); ++it) {
                if (auto p = it->panel.get()) {
                    try { p.Background(it->original_bg); } catch (...) {}
                }
            }
            for (auto it = saved_borders.rbegin(); it != saved_borders.rend(); ++it) {
                if (auto b = it->border.get()) {
                    try {
                        b.Background(it->original_bg);
                        b.BorderBrush(it->original_stroke);
                        b.BorderThickness(it->original_thickness);
                        b.CornerRadius(it->original_radius);
                    } catch (...) {}
                }
            }
            for (auto it = saved_texts.rbegin(); it != saved_texts.rend(); ++it) {
                if (auto t = it->tb.get()) {
                    try {
                        t.Foreground(it->original_fg);
                        if (it->original_font) t.FontFamily(it->original_font);
                    } catch (...) {}
                }
            }
            for (auto it = saved_controls.rbegin(); it != saved_controls.rend(); ++it) {
                if (auto c = it->ctrl.get()) {
                    try {
                        if (it->restore_bg) c.Background(it->original_bg);
                        if (it->restore_fg) c.Foreground(it->original_fg);
                        if (it->restore_radius) {
                            if (it->clear_radius_on_restore) {
                                c.ClearValue(muxc::Control::CornerRadiusProperty());
                            } else {
                                c.CornerRadius(it->original_radius);
                            }
                        }
                    } catch (...) {}
                }
            }
            for (auto it = saved_content_presenters.rbegin(); it != saved_content_presenters.rend(); ++it) {
                if (auto cp = it->cp.get()) {
                    try { cp.Background(it->original_bg); } catch (...) {}
                }
            }
            for (auto it = saved_shape_fills.rbegin(); it != saved_shape_fills.rend(); ++it) {
                if (auto s = it->shape.get()) {
                    try { s.Fill(it->original_fill); } catch (...) {}
                }
            }
            for (auto it = saved_opacities.rbegin(); it != saved_opacities.rend(); ++it) {
                if (auto fe = it->fe.get()) {
                    try { fe.Opacity(it->original_opacity); } catch (...) {}
                }
            }
            for (auto it = saved_brush_colors.rbegin(); it != saved_brush_colors.rend(); ++it) {
                if (auto br = it->brush.get()) {
                    try { br.Color(it->original_color); } catch (...) {}
                }
            }
            for (auto it = saved_acrylic_brushes.rbegin(); it != saved_acrylic_brushes.rend(); ++it) {
                if (auto ac = it->brush.get()) {
                    try {
                        ac.TintColor(it->original_tint);
                        ac.FallbackColor(it->original_fallback);
                    } catch (...) {}
                }
            }
            for (auto it = saved_dict_entries.rbegin(); it != saved_dict_entries.rend(); ++it) {
                if (auto dict = it->dict.get()) {
                    try {
                        const auto bkey = winrt::box_value(winrt::hstring(it->key));
                        if (it->existed) {
                            dict.Insert(bkey, it->original_val);
                        } else if (dict.HasKey(bkey)) {
                            dict.Remove(bkey);
                        }
                    } catch (...) {}
                }
            }
            for (const auto& wt : theme_refresh_targets) {
                if (auto fe = wt.get()) {
                    try { fe.RequestedTheme(mux::ElementTheme::Default); } catch (...) {}
                }
            }
            if (has_saved_system_backdrop && target_win) {
                try {
                    target_win.SystemBackdrop(original_system_backdrop);
                } catch (...) {}
            }
            if (has_saved_root_theme && target_win) {
                try {
                    if (auto root = target_win.Content().try_as<mux::FrameworkElement>()) {
                        const auto bounce = (original_root_theme == mux::ElementTheme::Light)
                                                ? mux::ElementTheme::Dark
                                                : mux::ElementTheme::Light;
                        root.RequestedTheme(bounce);
                        root.RequestedTheme(original_root_theme);
                    }
                } catch (...) {}
            }
            clear();
        }

        void clear() {
            saved_panels.clear();
            saved_borders.clear();
            saved_texts.clear();
            saved_controls.clear();
            saved_content_presenters.clear();
            saved_shape_fills.clear();
            saved_opacities.clear();
            saved_brush_colors.clear();
            saved_acrylic_brushes.clear();
            saved_dict_entries.clear();
            theme_refresh_targets.clear();
            has_saved_root_theme = false;
            original_system_backdrop = nullptr;
            has_saved_system_backdrop = false;
        }
    };

    // Separate restoration layer exclusively for Visual/Layout/Lyrics/Motion/HUD effects!
    struct FxRestoreBag {
        struct InjectedChild {
            winrt::weak_ref<muxc::Panel> parent;
            winrt::weak_ref<mux::UIElement> child;
        };
        struct SavedGridFx {
            winrt::weak_ref<muxc::Grid> grid;
            muxm::Brush original_bg{nullptr};
            muxm::Brush original_border_brush{nullptr};
            mux::Thickness original_border_thickness{};
            mux::CornerRadius original_corner_radius{};
            mux::Thickness original_margin{};
            mux::Thickness original_padding{};
        };
        struct SavedBorderFx {
            winrt::weak_ref<muxc::Border> border;
            muxm::Brush original_bg{nullptr};
            muxm::Brush original_stroke{nullptr};
            mux::Thickness original_thickness{};
            mux::CornerRadius original_radius{};
            mux::Thickness original_margin{};
        };
        struct SavedControlFx {
            winrt::weak_ref<muxc::Control> ctrl;
            muxm::Brush original_bg{nullptr};
            muxm::Brush original_fg{nullptr};
            muxm::Brush original_border_brush{nullptr};
            mux::Thickness original_border_thickness{};
            mux::CornerRadius original_radius{};
            mux::Thickness original_padding{};
            mux::Thickness original_margin{};
            double original_min_height{0.0};
            double original_height{std::numeric_limits<double>::quiet_NaN()};
        };
        struct SavedFrameworkLayout {
            winrt::weak_ref<mux::FrameworkElement> fe;
            mux::Thickness original_margin{};
            double original_min_height{0.0};
            double original_height{std::numeric_limits<double>::quiet_NaN()};
            double original_max_width{std::numeric_limits<double>::infinity()};
            mux::HorizontalAlignment original_h_align{mux::HorizontalAlignment::Stretch};
            mux::VerticalAlignment original_v_align{mux::VerticalAlignment::Stretch};
        };
        struct SavedTextFx {
            winrt::weak_ref<muxc::TextBlock> tb;
            muxm::Brush original_fg{nullptr};
            double original_font_size{14.0};
            winrt::Windows::UI::Text::FontWeight original_font_weight{};
            mux::TextAlignment original_text_alignment{mux::TextAlignment::Left};
            mux::HorizontalAlignment original_h_align{mux::HorizontalAlignment::Left};
            double original_opacity{1.0};
        };
        struct SavedTransformFx {
            winrt::weak_ref<mux::FrameworkElement> fe;
            muxm::Transform original_transform{nullptr};
            winrt::Windows::Foundation::Point original_origin{0.0f, 0.0f};
        };
        struct SavedPointerHook {
            winrt::weak_ref<mux::UIElement> el;
            winrt::event_token moved_token{};
            winrt::event_token exited_token{};
            bool has_moved{false};
            bool has_exited{false};
        };
        struct SavedGridColDef {
            std::uint32_t index{0};
            mux::GridLength original_width{};
            double original_min_width{0.0};
            double original_max_width{std::numeric_limits<double>::infinity()};
        };
        struct SavedPlaybarLayout {
            bool active{false};
            winrt::weak_ref<muxc::Grid> host_grid;
            winrt::event_token host_size_token{};
            bool has_host_size_token{false};
            bool modified_row0{false};
            mux::GridLength original_row0_height{};
            winrt::weak_ref<muxc::Grid> transport_bar;
            std::int32_t original_bar_row{0};
            std::int32_t original_bar_row_span{1};
            mux::VerticalAlignment original_bar_v_align{mux::VerticalAlignment::Top};
            mux::HorizontalAlignment original_bar_h_align{mux::HorizontalAlignment::Stretch};
            double original_bar_width{std::numeric_limits<double>::quiet_NaN()};
            double original_bar_min_width{0.0};
            double original_bar_max_width{std::numeric_limits<double>::infinity()};
            std::int32_t original_bar_z_index{0};
            std::vector<SavedGridColDef> original_bar_cols;
            winrt::weak_ref<mux::FrameworkElement> content_split;
            mux::Thickness original_split_margin{};
            std::int32_t original_split_row{0};
            std::int32_t original_split_row_span{1};
            winrt::weak_ref<mux::FrameworkElement> exchange_overlay;
            mux::Thickness original_exchange_margin{};
            std::int32_t original_exchange_row{0};
            std::int32_t original_exchange_row_span{1};
            std::int32_t original_exchange_z_index{50};
            winrt::weak_ref<mux::FrameworkElement> backdrop_fe;
            mux::Visibility original_backdrop_vis{mux::Visibility::Visible};
            winrt::weak_ref<mux::FrameworkElement> occlusion_fe;
            mux::Visibility original_occlusion_vis{mux::Visibility::Visible};
            double original_occlusion_width{std::numeric_limits<double>::quiet_NaN()};
            double original_occlusion_min_width{0.0};
            winrt::weak_ref<muxc::Grid> occlusion_col_grid;
            std::uint32_t occlusion_col_index{0};
            bool modified_occlusion_col{false};
            mux::GridLength original_occlusion_col_width{};
            double original_occlusion_col_min_width{0.0};
            winrt::weak_ref<mux::FrameworkElement> lcd_wrapper_fe;
            bool modified_lcd_wrapper{false};
            double original_lcd_wrapper_width{std::numeric_limits<double>::quiet_NaN()};
            double original_lcd_wrapper_min_width{0.0};
            double original_lcd_wrapper_max_width{std::numeric_limits<double>::infinity()};
            mux::HorizontalAlignment original_lcd_wrapper_h_align{mux::HorizontalAlignment::Stretch};
            mux::Thickness original_lcd_wrapper_margin{};
            winrt::weak_ref<mux::FrameworkElement> lcd_fe;
            bool modified_lcd{false};
            double original_lcd_width{std::numeric_limits<double>::quiet_NaN()};
            double original_lcd_min_width{0.0};
            double original_lcd_max_width{std::numeric_limits<double>::infinity()};
            mux::HorizontalAlignment original_lcd_h_align{mux::HorizontalAlignment::Stretch};
        };
        struct SavedNavView {
            winrt::weak_ref<muxc::NavigationView> nav;
            bool original_is_pane_open{true};
            muxc::NavigationViewPaneDisplayMode original_display_mode{muxc::NavigationViewPaneDisplayMode::Auto};
        };

        std::vector<InjectedChild> injected;
        std::vector<SavedGridFx> grids;
        std::vector<SavedBorderFx> borders;
        std::vector<SavedControlFx> controls;
        std::vector<SavedFrameworkLayout> layouts;
        std::vector<SavedTextFx> texts;
        std::vector<SavedTransformFx> transforms;
        std::vector<SavedTransformFx> mini_transforms;
        std::vector<SavedGridFx> mini_fx_grids;
        std::vector<SavedBorderFx> mini_fx_borders;
        std::vector<SavedControlFx> mini_fx_controls;
        std::vector<SavedPointerHook> pointer_hooks;
        SavedPlaybarLayout playbar;
        std::vector<SavedNavView> nav_views;
        std::vector<SavedDictEntry> dict_entries;
        std::vector<winrt::weak_ref<mux::FrameworkElement>> theme_bounce_targets;
        std::unordered_set<void*> touched_grids;
        std::unordered_set<void*> touched_borders;
        std::unordered_set<void*> touched_controls;
        std::unordered_set<void*> touched_layouts;
        std::unordered_map<void*, std::size_t> text_fx_index;
        std::unordered_set<void*> touched_transforms;
        std::unordered_set<void*> touched_mini_transforms;
        std::unordered_set<void*> touched_mini_fx_grids;
        std::unordered_set<void*> touched_mini_fx_borders;
        std::unordered_set<void*> touched_mini_fx_controls;

        void clear_tracking() {
            injected.clear();
            grids.clear();
            borders.clear();
            controls.clear();
            layouts.clear();
            texts.clear();
            transforms.clear();
            mini_transforms.clear();
            mini_fx_grids.clear();
            mini_fx_borders.clear();
            mini_fx_controls.clear();
            pointer_hooks.clear();
            playbar = {};
            nav_views.clear();
            dict_entries.clear();
            theme_bounce_targets.clear();
            touched_grids.clear();
            touched_borders.clear();
            touched_controls.clear();
            touched_layouts.clear();
            text_fx_index.clear();
            touched_transforms.clear();
            touched_mini_transforms.clear();
            touched_mini_fx_grids.clear();
            touched_mini_fx_borders.clear();
            touched_mini_fx_controls.clear();
        }
    };

    ThemeRestoreBag main_saved;
    ThemeRestoreBag mini_saved;
    FxRestoreBag fx_saved;
    std::unordered_map<std::wstring, winrt::Windows::Foundation::IInspectable> saved_app_resources;

    bool unhandled_hooked{false};
    bool main_closed_hooked{false};
    winrt::event_token main_closed_token{};
    bool window_closing{false};
    bool theme_applied{false};
    std::shared_ptr<const betteram::core::CompiledThemeSnapshot> current_snapshot;
    muxc::Frame content_frame{nullptr};
    mux::FrameworkElement modal_presenter{nullptr};
    bool nav_hooked{false};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer nav_restyle_timer{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer scroll_sync_timer{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer mini_restyle_timer{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer fx_anim_timer{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer playback_poll_timer{nullptr};

    // Smooth 60 Hz animated theme transition veil (outgoing cross-fade + incoming liquid accent sweep)
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer theme_anim_timer{nullptr};
    winrt::weak_ref<muxc::Panel> theme_veil_parent;
    muxc::Grid theme_veil_grid{nullptr};
    muxc::Border theme_veil_curtain{nullptr};
    muxm::TranslateTransform theme_veil_curtain_xform{nullptr};
    muxc::Border theme_veil_sweep{nullptr};
    muxm::CompositeTransform theme_veil_sweep_xform{nullptr};
    std::chrono::steady_clock::time_point theme_anim_start{};
    double theme_anim_duration_ms{920.0};
    double theme_anim_start_curtain_opacity{0.92};
    double theme_anim_host_width{1400.0};
    bool theme_anim_active{false};
    bool has_last_applied_palette{false};
    betteram::core::Rgba8 last_applied_canvas{24, 24, 28, 255};
    betteram::core::Rgba8 last_applied_accent{250, 35, 59, 255};
    bool last_applied_was_glass{false};

    // Audio telemetry shared memory (opened lazily from log_dir.parent_path())
    AudioTelemetryShmHandle audio_shm;

    // MiniPlayer tracking state
    mux::Window mini_window{nullptr};
    void* mini_window_abi{nullptr};
    winrt::event_token mini_closed_token{};
    bool mini_closed_hooked{false};
    winrt::weak_ref<mux::FrameworkElement> mini_size_target;
    winrt::event_token mini_size_token{};
    bool mini_size_hooked{false};
    bool mini_themed{false};
    std::string mini_applied_theme_sig;
    bool mini_tree_dumped{false};
    bool mini_null_content_logged{false};
    bool logged_secondary_hwnd_hint{false};
    std::unordered_set<void*> mini_refreshed_controls;

    // Visual effects & live HUD state
    mutable std::mutex fx_mu;
    LiveVisualEffectFlags pending_fx{};
    LiveVisualEffectFlags active_fx{};
    bool has_applied_fx{false};
    std::mutex hud_mu;
    std::string hud_badge_text{"48k · 32b"};
    float hud_energy_level{0.0f};
    std::atomic<bool> hud_update_pending{false};
    std::atomic<bool> hud_fx_interested{false};

    // Live references to active injected FX widgets (strong refs cleared on UI thread in restore_fx_only_on_ui_thread)
    muxc::TextBlock signal_pill_txt{nullptr};
    muxc::Border beat_bar_border{nullptr};
    winrt::weak_ref<muxc::Grid> beat_bar_host_grid;
    muxm::LinearGradientBrush beat_bar_brush{nullptr};
    muxc::Border album_glow_border{nullptr};
    muxc::Grid accent_glow_root{nullptr};
    muxm::RadialGradientBrush accent_glow_aura_brush{nullptr};
    muxm::LinearGradientBrush accent_glow_beam_brush{nullptr};
    muxm::LinearGradientBrush lyrics_wash_brush{nullptr};
    muxc::Border hover_time_pill{nullptr};
    muxc::TextBlock hover_time_txt{nullptr};
    muxm::TranslateTransform hover_time_xform{nullptr};
    float ui_smoothed_energy{0.0f};
    double ui_anim_phase{0.0};
    double cover_breath_phase{0.0};
    double vinyl_angle_deg{0.0};
    int lyrics_tick_div{0};
    int cover_rescan_div{0};

    // Animated cover & spinning vinyl live targets (store weak_ref<FrameworkElement> so
    // RenderTransform() stays alive for the element's full visual-tree lifetime with zero UAF!)
    struct AnimatedCoverTarget {
        winrt::weak_ref<mux::FrameworkElement> fe;
        bool is_hero{false};
        double phase_offset{0.0};
    };
    std::vector<AnimatedCoverTarget> animated_cover_targets;
    std::unordered_set<void*> animated_cover_abis;
    std::vector<winrt::weak_ref<mux::FrameworkElement>> vinyl_main_targets;
    std::unordered_set<void*> vinyl_main_abis;
    std::vector<winrt::weak_ref<mux::FrameworkElement>> vinyl_mini_targets;
    std::unordered_set<void*> vinyl_mini_abis;

    // Floating Song Info / Studio Info card widgets (strong WinRT handles cleared on UI thread
    // in restore_fx_only_on_ui_thread() so collapse/close buttons and 1 Hz updates never lose their CCW peer!)
    muxc::Border song_info_card{nullptr};
    muxc::StackPanel song_info_body{nullptr};
    muxc::Button song_info_collapse_btn{nullptr};
    muxc::TextBlock song_info_title_txt{nullptr};
    muxc::TextBlock song_info_artist_txt{nullptr};
    muxc::TextBlock song_info_format_txt{nullptr};
    muxc::TextBlock song_info_bpm_key_txt{nullptr};
    muxc::TextBlock song_info_dsp_txt{nullptr};
    muxc::Border song_info_swatch{nullptr};
    muxc::TextBlock song_info_swatch_hex_txt{nullptr};
    bool song_info_collapsed{false};
    bool song_info_dismissed{false};

    // Live playback snapshot & track-change observer (Discord RPC, Last.fm, SQLite Listening Stats)
    mutable std::mutex playback_mu;
    LivePlaybackSnapshot latest_playback{};
    LivePlaybackSnapshot last_notified_playback{};
    bool has_notified_playback{false};
    PlaybackObserver playback_observer;
    std::string ext_title;
    std::string ext_artist;
    std::string ext_album;
    double ext_position_sec{0.0};
    double ext_duration_sec{0.0};
    bool ext_is_playing{false};
    std::uint64_t ext_updated_tick_ms{0};

    // Direct #LCDScrubber.ValueChanged hook for 0 ms exact-second & seek clock anchoring
    void* hooked_scrubber_abi{nullptr};
    winrt::weak_ref<muxc::Slider> hooked_scrubber;
    winrt::event_token hooked_scrubber_token{};

    // Full-Screen Beat-Reactive Cinema Visualizer (#BETTERAM_CinemaVisualizer, ZIndex=150)
    // Strong WinRT handles owned strictly for the lifetime of the open visualizer and cleared
    // on the UI thread in teardown_visualizer_on_ui_thread() / ~LiveXamlEngine() so WinUI 3
    // never expires weak_ref peers for lightweight shapes, borders, transforms, or brushes.
    struct VisualizerUiRefs {
        muxc::Grid root_grid{nullptr};
        muxc::Border aurora_border{nullptr};
        muxm::RadialGradientBrush aurora_brush{nullptr};
        std::vector<muxc::Button> mode_buttons;
        std::vector<mux::UIElement> mode_panels;

        // Mode 0: Cinema Bars (32 mirrored glowing rounded bars + peak-hold caps)
        std::vector<mux::Shapes::Rectangle> bar_upper;
        std::vector<mux::Shapes::Rectangle> bar_lower;
        std::vector<mux::Shapes::Rectangle> bar_peak;
        std::vector<muxm::TranslateTransform> bar_peak_xform;
        muxc::Grid bars_stage{nullptr};

        // Mode 1: Radial Halo (32 rotated bars + beat-reactive center badge)
        std::vector<mux::Shapes::Rectangle> radial_bars;
        muxc::Border radial_glow{nullptr};
        muxm::ScaleTransform radial_glow_scale{nullptr};
        muxc::Border radial_badge{nullptr};
        muxm::ScaleTransform radial_badge_scale{nullptr};
        muxc::TextBlock radial_title_txt{nullptr};
        muxc::TextBlock radial_artist_txt{nullptr};
        muxc::TextBlock radial_meta_txt{nullptr};

        // Mode 2: Oscilloscope Ribbon (primary 64-pt Polyline + dim trail + studio telemetry strip)
        muxc::Canvas scope_canvas{nullptr};
        mux::Shapes::Polyline scope_primary{nullptr};
        mux::Shapes::Polyline scope_trail{nullptr};
        muxc::TextBlock scope_lufs_txt{nullptr};
        muxc::TextBlock scope_bpm_txt{nullptr};
        muxc::TextBlock scope_fmt_txt{nullptr};
        muxc::Border scope_beat_dot{nullptr};

        // Mode 3: Lyrics Cinema (bass glow + massive centered lyrics + 60 Hz progress bar + sync pill + 16 mini bars)
        muxc::Border lyrics_glow{nullptr};
        muxm::ScaleTransform lyrics_glow_scale{nullptr};
        muxc::TextBlock lyrics_cur_txt{nullptr};
        muxm::ScaleTransform lyrics_cur_scale{nullptr};
        muxc::Border lyrics_prog_track{nullptr};
        muxc::Border lyrics_prog_fill{nullptr};
        muxc::TextBlock lyrics_next_txt{nullptr};
        muxc::Border lyrics_sync_pill{nullptr};
        muxc::TextBlock lyrics_sync_label_txt{nullptr};
        std::vector<mux::Shapes::Rectangle> lyrics_mini_bars;

        // Top chrome (borderless, centered mode switcher + top-right close, auto-dims softly on pointer idle)
        muxc::Border top_ctrl_bar{nullptr};
        muxc::Button top_close_btn{nullptr};

        // Shared Cinema Footer (borderless bottom vignette + open editorial metadata)
        muxc::Border footer_bar{nullptr};
        muxc::TextBlock footer_title_txt{nullptr};
        muxc::TextBlock footer_sub_txt{nullptr};
        muxc::TextBlock footer_fmt_txt{nullptr};
        muxc::TextBlock footer_bpm_txt{nullptr};

        void clear() noexcept {
            root_grid = nullptr;
            aurora_border = nullptr;
            aurora_brush = nullptr;
            mode_buttons.clear();
            mode_panels.clear();
            bar_upper.clear();
            bar_lower.clear();
            bar_peak.clear();
            bar_peak_xform.clear();
            bars_stage = nullptr;
            radial_bars.clear();
            radial_glow = nullptr;
            radial_glow_scale = nullptr;
            radial_badge = nullptr;
            radial_badge_scale = nullptr;
            radial_title_txt = nullptr;
            radial_artist_txt = nullptr;
            radial_meta_txt = nullptr;
            scope_canvas = nullptr;
            scope_primary = nullptr;
            scope_trail = nullptr;
            scope_lufs_txt = nullptr;
            scope_bpm_txt = nullptr;
            scope_fmt_txt = nullptr;
            scope_beat_dot = nullptr;
            lyrics_glow = nullptr;
            lyrics_glow_scale = nullptr;
            lyrics_cur_txt = nullptr;
            lyrics_cur_scale = nullptr;
            lyrics_prog_track = nullptr;
            lyrics_prog_fill = nullptr;
            lyrics_next_txt = nullptr;
            lyrics_sync_pill = nullptr;
            lyrics_sync_label_txt = nullptr;
            lyrics_mini_bars.clear();
            top_ctrl_bar = nullptr;
            top_close_btn = nullptr;
            footer_bar = nullptr;
            footer_title_txt = nullptr;
            footer_sub_txt = nullptr;
            footer_fmt_txt = nullptr;
            footer_bpm_txt = nullptr;
        }
    };

    std::atomic<bool> visualizer_open{false};
    std::atomic<std::uint8_t> visualizer_mode{0u};
    std::mutex viz_lyric_cb_mu;
    LiveLyricQueryCallback live_lyric_query_cb;
    LyricSyncAdjustCallback lyric_sync_adjust_cb;
    double viz_lyric_flip_boost{0.0};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer viz_timer{nullptr};
    winrt::weak_ref<muxc::Grid> viz_host_grid;
    winrt::weak_ref<mux::UIElement> viz_esc_target;
    winrt::event_token viz_esc_token{};
    bool viz_esc_hooked{false};
    std::shared_ptr<VisualizerUiRefs> viz_ui;

    // Visualizer smoothing & animation state
    std::array<float, 32> viz_smooth_spec{};
    std::array<float, 32> viz_peak_hold{};
    std::array<float, 64> viz_prev_scope{};
    float viz_smooth_beat{0.0f};
    double viz_phase{0.0};
    int viz_meta_tick_div{0};
    std::chrono::steady_clock::time_point viz_last_pointer_move{std::chrono::steady_clock::now()};
    double viz_chrome_opacity{1.0};

    // Externally pushed visualizer lyrics (thread-safe)
    std::mutex viz_lyrics_mu;
    std::string viz_pushed_cur_lyric;
    std::string viz_pushed_next_lyric;
    std::uint64_t viz_pushed_lyric_tick_ms{0};

    // Live Toast Notification Banner (#BETTERAM_ToastBanner, ZIndex=180, IsHitTestVisible=false)
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer toast_timer{nullptr};
    winrt::weak_ref<muxc::Grid> toast_host_grid;
    winrt::weak_ref<muxc::Border> toast_banner;
    winrt::weak_ref<muxc::Border> toast_dot;
    winrt::weak_ref<muxc::TextBlock> toast_title_txt;
    winrt::weak_ref<muxc::TextBlock> toast_sub_txt;

    // A-B Loop execution state (600ms debounce so seek never rapid-fires)
    std::mutex ab_mu;
    bool ab_loop_active{false};
    double ab_loop_a_sec{0.0};
    double ab_loop_b_sec{0.0};
    std::uint64_t ab_last_seek_tick_ms{0};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer ab_loop_timer{nullptr};

    // Native Playbar Sing Microphone Button (#BETTERAM_PlaybarSingBtn) &
    // Floating BetterAM Sing Pro Popover (#BETTERAM_SingPopover, ZIndex=165)
    std::mutex sing_cb_mu;
    SingChangeCallback sing_change_cb;
    std::atomic<bool> sing_popover_open{false};
    bool sing_ui_syncing{false};
    bool sing_btn_in_transport_grid{false};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer sing_popover_timer{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer sing_persist_timer{nullptr};
    winrt::weak_ref<mux::UIElement> sing_esc_target;
    winrt::event_token sing_esc_token{};
    bool sing_esc_hooked{false};

    winrt::weak_ref<muxc::Panel> sing_btn_host_panel;
    winrt::weak_ref<mux::FrameworkElement> sing_root_el;
    winrt::weak_ref<muxc::Grid> sing_popover_host_grid;

    struct SingUiRefs {
        muxc::Button playbar_btn{nullptr};
        mux::Shapes::Rectangle playbar_mic_capsule{nullptr};
        mux::Shapes::Path playbar_mic_cup{nullptr};
        mux::Shapes::Rectangle playbar_mic_stem{nullptr};
        mux::Shapes::Rectangle playbar_mic_base{nullptr};
        muxc::Border playbar_dot{nullptr};

        muxc::Border popover_border{nullptr};
        muxc::Border pop_status_pill{nullptr};
        muxc::TextBlock pop_status_txt{nullptr};
        muxc::Button pop_master_btn{nullptr};
        muxc::Button pop_karaoke_night_btn{nullptr};
        std::array<muxc::Button, 3> pop_mode_btns{nullptr, nullptr, nullptr};
        muxc::TextBlock pop_model_hint_txt{nullptr};
        std::array<muxc::Button, 4> pop_preset_btns{nullptr, nullptr, nullptr, nullptr};
        std::array<muxc::TextBlock, 4> pop_preset_title_txts{nullptr, nullptr, nullptr, nullptr};
        std::array<muxc::TextBlock, 4> pop_preset_sub_txts{nullptr, nullptr, nullptr, nullptr};
        muxc::Slider pop_vocal_slider{nullptr};
        muxc::TextBlock pop_vocal_val_txt{nullptr};
        muxc::Slider pop_inst_slider{nullptr};
        muxc::TextBlock pop_inst_val_txt{nullptr};
        muxc::Border pop_pitch_badge{nullptr};
        muxc::TextBlock pop_pitch_txt{nullptr};
        muxc::Button pop_mic_btn{nullptr};
        muxc::TextBlock pop_mic_db_txt{nullptr};
        muxc::Slider pop_reverb_slider{nullptr};
        muxc::TextBlock pop_reverb_val_txt{nullptr};
        muxc::TextBlock pop_note_txt{nullptr};
        muxc::TextBlock pop_pitch_hz_txt{nullptr};
        muxc::Border pop_mic_track{nullptr};
        muxc::Border pop_mic_bar{nullptr};

        void clear_playbar() noexcept {
            playbar_btn = nullptr;
            playbar_mic_capsule = nullptr;
            playbar_mic_cup = nullptr;
            playbar_mic_stem = nullptr;
            playbar_mic_base = nullptr;
            playbar_dot = nullptr;
        }

        void clear_popover() noexcept {
            popover_border = nullptr;
            pop_status_pill = nullptr;
            pop_status_txt = nullptr;
            pop_master_btn = nullptr;
            pop_karaoke_night_btn = nullptr;
            for (auto& b : pop_mode_btns) b = nullptr;
            pop_model_hint_txt = nullptr;
            for (auto& b : pop_preset_btns) b = nullptr;
            for (auto& t : pop_preset_title_txts) t = nullptr;
            for (auto& t : pop_preset_sub_txts) t = nullptr;
            pop_vocal_slider = nullptr;
            pop_vocal_val_txt = nullptr;
            pop_inst_slider = nullptr;
            pop_inst_val_txt = nullptr;
            pop_pitch_badge = nullptr;
            pop_pitch_txt = nullptr;
            pop_mic_btn = nullptr;
            pop_mic_db_txt = nullptr;
            pop_reverb_slider = nullptr;
            pop_reverb_val_txt = nullptr;
            pop_note_txt = nullptr;
            pop_pitch_hz_txt = nullptr;
            pop_mic_track = nullptr;
            pop_mic_bar = nullptr;
        }

        void clear_all() noexcept {
            clear_popover();
            clear_playbar();
        }
    };
    std::shared_ptr<SingUiRefs> sing_ui{std::make_shared<SingUiRefs>()};
    int sing_last_vocal_pct{-1};
    int sing_last_inst_pct{-1};
    int sing_last_reverb_pct{-1};

    void log(const std::string& msg) {
        std::scoped_lock lk(log_mu);
        std::error_code ec;
        std::filesystem::create_directories(log_dir, ec);
        std::ofstream ofs(log_dir / "runtime.log", std::ios::app);
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto sec = std::chrono::duration_cast<std::chrono::seconds>(now).count();
        ofs << "[" << sec << "] " << msg << "\n";
    }

    void resolve_amp_utils_exports() {
        if (has_app_prop_fn && try_get_app_prop_fn && get_app_prop_fn) return;
        HMODULE amp_utils = GetModuleHandleW(L"AMP.Utils.dll");
        if (!amp_utils) return;
        if (!get_app_prop_fn) {
            get_app_prop_fn = reinterpret_cast<GetAppPropertyFn>(GetProcAddress(amp_utils, kGetAppPropertySymbol));
        }
        if (!try_get_app_prop_fn) {
            try_get_app_prop_fn = reinterpret_cast<TryGetAppPropertyFn>(GetProcAddress(amp_utils, kTryGetAppPropertySymbol));
        }
        if (!has_app_prop_fn) {
            has_app_prop_fn = reinterpret_cast<HasAppPropertyFn>(GetProcAddress(amp_utils, kHasAppPropertySymbol));
        }
    }

    EffectivePalette resolve_effective_palette() const {
        EffectivePalette pal{};
        if (current_snapshot) {
            pal.is_light = (current_snapshot->scheme == betteram::core::ColorScheme::Light);
            if (auto c = current_snapshot->find("canvas")) pal.canvas = c->rgba;
            if (auto c = current_snapshot->find("surface")) pal.surface = c->rgba;
            if (auto c = current_snapshot->find("elevated")) pal.elevated = c->rgba;
            else pal.elevated = pal.surface;
            if (auto c = current_snapshot->find("hairline")) pal.hairline = c->rgba;
            if (auto c = current_snapshot->find("ink.primary")) pal.ink_primary = c->rgba;
            if (auto c = current_snapshot->find("ink.secondary")) pal.ink_secondary = c->rgba;
            if (auto c = current_snapshot->find("accent.ink")) pal.accent = c->rgba;
            if (auto c = current_snapshot->find("oled.screen")) {
                pal.oled_screen = c->rgba;
                pal.has_oled_screen = true;
            }
            return pal;
        }
        bool light = false;
        if (main_window) {
            try {
                if (auto root = main_window.Content().try_as<mux::FrameworkElement>()) {
                    light = (root.ActualTheme() == mux::ElementTheme::Light);
                }
            } catch (...) {}
        }
        pal.is_light = light;
        if (light) {
            pal.canvas = {255, 255, 255, 255};
            pal.surface = {245, 245, 247, 255};
            pal.elevated = {235, 235, 240, 255};
            pal.hairline = {210, 210, 216, 255};
            pal.ink_primary = {29, 29, 31, 255};
            pal.ink_secondary = {110, 110, 115, 255};
            pal.accent = {250, 35, 59, 255};
        }
        return pal;
    }

    void set_app_resource_brush(
        std::vector<SavedDictEntry>& dict_log,
        const mux::ResourceDictionary& res,
        const wchar_t* key,
        betteram::core::Rgba8 rgba,
        bool insert_if_missing = true,
        std::vector<SavedAcrylicBrush>* acrylic_log = nullptr) {
        if (!res) return;
        const std::wstring_view key_sv(key);
        const bool is_acrylic_key = (key_sv.find(L"Acrylic") != std::wstring_view::npos);
        const auto boxed_key = winrt::box_value(winrt::hstring(key));
        try {
            const bool has_key = res.HasKey(boxed_key);
            if (!has_key && (!insert_if_missing || is_acrylic_key)) {
                return;
            }
            winrt::Windows::Foundation::IInspectable probe_obj{nullptr};
            if (has_key) {
                probe_obj = res.Lookup(boxed_key);
            } else {
                try { probe_obj = res.TryLookup(boxed_key); } catch (...) {}
            }

            if (probe_obj) {
                if (auto acrylic = probe_obj.try_as<muxm::AcrylicBrush>()) {
                    if (has_key) {
                        if (acrylic_log) {
                            acrylic_log->push_back({winrt::make_weak(acrylic), acrylic.TintColor(), acrylic.FallbackColor()});
                        }
                        acrylic.TintColor(to_winrt_color(rgba));
                        acrylic.FallbackColor(to_winrt_color(rgba));
                    }
                    return;
                }
                if (is_acrylic_key) {
                    return; // Never replace an Acrylic resource key with a SolidColorBrush!
                }
                // Type-safety guard: NEVER shadow a Color/Style/etc. ThemeResource with a SolidColorBrush!
                if (probe_obj.try_as<winrt::Windows::Foundation::IReference<wui::Color>>()) {
                    if (has_key) {
                        dict_log.push_back({winrt::make_weak(res), key, true, probe_obj});
                    } else {
                        dict_log.push_back({winrt::make_weak(res), key, false, nullptr});
                    }
                    res.Insert(boxed_key, winrt::box_value(to_winrt_color(rgba)));
                    return;
                }
                if (!probe_obj.try_as<muxm::Brush>()) {
                    return; // Unknown non-Brush/non-Color resource type — leave untouched!
                }
            }

            if (has_key) {
                // Always insert a FRESH SolidColorBrush instead of mutating an existing SolidColorBrush in-place!
                // WinUI/Apple Music ThemeResources alias multiple keys to the same brush object (e.g.
                // TextFillColorSecondaryBrush), so mutating in-place can tint unrelated placeholder/secondary text.
                dict_log.push_back({winrt::make_weak(res), key, true, probe_obj});
            } else {
                dict_log.push_back({winrt::make_weak(res), key, false, nullptr});
            }
            res.Insert(boxed_key, muxm::SolidColorBrush(to_winrt_color(rgba)));
        } catch (...) {}
    }

    void set_app_resource_color(
        std::vector<SavedDictEntry>& dict_log,
        const mux::ResourceDictionary& res,
        const wchar_t* key,
        betteram::core::Rgba8 rgba,
        bool insert_if_missing = true) {
        if (!res) return;
        const auto boxed_key = winrt::box_value(winrt::hstring(key));
        try {
            const bool has_key = res.HasKey(boxed_key);
            if (!has_key && !insert_if_missing) {
                return;
            }
            winrt::Windows::Foundation::IInspectable probe_obj{nullptr};
            if (has_key) {
                probe_obj = res.Lookup(boxed_key);
            } else {
                try { probe_obj = res.TryLookup(boxed_key); } catch (...) {}
            }

            if (probe_obj) {
                // Type-safety guard: if Apple Music actually defines this key (e.g. AccentColor / SecondaryAccentColor)
                // as a Brush in MergedDictionaries, inserting a boxed Color at root shadows it and causes WinUI 3
                // XAML 0xc000027b (XAML_E_INVALIDTYPE) when Playlist pages resolve {ThemeResource}!
                if (probe_obj.try_as<muxm::Brush>()) {
                    if (has_key) {
                        dict_log.push_back({winrt::make_weak(res), key, true, probe_obj});
                    } else {
                        dict_log.push_back({winrt::make_weak(res), key, false, nullptr});
                    }
                    res.Insert(boxed_key, muxm::SolidColorBrush(to_winrt_color(rgba)));
                    return;
                }
                if (!probe_obj.try_as<winrt::Windows::Foundation::IReference<wui::Color>>()) {
                    return; // Non-Color/non-Brush resource — leave untouched!
                }
            }

            if (has_key) {
                dict_log.push_back({winrt::make_weak(res), key, true, probe_obj});
            } else {
                dict_log.push_back({winrt::make_weak(res), key, false, nullptr});
            }
            res.Insert(boxed_key, winrt::box_value(to_winrt_color(rgba)));
        } catch (...) {}
    }

    void apply_accent_resources_to_dict(
        std::vector<SavedDictEntry>& dict_log,
        const mux::ResourceDictionary& res,
        betteram::core::Rgba8 accent_rgba,
        bool insert_if_missing) {
        if (!res) return;
        const auto acc_l1 = lighten_rgb(accent_rgba, 0.14f);
        const auto acc_l2 = lighten_rgb(accent_rgba, 0.28f);
        const auto acc_l3 = lighten_rgb(accent_rgba, 0.44f);
        const auto acc_d1 = scale_rgb(accent_rgba, 0.86f);
        const auto acc_d2 = scale_rgb(accent_rgba, 0.72f);
        const auto acc_d3 = scale_rgb(accent_rgba, 0.58f);

        // WinUI 3 system accent palette + Apple Music AccentColor / Hover / Pressed keys
        set_app_resource_color(dict_log, res, L"SystemAccentColor", accent_rgba, insert_if_missing);
        set_app_resource_color(dict_log, res, L"SystemAccentColorLight1", acc_l1, insert_if_missing);
        set_app_resource_color(dict_log, res, L"SystemAccentColorLight2", acc_l2, insert_if_missing);
        set_app_resource_color(dict_log, res, L"SystemAccentColorLight3", acc_l3, insert_if_missing);
        set_app_resource_color(dict_log, res, L"SystemAccentColorDark1", acc_d1, insert_if_missing);
        set_app_resource_color(dict_log, res, L"SystemAccentColorDark2", acc_d2, insert_if_missing);
        set_app_resource_color(dict_log, res, L"SystemAccentColorDark3", acc_d3, insert_if_missing);
        // Apple-private AccentColor* keys: NEVER insert into unrelated root/page dictionaries (update ONLY where defined!)
        set_app_resource_color(dict_log, res, L"AccentColor", accent_rgba, false);
        set_app_resource_color(dict_log, res, L"AccentHoverColor", acc_l1, false);
        set_app_resource_color(dict_log, res, L"AccentPressedColor", acc_d1, false);
        set_app_resource_color(dict_log, res, L"AccentDeepPressedColor", acc_d2, false);
        set_app_resource_color(dict_log, res, L"SecondaryAccentColor", acc_l1, false);
        set_app_resource_color(dict_log, res, L"TertiaryAccentColor", acc_l2, false);

        // Apple Music's exact Transport (Shuffle/Repeat/Dot), +, Refresh, Lyrics, and Toggle accent brushes!
        set_app_resource_brush(dict_log, res, L"ButtonAccentTextFillColorPrimaryBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentFillColorDefaultBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentFillColorSecondaryBrush", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentFillColorTertiaryBrush", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentFillColorSelectedTextBackgroundBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentAAFillColorDefaultBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentAAFillColorSecondaryBrush", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentAAFillColorTertiaryBrush", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentTextFillColorPrimaryBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentTextFillColorSecondaryBrush", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentTextFillColorTertiaryBrush", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentButtonBackground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentButtonBackgroundPointerOver", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AccentButtonBackgroundPressed", acc_d1, insert_if_missing);

        // Checked / Indeterminate ToggleButtons (ShuffleButton, RepeatButton, LyricsToggleButton, QueueButton, etc.)
        // Borderless translucent tonal accent pill (never Windows default blue, zero harsh wireframe box!).
        const auto acc_bg_checked = with_alpha(accent_rgba, 44);
        const auto acc_bg_checked_hover = with_alpha(acc_l1, 66);
        const auto acc_bg_checked_press = with_alpha(acc_d1, 36);
        const auto acc_border_checked = with_alpha(accent_rgba, 0);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBackgroundChecked", acc_bg_checked, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBackgroundCheckedPointerOver", acc_bg_checked_hover, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBackgroundCheckedPressed", acc_bg_checked_press, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBorderBrushChecked", acc_border_checked, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBorderBrushCheckedPointerOver", acc_border_checked, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBorderBrushCheckedPressed", acc_border_checked, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBackgroundIndeterminate", acc_bg_checked, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBackgroundIndeterminatePointerOver", acc_bg_checked_hover, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonBackgroundIndeterminatePressed", acc_bg_checked_press, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonForegroundChecked", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonForegroundCheckedPointerOver", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonForegroundCheckedPressed", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonForegroundIndeterminate", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonForegroundIndeterminatePointerOver", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ToggleButtonForegroundIndeterminatePressed", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AppBarToggleButtonBackgroundChecked", acc_bg_checked, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AppBarToggleButtonBackgroundCheckedPointerOver", acc_bg_checked_hover, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AppBarToggleButtonBackgroundCheckedPressed", acc_bg_checked_press, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AppBarToggleButtonBorderBrushChecked", acc_border_checked, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AppBarToggleButtonForegroundChecked", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AppBarToggleButtonForegroundCheckedPointerOver", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"AppBarToggleButtonForegroundCheckedPressed", acc_d1, insert_if_missing);

        // Hyperlinks, Selection Indicators, Sliders, Ratings, and SystemControl accent brushes
        set_app_resource_brush(dict_log, res, L"HyperlinkButtonForeground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"HyperlinkButtonForegroundPointerOver", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"HyperlinkButtonForegroundPressed", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"HyperlinkForeground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"HyperlinkForegroundPointerOver", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"HyperlinkForegroundPressed", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"InfoBarHyperlinkButtonForeground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"NavigationViewSelectionIndicatorForeground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ListViewItemSelectionIndicatorBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ListViewItemSelectionIndicatorPointerOverBrush", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"ListViewItemSelectionIndicatorPressedBrush", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"TreeViewItemSelectionIndicatorForeground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SliderTrackValueFill", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SliderTrackValueFillPointerOver", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SliderTrackValueFillPressed", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"CustomSliderTrackValueFill", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SliderThumbBackground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SliderThumbBackgroundPointerOver", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SliderThumbBackgroundPressed", acc_d1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"CustomSliderThumbBackground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"RatingControlSelectedForeground", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"RatingControlPointerOverSelectedForeground", acc_l1, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SystemControlHighlightAccentBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SystemControlForegroundAccentBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SystemControlBackgroundAccentBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SystemControlHyperlinkTextBrush", accent_rgba, insert_if_missing);
        set_app_resource_brush(dict_log, res, L"SystemControlHighlightAltAccentBrush", acc_l1, insert_if_missing);
    }

    void walk_and_apply_resource_tree(
        const mux::ResourceDictionary& dict,
        const std::function<void(const mux::ResourceDictionary&, bool)>& apply_fn,
        bool insert_at_this_level,
        int depth = 0) {
        if (!dict || depth > 0) return;
        // CRITICAL WinUI 3 invariant: NEVER mutate MergedDictionaries() (especially XamlControlsResources)!
        // Modifying a merged XBF ResourceDictionary or its ThemeDictionaries corrupts WinUI 3's deferred XBF
        // lookup table and causes 0xc000027b ("Cannot find a Resource with the Name/Key ProgressRingForegroundThemeBrush")
        // when playlists or lazy controls inflate. Inserting on top-level App/Control Resources overrides
        // MergedDictionaries cleanly via standard WinUI lookup precedence without touching XamlControlsResources!
        apply_fn(dict, insert_at_this_level);
        try {
            if (const auto tds = dict.ThemeDictionaries()) {
                for (const wchar_t* tkey : {L"Dark", L"Light", L"Default"}) {
                    const auto bkey = winrt::box_value(winrt::hstring(tkey));
                    if (tds.HasKey(bkey)) {
                        if (auto td = tds.Lookup(bkey).try_as<mux::ResourceDictionary>()) {
                            apply_fn(td, insert_at_this_level);
                        }
                    }
                }
            }
        } catch (...) {}
    }

    auto make_theme_dict_applier(
        ThemeRestoreBag& bag,
        const betteram::core::CompiledThemeSnapshot& snap) {
        auto& dict_log = bag.saved_dict_entries;
        auto* ac_log = &bag.saved_acrylic_brushes;
        const auto canvas = snap.find("canvas");
        const auto surface = snap.find("surface");
        const auto elevated = snap.find("elevated");
        const auto hairline = snap.find("hairline");
        const auto ink_primary = snap.find("ink.primary");
        const auto ink_secondary = snap.find("ink.secondary");
        const auto accent = snap.find("accent.ink");

        const auto c_canvas = canvas ? canvas->rgba : betteram::core::Rgba8{31, 31, 31, 255};
        const auto c_surface = surface ? surface->rgba : c_canvas;
        const auto c_elevated = elevated ? elevated->rgba : c_surface;
        const bool has_hairline = hairline.has_value();
        const auto c_hairline = has_hairline ? hairline->rgba : c_surface;
        const auto c_ink_p = ink_primary ? ink_primary->rgba : betteram::core::Rgba8{245, 245, 247, 255};
        const auto c_ink_s = ink_secondary ? ink_secondary->rgba : betteram::core::Rgba8{161, 161, 166, 255};
        const bool has_accent = accent.has_value();
        const auto c_accent = has_accent ? accent->rgba : c_ink_p;

        const ThemeVisualProfile prof = visual_profile_for_theme(snap.theme_id);
        const bool is_liquid_glass = (snap.theme_id == "liquid-glass") || (active_fx.layout_style == 5u);
        const bool is_mica = !is_liquid_glass && (prof.material == betteram::core::ThemeMaterial::Mica);
        const bool is_backdrop_transparent = is_liquid_glass || is_mica;
        const bool is_light_scheme = (snap.scheme == betteram::core::ColorScheme::Light);
        const auto lg_nav_sel = is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 165} : betteram::core::Rgba8{255, 255, 255, 34};
        const auto lg_nav_hov = is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 115} : betteram::core::Rgba8{255, 255, 255, 20};
        const auto lg_nav_prs = is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 90}  : betteram::core::Rgba8{255, 255, 255, 14};
        const auto lg_surface_tint = is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 132} : betteram::core::Rgba8{255, 255, 255, 22};
        const auto lg_card_tint = is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 152} : betteram::core::Rgba8{255, 255, 255, 26};
        const auto lg_stroke = is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 185} : betteram::core::Rgba8{255, 255, 255, 54};
        const auto mica_surface_tint = is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 188} : betteram::core::Rgba8{255, 255, 255, 16};
        const auto mica_card_tint = is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 212} : betteram::core::Rgba8{255, 255, 255, 24};

        // Material-calibrated NavigationViewItem pill fills & keyboard focus brushes for ALL 56 themes.
        const std::uint8_t sel_a = sidebar_nav_selected_alpha(prof.material, is_light_scheme);
        const std::uint8_t sel_hov_a = static_cast<std::uint8_t>(std::min<int>(255, static_cast<int>(sel_a) + 10));
        const std::uint8_t hov_a = static_cast<std::uint8_t>(std::max<int>(10, static_cast<int>(sel_a) / 2));
        const std::uint8_t prs_a = static_cast<std::uint8_t>(std::max<int>(12, (static_cast<int>(sel_a) * 3) / 4));
        const auto mica_white = betteram::core::Rgba8{255, 255, 255, 255};
        const auto nav_sel = is_liquid_glass
            ? lg_nav_sel
            : (is_mica
                ? with_alpha(blend_rgb(mica_white, c_accent, is_light_scheme ? 0.18f : 0.34f), is_light_scheme ? 178u : 30u)
                : with_alpha(c_accent, sel_a));
        const auto nav_sel_hov = is_liquid_glass
            ? lg_nav_sel
            : (is_mica
                ? with_alpha(blend_rgb(mica_white, c_accent, is_light_scheme ? 0.24f : 0.42f), is_light_scheme ? 196u : 40u)
                : with_alpha(lighten_rgb(c_accent, 0.10f), sel_hov_a));
        const auto nav_sel_prs = is_liquid_glass
            ? lg_nav_prs
            : (is_mica
                ? with_alpha(blend_rgb(mica_white, c_accent, is_light_scheme ? 0.14f : 0.28f), is_light_scheme ? 148u : 22u)
                : with_alpha(scale_rgb(c_accent, 0.90f), prs_a));
        const auto nav_hov = is_liquid_glass
            ? lg_nav_hov
            : (is_mica
                ? with_alpha(blend_rgb(mica_white, c_accent, is_light_scheme ? 0.10f : 0.22f), is_light_scheme ? 128u : 18u)
                : with_alpha(c_accent, hov_a));
        const auto nav_prs = is_liquid_glass
            ? lg_nav_prs
            : (is_mica
                ? with_alpha(blend_rgb(mica_white, c_accent, is_light_scheme ? 0.14f : 0.26f), is_light_scheme ? 105u : 14u)
                : with_alpha(c_accent, prs_a));
        const auto focus_primary = with_alpha(c_accent, is_light_scheme ? 160u : 140u);
        const auto search_focus = with_alpha(c_accent, is_light_scheme ? 190u : 180u);

        return [this, &dict_log, ac_log, c_canvas, c_surface, c_elevated, has_hairline, c_hairline, c_ink_p, c_ink_s, has_accent, c_accent,
                is_liquid_glass, is_mica, is_backdrop_transparent, nav_sel, nav_sel_hov, nav_sel_prs, nav_hov, nav_prs,
                focus_primary, search_focus, lg_surface_tint, lg_card_tint, lg_stroke, mica_surface_tint, mica_card_tint](
                   const mux::ResourceDictionary& res, bool insert_missing) {
            const auto eff_surf = is_liquid_glass ? lg_surface_tint : (is_mica ? mica_surface_tint : c_surface);
            const auto eff_elev = is_liquid_glass ? lg_card_tint : (is_mica ? mica_card_tint : c_elevated);
            const auto eff_hair = is_liquid_glass ? lg_stroke : c_hairline;
            set_app_resource_brush(dict_log, res, L"SolidBackgroundFillColorSecondaryBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"SolidBackgroundFillColorTertiaryBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"SolidBackgroundFillColorQuarternaryBrush", eff_elev, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"LayerFillColorDefaultBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"LayerFillColorAltBrush", is_backdrop_transparent ? betteram::core::Rgba8{0, 0, 0, 0} : c_canvas, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"LayerOnMicaBaseAltFillColorDefaultBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"CardBackgroundFillColorDefaultBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"CardBackgroundFillColorSecondaryBrush", eff_elev, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"ExpanderHeaderBackground", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"ExpanderContentBackground", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"AcrylicBackgroundFillColorDefaultBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"AcrylicInAppFillColorDefaultBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"AcrylicBackgroundFillColorBaseBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"AcrylicInAppFillColorBaseBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"SystemControlAcrylicElementBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"SystemControlChromeMediumAcrylicElementMediumBrush", eff_surf, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"TextFillColorPrimaryBrush", c_ink_p, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"TextFillColorSecondaryBrush", c_ink_s, insert_missing, ac_log);
            const auto eff_pane_bg = is_backdrop_transparent ? betteram::core::Rgba8{0, 0, 0, 0} : c_surface;
            set_app_resource_brush(dict_log, res, L"NavigationViewDefaultPaneBackground", eff_pane_bg, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewExpandedPaneBackground", eff_pane_bg, insert_missing, ac_log);
            // Harmonized sidebar NavigationViewItem states across ALL 56 themes (Dark & Light).
            set_app_resource_brush(dict_log, res, L"NavigationViewItemBackgroundSelected", nav_sel, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemBackgroundSelectedPointerOver", nav_sel_hov, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemBackgroundSelectedPressed", nav_sel_prs, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemBackgroundPointerOver", nav_hov, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemBackgroundPressed", nav_prs, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemForeground", c_ink_p, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemForegroundPointerOver", c_ink_p, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemForegroundPressed", c_ink_s, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemForegroundSelected", c_ink_p, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemForegroundSelectedPointerOver", c_ink_p, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"NavigationViewItemForegroundSelectedPressed", c_ink_p, insert_missing, ac_log);
            // Replace jarring pure-white keyboard focus outline with restrained theme-accent focus cue.
            set_app_resource_brush(dict_log, res, L"FocusVisualPrimaryBrush", focus_primary, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"FocusVisualSecondaryBrush", betteram::core::Rgba8{0, 0, 0, 0}, insert_missing, ac_log);
            set_app_resource_brush(dict_log, res, L"TextControlBorderBrushFocused", search_focus, insert_missing, ac_log);
            if (is_backdrop_transparent) {
                const betteram::core::Rgba8 kTransparent{0, 0, 0, 0};
                set_app_resource_brush(dict_log, res, L"SolidBackgroundFillColorBaseBrush", kTransparent, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"SolidBackgroundFillColorBaseAltBrush", kTransparent, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"ApplicationPageBackgroundThemeBrush", kTransparent, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"NavigationViewContentBackground", kTransparent, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"NavigationViewContentGridBorderBrush", kTransparent, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"SplitViewBackground", kTransparent, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"SplitViewPaneBackground", kTransparent, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"LayerOnAcrylicFillColorDefaultBrush", eff_surf, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"LayerOnMicaBaseAltFillColorSecondaryBrush", eff_surf, insert_missing, ac_log);
            }
            if (has_hairline || is_liquid_glass) {
                set_app_resource_brush(dict_log, res, L"ControlStrokeColorDefaultBrush", eff_hair, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"CardStrokeColorDefaultBrush", eff_hair, insert_missing, ac_log);
                set_app_resource_brush(dict_log, res, L"DividerStrokeColorDefaultBrush", eff_hair, insert_missing, ac_log);
            }
            if (has_accent) {
                apply_accent_resources_to_dict(dict_log, res, c_accent, insert_missing);
            }
        };
    }

    bool is_already_theme_color(const muxm::Brush& b, betteram::core::Rgba8 c1, betteram::core::Rgba8 c2) const {
        if (!b) return false;
        auto sb = b.try_as<muxm::SolidColorBrush>();
        if (!sb) return false;
        const auto c = sb.Color();
        const bool m1 = (c.A == c1.a && c.R == c1.r && c.G == c1.g && c.B == c1.b);
        const bool m2 = (c.A == c2.a && c.R == c2.r && c.G == c2.g && c.B == c2.b);
        return m1 || m2;
    }

    void restore_all_on_ui_thread() {
        main_saved.restore(main_window);
        if (auto app = mux::Application::Current()) {
            auto res = app.Resources();
            for (const auto& [k, orig] : saved_app_resources) {
                try { res.Insert(winrt::box_value(winrt::hstring(k)), orig); } catch (...) {}
            }
        }
        saved_app_resources.clear();
        theme_applied = false;
    }

    // -------------------------------------------------------------------------
    // MiniPlayer Window Discovery, Hooking, Live-Theming, & Clean Restoration
    // -------------------------------------------------------------------------

    void detach_miniplayer_closed_hook() {
        if (mini_size_hooked) {
            try {
                if (auto fe = mini_size_target.get()) {
                    fe.SizeChanged(mini_size_token);
                }
            } catch (...) {}
            mini_size_target = nullptr;
            mini_size_token = {};
            mini_size_hooked = false;
        }
        if (mini_closed_hooked && mini_window) {
            try { mini_window.Closed(mini_closed_token); } catch (...) {}
        }
        mini_closed_hooked = false;
        mini_closed_token = {};
    }

    void run_on_mini_dispatcher(const mux::Window& win, std::function<void()> fn) {
        if (!win) return;
        try {
            winrt::Microsoft::UI::Dispatching::DispatcherQueue dq{nullptr};
            try {
                dq = win.DispatcherQueue();
            } catch (const winrt::hresult_error& ex) {
                log("MiniPlayer win.DispatcherQueue() hr=" + std::to_string(ex.code().value) + "; falling back to current thread.");
            }
            if (!dq || dq.HasThreadAccess()) {
                fn();
            } else {
                auto alive_ref = alive;
                dq.TryEnqueue([this, alive_ref, f = std::move(fn)]() {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    try {
                        f();
                    } catch (const winrt::hresult_error& ex) {
                        log("MiniPlayer enqueued hresult_error: " + std::to_string(ex.code().value) + " " + wide_to_utf8(ex.message()));
                    } catch (...) {
                        log("MiniPlayer enqueued unknown exception.");
                    }
                });
            }
        } catch (const winrt::hresult_error& ex) {
            log("MiniPlayer dispatch hresult_error: " + std::to_string(ex.code().value) + " " + wide_to_utf8(ex.message()));
        } catch (...) {
            log("MiniPlayer dispatch unknown exception.");
        }
    }

    void restore_miniplayer_on_ui_thread() {
        if (!mini_themed && mini_saved.saved_panels.empty() && mini_saved.saved_borders.empty() &&
            mini_saved.saved_dict_entries.empty() && !mini_saved.has_saved_root_theme) {
            return;
        }
        if (mini_window) {
            mux::Window w = mini_window;
            run_on_mini_dispatcher(w, [this, w]() {
                mini_saved.restore(w);
                mini_refreshed_controls.clear();
                mini_themed = false;
                mini_applied_theme_sig.clear();
                log("Restored MiniPlayer window to 100% original Apple Music appearance.");
            });
        } else {
            mini_saved.clear();
            mini_refreshed_controls.clear();
            mini_themed = false;
            mini_applied_theme_sig.clear();
        }
    }

    std::string compute_mini_theme_sig(
        const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& snap) const {
        if (!snap) return {};
        const EffectivePalette pal = resolve_effective_palette();
        std::ostringstream oss;
        oss << snap->theme_id << "|"
            << (snap->scheme == betteram::core::ColorScheme::Light ? "L" : "D") << "|"
            << snap->revision << "|"
            << static_cast<int>(active_fx.layout_style) << "|"
            << (active_fx.artwork_backdrop ? "1" : "0") << "|"
            << static_cast<int>(pal.accent.r) << "," << static_cast<int>(pal.accent.g) << "," << static_cast<int>(pal.accent.b);
        return oss.str();
    }

    mux::Window discover_miniplayer_window() {
        resolve_amp_utils_exports();

        // Primary mechanism: Apple Music registers the floating MiniPlayer WinUI 3 Window
        // in AMP.Utils.dll SharedUtils AppProperties under L"MiniPlayerWindow" (with L"MiniPlayer" fallback).
        for (const wchar_t* prop_key : {L"MiniPlayerWindow", L"MiniPlayer"}) {
            try {
                const winrt::hstring hkey(prop_key);
                if (has_app_prop_fn && !has_app_prop_fn(hkey)) {
                    continue;
                }
                winrt::Windows::Foundation::IInspectable obj{nullptr};
                if (try_get_app_prop_fn) {
                    obj = try_get_app_prop_fn(hkey);
                } else if (get_app_prop_fn && has_app_prop_fn) {
                    obj = get_app_prop_fn(hkey);
                }
                if (obj) {
                    if (auto win = obj.try_as<mux::Window>()) {
                        return win;
                    }
                }
            } catch (...) {}
        }

        // Diagnostic fallback: inspect secondary visible Win32 windows on Apple Music's UI thread
        // (logs once if a MiniPlayer HWND appears under an unexpected AppProperty key).
        if (!logged_secondary_hwnd_hint) {
            SecondaryHwndProbe probe{};
            probe.thread_id = GetCurrentThreadId();
            EnumThreadWindows(probe.thread_id, enum_thread_windows_cb, reinterpret_cast<LPARAM>(&probe));
            for (const auto& [hwnd, title] : probe.secondary_windows) {
                if (contains_icase(title, "Mini") && !contains_icase(title, "BetterAM") && !contains_icase(title, "BetterAM")) {
                    logged_secondary_hwnd_hint = true;
                    log("Detected secondary Win32 window '" + title + "' while MiniPlayerWindow AppProperty was absent.");
                    break;
                }
            }
        }
        return nullptr;
    }

    void style_miniplayer_subtree(
        const mux::DependencyObject& mini_root,
        const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& snap,
        bool quiet_log) {
        if (!mini_root || !snap) return;

        const auto canvas = snap->find("canvas");
        const auto surface = snap->find("surface");
        const auto elevated = snap->find("elevated");
        const auto hairline = snap->find("hairline");
        const auto ink_primary = snap->find("ink.primary");
        const auto ink_secondary = snap->find("ink.secondary");
        const auto accent = snap->find("accent.ink");
        if (!canvas || !surface || !ink_primary || !ink_secondary) return;

        const ThemeVisualProfile prof = visual_profile_for_theme(snap->theme_id);
        const EffectivePalette pal = resolve_effective_palette();
        const bool is_liquid_glass = (snap->theme_id == "liquid-glass") || (active_fx.layout_style == 5u);
        const bool is_mica = !is_liquid_glass && (prof.material == betteram::core::ThemeMaterial::Mica);
        const bool is_backdrop_transparent = is_liquid_glass || is_mica;
        const bool is_light_scheme = (snap->scheme == betteram::core::ColorScheme::Light);
        const auto c_elev = elevated ? elevated->rgba : surface->rgba;
        const auto c_hair = hairline ? hairline->rgba : surface->rgba;
        const auto c_acc = pal.accent;

        using TM = betteram::core::ThemeMaterial;
        const muxm::Brush br_page_root = is_liquid_glass
            ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{24, 248, 250, 255} : wui::Color{14, 10, 12, 18}).as<muxm::Brush>()
            : (is_mica
                ? muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}).as<muxm::Brush>()
                : (prof.material == TM::StealthMatte
                    ? make_stealth_carbon_brush(pal, false).as<muxm::Brush>()
                    : (prof.material == TM::HardwareRack
                        ? make_hardware_faceplate_brush(pal, false).as<muxm::Brush>()
                        : muxm::SolidColorBrush(to_winrt_color(canvas->rgba)).as<muxm::Brush>())));
        const muxm::Brush br_canvas = is_backdrop_transparent
            ? muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}).as<muxm::Brush>()
            : muxm::SolidColorBrush(to_winrt_color(canvas->rgba)).as<muxm::Brush>();
        const muxm::Brush br_surface = is_liquid_glass
            ? make_liquid_glass_acrylic(is_light_scheme, is_light_scheme ? 0.24 : 0.16, is_light_scheme ? 0.38 : 0.26, is_light_scheme ? 176u : 120u).as<muxm::Brush>()
            : (is_mica
                ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{185, 255, 255, 255} : wui::Color{24, 255, 255, 255}).as<muxm::Brush>()
                : (prof.material == TM::StealthMatte
                    ? make_stealth_carbon_brush(pal, false).as<muxm::Brush>()
                    : (prof.material == TM::HardwareRack
                        ? make_hardware_faceplate_brush(pal, false).as<muxm::Brush>()
                        : muxm::SolidColorBrush(to_winrt_color(surface->rgba)).as<muxm::Brush>())));
        const muxm::Brush br_elevated = is_liquid_glass
            ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{148, 255, 255, 255} : wui::Color{28, 255, 255, 255}).as<muxm::Brush>()
            : (is_mica
                ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{205, 255, 255, 255} : wui::Color{32, 255, 255, 255}).as<muxm::Brush>()
                : (prof.material == TM::StealthMatte
                    ? make_stealth_carbon_brush(pal, true).as<muxm::Brush>()
                    : (prof.material == TM::HardwareRack
                        ? make_hardware_faceplate_brush(pal, true).as<muxm::Brush>()
                        : muxm::SolidColorBrush(to_winrt_color(c_elev)).as<muxm::Brush>())));
        const muxm::SolidColorBrush br_hairline(to_winrt_color(c_hair));
        const muxm::SolidColorBrush br_ink_primary(to_winrt_color(pal.ink_primary));
        const muxm::SolidColorBrush br_ink_secondary(to_winrt_color(pal.ink_secondary));
        const muxm::SolidColorBrush br_accent(to_winrt_color(c_acc));

        const auto target_theme = is_light_scheme
                                      ? mux::ElementTheme::Light
                                      : mux::ElementTheme::Dark;
        const auto bounce_theme = (target_theme == mux::ElementTheme::Light)
                                      ? mux::ElementTheme::Dark
                                      : mux::ElementTheme::Light;
        auto apply_dict = make_theme_dict_applier(mini_saved, *snap);

        // Quick probe: detect Full Album Art Mode vs Compact / Queue / Lyrics Mode.
        double probe_root_h = 0.0;
        double probe_album_bg_h = 0.0;
        double probe_actual_art_w = 0.0;
        double probe_queue_h = 0.0;
        double probe_lyrics_h = 0.0;
        if (auto rfe = mini_root.try_as<mux::FrameworkElement>()) {
            probe_root_h = rfe.ActualHeight();
        }
        {
            std::vector<mux::DependencyObject> pstack{mini_root};
            int pvis = 0;
            while (!pstack.empty() && pvis < 400) {
                auto obj = pstack.back();
                pstack.pop_back();
                ++pvis;
                try {
                    if (auto fe = obj.try_as<mux::FrameworkElement>()) {
                        const std::string nm = wide_to_utf8(fe.Name());
                        if (nm == "AlbumViewContentBackground") probe_album_bg_h = fe.ActualHeight();
                        else if (nm == "ActualArtwork") probe_actual_art_w = fe.ActualWidth();
                        else if (nm == "PlayQueueView") probe_queue_h = fe.ActualHeight();
                        else if (nm == "LyricsView") probe_lyrics_h = fe.ActualHeight();
                    }
                    const int cc = muxm::VisualTreeHelper::GetChildrenCount(obj);
                    if (cc > 0 && cc <= 64) {
                        for (int i = cc - 1; i >= 0; --i) {
                            if (auto ch = muxm::VisualTreeHelper::GetChild(obj, i)) pstack.push_back(ch);
                        }
                    }
                } catch (...) {}
            }
        }
        const bool in_full_art_mode =
            (probe_album_bg_h > 8.0) ||
            (probe_actual_art_w <= 1.0 && probe_queue_h <= 8.0 && probe_lyrics_h <= 8.0 && probe_root_h >= 240.0);

        // One-shot diagnostic tree dump of MiniPlayer XAML structure to logs/miniplayer-xaml-tree.txt
        if (!mini_tree_dumped) {
            mini_tree_dumped = true;
            try {
                std::error_code ec;
                std::filesystem::create_directories(log_dir, ec);
                std::ofstream mfs(log_dir / "miniplayer-xaml-tree.txt", std::ios::trunc);
                struct DNode { mux::DependencyObject obj; int depth; };
                std::vector<DNode> dst{{mini_root, 0}};
                int dcnt = 0;
                while (!dst.empty() && dcnt < 320) {
                    const auto dn = dst.back(); dst.pop_back(); ++dcnt;
                    std::string dname;
                    int aw = 0, ah = 0;
                    if (auto fe = dn.obj.try_as<mux::FrameworkElement>()) {
                        dname = wide_to_utf8(fe.Name());
                        aw = static_cast<int>(fe.ActualWidth());
                        ah = static_cast<int>(fe.ActualHeight());
                    }
                    const std::string dcls = wide_to_utf8(winrt::get_class_name(dn.obj));
                    std::string binfo;
                    if (auto p = dn.obj.try_as<muxc::Panel>(); p && p.Background()) binfo = " bg=" + wide_to_utf8(winrt::get_class_name(p.Background()));
                    else if (auto b = dn.obj.try_as<muxc::Border>(); b && b.Background()) binfo = " bg=" + wide_to_utf8(winrt::get_class_name(b.Background()));
                    else if (auto c = dn.obj.try_as<muxc::Control>(); c && c.Background()) binfo = " bg=" + wide_to_utf8(winrt::get_class_name(c.Background()));
                    else if (auto r = dn.obj.try_as<mux::Shapes::Rectangle>(); r && r.Fill()) binfo = " fill=" + wide_to_utf8(winrt::get_class_name(r.Fill()));
                    mfs << std::string(static_cast<std::size_t>(dn.depth) * 2, ' ') << dcls;
                    if (!dname.empty()) mfs << " #" << dname;
                    mfs << " (" << aw << "x" << ah << ")" << binfo << "\n";
                    const int dcc = muxm::VisualTreeHelper::GetChildrenCount(dn.obj);
                    if (dcc > 0 && dcc <= 64 && dn.depth < 18) {
                        for (int i = dcc - 1; i >= 0; --i) {
                            if (auto ch = muxm::VisualTreeHelper::GetChild(dn.obj, i)) dst.push_back({ch, dn.depth + 1});
                        }
                    }
                }
            } catch (...) {}
        }

        struct MItem {
            mux::DependencyObject obj;
            int depth;
            bool inside_art;
            bool inside_scrubber;
            bool inside_icon_or_btn;
            bool inside_track_title;
            bool inside_artist_title;
        };
        std::vector<MItem> stack{{mini_root, 0, false, false, false, false, false}};
        int visited = 0;
        int styled = 0;

        while (!stack.empty() && visited < 2800) {
            const auto it = stack.back();
            stack.pop_back();
            ++visited;

            try {
                std::string name;
                if (auto fe = it.obj.try_as<mux::FrameworkElement>()) {
                    name = wide_to_utf8(fe.Name());
                }
                const std::string tname = wide_to_utf8(winrt::get_class_name(it.obj));

                if (is_betteram_injected_name(name) ||
                    name == "DraggableTitlebarRegion" ||
                    name == "CaptionButtonsOcclusionBorder" ||
                    name == "LightDismissLayer" ||
                    name == "Frost") {
                    continue;
                }

                // Keep caption buttons' geometry untouched, but sync their ElementTheme so Light themes
                // get dark window controls and Dark themes get bright window controls!
                if (name == "CaptionButtons" || contains_icase(tname, "CustomCaptionButtons")) {
                    if (auto fe = it.obj.try_as<mux::FrameworkElement>()) {
                        try {
                            fe.RequestedTheme(target_theme);
                            ++styled;
                        } catch (...) {}
                    }
                    continue;
                }

                // CRITICAL FOR ALL 56 THEMES IN MINIPLAYER:
                // Apple Music layers #immersionLockup (350x640) and #blurControl (350x350) directly ON TOP
                // of the MiniPlayer root Grid! In Compact / Queue / Lyrics mode, hiding them lets every theme's
                // true canvas, Light palette, OLED pitch black, Hardware/Carbon material, and Liquid Glass / Mica
                // desktop blur show cleanly behind #ActualArtwork (60x60) & controls. In Full Album Art mode,
                // keep #immersionLockup at 1.0 so the large cover art stays crisp!
                if (name == "blurControl" || contains_icase(tname, "BlurControl")) {
                    if (auto fe = it.obj.try_as<mux::FrameworkElement>()) {
                        const double want_op = (!in_full_art_mode && active_fx.artwork_backdrop)
                                                   ? (is_light_scheme ? 0.16 : 0.28)
                                                   : 0.0;
                        if (std::abs(fe.Opacity() - want_op) > 0.02) {
                            mini_saved.saved_opacities.push_back({winrt::make_weak(fe), fe.Opacity()});
                            fe.Opacity(want_op);
                            ++styled;
                        }
                    }
                    continue;
                }
                if (name == "immersionLockup" || contains_icase(tname, "ImmersionLockup")) {
                    if (auto fe = it.obj.try_as<mux::FrameworkElement>()) {
                        const double want_op = in_full_art_mode ? 1.0 : 0.0;
                        if (std::abs(fe.Opacity() - want_op) > 0.02) {
                            mini_saved.saved_opacities.push_back({winrt::make_weak(fe), fe.Opacity()});
                            fe.Opacity(want_op);
                            ++styled;
                        }
                    }
                    continue;
                }

                const bool is_art = it.inside_art ||
                                    contains_icase(tname, "Image") ||
                                    contains_icase(tname, "BlurControl") ||
                                    contains_icase(tname, "AspectRatioGrid") ||
                                    contains_icase(name, "Artwork") ||
                                    contains_icase(name, "Thumbnail") ||
                                    contains_icase(name, "Cover") ||
                                    contains_icase(name, "BlurControl");
                const bool in_scrubber = it.inside_scrubber ||
                                         contains_icase(tname, "Scrubber") ||
                                         contains_icase(tname, "Slider") ||
                                         contains_icase(name, "Scrubber");
                const bool is_icon_or_btn =
                    it.inside_icon_or_btn ||
                    contains_icase(tname, "FontIcon") ||
                    contains_icase(tname, "SymbolIcon") ||
                    contains_icase(tname, "AnimatedIcon") ||
                    contains_icase(tname, "Button");
                const bool in_track_title = it.inside_track_title || (name == "TrackTitleTickerTape");
                const bool in_artist_title = it.inside_artist_title || (name == "ArtistTitleTickerTape");
                const bool is_button_or_input =
                    is_icon_or_btn ||
                    contains_icase(tname, "ToggleSwitch") ||
                    contains_icase(tname, "CheckBox") ||
                    contains_icase(tname, "ComboBox") ||
                    contains_icase(tname, "Slider") ||
                    contains_icase(tname, "Scrubber") ||
                    contains_icase(tname, "TextBox");

                // Style MiniPlayer Scrubber / Slider filled track with active theme accent and unfilled track with hairline!
                if (in_scrubber && accent) {
                    if (auto rect = it.obj.try_as<mux::Shapes::Rectangle>()) {
                        if (contains_icase(name, "Decrease") || contains_icase(name, "Fill") ||
                            contains_icase(name, "Progress") || contains_icase(name, "Active") ||
                            contains_icase(name, "Thumb")) {
                            if (!is_already_theme_color(rect.Fill(), c_acc, c_acc)) {
                                mini_saved.saved_shape_fills.push_back({winrt::make_weak(rect.as<mux::Shapes::Shape>()), rect.Fill()});
                                rect.Fill(br_accent);
                                ++styled;
                            }
                        } else if (contains_icase(name, "TrackRect") && hairline) {
                            if (!is_already_theme_color(rect.Fill(), c_hair, c_hair)) {
                                mini_saved.saved_shape_fills.push_back({winrt::make_weak(rect.as<mux::Shapes::Shape>()), rect.Fill()});
                                rect.Fill(br_hairline);
                                ++styled;
                            }
                        }
                    } else if (auto border = it.obj.try_as<muxc::Border>()) {
                        if (contains_icase(name, "Decrease") || contains_icase(name, "Fill") ||
                            contains_icase(name, "Progress") || contains_icase(name, "Active") ||
                            contains_icase(name, "Thumb")) {
                            if (!is_already_theme_color(border.Background(), c_acc, c_acc)) {
                                mini_saved.saved_borders.push_back({winrt::make_weak(border), border.Background(), border.BorderBrush(), border.BorderThickness(), border.CornerRadius()});
                                border.Background(br_accent);
                                ++styled;
                            }
                        }
                    }
                }

                // Recolor Apple's BackDrop / Acrylic chrome inside MiniPlayer!
                if (contains_icase(tname, "BackDrop")) {
                    if (auto ctrl = it.obj.try_as<muxc::Control>()) {
                        if (!is_already_theme_color(ctrl.Background(), surface->rgba, canvas->rgba)) {
                            mini_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), ctrl.Foreground(), ctrl.CornerRadius()});
                            ctrl.Background(br_surface);
                            ++styled;
                        }
                    } else if (auto fe = it.obj.try_as<mux::FrameworkElement>()) {
                        if (fe.Opacity() > 0.05) {
                            mini_saved.saved_opacities.push_back({winrt::make_weak(fe), fe.Opacity()});
                            fe.Opacity(0.0);
                            ++styled;
                        }
                    }
                }

                if (auto ctrl = it.obj.try_as<muxc::Control>()) {
                    const bool is_transport_or_scrubber =
                        contains_icase(tname, "TransportControl") ||
                        contains_icase(tname, "MiniNowPlayingControl") ||
                        contains_icase(tname, "NowPlayingControl") ||
                        contains_icase(tname, "Scrubber") ||
                        contains_icase(tname, "Slider") ||
                        ctrl.try_as<muxc::Primitives::ToggleButton>() != nullptr ||
                        name == "ShuffleButton" || name == "RepeatButton" || name == "LyricsToggleButton";

                    if (is_transport_or_scrubber && accent && mini_refreshed_controls.insert(winrt::get_abi(ctrl)).second) {
                        try {
                            walk_and_apply_resource_tree(ctrl.Resources(), apply_dict, true, 0);
                            if (name == "ShuffleButton" || name == "RepeatButton") {
                                const betteram::core::Rgba8 kClear{0, 0, 0, 0};
                                const betteram::core::Rgba8 kHover = is_light_scheme
                                    ? betteram::core::Rgba8{0, 0, 0, 18}
                                    : betteram::core::Rgba8{255, 255, 255, 22};
                                const betteram::core::Rgba8 kPress = is_light_scheme
                                    ? betteram::core::Rgba8{0, 0, 0, 28}
                                    : betteram::core::Rgba8{255, 255, 255, 34};
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonBackgroundChecked", kClear, true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonBackgroundCheckedPointerOver", kHover, true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonBackgroundCheckedPressed", kPress, true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonBorderBrushChecked", kClear, true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonBorderBrushCheckedPointerOver", kClear, true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonBorderBrushCheckedPressed", kClear, true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonForegroundChecked", c_acc, true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonForegroundCheckedPointerOver", lighten_rgb(c_acc, 0.14f), true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ToggleButtonForegroundCheckedPressed", scale_rgb(c_acc, 0.86f), true, nullptr);
                                set_app_resource_brush(mini_saved.saved_dict_entries, ctrl.Resources(),
                                                       L"ButtonAccentTextFillColorPrimaryBrush", c_acc, true, nullptr);
                            }
                            mini_saved.theme_refresh_targets.push_back(winrt::make_weak(ctrl.as<mux::FrameworkElement>()));
                            ctrl.RequestedTheme(bounce_theme);
                            ctrl.RequestedTheme(target_theme);
                            ++styled;
                        } catch (...) {}
                    }

                    if (!is_art && !is_button_or_input) {
                        // NEVER paint opaque background onto #miniPlayerView UserControl — it sits
                        // ON TOP of #blurControl / album cover artwork in MiniPlayer!
                        const bool is_transparent_overlay_ctrl =
                            (name == "miniPlayerView") ||
                            contains_icase(tname, "MiniPlayerView") ||
                            contains_icase(tname, "MiniNowPlayingControl") ||
                            contains_icase(tname, "NowPlayingControl");
                        const bool is_root_container =
                            !is_transparent_overlay_ctrl &&
                            it.depth <= 1 && (contains_icase(tname, "Page") || contains_icase(tname, "MiniPlayerPage"));
                        if (is_root_container) {
                            if (!quiet_log) {
                                mini_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), ctrl.Foreground(), ctrl.CornerRadius()});
                                ctrl.Background(br_page_root);
                                ctrl.Foreground(br_ink_primary);
                                ++styled;
                            }
                        } else if (!is_transparent_overlay_ctrl &&
                                   is_neutral_stock_brush(ctrl.Background()) &&
                                   !is_already_theme_color(ctrl.Background(), canvas->rgba, surface->rgba)) {
                            const bool is_comp = ctrl.Background() &&
                                                 (ctrl.Background().try_as<muxm::AcrylicBrush>() != nullptr ||
                                                  ctrl.Background().try_as<muxm::XamlCompositionBrushBase>() != nullptr);
                            mini_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), ctrl.Foreground(), ctrl.CornerRadius()});
                            ctrl.Background(is_comp ? br_surface : br_canvas);
                            ++styled;
                        }
                    }
                } else if (auto panel = it.obj.try_as<muxc::Panel>()) {
                    if (!is_art && !is_button_or_input && !in_scrubber) {
                        // CRITICAL: Only paint the bottom-most root Grid (depth <= 1, BEHIND #blurControl /
                        // album cover) OR panels that ALREADY have a visible stock brush — NEVER stamp an
                        // opaque brush onto transparent overlay Grids (#ContentGrid, #MainGrid, #MainContent,
                        // #AppTitleBar, #LCD) or you completely hide the MiniPlayer album cover!
                        const bool is_overlay_container =
                            (name == "ContentGrid" || name == "MainGrid" || name == "MainContent" ||
                             name == "AppTitleBar" || name == "LCD" || name == "BottomContent" ||
                             name == "TransportGrid" || name == "TrackTitleAndArtist");
                        if (name == "AlbumViewContentBackground") {
                            if (!quiet_log || panel.Background() == nullptr || panel.Background().try_as<muxm::SolidColorBrush>() != nullptr) {
                                muxm::LinearGradientBrush scrim;
                                scrim.StartPoint(winrt::Windows::Foundation::Point{0.5f, 0.0f});
                                scrim.EndPoint(winrt::Windows::Foundation::Point{0.5f, 1.0f});
                                muxm::GradientStop s0, s1, s2;
                                s0.Offset(0.0);
                                s0.Color(to_winrt_color(with_alpha(surface->rgba, 0)));
                                s1.Offset(0.35);
                                s1.Color(to_winrt_color(with_alpha(surface->rgba, 185)));
                                s2.Offset(1.0);
                                s2.Color(to_winrt_color(with_alpha(surface->rgba, 238)));
                                scrim.GradientStops().Append(s0);
                                scrim.GradientStops().Append(s1);
                                scrim.GradientStops().Append(s2);
                                mini_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                                panel.Background(scrim);
                                ++styled;
                            }
                        } else if (!is_overlay_container) {
                            const bool is_root_panel = (it.depth <= 1);
                            const bool neutral = is_neutral_stock_brush(panel.Background());
                            const bool is_acrylic = panel.Background() && panel.Background().try_as<muxm::AcrylicBrush>() != nullptr;
                            if (is_root_panel) {
                                if (!quiet_log) {
                                    mini_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                                    panel.Background(br_page_root);
                                    ++styled;
                                }
                            } else if (neutral &&
                                       !is_already_theme_color(panel.Background(), canvas->rgba, surface->rgba) &&
                                       !is_already_theme_color(panel.Background(), c_elev, surface->rgba)) {
                                mini_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                                const bool use_surface = is_acrylic ||
                                                         contains_icase(name, "Queue") ||
                                                         contains_icase(name, "Lyrics") ||
                                                         contains_icase(name, "Header") ||
                                                         contains_icase(name, "Footer");
                                panel.Background(use_surface ? br_surface : br_canvas);
                                ++styled;
                            }
                        }
                    }
                } else if (auto border = it.obj.try_as<muxc::Border>()) {
                    if (!is_art && !is_button_or_input && !in_scrubber) {
                        const bool neutral = is_neutral_stock_brush(border.Background());
                        const bool is_acrylic = border.Background() && border.Background().try_as<muxm::AcrylicBrush>() != nullptr;
                        if (neutral &&
                            !is_already_theme_color(border.Background(), canvas->rgba, surface->rgba) &&
                            !is_already_theme_color(border.Background(), c_elev, surface->rgba)) {
                            mini_saved.saved_borders.push_back({
                                winrt::make_weak(border),
                                border.Background(),
                                border.BorderBrush(),
                                border.BorderThickness(),
                                border.CornerRadius(),
                            });
                            const bool use_elev = border.CornerRadius().TopLeft >= 6.0 && it.depth >= 6;
                            const bool use_surface = is_acrylic || border.CornerRadius().TopLeft >= 4.0;
                            border.Background(use_elev ? br_elevated : (use_surface ? br_surface : br_canvas));
                            border.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            ++styled;
                        }
                    }
                } else if (auto rect = it.obj.try_as<mux::Shapes::Rectangle>()) {
                    if (!is_art && !is_button_or_input && !in_scrubber && is_neutral_stock_brush(rect.Fill()) &&
                        !is_already_theme_color(rect.Fill(), canvas->rgba, surface->rgba) &&
                        rect.ActualWidth() >= 36.0 && rect.ActualHeight() >= 14.0) {
                        mini_saved.saved_shape_fills.push_back({winrt::make_weak(rect.as<mux::Shapes::Shape>()), rect.Fill()});
                        rect.Fill(br_canvas);
                        ++styled;
                    }
                } else if (accent && (name == "ShuffleButtonDot" || name == "RepeatButtonDot")) {
                    if (auto shape = it.obj.try_as<mux::Shapes::Shape>()) {
                        if (auto sb = shape.Fill().try_as<muxm::SolidColorBrush>()) {
                            mini_saved.saved_brush_colors.push_back({winrt::make_weak(sb), sb.Color()});
                            sb.Color(to_winrt_color(accent->rgba));
                            ++styled;
                        }
                    }
                } else if (auto tb = it.obj.try_as<muxc::TextBlock>()) {
                    // NEVER touch TextBlocks inside FontIcon/SymbolIcon/Buttons (preserves SF Symbols / Segoe Fluent glyphs!)
                    if (!is_art && !is_icon_or_btn) {
                        const bool is_time_counter =
                            (name == "CurrentTime" || name == "Duration" ||
                             contains_icase(name, "Duration") || contains_icase(name, "Elapsed"));
                        const bool is_sub =
                            in_artist_title || contains_icase(name, "Artist") ||
                            contains_icase(name, "Subtitle") || contains_icase(name, "Album");
                        const bool is_title =
                            !is_sub && (in_track_title || contains_icase(name, "Title") ||
                                        contains_icase(name, "Song") || contains_icase(name, "Header"));
                        if (is_time_counter) {
                            if (!is_already_theme_color(tb.Foreground(), c_acc, c_acc)) {
                                mini_saved.saved_texts.push_back({winrt::make_weak(tb), tb.Foreground(), tb.FontFamily()});
                                tb.Foreground(br_accent);
                                if (!prof.counter_font.empty()) {
                                    tb.FontFamily(muxm::FontFamily(winrt::hstring(prof.counter_font)));
                                }
                                ++styled;
                            }
                        } else if (is_sub) {
                            if (!is_already_theme_color(tb.Foreground(), ink_secondary->rgba, ink_secondary->rgba)) {
                                mini_saved.saved_texts.push_back({winrt::make_weak(tb), tb.Foreground(), tb.FontFamily()});
                                tb.Foreground(br_ink_secondary);
                                ++styled;
                            }
                        } else if (is_title) {
                            if (!is_already_theme_color(tb.Foreground(), ink_primary->rgba, ink_primary->rgba)) {
                                mini_saved.saved_texts.push_back({winrt::make_weak(tb), tb.Foreground(), tb.FontFamily()});
                                tb.Foreground(br_ink_primary);
                                if (!prof.title_font.empty() && tb.FontSize() >= 14.0) {
                                    tb.FontFamily(muxm::FontFamily(winrt::hstring(prof.title_font)));
                                }
                                ++styled;
                            }
                        }
                    }
                }

                const int cc = muxm::VisualTreeHelper::GetChildrenCount(it.obj);
                if (cc > 0 && cc <= 64 && it.depth < 24) {
                    for (int i = cc - 1; i >= 0; --i) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(it.obj, i)) {
                            stack.push_back({ch, it.depth + 1, is_art, in_scrubber, is_icon_or_btn, in_track_title, in_artist_title});
                        }
                    }
                }
            } catch (...) {}
        }

        if (!quiet_log || styled > 0) {
            log("Styled MiniPlayer window (" + std::to_string(styled) + " surfaces across " + std::to_string(visited) + " nodes).");
        }
    }

    void apply_theme_to_miniplayer_on_ui_thread(
        const mux::Window& win,
        const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& snap,
        bool full_reapply) {
        if (!win || !snap) return;
        run_on_mini_dispatcher(win, [this, win, snap, full_reapply]() {
            if (full_reapply && mini_themed) {
                mini_saved.restore(win);
                mini_refreshed_controls.clear();
                mini_themed = false;
            }
            auto raw_content = win.Content();
            if (!raw_content) {
                if (!mini_null_content_logged) {
                    mini_null_content_logged = true;
                    log("MiniPlayer win.Content() is null on initial attach; will retry on next sync.");
                }
                return;
            }
            auto mini_root = raw_content.try_as<mux::FrameworkElement>();
            if (!mini_root) {
                if (!mini_null_content_logged) {
                    mini_null_content_logged = true;
                    log("MiniPlayer win.Content() is non-FrameworkElement: " + wide_to_utf8(winrt::get_class_name(raw_content)));
                }
                return;
            }

            const bool first_theme_pass = !mini_themed;
            if (!mini_themed) {
                const auto target_theme = (snap->scheme == betteram::core::ColorScheme::Light)
                                              ? mux::ElementTheme::Light
                                              : mux::ElementTheme::Dark;
                const auto bounce_theme = (target_theme == mux::ElementTheme::Light)
                                              ? mux::ElementTheme::Dark
                                              : mux::ElementTheme::Light;
                if (!mini_saved.has_saved_system_backdrop) {
                    try {
                        mini_saved.original_system_backdrop = win.SystemBackdrop();
                        mini_saved.has_saved_system_backdrop = true;
                    } catch (...) {}
                }
                try {
                    const ThemeVisualProfile mprof = visual_profile_for_theme(snap->theme_id);
                    const bool m_lg = (snap->theme_id == "liquid-glass") || (active_fx.layout_style == 5u);
                    const bool m_mica = !m_lg && (mprof.material == betteram::core::ThemeMaterial::Mica);
                    if (m_lg) win.SystemBackdrop(muxm::DesktopAcrylicBackdrop{});
                    else if (m_mica) win.SystemBackdrop(muxm::MicaBackdrop{});
                    else if (mini_saved.has_saved_system_backdrop) win.SystemBackdrop(mini_saved.original_system_backdrop);
                } catch (...) {}
                if (!mini_saved.has_saved_root_theme) {
                    mini_saved.original_root_theme = mini_root.RequestedTheme();
                    mini_saved.has_saved_root_theme = true;
                }
                auto apply_dict = make_theme_dict_applier(mini_saved, *snap);
                walk_and_apply_resource_tree(mini_root.Resources(), apply_dict, false, 0);
                try {
                    mini_root.RequestedTheme(bounce_theme);
                    mini_root.RequestedTheme(target_theme);
                } catch (...) {}

                // Hook SizeChanged so switching between Compact / Full Art / Queue / Lyrics inside
                // MiniPlayer updates #immersionLockup, #blurControl, and theme surfaces instantly!
                if (!mini_size_hooked) {
                    try {
                        auto alive_ref = alive;
                        mini_size_target = winrt::make_weak(mini_root);
                        mini_size_token = mini_root.SizeChanged([this, alive_ref](auto const&, auto const&) {
                            if (!alive_ref->load(std::memory_order_acquire)) return;
                            try {
                                if (mini_window && current_snapshot && active_fx.miniplayer_theme) {
                                    apply_theme_to_miniplayer_on_ui_thread(mini_window, current_snapshot, false);
                                }
                            } catch (...) {}
                        });
                        mini_size_hooked = true;
                    } catch (...) {}
                }

                mini_themed = true;
                mini_applied_theme_sig = compute_mini_theme_sig(snap);
            }

            style_miniplayer_subtree(mini_root, snap, !(full_reapply || first_theme_pass));
        });
    }

    void sync_miniplayer_on_ui_thread(bool force_full_reapply = false) {
        if (!active_fx.miniplayer_theme || !current_snapshot) {
            if (mini_themed) {
                restore_miniplayer_on_ui_thread();
            }
            return;
        }

        auto discovered = discover_miniplayer_window();
        if (!discovered) {
            if (mini_window) {
                detach_miniplayer_closed_hook();
                mini_window = nullptr;
                mini_window_abi = nullptr;
                mini_saved.clear();
                mini_themed = false;
            }
            return;
        }

        void* abi = winrt::get_abi(discovered);
        const bool is_new_window = (abi != mini_window_abi) || !mini_window;
        if (is_new_window) {
            detach_miniplayer_closed_hook();
            mini_saved.clear();
            mini_refreshed_controls.clear();
            mini_themed = false;
            mini_tree_dumped = false;
            mini_null_content_logged = false;
            mini_window = discovered;
            mini_window_abi = abi;
            try {
                auto alive_ref = alive;
                mini_closed_token = mini_window.Closed([this, alive_ref, abi](auto const&, auto const&) {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    try {
                        if (mini_window_abi == abi) {
                            mini_closed_hooked = false;
                            mini_closed_token = {};
                            mini_window = nullptr;
                            mini_window_abi = nullptr;
                            mini_saved.clear();
                            mini_themed = false;
                            mini_tree_dumped = false;
                            mini_null_content_logged = false;
                            log("MiniPlayer window closed; cleared MiniPlayer tracking state.");
                        }
                    } catch (...) {}
                });
                mini_closed_hooked = true;
            } catch (...) {}
            log("Discovered live Apple Music MiniPlayerWindow; hooking & live-theming.");
            apply_theme_to_miniplayer_on_ui_thread(mini_window, current_snapshot, true);

            // Schedule a short follow-up pass 260ms later to catch deferred MiniPlayer XAML template inflation!
            if (dispatcher) {
                if (!mini_restyle_timer) {
                    mini_restyle_timer = dispatcher.CreateTimer();
                    mini_restyle_timer.Interval(std::chrono::milliseconds(260));
                    mini_restyle_timer.IsRepeating(false);
                    auto alive_ref = alive;
                    mini_restyle_timer.Tick([this, alive_ref](auto const&, auto const&) {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        try {
                            if (mini_window && current_snapshot && active_fx.miniplayer_theme) {
                                apply_theme_to_miniplayer_on_ui_thread(mini_window, current_snapshot, false);
                            }
                        } catch (...) {}
                    });
                }
                mini_restyle_timer.Start();
            }
        } else {
            const std::string want_sig = compute_mini_theme_sig(current_snapshot);
            const bool sig_changed = (want_sig != mini_applied_theme_sig);
            apply_theme_to_miniplayer_on_ui_thread(mini_window, current_snapshot, force_full_reapply || sig_changed);
        }
    }

    // -------------------------------------------------------------------------
    // MainWindow Inner Page & Modal Styling
    // -------------------------------------------------------------------------

    void style_subtree_canvas_and_cards(
        const mux::DependencyObject& page_root,
        const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& snap,
        bool quiet_log = false) {
        if (!snap || !page_root) return;
        const auto canvas = snap->find("canvas");
        const auto surface = snap->find("surface");
        const auto elevated = snap->find("elevated");
        const auto hairline = snap->find("hairline");
        const auto ink_primary = snap->find("ink.primary");
        const auto ink_secondary = snap->find("ink.secondary");
        if (!canvas || !surface || !ink_primary || !ink_secondary) return;

        const ThemeVisualProfile prof = visual_profile_for_theme(snap->theme_id);
        const bool is_liquid_glass = (snap->theme_id == "liquid-glass") || (active_fx.layout_style == 5u);
        const bool is_mica = !is_liquid_glass && (prof.material == betteram::core::ThemeMaterial::Mica);
        const bool is_backdrop_transparent = is_liquid_glass || is_mica;
        const bool is_light_scheme = (snap->scheme == betteram::core::ColorScheme::Light);
        const auto c_canvas_eff = is_backdrop_transparent ? betteram::core::Rgba8{0, 0, 0, 0} : canvas->rgba;
        const auto c_surface_eff = is_liquid_glass
            ? (is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 138} : betteram::core::Rgba8{255, 255, 255, 22})
            : (is_mica ? (is_light_scheme ? betteram::core::Rgba8{255, 255, 255, 188} : betteram::core::Rgba8{255, 255, 255, 16})
                       : surface->rgba);
        const muxm::SolidColorBrush br_canvas(to_winrt_color(c_canvas_eff));
        const muxm::SolidColorBrush br_surface(to_winrt_color(c_surface_eff));
        const muxm::Brush br_hairline = is_liquid_glass
            ? make_liquid_glass_rim_brush(is_light_scheme, 0.72).as<muxm::Brush>()
            : muxm::SolidColorBrush(to_winrt_color(hairline ? hairline->rgba : surface->rgba)).as<muxm::Brush>();
        const muxm::SolidColorBrush br_ink_primary(to_winrt_color(ink_primary->rgba));
        const muxm::SolidColorBrush br_ink_secondary(to_winrt_color(ink_secondary->rgba));

        struct PItem {
            mux::DependencyObject obj;
            int depth;
            bool inside_button_or_art;
        };
        // Breadth-first traversal guarantees top-level page roots, ScrollViewers, ListViews,
        // sticky headers, and BackDrops are styled BEFORE deep playlist track rows exhaust the budget.
        std::deque<PItem> queue;
        queue.push_back({page_root, 0, false});
        int visited = 0;
        int styled = 0;
        const int max_visit = is_backdrop_transparent ? 8000 : 4500;

        while (!queue.empty() && visited < max_visit) {
            const auto it = queue.front();
            queue.pop_front();
            ++visited;

            try {
                std::string name;
                if (auto fe = it.obj.try_as<mux::FrameworkElement>()) {
                    name = wide_to_utf8(fe.Name());
                }
                const std::string tname = wide_to_utf8(winrt::get_class_name(it.obj));

                if (is_betteram_injected_name(name)) continue;

                // Keep Buttons, ToggleSwitches, CheckBoxes, and Artwork untouched so we never break controls or covers!
                // Note: DO NOT skip "Card" — Apple Music's "Suggested Songs" & Settings cards use Card/Expander containers
                // whose neutral-grey stock backgrounds MUST be themed!
                const bool is_interactive_child =
                    it.inside_button_or_art ||
                    contains_icase(tname, "Button") ||
                    contains_icase(tname, "ToggleSwitch") ||
                    contains_icase(tname, "CheckBox") ||
                    contains_icase(tname, "ComboBox") ||
                    contains_icase(tname, "Slider") ||
                    contains_icase(tname, "TextBox") ||
                    contains_icase(tname, "AutoSuggest") ||
                    contains_icase(tname, "Image") ||
                    contains_icase(name, "Artwork") ||
                    contains_icase(name, "Thumbnail");

                // Also hide/recolor Apple's custom BackDrop control inside ContentFrame (used behind sticky search/filter bars!)
                if (contains_icase(tname, "BackDrop")) {
                    if (is_backdrop_transparent) {
                        if (auto fe = it.obj.try_as<mux::FrameworkElement>(); fe && fe.Opacity() > 0.05) {
                            main_saved.saved_opacities.push_back({winrt::make_weak(fe), fe.Opacity()});
                            fe.Opacity(0.0);
                            ++styled;
                        }
                    } else if (auto ctrl = it.obj.try_as<muxc::Control>()) {
                        if (!is_already_theme_color(ctrl.Background(), c_canvas_eff, c_surface_eff)) {
                            main_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), ctrl.Foreground(), ctrl.CornerRadius()});
                            ctrl.Background(br_canvas);
                            ++styled;
                        }
                    } else if (auto fe = it.obj.try_as<mux::FrameworkElement>()) {
                        if (fe.Opacity() > 0.05) {
                            main_saved.saved_opacities.push_back({winrt::make_weak(fe), fe.Opacity()});
                            fe.Opacity(0.0);
                            ++styled;
                        }
                    }
                }

                if (auto ctrl = it.obj.try_as<muxc::Control>()) {
                    const bool is_expander = contains_icase(tname, "Expander");
                    if (is_expander) {
                        if (!is_already_theme_color(ctrl.Background(), c_surface_eff, c_canvas_eff)) {
                            main_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), ctrl.Foreground(), ctrl.CornerRadius()});
                            ctrl.Background(br_surface);
                            ++styled;
                        }
                    } else if (it.depth <= (is_backdrop_transparent ? 12 : 4) && !is_interactive_child) {
                        if (contains_icase(tname, "Page") || contains_icase(tname, "UserControl") ||
                            contains_icase(tname, "ScrollViewer") || contains_icase(tname, "ListView") ||
                            contains_icase(tname, "GridView")) {
                            if (!is_already_theme_color(ctrl.Background(), c_canvas_eff, c_surface_eff)) {
                                main_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), ctrl.Foreground(), ctrl.CornerRadius()});
                                ctrl.Background(br_canvas);
                                ctrl.Foreground(br_ink_primary);
                                ++styled;
                            }
                        }
                    } else if (!is_interactive_child && is_neutral_stock_brush(ctrl.Background()) &&
                               !is_already_theme_color(ctrl.Background(), c_canvas_eff, c_surface_eff)) {
                        const bool is_comp = ctrl.Background() &&
                                             (ctrl.Background().try_as<muxm::AcrylicBrush>() != nullptr ||
                                              ctrl.Background().try_as<muxm::XamlCompositionBrushBase>() != nullptr);
                        main_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), ctrl.Foreground(), ctrl.CornerRadius()});
                        ctrl.Background(is_comp ? br_surface : br_canvas);
                        ++styled;
                    }
                } else if (auto cp = it.obj.try_as<muxc::ContentPresenter>()) {
                    if (is_backdrop_transparent && !is_interactive_child && is_neutral_stock_brush(cp.Background()) &&
                        !is_already_theme_color(cp.Background(), c_canvas_eff, c_surface_eff)) {
                        main_saved.saved_content_presenters.push_back({winrt::make_weak(cp), cp.Background()});
                        cp.Background(br_canvas);
                        ++styled;
                    }
                } else if (auto rect = it.obj.try_as<mux::Shapes::Rectangle>()) {
                    if (!is_interactive_child && is_neutral_stock_brush(rect.Fill()) &&
                        !is_already_theme_color(rect.Fill(), c_canvas_eff, c_surface_eff) &&
                        rect.ActualWidth() >= 48.0 && rect.ActualHeight() >= 18.0) {
                        main_saved.saved_shape_fills.push_back({winrt::make_weak(rect.as<mux::Shapes::Shape>()), rect.Fill()});
                        rect.Fill(br_canvas);
                        ++styled;
                    }
                } else if (auto panel = it.obj.try_as<muxc::Panel>()) {
                    const bool neutral = is_neutral_stock_brush(panel.Background());
                    if (!is_interactive_child &&
                        (it.depth <= 3 || neutral) &&
                        !is_already_theme_color(panel.Background(), c_canvas_eff, c_surface_eff)) {
                        const bool is_acrylic = panel.Background() && panel.Background().try_as<muxm::AcrylicBrush>() != nullptr;
                        main_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                        const bool is_inset_card = is_acrylic || (it.depth >= 8 && (contains_icase(name, "Card") ||
                                                                                    contains_icase(name, "Expander") ||
                                                                                    contains_icase(name, "Suggested") ||
                                                                                    contains_icase(name, "Header") ||
                                                                                    contains_icase(name, "Search") ||
                                                                                    contains_icase(name, "ContentContainer")));
                        panel.Background(is_inset_card ? br_surface : br_canvas);
                        ++styled;
                    }
                } else if (auto border = it.obj.try_as<muxc::Border>()) {
                    const bool neutral = is_neutral_stock_brush(border.Background());
                    if (!is_interactive_child && neutral &&
                        !is_already_theme_color(border.Background(), c_canvas_eff, c_surface_eff) &&
                        !is_already_theme_color(border.Background(), elevated ? elevated->rgba : c_surface_eff, c_surface_eff)) {
                        const bool is_acrylic = border.Background() && border.Background().try_as<muxm::AcrylicBrush>() != nullptr;
                        main_saved.saved_borders.push_back({
                            winrt::make_weak(border),
                            border.Background(),
                            border.BorderBrush(),
                            border.BorderThickness(),
                            border.CornerRadius(),
                        });
                        const bool use_surface = is_acrylic || (border.CornerRadius().TopLeft >= 4.0);
                        border.Background(use_surface ? br_surface : br_canvas);
                        if (is_liquid_glass && use_surface) {
                            border.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        } else if (hairline && (border.BorderThickness().Bottom > 0.0 || border.BorderThickness().Top > 0.0)) {
                            border.BorderBrush(br_hairline);
                        }
                        ++styled;
                    }
                } else if (auto tb = it.obj.try_as<muxc::TextBlock>()) {
                    const bool is_heading =
                        (name == "PageHeaderTitle" || contains_icase(name, "Header") || contains_icase(name, "Title"));
                    const bool is_sub =
                        (contains_icase(name, "Artist") || contains_icase(name, "Subtitle") || contains_icase(name, "Album"));
                    if (is_heading && !is_interactive_child && tb.FontSize() >= 18.0 &&
                        !is_already_theme_color(tb.Foreground(), ink_primary->rgba, ink_primary->rgba)) {
                        main_saved.saved_texts.push_back({winrt::make_weak(tb), tb.Foreground(), tb.FontFamily()});
                        tb.Foreground(br_ink_primary);
                        if (!prof.title_font.empty()) {
                            tb.FontFamily(muxm::FontFamily(winrt::hstring(prof.title_font)));
                        }
                        ++styled;
                    } else if (is_sub && !is_interactive_child &&
                               !is_already_theme_color(tb.Foreground(), ink_secondary->rgba, ink_secondary->rgba)) {
                        main_saved.saved_texts.push_back({winrt::make_weak(tb), tb.Foreground(), tb.FontFamily()});
                        tb.Foreground(br_ink_secondary);
                        ++styled;
                    }
                }

                const int cc = muxm::VisualTreeHelper::GetChildrenCount(it.obj);
                if (cc > 0 && cc <= 80 && it.depth < 30) {
                    for (int i = 0; i < cc; ++i) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(it.obj, i)) {
                            queue.push_back({ch, it.depth + 1, is_interactive_child});
                        }
                    }
                }
            } catch (...) {}
        }
        if (!quiet_log || styled > 0) {
            log("Styled inner page (" + std::to_string(styled) + " new surfaces across " + std::to_string(visited) + " nodes).");
        }
    }

    void style_content_frame_page(const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& snap, bool quiet_log = false) {
        if (!snap) return;
        if (content_frame) {
            try {
                if (auto page_content = content_frame.Content()) {
                    if (auto page_root = page_content.try_as<mux::DependencyObject>()) {
                        style_subtree_canvas_and_cards(page_root, snap, quiet_log);
                    }
                }
            } catch (...) {}
        }
        // Also style Apple Music Settings / Dialogs hosted in ContentPresenter#ModalContentPresenter!
        if (modal_presenter) {
            try {
                if (muxm::VisualTreeHelper::GetChildrenCount(modal_presenter) > 0) {
                    style_subtree_canvas_and_cards(modal_presenter, snap, quiet_log);
                }
            } catch (...) {}
        }
    }

    // -------------------------------------------------------------------------
    // 15 Live Visual / Layout / HUD Effects (Layered cleanly on top of Theme!)
    // -------------------------------------------------------------------------

    void save_grid_fx_once(const muxc::Grid& g) {
        if (!g) return;
        if (fx_saved.touched_grids.insert(winrt::get_abi(g)).second) {
            auto cr = g.CornerRadius();
            if (cr.TopLeft >= 500.0) {
                cr = mux::CornerRadius{4.0, 4.0, 4.0, 4.0};
            }
            fx_saved.grids.push_back({
                winrt::make_weak(g),
                g.Background(),
                g.BorderBrush(),
                g.BorderThickness(),
                cr,
                g.Margin(),
                g.Padding(),
            });
        }
    }

    void save_border_fx_once(const muxc::Border& b) {
        if (!b) return;
        if (fx_saved.touched_borders.insert(winrt::get_abi(b)).second) {
            auto cr = b.CornerRadius();
            if (cr.TopLeft >= 500.0) {
                cr = mux::CornerRadius{4.0, 4.0, 4.0, 4.0};
            }
            fx_saved.borders.push_back({
                winrt::make_weak(b),
                b.Background(),
                b.BorderBrush(),
                b.BorderThickness(),
                cr,
                b.Margin(),
            });
        }
    }

    void save_control_fx_once(const muxc::Control& c) {
        if (!c) return;
        if (fx_saved.touched_controls.insert(winrt::get_abi(c)).second) {
            auto cr = c.CornerRadius();
            if (cr.TopLeft >= 500.0) {
                cr = mux::CornerRadius{4.0, 4.0, 4.0, 4.0};
            }
            fx_saved.controls.push_back({
                winrt::make_weak(c),
                c.Background(),
                c.Foreground(),
                c.BorderBrush(),
                c.BorderThickness(),
                cr,
                c.Padding(),
                c.Margin(),
                c.MinHeight(),
                c.Height(),
            });
        }
    }

    void save_layout_fx_once(const mux::FrameworkElement& fe) {
        if (!fe) return;
        if (fx_saved.touched_layouts.insert(winrt::get_abi(fe)).second) {
            fx_saved.layouts.push_back({
                winrt::make_weak(fe),
                fe.Margin(),
                fe.MinHeight(),
                fe.Height(),
                fe.MaxWidth(),
                fe.HorizontalAlignment(),
                fe.VerticalAlignment(),
            });
        }
    }

    std::size_t save_text_fx_once(const muxc::TextBlock& tb) {
        if (!tb) return std::numeric_limits<std::size_t>::max();
        void* const abi = winrt::get_abi(tb);
        if (const auto it = fx_saved.text_fx_index.find(abi); it != fx_saved.text_fx_index.end()) {
            return it->second;
        }
        const std::size_t idx = fx_saved.texts.size();
        fx_saved.texts.push_back({
            winrt::make_weak(tb),
            tb.Foreground(),
            tb.FontSize(),
            tb.FontWeight(),
            tb.TextAlignment(),
            tb.HorizontalAlignment(),
            tb.Opacity(),
        });
        fx_saved.text_fx_index.emplace(abi, idx);
        return idx;
    }

    void save_mini_grid_fx_once(const muxc::Grid& g) {
        if (!g) return;
        if (fx_saved.touched_mini_fx_grids.insert(winrt::get_abi(g)).second) {
            fx_saved.mini_fx_grids.push_back({
                winrt::make_weak(g),
                g.Background(),
                g.BorderBrush(),
                g.BorderThickness(),
                g.CornerRadius(),
                g.Margin(),
                g.Padding(),
            });
        }
    }

    void save_mini_border_fx_once(const muxc::Border& b) {
        if (!b) return;
        if (fx_saved.touched_mini_fx_borders.insert(winrt::get_abi(b)).second) {
            fx_saved.mini_fx_borders.push_back({
                winrt::make_weak(b),
                b.Background(),
                b.BorderBrush(),
                b.BorderThickness(),
                b.CornerRadius(),
                b.Margin(),
            });
        }
    }

    void save_mini_control_fx_once(const muxc::Control& c) {
        if (!c) return;
        if (fx_saved.touched_mini_fx_controls.insert(winrt::get_abi(c)).second) {
            fx_saved.mini_fx_controls.push_back({
                winrt::make_weak(c),
                c.Background(),
                c.Foreground(),
                c.BorderBrush(),
                c.BorderThickness(),
                c.CornerRadius(),
                c.Padding(),
                c.Margin(),
                c.MinHeight(),
                c.Height(),
            });
        }
    }

    muxm::CompositeTransform ensure_composite_transform(const mux::FrameworkElement& fe, bool is_mini) {
        if (!fe) return nullptr;
        try {
            void* const abi = winrt::get_abi(fe);
            auto& touched = is_mini ? fx_saved.touched_mini_transforms : fx_saved.touched_transforms;
            auto& saved_vec = is_mini ? fx_saved.mini_transforms : fx_saved.transforms;
            if (touched.insert(abi).second) {
                saved_vec.push_back({
                    winrt::make_weak(fe),
                    fe.RenderTransform(),
                    fe.RenderTransformOrigin(),
                });
                fe.RenderTransformOrigin(winrt::Windows::Foundation::Point{0.5f, 0.5f});
                muxm::CompositeTransform ct;
                fe.RenderTransform(ct);
                return ct;
            }
            if (auto existing = fe.RenderTransform().try_as<muxm::CompositeTransform>()) {
                return existing;
            }
            fe.RenderTransformOrigin(winrt::Windows::Foundation::Point{0.5f, 0.5f});
            muxm::CompositeTransform ct;
            fe.RenderTransform(ct);
            return ct;
        } catch (...) {
            return nullptr;
        }
    }

    void ensure_audio_shm_open() {
        if (!audio_shm.is_open() && !log_dir.empty()) {
            static_cast<void>(audio_shm.open(log_dir.parent_path()));
        }
    }

    bool is_audio_playing_now() {
        ensure_audio_shm_open();
        const std::uint64_t now_ms = GetTickCount64();
        if (const auto* s = audio_shm.get()) {
            if (s->current_track_is_playing.load(std::memory_order_relaxed) != 0u) {
                return true;
            }
            const auto active = s->wasapi_stream_active.load(std::memory_order_relaxed);
            const auto last_tick = s->last_audio_tick_ms.load(std::memory_order_acquire);
            if (active != 0u && last_tick > 0u && now_ms >= last_tick && (now_ms - last_tick) <= 900u) {
                return true;
            }
        }
        {
            std::scoped_lock lk(playback_mu);
            if (ext_updated_tick_ms > 0u && now_ms >= ext_updated_tick_ms && (now_ms - ext_updated_tick_ms) <= 5000u) {
                if (ext_is_playing) return true;
            }
        }
        return ui_smoothed_energy > 0.015f;
    }

    double resolve_live_track_duration_sec() {
        ensure_audio_shm_open();
        if (const auto* s = audio_shm.get()) {
            const float shm_dur = s->current_track_duration_sec.load(std::memory_order_relaxed);
            if (std::isfinite(shm_dur) && shm_dur > 1.0f) {
                return static_cast<double>(shm_dur);
            }
        }
        {
            std::scoped_lock lk(playback_mu);
            if (std::isfinite(ext_duration_sec) && ext_duration_sec > 1.0) {
                return ext_duration_sec;
            }
            if (std::isfinite(latest_playback.duration_sec) && latest_playback.duration_sec > 1.0) {
                return latest_playback.duration_sec;
            }
        }
        // Fallback: inspect live LCD scrubber / time TextBlocks immediately on UI thread
        if (main_window) {
            try {
                if (auto root_dep = main_window.Content().try_as<mux::DependencyObject>()) {
                    if (auto lcd_g = find_lcd_inner_grid(root_dep, 2200)) {
                        double elapsed = -1.0;
                        double remaining = -1.0;
                        double total = -1.0;
                        std::vector<mux::DependencyObject> st{lcd_g};
                        int seen = 0;
                        while (!st.empty() && seen < 140) {
                            auto cur = st.back(); st.pop_back(); ++seen;
                            if (auto sl = cur.try_as<muxc::Slider>()) {
                                const double mx = sl.Maximum();
                                if (std::isfinite(mx) && mx > 5.0 && mx < 86400.0) {
                                    total = mx;
                                }
                            } else if (auto tb = cur.try_as<muxc::TextBlock>()) {
                                bool neg = false;
                                const auto parsed = parse_time_mmss(wide_to_utf8(tb.Text()), neg);
                                if (parsed) {
                                    if (neg) remaining = *parsed;
                                    else if (elapsed < 0.0) elapsed = *parsed;
                                    else total = *parsed;
                                }
                            }
                            const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                            for (int i = cc - 1; i >= 0 && i < 24; --i) {
                                if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                            }
                        }
                        if (elapsed >= 0.0 && remaining >= 0.0) return elapsed + remaining;
                        if (total > 1.0) return total;
                    }
                }
            } catch (...) {}
        }
        return 0.0;
    }

    void update_song_info_card_on_ui_thread(const LivePlaybackSnapshot& snap) {
        if (!active_fx.song_info_panel || song_info_dismissed) return;
        const EffectivePalette pal = resolve_effective_palette();
        try {
            if (song_info_title_txt) {
                const std::wstring wt = utf8_to_wide(snap.title.empty() ? "Nothing Playing" : snap.title);
                if (song_info_title_txt.Text() != wt) song_info_title_txt.Text(wt);
            }
            if (song_info_artist_txt) {
                std::string subtitle = snap.artist;
                if (!snap.album.empty()) {
                    if (!subtitle.empty()) subtitle += " · ";
                    subtitle += snap.album;
                }
                const std::wstring wa = utf8_to_wide(subtitle.empty() ? "Better Apple Music" : subtitle);
                if (song_info_artist_txt.Text() != wa) song_info_artist_txt.Text(wa);
            }
            if (song_info_format_txt) {
                const std::wstring wf = utf8_to_wide(format_studio_audio_quality(snap));
                if (song_info_format_txt.Text() != wf) song_info_format_txt.Text(wf);
            }
            if (song_info_bpm_key_txt) {
                std::ostringstream oss;
                if (snap.bpm > 20.0f && snap.bpm < 300.0f) {
                    oss << static_cast<int>(std::lround(snap.bpm)) << " BPM";
                } else {
                    oss << "-- BPM";
                }
                if (!snap.key_label.empty() && snap.key_label != "Analyzing...") {
                    oss << " · " << snap.key_label;
                } else {
                    oss << " · Key --";
                }
                const std::wstring wb = utf8_to_wide(oss.str());
                if (song_info_bpm_key_txt.Text() != wb) song_info_bpm_key_txt.Text(wb);
            }
            if (song_info_dsp_txt) {
                const std::string dsp_str = (snap.active_dsp_fx_count > 0u)
                                                ? ("DSP Chain: " + std::to_string(snap.active_dsp_fx_count) + " active")
                                                : "DSP Chain: Bit-Perfect";
                const std::wstring wd = utf8_to_wide(dsp_str);
                if (song_info_dsp_txt.Text() != wd) song_info_dsp_txt.Text(wd);
            }
            if (song_info_swatch) {
                song_info_swatch.Background(muxm::SolidColorBrush(to_winrt_color(pal.accent)));
            }
            if (song_info_swatch_hex_txt) {
                const std::wstring wh = utf8_to_wide(format_rgba_hex(pal.accent));
                if (song_info_swatch_hex_txt.Text() != wh) song_info_swatch_hex_txt.Text(wh);
            }
        } catch (...) {}
    }

    void scrape_live_lyrics_on_ui_thread(
        const mux::DependencyObject& root_el,
        std::string& current_out,
        std::string& next_out) {
        current_out.clear();
        next_out.clear();
        if (!root_el) return;

        auto scan_lyrics_root = [&](const mux::DependencyObject& search_root) -> bool {
            if (!search_root) return false;
            std::vector<mux::DependencyObject> st{search_root};
            int seen = 0;
            while (!st.empty() && seen < 2000) {
                auto cur = st.back();
                st.pop_back();
                ++seen;

                const std::string tname = wide_to_utf8(winrt::get_class_name(cur));
                std::string name;
                if (auto fe = cur.try_as<mux::FrameworkElement>()) {
                    if (fe.Visibility() == mux::Visibility::Collapsed) {
                        continue;
                    }
                    name = wide_to_utf8(fe.Name());
                }
                if (is_betteram_injected_name(name)) continue;

                const bool is_lyrics_view =
                    contains_icase(tname, "LyricsView") ||
                    contains_icase(tname, "LyricsHostView") ||
                    contains_icase(tname, "KaraokeLyricsView");

                if (is_lyrics_view) {
                    if (auto vfe = cur.try_as<mux::FrameworkElement>()) {
                        if (vfe.ActualHeight() <= 20.0 || vfe.ActualWidth() <= 20.0) {
                            continue;
                        }
                    }

                    struct ScrapedLine {
                        std::string text;
                        double parent_op{1.0};
                        double self_op{1.0};
                        std::uint8_t fg_alpha{255u};
                        double fg_luma{255.0};
                        std::uint16_t weight{400u};
                    };
                    std::vector<ScrapedLine> lines;

                    struct LNode {
                        mux::DependencyObject obj;
                        double ancestor_op;
                        bool inside_chrome;
                    };
                    std::vector<LNode> lst{{cur, 1.0, false}};
                    int lseen = 0;
                    while (!lst.empty() && lseen < 1400) {
                        const auto lcur = lst.back();
                        lst.pop_back();
                        ++lseen;

                        std::string lname;
                        double node_op = 1.0;
                        if (auto lfe = lcur.obj.template try_as<mux::FrameworkElement>()) {
                            if (lfe.Visibility() == mux::Visibility::Collapsed) {
                                continue;
                            }
                            lname = wide_to_utf8(lfe.Name());
                            try { node_op = lfe.Opacity(); } catch (...) {}
                        }
                        const std::string ltname = wide_to_utf8(winrt::get_class_name(lcur.obj));
                        const bool next_chrome =
                            lcur.inside_chrome ||
                            is_betteram_injected_name(lname) ||
                            lname == "UnloadedTextBlock" ||
                            lname == "LoadingTextBlock" ||
                            lname == "NotAvailableTextBlock" ||
                            lname == "LyricsMenuButton" ||
                            contains_icase(ltname, "Button") ||
                            contains_icase(ltname, "FontIcon") ||
                            contains_icase(ltname, "SymbolIcon");
                        if (next_chrome) continue;

                        if (auto ltb = lcur.obj.template try_as<muxc::TextBlock>()) {
                            const double fs = ltb.FontSize();
                            if (fs >= 13.0) {
                                const std::string txt = trim_utf8_copy(wide_to_utf8(ltb.Text()));
                                if (!txt.empty() && !is_lcd_non_metadata_text(txt)) {
                                    std::uint8_t alpha = 255u;
                                    double luma = 255.0;
                                    std::uint16_t fw = 400u;
                                    try {
                                        if (auto sb = ltb.Foreground().template try_as<muxm::SolidColorBrush>()) {
                                            const auto col = sb.Color();
                                            alpha = col.A;
                                            luma = (0.299 * col.R + 0.587 * col.G + 0.114 * col.B) *
                                                   (static_cast<double>(col.A) / 255.0);
                                        }
                                        fw = ltb.FontWeight().Weight;
                                    } catch (...) {}
                                    lines.push_back({txt, lcur.ancestor_op, node_op, alpha, luma, fw});
                                }
                            }
                            continue;
                        }

                        const double child_anc_op = lcur.ancestor_op * std::clamp(node_op, 0.0, 1.0);
                        const int lcc = muxm::VisualTreeHelper::GetChildrenCount(lcur.obj);
                        if (lcc > 0 && lcc <= 80) {
                            for (int li = lcc - 1; li >= 0; --li) {
                                if (auto lch = muxm::VisualTreeHelper::GetChild(lcur.obj, li)) {
                                    lst.push_back({lch, child_anc_op, next_chrome});
                                }
                            }
                        }
                    }

                    if (lines.empty()) continue;

                    double min_parent_op = 1.0;
                    double max_parent_op = 0.0;
                    double min_self_op = 1.0;
                    double max_self_op = 0.0;
                    std::uint8_t min_alpha = 255u;
                    std::uint8_t max_alpha = 0u;
                    double min_luma = 255.0;
                    double max_luma = 0.0;
                    std::uint16_t min_w = 999u;
                    std::uint16_t max_w = 0u;
                    for (const auto& ln : lines) {
                        min_parent_op = std::min(min_parent_op, ln.parent_op);
                        max_parent_op = std::max(max_parent_op, ln.parent_op);
                        min_self_op = std::min(min_self_op, ln.self_op);
                        max_self_op = std::max(max_self_op, ln.self_op);
                        min_alpha = std::min(min_alpha, ln.fg_alpha);
                        max_alpha = std::max(max_alpha, ln.fg_alpha);
                        min_luma = std::min(min_luma, ln.fg_luma);
                        max_luma = std::max(max_luma, ln.fg_luma);
                        min_w = std::min(min_w, ln.weight);
                        max_w = std::max(max_w, ln.weight);
                    }

                    const bool parent_varies = (max_parent_op - min_parent_op) >= 0.15;
                    const bool self_varies = (!parent_varies) && ((max_self_op - min_self_op) >= 0.15);
                    const bool alpha_varies = (!parent_varies && !self_varies) && (max_alpha > min_alpha + 40u);
                    const bool luma_varies = (!parent_varies && !self_varies && !alpha_varies) && ((max_luma - min_luma) >= 42.0);
                    const bool weight_varies = (!parent_varies && !self_varies && !alpha_varies && !luma_varies) && (max_w >= min_w + 150u);

                    if (parent_varies || self_varies || alpha_varies || luma_varies || weight_varies) {
                        auto is_active_line = [&](const ScrapedLine& ln) -> bool {
                            if (parent_varies) return ln.parent_op >= max_parent_op - 0.12;
                            if (self_varies) return ln.self_op >= max_self_op - 0.12;
                            if (alpha_varies) return ln.fg_alpha >= max_alpha - 24u;
                            if (luma_varies) return ln.fg_luma >= max_luma - 28.0;
                            return ln.weight >= max_w - 50u;
                        };

                        std::size_t first_active = lines.size();
                        for (std::size_t i = 0; i < lines.size(); ++i) {
                            if (is_active_line(lines[i])) {
                                first_active = i;
                                break;
                            }
                        }
                        if (first_active < lines.size()) {
                            current_out = lines[first_active].text;
                            std::size_t scan = first_active + 1u;
                            // If a Karaoke line is split across short word fragments that share active state, join them cleanly.
                            while (scan < lines.size() && is_active_line(lines[scan])) {
                                if (current_out.size() < 96u && lines[scan].text.size() <= 24u) {
                                    current_out += " ";
                                    current_out += lines[scan].text;
                                }
                                ++scan;
                            }
                            for (std::size_t j = scan; j < lines.size(); ++j) {
                                if (!lines[j].text.empty() && lines[j].text != current_out) {
                                    next_out = lines[j].text;
                                    break;
                                }
                            }
                            return true;
                        }
                    } else if (lines.size() == 1u) {
                        current_out = lines[0].text;
                        return true;
                    }
                    continue;
                }

                const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                if (cc > 0 && cc <= 64) {
                    for (int i = cc - 1; i >= 0; --i) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                    }
                }
            }
            return false;
        };

        try {
            if (auto split = find_named_element(root_el, L"ContentSplitView", 1500)) {
                if (scan_lyrics_root(split)) return;
            }
            if (mini_window) {
                auto mini_dq = mini_window.DispatcherQueue();
                if (!mini_dq || mini_dq.HasThreadAccess()) {
                    if (auto mr = mini_window.Content().try_as<mux::DependencyObject>()) {
                        static_cast<void>(scan_lyrics_root(mr));
                    }
                }
            }
        } catch (...) {}
    }

    void on_scrubber_value_changed_on_ui_thread(double new_pos_sec, double max_dur_sec) {
        if (!std::isfinite(new_pos_sec) || new_pos_sec < 0.0) return;
        PlaybackObserver observer_copy;
        LivePlaybackSnapshot snap_copy{};
        {
            std::scoped_lock lk(playback_mu);
            if (latest_playback.title.empty()) return;
            if (std::isfinite(max_dur_sec) && max_dur_sec > 1.0 && max_dur_sec < 86400.0) {
                latest_playback.duration_sec = max_dur_sec;
            }
            const double dur = latest_playback.duration_sec;
            latest_playback.position_sec = (dur > 0.0) ? std::min(new_pos_sec, dur) : new_pos_sec;
            latest_playback.updated_tick_ms = GetTickCount64();
            if (!playback_observer) return;
            observer_copy = playback_observer;
            snap_copy = latest_playback;
            last_notified_playback = snap_copy;
            has_notified_playback = true;
        }
        try {
            observer_copy(snap_copy);
        } catch (...) {}
    }

    void probe_live_playback_on_ui_thread() {
        ensure_audio_shm_open();
        const std::uint64_t now_ms = GetTickCount64();

        LivePlaybackSnapshot snap{};
        snap.updated_tick_ms = now_ms;

        // 1. Read audio telemetry from shared memory
        if (const auto* s = audio_shm.get()) {
            const bool attached = (s->engine_attached.load(std::memory_order_acquire) != 0u);
            if (attached) {
                snap.sample_rate_hz = s->sample_rate_hz.load(std::memory_order_relaxed);
                snap.bit_depth = s->bit_depth.load(std::memory_order_relaxed);
                snap.channels = s->channels.load(std::memory_order_relaxed);
                snap.is_atmos = (s->track_a_is_atmos.load(std::memory_order_relaxed) != 0u ||
                                 s->spatial_bypassed.load(std::memory_order_relaxed) != 0u ||
                                 snap.channels > 2u);
                snap.is_hi_res_lossless = (!snap.is_atmos && snap.sample_rate_hz >= 88200u && snap.bit_depth >= 24u);
                snap.is_lossless = (!snap.is_atmos && snap.sample_rate_hz >= 44100u && snap.bit_depth >= 16u);

                const float live_bpm = s->live_bpm.load(std::memory_order_relaxed);
                const float bpm_conf = s->live_bpm_confidence.load(std::memory_order_relaxed);
                const float meta_bpm = s->track_a_meta_bpm.load(std::memory_order_relaxed);
                const float avcf_bpm = s->avcf_source_bpm.load(std::memory_order_relaxed);
                if (std::isfinite(meta_bpm) && meta_bpm > 20.0f) {
                    snap.bpm = meta_bpm;
                } else if (std::isfinite(live_bpm) && live_bpm > 20.0f && bpm_conf >= 0.15f) {
                    snap.bpm = live_bpm;
                } else if (std::isfinite(avcf_bpm) && avcf_bpm > 20.0f) {
                    snap.bpm = avcf_bpm;
                }

                snap.key_label = read_shm_cstr_safe(s->live_key_label);
                snap.active_dsp_fx_count = s->active_dsp_fx_count.load(std::memory_order_relaxed);

                const auto last_tick = s->last_audio_tick_ms.load(std::memory_order_acquire);
                const auto stream_on = s->wasapi_stream_active.load(std::memory_order_relaxed);
                if (stream_on != 0u && last_tick > 0u && now_ms >= last_tick && (now_ms - last_tick) <= 900u) {
                    snap.is_playing = true;
                }
            }
            // Note: do NOT read back current_track_is_playing / current_track_position_sec /
            // current_track_duration_sec from SHM here — those fields are written BY this very
            // function (via dllmain's playback observer), so reading them back would latch position
            // and playing state forever and block live #LCDScrubber updates!
        }

        // 2. Scrape live Now Playing metadata, Play/Pause state & timeline from MainWindow Grid#LCD
        if (main_window) {
            try {
                if (auto root_dep = main_window.Content().try_as<mux::DependencyObject>()) {
                    // Query TransportControl Play/Pause button directly for instant Play/Pause ground truth.
                    if (auto tc = find_named_element(root_dep, L"TransportControl", 1400)) {
                        std::vector<mux::DependencyObject> pst{tc};
                        int pseen = 0;
                        while (!pst.empty() && pseen < 40) {
                            auto pcur = pst.back(); pst.pop_back(); ++pseen;
                            if (const auto aid = muxa::AutomationProperties::GetAutomationId(pcur);
                                aid == L"TransportControl_PlayPauseStop") {
                                const auto aname = muxa::AutomationProperties::GetName(pcur);
                                if (aname == L"Pause") {
                                    snap.is_playing = true;
                                } else if (aname == L"Play") {
                                    snap.is_playing = false;
                                }
                                break;
                            }
                            const int pcc = muxm::VisualTreeHelper::GetChildrenCount(pcur);
                            for (int pi = pcc - 1; pi >= 0 && pi < 16; --pi) {
                                if (auto pch = muxm::VisualTreeHelper::GetChild(pcur, pi)) pst.push_back(pch);
                            }
                        }
                    }

                    if (auto lcd_g = find_lcd_inner_grid(root_dep, 2200)) {
                        if (auto track_area = find_named_element(lcd_g, L"TrackTitleAndArtist", 120)) {
                            const bool area_visible =
                                (track_area.Visibility() == mux::Visibility::Visible) &&
                                (track_area.Opacity() > 0.01) &&
                                (track_area.ActualHeight() > 1.0);
                            if (area_visible) {
                                std::vector<std::string> lines;
                                std::vector<mux::DependencyObject> st{track_area};
                                int seen = 0;
                                while (!st.empty() && seen < 80 && lines.size() < 4u) {
                                    auto cur = st.back(); st.pop_back(); ++seen;
                                    const std::string tcls = wide_to_utf8(winrt::get_class_name(cur));
                                    std::string tname;
                                    if (auto cur_fe = cur.try_as<mux::FrameworkElement>()) {
                                        if (cur_fe.Visibility() == mux::Visibility::Collapsed) {
                                            continue;
                                        }
                                        tname = wide_to_utf8(cur_fe.Name());
                                    }
                                    if (is_betteram_injected_name(tname) ||
                                        tname == "CurrentTime" || tname == "Duration" || tname == "Live" ||
                                        contains_icase(tcls, "FontIcon") ||
                                        contains_icase(tcls, "SymbolIcon") ||
                                        contains_icase(tcls, "Button") ||
                                        contains_icase(tcls, "AudioBadge") ||
                                        contains_icase(tcls, "Scrubber")) {
                                        continue;
                                    }
                                    if (auto tb = cur.try_as<muxc::TextBlock>()) {
                                        const std::string t = deduplicate_ticker_text(wide_to_utf8(tb.Text()));
                                        if (!is_lcd_non_metadata_text(t)) {
                                            if (std::find(lines.begin(), lines.end(), t) == lines.end()) {
                                                lines.push_back(t);
                                            }
                                        }
                                    }
                                    const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                                    for (int i = cc - 1; i >= 0 && i < 16; --i) {
                                        if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                                    }
                                }
                                if (!lines.empty()) {
                                    snap.title = lines[0];
                                }
                                if (lines.size() >= 2u) {
                                    split_artist_and_album(lines[1], snap.artist, snap.album);
                                }
                            }
                        }

                        // Scrape live timeline from Grid#LCD (#LCDScrubber Slider is always live even when not hovered)
                        double lcd_elapsed = -1.0;
                        double lcd_remaining = -1.0;
                        double lcd_total = -1.0;
                        double slider_val = -1.0;
                        double slider_max = -1.0;
                        std::vector<mux::DependencyObject> st{lcd_g};
                        int seen = 0;
                        while (!st.empty() && seen < 160) {
                            auto cur = st.back(); st.pop_back(); ++seen;
                            if (auto sl = cur.try_as<muxc::Slider>()) {
                                const double mx = sl.Maximum();
                                const double vl = sl.Value();
                                if (std::isfinite(mx) && mx > 1.0 && mx < 86400.0) {
                                    slider_max = mx;
                                    if (std::isfinite(vl) && vl >= 0.0) slider_val = vl;
                                    void* sl_abi = winrt::get_abi(sl);
                                    if (sl_abi != nullptr && sl_abi != hooked_scrubber_abi) {
                                        if (auto prev_sl = hooked_scrubber.get()) {
                                            try { prev_sl.ValueChanged(hooked_scrubber_token); } catch (...) {}
                                        }
                                        hooked_scrubber_abi = sl_abi;
                                        hooked_scrubber = winrt::make_weak(sl);
                                        try {
                                            hooked_scrubber_token = sl.ValueChanged(
                                                [this, alive_ref = alive](
                                                    const winrt::Windows::Foundation::IInspectable& sender,
                                                    const muxc::Primitives::RangeBaseValueChangedEventArgs& args) {
                                                    if (!alive_ref || !alive_ref->load(std::memory_order_acquire)) return;
                                                    try {
                                                        double mx_now = 0.0;
                                                        if (auto s = sender.try_as<muxc::Slider>()) {
                                                            mx_now = s.Maximum();
                                                        }
                                                        on_scrubber_value_changed_on_ui_thread(args.NewValue(), mx_now);
                                                    } catch (...) {}
                                                });
                                        } catch (...) {
                                            hooked_scrubber_abi = nullptr;
                                            hooked_scrubber = {};
                                        }
                                    }
                                }
                            } else if (auto tb = cur.try_as<muxc::TextBlock>()) {
                                const std::string txt = wide_to_utf8(tb.Text());
                                if (contains_icase(txt, "Atmos")) snap.is_atmos = true;
                                if (contains_icase(txt, "Hi-Res")) { snap.is_hi_res_lossless = true; snap.is_lossless = true; }
                                else if (contains_icase(txt, "Lossless")) snap.is_lossless = true;
                                bool neg = false;
                                if (const auto parsed = parse_time_mmss(txt, neg)) {
                                    if (neg) lcd_remaining = *parsed;
                                    else if (lcd_elapsed < 0.0) lcd_elapsed = *parsed;
                                    else lcd_total = *parsed;
                                }
                            }
                            const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                            for (int i = cc - 1; i >= 0 && i < 24; --i) {
                                if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                            }
                        }
                        if (slider_max > 1.0 && slider_val >= 0.0) {
                            snap.duration_sec = slider_max;
                            snap.position_sec = std::min(slider_val, slider_max);
                        } else if (lcd_elapsed >= 0.0 && lcd_remaining >= 0.0) {
                            snap.position_sec = lcd_elapsed;
                            snap.duration_sec = lcd_elapsed + lcd_remaining;
                        } else if (lcd_total > 1.0) {
                            if (lcd_elapsed >= 0.0) snap.position_sec = lcd_elapsed;
                            snap.duration_sec = lcd_total;
                        } else if (lcd_elapsed >= 0.0) {
                            snap.position_sec = lcd_elapsed;
                        }
                    }
                    // Scrape active & next lyric line whenever Apple Music's Lyrics panel is open
                    scrape_live_lyrics_on_ui_thread(root_dep, snap.current_lyric_line, snap.next_lyric_line);
                }
            } catch (...) {}
        }

        // 3. Merge optional fresh external SMTC metadata (album / exact duration / playing state)
        PlaybackObserver observer_copy;
        bool should_notify = false;
        {
            std::scoped_lock lk(playback_mu);
            if (ext_updated_tick_ms > 0u && now_ms >= ext_updated_tick_ms && (now_ms - ext_updated_tick_ms) <= 5000u) {
                if (!ext_title.empty()) snap.title = ext_title;
                if (!ext_artist.empty()) snap.artist = ext_artist;
                if (!ext_album.empty()) snap.album = ext_album;
                if (std::isfinite(ext_duration_sec) && ext_duration_sec > 0.5) snap.duration_sec = ext_duration_sec;
                if (std::isfinite(ext_position_sec) && ext_position_sec >= 0.0) snap.position_sec = ext_position_sec;
                snap.is_playing = ext_is_playing;
            }

            if (is_lcd_non_metadata_text(snap.title)) {
                snap.title.clear();
                snap.artist.clear();
                snap.album.clear();
            }

            latest_playback = snap;

            if (playback_observer) {
                const bool idle_never_notified = (!has_notified_playback && snap.title.empty());
                if (!idle_never_notified) {
                    const bool core_changed =
                        !has_notified_playback ||
                        snap.title != last_notified_playback.title ||
                        snap.artist != last_notified_playback.artist ||
                        snap.album != last_notified_playback.album ||
                        snap.is_playing != last_notified_playback.is_playing ||
                        snap.is_atmos != last_notified_playback.is_atmos ||
                        snap.is_lossless != last_notified_playback.is_lossless ||
                        snap.current_lyric_line != last_notified_playback.current_lyric_line ||
                        snap.next_lyric_line != last_notified_playback.next_lyric_line ||
                        std::abs(snap.position_sec - last_notified_playback.position_sec) >= 0.5 ||
                        std::abs(snap.duration_sec - last_notified_playback.duration_sec) >= 0.5;
                    if (core_changed ||
                        (snap.is_playing && !snap.title.empty()) ||
                        (visualizer_open.load(std::memory_order_acquire) && !snap.title.empty())) {
                        last_notified_playback = snap;
                        has_notified_playback = true;
                        observer_copy = playback_observer;
                        should_notify = true;
                    }
                }
            }
        }

        // 4. Refresh floating Song Info card at 1 Hz & keep native Playbar Sing button mounted/synced
        if (active_fx.song_info_panel) {
            update_song_info_card_on_ui_thread(snap);
        }
        ensure_playbar_sing_button_mounted_on_ui_thread();

        // 5. Notify observer outside playback_mu so callbacks never deadlock
        if (should_notify && observer_copy) {
            try {
                observer_copy(snap);
            } catch (...) {}
        }
    }

    void ensure_playback_poll_timer_started() {
        if (!dispatcher || playback_poll_timer) return;
        playback_poll_timer = dispatcher.CreateTimer();
        playback_poll_timer.Interval(std::chrono::milliseconds(350));
        playback_poll_timer.IsRepeating(true);
        auto alive_ref = alive;
        playback_poll_timer.Tick([this, alive_ref](auto const&, auto const&) {
            if (!alive_ref->load(std::memory_order_acquire)) return;
            try {
                probe_live_playback_on_ui_thread();
            } catch (const winrt::hresult_error& ex) {
                log("playback_poll_timer hresult_error: " + std::to_string(ex.code().value));
            } catch (...) {}
        });
        playback_poll_timer.Start();
    }

    void inject_fx_child(const muxc::Panel& parent, const mux::UIElement& child, bool prepend = false) {
        if (!parent || !child) return;
        try {
            // Idempotency guard: remove any stale injected sibling with the same Name so overlays NEVER stack!
            if (auto cfe = child.try_as<mux::FrameworkElement>()) {
                const auto cname = cfe.Name();
                if (!cname.empty()) {
                    auto children = parent.Children();
                    for (std::uint32_t i = children.Size(); i > 0u; --i) {
                        if (auto existing = children.GetAt(i - 1u).try_as<mux::FrameworkElement>()) {
                            if (existing.Name() == cname) {
                                children.RemoveAt(i - 1u);
                            }
                        }
                    }
                }
            }
            if (prepend) {
                parent.Children().InsertAt(0, child);
            } else {
                parent.Children().Append(child);
            }
            fx_saved.injected.push_back({winrt::make_weak(parent), winrt::make_weak(child)});
        } catch (...) {}
    }

    void update_fx_anim_timer_state() {
        const bool need_anim = active_fx.live_beat_bar ||
                               active_fx.accent_play_glow ||
                               active_fx.kinetic_lyrics ||
                               active_fx.lyrics_centered_focus ||
                               active_fx.animated_covers ||
                               active_fx.spinning_artwork;
        hud_fx_interested.store(
            active_fx.signal_monitor ||
                active_fx.live_beat_bar ||
                active_fx.accent_play_glow ||
                active_fx.album_glow ||
                active_fx.animated_covers ||
                active_fx.spinning_artwork,
            std::memory_order_release);

        if (!need_anim) {
            if (fx_anim_timer) {
                try { fx_anim_timer.Stop(); } catch (...) {}
            }
            return;
        }
        if (dispatcher && !fx_anim_timer) {
            fx_anim_timer = dispatcher.CreateTimer();
            fx_anim_timer.Interval(std::chrono::milliseconds(50)); // Smooth 20 fps only while animated FX are ON
            fx_anim_timer.IsRepeating(true);
            auto alive_ref = alive;
            fx_anim_timer.Tick([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try {
                    tick_fx_animations_on_ui_thread();
                } catch (...) {}
            });
        }
        if (fx_anim_timer) {
            try { fx_anim_timer.Start(); } catch (...) {}
        }
    }

    void tick_fx_animations_on_ui_thread() {
        ui_anim_phase += 0.14;
        if (ui_anim_phase > 628.3185) ui_anim_phase -= 628.3185;

        float target_energy = 0.0f;
        {
            std::scoped_lock lk(hud_mu);
            target_energy = std::clamp(hud_energy_level, 0.0f, 1.0f);
        }
        ui_smoothed_energy = ui_smoothed_energy * 0.65f + target_energy * 0.35f;

        const bool playing_now = (active_fx.animated_covers || active_fx.spinning_artwork)
                                     ? is_audio_playing_now()
                                     : false;

        // 15. live_beat_bar: subtle animated audio-reactive energy bar along TransportBar rim (outside #LCD text)
        if (active_fx.live_beat_bar) {
            if (beat_bar_border) {
                try {
                    double host_w = 520.0;
                    if (auto host = beat_bar_host_grid.get()) {
                        const double aw = host.ActualWidth();
                        if (aw > 80.0) host_w = aw;
                    }
                    const double idle_pulse = 0.24 + 0.09 * std::sin(ui_anim_phase * 0.65);
                    const double active_frac = (ui_smoothed_energy > 0.025f)
                                                   ? std::clamp(0.22 + 0.74 * static_cast<double>(ui_smoothed_energy), 0.22, 0.96)
                                                   : idle_pulse;
                    const double max_w = std::max(40.0, host_w - 40.0);
                    beat_bar_border.Width(std::clamp(max_w * active_frac, 36.0, max_w));
                    beat_bar_border.Opacity((ui_smoothed_energy > 0.025f)
                                                ? std::clamp(0.58 + 0.42 * static_cast<double>(ui_smoothed_energy), 0.58, 1.0)
                                                : (0.48 + 0.14 * std::sin(ui_anim_phase * 0.65)));
                    if (beat_bar_brush) {
                        const auto stops = beat_bar_brush.GradientStops();
                        if (stops.Size() >= 3) {
                            const double center = 0.50 + 0.14 * std::sin(ui_anim_phase * 0.9);
                            stops.GetAt(1).Offset(center);
                        }
                    }
                } catch (...) {}
            }
        }

        // 1. album_glow gentle audio breathing when active
        if (active_fx.album_glow) {
            if (album_glow_border) {
                try {
                    const double pulse = active_fx.animated_covers && playing_now
                                             ? (0.06 * std::sin(cover_breath_phase))
                                             : 0.0;
                    const double op = std::clamp(0.82 + 0.18 * static_cast<double>(ui_smoothed_energy) + pulse, 0.55, 1.0);
                    album_glow_border.Opacity(op);
                } catch (...) {}
            }
        }

        // 1b. accent_play_glow live ambient radial aura breathing & top silk beam shimmer
        if (active_fx.accent_play_glow) {
            if (accent_glow_root) {
                try {
                    const double idle = 0.72 + 0.10 * std::sin(ui_anim_phase * 0.55);
                    const double op = (ui_smoothed_energy > 0.02f)
                                          ? std::clamp(0.74 + 0.26 * static_cast<double>(ui_smoothed_energy), 0.72, 1.0)
                                          : idle;
                    accent_glow_root.Opacity(op);
                    if (accent_glow_aura_brush) {
                        const float cx = static_cast<float>(0.50 + 0.10 * std::sin(ui_anim_phase * 0.38));
                        accent_glow_aura_brush.Center({cx, 0.52f});
                        accent_glow_aura_brush.GradientOrigin({cx, 0.42f});
                        const double rx = 0.62 + 0.14 * static_cast<double>(ui_smoothed_energy);
                        accent_glow_aura_brush.RadiusX(rx);
                    }
                    if (accent_glow_beam_brush) {
                        const auto stops = accent_glow_beam_brush.GradientStops();
                        if (stops.Size() >= 5) {
                            const double mid = 0.50 + 0.16 * std::sin(ui_anim_phase * 0.62);
                            stops.GetAt(1).Offset(std::max(0.08, mid - 0.24));
                            stops.GetAt(2).Offset(mid);
                            stops.GetAt(3).Offset(std::min(0.92, mid + 0.24));
                        }
                    }
                } catch (...) {}
            }
        }

        // 2. kinetic_lyrics animated shimmer gradient on Lyrics pane
        if (active_fx.kinetic_lyrics) {
            if (lyrics_wash_brush) {
                try {
                    const auto stops = lyrics_wash_brush.GradientStops();
                    if (stops.Size() >= 3) {
                        const double mid = 0.42 + 0.16 * std::sin(ui_anim_phase * 0.45);
                        stops.GetAt(1).Offset(mid);
                    }
                } catch (...) {}
            }
        }

        // Periodic cover re-scan (~1.2s) so navigating to Home/Albums/Playlists/MiniPlayer
        // immediately picks up newly loaded album covers for animated_covers & spinning_artwork!
        if (active_fx.animated_covers || active_fx.spinning_artwork) {
            ++cover_rescan_div;
            if (cover_rescan_div >= 24) {
                cover_rescan_div = 0;
                if (main_window) {
                    try {
                        if (auto root_el = main_window.Content().try_as<mux::FrameworkElement>()) {
                            if (active_fx.animated_covers) {
                                apply_animated_covers_on_ui_thread(root_el);
                            }
                            if (active_fx.spinning_artwork) {
                                apply_spinning_artwork_on_ui_thread(root_el, resolve_effective_palette());
                            }
                        }
                    } catch (...) {}
                }
            }
        }

        // 16. animated_covers: silky breathing scale + subtle parallax & beat pulse on real album covers
        if (active_fx.animated_covers && !animated_cover_targets.empty()) {
            cover_breath_phase += playing_now ? 0.085 : 0.040;
            if (cover_breath_phase > 628.3185) cover_breath_phase -= 628.3185;
            const double amp = playing_now ? 0.028 : 0.014; // 1.00..1.056 playing, gentle 1.00..1.028 browsing
            const double energy_boost = playing_now ? (0.022 * static_cast<double>(ui_smoothed_energy)) : 0.0;
            for (const auto& target : animated_cover_targets) {
                if (auto fe = target.fe.get()) {
                    try {
                        auto ct = fe.RenderTransform().try_as<muxm::CompositeTransform>();
                        if (!ct) {
                            ct = ensure_composite_transform(fe, false);
                        }
                        if (ct) {
                            const double ph = cover_breath_phase + target.phase_offset;
                            const double s = std::clamp(1.0 + amp * (1.0 - std::cos(ph)) + energy_boost, 1.0, 1.08);
                            ct.ScaleX(s);
                            ct.ScaleY(s);
                            if (target.is_hero) {
                                const double drift = playing_now ? 1.0 : 0.45;
                                ct.TranslateY(3.2 * drift * std::sin(ph * 0.5));
                                ct.TranslateX(1.6 * drift * std::cos(ph * 0.35));
                                if (!active_fx.spinning_artwork) {
                                    ct.Rotation(0.85 * drift * std::sin(ph * 0.4));
                                }
                            }
                        }
                    } catch (...) {}
                }
            }
        }

        // 17. spinning_artwork: smooth continuous ~18 deg/sec (33 RPM vinyl feel) while playing; pauses at current angle!
        if (active_fx.spinning_artwork && playing_now) {
            vinyl_angle_deg += 0.9; // 18 deg/sec * 0.05s tick
            if (vinyl_angle_deg >= 360.0) vinyl_angle_deg -= 360.0;
            for (const auto& wfe : vinyl_main_targets) {
                if (auto fe = wfe.get()) {
                    try {
                        if (auto ct = fe.RenderTransform().try_as<muxm::CompositeTransform>()) {
                            ct.Rotation(vinyl_angle_deg);
                        }
                    } catch (...) {}
                }
            }
            if (!vinyl_mini_targets.empty()) {
                mux::Window target_mini = mini_window ? mini_window : discover_miniplayer_window();
                if (target_mini) {
                    const double angle_copy = vinyl_angle_deg;
                    run_on_mini_dispatcher(target_mini, [this, angle_copy]() {
                        for (const auto& wfe : vinyl_mini_targets) {
                            if (auto fe = wfe.get()) {
                                try {
                                    if (auto ct = fe.RenderTransform().try_as<muxm::CompositeTransform>()) {
                                        ct.Rotation(angle_copy);
                                    }
                                } catch (...) {}
                            }
                        }
                    });
                }
            }
        }

        // 18. lyrics_centered_focus: refresh active-line emphasis at 4 Hz (every 250 ms) for crisp karaoke transitions!
        if (active_fx.lyrics_centered_focus) {
            ++lyrics_tick_div;
            if (lyrics_tick_div >= 5) {
                lyrics_tick_div = 0;
                if (main_window) {
                    try {
                        if (auto root_el = main_window.Content().try_as<mux::FrameworkElement>()) {
                            apply_centered_focused_lyrics_on_ui_thread(root_el, resolve_effective_palette());
                        }
                    } catch (...) {}
                }
            }
        }
    }

    void update_live_hud_on_ui_thread() {
        std::string badge;
        float energy = 0.0f;
        {
            std::scoped_lock lk(hud_mu);
            badge = hud_badge_text;
            energy = std::clamp(hud_energy_level, 0.0f, 1.0f);
        }
        if (active_fx.signal_monitor) {
            if (signal_pill_txt) {
                try {
                    const std::wstring wtxt = utf8_to_wide(badge.empty() ? "48k · 32b" : badge);
                    if (signal_pill_txt.Text() != wtxt) {
                        signal_pill_txt.Text(wtxt);
                    }
                } catch (...) {}
            }
        }
        if (active_fx.live_beat_bar && !fx_anim_timer) {
            ui_smoothed_energy = energy;
            tick_fx_animations_on_ui_thread();
        }
    }

    void purge_fx_children_from_panel(const muxc::Panel& p) {
        if (!p) return;
        try {
            auto children = p.Children();
            const std::uint32_t count = children.Size();
            for (std::int64_t i = static_cast<std::int64_t>(count) - 1; i >= 0; --i) {
                if (auto ch = children.GetAt(static_cast<std::uint32_t>(i))) {
                    if (auto fe = ch.try_as<mux::FrameworkElement>()) {
                        if (is_betteram_fx_overlay_name(fe.Name())) {
                            children.RemoveAt(static_cast<std::uint32_t>(i));
                        }
                    }
                }
            }
        } catch (...) {}
    }

    void purge_all_betteram_fx_elements(const mux::DependencyObject& root_el) {
        for (auto it = fx_saved.injected.rbegin(); it != fx_saved.injected.rend(); ++it) {
            if (auto p = it->parent.get()) {
                purge_fx_children_from_panel(p);
            }
        }
        if (!root_el) return;
        // Authoritative sweep of every host panel that can hold our FX overlays so zero duplicates or
        // stale badges can ever survive even if a weak_ref expired or WinUI rebuilt a template!
        for (const wchar_t* host_name : {L"NowPlayingToggleButtons", L"TransportBar", L"ContentGrid", L"PageRoot"}) {
            if (auto fe = find_named_element(root_el, host_name, 1600)) {
                if (auto p = fe.try_as<muxc::Panel>()) {
                    purge_fx_children_from_panel(p);
                }
                if (std::wstring_view(host_name) == L"TransportBar") {
                    try {
                        if (auto parent_p = muxm::VisualTreeHelper::GetParent(fe).try_as<muxc::Panel>()) {
                            purge_fx_children_from_panel(parent_p);
                        }
                    } catch (...) {}
                }
            }
        }
        if (auto lcd_g = find_lcd_inner_grid(root_el, 2200)) {
            purge_fx_children_from_panel(lcd_g);
        }
    }

    void restore_fx_only_on_ui_thread() {
        if (fx_anim_timer) {
            try { fx_anim_timer.Stop(); } catch (...) {}
        }

        signal_pill_txt = nullptr;
        beat_bar_border = nullptr;
        beat_bar_host_grid = nullptr;
        beat_bar_brush = nullptr;
        album_glow_border = nullptr;
        accent_glow_root = nullptr;
        accent_glow_aura_brush = nullptr;
        accent_glow_beam_brush = nullptr;
        lyrics_wash_brush = nullptr;
        hover_time_pill = nullptr;
        hover_time_txt = nullptr;
        hover_time_xform = nullptr;
        song_info_card = nullptr;
        song_info_body = nullptr;
        song_info_collapse_btn = nullptr;
        song_info_title_txt = nullptr;
        song_info_artist_txt = nullptr;
        song_info_format_txt = nullptr;
        song_info_bpm_key_txt = nullptr;
        song_info_dsp_txt = nullptr;
        song_info_swatch = nullptr;
        song_info_swatch_hex_txt = nullptr;
        animated_cover_targets.clear();
        animated_cover_abis.clear();
        vinyl_main_targets.clear();
        vinyl_main_abis.clear();
        vinyl_mini_targets.clear();
        vinyl_mini_abis.clear();
        lyrics_tick_div = 0;

        // 0. Revoke pointer event hooks (hover_time_preview) cleanly before purging elements
        for (auto it = fx_saved.pointer_hooks.rbegin(); it != fx_saved.pointer_hooks.rend(); ++it) {
            if (auto el = it->el.get()) {
                try {
                    if (it->has_moved) el.PointerMoved(it->moved_token);
                    if (it->has_exited) el.PointerExited(it->exited_token);
                } catch (...) {}
            }
        }

        // 1. Remove every injected BETTERAM_* visual FX element cleanly by allowlisted name (never leaves duplicates!)
        mux::DependencyObject root_dep{nullptr};
        if (main_window) {
            try { root_dep = main_window.Content().try_as<mux::DependencyObject>(); } catch (...) {}
        }
        purge_all_betteram_fx_elements(root_dep);

        // 1b. Restore Moveable Playbar layout (Bottom Dock / Floating Pill -> Top) cleanly!
        if (fx_saved.playbar.active) {
            const auto& pb = fx_saved.playbar;
            if (auto host = pb.host_grid.get()) {
                if (pb.has_host_size_token) {
                    try { host.SizeChanged(pb.host_size_token); } catch (...) {}
                }
                if (pb.modified_row0) {
                    try {
                        auto rows = host.RowDefinitions();
                        if (rows && rows.Size() > 0) {
                            rows.GetAt(0).Height(pb.original_row0_height);
                        }
                    } catch (...) {}
                }
            }
            if (auto bar = pb.transport_bar.get()) {
                try {
                    if (!pb.original_bar_cols.empty()) {
                        auto cols = bar.ColumnDefinitions();
                        if (cols) {
                            for (const auto& sc : pb.original_bar_cols) {
                                if (sc.index < cols.Size()) {
                                    auto c = cols.GetAt(sc.index);
                                    c.Width(sc.original_width);
                                    c.MinWidth(sc.original_min_width);
                                    c.MaxWidth(sc.original_max_width);
                                }
                            }
                        }
                    }
                    muxc::Grid::SetRow(bar, pb.original_bar_row);
                    muxc::Grid::SetRowSpan(bar, pb.original_bar_row_span);
                    bar.VerticalAlignment(pb.original_bar_v_align);
                    bar.HorizontalAlignment(pb.original_bar_h_align);
                    bar.Width(pb.original_bar_width);
                    bar.MinWidth(pb.original_bar_min_width);
                    bar.MaxWidth(pb.original_bar_max_width);
                    muxc::Canvas::SetZIndex(bar, pb.original_bar_z_index);
                } catch (...) {}
            }
            if (pb.modified_lcd_wrapper) {
                if (auto lw = pb.lcd_wrapper_fe.get()) {
                    try {
                        lw.HorizontalAlignment(pb.original_lcd_wrapper_h_align);
                        lw.Width(pb.original_lcd_wrapper_width);
                        lw.MinWidth(pb.original_lcd_wrapper_min_width);
                        lw.MaxWidth(pb.original_lcd_wrapper_max_width);
                        lw.Margin(pb.original_lcd_wrapper_margin);
                    } catch (...) {}
                }
            }
            if (pb.modified_lcd) {
                if (auto lcd = pb.lcd_fe.get()) {
                    try {
                        lcd.HorizontalAlignment(pb.original_lcd_h_align);
                        lcd.Width(pb.original_lcd_width);
                        lcd.MinWidth(pb.original_lcd_min_width);
                        lcd.MaxWidth(pb.original_lcd_max_width);
                    } catch (...) {}
                }
            }
            if (pb.modified_occlusion_col) {
                if (auto og = pb.occlusion_col_grid.get()) {
                    try {
                        auto cols = og.ColumnDefinitions();
                        if (cols && pb.occlusion_col_index < cols.Size()) {
                            auto c = cols.GetAt(pb.occlusion_col_index);
                            c.Width(pb.original_occlusion_col_width);
                            c.MinWidth(pb.original_occlusion_col_min_width);
                        }
                    } catch (...) {}
                }
            }
            if (auto split = pb.content_split.get()) {
                try {
                    muxc::Grid::SetRow(split, pb.original_split_row);
                    muxc::Grid::SetRowSpan(split, pb.original_split_row_span);
                    split.Margin(pb.original_split_margin);
                } catch (...) {}
            }
            if (auto ex = pb.exchange_overlay.get()) {
                try {
                    muxc::Grid::SetRow(ex, pb.original_exchange_row);
                    muxc::Grid::SetRowSpan(ex, pb.original_exchange_row_span);
                    ex.Margin(pb.original_exchange_margin);
                    muxc::Canvas::SetZIndex(ex, pb.original_exchange_z_index);
                } catch (...) {}
            }
            if (auto bd = pb.backdrop_fe.get()) {
                try { bd.Visibility(pb.original_backdrop_vis); } catch (...) {}
            }
            if (auto occ = pb.occlusion_fe.get()) {
                try {
                    occ.Visibility(pb.original_occlusion_vis);
                    occ.Width(pb.original_occlusion_width);
                    occ.MinWidth(pb.original_occlusion_min_width);
                } catch (...) {}
            }
        }

        // 2. Restore NavigationView pane state (zen_focus_mode)
        for (auto it = fx_saved.nav_views.rbegin(); it != fx_saved.nav_views.rend(); ++it) {
            if (auto nav = it->nav.get()) {
                try {
                    nav.PaneDisplayMode(it->original_display_mode);
                    nav.IsPaneOpen(it->original_is_pane_open);
                } catch (...) {}
            }
        }
        if (exchange_ui && main_window) {
            try {
                if (auto root_el = main_window.Content().try_as<mux::FrameworkElement>()) {
                    exchange_ui->ensure_sidebar_button_visible(root_el);
                }
            } catch (...) {}
        }

        // 3. Restore Grids (#TransportBar, #LCD, etc.)
        for (auto it = fx_saved.grids.rbegin(); it != fx_saved.grids.rend(); ++it) {
            if (auto g = it->grid.get()) {
                try {
                    g.Background(it->original_bg);
                    g.BorderBrush(it->original_border_brush);
                    g.BorderThickness(it->original_border_thickness);
                    g.CornerRadius(it->original_corner_radius);
                    g.Margin(it->original_margin);
                    g.Padding(it->original_padding);
                } catch (...) {}
            }
        }

        // 4. Restore Borders (#BorderElement, LCD borders, cards, artwork circles, etc.)
        for (auto it = fx_saved.borders.rbegin(); it != fx_saved.borders.rend(); ++it) {
            if (auto b = it->border.get()) {
                try {
                    b.Background(it->original_bg);
                    b.BorderBrush(it->original_stroke);
                    b.BorderThickness(it->original_thickness);
                    b.CornerRadius(it->original_radius);
                    b.Margin(it->original_margin);
                } catch (...) {}
            }
        }

        // 5. Restore Controls (NavigationViewItem rows, NowPlayingControl, LyricsToggleButton, etc.)
        for (auto it = fx_saved.controls.rbegin(); it != fx_saved.controls.rend(); ++it) {
            if (auto c = it->ctrl.get()) {
                try {
                    c.Background(it->original_bg);
                    c.Foreground(it->original_fg);
                    c.BorderBrush(it->original_border_brush);
                    c.BorderThickness(it->original_border_thickness);
                    c.CornerRadius(it->original_radius);
                    c.Padding(it->original_padding);
                    c.Margin(it->original_margin);
                    c.MinHeight(it->original_min_height);
                    c.Height(it->original_height);
                } catch (...) {}
            }
        }

        // 6. Restore FrameworkElement margins/heights/alignments
        for (auto it = fx_saved.layouts.rbegin(); it != fx_saved.layouts.rend(); ++it) {
            if (auto fe = it->fe.get()) {
                try {
                    fe.Margin(it->original_margin);
                    fe.MinHeight(it->original_min_height);
                    fe.Height(it->original_height);
                    fe.MaxWidth(it->original_max_width);
                    fe.HorizontalAlignment(it->original_h_align);
                    fe.VerticalAlignment(it->original_v_align);
                } catch (...) {}
            }
        }

        // 6b. Restore MainWindow RenderTransforms (animated_covers, spinning_artwork)
        for (auto it = fx_saved.transforms.rbegin(); it != fx_saved.transforms.rend(); ++it) {
            if (auto fe = it->fe.get()) {
                try {
                    fe.RenderTransform(it->original_transform);
                    fe.RenderTransformOrigin(it->original_origin);
                } catch (...) {}
            }
        }

        // 6c. Restore MiniPlayer FX (spinning_artwork circular corners & transforms) on MiniPlayer dispatcher
        if (!fx_saved.mini_transforms.empty() || !fx_saved.mini_fx_grids.empty() ||
            !fx_saved.mini_fx_borders.empty() || !fx_saved.mini_fx_controls.empty()) {
            mux::Window target_mini = mini_window ? mini_window : discover_miniplayer_window();
            if (target_mini) {
                auto saved_m_transforms = std::move(fx_saved.mini_transforms);
                auto saved_m_grids = std::move(fx_saved.mini_fx_grids);
                auto saved_m_borders = std::move(fx_saved.mini_fx_borders);
                auto saved_m_controls = std::move(fx_saved.mini_fx_controls);
                run_on_mini_dispatcher(
                    target_mini,
                    [m_t = std::move(saved_m_transforms),
                     m_g = std::move(saved_m_grids),
                     m_b = std::move(saved_m_borders),
                     m_c = std::move(saved_m_controls)]() {
                    for (auto it = m_t.rbegin(); it != m_t.rend(); ++it) {
                        if (auto fe = it->fe.get()) {
                            try {
                                fe.RenderTransform(it->original_transform);
                                fe.RenderTransformOrigin(it->original_origin);
                            } catch (...) {}
                        }
                    }
                    for (auto it = m_g.rbegin(); it != m_g.rend(); ++it) {
                        if (auto g = it->grid.get()) {
                            try {
                                g.Background(it->original_bg);
                                g.BorderBrush(it->original_border_brush);
                                g.BorderThickness(it->original_border_thickness);
                                g.CornerRadius(it->original_corner_radius);
                                g.Margin(it->original_margin);
                                g.Padding(it->original_padding);
                            } catch (...) {}
                        }
                    }
                    for (auto it = m_b.rbegin(); it != m_b.rend(); ++it) {
                        if (auto b = it->border.get()) {
                            try {
                                b.Background(it->original_bg);
                                b.BorderBrush(it->original_stroke);
                                b.BorderThickness(it->original_thickness);
                                b.CornerRadius(it->original_radius);
                                b.Margin(it->original_margin);
                            } catch (...) {}
                        }
                    }
                    for (auto it = m_c.rbegin(); it != m_c.rend(); ++it) {
                        if (auto c = it->ctrl.get()) {
                            try {
                                c.Background(it->original_bg);
                                c.Foreground(it->original_fg);
                                c.BorderBrush(it->original_border_brush);
                                c.BorderThickness(it->original_border_thickness);
                                c.CornerRadius(it->original_radius);
                                c.Padding(it->original_padding);
                                c.Margin(it->original_margin);
                                c.MinHeight(it->original_min_height);
                                c.Height(it->original_height);
                            } catch (...) {}
                        }
                    }
                });
            }
        }

        // 6d. Authoritative Spinning Vinyl Artwork un-clip safeguard:
        // Even if Apple Music recycled #ActualArtwork's inner Borders/Grids across song skips
        // (expiring weak_refs in fx_saved), walk #ActualArtwork directly and restore any 999px
        // vinyl disc CornerRadius + vinyl rim border + rotation transform back to normal album art!
        if (!active_fx.spinning_artwork) {
            auto unclip_subtree = [](const mux::DependencyObject& art_root, double default_root_r) {
                if (!art_root) return;
                std::vector<mux::DependencyObject> st{art_root};
                int seen = 0;
                while (!st.empty() && seen < 48) {
                    auto cur = st.back();
                    st.pop_back();
                    ++seen;
                    const bool is_root = (cur == art_root);
                    const double r = is_root ? default_root_r : 0.0;
                    const mux::CornerRadius normal_r{r, r, r, r};
                    try {
                        if (auto g = cur.try_as<muxc::Grid>()) {
                            if (g.CornerRadius().TopLeft >= 100.0) {
                                g.CornerRadius(normal_r);
                                g.BorderBrush(nullptr);
                                g.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            }
                        } else if (auto b = cur.try_as<muxc::Border>()) {
                            if (b.CornerRadius().TopLeft >= 100.0) {
                                b.CornerRadius(normal_r);
                                b.BorderBrush(nullptr);
                                b.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            }
                        } else if (auto c = cur.try_as<muxc::Control>()) {
                            if (c.CornerRadius().TopLeft >= 100.0) {
                                c.CornerRadius(normal_r);
                            }
                        }
                        if (is_root) {
                            if (auto fe = cur.try_as<mux::FrameworkElement>()) {
                                if (auto ct = fe.RenderTransform().try_as<muxm::CompositeTransform>()) {
                                    ct.Rotation(0.0);
                                }
                            }
                        }
                    } catch (...) {}
                    const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                    for (int ci = cc - 1; ci >= 0 && ci < 16; --ci) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(cur, ci)) st.push_back(ch);
                    }
                }
            };
            if (root_dep) {
                if (auto lcd_g = find_lcd_inner_grid(root_dep, 2200)) {
                    if (auto thumb = find_named_element(lcd_g, L"ActualArtwork", 120)) {
                        unclip_subtree(thumb, 4.0);
                    }
                    if (auto hgrid = find_named_element(lcd_g, L"ThumbnailHoverGrid", 80)) {
                        unclip_subtree(hgrid, 4.0);
                    }
                }
            }
            mux::Window target_mini = mini_window ? mini_window : discover_miniplayer_window();
            if (target_mini) {
                run_on_mini_dispatcher(target_mini, [target_mini, unclip_subtree]() {
                    if (!target_mini) return;
                    if (auto mr = target_mini.Content().try_as<mux::DependencyObject>()) {
                        for (const wchar_t* nm : {L"ActualArtwork", L"AspectRatioGrid"}) {
                            if (auto fe = find_named_element(mr, nm, 260)) {
                                unclip_subtree(fe, 8.0);
                            }
                        }
                    }
                });
            }
        }

        // 7. Restore TextBlocks (big_now_playing, high_contrast_text, kinetic_lyrics, lyrics_centered_focus)
        for (auto it = fx_saved.texts.rbegin(); it != fx_saved.texts.rend(); ++it) {
            if (auto tb = it->tb.get()) {
                try {
                    tb.Foreground(it->original_fg);
                    tb.FontSize(it->original_font_size);
                    tb.FontWeight(it->original_font_weight);
                    tb.TextAlignment(it->original_text_alignment);
                    tb.HorizontalAlignment(it->original_h_align);
                    tb.Opacity(it->original_opacity);
                } catch (...) {}
            }
        }

        // 8. Restore ResourceDictionary entries (high_contrast_text)
        for (auto it = fx_saved.dict_entries.rbegin(); it != fx_saved.dict_entries.rend(); ++it) {
            if (auto dict = it->dict.get()) {
                try {
                    const auto bkey = winrt::box_value(winrt::hstring(it->key));
                    if (it->existed) {
                        dict.Insert(bkey, it->original_val);
                    } else if (dict.HasKey(bkey)) {
                        dict.Remove(bkey);
                    }
                } catch (...) {}
            }
        }

        // 9. Bounce theme targets if resources were reverted
        for (const auto& wt : fx_saved.theme_bounce_targets) {
            if (auto fe = wt.get()) {
                try {
                    const auto cur = fe.RequestedTheme();
                    const auto bounce = (cur == mux::ElementTheme::Light)
                                            ? mux::ElementTheme::Dark
                                            : mux::ElementTheme::Light;
                    fe.RequestedTheme(bounce);
                    fe.RequestedTheme(cur);
                } catch (...) {}
            }
        }

        fx_saved.clear_tracking();
    }

    // Incremental refresh helper for dynamic/virtualized subtrees (compact_sidebar, kinetic_lyrics,
    // sharp_corners/ultra_round_corners, high_contrast_text) called both on full FX apply and on scroll/nav sync.
    void apply_dynamic_subtree_fx_on_ui_thread(const mux::DependencyObject& root_el, const EffectivePalette& pal) {
        if (!root_el) return;

        // 6. compact_sidebar: tighten leaf NavigationViewItemPresenter rows inside #MenuItemsHost!
        //    NEVER set fixed Height() on container NavigationViewItems (Library/Pins/Playlists), or their
        //    nested child items collapse & clip! Also skip FooterMenuItemsHost so the account row never clips.
        if (active_fx.compact_sidebar) {
            if (auto pane_root = find_named_element(root_el, L"PaneRoot", 1200)) {
                struct SItem { mux::DependencyObject obj; bool in_footer; };
                std::vector<SItem> st{{pane_root, false}};
                int seen = 0;
                while (!st.empty() && seen < 1400) {
                    auto cur = st.back(); st.pop_back(); ++seen;
                    try {
                        const std::string tname = wide_to_utf8(winrt::get_class_name(cur.obj));
                        std::string name;
                        if (auto fe = cur.obj.try_as<mux::FrameworkElement>()) name = wide_to_utf8(fe.Name());
                        if (is_betteram_injected_name(name)) continue;

                        const bool next_footer = cur.in_footer ||
                                                 name == "FooterMenuItemsHost" ||
                                                 name == "FooterItemsScrollViewer" ||
                                                 name == "FooterContentBorder";
                        if (next_footer) continue;

                        if (contains_icase(tname, "NavigationViewItemPresenter")) {
                            if (auto ctrl = cur.obj.try_as<muxc::Control>()) {
                                save_control_fx_once(ctrl);
                                ctrl.MinHeight(28.0);
                                ctrl.Padding(mux::Thickness{8.0, 2.0, 8.0, 2.0});
                                ctrl.Margin(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            }
                        } else if (contains_icase(tname, "NavigationViewItem") && !contains_icase(tname, "Separator")) {
                            if (auto ctrl = cur.obj.try_as<muxc::Control>()) {
                                save_control_fx_once(ctrl);
                                // ONLY relax MinHeight & Margin — NEVER set fixed Height() so expandable
                                // parent groups (Library, Pins, Playlists) still display all child playlists!
                                ctrl.MinHeight(28.0);
                                ctrl.Margin(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            }
                        } else if (name == "AutoSuggestArea") {
                            if (auto fe = cur.obj.try_as<mux::FrameworkElement>()) {
                                save_layout_fx_once(fe);
                                fe.Margin(mux::Thickness{0.0, 2.0, 0.0, 2.0});
                            }
                        }
                        const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur.obj);
                        if (cc > 0 && cc <= 80) {
                            for (int i = cc - 1; i >= 0; --i) {
                                if (auto ch = muxm::VisualTreeHelper::GetChild(cur.obj, i)) st.push_back({ch, next_footer});
                            }
                        }
                    } catch (...) {}
                }
            }
        }

        // 2. kinetic_lyrics: highlight LyricsView / KaraokeLyricsView / LyricsHostView inside ContentSplitView right pane!
        if (active_fx.kinetic_lyrics) {
            auto apply_lyrics_pass = [&](const mux::DependencyObject& search_root) {
                if (!search_root) return;
                std::vector<mux::DependencyObject> st{search_root};
                int seen = 0;
                bool mounted_wash = false;
                const muxm::SolidColorBrush br_lyric_accent(to_winrt_color(lighten_rgb(pal.accent, 0.22f)));
                const muxm::SolidColorBrush br_lyric_hi(to_winrt_color(pal.is_light ? betteram::core::Rgba8{18, 18, 22, 255}
                                                                                     : betteram::core::Rgba8{255, 255, 255, 255}));

                while (!st.empty() && seen < 2200) {
                    auto cur = st.back(); st.pop_back(); ++seen;
                    const std::string tname = wide_to_utf8(winrt::get_class_name(cur));
                    std::string name;
                    if (auto fe = cur.try_as<mux::FrameworkElement>()) name = wide_to_utf8(fe.Name());
                    if (is_betteram_injected_name(name)) continue;

                    const bool is_lyrics_view =
                        contains_icase(tname, "LyricsView") ||
                        contains_icase(tname, "LyricsHostView") ||
                        contains_icase(tname, "KaraokeLyricsView");

                    if (is_lyrics_view) {
                        // Mount ONE subtle ambient kinetic accent wash BEHIND the lyrics (prepend=true, never stacked!).
                        if (!mounted_wash) {
                            std::vector<mux::DependencyObject> gst{cur};
                            int gseen = 0;
                            while (!gst.empty() && gseen < 40 && !mounted_wash) {
                                auto gc = gst.back(); gst.pop_back(); ++gseen;
                                if (auto grid = gc.try_as<muxc::Grid>()) {
                                    bool already_has_wash = false;
                                    try {
                                        auto kids = grid.Children();
                                        for (std::uint32_t ki = 0u; ki < kids.Size(); ++ki) {
                                            if (auto kfe = kids.GetAt(ki).try_as<mux::FrameworkElement>();
                                                kfe && kfe.Name() == L"BETTERAM_KineticLyricsWash") {
                                                already_has_wash = true;
                                                break;
                                            }
                                        }
                                    } catch (...) {}

                                    if (already_has_wash) {
                                        mounted_wash = true;
                                    } else {
                                        muxc::Border wash;
                                        wash.Name(L"BETTERAM_KineticLyricsWash");
                                        wash.IsHitTestVisible(false);
                                        wash.BorderBrush(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.accent, 96))));
                                        wash.BorderThickness(mux::Thickness{2.0, 0.0, 0.0, 0.0});
                                        muxm::LinearGradientBrush lg;
                                        lg.StartPoint({0.0f, 0.0f});
                                        lg.EndPoint({0.0f, 1.0f});
                                        muxm::GradientStop s0; s0.Offset(0.0); s0.Color(to_winrt_color(with_alpha(pal.accent, 26)));
                                        muxm::GradientStop s1; s1.Offset(0.45); s1.Color(to_winrt_color(with_alpha(lighten_rgb(pal.accent, 0.2f), 10)));
                                        muxm::GradientStop s2; s2.Offset(1.0); s2.Color(to_winrt_color(with_alpha(pal.accent, 20)));
                                        lg.GradientStops().Append(s0);
                                        lg.GradientStops().Append(s1);
                                        lg.GradientStops().Append(s2);
                                        wash.Background(lg);
                                        span_all_grid_cells(grid, wash);
                                        // Prepend at index 0 so the glow sits BEHIND the lyrics text, never fogging over it!
                                        inject_fx_child(grid, wash, true);
                                        lyrics_wash_brush = lg;
                                        mounted_wash = true;
                                    }
                                }
                                const int gcc = muxm::VisualTreeHelper::GetChildrenCount(gc);
                                for (int i = gcc - 1; i >= 0 && i < 16; --i) {
                                    if (auto ch = muxm::VisualTreeHelper::GetChild(gc, i)) gst.push_back(ch);
                                }
                            }
                        }

                        // Enhance lyrics TextBlocks inside this Lyrics view subtree!
                        std::vector<mux::DependencyObject> lst{cur};
                        int lseen = 0;
                        while (!lst.empty() && lseen < 1200) {
                            auto lc = lst.back(); lst.pop_back(); ++lseen;
                            if (auto tb = lc.try_as<muxc::TextBlock>()) {
                                const double fs = tb.FontSize();
                                if (fs >= 13.0) {
                                    const std::size_t saved_idx = save_text_fx_once(tb);
                                    const double base_fs = (saved_idx < fx_saved.texts.size())
                                                               ? fx_saved.texts[saved_idx].original_font_size
                                                               : fs;
                                    try {
                                        const bool active_line = (tb.Opacity() >= 0.85);
                                        tb.Foreground(active_line ? br_lyric_accent : br_lyric_hi);
                                        tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Bold());
                                        if (base_fs < 34.0) {
                                            tb.FontSize(std::min(base_fs * 1.10, 34.0));
                                        }
                                    } catch (...) {}
                                }
                            }
                            const int lcc = muxm::VisualTreeHelper::GetChildrenCount(lc);
                            if (lcc > 0 && lcc <= 80) {
                                for (int i = lcc - 1; i >= 0; --i) {
                                    if (auto ch = muxm::VisualTreeHelper::GetChild(lc, i)) lst.push_back(ch);
                                }
                            }
                        }
                        continue;
                    }

                    const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                    if (cc > 0 && cc <= 64) {
                        for (int i = cc - 1; i >= 0; --i) {
                            if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                        }
                    }
                }
            };

            if (auto split = find_named_element(root_el, L"ContentSplitView", 1500)) {
                apply_lyrics_pass(split);
            }
            if (mini_window) {
                try {
                    if (auto mr = mini_window.Content().try_as<mux::DependencyObject>()) {
                        apply_lyrics_pass(mr);
                    }
                } catch (...) {}
            }
        }

        // 12 & 13. sharp_corners / ultra_round_corners on ContentFrame rounded cards
        if (active_fx.sharp_corners || active_fx.ultra_round_corners) {
            const double card_r = active_fx.sharp_corners ? 2.0 : 18.0;
            const mux::CornerRadius cr{card_r, card_r, card_r, card_r};
            if (content_frame) {
                try {
                    if (auto page = content_frame.Content().try_as<mux::DependencyObject>()) {
                        std::vector<mux::DependencyObject> st{page};
                        int seen = 0;
                        while (!st.empty() && seen < 1800) {
                            auto cur = st.back(); st.pop_back(); ++seen;
                            std::string name;
                            if (auto fe = cur.try_as<mux::FrameworkElement>()) name = wide_to_utf8(fe.Name());
                            if (is_betteram_injected_name(name)) continue;

                            if (auto b = cur.try_as<muxc::Border>()) {
                                const auto old_r = b.CornerRadius();
                                if (old_r.TopLeft >= 4.0 && b.ActualWidth() >= 40.0 && b.ActualHeight() >= 24.0) {
                                    save_border_fx_once(b);
                                    try { b.CornerRadius(cr); } catch (...) {}
                                }
                            }
                            const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                            if (cc > 0 && cc <= 64) {
                                for (int i = cc - 1; i >= 0; --i) {
                                    if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                                }
                            }
                        }
                    }
                } catch (...) {}
            }
        }

        // 14. high_contrast_text on live ContentFrame + shell TextBlocks
        if (active_fx.high_contrast_text) {
            const auto hc_primary = pal.is_light ? betteram::core::Rgba8{0, 0, 0, 255}
                                                 : betteram::core::Rgba8{255, 255, 255, 255};
            const auto hc_secondary = pal.is_light ? betteram::core::Rgba8{36, 36, 42, 255}
                                                   : betteram::core::Rgba8{230, 232, 238, 255};
            const muxm::SolidColorBrush br_hc_p(to_winrt_color(hc_primary));
            const muxm::SolidColorBrush br_hc_s(to_winrt_color(hc_secondary));

            auto boost_text_subtree = [&](const mux::DependencyObject& sub_root, int limit) {
                if (!sub_root) return;
                std::vector<mux::DependencyObject> st{sub_root};
                int seen = 0;
                while (!st.empty() && seen < limit) {
                    auto cur = st.back(); st.pop_back(); ++seen;
                    std::string name;
                    if (auto fe = cur.try_as<mux::FrameworkElement>()) name = wide_to_utf8(fe.Name());
                    if (is_betteram_injected_name(name)) continue;

                    if (auto tb = cur.try_as<muxc::TextBlock>()) {
                        save_text_fx_once(tb);
                        try {
                            const bool is_sub = contains_icase(name, "Artist") ||
                                                contains_icase(name, "Subtitle") ||
                                                contains_icase(name, "Album") ||
                                                tb.FontSize() <= 12.5;
                            tb.Foreground(is_sub ? br_hc_s : br_hc_p);
                            if (tb.FontSize() >= 15.0 || contains_icase(name, "Title") || contains_icase(name, "Header")) {
                                tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                            }
                        } catch (...) {}
                    }
                    const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                    if (cc > 0 && cc <= 64) {
                        for (int i = cc - 1; i >= 0; --i) {
                            if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                        }
                    }
                }
            };

            boost_text_subtree(root_el, 2200);
            if (content_frame) {
                try {
                    if (auto page = content_frame.Content().try_as<mux::DependencyObject>()) {
                        boost_text_subtree(page, 2600);
                    }
                } catch (...) {}
            }
        }

        // 16. lyrics_centered_focus: Centered lyrics + active-line glow + soft dimmed inactive lines
        if (active_fx.lyrics_centered_focus) {
            apply_centered_focused_lyrics_on_ui_thread(root_el, pal);
        }

        // 17. animated_covers: Discover hero album/playlist covers + Now Playing artwork for breathing motion
        if (active_fx.animated_covers) {
            apply_animated_covers_on_ui_thread(root_el);
        }

        // 18. spinning_artwork: Circular vinyl clip + continuous 33 RPM spin on Now Playing & MiniPlayer cover
        if (active_fx.spinning_artwork) {
            apply_spinning_artwork_on_ui_thread(root_el, pal);
        }
    }

    void apply_centered_focused_lyrics_on_ui_thread(const mux::DependencyObject& root_el, const EffectivePalette& /*pal*/) {
        if (!root_el) return;

        auto focus_lyrics_subtree = [&](const mux::DependencyObject& search_root) {
            if (!search_root) return;
            std::vector<mux::DependencyObject> st{search_root};
            int seen = 0;
            while (!st.empty() && seen < 2200) {
                auto cur = st.back();
                st.pop_back();
                ++seen;

                const std::string tname = wide_to_utf8(winrt::get_class_name(cur));
                std::string name;
                if (auto fe = cur.try_as<mux::FrameworkElement>()) {
                    name = wide_to_utf8(fe.Name());
                }
                if (is_betteram_injected_name(name)) continue;

                const bool is_lyrics_view =
                    contains_icase(tname, "LyricsView") ||
                    contains_icase(tname, "LyricsHostView") ||
                    contains_icase(tname, "KaraokeLyricsView");

                if (is_lyrics_view) {
                    // IMPORTANT: Only center lyric TextBlocks and stretch their parent container.
                    // Never locally overwrite Opacity or Foreground on Apple Music's live lyric
                    // TextBlocks — WinUI local values override Apple Music's active-line VisualState
                    // animations and freeze both Apple Music's highlight and live lyric scraping!
                    struct LNode {
                        mux::DependencyObject obj;
                        bool inside_chrome;
                    };
                    std::vector<LNode> lst{{cur, false}};
                    int lseen = 0;
                    while (!lst.empty() && lseen < 1400) {
                        const auto lcur = lst.back();
                        lst.pop_back();
                        ++lseen;

                        std::string lname;
                        if (auto lfe = lcur.obj.template try_as<mux::FrameworkElement>()) {
                            lname = wide_to_utf8(lfe.Name());
                        }
                        const std::string ltname = wide_to_utf8(winrt::get_class_name(lcur.obj));
                        const bool next_chrome =
                            lcur.inside_chrome ||
                            is_betteram_injected_name(lname) ||
                            lname == "UnloadedTextBlock" ||
                            lname == "LoadingTextBlock" ||
                            lname == "NotAvailableTextBlock" ||
                            lname == "LyricsMenuButton" ||
                            contains_icase(ltname, "Button") ||
                            contains_icase(ltname, "FontIcon") ||
                            contains_icase(ltname, "SymbolIcon");
                        if (next_chrome) continue;

                        if (auto ltb = lcur.obj.template try_as<muxc::TextBlock>()) {
                            const double fs = ltb.FontSize();
                            if (fs >= 13.0) {
                                static_cast<void>(save_text_fx_once(ltb));
                                try {
                                    ltb.TextAlignment(mux::TextAlignment::Center);
                                    ltb.HorizontalAlignment(mux::HorizontalAlignment::Center);
                                    // Ensure immediate container allows horizontal centering across full pane width
                                    if (auto par = muxm::VisualTreeHelper::GetParent(ltb).template try_as<mux::FrameworkElement>()) {
                                        if (par.HorizontalAlignment() == mux::HorizontalAlignment::Left) {
                                            save_layout_fx_once(par);
                                            par.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                                        }
                                    }
                                } catch (...) {}
                            }
                            continue;
                        }

                        const int lcc = muxm::VisualTreeHelper::GetChildrenCount(lcur.obj);
                        if (lcc > 0 && lcc <= 80) {
                            for (int li = lcc - 1; li >= 0; --li) {
                                if (auto lch = muxm::VisualTreeHelper::GetChild(lcur.obj, li)) {
                                    lst.push_back({lch, next_chrome});
                                }
                            }
                        }
                    }
                    continue;
                }

                const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                if (cc > 0 && cc <= 64) {
                    for (int i = cc - 1; i >= 0; --i) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                    }
                }
            }
        };

        if (auto split = find_named_element(root_el, L"ContentSplitView", 1500)) {
            focus_lyrics_subtree(split);
        }
        if (mini_window) {
            try {
                auto mini_dq = mini_window.DispatcherQueue();
                if (!mini_dq || mini_dq.HasThreadAccess()) {
                    if (auto mr = mini_window.Content().try_as<mux::DependencyObject>()) {
                        focus_lyrics_subtree(mr);
                    }
                }
            } catch (...) {}
        }
    }

    void apply_animated_covers_on_ui_thread(const mux::DependencyObject& root_el) {
        if (!root_el) return;

        // Prune targets whose FrameworkElement left the visual tree (e.g. after navigating pages)
        if (!animated_cover_targets.empty()) {
            std::vector<AnimatedCoverTarget> kept;
            kept.reserve(animated_cover_targets.size());
            animated_cover_abis.clear();
            for (auto& t : animated_cover_targets) {
                if (auto fe = t.fe.get()) {
                    animated_cover_abis.insert(winrt::get_abi(fe));
                    kept.push_back(std::move(t));
                }
            }
            animated_cover_targets = std::move(kept);
        }

        auto register_cover = [this](const mux::FrameworkElement& fe, bool is_hero, double phase_off) {
            if (!fe) return;
            void* const abi = winrt::get_abi(fe);
            if (!animated_cover_abis.insert(abi).second) return;
            if (ensure_composite_transform(fe, false)) {
                animated_cover_targets.push_back({winrt::make_weak(fe), is_hero, phase_off});
            }
        };

        // 1. Real Now Playing album cover inside Grid#LCD (#ActualArtwork, NOT the hover overlay!)
        if (auto lcd_g = find_lcd_inner_grid(root_el, 2200)) {
            if (auto art = find_named_element(lcd_g, L"ActualArtwork", 120)) {
                register_cover(art, false, 0.0);
            } else if (auto static_art = find_named_element(lcd_g, L"StaticArtwork", 120)) {
                register_cover(static_art, false, 0.0);
            }
        }

        // 2. Hero album / playlist covers inside ContentFrame (bounded to 10 visible covers for silky 60fps)
        if (content_frame) {
            try {
                if (auto page = content_frame.Content().try_as<mux::DependencyObject>()) {
                    std::vector<mux::DependencyObject> st{page};
                    int seen = 0;
                    int hero_count = 0;
                    while (!st.empty() && seen < 2200 && hero_count < 10) {
                        auto cur = st.back();
                        st.pop_back();
                        ++seen;

                        if (auto fe = cur.try_as<mux::FrameworkElement>()) {
                            const std::string name = wide_to_utf8(fe.Name());
                            const std::string tname = wide_to_utf8(winrt::get_class_name(cur));
                            if (is_betteram_injected_name(name) || name == "Apple" || name == "AppleLogoImage") {
                                continue;
                            }
                            const bool looks_like_art =
                                contains_icase(tname, "ArtworkImage") ||
                                name == "ActualArtwork" ||
                                name == "StaticArtwork" ||
                                contains_icase(name, "Artwork") ||
                                contains_icase(name, "HeroArt") ||
                                contains_icase(name, "AlbumArt") ||
                                (contains_icase(tname, "Image") && !contains_icase(tname, "Icon"));
                            if (looks_like_art) {
                                const double aw = fe.ActualWidth();
                                const double ah = fe.ActualHeight();
                                if (aw >= 110.0 && ah >= 110.0 && aw <= 720.0 && ah <= 720.0) {
                                    const double ratio = aw / ah;
                                    if (ratio >= 0.70 && ratio <= 1.35) {
                                        register_cover(fe, true, static_cast<double>(hero_count) * 0.85);
                                        ++hero_count;
                                        continue;
                                    }
                                }
                            }
                        }
                        const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                        if (cc > 0 && cc <= 64) {
                            for (int i = cc - 1; i >= 0; --i) {
                                if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                            }
                        }
                    }
                }
            } catch (...) {}
        }
    }

    void apply_spinning_artwork_on_ui_thread(const mux::DependencyObject& root_el, const EffectivePalette& pal) {
        if (!root_el) return;
        (void)pal;
        const mux::CornerRadius circle_r{999.0, 999.0, 999.0, 999.0};

        // 1. MainWindow REAL Now Playing album cover inside Grid#LCD (#ActualArtwork!)
        if (auto lcd_g = find_lcd_inner_grid(root_el, 2200)) {
            mux::FrameworkElement thumb = find_named_element(lcd_g, L"ActualArtwork", 120);
            if (!thumb) thumb = find_named_element(lcd_g, L"ThumbnailHoverGrid", 80);
            if (thumb) {
                try {
                    // Apply circular corner radius on #ActualArtwork & inner Borders/Grids (borderless vinyl disc).
                    if (auto g = thumb.try_as<muxc::Grid>()) {
                        save_grid_fx_once(g);
                        g.CornerRadius(circle_r);
                        g.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    } else if (auto c = thumb.try_as<muxc::Control>()) {
                        save_control_fx_once(c);
                        c.CornerRadius(circle_r);
                    }
                    std::vector<mux::DependencyObject> tst{thumb};
                    int tseen = 0;
                    while (!tst.empty() && tseen < 40) {
                        auto tcur = tst.back();
                        tst.pop_back();
                        ++tseen;
                        if (auto tb = tcur.try_as<muxc::Border>()) {
                            save_border_fx_once(tb);
                            tb.CornerRadius(circle_r);
                        } else if (auto tg = tcur.try_as<muxc::Grid>(); tg && tcur != thumb) {
                            save_grid_fx_once(tg);
                            tg.CornerRadius(circle_r);
                        }
                        const int tcc = muxm::VisualTreeHelper::GetChildrenCount(tcur);
                        for (int ti = tcc - 1; ti >= 0 && ti < 16; --ti) {
                            if (auto tch = muxm::VisualTreeHelper::GetChild(tcur, ti)) tst.push_back(tch);
                        }
                    }
                    void* const abi = winrt::get_abi(thumb);
                    if (vinyl_main_abis.insert(abi).second) {
                        if (auto ct = ensure_composite_transform(thumb, false)) {
                            ct.Rotation(vinyl_angle_deg);
                            vinyl_main_targets.push_back(winrt::make_weak(thumb));
                        }
                    }
                } catch (...) {}
            }
        }

        // 2. MiniPlayer cover artwork (if MiniPlayer is open)
        mux::Window target_mini = mini_window ? mini_window : discover_miniplayer_window();
        if (target_mini) {
            const double cur_angle = vinyl_angle_deg;
            run_on_mini_dispatcher(target_mini, [this, target_mini, cur_angle, circle_r]() {
                if (!target_mini) return;
                auto mr = target_mini.Content().try_as<mux::DependencyObject>();
                if (!mr) return;
                for (const wchar_t* target_name : {L"ActualArtwork", L"AspectRatioGrid"}) {
                    if (auto fe = find_named_element(mr, target_name, 260)) {
                        try {
                            if (auto b = fe.try_as<muxc::Border>()) {
                                save_mini_border_fx_once(b);
                                b.CornerRadius(circle_r);
                            } else if (auto g = fe.try_as<muxc::Grid>()) {
                                save_mini_grid_fx_once(g);
                                g.CornerRadius(circle_r);
                                g.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            } else if (auto c = fe.try_as<muxc::Control>()) {
                                save_mini_control_fx_once(c);
                                c.CornerRadius(circle_r);
                            }
                            if (std::wstring_view(target_name) == L"ActualArtwork") {
                                void* const abi = winrt::get_abi(fe);
                                if (vinyl_mini_abis.insert(abi).second) {
                                    if (auto ct = ensure_composite_transform(fe, true)) {
                                        ct.Rotation(cur_angle);
                                        vinyl_mini_targets.push_back(winrt::make_weak(fe));
                                    }
                                }
                            }
                        } catch (...) {}
                    }
                }
            });
        }
    }

    void apply_visual_effects_on_ui_thread() {
        if (!main_window) return;
        auto root_el = main_window.Content().try_as<mux::FrameworkElement>();
        if (!root_el) return;

        // Ensure periodic sync & 1 Hz playback poll timers are active even if no theme has been applied yet!
        ensure_sync_timer_started();
        ensure_playback_poll_timer_started();

        // Pull latest requested flags
        const bool prev_song_info = active_fx.song_info_panel;
        {
            std::scoped_lock lk(fx_mu);
            active_fx = pending_fx;
            has_applied_fx = true;
        }
        if (!prev_song_info && active_fx.song_info_panel) {
            song_info_dismissed = false;
        }

        // Cleanly unwind any previous FX layer first so toggling ANY flag OFF restores 100% original state!
        restore_fx_only_on_ui_thread();

        // 7. miniplayer_theme: synchronize or cleanly restore MiniPlayer immediately!
        sync_miniplayer_on_ui_thread(false);

        const EffectivePalette pal = resolve_effective_palette();
        const ThemeVisualProfile prof = current_snapshot
                                            ? visual_profile_for_theme(current_snapshot->theme_id)
                                            : ThemeVisualProfile{};

        // Locate key shell anchors once
        auto transport_bar_fe = find_named_element(root_el, L"TransportBar", 2000);
        auto transport_bar_grid = transport_bar_fe ? transport_bar_fe.try_as<muxc::Grid>() : muxc::Grid{nullptr};
        auto lcd_ctrl_fe = find_named_element(root_el, L"LCD", 2000);
        auto lcd_ctrl = lcd_ctrl_fe ? lcd_ctrl_fe.try_as<muxc::Control>() : muxc::Control{nullptr};
        muxc::Grid lcd_grid = find_lcd_inner_grid(lcd_ctrl_fe ? lcd_ctrl_fe.as<mux::DependencyObject>() : root_el.as<mux::DependencyObject>(), 2200);
        auto toggle_stack_fe = find_named_element(root_el, L"NowPlayingToggleButtons", 2000);
        auto toggle_stack = toggle_stack_fe ? toggle_stack_fe.try_as<muxc::StackPanel>() : muxc::StackPanel{nullptr};
        auto content_split_fe = find_named_element(root_el, L"ContentSplitView", 2000);
        muxc::Grid main_host_grid{nullptr};
        if (transport_bar_fe) {
            try {
                main_host_grid = muxm::VisualTreeHelper::GetParent(transport_bar_fe).try_as<muxc::Grid>();
            } catch (...) {}
        }
        if (!main_host_grid) {
            if (auto cg = find_named_element(root_el, L"ContentGrid", 1200)) {
                main_host_grid = cg.try_as<muxc::Grid>();
            }
        }

        // Compute effective LCD corner radius considering sharp_corners / ultra_round_corners / floating_pill_bar
        const bool corner_override = active_fx.sharp_corners || active_fx.ultra_round_corners;
        double effective_lcd_radius = prof.lcd_corner_radius;
        if (active_fx.sharp_corners) {
            effective_lcd_radius = 2.0;
        } else if (active_fx.ultra_round_corners) {
            effective_lcd_radius = 18.0;
        } else if (active_fx.floating_pill_bar) {
            effective_lcd_radius = 16.0;
        }

        // ---------------------------------------------------------------------
        // 1. album_glow: vinyl-warmth / album glow tinted ambient gradient
        // ---------------------------------------------------------------------
        if (active_fx.album_glow && main_host_grid) {
            try {
                muxc::Border glow;
                glow.Name(L"BETTERAM_AlbumGlowOverlay");
                glow.IsHitTestVisible(false);
                glow.VerticalAlignment(mux::VerticalAlignment::Top);
                glow.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                glow.Height(230.0);

                const auto warm_amber = blend_rgb(pal.accent, betteram::core::Rgba8{255, 166, 78, 255}, 0.35f);
                const auto mid_tone = blend_rgb(pal.accent, pal.surface, 0.50f);
                muxm::LinearGradientBrush lg;
                lg.StartPoint({0.25f, 0.0f});
                lg.EndPoint({0.55f, 1.0f});
                muxm::GradientStop s0; s0.Offset(0.0); s0.Color(to_winrt_color(with_alpha(warm_amber, pal.is_light ? 54 : 74)));
                muxm::GradientStop s1; s1.Offset(0.42); s1.Color(to_winrt_color(with_alpha(mid_tone, pal.is_light ? 24 : 34)));
                muxm::GradientStop s2; s2.Offset(1.0); s2.Color(wui::Color{0, warm_amber.r, warm_amber.g, warm_amber.b});
                lg.GradientStops().Append(s0);
                lg.GradientStops().Append(s1);
                lg.GradientStops().Append(s2);
                glow.Background(lg);
                span_all_grid_cells(main_host_grid, glow);
                inject_fx_child(main_host_grid, glow, false);
                album_glow_border = glow;
            } catch (...) {}
        }

        // ---------------------------------------------------------------------
        // 4. paper_grain: soft warm low-glare archival paper tint on canvas
        // ---------------------------------------------------------------------
        if (active_fx.paper_grain) {
            muxc::Grid paper_host = main_host_grid;
            if (!paper_host) {
                if (auto pr = find_named_element(root_el, L"PageRoot", 300)) {
                    paper_host = pr.try_as<muxc::Grid>();
                }
            }
            if (paper_host) {
                try {
                    muxc::Border paper;
                    paper.Name(L"BETTERAM_PaperGrainOverlay");
                    paper.IsHitTestVisible(false);
                    paper.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                    paper.VerticalAlignment(mux::VerticalAlignment::Stretch);

                    const wui::Color c_top = pal.is_light ? wui::Color{36, 232, 214, 178} : wui::Color{24, 244, 232, 206};
                    const wui::Color c_mid = pal.is_light ? wui::Color{24, 242, 228, 198} : wui::Color{16, 236, 222, 194};
                    const wui::Color c_bot = pal.is_light ? wui::Color{40, 224, 204, 166} : wui::Color{28, 226, 210, 182};

                    muxm::LinearGradientBrush lg;
                    lg.StartPoint({0.0f, 0.0f});
                    lg.EndPoint({1.0f, 1.0f});
                    muxm::GradientStop s0; s0.Offset(0.0); s0.Color(c_top);
                    muxm::GradientStop s1; s1.Offset(0.5); s1.Color(c_mid);
                    muxm::GradientStop s2; s2.Offset(1.0); s2.Color(c_bot);
                    lg.GradientStops().Append(s0);
                    lg.GradientStops().Append(s1);
                    lg.GradientStops().Append(s2);
                    paper.Background(lg);
                    paper.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    span_all_grid_cells(paper_host, paper);
                    inject_fx_child(paper_host, paper, false);
                } catch (...) {}
            }
        }

        // ---------------------------------------------------------------------
        // 8. floating_pill_bar: floating rounded elevated TransportBar & LCD pill (when docked at Top)
        // ---------------------------------------------------------------------
        if (active_fx.floating_pill_bar && active_fx.playbar_position == 0u) {
            const double bar_r = active_fx.sharp_corners ? 2.0 : (active_fx.ultra_round_corners ? 18.0 : 14.0);
            if (transport_bar_grid) {
                save_grid_fx_once(transport_bar_grid);
                try {
                    transport_bar_grid.Margin(mux::Thickness{12.0, 6.0, 12.0, 6.0});
                    transport_bar_grid.Padding(mux::Thickness{10.0, 2.0, 10.0, 2.0});
                    transport_bar_grid.CornerRadius(mux::CornerRadius{bar_r, bar_r, bar_r, bar_r});
                    transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    transport_bar_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.elevated)));
                } catch (...) {}
            }
            if (lcd_ctrl) {
                save_control_fx_once(lcd_ctrl);
                try {
                    lcd_ctrl.CornerRadius(mux::CornerRadius{effective_lcd_radius, effective_lcd_radius, effective_lcd_radius, effective_lcd_radius});
                    lcd_ctrl.Margin(mux::Thickness{4.0, 3.0, 4.0, 3.0});
                } catch (...) {}
            }
            if (lcd_grid) {
                save_grid_fx_once(lcd_grid);
                try {
                    lcd_grid.CornerRadius(mux::CornerRadius{effective_lcd_radius, effective_lcd_radius, effective_lcd_radius, effective_lcd_radius});
                } catch (...) {}
            }
        }

        // ---------------------------------------------------------------------
        // 16. Moveable Playback Bar (playbar_position: 1=Bottom Dock, 2=Floating Pill)
        // ---------------------------------------------------------------------
        if ((active_fx.playbar_position == 1u || active_fx.playbar_position == 2u) &&
            transport_bar_grid && main_host_grid) {
            try {
                save_grid_fx_once(transport_bar_grid);
                auto& pb = fx_saved.playbar;
                pb = {};
                pb.active = true;
                pb.host_grid = winrt::make_weak(main_host_grid);
                pb.transport_bar = winrt::make_weak(transport_bar_grid);
                pb.original_bar_row = muxc::Grid::GetRow(transport_bar_grid);
                pb.original_bar_row_span = muxc::Grid::GetRowSpan(transport_bar_grid);
                pb.original_bar_v_align = transport_bar_grid.VerticalAlignment();
                pb.original_bar_h_align = transport_bar_grid.HorizontalAlignment();
                pb.original_bar_width = transport_bar_grid.Width();
                pb.original_bar_min_width = transport_bar_grid.MinWidth();
                pb.original_bar_max_width = transport_bar_grid.MaxWidth();
                pb.original_bar_z_index = muxc::Canvas::GetZIndex(transport_bar_grid);

                // Measure current TransportBar height so content bottom padding prevents any clipping
                double bar_h = transport_bar_grid.ActualHeight();
                if (!std::isfinite(bar_h) || bar_h < 42.0 || bar_h > 120.0) {
                    bar_h = 58.0;
                }

                // Hide top-only BackDrop sibling & locate BETTERAM_ExchangeOverlay for full-bleed alignment
                mux::FrameworkElement exchange_fe{nullptr};
                const int host_children = muxm::VisualTreeHelper::GetChildrenCount(main_host_grid);
                for (int hi = 0; hi < host_children && hi < 32; ++hi) {
                    if (auto hch = muxm::VisualTreeHelper::GetChild(main_host_grid, hi)) {
                        const std::string hcls = wide_to_utf8(winrt::get_class_name(hch));
                        if (auto hfe = hch.try_as<mux::FrameworkElement>()) {
                            const std::wstring hname = std::wstring(hfe.Name());
                            if (hname == L"BETTERAM_ExchangeOverlay") {
                                exchange_fe = hfe;
                            } else if (contains_icase(hcls, "BackDrop")) {
                                pb.backdrop_fe = winrt::make_weak(hfe);
                                pb.original_backdrop_vis = hfe.Visibility();
                                hfe.Visibility(mux::Visibility::Collapsed);
                            }
                        }
                    }
                }
                if (!exchange_fe) {
                    exchange_fe = find_named_element(root_el, L"BETTERAM_ExchangeOverlay", 2000);
                }
                if (auto occ_fe = find_named_element(transport_bar_grid, L"CaptionButtonsOcclusionBorder", 2000)) {
                    pb.occlusion_fe = winrt::make_weak(occ_fe);
                    pb.original_occlusion_vis = occ_fe.Visibility();
                    pb.original_occlusion_width = occ_fe.Width();
                    pb.original_occlusion_min_width = occ_fe.MinWidth();
                    occ_fe.Visibility(mux::Visibility::Collapsed);
                    occ_fe.Width(0.0);
                    occ_fe.MinWidth(0.0);

                    // Also collapse the dedicated 138px occlusion column in its parent Grid so bottom/pill bar is symmetrical!
                    if (auto occ_parent = muxm::VisualTreeHelper::GetParent(occ_fe).try_as<muxc::Grid>()) {
                        auto ocols = occ_parent.ColumnDefinitions();
                        const int ocol_i = muxc::Grid::GetColumn(occ_fe);
                        if (ocols && ocol_i >= 0 && static_cast<std::uint32_t>(ocol_i) < ocols.Size()) {
                            bool col_shared = false;
                            const int n_ch = muxm::VisualTreeHelper::GetChildrenCount(occ_parent);
                            for (int ci = 0; ci < n_ch && ci < 32; ++ci) {
                                if (auto ch = muxm::VisualTreeHelper::GetChild(occ_parent, ci)) {
                                    if (ch == occ_fe) continue;
                                    if (auto cfe = ch.try_as<mux::FrameworkElement>()) {
                                        if (cfe.Visibility() == mux::Visibility::Visible &&
                                            muxc::Grid::GetColumn(cfe) == ocol_i) {
                                            col_shared = true;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (!col_shared) {
                                auto cdef = ocols.GetAt(static_cast<std::uint32_t>(ocol_i));
                                pb.occlusion_col_grid = winrt::make_weak(occ_parent);
                                pb.occlusion_col_index = static_cast<std::uint32_t>(ocol_i);
                                pb.original_occlusion_col_width = cdef.Width();
                                pb.original_occlusion_col_min_width = cdef.MinWidth();
                                pb.modified_occlusion_col = true;
                                cdef.MinWidth(0.0);
                                cdef.Width(mux::GridLength{0.0, mux::GridUnitType::Pixel});
                            }
                        }
                    }
                }

                const auto row_defs = main_host_grid.RowDefinitions();
                const std::uint32_t row_count = row_defs ? row_defs.Size() : 0u;
                const bool is_floating_pill = (active_fx.playbar_position == 2u);

                if (content_split_fe) {
                    pb.content_split = winrt::make_weak(content_split_fe);
                    pb.original_split_margin = content_split_fe.Margin();
                    pb.original_split_row = muxc::Grid::GetRow(content_split_fe);
                    pb.original_split_row_span = muxc::Grid::GetRowSpan(content_split_fe);

                    auto new_split_margin = pb.original_split_margin;
                    // In Floating Pill mode, let ContentSplitView extend ALL the way to the bottom edge
                    // (0 extra bottom margin) so songs & artwork flow transparently behind and around the pill!
                    // In Bottom Dock mode, reserve just the bar height so the last row isn't hidden.
                    // Never inject a dead 32px top margin strip (eliminates the empty dark top bar).
                    if (!is_floating_pill) {
                        new_split_margin.Bottom = std::max(new_split_margin.Bottom, bar_h);
                    }
                    content_split_fe.Margin(new_split_margin);

                    if (row_count >= 2u) {
                        muxc::Grid::SetRow(content_split_fe, 0);
                        muxc::Grid::SetRowSpan(content_split_fe, static_cast<std::int32_t>(row_count));
                    }
                }

                if (exchange_fe) {
                    pb.exchange_overlay = winrt::make_weak(exchange_fe);
                    pb.original_exchange_margin = exchange_fe.Margin();
                    pb.original_exchange_row = muxc::Grid::GetRow(exchange_fe);
                    pb.original_exchange_row_span = muxc::Grid::GetRowSpan(exchange_fe);
                    pb.original_exchange_z_index = muxc::Canvas::GetZIndex(exchange_fe);

                    // Keep BetterAM Exchange full-bleed (0 top/bottom margin, spanning all rows of its host Grid)
                    // so the underlying Apple Music playlist NEVER peeks out behind the Floating Pill or Bottom Dock,
                    // while keeping ZIndex 50 (below TransportBar at ZIndex 60) so the translucent Floating Pill
                    // floats cleanly OVER BetterAM Exchange just as it does over Apple Music pages!
                    exchange_fe.Margin(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    if (auto ex_parent = muxm::VisualTreeHelper::GetParent(exchange_fe).try_as<muxc::Grid>()) {
                        const auto ex_rows = ex_parent.RowDefinitions().Size();
                        if (ex_rows >= 2u) {
                            muxc::Grid::SetRow(exchange_fe, 0);
                            muxc::Grid::SetRowSpan(exchange_fe, static_cast<std::int32_t>(ex_rows));
                        }
                    }
                    muxc::Canvas::SetZIndex(exchange_fe, 50);
                }

                if (row_count >= 2u) {
                    // Collapse unused top TransportBar row cleanly when docked at bottom / Floating Pill
                    pb.modified_row0 = true;
                    pb.original_row0_height = row_defs.GetAt(0).Height();
                    row_defs.GetAt(0).Height(mux::GridLength{0.0, mux::GridUnitType::Pixel});

                    const auto bottom_row = static_cast<std::int32_t>(row_count - 1u);
                    muxc::Grid::SetRow(transport_bar_grid, bottom_row);
                    muxc::Grid::SetRowSpan(transport_bar_grid, 1);
                }

                transport_bar_grid.VerticalAlignment(mux::VerticalAlignment::Bottom);
                // ZIndex 60: floats cleanly ABOVE ContentSplitView (0), Side HUD (15), Studio Info (30),
                // and BetterAM Exchange (50), while staying cleanly BELOW Hover Time Preview (80),
                // Cinema Visualizer (150), Sing Popover (165), and Toast Banner (180).
                muxc::Canvas::SetZIndex(transport_bar_grid, 60);

                if (is_floating_pill) {
                    // Mode 2: Rock-steady, borderless translucent Floating Pill floating cleanly over songs.
                    // Lock outer pill Width == MinWidth == MaxWidth (860px, clamped cleanly on narrow windows),
                    // set TransportBar columns to Auto | 1* | Auto (eliminating the wasted left/right gaps),
                    // and stretch #LCD + its wrapper across the 1* center column so skipping between short and
                    // long song titles causes 0px width jitter while Apple Music's TickerTapeControl scrolls long text.
                    const auto compute_pill_width = [](double host_w) -> double {
                        constexpr double kTargetPillWidth = 860.0;
                        constexpr double kMinPillWidth = 560.0;
                        if (std::isfinite(host_w) && host_w > 200.0) {
                            return std::min(kTargetPillWidth, std::max(kMinPillWidth, host_w - 48.0));
                        }
                        return kTargetPillWidth;
                    };
                    const double pill_w = compute_pill_width(main_host_grid.ActualWidth());
                    const ThemeVisualProfile pill_prof = current_snapshot
                        ? visual_profile_for_theme(current_snapshot->theme_id)
                        : ThemeVisualProfile{};
                    const bool is_lg_pill = (current_snapshot && current_snapshot->theme_id == "liquid-glass") ||
                                            (active_fx.layout_style == 5u);
                    const auto pill_mat = is_lg_pill
                        ? betteram::core::ThemeMaterial::LiquidGlass
                        : (current_snapshot ? pill_prof.material : betteram::core::ThemeMaterial::EditorMatte);
                    transport_bar_grid.HorizontalAlignment(mux::HorizontalAlignment::Center);
                    transport_bar_grid.Width(pill_w);
                    transport_bar_grid.MinWidth(pill_w);
                    transport_bar_grid.MaxWidth(pill_w);
                    transport_bar_grid.Margin(mux::Thickness{16.0, 0.0, 16.0, 14.0});
                    transport_bar_grid.Padding(mux::Thickness{16.0, 4.0, 16.0, 4.0});

                    using TM = betteram::core::ThemeMaterial;
                    if (pill_mat == TM::LiquidGlass) {
                        // Authentic Apple Liquid Glass floating capsule: borderless GPU Acrylic + convex top sheen.
                        transport_bar_grid.CornerRadius(mux::CornerRadius{26.0, 26.0, 26.0, 26.0});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(make_liquid_glass_acrylic(
                            pal.is_light,
                            pal.is_light ? 0.20 : 0.14,
                            pal.is_light ? 0.34 : 0.22,
                            pal.is_light ? 175u : 132u));

                        muxc::Border lens_sheen;
                        lens_sheen.Name(L"BETTERAM_LiquidGlassPillSheen");
                        lens_sheen.IsHitTestVisible(false);
                        lens_sheen.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                        lens_sheen.VerticalAlignment(mux::VerticalAlignment::Stretch);
                        lens_sheen.Margin(mux::Thickness{-16.0, -4.0, -16.0, -4.0});
                        lens_sheen.CornerRadius(mux::CornerRadius{26.0, 26.0, 26.0, 26.0});
                        lens_sheen.Background(make_liquid_glass_sheen_brush(pal.is_light, 0.80));
                        span_all_grid_cells(transport_bar_grid, lens_sheen);
                        inject_fx_child(transport_bar_grid, lens_sheen, true);
                    } else if (pill_mat == TM::StealthMatte || pill_mat == TM::HardwareRack) {
                        // Machined tight-radius hardware deck: pure tonal surface separation, zero outline stroke.
                        const double pr = pill_prof.pill_radius;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(pill_mat == TM::StealthMatte
                            ? make_stealth_carbon_brush(pal, true)
                            : make_hardware_faceplate_brush(pal, true));
                    } else if (pill_mat == TM::PureOled) {
                        // True pitch-black OLED bar: borderless sculpted silhouette, zero grey fog or accent wireframe.
                        const double pr = pill_prof.pill_radius;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.is_light ? pal.surface : pal.elevated)));
                    } else if (pill_mat == TM::EditorialPaper) {
                        // Flat matte archival paper bar: sharp architectural corners, pure tonal lift, zero outline.
                        const double pr = pill_prof.pill_radius;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.elevated)));
                    } else if (pill_mat == TM::CyberHud) {
                        // Razor-sharp angular HUD bar: pure geometric silhouette without cheesy glowing outlines.
                        const double pr = pill_prof.pill_radius;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.elevated)));
                    } else if (pill_mat == TM::CinemaVelvet) {
                        // Borderless deep theater velvet capsule.
                        const double pr = pill_prof.pill_radius;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(make_hardware_faceplate_brush(pal, true));
                    } else if (pill_mat == TM::Atmospheric && pill_prof.ambient_frost) {
                        // Borderless tinted frosted glass capsule.
                        const double pr = pill_prof.pill_radius;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        muxm::AcrylicBrush frost_glass;
                        frost_glass.TintColor(to_winrt_color(pal.surface));
                        frost_glass.TintOpacity(pal.is_light ? 0.68 : 0.62);
                        frost_glass.TintLuminosityOpacity(pal.is_light ? 0.76 : 0.70);
                        frost_glass.FallbackColor(to_winrt_color(with_alpha(pal.surface, 232)));
                        transport_bar_grid.Background(frost_glass);
                    } else if (pill_mat == TM::Atmospheric) {
                        // Borderless satin atmospheric capsule.
                        const double pr = pill_prof.pill_radius;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(make_hardware_faceplate_brush(pal, true));
                    } else if (pill_mat == TM::Mica) {
                        // Borderless Windows 11 Sun Valley elevated capsule.
                        const double pr = pill_prof.pill_radius;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.elevated, pal.is_light ? 238 : 230))));
                    } else {
                        // EditorMatte & custom default: clean borderless matte capsule with theme's sculpted radius.
                        const double pr = current_snapshot ? pill_prof.pill_radius : 18.0;
                        transport_bar_grid.CornerRadius(mux::CornerRadius{pr, pr, pr, pr});
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        transport_bar_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.elevated)));
                    }

                    // Find the direct child of TransportBar hosting #LCD (Col 1 in Apple Music's 3-column TransportBar)
                    int lcd_col = -1;
                    mux::FrameworkElement lcd_wrapper{nullptr};
                    if (lcd_ctrl_fe) {
                        pb.lcd_fe = winrt::make_weak(lcd_ctrl_fe);
                        pb.modified_lcd = true;
                        pb.original_lcd_width = lcd_ctrl_fe.Width();
                        pb.original_lcd_min_width = lcd_ctrl_fe.MinWidth();
                        pb.original_lcd_max_width = lcd_ctrl_fe.MaxWidth();
                        pb.original_lcd_h_align = lcd_ctrl_fe.HorizontalAlignment();
                        lcd_ctrl_fe.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                        lcd_ctrl_fe.Width(std::numeric_limits<double>::quiet_NaN());
                        lcd_ctrl_fe.MinWidth(260.0);
                        lcd_ctrl_fe.MaxWidth(std::numeric_limits<double>::infinity());

                        mux::FrameworkElement cur_anchor = lcd_ctrl_fe;
                        for (int hops = 0; hops < 6; ++hops) {
                            auto p = muxm::VisualTreeHelper::GetParent(cur_anchor);
                            if (!p) break;
                            if (p == transport_bar_grid) {
                                lcd_col = muxc::Grid::GetColumn(cur_anchor);
                                if (cur_anchor != lcd_ctrl_fe) {
                                    lcd_wrapper = cur_anchor;
                                }
                                break;
                            }
                            cur_anchor = p.try_as<mux::FrameworkElement>();
                            if (!cur_anchor) break;
                        }
                    }

                    if (lcd_wrapper) {
                        pb.lcd_wrapper_fe = winrt::make_weak(lcd_wrapper);
                        pb.modified_lcd_wrapper = true;
                        pb.original_lcd_wrapper_width = lcd_wrapper.Width();
                        pb.original_lcd_wrapper_min_width = lcd_wrapper.MinWidth();
                        pb.original_lcd_wrapper_max_width = lcd_wrapper.MaxWidth();
                        pb.original_lcd_wrapper_h_align = lcd_wrapper.HorizontalAlignment();
                        pb.original_lcd_wrapper_margin = lcd_wrapper.Margin();
                        lcd_wrapper.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                        lcd_wrapper.Width(std::numeric_limits<double>::quiet_NaN());
                        lcd_wrapper.MinWidth(260.0);
                        lcd_wrapper.MaxWidth(std::numeric_limits<double>::infinity());
                        lcd_wrapper.Margin(mux::Thickness{14.0, 0.0, 14.0, 0.0});
                    }

                    // Rebalance TransportBar columns to Auto (left controls) | 1* (LCD) | Auto (right controls)
                    // so left & right pill edges are symmetrical and #LCD gets the full fixed center width.
                    if (auto tb_cols = transport_bar_grid.ColumnDefinitions();
                        tb_cols && tb_cols.Size() >= 3 && lcd_col >= 0 &&
                        static_cast<std::uint32_t>(lcd_col) < tb_cols.Size()) {
                        const std::uint32_t n_cols = tb_cols.Size();
                        pb.original_bar_cols.reserve(n_cols);
                        for (std::uint32_t ci = 0; ci < n_cols; ++ci) {
                            auto cdef = tb_cols.GetAt(ci);
                            pb.original_bar_cols.push_back({
                                ci, cdef.Width(), cdef.MinWidth(), cdef.MaxWidth()
                            });
                            if (ci == static_cast<std::uint32_t>(lcd_col)) {
                                cdef.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                                cdef.MinWidth(260.0);
                                cdef.MaxWidth(std::numeric_limits<double>::infinity());
                            } else {
                                cdef.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                                cdef.MinWidth(0.0);
                                cdef.MaxWidth(std::numeric_limits<double>::infinity());
                            }
                        }
                    }

                    // Keep Floating Pill cleanly clamped if user resizes the Apple Music window narrower than 908px
                    auto weak_bar = winrt::make_weak(transport_bar_grid);
                    pb.host_size_token = main_host_grid.SizeChanged(
                        [weak_bar](const winrt::Windows::Foundation::IInspectable&, const mux::SizeChangedEventArgs& args) {
                            if (auto bar = weak_bar.get()) {
                                const double hw = args.NewSize().Width;
                                if (std::isfinite(hw) && hw > 200.0) {
                                    const double pw = std::min(860.0, std::max(560.0, hw - 48.0));
                                    try {
                                        if (std::abs(bar.Width() - pw) > 0.5) {
                                            bar.Width(pw);
                                            bar.MinWidth(pw);
                                            bar.MaxWidth(pw);
                                        }
                                    } catch (...) {}
                                }
                            }
                        });
                    pb.has_host_size_token = true;

                    const double lcd_r = is_lg_pill ? 16.0 : (current_snapshot ? pill_prof.lcd_corner_radius : 8.0);
                    const bool want_recessed_lcd = !is_lg_pill && current_snapshot && pill_prof.recessed_oled_lcd && pal.has_oled_screen;
                    if (lcd_ctrl) {
                        save_control_fx_once(lcd_ctrl);
                        lcd_ctrl.CornerRadius(mux::CornerRadius{lcd_r, lcd_r, lcd_r, lcd_r});
                        lcd_ctrl.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        lcd_ctrl.BorderBrush(nullptr);
                    }
                    if (lcd_grid) {
                        save_grid_fx_once(lcd_grid);
                        // Zero inner #LCD outline inside Floating Pill (eliminates box-in-box wireframe look).
                        lcd_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        if (is_lg_pill) {
                            lcd_grid.CornerRadius(mux::CornerRadius{16.0, 16.0, 16.0, 16.0});
                            lcd_grid.Background(muxm::SolidColorBrush(pal.is_light
                                ? wui::Color{96, 255, 255, 255}
                                : wui::Color{18, 255, 255, 255}));
                        } else if (want_recessed_lcd) {
                            lcd_grid.CornerRadius(mux::CornerRadius{lcd_r, lcd_r, lcd_r, lcd_r});
                            lcd_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.oled_screen)));
                        } else if (pill_mat == TM::Atmospheric && pill_prof.ambient_frost) {
                            lcd_grid.CornerRadius(mux::CornerRadius{lcd_r, lcd_r, lcd_r, lcd_r});
                            lcd_grid.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.canvas, pal.is_light ? 140 : 125))));
                        } else {
                            lcd_grid.CornerRadius(mux::CornerRadius{lcd_r, lcd_r, lcd_r, lcd_r});
                            lcd_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.surface)));
                        }
                    }
                } else {
                    // Mode 1: Clean full-width Bottom Dock respecting active theme's material & recessed LCD!
                    const ThemeVisualProfile dock_prof = current_snapshot
                        ? visual_profile_for_theme(current_snapshot->theme_id)
                        : ThemeVisualProfile{};
                    using TM = betteram::core::ThemeMaterial;
                    transport_bar_grid.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                    transport_bar_grid.Width(std::numeric_limits<double>::quiet_NaN());
                    transport_bar_grid.MinWidth(0.0);
                    transport_bar_grid.MaxWidth(std::numeric_limits<double>::infinity());
                    transport_bar_grid.Margin(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    transport_bar_grid.Padding(mux::Thickness{12.0, 4.0, 12.0, 4.0});
                    transport_bar_grid.CornerRadius(mux::CornerRadius{0.0, 0.0, 0.0, 0.0});
                    if (current_snapshot && dock_prof.material == TM::StealthMatte) {
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 1.5, 0.0, 0.0});
                        transport_bar_grid.BorderBrush(make_accent_rim_brush(pal.accent, dock_prof.accent_secondary, 170u));
                        transport_bar_grid.Background(make_stealth_carbon_brush(pal, false));
                    } else if (current_snapshot && dock_prof.material == TM::HardwareRack) {
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 1.5, 0.0, 0.0});
                        transport_bar_grid.BorderBrush(make_machined_bevel_rim_brush(pal, dock_prof.accent_secondary, false));
                        transport_bar_grid.Background(make_hardware_faceplate_brush(pal, false));
                    } else if (current_snapshot && dock_prof.material == TM::CyberHud) {
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 1.5, 0.0, 0.0});
                        transport_bar_grid.BorderBrush(make_accent_rim_brush(pal.accent, dock_prof.accent_secondary, 210u));
                        transport_bar_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.surface)));
                    } else {
                        transport_bar_grid.BorderThickness(mux::Thickness{0.0, 1.0, 0.0, 0.0});
                        transport_bar_grid.BorderBrush(muxm::SolidColorBrush(to_winrt_color(pal.hairline)));
                        transport_bar_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.surface)));
                    }
                    const double dock_lcd_r = current_snapshot ? dock_prof.lcd_corner_radius : 6.0;
                    const bool dock_recessed = current_snapshot && dock_prof.recessed_oled_lcd && pal.has_oled_screen;
                    if (lcd_ctrl) {
                        save_control_fx_once(lcd_ctrl);
                        lcd_ctrl.CornerRadius(mux::CornerRadius{dock_lcd_r, dock_lcd_r, dock_lcd_r, dock_lcd_r});
                        lcd_ctrl.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        lcd_ctrl.BorderBrush(nullptr);
                    }
                    if (lcd_grid) {
                        save_grid_fx_once(lcd_grid);
                        lcd_grid.CornerRadius(mux::CornerRadius{dock_lcd_r, dock_lcd_r, dock_lcd_r, dock_lcd_r});
                        lcd_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        if (dock_recessed) {
                            lcd_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.oled_screen)));
                        }
                    }
                }
            } catch (...) {}
        }

        // ---------------------------------------------------------------------
        // 17. Structural Theme Layouts (Cover Art / Cinema / Cosy / Console / Liquid Glass)
        //     & Full-Window Live Song-Artwork Ambient Backdrop
        // ---------------------------------------------------------------------
        {
            const std::uint8_t lstyle = active_fx.layout_style;
            const bool want_backdrop = active_fx.artwork_backdrop || (lstyle == 1u);

            // Compute a rich, song-reactive harmonic color pair from the currently playing track
            // (falls back to the theme's accent + elevated pair when idle).
            auto derive_song_ambient = [&]() -> std::pair<betteram::core::Rgba8, betteram::core::Rgba8> {
                std::string sig;
                {
                    std::scoped_lock lk(playback_mu);
                    sig = latest_playback.album.empty() ? (latest_playback.title + "|" + latest_playback.artist)
                                                        : (latest_playback.album + "|" + latest_playback.artist);
                }
                if (sig.empty() || sig == "|") {
                    return {pal.accent, blend_rgb(pal.accent, pal.elevated, 0.55f)};
                }
                std::uint32_t h = 2166136261u;
                for (unsigned char ch : sig) {
                    h ^= ch;
                    h *= 16777619u;
                }
                const double hue_deg = static_cast<double>(h % 360u);
                const double hue2_deg = std::fmod(hue_deg + 42.0, 360.0);
                const auto c1 = betteram::core::oklch_to_rgba8(betteram::core::Oklch{
                    pal.is_light ? 0.68 : 0.56, 0.14, hue_deg, 1.0});
                const auto c2 = betteram::core::oklch_to_rgba8(betteram::core::Oklch{
                    pal.is_light ? 0.74 : 0.44, 0.11, hue2_deg, 1.0});
                return {c1, c2};
            };

            if (want_backdrop && main_host_grid) {
                try {
                    const auto [amb_a, amb_b] = derive_song_ambient();
                    muxc::Border backdrop;
                    backdrop.Name(L"BETTERAM_ArtworkBackdrop");
                    backdrop.IsHitTestVisible(false);
                    backdrop.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                    backdrop.VerticalAlignment(mux::VerticalAlignment::Stretch);

                    muxm::LinearGradientBrush bg_wash;
                    bg_wash.StartPoint({0.0f, 0.0f});
                    bg_wash.EndPoint({1.0f, 1.0f});
                    muxm::GradientStop s0;
                    s0.Offset(0.0);
                    s0.Color(to_winrt_color(with_alpha(amb_a, pal.is_light ? 38 : 54)));
                    muxm::GradientStop s1;
                    s1.Offset(0.50);
                    s1.Color(to_winrt_color(with_alpha(amb_b, pal.is_light ? 24 : 34)));
                    muxm::GradientStop s2;
                    s2.Offset(1.0);
                    s2.Color(to_winrt_color(with_alpha(pal.accent, pal.is_light ? 26 : 38)));
                    bg_wash.GradientStops().Append(s0);
                    bg_wash.GradientStops().Append(s1);
                    bg_wash.GradientStops().Append(s2);
                    backdrop.Background(bg_wash);

                    span_all_grid_cells(main_host_grid, backdrop);
                    muxc::Canvas::SetZIndex(backdrop, 1);
                    inject_fx_child(main_host_grid, backdrop, false);
                } catch (...) {}
            } else if (main_host_grid && current_snapshot) {
                // Subtle theme-intrinsic overhead spotlight (CinemaVelvet) or environmental canopy (Atmospheric)
                const ThemeVisualProfile amb_prof = visual_profile_for_theme(current_snapshot->theme_id);
                if (amb_prof.material == betteram::core::ThemeMaterial::CinemaVelvet ||
                    amb_prof.material == betteram::core::ThemeMaterial::Atmospheric) {
                    try {
                        muxc::Border canopy;
                        canopy.Name(L"BETTERAM_MaterialAmbientCanopy");
                        canopy.IsHitTestVisible(false);
                        canopy.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                        canopy.VerticalAlignment(mux::VerticalAlignment::Stretch);
                        canopy.Background(make_ambient_canopy_brush(pal, amb_prof));
                        span_all_grid_cells(main_host_grid, canopy);
                        muxc::Canvas::SetZIndex(canopy, 1);
                        inject_fx_child(main_host_grid, canopy, false);
                    } catch (...) {}
                }
            }

            // Authentic Apple Liquid Glass sidebar & chrome when either Liquid Glass theme OR Glass layout (5) is active
            const bool is_liquid_glass_fx = (current_snapshot && current_snapshot->theme_id == "liquid-glass") || (lstyle == 5u);
            if (is_liquid_glass_fx) {
                // Ensure real Windows 11 DesktopAcrylicBackdrop is live on MainWindow (works even if layout_style==5 with another theme!)
                if (main_window) {
                    try {
                        if (!main_saved.has_saved_system_backdrop) {
                            main_saved.original_system_backdrop = main_window.SystemBackdrop();
                            main_saved.has_saved_system_backdrop = true;
                        }
                        if (!main_window.SystemBackdrop() ||
                            !main_window.SystemBackdrop().try_as<muxm::DesktopAcrylicBackdrop>()) {
                            main_window.SystemBackdrop(muxm::DesktopAcrylicBackdrop{});
                        }
                    } catch (...) {}
                }

                // Unified single-pane Liquid Glass sidebar:
                // Completely transparent (0 milky fog, 0 seam border, 0 pane sheen) so the sidebar and
                // main Home/Playlist/Exchange canvas form ONE continuous, crystal-clear DesktopAcrylicBackdrop
                // glass sheet — while Search, selected pills, and cards float cleanly on top with specular rims.
                if (auto pane_fe = find_named_element(root_el, L"PaneRoot", 1200)) {
                    if (auto pane_grid = pane_fe.try_as<muxc::Grid>()) {
                        save_grid_fx_once(pane_grid);
                        try {
                            pane_grid.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                            pane_grid.CornerRadius(mux::CornerRadius{0.0, 0.0, 0.0, 0.0});
                            pane_grid.Margin(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            pane_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            pane_grid.BorderBrush(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                        } catch (...) {}
                    }
                }
                if (auto pcg_fe = find_named_element(root_el, L"PaneContentGrid", 1200)) {
                    if (auto pcg = pcg_fe.try_as<muxc::Grid>()) {
                        save_grid_fx_once(pcg);
                        try {
                            pcg.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                        } catch (...) {}
                    }
                }
                // Unified transparent Liquid Glass TransportBar when in Top or Bottom Dock mode (Floating Pill handled above)
                const bool is_floating_pill_now = active_fx.floating_pill_bar || (active_fx.playbar_position == 2u);
                if (transport_bar_grid && !is_floating_pill_now) {
                    save_grid_fx_once(transport_bar_grid);
                    try {
                        transport_bar_grid.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                        transport_bar_grid.BorderBrush(make_liquid_glass_rim_brush(pal.is_light, 0.25));
                        transport_bar_grid.BorderThickness(active_fx.playbar_position == 1u
                            ? mux::Thickness{0.0, 1.0, 0.0, 0.0}
                            : mux::Thickness{0.0, 0.0, 0.0, 1.0});
                    } catch (...) {}
                    if (lcd_grid) {
                        save_grid_fx_once(lcd_grid);
                        try {
                            lcd_grid.CornerRadius(mux::CornerRadius{14.0, 14.0, 14.0, 14.0});
                            lcd_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                            lcd_grid.Background(muxm::SolidColorBrush(pal.is_light
                                ? wui::Color{96, 255, 255, 255}
                                : wui::Color{18, 255, 255, 255}));
                        } catch (...) {}
                    }
                }
            } else if (lstyle == 1u) {
                if (auto pane_fe = find_named_element(root_el, L"PaneRoot", 1200)) {
                    if (auto pane_grid = pane_fe.try_as<muxc::Grid>()) {
                        save_grid_fx_once(pane_grid);
                        try {
                            muxm::AcrylicBrush pane_glass;
                            pane_glass.TintColor(to_winrt_color(pal.surface));
                            pane_glass.TintOpacity(pal.is_light ? 0.62 : 0.56);
                            pane_glass.TintLuminosityOpacity(pal.is_light ? 0.72 : 0.62);
                            pane_glass.FallbackColor(to_winrt_color(with_alpha(pal.surface, 232)));
                            pane_grid.Background(pane_glass);
                        } catch (...) {}
                    }
                }
            }

            // Cinema (2): centered theater reading/listening column on wide monitors
            if (lstyle == 2u) {
                if (auto frame_fe = find_named_element(root_el, L"ContentFrame", 2000)) {
                    save_layout_fx_once(frame_fe);
                    try {
                        frame_fe.MaxWidth(1120.0);
                        frame_fe.HorizontalAlignment(mux::HorizontalAlignment::Center);
                    } catch (...) {}
                }
            }

            // Cosy (3): seamless unified single-plane flat surface (sidebar matches canvas, zero seam, soft radii)
            if (lstyle == 3u) {
                if (auto pane_fe = find_named_element(root_el, L"PaneRoot", 1200)) {
                    if (auto pane_grid = pane_fe.try_as<muxc::Grid>()) {
                        save_grid_fx_once(pane_grid);
                        try {
                            pane_grid.Background(muxm::SolidColorBrush(to_winrt_color(pal.canvas)));
                            pane_grid.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        } catch (...) {}
                    }
                }
                if (lcd_ctrl) {
                    save_control_fx_once(lcd_ctrl);
                    try { lcd_ctrl.CornerRadius(mux::CornerRadius{14.0, 14.0, 14.0, 14.0}); } catch (...) {}
                }
                if (lcd_grid) {
                    save_grid_fx_once(lcd_grid);
                    try { lcd_grid.CornerRadius(mux::CornerRadius{14.0, 14.0, 14.0, 14.0}); } catch (...) {}
                }
            }

            // Console (4): hardware studio rack (crisp 2px corners & recessed tonal LCD deck)
            if (lstyle == 4u) {
                if (lcd_ctrl) {
                    save_control_fx_once(lcd_ctrl);
                    try {
                        lcd_ctrl.CornerRadius(mux::CornerRadius{2.0, 2.0, 2.0, 2.0});
                        lcd_ctrl.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    } catch (...) {}
                }
                if (lcd_grid) {
                    save_grid_fx_once(lcd_grid);
                    try {
                        lcd_grid.CornerRadius(mux::CornerRadius{2.0, 2.0, 2.0, 2.0});
                    } catch (...) {}
                }
            }
        }

        // ---------------------------------------------------------------------
        // 3. optical_glass: frosted AcrylicBrush player bar (+ specular edge)
        // ---------------------------------------------------------------------
        if (active_fx.optical_glass && transport_bar_grid) {
            save_grid_fx_once(transport_bar_grid);
            try {
                muxm::AcrylicBrush glass;
                glass.TintColor(to_winrt_color(pal.surface));
                glass.TintOpacity(pal.is_light ? 0.60 : 0.54);
                glass.TintLuminosityOpacity(pal.is_light ? 0.72 : 0.62);
                glass.FallbackColor(to_winrt_color(with_alpha(pal.surface, 232)));
                transport_bar_grid.Background(glass);

                muxc::Border highlight;
                highlight.Name(L"BETTERAM_OpticalGlassHighlight");
                highlight.IsHitTestVisible(false);
                highlight.VerticalAlignment(mux::VerticalAlignment::Bottom);
                highlight.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                highlight.Height(1.0);
                muxm::LinearGradientBrush spec;
                spec.StartPoint({0.0f, 0.5f});
                spec.EndPoint({1.0f, 0.5f});
                const auto spec_hi = pal.is_light ? wui::Color{110, 255, 255, 255} : wui::Color{96, 255, 255, 255};
                const auto spec_lo = wui::Color{18, 255, 255, 255};
                muxm::GradientStop g0; g0.Offset(0.0); g0.Color(spec_lo);
                muxm::GradientStop g1; g1.Offset(0.5); g1.Color(spec_hi);
                muxm::GradientStop g2; g2.Offset(1.0); g2.Color(spec_lo);
                spec.GradientStops().Append(g0);
                spec.GradientStops().Append(g1);
                spec.GradientStops().Append(g2);
                highlight.Background(spec);
                span_all_grid_cells(transport_bar_grid, highlight);
                inject_fx_child(transport_bar_grid, highlight, false);
            } catch (...) {}
        }

        // ---------------------------------------------------------------------
        // 12 & 13. sharp_corners (2px) & ultra_round_corners (18px) on shell chrome
        // ---------------------------------------------------------------------
        if (corner_override) {
            const double r = active_fx.sharp_corners ? 2.0 : 18.0;
            const double search_r = active_fx.sharp_corners ? 2.0 : 16.0;
            const mux::CornerRadius cr_main{r, r, r, r};
            const mux::CornerRadius cr_search{search_r, search_r, search_r, search_r};

            if (lcd_ctrl) {
                save_control_fx_once(lcd_ctrl);
                try { lcd_ctrl.CornerRadius(cr_main); } catch (...) {}
            }
            if (lcd_grid) {
                save_grid_fx_once(lcd_grid);
                try { lcd_grid.CornerRadius(cr_main); } catch (...) {}
            }
            if (transport_bar_grid && !active_fx.floating_pill_bar && active_fx.playbar_position == 0u) {
                save_grid_fx_once(transport_bar_grid);
                try { transport_bar_grid.CornerRadius(cr_main); } catch (...) {}
            }
            // Search box BorderElement & any LCD Border in shell
            std::vector<mux::DependencyObject> st{root_el};
            int seen = 0;
            while (!st.empty() && seen < 2000) {
                auto cur = st.back(); st.pop_back(); ++seen;
                std::string name;
                if (auto fe = cur.try_as<mux::FrameworkElement>()) name = wide_to_utf8(fe.Name());
                if (is_betteram_injected_name(name) || name == "ContentFrame") continue;

                if (auto b = cur.try_as<muxc::Border>()) {
                    if (name == "BorderElement") {
                        save_border_fx_once(b);
                        try { b.CornerRadius(cr_search); } catch (...) {}
                    } else if (contains_icase(name, "LCD")) {
                        save_border_fx_once(b);
                        try { b.CornerRadius(cr_main); } catch (...) {}
                    }
                }
                const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                if (cc > 0 && cc <= 64) {
                    for (int i = cc - 1; i >= 0; --i) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                    }
                }
            }
        }

        // ---------------------------------------------------------------------
        // 9. big_now_playing: larger bold track title in LCD bar
        // ---------------------------------------------------------------------
        if (active_fx.big_now_playing) {
            auto track_area = lcd_grid
                                  ? find_named_element(lcd_grid, L"TrackTitleAndArtist", 120)
                                  : find_named_element(root_el, L"TrackTitleAndArtist", 2000);
            if (track_area) {
                std::vector<mux::DependencyObject> st{track_area};
                int seen = 0;
                bool styled_title = false;
                while (!st.empty() && seen < 64) {
                    auto cur = st.back(); st.pop_back(); ++seen;
                    if (auto tb = cur.try_as<muxc::TextBlock>()) {
                        const std::string tname = wide_to_utf8(tb.Name());
                        if (!styled_title || contains_icase(tname, "Title") || contains_icase(tname, "Song")) {
                            save_text_fx_once(tb);
                            try {
                                const double cur_fs = tb.FontSize();
                                tb.FontSize(std::max(cur_fs + 3.0, 16.0));
                                tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Bold());
                                tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                            } catch (...) {}
                            styled_title = true;
                        }
                    }
                    const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                    for (int i = cc - 1; i >= 0 && i < 16; --i) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                    }
                }
            }
        }

        // ---------------------------------------------------------------------
        // 10. accent_play_glow: studio-grade beat-reactive ambient radial aura +
        //     feathered luminous silk light filament inside #LCD (zero harsh boxy border!)
        // ---------------------------------------------------------------------
        if (active_fx.accent_play_glow && lcd_grid) {
            try {
                const auto acc_bright = lighten_rgb(pal.accent, 0.34f);
                const auto acc_soft = blend_rgb(pal.accent, pal.surface, 0.30f);

                muxc::Grid glow_host;
                glow_host.Name(L"BETTERAM_AccentPlayGlow");
                glow_host.IsHitTestVisible(false);
                glow_host.CornerRadius(mux::CornerRadius{effective_lcd_radius, effective_lcd_radius, effective_lcd_radius, effective_lcd_radius});

                // Layer 1: Soft elliptical radial ambient aura breathing across the LCD pill
                muxm::RadialGradientBrush aura;
                aura.Center({0.52f, 0.50f});
                aura.GradientOrigin({0.52f, 0.35f});
                aura.RadiusX(0.62);
                aura.RadiusY(1.10);
                muxm::GradientStop a0; a0.Offset(0.0); a0.Color(to_winrt_color(with_alpha(acc_bright, pal.is_light ? 36 : 52)));
                muxm::GradientStop a1; a1.Offset(0.45); a1.Color(to_winrt_color(with_alpha(pal.accent, pal.is_light ? 18 : 28)));
                muxm::GradientStop a2; a2.Offset(0.82); a2.Color(to_winrt_color(with_alpha(acc_soft, pal.is_light ? 6 : 10)));
                muxm::GradientStop a3; a3.Offset(1.0); a3.Color(wui::Color{0, pal.accent.r, pal.accent.g, pal.accent.b});
                aura.GradientStops().Append(a0);
                aura.GradientStops().Append(a1);
                aura.GradientStops().Append(a2);
                aura.GradientStops().Append(a3);
                glow_host.Background(aura);

                // Layer 2: Feathered top luminous specular light filament (fades cleanly to 0% at edges)
                muxc::Border top_beam;
                top_beam.Height(1.75);
                top_beam.VerticalAlignment(mux::VerticalAlignment::Top);
                top_beam.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                top_beam.Margin(mux::Thickness{10.0, 0.0, 10.0, 0.0});
                top_beam.CornerRadius(mux::CornerRadius{1.0, 1.0, 1.0, 1.0});
                muxm::LinearGradientBrush beam_br;
                beam_br.StartPoint({0.0f, 0.5f});
                beam_br.EndPoint({1.0f, 0.5f});
                muxm::GradientStop b0; b0.Offset(0.0); b0.Color(wui::Color{0, pal.accent.r, pal.accent.g, pal.accent.b});
                muxm::GradientStop b1; b1.Offset(0.24); b1.Color(to_winrt_color(with_alpha(pal.accent, 165)));
                muxm::GradientStop b2; b2.Offset(0.50); b2.Color(to_winrt_color(with_alpha(acc_bright, 245)));
                muxm::GradientStop b3; b3.Offset(0.76); b3.Color(to_winrt_color(with_alpha(pal.accent, 165)));
                muxm::GradientStop b4; b4.Offset(1.0); b4.Color(wui::Color{0, pal.accent.r, pal.accent.g, pal.accent.b});
                beam_br.GradientStops().Append(b0);
                beam_br.GradientStops().Append(b1);
                beam_br.GradientStops().Append(b2);
                beam_br.GradientStops().Append(b3);
                beam_br.GradientStops().Append(b4);
                top_beam.Background(beam_br);

                // Layer 3: Subtle bottom edge reflection matching the feathered top beam
                muxc::Border bot_beam;
                bot_beam.Height(1.0);
                bot_beam.VerticalAlignment(mux::VerticalAlignment::Bottom);
                bot_beam.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                bot_beam.Margin(mux::Thickness{20.0, 0.0, 20.0, 0.0});
                bot_beam.Opacity(0.50);
                bot_beam.Background(beam_br);

                glow_host.Children().Append(top_beam);
                glow_host.Children().Append(bot_beam);

                span_all_grid_cells(lcd_grid, glow_host);
                inject_fx_child(lcd_grid, glow_host, false);

                accent_glow_root = glow_host;
                accent_glow_aura_brush = aura;
                accent_glow_beam_brush = beam_br;
            } catch (...) {}
        }

        // ---------------------------------------------------------------------
        // 2. kinetic_lyrics arming indicator on LyricsToggleButton (tonal fill, zero wireframe outline)
        if (active_fx.kinetic_lyrics) {
            if (auto lbtn_fe = find_named_element(root_el, L"LyricsToggleButton", 2000)) {
                if (auto lbtn = lbtn_fe.try_as<muxc::Control>()) {
                    save_control_fx_once(lbtn);
                    try {
                        lbtn.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.accent, 38))));
                        lbtn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                        lbtn.Padding(mux::Thickness{6.0, 4.0, 6.0, 4.0});
                        lbtn.CornerRadius(mux::CornerRadius{6.0, 6.0, 6.0, 6.0});
                    } catch (...) {}
                }
            }
        }

        // ---------------------------------------------------------------------
        // 5 & 11. Side HUD Tray (#BETTERAM_SideHudTray): docks Signal Monitor pill
        //    and Zen quick-access button cleanly on the SIDE (never on top of #LCD song text!)
        // ---------------------------------------------------------------------
        const bool need_side_hud_tray = (active_fx.signal_monitor || active_fx.zen_focus_mode);
        const double host_width_now = main_host_grid ? main_host_grid.ActualWidth() : 1400.0;
        const bool pill_narrow_stack = (active_fx.playbar_position == 2u) &&
                                       std::isfinite(host_width_now) && host_width_now > 200.0 &&
                                       host_width_now < 1260.0;

        if (active_fx.zen_focus_mode) {
            if (auto nav_fe = find_named_element(root_el, L"NavView", 400)) {
                if (auto nav = nav_fe.try_as<muxc::NavigationView>()) {
                    try {
                        fx_saved.nav_views.push_back({
                            winrt::make_weak(nav),
                            nav.IsPaneOpen(),
                            nav.PaneDisplayMode(),
                        });
                        nav.PaneDisplayMode(muxc::NavigationViewPaneDisplayMode::LeftMinimal);
                        nav.IsPaneOpen(false);
                    } catch (...) {}
                }
            }
        }

        if (need_side_hud_tray && main_host_grid) {
            try {
                // Mode 2 (Floating Pill): sit right alongside the centered pill on the bottom-right
                // (or just above-right if the window is narrowed below 1260px).
                // Mode 1 (Bottom Dock): sit cleanly at bottom-right just above the dock.
                // Mode 0 (Top Playbar): sit cleanly at bottom-right corner, completely off the song bar.
                const double tray_bottom =
                    (active_fx.playbar_position == 2u) ? (pill_narrow_stack ? 84.0 : 32.0)
                    : (active_fx.playbar_position == 1u) ? 68.0
                                                         : 14.0;

                muxc::StackPanel side_tray;
                side_tray.Name(L"BETTERAM_SideHudTray");
                side_tray.Orientation(muxc::Orientation::Horizontal);
                side_tray.Spacing(6.0);
                side_tray.HorizontalAlignment(mux::HorizontalAlignment::Right);
                side_tray.VerticalAlignment(mux::VerticalAlignment::Bottom);
                side_tray.Margin(mux::Thickness{0.0, 0.0, 16.0, tray_bottom});

                if (active_fx.zen_focus_mode) {
                    muxc::Button zen_btn;
                    zen_btn.Name(L"BETTERAM_ZenExitPill");
                    zen_btn.Content(winrt::box_value(L"ZEN"));
                    zen_btn.FontSize(10.0);
                    zen_btn.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                    zen_btn.Padding(mux::Thickness{8.0, 3.0, 8.0, 3.0});
                    zen_btn.MinHeight(24.0);
                    zen_btn.CornerRadius(mux::CornerRadius{10.0, 10.0, 10.0, 10.0});
                    zen_btn.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.elevated, 240))));
                    zen_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    zen_btn.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                    auto alive_ref = alive;
                    zen_btn.Click([this, alive_ref](auto const&, auto const&) {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        try {
                            if (exchange_ui) exchange_ui->set_open(true);
                        } catch (...) {}
                    });
                    side_tray.Children().Append(zen_btn);
                }

                if (active_fx.signal_monitor) {
                    muxc::Border pill;
                    pill.Name(L"BETTERAM_SignalMonitorPill");
                    pill.IsHitTestVisible(false);
                    pill.VerticalAlignment(mux::VerticalAlignment::Center);
                    pill.Padding(mux::Thickness{9.0, 4.0, 9.0, 4.0});
                    pill.CornerRadius(mux::CornerRadius{10.0, 10.0, 10.0, 10.0});
                    pill.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.elevated, 240))));
                    pill.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});

                    muxc::StackPanel row;
                    row.Orientation(muxc::Orientation::Horizontal);
                    row.Spacing(6.0);
                    row.VerticalAlignment(mux::VerticalAlignment::Center);

                    muxc::Border dot;
                    dot.Width(6.0);
                    dot.Height(6.0);
                    dot.CornerRadius(mux::CornerRadius{3.0, 3.0, 3.0, 3.0});
                    dot.VerticalAlignment(mux::VerticalAlignment::Center);
                    dot.Background(muxm::SolidColorBrush(to_winrt_color(pal.accent)));

                    muxc::TextBlock txt;
                    std::string initial_badge;
                    {
                        std::scoped_lock lk(hud_mu);
                        initial_badge = hud_badge_text;
                    }
                    txt.Text(utf8_to_wide(initial_badge.empty() ? "48k · 32b" : initial_badge));
                    txt.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                    txt.FontSize(10.5);
                    txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                    txt.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                    txt.VerticalAlignment(mux::VerticalAlignment::Center);

                    row.Children().Append(dot);
                    row.Children().Append(txt);
                    pill.Child(row);
                    side_tray.Children().Append(pill);
                    signal_pill_txt = txt;
                }

                span_all_grid_cells(main_host_grid, side_tray);
                muxc::Canvas::SetZIndex(side_tray, 15);
                inject_fx_child(main_host_grid, side_tray, false);
            } catch (...) {}
        }

        // ---------------------------------------------------------------------
        // 14. high_contrast_text: boost App & Root TextFillColor brushes
        // ---------------------------------------------------------------------
        if (active_fx.high_contrast_text) {
            const auto hc_p = pal.is_light ? betteram::core::Rgba8{0, 0, 0, 255}
                                           : betteram::core::Rgba8{255, 255, 255, 255};
            const auto hc_s = pal.is_light ? betteram::core::Rgba8{36, 36, 42, 255}
                                           : betteram::core::Rgba8{230, 232, 238, 255};
            auto apply_hc_dict = [this, hc_p, hc_s](const mux::ResourceDictionary& res, bool insert_missing) {
                set_app_resource_brush(fx_saved.dict_entries, res, L"TextFillColorPrimaryBrush", hc_p, insert_missing);
                set_app_resource_brush(fx_saved.dict_entries, res, L"TextFillColorSecondaryBrush", hc_s, insert_missing);
                set_app_resource_brush(fx_saved.dict_entries, res, L"TextFillColorTertiaryBrush", hc_s, insert_missing);
            };
            if (auto app = mux::Application::Current()) {
                walk_and_apply_resource_tree(app.Resources(), apply_hc_dict, true, 0);
            }
            walk_and_apply_resource_tree(root_el.Resources(), apply_hc_dict, true, 0);
            fx_saved.theme_bounce_targets.push_back(winrt::make_weak(root_el));
            try {
                const auto cur = root_el.RequestedTheme();
                const auto bounce = (cur == mux::ElementTheme::Light) ? mux::ElementTheme::Dark : mux::ElementTheme::Light;
                root_el.RequestedTheme(bounce);
                root_el.RequestedTheme(cur);
            } catch (...) {}
        }

        // ---------------------------------------------------------------------
        // 15. live_beat_bar: subtle animated audio-reactive energy bar along TransportBar rim
        //     (never sits on top of the song text inside #LCD!)
        // ---------------------------------------------------------------------
        if (active_fx.live_beat_bar && (transport_bar_grid || lcd_grid)) {
            try {
                muxc::Grid beat_host = transport_bar_grid ? transport_bar_grid : lcd_grid;
                muxc::Border bar;
                bar.Name(L"BETTERAM_LiveBeatBar");
                bar.IsHitTestVisible(false);
                bar.VerticalAlignment(
                    (active_fx.playbar_position == 0u) ? mux::VerticalAlignment::Bottom
                                                       : mux::VerticalAlignment::Top);
                bar.HorizontalAlignment(mux::HorizontalAlignment::Center);
                bar.Height(2.5);
                bar.Width(120.0);
                bar.Margin(mux::Thickness{18.0, 0.0, 18.0, 0.0});
                bar.CornerRadius(mux::CornerRadius{1.5, 1.5, 1.5, 1.5});

                muxm::LinearGradientBrush lg;
                lg.StartPoint({0.0f, 0.5f});
                lg.EndPoint({1.0f, 0.5f});
                const auto edge_c = with_alpha(pal.accent, 70);
                const auto core_c = lighten_rgb(pal.accent, 0.32f);
                muxm::GradientStop s0; s0.Offset(0.0); s0.Color(to_winrt_color(edge_c));
                muxm::GradientStop s1; s1.Offset(0.5); s1.Color(to_winrt_color(core_c));
                muxm::GradientStop s2; s2.Offset(1.0); s2.Color(to_winrt_color(edge_c));
                lg.GradientStops().Append(s0);
                lg.GradientStops().Append(s1);
                lg.GradientStops().Append(s2);
                bar.Background(lg);

                span_all_grid_cells(beat_host, bar);
                inject_fx_child(beat_host, bar, false);
                beat_bar_border = bar;
                beat_bar_host_grid = winrt::make_weak(beat_host);
                beat_bar_brush = lg;
            } catch (...) {}
        }

        // ---------------------------------------------------------------------
        // 17. hover_time_preview: live m:ss floating timestamp tooltip clear of song text
        //     (pops BELOW top playbar, or ABOVE bottom/floating playbar — never over #LCD title!)
        // ---------------------------------------------------------------------
        if (active_fx.hover_time_preview && main_host_grid) {
            auto scrubber_fe = lcd_grid
                                   ? find_named_element(lcd_grid, L"LCDScrubber", 120)
                                   : find_named_element(root_el, L"LCDScrubber", 2000);
            if (scrubber_fe) {
                try {
                    muxc::Border tip_pill;
                    tip_pill.Name(L"BETTERAM_HoverTimePill");
                    tip_pill.IsHitTestVisible(false);
                    tip_pill.HorizontalAlignment(mux::HorizontalAlignment::Left);
                    tip_pill.VerticalAlignment(mux::VerticalAlignment::Top);
                    tip_pill.Visibility(mux::Visibility::Collapsed);
                    tip_pill.Padding(mux::Thickness{8.0, 2.0, 8.0, 2.0});
                    tip_pill.CornerRadius(mux::CornerRadius{8.0, 8.0, 8.0, 8.0});
                    tip_pill.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.elevated, 246))));
                    tip_pill.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});

                    muxm::TranslateTransform tip_xform;
                    tip_pill.RenderTransform(tip_xform);

                    muxc::TextBlock tip_txt;
                    tip_txt.Text(L"0:00");
                    tip_txt.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                    tip_txt.FontSize(11.0);
                    tip_txt.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                    tip_txt.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                    tip_pill.Child(tip_txt);

                    span_all_grid_cells(main_host_grid, tip_pill);
                    muxc::Canvas::SetZIndex(tip_pill, 80);
                    inject_fx_child(main_host_grid, tip_pill, false);
                    hover_time_pill = tip_pill;
                    hover_time_txt = tip_txt;
                    hover_time_xform = tip_xform;

                    auto alive_ref = alive;
                    auto w_scrubber = winrt::make_weak(scrubber_fe);
                    auto w_lcd_anchor = winrt::make_weak(
                        lcd_ctrl_fe ? lcd_ctrl_fe : (transport_bar_grid ? transport_bar_grid.as<mux::FrameworkElement>() : scrubber_fe));
                    auto w_host = winrt::make_weak(main_host_grid);
                    const std::uint8_t bar_pos = active_fx.playbar_position;

                    auto moved_tok = scrubber_fe.PointerMoved(
                        [this, alive_ref, w_scrubber, w_lcd_anchor, w_host, bar_pos](
                            auto const&, mux::Input::PointerRoutedEventArgs const& args) {
                            if (!alive_ref->load(std::memory_order_acquire)) return;
                            try {
                                auto sc = w_scrubber.get();
                                auto host = w_host.get();
                                if (!sc || !host || !hover_time_pill || !hover_time_txt || !hover_time_xform) return;

                                const double sw = sc.ActualWidth();
                                if (!std::isfinite(sw) || sw <= 8.0) {
                                    hover_time_pill.Visibility(mux::Visibility::Collapsed);
                                    return;
                                }
                                const double dur = resolve_live_track_duration_sec();
                                if (!std::isfinite(dur) || dur <= 0.5) {
                                    hover_time_pill.Visibility(mux::Visibility::Collapsed);
                                    return;
                                }
                                const auto pt = args.GetCurrentPoint(sc).Position();
                                const double ratio = std::clamp(static_cast<double>(pt.X) / sw, 0.0, 1.0);
                                const double hover_sec = ratio * dur;

                                const std::wstring formatted = utf8_to_wide(format_time_mmss(hover_sec));
                                if (hover_time_txt.Text() != formatted) {
                                    hover_time_txt.Text(formatted);
                                }

                                const auto t_vis = sc.TransformToVisual(host);
                                const auto host_pt = t_vis.TransformPoint(winrt::Windows::Foundation::Point{pt.X, 0.0f});
                                const double pw = (hover_time_pill.ActualWidth() > 10.0) ? hover_time_pill.ActualWidth() : 48.0;
                                const double ph = (hover_time_pill.ActualHeight() > 10.0) ? hover_time_pill.ActualHeight() : 22.0;
                                const double hw = (host.ActualWidth() > pw + 8.0) ? host.ActualWidth() : (pw + 8.0);
                                const double x = std::clamp(static_cast<double>(host_pt.X) - pw * 0.5, 4.0, hw - pw - 4.0);
                                double y = 4.0;
                                if (bar_pos == 0u) {
                                    // Top playbar: pop cleanly BELOW the scrubber/playbar so it never covers the song title!
                                    y = std::max(4.0, static_cast<double>(host_pt.Y) + sc.ActualHeight() + 8.0);
                                } else {
                                    // Bottom Dock / Floating Pill: pop cleanly ABOVE the entire #LCD box!
                                    double anchor_top_y = static_cast<double>(host_pt.Y) - 44.0;
                                    if (auto anchor = w_lcd_anchor.get()) {
                                        const auto at_pt = anchor.TransformToVisual(host).TransformPoint(
                                            winrt::Windows::Foundation::Point{0.0f, 0.0f});
                                        anchor_top_y = static_cast<double>(at_pt.Y);
                                    }
                                    y = std::max(4.0, anchor_top_y - ph - 8.0);
                                }
                                hover_time_xform.X(x);
                                hover_time_xform.Y(y);
                                hover_time_pill.Visibility(mux::Visibility::Visible);
                            } catch (...) {}
                        });

                    auto exited_tok = scrubber_fe.PointerExited(
                        [this, alive_ref](auto const&, mux::Input::PointerRoutedEventArgs const&) {
                            if (!alive_ref->load(std::memory_order_acquire)) return;
                            try {
                                if (hover_time_pill) {
                                    hover_time_pill.Visibility(mux::Visibility::Collapsed);
                                }
                            } catch (...) {}
                        });

                    fx_saved.pointer_hooks.push_back({
                        winrt::make_weak(scrubber_fe.as<mux::UIElement>()),
                        moved_tok,
                        exited_tok,
                        true,
                        true,
                    });
                } catch (...) {}
            }
        }

        // ---------------------------------------------------------------------
        // 18. song_info_panel: collapsible Studio Song Info & Audio Quality card (bottom-right)
        // ---------------------------------------------------------------------
        if (active_fx.song_info_panel && !song_info_dismissed && main_host_grid) {
            try {
                const double bottom_margin =
                    (active_fx.playbar_position == 2u)
                        ? (need_side_hud_tray && pill_narrow_stack ? 120.0 : 88.0)
                    : (active_fx.playbar_position == 1u)
                        ? (need_side_hud_tray ? 104.0 : 78.0)
                        : (need_side_hud_tray ? 50.0 : 16.0);

                muxc::Border card;
                card.Name(L"BETTERAM_SongInfoCard");
                card.HorizontalAlignment(mux::HorizontalAlignment::Right);
                card.VerticalAlignment(mux::VerticalAlignment::Bottom);
                card.Width(272.0);
                card.Margin(mux::Thickness{0.0, 0.0, 16.0, bottom_margin});
                card.Padding(mux::Thickness{12.0, 10.0, 12.0, 10.0});
                card.CornerRadius(mux::CornerRadius{14.0, 14.0, 14.0, 14.0});
                card.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.elevated, 244))));
                card.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});

                muxc::StackPanel root_stack;
                root_stack.Spacing(0.0);

                // Header bar: Accent swatch + "STUDIO INFO" + Collapse button + Close button
                muxc::Grid header_grid;
                muxc::ColumnDefinition c0; c0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                muxc::ColumnDefinition c1; c1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                muxc::ColumnDefinition c2; c2.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                header_grid.ColumnDefinitions().Append(c0);
                header_grid.ColumnDefinitions().Append(c1);
                header_grid.ColumnDefinitions().Append(c2);

                muxc::StackPanel hdr_left;
                hdr_left.Orientation(muxc::Orientation::Horizontal);
                hdr_left.Spacing(7.0);
                hdr_left.VerticalAlignment(mux::VerticalAlignment::Center);

                muxc::Border swatch;
                swatch.Width(10.0);
                swatch.Height(10.0);
                swatch.CornerRadius(mux::CornerRadius{5.0, 5.0, 5.0, 5.0});
                swatch.VerticalAlignment(mux::VerticalAlignment::Center);
                swatch.Background(muxm::SolidColorBrush(to_winrt_color(pal.accent)));

                muxc::TextBlock hdr_title;
                hdr_title.Text(L"STUDIO INFO");
                hdr_title.FontSize(10.0);
                hdr_title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Bold());
                hdr_title.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
                hdr_title.VerticalAlignment(mux::VerticalAlignment::Center);

                muxc::TextBlock swatch_hex;
                swatch_hex.Text(utf8_to_wide(format_rgba_hex(pal.accent)));
                swatch_hex.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                swatch_hex.FontSize(9.5);
                swatch_hex.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
                swatch_hex.VerticalAlignment(mux::VerticalAlignment::Center);

                hdr_left.Children().Append(swatch);
                hdr_left.Children().Append(hdr_title);
                hdr_left.Children().Append(swatch_hex);
                muxc::Grid::SetColumn(hdr_left, 0);

                muxc::Button collapse_btn;
                collapse_btn.Content(winrt::box_value(song_info_collapsed ? L"+" : L"\x2212"));
                collapse_btn.FontSize(11.0);
                collapse_btn.Padding(mux::Thickness{6.0, 1.0, 6.0, 1.0});
                collapse_btn.MinWidth(22.0);
                collapse_btn.MinHeight(20.0);
                collapse_btn.Margin(mux::Thickness{4.0, 0.0, 2.0, 0.0});
                collapse_btn.CornerRadius(mux::CornerRadius{6.0, 6.0, 6.0, 6.0});
                collapse_btn.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.surface, 180))));
                collapse_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                collapse_btn.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                muxc::Grid::SetColumn(collapse_btn, 1);

                muxc::Button close_btn;
                close_btn.Content(winrt::box_value(L"\x00D7"));
                close_btn.FontSize(11.0);
                close_btn.Padding(mux::Thickness{6.0, 1.0, 6.0, 1.0});
                close_btn.MinWidth(22.0);
                close_btn.MinHeight(20.0);
                close_btn.CornerRadius(mux::CornerRadius{6.0, 6.0, 6.0, 6.0});
                close_btn.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.surface, 180))));
                close_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                close_btn.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
                muxc::Grid::SetColumn(close_btn, 2);

                header_grid.Children().Append(hdr_left);
                header_grid.Children().Append(collapse_btn);
                header_grid.Children().Append(close_btn);

                // Collapsible Body
                muxc::StackPanel body;
                body.Spacing(5.0);
                body.Margin(mux::Thickness{0.0, 7.0, 0.0, 0.0});
                body.Visibility(song_info_collapsed ? mux::Visibility::Collapsed : mux::Visibility::Visible);

                muxc::TextBlock title_tb;
                title_tb.Text(L"Nothing Playing");
                title_tb.FontSize(13.0);
                title_tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                title_tb.TextTrimming(mux::TextTrimming::CharacterEllipsis);
                title_tb.MaxLines(1);
                title_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));

                muxc::TextBlock artist_tb;
                artist_tb.Text(L"Better Apple Music");
                artist_tb.FontSize(11.5);
                artist_tb.TextTrimming(mux::TextTrimming::CharacterEllipsis);
                artist_tb.MaxLines(1);
                artist_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));

                muxc::Border divider;
                divider.Height(1.0);
                divider.Margin(mux::Thickness{0.0, 2.0, 0.0, 2.0});
                divider.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.hairline, 130))));

                muxc::Border fmt_pill;
                fmt_pill.CornerRadius(mux::CornerRadius{7.0, 7.0, 7.0, 7.0});
                fmt_pill.Padding(mux::Thickness{8.0, 3.0, 8.0, 3.0});
                fmt_pill.HorizontalAlignment(mux::HorizontalAlignment::Left);
                fmt_pill.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.accent, pal.is_light ? 34 : 46))));
                fmt_pill.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});

                muxc::TextBlock fmt_tb;
                fmt_tb.Text(L"Audio Standby");
                fmt_tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                fmt_tb.FontSize(10.5);
                fmt_tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                fmt_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                fmt_pill.Child(fmt_tb);

                muxc::TextBlock bpm_key_tb;
                bpm_key_tb.Text(L"-- BPM \x00B7 Key --");
                bpm_key_tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                bpm_key_tb.FontSize(10.5);
                bpm_key_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));

                muxc::TextBlock dsp_tb;
                dsp_tb.Text(L"DSP Chain: Bit-Perfect");
                dsp_tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                dsp_tb.FontSize(10.5);
                dsp_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));

                body.Children().Append(title_tb);
                body.Children().Append(artist_tb);
                body.Children().Append(divider);
                body.Children().Append(fmt_pill);
                body.Children().Append(bpm_key_tb);
                body.Children().Append(dsp_tb);

                root_stack.Children().Append(header_grid);
                root_stack.Children().Append(body);
                card.Child(root_stack);

                auto alive_ref = alive;
                collapse_btn.Click([this, alive_ref](auto const&, auto const&) {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    try {
                        song_info_collapsed = !song_info_collapsed;
                        if (song_info_body) {
                            song_info_body.Visibility(song_info_collapsed ? mux::Visibility::Collapsed : mux::Visibility::Visible);
                        }
                        if (song_info_collapse_btn) {
                            song_info_collapse_btn.Content(winrt::box_value(song_info_collapsed ? L"+" : L"\x2212"));
                        }
                    } catch (...) {}
                });

                auto w_host = winrt::make_weak(main_host_grid);
                close_btn.Click([this, alive_ref, w_host](auto const&, auto const&) {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    try {
                        song_info_dismissed = true;
                        if (song_info_card) {
                            song_info_card.Visibility(mux::Visibility::Collapsed);
                        }
                        if (auto hg = w_host.get()) {
                            remove_named_children_from_panel(hg, L"BETTERAM_SongInfoCard");
                        }
                        song_info_card = nullptr;
                        song_info_body = nullptr;
                        song_info_collapse_btn = nullptr;
                        song_info_title_txt = nullptr;
                        song_info_artist_txt = nullptr;
                        song_info_format_txt = nullptr;
                        song_info_bpm_key_txt = nullptr;
                        song_info_dsp_txt = nullptr;
                        song_info_swatch = nullptr;
                        song_info_swatch_hex_txt = nullptr;
                        // Also disable the persisted UX flag so Exchange flips back to "Enable"
                        // and the closed card never resurfaces unexpectedly.
                        const auto svc = LiveExchangeUi::get_runtime_services();
                        if (svc.on_ux_flags_changed) {
                            LiveExchangeUi::UxFeatureFlags ux{};
                            ux.playbar_position = active_fx.playbar_position;
                            ux.lyrics_centered_focus = active_fx.lyrics_centered_focus;
                            ux.animated_covers = active_fx.animated_covers;
                            ux.spinning_artwork = active_fx.spinning_artwork;
                            ux.hover_time_preview = active_fx.hover_time_preview;
                            ux.song_info_panel = false;
                            svc.on_ux_flags_changed(ux);
                        }
                    } catch (...) {}
                });

                span_all_grid_cells(main_host_grid, card);
                muxc::Canvas::SetZIndex(card, 30);
                inject_fx_child(main_host_grid, card, false);

                song_info_card = card;
                song_info_body = body;
                song_info_collapse_btn = collapse_btn;
                song_info_title_txt = title_tb;
                song_info_artist_txt = artist_tb;
                song_info_format_txt = fmt_tb;
                song_info_bpm_key_txt = bpm_key_tb;
                song_info_dsp_txt = dsp_tb;
                song_info_swatch = swatch;
                song_info_swatch_hex_txt = swatch_hex;
            } catch (...) {}
        }

        // Apply subtree-dependent dynamic FX (compact_sidebar, kinetic_lyrics, lyrics_centered_focus,
        // animated_covers, spinning_artwork, card corners, high_contrast_text)
        apply_dynamic_subtree_fx_on_ui_thread(root_el, pal);

        // Start or stop 20fps animation timer based on active animated FX
        update_fx_anim_timer_state();
        if (active_fx.live_beat_bar || active_fx.signal_monitor) {
            update_live_hud_on_ui_thread();
        }
        if (active_fx.song_info_panel || active_fx.hover_time_preview) {
            probe_live_playback_on_ui_thread();
        }
        ensure_playbar_sing_button_mounted_on_ui_thread();
        update_sing_popover_anchor_on_ui_thread();
        if (exchange_ui) {
            exchange_ui->ensure_sidebar_button_visible(root_el);
        }
    }

    bool any_dynamic_fx_active() const noexcept {
        return active_fx.compact_sidebar ||
               active_fx.kinetic_lyrics ||
               active_fx.lyrics_centered_focus ||
               active_fx.animated_covers ||
               active_fx.spinning_artwork ||
               active_fx.high_contrast_text ||
               active_fx.sharp_corners ||
               active_fx.ultra_round_corners;
    }

    void ensure_sync_timer_started() {
        ensure_playback_poll_timer_started();
        if (!dispatcher || scroll_sync_timer) return;
        scroll_sync_timer = dispatcher.CreateTimer();
        scroll_sync_timer.Interval(std::chrono::milliseconds(700));
        scroll_sync_timer.IsRepeating(true);
        auto alive_ref = alive;
        scroll_sync_timer.Tick([this, alive_ref](auto const&, auto const&) {
            if (!alive_ref->load(std::memory_order_acquire)) return;
            try {
                if (current_snapshot && theme_applied) {
                    style_content_frame_page(current_snapshot, true);
                }
                if (active_fx.miniplayer_theme && current_snapshot) {
                    sync_miniplayer_on_ui_thread(false);
                }
                if (main_window && any_dynamic_fx_active()) {
                    if (auto root_el = main_window.Content().try_as<mux::FrameworkElement>()) {
                        const auto pal = resolve_effective_palette();
                        apply_dynamic_subtree_fx_on_ui_thread(root_el, pal);
                    }
                }
            } catch (const winrt::hresult_error& ex) {
                log("scroll_sync_timer hresult_error: " + std::to_string(ex.code().value));
            } catch (...) {}
        });
        scroll_sync_timer.Start();
    }

    void hook_content_frame_navigation(const mux::DependencyObject& root_el) {
        if (nav_hooked || !root_el) return;
        std::vector<mux::DependencyObject> st{root_el};
        int seen = 0;
        while (!st.empty() && seen < 1200) {
            auto cur = st.back(); st.pop_back(); ++seen;
            if (auto fe = cur.try_as<mux::FrameworkElement>()) {
                if (fe.Name() == L"ModalContentPresenter") {
                    modal_presenter = fe;
                } else if (fe.Name() == L"ContentFrame") {
                    if (auto fr = fe.try_as<muxc::Frame>()) {
                        content_frame = fr;
                        nav_hooked = true;
                        if (dispatcher && !nav_restyle_timer) {
                            nav_restyle_timer = dispatcher.CreateTimer();
                            nav_restyle_timer.Interval(std::chrono::milliseconds(180));
                            nav_restyle_timer.IsRepeating(false);
                            auto alive_ref = alive;
                            nav_restyle_timer.Tick([this, alive_ref](auto const&, auto const&) {
                                if (!alive_ref->load(std::memory_order_acquire)) return;
                                try {
                                    if (current_snapshot) {
                                        style_content_frame_page(current_snapshot, true);
                                    }
                                    if (main_window && any_dynamic_fx_active()) {
                                        if (auto r = main_window.Content().try_as<mux::FrameworkElement>()) {
                                            apply_dynamic_subtree_fx_on_ui_thread(r, resolve_effective_palette());
                                        }
                                    }
                                } catch (const winrt::hresult_error& ex) {
                                    log("nav_restyle_timer hresult_error: " + std::to_string(ex.code().value));
                                } catch (...) {}
                            });
                        }
                        ensure_sync_timer_started();
                        auto alive_ref = alive;
                        fr.Navigated([this, alive_ref](auto const&, auto const&) {
                            if (!alive_ref->load(std::memory_order_acquire)) return;
                            try {
                                if (current_snapshot) {
                                    style_content_frame_page(current_snapshot, false);
                                    if (nav_restyle_timer) nav_restyle_timer.Start();
                                } else if (any_dynamic_fx_active() && nav_restyle_timer) {
                                    nav_restyle_timer.Start();
                                }
                            } catch (const winrt::hresult_error& ex) {
                                log("fr.Navigated hresult_error: " + std::to_string(ex.code().value));
                            } catch (...) {}
                        });
                    }
                }
            }
            const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
            if (cc > 0 && cc <= 48) {
                for (int i = cc - 1; i >= 0; --i) {
                    if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) st.push_back(ch);
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // Smooth 60 Hz Animated Theme Transition (Cross-Fade Veil + Liquid Accent Sweep)
    // -------------------------------------------------------------------------

    void cleanup_theme_transition_veil_on_ui_thread() {
        theme_anim_active = false;
        if (theme_anim_timer) {
            try { theme_anim_timer.Stop(); } catch (...) {}
        }
        if (theme_veil_grid) {
            try {
                if (auto parent = theme_veil_parent.get()) {
                    std::uint32_t idx = 0u;
                    if (parent.Children().IndexOf(theme_veil_grid, idx)) {
                        parent.Children().RemoveAt(idx);
                    }
                }
            } catch (...) {}
        }
        theme_veil_parent = nullptr;
        theme_veil_grid = nullptr;
        theme_veil_curtain = nullptr;
        theme_veil_curtain_xform = nullptr;
        theme_veil_sweep = nullptr;
        theme_veil_sweep_xform = nullptr;
    }

    void tick_theme_transition_on_ui_thread() {
        if (!theme_anim_active || !theme_veil_grid) {
            cleanup_theme_transition_veil_on_ui_thread();
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(now - theme_anim_start).count();
        const double t = std::clamp(elapsed_ms / std::max(160.0, theme_anim_duration_ms), 0.0, 1.0);

        if (t >= 1.0) {
            cleanup_theme_transition_veil_on_ui_thread();
            return;
        }

        // Elegant cosine ease-in-out frontier gliding left-to-right across the entire window:
        // everything to the left of frontier_x unveils the new theme, everything to the right
        // gently holds the outgoing theme behind a soft feathered edge until the wave sweeps over it.
        constexpr double kPi = 3.14159265358979323846;
        const double u = 0.5 - 0.5 * std::cos(t * kPi);
        const double w = std::max(600.0, theme_anim_host_width);
        const double feather = w * 0.24;
        const double sweep_w = w * 0.44;
        const double start_x = -feather * 0.45;
        const double end_x = w + feather * 0.65;
        const double frontier_x = start_x + u * (end_x - start_x);

        // Gently feather out curtain opacity during the last 20% so the right edge exits invisibly
        const double tail_fade = (t > 0.80) ? std::clamp((1.0 - t) / 0.20, 0.0, 1.0) : 1.0;
        const double curtain_op = std::clamp(theme_anim_start_curtain_opacity * tail_fade, 0.0, 1.0);

        // Luminous liquid glass wave rises smoothly on entry, glides steadily, melts away on exit
        const double wave_env = std::pow(std::clamp(std::sin(t * kPi), 0.0, 1.0), 0.60);
        const double sweep_op = std::clamp(wave_env * 0.76, 0.0, 0.82);

        try {
            if (theme_veil_curtain && theme_veil_curtain_xform) {
                theme_veil_curtain_xform.X(frontier_x - feather * 0.5);
                theme_veil_curtain.Opacity(curtain_op);
            }
            if (theme_veil_sweep && theme_veil_sweep_xform) {
                theme_veil_sweep_xform.TranslateX(frontier_x - sweep_w * 0.5);
                theme_veil_sweep.Opacity(sweep_op);
            }
        } catch (...) {
            cleanup_theme_transition_veil_on_ui_thread();
        }
    }

    void begin_theme_transition_on_ui_thread(
        betteram::core::Rgba8 prev_canvas,
        bool prev_was_glass,
        betteram::core::Rgba8 next_accent,
        bool next_is_glass) {
        if (!main_window || !dispatcher) return;
        auto host = find_main_window_root_grid(main_window);
        if (!host) return;

        cleanup_theme_transition_veil_on_ui_thread();

        try {
            double host_w = host.ActualWidth();
            double host_h = host.ActualHeight();
            if (!std::isfinite(host_w) || host_w < 320.0) host_w = 1400.0;
            if (!std::isfinite(host_h) || host_h < 240.0) host_h = 800.0;
            theme_anim_host_width = host_w;

            const double feather = host_w * 0.24;
            const double curtain_w = host_w + feather * 2.0;
            const double sweep_w = host_w * 0.44;
            const double feather_frac = std::clamp(feather / curtain_w, 0.06, 0.35);

            muxc::Grid veil;
            veil.Name(L"BETTERAM_ThemeTransitionVeil");
            veil.IsHitTestVisible(false);
            veil.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            veil.VerticalAlignment(mux::VerticalAlignment::Stretch);
            muxm::RectangleGeometry clip_geo;
            clip_geo.Rect(winrt::Windows::Foundation::Rect{
                0.0f, 0.0f, static_cast<float>(host_w + 64.0), static_cast<float>(host_h + 64.0)});
            veil.Clip(clip_geo);

            // Inner Canvas prevents WinUI Grid layout from clamping curtain_w to host_w
            muxc::Canvas stage;
            stage.IsHitTestVisible(false);
            stage.Width(host_w);
            stage.Height(host_h);

            // Layer 1: Feathered outgoing-theme curtain that peels smoothly left-to-right
            // right behind the luminous wave, revealing the new theme across Sidebar -> Content -> Edge!
            muxc::Border curtain;
            curtain.IsHitTestVisible(false);
            curtain.Width(curtain_w);
            curtain.Height(host_h + 32.0);

            const std::uint8_t cr = prev_was_glass ? 18u : prev_canvas.r;
            const std::uint8_t cg = prev_was_glass ? 22u : prev_canvas.g;
            const std::uint8_t cb = prev_was_glass ? 28u : prev_canvas.b;
            const std::uint8_t ca = prev_was_glass ? 178u : 228u;
            muxm::LinearGradientBrush curt_br;
            curt_br.StartPoint({0.0f, 0.5f});
            curt_br.EndPoint({1.0f, 0.5f});
            muxm::GradientStop c0; c0.Offset(0.0); c0.Color(wui::Color{0, cr, cg, cb});
            muxm::GradientStop c1; c1.Offset(feather_frac * 0.55); c1.Color(wui::Color{static_cast<std::uint8_t>(ca * 58 / 100), cr, cg, cb});
            muxm::GradientStop c2; c2.Offset(feather_frac); c2.Color(wui::Color{ca, cr, cg, cb});
            muxm::GradientStop c3; c3.Offset(1.0); c3.Color(wui::Color{ca, cr, cg, cb});
            curt_br.GradientStops().Append(c0);
            curt_br.GradientStops().Append(c1);
            curt_br.GradientStops().Append(c2);
            curt_br.GradientStops().Append(c3);
            curtain.Background(curt_br);

            theme_anim_start_curtain_opacity = prev_was_glass ? 0.68 : 0.84;
            curtain.Opacity(theme_anim_start_curtain_opacity);
            muxm::TranslateTransform curt_xform;
            curt_xform.X(-feather); // Covers [0..host_w] completely without right-side gap
            curtain.RenderTransform(curt_xform);

            // Layer 2: Luminous feathered diagonal liquid-glass wave locked directly onto the wipe frontier.
            // Pure horizontal 0->peak->0 alpha gradient + GPU SkewX(-14 deg) guarantees ZERO hard vertical edges!
            muxc::Border sweep;
            sweep.IsHitTestVisible(false);
            sweep.Width(sweep_w);
            sweep.Height(host_h + 64.0);
            muxc::Canvas::SetTop(sweep, -32.0);
            sweep.Opacity(0.0);

            const auto acc_soft = lighten_rgb(next_accent, next_is_glass ? 0.68f : 0.48f);
            muxm::LinearGradientBrush sw_br;
            sw_br.StartPoint({0.0f, 0.5f});
            sw_br.EndPoint({1.0f, 0.5f});
            muxm::GradientStop s0; s0.Offset(0.00); s0.Color(wui::Color{0, next_accent.r, next_accent.g, next_accent.b});
            muxm::GradientStop s1; s1.Offset(0.22); s1.Color(wui::Color{56, next_accent.r, next_accent.g, next_accent.b});
            muxm::GradientStop s2; s2.Offset(0.42); s2.Color(wui::Color{126, acc_soft.r, acc_soft.g, acc_soft.b});
            muxm::GradientStop s3; s3.Offset(0.50); s3.Color(wui::Color{132, 255, 255, 255});
            muxm::GradientStop s4; s4.Offset(0.58); s4.Color(wui::Color{126, acc_soft.r, acc_soft.g, acc_soft.b});
            muxm::GradientStop s5; s5.Offset(0.78); s5.Color(wui::Color{56, next_accent.r, next_accent.g, next_accent.b});
            muxm::GradientStop s6; s6.Offset(1.00); s6.Color(wui::Color{0, next_accent.r, next_accent.g, next_accent.b});
            sw_br.GradientStops().Append(s0);
            sw_br.GradientStops().Append(s1);
            sw_br.GradientStops().Append(s2);
            sw_br.GradientStops().Append(s3);
            sw_br.GradientStops().Append(s4);
            sw_br.GradientStops().Append(s5);
            sw_br.GradientStops().Append(s6);
            sweep.Background(sw_br);

            muxm::CompositeTransform xform;
            xform.SkewX(-14.0);
            xform.CenterY((host_h + 64.0) * 0.5);
            xform.TranslateX(-sweep_w);
            sweep.RenderTransform(xform);

            stage.Children().Append(curtain);
            stage.Children().Append(sweep);
            veil.Children().Append(stage);

            span_all_grid_cells(host, veil);
            muxc::Canvas::SetZIndex(veil, 140);
            host.Children().Append(veil);

            theme_veil_parent = winrt::make_weak(host.as<muxc::Panel>());
            theme_veil_grid = veil;
            theme_veil_curtain = curtain;
            theme_veil_curtain_xform = curt_xform;
            theme_veil_sweep = sweep;
            theme_veil_sweep_xform = xform;
            theme_anim_start = std::chrono::steady_clock::now();
            theme_anim_duration_ms = 920.0;
            theme_anim_active = true;
        } catch (...) {
            cleanup_theme_transition_veil_on_ui_thread();
        }
    }

    void start_theme_transition_clock_on_ui_thread() {
        if (!theme_anim_active || !theme_veil_grid || !dispatcher) return;
        try {
            // Anchor clock AFTER synchronous XAML theme apply completes so frame 0 starts cleanly at t=0.0
            theme_anim_start = std::chrono::steady_clock::now();
            if (!theme_anim_timer) {
                theme_anim_timer = dispatcher.CreateTimer();
                theme_anim_timer.Interval(std::chrono::milliseconds(16)); // Smooth 60 fps dissolve
                theme_anim_timer.IsRepeating(true);
                auto alive_ref = alive;
                theme_anim_timer.Tick([this, alive_ref](auto const&, auto const&) {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    tick_theme_transition_on_ui_thread();
                });
            }
            theme_anim_timer.Start();
        } catch (...) {
            cleanup_theme_transition_veil_on_ui_thread();
        }
    }

    // -------------------------------------------------------------------------
    // Main Theme Application (Unwinds FX -> Unwinds Theme -> Applies Theme -> Re-applies FX)
    // -------------------------------------------------------------------------

    void apply_snapshot_on_ui_thread(const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& snap) {
        if (!main_window) return;

        // Compute incoming palette for smooth 60 Hz animated transition (skip on initial app launch apply)
        betteram::core::Rgba8 next_canvas_anim{31, 31, 31, 255};
        betteram::core::Rgba8 next_accent_anim{250, 35, 59, 255};
        bool next_is_glass_anim = (active_fx.layout_style == 5u);
        if (snap) {
            if (auto tc = snap->find("canvas")) next_canvas_anim = tc->rgba;
            if (auto ta = snap->find("accent.ink")) next_accent_anim = ta->rgba;
            if (snap->theme_id == "liquid-glass") next_is_glass_anim = true;
        }
        if (has_last_applied_palette) {
            begin_theme_transition_on_ui_thread(
                last_applied_canvas, last_applied_was_glass, next_accent_anim, next_is_glass_anim);
        }

        // Layer discipline: unwind Visual FX cleanly BEFORE restoring base theme so zero properties collide!
        restore_fx_only_on_ui_thread();

        current_snapshot = snap;

        if (theme_applied) {
            restore_all_on_ui_thread();
        }
        if (mini_themed) {
            restore_miniplayer_on_ui_thread();
        }

        if (!snap) {
            if (exchange_ui) exchange_ui->apply_theme_snapshot(nullptr);
            // Re-apply active visual effects on top of stock Apple Music (miniplayer_theme stays off when snap == nullptr!)
            apply_visual_effects_on_ui_thread();
            if (sing_popover_open.load(std::memory_order_acquire)) {
                build_sing_popover_on_ui_thread();
            }
            has_last_applied_palette = true;
            last_applied_canvas = next_canvas_anim;
            last_applied_accent = next_accent_anim;
            last_applied_was_glass = next_is_glass_anim;
            start_theme_transition_clock_on_ui_thread();
            log("Theme cleared: restored 100% of original Apple Music WinUI brushes (MainWindow + MiniPlayer).");
            return;
        }

        const auto canvas = snap->find("canvas");
        const auto surface = snap->find("surface");
        const auto elevated = snap->find("elevated");
        const auto hairline = snap->find("hairline");
        const auto oled = snap->find("oled.screen");
        const auto ink_primary = snap->find("ink.primary");
        const auto ink_secondary = snap->find("ink.secondary");
        const auto accent = snap->find("accent.ink");
        if (!canvas || !surface || !ink_primary || !ink_secondary) {
            log("Snapshot missing core OKLCH tokens; aborting apply.");
            return;
        }

        const ThemeVisualProfile prof = visual_profile_for_theme(snap->theme_id);
        const bool is_liquid_glass = (snap->theme_id == "liquid-glass") || (active_fx.layout_style == 5u);
        const bool is_mica = !is_liquid_glass && (prof.material == betteram::core::ThemeMaterial::Mica);
        const bool is_backdrop_transparent = is_liquid_glass || is_mica;
        const bool is_light_scheme = (snap->scheme == betteram::core::ColorScheme::Light);
        const EffectivePalette snap_pal = resolve_effective_palette();

        // Activate real GPU Windows 11 DesktopAcrylicBackdrop (Liquid Glass) or MicaBackdrop (Mica Native)
        // on MainWindow, and cleanly restore original SystemBackdrop for opaque themes!
        try {
            if (!main_saved.has_saved_system_backdrop) {
                main_saved.original_system_backdrop = main_window.SystemBackdrop();
                main_saved.has_saved_system_backdrop = true;
            }
            if (is_liquid_glass) {
                main_window.SystemBackdrop(muxm::DesktopAcrylicBackdrop{});
            } else if (is_mica) {
                main_window.SystemBackdrop(muxm::MicaBackdrop{});
            } else {
                main_window.SystemBackdrop(main_saved.original_system_backdrop);
            }
        } catch (...) {}

        using TM = betteram::core::ThemeMaterial;
        const muxm::Brush br_page_root = is_liquid_glass
            ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{14, 248, 250, 255} : wui::Color{6, 8, 10, 14}).as<muxm::Brush>()
            : (is_mica
                ? muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}).as<muxm::Brush>()
                : muxm::SolidColorBrush(to_winrt_color(canvas->rgba)).as<muxm::Brush>());
        const muxm::Brush br_canvas = is_backdrop_transparent
            ? muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}).as<muxm::Brush>()
            : muxm::SolidColorBrush(to_winrt_color(canvas->rgba)).as<muxm::Brush>();
        const muxm::Brush br_surface = is_liquid_glass
            ? make_liquid_glass_acrylic(is_light_scheme, is_light_scheme ? 0.22 : 0.15, is_light_scheme ? 0.36 : 0.24, is_light_scheme ? 172u : 118u).as<muxm::Brush>()
            : (prof.material == TM::StealthMatte
                ? make_stealth_carbon_brush(snap_pal, false).as<muxm::Brush>()
                : (prof.material == TM::HardwareRack
                    ? make_hardware_faceplate_brush(snap_pal, false).as<muxm::Brush>()
                    : muxm::SolidColorBrush(to_winrt_color(surface->rgba)).as<muxm::Brush>()));
        const muxm::Brush br_sidebar_pane = make_sidebar_material_brush(snap_pal, prof, is_backdrop_transparent);
        const muxm::Brush br_sidebar_seam = make_sidebar_seam_brush(snap_pal, prof);
        const muxm::Brush br_sidebar_divider = make_sidebar_footer_divider_brush(snap_pal, is_liquid_glass).as<muxm::Brush>();
        const muxm::Brush br_sidebar_search = is_liquid_glass
            ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{148, 255, 255, 255} : wui::Color{24, 255, 255, 255}).as<muxm::Brush>()
            : (is_mica
                ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{205, 255, 255, 255} : wui::Color{22, 255, 255, 255}).as<muxm::Brush>()
                : muxm::SolidColorBrush(to_winrt_color(
                      blend_rgb(elevated ? elevated->rgba : surface->rgba, snap_pal.accent, is_light_scheme ? 0.04f : 0.06f))).as<muxm::Brush>());
        const double nav_item_r = sidebar_nav_corner_radius(prof.material);
        const double search_r = sidebar_search_corner_radius(prof.material);
        const bool sidebar_borderless = is_backdrop_transparent || (prof.material == TM::CinemaVelvet) || (prof.pane_border_width <= 0.05);
        const muxm::Brush br_elevated = is_liquid_glass
            ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{148, 255, 255, 255} : wui::Color{24, 255, 255, 255}).as<muxm::Brush>()
            : (is_mica
                ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{205, 255, 255, 255} : wui::Color{22, 255, 255, 255}).as<muxm::Brush>()
                : (prof.material == TM::StealthMatte
                    ? make_stealth_carbon_brush(snap_pal, true).as<muxm::Brush>()
                    : (prof.material == TM::HardwareRack
                        ? make_hardware_faceplate_brush(snap_pal, true).as<muxm::Brush>()
                        : muxm::SolidColorBrush(to_winrt_color(elevated ? elevated->rgba : surface->rgba)).as<muxm::Brush>())));
        const muxm::Brush br_lcd = is_liquid_glass
            ? muxm::SolidColorBrush(is_light_scheme ? wui::Color{128, 255, 255, 255} : wui::Color{22, 255, 255, 255}).as<muxm::Brush>()
            : muxm::SolidColorBrush(to_winrt_color(
                  (prof.recessed_oled_lcd && oled) ? oled->rgba : (elevated ? elevated->rgba : surface->rgba))).as<muxm::Brush>();
        const muxm::Brush br_hairline = is_liquid_glass
            ? make_liquid_glass_rim_brush(is_light_scheme, 0.85).as<muxm::Brush>()
            : (prof.material == TM::StealthMatte || prof.material == TM::HardwareRack
                ? make_machined_bevel_rim_brush(snap_pal, prof.accent_secondary, prof.material == TM::StealthMatte).as<muxm::Brush>()
                : (prof.material == TM::CyberHud
                    ? make_accent_rim_brush(snap_pal.accent, prof.accent_secondary, 200u).as<muxm::Brush>()
                    : muxm::SolidColorBrush(to_winrt_color(hairline ? hairline->rgba : surface->rgba)).as<muxm::Brush>()));
        const muxm::SolidColorBrush br_ink_primary(to_winrt_color(ink_primary->rgba));
        const muxm::SolidColorBrush br_ink_secondary(to_winrt_color(ink_secondary->rgba));
        const muxm::SolidColorBrush br_accent(to_winrt_color(accent ? accent->rgba : ink_primary->rgba));

        // 1. Update WinUI ThemeResources & ALL MergedDictionaries (including AMP.UI.Views.ThemeResources!)
        //    so Shuffle, Repeat, +, Lyrics, AirPlay, Sidebar selection indicators, and Sliders match the active theme!
        auto apply_dict = make_theme_dict_applier(main_saved, *snap);

        if (auto app = mux::Application::Current()) {
            if (!unhandled_hooked) {
                unhandled_hooked = true;
                try {
                    auto alive_ref = alive;
                    app.UnhandledException([this, alive_ref](auto const&, mux::UnhandledExceptionEventArgs const& e) {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        try {
                            std::ostringstream oss;
                            oss << "WINUI_UNHANDLED_EXCEPTION hr=0x" << std::hex
                                << static_cast<std::uint32_t>(e.Exception().value)
                                << std::dec << " msg='" << wide_to_utf8(e.Message()) << "'";
                            log(oss.str());
                        } catch (...) {}
                    });
                } catch (...) {}
            }
            walk_and_apply_resource_tree(app.Resources(), apply_dict, true, 0);
        }

        // 2. Align root ElementTheme with compiled Light/Dark mode and force WinUI 3 to re-evaluate
        //    {ThemeResource} accent bindings (Shuffle, Repeat, Sidebar indicator, +, etc.) immediately!
        auto root_el = main_window.Content().try_as<mux::FrameworkElement>();
        const auto target_theme = (snap->scheme == betteram::core::ColorScheme::Light)
                                      ? mux::ElementTheme::Light
                                      : mux::ElementTheme::Dark;
        const auto bounce_theme = (target_theme == mux::ElementTheme::Light)
                                      ? mux::ElementTheme::Dark
                                      : mux::ElementTheme::Light;
        if (root_el) {
            if (!main_saved.has_saved_root_theme) {
                main_saved.original_root_theme = root_el.RequestedTheme();
                main_saved.has_saved_root_theme = true;
            }
            if (accent) {
                // Only update keys that already exist in MainPage.Resources (never shadow child pages' Acrylic/Color keys!)
                walk_and_apply_resource_tree(root_el.Resources(), apply_dict, false, 0);
            }
            try {
                root_el.RequestedTheme(bounce_theme);
                root_el.RequestedTheme(target_theme);
            } catch (...) {}
        }

        if (!root_el) {
            theme_applied = true;
            apply_visual_effects_on_ui_thread();
            return;
        }

        hook_content_frame_navigation(root_el);

        // 3. Walk live WinUI 3 shell visual tree cleanly without touching nav-item or button internals.
        struct WalkItem {
            mux::DependencyObject obj;
            int depth;
            bool in_sidebar;
            bool in_transport;
            bool in_nav_item;
        };
        std::vector<WalkItem> stack;
        stack.push_back({root_el, 0, false, false, false});
        int visited = 0;
        int styled_count = 0;

        const mux::CornerRadius lcd_cr{prof.lcd_corner_radius, prof.lcd_corner_radius, prof.lcd_corner_radius, prof.lcd_corner_radius};
        const mux::Thickness pane_border{0.0, 0.0, prof.pane_border_width, 0.0};
        const mux::Thickness lcd_border{0.0, 0.0, 0.0, 0.0};

        while (!stack.empty() && visited < 3000) {
            const auto item = stack.back();
            stack.pop_back();
            ++visited;

            std::string name;
            if (auto fe = item.obj.try_as<mux::FrameworkElement>()) {
                name = wide_to_utf8(fe.Name());
            }
            const std::string type_name = wide_to_utf8(winrt::get_class_name(item.obj));

            if (name == "Titlebar" || name == "DraggableTitlebarRegion" ||
                name == "CaptionButtonsOcclusionBorder" || name == "LightDismissLayer" ||
                name == "Frost" || is_betteram_injected_name(name)) {
                continue;
            }
            if (name == "ContentFrame") {
                if (is_backdrop_transparent) {
                    if (auto cf_ctrl = item.obj.try_as<muxc::Control>()) {
                        main_saved.saved_controls.push_back({winrt::make_weak(cf_ctrl), cf_ctrl.Background(), cf_ctrl.Foreground(), cf_ctrl.CornerRadius()});
                        cf_ctrl.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                        ++styled_count;
                    }
                }
                continue;
            }
            if (is_backdrop_transparent && contains_icase(type_name, "BackDrop")) {
                if (auto fe = item.obj.try_as<mux::FrameworkElement>(); fe && fe.Opacity() > 0.05) {
                    main_saved.saved_opacities.push_back({winrt::make_weak(fe), fe.Opacity()});
                    fe.Opacity(0.0);
                    ++styled_count;
                }
                if (auto bd_ctrl = item.obj.try_as<muxc::Control>()) {
                    main_saved.saved_controls.push_back({winrt::make_weak(bd_ctrl), bd_ctrl.Background(), bd_ctrl.Foreground(), bd_ctrl.CornerRadius()});
                    bd_ctrl.Background(br_canvas);
                    ++styled_count;
                }
                continue;
            }

            const bool next_sidebar = item.in_sidebar || (name == "PaneRoot" || name == "PaneContentGrid");
            const bool next_transport = item.in_transport || (name == "TransportBar");
            const bool is_nvi = contains_icase(type_name, "NavigationViewItem") && !contains_icase(type_name, "Separator");
            const bool next_nav_item = item.in_nav_item || is_nvi;

            if (auto panel = item.obj.try_as<muxc::Panel>()) {
                if (name == "PageRoot") {
                    main_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                    panel.Background(br_page_root);
                    ++styled_count;
                } else if (!next_sidebar && !next_transport && !next_nav_item &&
                           (name == "ContentRoot" || name == "ContentGrid" ||
                            (is_backdrop_transparent && is_neutral_stock_brush(panel.Background())))) {
                    main_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                    panel.Background(br_canvas);
                    ++styled_count;
                } else if (name == "PaneRoot" || name == "PaneContentGrid" || name == "TransportBar") {
                    main_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                    if (name == "PaneContentGrid") {
                        // Always transparent so #PaneRoot's material surface (and Cover Art / Cosy layouts) shines through!
                        panel.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                    } else if (name == "PaneRoot") {
                        panel.Background(br_sidebar_pane);
                    } else {
                        panel.Background(br_surface);
                    }
                    ++styled_count;
                } else if (name == "LCD") {
                    main_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                    panel.Background(br_lcd);
                    ++styled_count;
                } else if (name == "ThumbnailHoverGrid" ||
                           (next_transport && contains_icase(type_name, "HoverGrid"))) {
                    main_saved.saved_panels.push_back({winrt::make_weak(panel), panel.Background()});
                    panel.Background(br_surface);
                    ++styled_count;
                    std::vector<mux::DependencyObject> tstack{panel};
                    int tseen = 0;
                    while (!tstack.empty() && tseen < 40) {
                        auto cur = tstack.back(); tstack.pop_back(); ++tseen;
                        if (cur != panel) {
                            if (auto gp = cur.try_as<muxc::Panel>()) {
                                if (is_neutral_stock_brush(gp.Background())) {
                                    main_saved.saved_panels.push_back({winrt::make_weak(gp), gp.Background()});
                                    gp.Background(br_surface);
                                    ++styled_count;
                                }
                            } else if (auto gb = cur.try_as<muxc::Border>()) {
                                if (is_neutral_stock_brush(gb.Background())) {
                                    main_saved.saved_borders.push_back({winrt::make_weak(gb), gb.Background(), gb.BorderBrush(), gb.BorderThickness(), gb.CornerRadius()});
                                    gb.Background(br_surface);
                                    ++styled_count;
                                }
                            } else if (auto rect = cur.try_as<mux::Shapes::Rectangle>()) {
                                if (is_neutral_stock_brush(rect.Fill())) {
                                    try {
                                        main_saved.saved_shape_fills.push_back({winrt::make_weak(rect.as<mux::Shapes::Shape>()), rect.Fill()});
                                        rect.Fill(br_surface);
                                        ++styled_count;
                                    } catch (...) {}
                                }
                            }
                        }
                        const int tc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                        for (int i = 0; i < tc && i < 16; ++i) {
                            if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) tstack.push_back(ch);
                        }
                    }
                }
            } else if (auto border = item.obj.try_as<muxc::Border>()) {
                if (is_backdrop_transparent &&
                    (name == "SidebarTintPanel" || name == "SidebarUntintedPanel")) {
                    main_saved.saved_borders.push_back({
                        winrt::make_weak(border),
                        border.Background(),
                        border.BorderBrush(),
                        border.BorderThickness(),
                        border.CornerRadius(),
                    });
                    border.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                    ++styled_count;
                } else if (contains_icase(name, "LCD")) {
                    main_saved.saved_borders.push_back({
                        winrt::make_weak(border),
                        border.Background(),
                        border.BorderBrush(),
                        border.BorderThickness(),
                        border.CornerRadius(),
                    });
                    border.Background(br_lcd);
                    if (hairline) border.BorderBrush(br_hairline);
                    border.BorderThickness(lcd_border);
                    border.CornerRadius(lcd_cr);
                    ++styled_count;
                } else if (name == "BorderElement") {
                    main_saved.saved_borders.push_back({
                        winrt::make_weak(border),
                        border.Background(),
                        border.BorderBrush(),
                        border.BorderThickness(),
                        border.CornerRadius(),
                    });
                    border.Background(item.in_sidebar ? br_sidebar_search : br_elevated);
                    if (hairline || is_liquid_glass) border.BorderBrush(br_hairline);
                    border.BorderThickness(lcd_border);
                    const double be_r = item.in_sidebar ? search_r : (is_liquid_glass ? 16.0 : prof.card_radius);
                    border.CornerRadius(mux::CornerRadius{be_r, be_r, be_r, be_r});
                    ++styled_count;
                } else if (name == "PaneBorder") {
                    main_saved.saved_borders.push_back({
                        winrt::make_weak(border),
                        border.Background(),
                        border.BorderBrush(),
                        border.BorderThickness(),
                        border.CornerRadius(),
                    });
                    if (sidebar_borderless) {
                        border.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    } else {
                        border.BorderBrush(br_sidebar_seam);
                        border.BorderThickness(pane_border);
                    }
                    ++styled_count;
                } else if (is_backdrop_transparent && !next_transport && !next_nav_item &&
                           (name.empty() || name == "ContentBorder" || name == "Root") &&
                           (is_neutral_stock_brush(border.Background()) || is_neutral_stock_brush(border.BorderBrush()))) {
                    main_saved.saved_borders.push_back({
                        winrt::make_weak(border),
                        border.Background(),
                        border.BorderBrush(),
                        border.BorderThickness(),
                        border.CornerRadius(),
                    });
                    if (is_neutral_stock_brush(border.Background())) {
                        border.Background(br_canvas);
                    }
                    if (is_neutral_stock_brush(border.BorderBrush())) {
                        border.BorderBrush(br_canvas);
                    }
                    ++styled_count;
                }
            } else if (auto cp = item.obj.try_as<muxc::ContentPresenter>()) {
                if (is_backdrop_transparent && !next_sidebar && !next_transport && !next_nav_item &&
                    is_neutral_stock_brush(cp.Background())) {
                    main_saved.saved_content_presenters.push_back({winrt::make_weak(cp), cp.Background()});
                    cp.Background(br_canvas);
                    ++styled_count;
                }
            } else if (auto tb = item.obj.try_as<muxc::TextBlock>()) {
                const bool is_heading =
                    (name == "PageHeaderTitle" || name == "AppName" ||
                     contains_icase(name, "SectionHeader") || contains_icase(name, "ShelfTitle"));
                const bool is_counter =
                    (!prof.counter_font.empty() &&
                     (contains_icase(name, "Duration") || contains_icase(name, "Time") || contains_icase(name, "Elapsed")));
                const bool is_subtitle =
                    (contains_icase(name, "Artist") || contains_icase(name, "Subtitle") || contains_icase(name, "AlbumName"));

                if (is_heading) {
                    main_saved.saved_texts.push_back({winrt::make_weak(tb), tb.Foreground(), tb.FontFamily()});
                    tb.Foreground(br_ink_primary);
                    if (!prof.title_font.empty()) {
                        tb.FontFamily(muxm::FontFamily(winrt::hstring(prof.title_font)));
                    }
                    ++styled_count;
                } else if (is_counter) {
                    main_saved.saved_texts.push_back({winrt::make_weak(tb), tb.Foreground(), tb.FontFamily()});
                    tb.Foreground(br_accent);
                    tb.FontFamily(muxm::FontFamily(winrt::hstring(prof.counter_font)));
                    ++styled_count;
                } else if (is_subtitle) {
                    main_saved.saved_texts.push_back({winrt::make_weak(tb), tb.Foreground(), tb.FontFamily()});
                    tb.Foreground(br_ink_secondary);
                    ++styled_count;
                }
            } else if (auto ctrl = item.obj.try_as<muxc::Control>()) {
                if (is_backdrop_transparent &&
                    (contains_icase(type_name, "MainPage") ||
                     name == "MainSidebar" || name == "NavView" || name == "RootSplitView" ||
                     name == "ContentSplitView" || contains_icase(type_name, "SplitView"))) {
                    main_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), nullptr, ctrl.CornerRadius(), true, false, false, false});
                    ctrl.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                    ++styled_count;
                } else if (item.in_sidebar && contains_icase(type_name, "NavigationViewItemPresenter")) {
                    // ONLY touch CornerRadius — never write Background or Foreground on restore or WinUI's
                    // {ThemeResource NavigationViewItemForeground/BackgroundSelected} binding gets frozen!
                    const bool had_local_r =
                        (ctrl.ReadLocalValue(muxc::Control::CornerRadiusProperty()) != mux::DependencyProperty::UnsetValue());
                    main_saved.saved_controls.push_back({
                        winrt::make_weak(ctrl), nullptr, nullptr, ctrl.CornerRadius(), false, false, true, !had_local_r
                    });
                    ctrl.CornerRadius(mux::CornerRadius{nav_item_r, nav_item_r, nav_item_r, nav_item_r});
                    ++styled_count;
                } else if (name == "LCD" || contains_icase(type_name, "NowPlayingControl")) {
                    main_saved.saved_controls.push_back({winrt::make_weak(ctrl), ctrl.Background(), nullptr, ctrl.CornerRadius(), true, false, true, false});
                    ctrl.Background(br_lcd);
                    ctrl.CornerRadius(lcd_cr);
                    ++styled_count;
                } else if (accent && (name == "TransportControl" || contains_icase(type_name, "TransportControl") ||
                                      name == "ShuffleButton" || name == "RepeatButton" || name == "LyricsToggleButton" ||
                                      (item.in_transport && ctrl.try_as<muxc::Primitives::ToggleButton>() != nullptr))) {
                    try {
                        walk_and_apply_resource_tree(ctrl.Resources(), apply_dict, false, 0);
                        const auto acc_l1 = lighten_rgb(accent->rgba, 0.14f);
                        const auto acc_d1 = scale_rgb(accent->rgba, 0.86f);
                        const bool is_dot_toggle = (name == "ShuffleButton" || name == "RepeatButton");
                        const betteram::core::Rgba8 kClear{0, 0, 0, 0};
                        const betteram::core::Rgba8 kNeutralHover = is_light_scheme
                            ? betteram::core::Rgba8{0, 0, 0, 18}
                            : betteram::core::Rgba8{255, 255, 255, 22};
                        const betteram::core::Rgba8 kNeutralPress = is_light_scheme
                            ? betteram::core::Rgba8{0, 0, 0, 28}
                            : betteram::core::Rgba8{255, 255, 255, 34};
                        // ShuffleButton & RepeatButton already have an active dot indicator underneath:
                        // keep their Checked background transparent (and hover neutral) with zero colored box!
                        const auto acc_bg_checked = is_dot_toggle ? kClear : with_alpha(accent->rgba, 44);
                        const auto acc_bg_hover = is_dot_toggle ? kNeutralHover : with_alpha(acc_l1, 66);
                        const auto acc_bg_press = is_dot_toggle ? kNeutralPress : with_alpha(acc_d1, 36);
                        const bool is_icon_toggle =
                            (name == "LyricsToggleButton") ||
                            (item.in_transport &&
                             !is_dot_toggle &&
                             ctrl.try_as<muxc::Primitives::ToggleButton>() != nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ButtonAccentTextFillColorPrimaryBrush", accent->rgba, true, nullptr);
                        if (is_icon_toggle) {
                            set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                                   L"AccentFillColorDefaultBrush", acc_bg_checked, true, nullptr);
                            set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                                   L"AccentFillColorSecondaryBrush", acc_bg_hover, true, nullptr);
                            set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                                   L"AccentFillColorTertiaryBrush", acc_bg_press, true, nullptr);
                        }
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonBackgroundChecked", acc_bg_checked, true, nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonBackgroundCheckedPointerOver", acc_bg_hover, true, nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonBackgroundCheckedPressed", acc_bg_press, true, nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonBorderBrushChecked", kClear, true, nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonBorderBrushCheckedPointerOver", kClear, true, nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonBorderBrushCheckedPressed", kClear, true, nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonForegroundChecked", accent->rgba, true, nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonForegroundCheckedPointerOver", acc_l1, true, nullptr);
                        set_app_resource_brush(main_saved.saved_dict_entries, ctrl.Resources(),
                                               L"ToggleButtonForegroundCheckedPressed", acc_d1, true, nullptr);
                        // Give LyricsToggleButton & sibling transport ToggleButtons generous horizontal
                        // padding & centered content so the speech-bubble glyph never clips on the right edge.
                        if (is_icon_toggle) {
                            ctrl.Padding(mux::Thickness{6.0, 4.0, 6.0, 4.0});
                            ctrl.MinWidth(36.0);
                            ctrl.MinHeight(32.0);
                            ctrl.CornerRadius(mux::CornerRadius{6.0, 6.0, 6.0, 6.0});
                            ctrl.HorizontalContentAlignment(mux::HorizontalAlignment::Center);
                            ctrl.VerticalContentAlignment(mux::VerticalAlignment::Center);
                        }
                        main_saved.theme_refresh_targets.push_back(winrt::make_weak(ctrl.as<mux::FrameworkElement>()));
                        ctrl.RequestedTheme(bounce_theme);
                        ctrl.RequestedTheme(target_theme);
                        // Re-sync ToggleButton Checked visual state so ShuffleButton's glyph immediately
                        // reflects the active theme accent (not stale white) without waiting for hover!
                        // Must bounce Normal -> Checked because GoToState("Checked") is a no-op if already "Checked".
                        if (is_dot_toggle) {
                            if (auto tbtn = ctrl.try_as<muxc::Primitives::ToggleButton>()) {
                                const auto chk = tbtn.IsChecked();
                                if (chk && chk.GetBoolean()) {
                                    mux::VisualStateManager::GoToState(ctrl, L"Normal", false);
                                    mux::VisualStateManager::GoToState(ctrl, L"Checked", false);
                                }
                            }
                        }
                        ++styled_count;
                    } catch (...) {}
                }
            } else if (item.in_sidebar && name == "SeparatorLine") {
                if (auto shape = item.obj.try_as<mux::Shapes::Shape>()) {
                    try {
                        main_saved.saved_shape_fills.push_back({winrt::make_weak(shape), shape.Fill()});
                        shape.Fill(br_sidebar_divider);
                        ++styled_count;
                    } catch (...) {}
                }
            } else if (accent && (name == "ShuffleButtonDot" || name == "RepeatButtonDot")) {
                if (auto shape = item.obj.try_as<mux::Shapes::Shape>()) {
                    try {
                        if (auto sb = shape.Fill().try_as<muxm::SolidColorBrush>()) {
                            main_saved.saved_brush_colors.push_back({winrt::make_weak(sb), sb.Color()});
                            sb.Color(to_winrt_color(accent->rgba));
                            ++styled_count;
                        }
                    } catch (...) {}
                }
            }

            const int child_count = muxm::VisualTreeHelper::GetChildrenCount(item.obj);
            if (child_count > 0 && child_count <= 64 && item.depth < 24) {
                for (int i = child_count - 1; i >= 0; --i) {
                    if (auto ch = muxm::VisualTreeHelper::GetChild(item.obj, i)) {
                        stack.push_back({ch, item.depth + 1, next_sidebar, next_transport, next_nav_item});
                    }
                }
            }
        }

        // 4. Style the live inner page inside Frame#ContentFrame (Home, Playlists, Albums, Songs, Artists)!
        style_content_frame_page(snap);

        theme_applied = true;
        if (exchange_ui) {
            exchange_ui->apply_theme_snapshot(snap);
        }

        // 5. Re-apply active Visual Effects (including MiniPlayer live-theming!) cleanly on top of the new theme!
        apply_visual_effects_on_ui_thread();

        // 6. If the Cinema Visualizer or BetterAM Sing Pro Popover is currently open, refresh its palette seamlessly!
        if (visualizer_open.load(std::memory_order_acquire)) {
            build_visualizer_on_ui_thread(visualizer_mode.load(std::memory_order_acquire));
        }
        if (sing_popover_open.load(std::memory_order_acquire)) {
            build_sing_popover_on_ui_thread();
        }

        has_last_applied_palette = true;
        last_applied_canvas = next_canvas_anim;
        last_applied_accent = next_accent_anim;
        last_applied_was_glass = next_is_glass_anim;
        start_theme_transition_clock_on_ui_thread();

        log("Applied theme '" + snap->theme_id + "' (" +
            (snap->scheme == betteram::core::ColorScheme::Light ? "Light" : "Dark") +
            ", rev=" + std::to_string(snap->revision) +
            ") — visited " + std::to_string(visited) +
            " shell nodes, styled " + std::to_string(styled_count) + " shell surfaces.");
    }

    // -------------------------------------------------------------------------
    // Live Seek, A-B Loop Execution (600ms Debounce), & Transport Actions
    // -------------------------------------------------------------------------

    muxc::Primitives::RangeBase find_lcd_scrubber_range_base(const mux::DependencyObject& root_dep) {
        if (!root_dep) return nullptr;
        try {
            mux::FrameworkElement scrubber_fe{nullptr};
            if (auto lcd_g = find_lcd_inner_grid(root_dep, 2200)) {
                scrubber_fe = find_named_element(lcd_g, L"LCDScrubber", 160);
            }
            if (!scrubber_fe) {
                scrubber_fe = find_named_element(root_dep, L"LCDScrubber", 2200);
            }
            if (scrubber_fe) {
                if (auto rb = scrubber_fe.try_as<muxc::Primitives::RangeBase>()) {
                    return rb;
                }
                std::vector<mux::DependencyObject> st{scrubber_fe};
                int seen = 0;
                while (!st.empty() && seen < 40) {
                    auto cur = st.back();
                    st.pop_back();
                    ++seen;
                    if (auto rb = cur.try_as<muxc::Primitives::RangeBase>()) {
                        return rb;
                    }
                    const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                    for (int i = cc - 1; i >= 0 && i < 16; --i) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) {
                            st.push_back(ch);
                        }
                    }
                }
            }
            // Fallback: locate the playback Slider inside Grid#LCD
            if (auto lcd_g = find_lcd_inner_grid(root_dep, 2200)) {
                std::vector<mux::DependencyObject> st{lcd_g};
                int seen = 0;
                while (!st.empty() && seen < 140) {
                    auto cur = st.back();
                    st.pop_back();
                    ++seen;
                    if (auto sl = cur.try_as<muxc::Slider>()) {
                        const double mx = sl.Maximum();
                        if (std::isfinite(mx) && mx > 0.0) {
                            return sl.as<muxc::Primitives::RangeBase>();
                        }
                    }
                    const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                    for (int i = cc - 1; i >= 0 && i < 24; --i) {
                        if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) {
                            st.push_back(ch);
                        }
                    }
                }
            }
        } catch (...) {}
        return nullptr;
    }

    double read_live_position_seconds_on_ui_thread() {
        if (main_window) {
            try {
                if (auto root_dep = main_window.Content().try_as<mux::DependencyObject>()) {
                    if (auto rb = find_lcd_scrubber_range_base(root_dep)) {
                        const double mn = rb.Minimum();
                        const double mx = rb.Maximum();
                        const double val = rb.Value();
                        if (std::isfinite(mn) && std::isfinite(mx) && std::isfinite(val) && mx > mn) {
                            const double dur = resolve_live_track_duration_sec();
                            if (mx <= 1.5 && dur > 1.0) {
                                return std::clamp((val - mn) / (mx - mn), 0.0, 1.0) * dur;
                            }
                            if (dur > 1.0 && mx > dur * 500.0) {
                                return std::max(0.0, val / 1000.0);
                            }
                            return std::max(0.0, val);
                        }
                    }
                }
            } catch (...) {}
        }
        ensure_audio_shm_open();
        if (const auto* s = audio_shm.get()) {
            const float shm_pos = s->current_track_position_sec.load(std::memory_order_relaxed);
            if (std::isfinite(shm_pos) && shm_pos >= 0.0f) {
                return static_cast<double>(shm_pos);
            }
        }
        std::scoped_lock lk(playback_mu);
        return std::max(0.0, latest_playback.position_sec);
    }

    void seek_to_seconds_on_ui_thread(double target_sec) {
        if (!main_window || !std::isfinite(target_sec)) return;
        target_sec = std::max(0.0, target_sec);
        try {
            auto root_dep = main_window.Content().try_as<mux::DependencyObject>();
            if (!root_dep) return;
            auto rb = find_lcd_scrubber_range_base(root_dep);
            if (!rb) {
                log("seek_to_seconds: #LCDScrubber RangeBase not found.");
                return;
            }
            const double mn = rb.Minimum();
            const double mx = rb.Maximum();
            if (!std::isfinite(mn) || !std::isfinite(mx) || mx <= mn) {
                return;
            }
            const double dur = resolve_live_track_duration_sec();
            double slider_target = target_sec;
            if (mx <= 1.5 && dur > 1.0) {
                slider_target = mn + std::clamp(target_sec / dur, 0.0, 1.0) * (mx - mn);
            } else if (dur > 1.0 && mx > dur * 500.0) {
                slider_target = std::clamp(target_sec * 1000.0, mn, mx);
            } else {
                slider_target = std::clamp(target_sec, mn, mx);
            }

            bool invoked_via_uia = false;
            try {
                if (auto peer = muxap::FrameworkElementAutomationPeer::CreatePeerForElement(rb)) {
                    if (auto pat = peer.GetPattern(muxap::PatternInterface::RangeValue)) {
                        if (auto rvp = pat.try_as<muxapr::IRangeValueProvider>()) {
                            if (!rvp.IsReadOnly()) {
                                rvp.SetValue(slider_target);
                                invoked_via_uia = true;
                            }
                        }
                    }
                }
            } catch (...) {}

            if (!invoked_via_uia) {
                rb.Value(slider_target);
            }
        } catch (const winrt::hresult_error& ex) {
            log("seek_to_seconds hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {}
    }

    void check_ab_loop_on_ui_thread() {
        bool active = false;
        double a_sec = 0.0;
        double b_sec = 0.0;
        std::uint64_t last_seek = 0u;
        {
            std::scoped_lock lk(ab_mu);
            active = ab_loop_active;
            a_sec = ab_loop_a_sec;
            b_sec = ab_loop_b_sec;
            last_seek = ab_last_seek_tick_ms;
        }
        if (!active || !std::isfinite(a_sec) || !std::isfinite(b_sec) || a_sec < 0.0 || !(a_sec < b_sec)) {
            if (ab_loop_timer) {
                try { ab_loop_timer.Stop(); } catch (...) {}
            }
            return;
        }
        const std::uint64_t now_ms = GetTickCount64();
        if (last_seek > 0u && now_ms >= last_seek && (now_ms - last_seek) < 600u) {
            return; // 600ms debounce so A-B loop never rapid-fires!
        }
        if (!is_audio_playing_now()) {
            return;
        }
        const double pos_sec = read_live_position_seconds_on_ui_thread();
        if (std::isfinite(pos_sec) && pos_sec >= b_sec) {
            {
                std::scoped_lock lk(ab_mu);
                ab_last_seek_tick_ms = now_ms;
            }
            seek_to_seconds_on_ui_thread(a_sec);
        }
    }

    void set_ab_loop_on_ui_thread(bool active, double a_sec, double b_sec) {
        const bool valid = active &&
                           std::isfinite(a_sec) &&
                           std::isfinite(b_sec) &&
                           a_sec >= 0.0 &&
                           a_sec < b_sec;
        {
            std::scoped_lock lk(ab_mu);
            ab_loop_active = valid;
            ab_loop_a_sec = valid ? a_sec : 0.0;
            ab_loop_b_sec = valid ? b_sec : 0.0;
            ab_last_seek_tick_ms = 0u;
        }

        ensure_audio_shm_open();
        if (auto* s = audio_shm.get()) {
            s->ab_loop_active.store(valid ? std::uint8_t{1} : std::uint8_t{0}, std::memory_order_release);
            s->ab_loop_a_sec.store(valid ? static_cast<float>(a_sec) : 0.0f, std::memory_order_release);
            s->ab_loop_b_sec.store(valid ? static_cast<float>(b_sec) : 0.0f, std::memory_order_release);
        }

        if (!valid) {
            if (ab_loop_timer) {
                try { ab_loop_timer.Stop(); } catch (...) {}
            }
            return;
        }

        if (dispatcher && !ab_loop_timer) {
            ab_loop_timer = dispatcher.CreateTimer();
            ab_loop_timer.Interval(std::chrono::milliseconds(150));
            ab_loop_timer.IsRepeating(true);
            auto alive_ref = alive;
            ab_loop_timer.Tick([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try {
                    check_ab_loop_on_ui_thread();
                } catch (...) {}
            });
        }
        if (ab_loop_timer) {
            try { ab_loop_timer.Start(); } catch (...) {}
        }
    }

    bool invoke_button_element_on_ui_thread(const mux::FrameworkElement& target_fe) {
        if (!target_fe) return false;
        auto try_invoke_single = [](const mux::UIElement& el) -> bool {
            if (!el) return false;
            try {
                if (auto peer = muxap::FrameworkElementAutomationPeer::CreatePeerForElement(el)) {
                    if (auto pat = peer.GetPattern(muxap::PatternInterface::Invoke)) {
                        if (auto inv = pat.try_as<muxapr::IInvokeProvider>()) {
                            inv.Invoke();
                            return true;
                        }
                    }
                    if (auto inv = peer.try_as<muxapr::IInvokeProvider>()) {
                        inv.Invoke();
                        return true;
                    }
                }
            } catch (...) {}
            try {
                if (auto btn = el.try_as<muxc::Button>()) {
                    muxap::ButtonAutomationPeer peer(btn);
                    peer.Invoke();
                    return true;
                }
            } catch (...) {}
            return false;
        };

        if (try_invoke_single(target_fe)) {
            return true;
        }
        // Fallback: if the named element wraps an inner Button, invoke that Button cleanly.
        try {
            std::vector<mux::DependencyObject> st{target_fe};
            int seen = 0;
            while (!st.empty() && seen < 24) {
                auto cur = st.back();
                st.pop_back();
                ++seen;
                if (auto btn = cur.try_as<muxc::Button>()) {
                    if (try_invoke_single(btn)) {
                        return true;
                    }
                }
                const int cc = muxm::VisualTreeHelper::GetChildrenCount(cur);
                for (int i = cc - 1; i >= 0 && i < 12; --i) {
                    if (auto ch = muxm::VisualTreeHelper::GetChild(cur, i)) {
                        st.push_back(ch);
                    }
                }
            }
        } catch (...) {}
        return false;
    }

    void trigger_transport_action_on_ui_thread(std::uint32_t action_code) {
        if (!main_window) return;
        const wchar_t* target_name = nullptr;
        switch (action_code) {
        case kTransportActionPlayPause:
            target_name = L"TransportControl_PlayPauseStop";
            break;
        case kTransportActionNext:
            target_name = L"TransportControl_Next";
            break;
        case kTransportActionPrevious:
            target_name = L"TransportControl_Previous";
            break;
        default:
            return;
        }
        try {
            auto root_dep = main_window.Content().try_as<mux::DependencyObject>();
            if (!root_dep) return;
            auto btn_fe = find_named_element(root_dep, target_name, 2200);
            if (!btn_fe) {
                log("trigger_transport_action: element not found for code=" + std::to_string(action_code));
                return;
            }
            if (!invoke_button_element_on_ui_thread(btn_fe)) {
                log("trigger_transport_action: Automation Invoke failed for code=" + std::to_string(action_code));
            }
        } catch (const winrt::hresult_error& ex) {
            log("trigger_transport_action hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {}
    }

    // -------------------------------------------------------------------------
    // Live Toast Notification Banner (#BETTERAM_ToastBanner, ZIndex=180)
    // -------------------------------------------------------------------------

    void hide_toast_on_ui_thread() {
        if (toast_timer) {
            try { toast_timer.Stop(); } catch (...) {}
        }
        if (auto host = toast_host_grid.get()) {
            remove_named_children_from_panel(host, L"BETTERAM_ToastBanner");
        }
        if (auto root_grid = find_main_window_root_grid(main_window)) {
            remove_named_children_from_panel(root_grid, L"BETTERAM_ToastBanner");
        }
        toast_host_grid = nullptr;
        toast_banner = nullptr;
        toast_dot = nullptr;
        toast_title_txt = nullptr;
        toast_sub_txt = nullptr;
    }

    void show_toast_on_ui_thread(const std::string& title, const std::string& subtitle, int duration_ms) {
        if (!main_window) return;
        const int clamped_ms = std::clamp(duration_ms, 800, 15000);
        auto host = find_main_window_root_grid(main_window);
        if (!host) return;

        const EffectivePalette pal = resolve_effective_palette();
        const std::wstring w_title = utf8_to_wide(title.empty() ? "BetterAM" : title);
        const std::wstring w_sub = utf8_to_wide(subtitle);

        try {
            auto existing_banner = toast_banner.get();
            auto existing_host = toast_host_grid.get();
            if (existing_banner && existing_host && winrt::get_abi(existing_host) == winrt::get_abi(host)) {
                existing_banner.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.elevated, 244))));
                existing_banner.BorderBrush(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.accent, 215))));
                if (auto dot = toast_dot.get()) {
                    dot.Background(muxm::SolidColorBrush(to_winrt_color(pal.accent)));
                }
                if (auto tt = toast_title_txt.get()) {
                    tt.Text(w_title);
                    tt.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                }
                if (auto st = toast_sub_txt.get()) {
                    st.Text(w_sub);
                    st.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
                    st.Visibility(w_sub.empty() ? mux::Visibility::Collapsed : mux::Visibility::Visible);
                }
            } else {
                hide_toast_on_ui_thread();

                muxc::Border banner;
                banner.Name(L"BETTERAM_ToastBanner");
                banner.IsHitTestVisible(false);
                banner.HorizontalAlignment(mux::HorizontalAlignment::Right);
                banner.VerticalAlignment(mux::VerticalAlignment::Top);
                banner.Margin(mux::Thickness{16.0, active_fx.playbar_position == 0u ? 68.0 : 42.0, 18.0, 0.0});
                banner.Padding(mux::Thickness{15.0, 9.0, 17.0, 9.0});
                banner.MaxWidth(520.0);
                banner.CornerRadius(mux::CornerRadius{16.0, 16.0, 16.0, 16.0});
                banner.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.elevated, 246))));
                banner.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});

                muxc::StackPanel row;
                row.Orientation(muxc::Orientation::Horizontal);
                row.Spacing(10.0);
                row.VerticalAlignment(mux::VerticalAlignment::Center);

                muxc::Border dot;
                dot.Width(8.0);
                dot.Height(8.0);
                dot.CornerRadius(mux::CornerRadius{4.0, 4.0, 4.0, 4.0});
                dot.VerticalAlignment(mux::VerticalAlignment::Center);
                dot.Background(muxm::SolidColorBrush(to_winrt_color(pal.accent)));

                muxc::StackPanel text_col;
                text_col.Orientation(muxc::Orientation::Vertical);
                text_col.Spacing(1.0);
                text_col.VerticalAlignment(mux::VerticalAlignment::Center);

                muxc::TextBlock title_tb;
                title_tb.Text(w_title);
                title_tb.FontSize(12.5);
                title_tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                title_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                title_tb.TextTrimming(mux::TextTrimming::CharacterEllipsis);
                title_tb.MaxLines(1);

                muxc::TextBlock sub_tb;
                sub_tb.Text(w_sub);
                sub_tb.FontSize(11.0);
                sub_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
                sub_tb.TextTrimming(mux::TextTrimming::CharacterEllipsis);
                sub_tb.MaxLines(1);
                sub_tb.Visibility(w_sub.empty() ? mux::Visibility::Collapsed : mux::Visibility::Visible);

                text_col.Children().Append(title_tb);
                text_col.Children().Append(sub_tb);
                row.Children().Append(dot);
                row.Children().Append(text_col);
                banner.Child(row);

                span_all_grid_cells(host, banner);
                muxc::Canvas::SetZIndex(banner, 180);
                host.Children().Append(banner);

                toast_host_grid = winrt::make_weak(host);
                toast_banner = winrt::make_weak(banner);
                toast_dot = winrt::make_weak(dot);
                toast_title_txt = winrt::make_weak(title_tb);
                toast_sub_txt = winrt::make_weak(sub_tb);
            }

            if (dispatcher) {
                if (!toast_timer) {
                    toast_timer = dispatcher.CreateTimer();
                    toast_timer.IsRepeating(false);
                    auto alive_ref = alive;
                    toast_timer.Tick([this, alive_ref](auto const&, auto const&) {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        try {
                            hide_toast_on_ui_thread();
                        } catch (...) {}
                    });
                }
                toast_timer.Stop();
                toast_timer.Interval(std::chrono::milliseconds(clamped_ms));
                toast_timer.Start();
            }
        } catch (const winrt::hresult_error& ex) {
            log("show_toast hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {}
    }

    // -------------------------------------------------------------------------
    // Full-Screen Beat-Reactive Cinema Visualizer (#BETTERAM_CinemaVisualizer, ZIndex=150)
    // -------------------------------------------------------------------------

    void clear_visualizer_refs() {
        viz_host_grid = nullptr;
        if (viz_ui) {
            viz_ui->clear();
            viz_ui.reset();
        }
    }

    void teardown_visualizer_on_ui_thread() {
        if (viz_timer) {
            try { viz_timer.Stop(); } catch (...) {}
        }
        if (viz_esc_hooked) {
            if (auto target = viz_esc_target.get()) {
                try { target.PreviewKeyDown(viz_esc_token); } catch (...) {}
            }
            viz_esc_hooked = false;
            viz_esc_token = {};
            viz_esc_target = nullptr;
        }
        if (auto host = viz_host_grid.get()) {
            remove_named_children_from_panel(host, L"BETTERAM_CinemaVisualizer");
        }
        if (auto root_grid = find_main_window_root_grid(main_window)) {
            remove_named_children_from_panel(root_grid, L"BETTERAM_CinemaVisualizer");
        }
        clear_visualizer_refs();
        visualizer_open.store(false, std::memory_order_release);

        ensure_audio_shm_open();
        if (auto* s = audio_shm.get()) {
            s->visualizer_enabled.store(std::uint8_t{0}, std::memory_order_release);
        }
    }

    void update_visualizer_mode_ui_on_ui_thread(std::uint8_t mode) {
        const std::uint8_t clamped = (mode <= 3u) ? mode : 0u;
        visualizer_mode.store(clamped, std::memory_order_release);

        ensure_audio_shm_open();
        if (auto* s = audio_shm.get()) {
            s->visualizer_mode.store(clamped, std::memory_order_release);
        }
        if (!viz_ui) return;

        const auto active_bg = wui::Color{38, 255, 255, 255};
        const auto inactive_bg = wui::Color{0, 0, 0, 0};
        const auto active_fg = wui::Color{255, 255, 255, 255};
        const auto inactive_fg = wui::Color{148, 232, 236, 245};

        for (std::size_t i = 0; i < 4u; ++i) {
            const bool selected = (i == static_cast<std::size_t>(clamped));
            if (i < viz_ui->mode_panels.size() && viz_ui->mode_panels[i]) {
                try {
                    viz_ui->mode_panels[i].Visibility(selected ? mux::Visibility::Visible : mux::Visibility::Collapsed);
                } catch (...) {}
            }
            if (i < viz_ui->mode_buttons.size() && viz_ui->mode_buttons[i]) {
                try {
                    auto& btn = viz_ui->mode_buttons[i];
                    btn.Background(muxm::SolidColorBrush(selected ? active_bg : inactive_bg));
                    btn.Foreground(muxm::SolidColorBrush(selected ? active_fg : inactive_fg));
                    btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                    btn.FontWeight(selected ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                            : winrt::Microsoft::UI::Text::FontWeights::Normal());
                } catch (...) {}
            }
        }
        if (viz_ui->footer_bar) {
            try {
                // Mode 1 (Radial Halo) already displays track title, artist, BPM & key inside its glowing center badge.
                viz_ui->footer_bar.Visibility(clamped == 1u ? mux::Visibility::Collapsed : mux::Visibility::Visible);
            } catch (...) {}
        }
        if (viz_ui->lyrics_sync_pill) {
            try {
                viz_ui->lyrics_sync_pill.Visibility(clamped == 3u ? mux::Visibility::Visible : mux::Visibility::Collapsed);
            } catch (...) {}
        }
    }

    static std::wstring format_sync_offset_label(double sec) {
        std::ostringstream oss;
        oss << "Sync ";
        if (std::abs(sec) < 0.005) {
            oss << "0.00s";
        } else {
            oss << (sec > 0.0 ? "+" : "") << std::fixed << std::setprecision(2) << sec << "s";
        }
        return utf8_to_wide(oss.str());
    }

    bool update_lyrics_cinema_from_live_clock_on_ui_thread() {
        if (!viz_ui) return false;
        LiveLyricQueryCallback qcb;
        {
            std::scoped_lock lk(viz_lyric_cb_mu);
            qcb = live_lyric_query_cb;
        }
        if (!qcb) return false;

        LiveLyricFrame frame{};
        try {
            frame = qcb();
        } catch (...) {
            return false;
        }

        if (viz_ui->lyrics_sync_label_txt) {
            try {
                const std::wstring ws = format_sync_offset_label(frame.sync_offset_sec);
                if (viz_ui->lyrics_sync_label_txt.Text() != ws) {
                    viz_ui->lyrics_sync_label_txt.Text(ws);
                }
            } catch (...) {}
        }

        if (!frame.has_lyrics) {
            if (viz_ui->lyrics_prog_track) {
                try { viz_ui->lyrics_prog_track.Visibility(mux::Visibility::Collapsed); } catch (...) {}
            }
            return false;
        }

        std::string show_cur = frame.current_line;
        std::string show_next = frame.next_line;
        const bool is_intro_header = show_cur.empty();
        if (is_intro_header) {
            std::string fallback_title;
            {
                std::scoped_lock lk(playback_mu);
                fallback_title = latest_playback.title;
            }
            show_cur = fallback_title.empty() ? "Lyrics Cinema" : ("\xE2\x99\xAA  " + fallback_title);
        }

        auto is_rtl_utf8 = [](std::string_view s) noexcept -> bool {
            std::size_t i = 0u;
            while (i < s.size()) {
                const auto b0 = static_cast<unsigned char>(s[i]);
                if (b0 < 0x80u) { ++i; continue; }
                std::uint32_t cp = 0u;
                if ((b0 & 0xE0u) == 0xC0u && i + 1u < s.size()) {
                    cp = ((b0 & 0x1Fu) << 6u) | (static_cast<unsigned char>(s[i + 1u]) & 0x3Fu);
                    i += 2u;
                } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < s.size()) {
                    cp = ((b0 & 0x0Fu) << 12u) |
                         ((static_cast<unsigned char>(s[i + 1u]) & 0x3Fu) << 6u) |
                         (static_cast<unsigned char>(s[i + 2u]) & 0x3Fu);
                    i += 3u;
                } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < s.size()) {
                    cp = ((b0 & 0x07u) << 18u) |
                         ((static_cast<unsigned char>(s[i + 1u]) & 0x3Fu) << 12u) |
                         ((static_cast<unsigned char>(s[i + 2u]) & 0x3Fu) << 6u) |
                         (static_cast<unsigned char>(s[i + 3u]) & 0x3Fu);
                    i += 4u;
                } else {
                    ++i;
                    continue;
                }
                if ((cp >= 0x0590u && cp <= 0x05FFu) ||
                    (cp >= 0x0600u && cp <= 0x06FFu) ||
                    (cp >= 0x0700u && cp <= 0x077Fu) ||
                    (cp >= 0x08A0u && cp <= 0x08FFu) ||
                    (cp >= 0xFB50u && cp <= 0xFDFFu) ||
                    (cp >= 0xFE70u && cp <= 0xFEFFu)) {
                    return true;
                }
            }
            return false;
        };

        const bool cur_rtl = is_rtl_utf8(show_cur);
        const bool next_rtl = is_rtl_utf8(show_next);

        try {
            if (viz_ui->lyrics_cur_txt) {
                const auto cur_flow = cur_rtl ? mux::FlowDirection::RightToLeft : mux::FlowDirection::LeftToRight;
                if (viz_ui->lyrics_cur_txt.FlowDirection() != cur_flow) {
                    viz_ui->lyrics_cur_txt.FlowDirection(cur_flow);
                }
                const std::wstring wc = utf8_to_wide(show_cur);
                if (viz_ui->lyrics_cur_txt.Text() != wc) {
                    viz_ui->lyrics_cur_txt.Text(wc);
                    if (!is_intro_header) {
                        viz_lyric_flip_boost = 1.0; // Crisp subtle entrance pop on actual lyric transitions only
                    }
                }
            }
            if (viz_ui->lyrics_next_txt) {
                const auto next_flow = next_rtl ? mux::FlowDirection::RightToLeft : mux::FlowDirection::LeftToRight;
                if (viz_ui->lyrics_next_txt.FlowDirection() != next_flow) {
                    viz_ui->lyrics_next_txt.FlowDirection(next_flow);
                }
                const std::wstring wn = utf8_to_wide(show_next);
                if (viz_ui->lyrics_next_txt.Text() != wn) {
                    viz_ui->lyrics_next_txt.Text(wn);
                }
                viz_ui->lyrics_next_txt.Visibility(wn.empty() ? mux::Visibility::Collapsed : mux::Visibility::Visible);
            }
            if (viz_ui->lyrics_prog_track && viz_ui->lyrics_prog_fill) {
                const bool show_prog = !frame.current_line.empty();
                viz_ui->lyrics_prog_track.Visibility(show_prog ? mux::Visibility::Visible : mux::Visibility::Collapsed);
                if (show_prog) {
                    const auto prog_align = cur_rtl ? mux::HorizontalAlignment::Right : mux::HorizontalAlignment::Left;
                    if (viz_ui->lyrics_prog_fill.HorizontalAlignment() != prog_align) {
                        viz_ui->lyrics_prog_fill.HorizontalAlignment(prog_align);
                    }
                    const double frac = std::clamp(frame.line_progress, 0.0, 1.0);
                    viz_ui->lyrics_prog_fill.Width(std::max(4.0, 340.0 * frac));
                }
            }
        } catch (...) {}
        return true;
    }

    void refresh_visualizer_metadata_on_ui_thread(float live_lufs, float live_bpm, const std::string& live_key,
                                                  std::uint32_t sr_hz, std::uint32_t bits) {
        LivePlaybackSnapshot snap{};
        {
            std::scoped_lock lk(playback_mu);
            snap = latest_playback;
        }
        const std::string title = snap.title.empty() ? "Better Apple Music" : snap.title;
        std::string subtitle = snap.artist;
        if (!snap.album.empty()) {
            if (!subtitle.empty()) subtitle += " \xC2\xB7 ";
            subtitle += snap.album;
        }
        if (subtitle.empty()) {
            subtitle = "Apple Music \xC2\xB7 Studio Visualizer";
        }

        const float effective_bpm = (live_bpm > 20.0f && live_bpm < 300.0f) ? live_bpm : snap.bpm;
        const std::string& effective_key = (!live_key.empty() && live_key != "Analyzing...") ? live_key : snap.key_label;

        std::ostringstream bpm_oss;
        if (effective_bpm > 20.0f && effective_bpm < 300.0f) {
            bpm_oss << static_cast<int>(std::lround(effective_bpm)) << " BPM";
        } else {
            bpm_oss << "-- BPM";
        }
        if (!effective_key.empty() && effective_key != "Analyzing...") {
            bpm_oss << " \xC2\xB7 " << effective_key;
        }
        const std::string bpm_key_str = bpm_oss.str();

        LivePlaybackSnapshot fmt_snap = snap;
        if (fmt_snap.sample_rate_hz == 0u && sr_hz > 0u) fmt_snap.sample_rate_hz = sr_hz;
        if (fmt_snap.bit_depth == 0u && bits > 0u) fmt_snap.bit_depth = bits;
        const std::string fmt_str = format_studio_audio_quality(fmt_snap);

        if (!viz_ui) return;
        try {
            const std::wstring wt = utf8_to_wide(title);
            const std::wstring ws = utf8_to_wide(subtitle);
            const std::wstring wf = utf8_to_wide(fmt_str);
            const std::wstring wb = utf8_to_wide(bpm_key_str);

            if (viz_ui->footer_title_txt && viz_ui->footer_title_txt.Text() != wt) viz_ui->footer_title_txt.Text(wt);
            if (viz_ui->footer_sub_txt && viz_ui->footer_sub_txt.Text() != ws) viz_ui->footer_sub_txt.Text(ws);
            if (viz_ui->footer_fmt_txt && viz_ui->footer_fmt_txt.Text() != wf) viz_ui->footer_fmt_txt.Text(wf);
            if (viz_ui->footer_bpm_txt && viz_ui->footer_bpm_txt.Text() != wb) viz_ui->footer_bpm_txt.Text(wb);

            if (viz_ui->radial_title_txt && viz_ui->radial_title_txt.Text() != wt) viz_ui->radial_title_txt.Text(wt);
            const std::wstring wa = utf8_to_wide(snap.artist.empty() ? "Apple Music" : snap.artist);
            if (viz_ui->radial_artist_txt && viz_ui->radial_artist_txt.Text() != wa) viz_ui->radial_artist_txt.Text(wa);
            if (viz_ui->radial_meta_txt && viz_ui->radial_meta_txt.Text() != wb) viz_ui->radial_meta_txt.Text(wb);

            if (viz_ui->scope_lufs_txt) {
                std::ostringstream lufs_oss;
                if (std::isfinite(live_lufs) && live_lufs > -69.0f && live_lufs <= 6.0f) {
                    lufs_oss << std::fixed << std::setprecision(1) << live_lufs << " LUFS";
                } else {
                    lufs_oss << "--.- LUFS";
                }
                const std::wstring wl = utf8_to_wide(lufs_oss.str());
                if (viz_ui->scope_lufs_txt.Text() != wl) viz_ui->scope_lufs_txt.Text(wl);
            }
            if (viz_ui->scope_bpm_txt && viz_ui->scope_bpm_txt.Text() != wb) viz_ui->scope_bpm_txt.Text(wb);
            if (viz_ui->scope_fmt_txt && viz_ui->scope_fmt_txt.Text() != wf) viz_ui->scope_fmt_txt.Text(wf);
        } catch (...) {}
    }

    void refresh_visualizer_lyrics_on_ui_thread(bool live_clock_already_handled = false) {
        std::string scraped_cur;
        std::string scraped_next;
        if (main_window) {
            try {
                if (auto root_dep = main_window.Content().try_as<mux::DependencyObject>()) {
                    scrape_live_lyrics_on_ui_thread(root_dep, scraped_cur, scraped_next);
                }
            } catch (...) {}
        }

        std::string fallback_title;
        {
            std::scoped_lock lk(playback_mu);
            if (!scraped_cur.empty()) {
                latest_playback.current_lyric_line = scraped_cur;
                latest_playback.next_lyric_line = scraped_next;
            }
            fallback_title = latest_playback.title;
        }

        // Single source of truth: whenever the 60 Hz CoreMedia hardware clock has loaded lyrics
        // (official Apple Music TTML or synced LRCLIB), never let the 5 Hz fallback overwrite
        // lyrics_cur_txt / lyrics_next_txt (prevents intro title flickering & stale line double-flips!).
        if (live_clock_already_handled || update_lyrics_cinema_from_live_clock_on_ui_thread()) {
            return;
        }

        std::string pushed_cur;
        std::string pushed_next;
        std::uint64_t pushed_tick = 0u;
        {
            std::scoped_lock lk(viz_lyrics_mu);
            pushed_cur = viz_pushed_cur_lyric;
            pushed_next = viz_pushed_next_lyric;
            pushed_tick = viz_pushed_lyric_tick_ms;
        }

        const std::uint64_t now_ms = GetTickCount64();
        const bool pushed_fresh = (!pushed_cur.empty() && pushed_tick > 0u && now_ms >= pushed_tick && (now_ms - pushed_tick) <= 20000u);

        std::string show_cur;
        std::string show_next;
        // Prefer 30 Hz time-synced LRCLIB pushes anchored directly to #LCDScrubber.ValueChanged
        // over Apple Music UI scraping so Lyrics Cinema stays live (<35 ms latency) and never
        // stalls on a stale UI panel line.
        if (pushed_fresh || !pushed_cur.empty()) {
            show_cur = pushed_cur;
            show_next = pushed_next;
        } else if (!scraped_cur.empty()) {
            show_cur = scraped_cur;
            show_next = scraped_next;
        } else {
            show_cur = fallback_title.empty() ? "Lyrics Cinema" : fallback_title;
            show_next = fallback_title.empty() ? "Play a song to stream synced lyrics"
                                               : "Loading synced lyrics...";
        }

        if (!viz_ui) return;
        auto is_rtl_utf8 = [](std::string_view s) noexcept -> bool {
            std::size_t i = 0u;
            while (i < s.size()) {
                const auto b0 = static_cast<unsigned char>(s[i]);
                if (b0 < 0x80u) { ++i; continue; }
                std::uint32_t cp = 0u;
                if ((b0 & 0xE0u) == 0xC0u && i + 1u < s.size()) {
                    cp = ((b0 & 0x1Fu) << 6u) | (static_cast<unsigned char>(s[i + 1u]) & 0x3Fu);
                    i += 2u;
                } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < s.size()) {
                    cp = ((b0 & 0x0Fu) << 12u) |
                         ((static_cast<unsigned char>(s[i + 1u]) & 0x3Fu) << 6u) |
                         (static_cast<unsigned char>(s[i + 2u]) & 0x3Fu);
                    i += 3u;
                } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < s.size()) {
                    cp = ((b0 & 0x07u) << 18u) |
                         ((static_cast<unsigned char>(s[i + 1u]) & 0x3Fu) << 12u) |
                         ((static_cast<unsigned char>(s[i + 2u]) & 0x3Fu) << 6u) |
                         (static_cast<unsigned char>(s[i + 3u]) & 0x3Fu);
                    i += 4u;
                } else {
                    ++i;
                    continue;
                }
                if ((cp >= 0x0590u && cp <= 0x05FFu) ||
                    (cp >= 0x0600u && cp <= 0x06FFu) ||
                    (cp >= 0x0700u && cp <= 0x077Fu) ||
                    (cp >= 0x08A0u && cp <= 0x08FFu) ||
                    (cp >= 0xFB50u && cp <= 0xFDFFu) ||
                    (cp >= 0xFE70u && cp <= 0xFEFFu)) {
                    return true;
                }
            }
            return false;
        };
        try {
            if (viz_ui->lyrics_cur_txt) {
                const auto cur_flow = is_rtl_utf8(show_cur) ? mux::FlowDirection::RightToLeft : mux::FlowDirection::LeftToRight;
                if (viz_ui->lyrics_cur_txt.FlowDirection() != cur_flow) {
                    viz_ui->lyrics_cur_txt.FlowDirection(cur_flow);
                }
                const std::wstring wc = utf8_to_wide(show_cur);
                if (viz_ui->lyrics_cur_txt.Text() != wc) viz_ui->lyrics_cur_txt.Text(wc);
            }
            if (viz_ui->lyrics_next_txt) {
                const auto next_flow = is_rtl_utf8(show_next) ? mux::FlowDirection::RightToLeft : mux::FlowDirection::LeftToRight;
                if (viz_ui->lyrics_next_txt.FlowDirection() != next_flow) {
                    viz_ui->lyrics_next_txt.FlowDirection(next_flow);
                }
                const std::wstring wn = utf8_to_wide(show_next);
                if (viz_ui->lyrics_next_txt.Text() != wn) viz_ui->lyrics_next_txt.Text(wn);
                viz_ui->lyrics_next_txt.Visibility(wn.empty() ? mux::Visibility::Collapsed : mux::Visibility::Visible);
            }
        } catch (...) {}
    }

    void tick_visualizer_on_ui_thread() {
        if (!visualizer_open.load(std::memory_order_acquire) || !viz_ui || !viz_ui->root_grid) {
            if (viz_timer) {
                try { viz_timer.Stop(); } catch (...) {}
            }
            return;
        }

        viz_phase += 0.085;
        if (viz_phase > 628.3185) viz_phase -= 628.3185;

        // Smoothly auto-dim top Cinema chrome after 2.5s of mouse stillness, waking immediately on hover/move.
        {
            const double idle_sec = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - viz_last_pointer_move).count();
            const double target_op = (idle_sec > 2.5) ? 0.24 : 1.0;
            const double next_op = viz_chrome_opacity + (target_op - viz_chrome_opacity) * 0.12;
            if (std::abs(next_op - viz_chrome_opacity) > 0.004) {
                viz_chrome_opacity = next_op;
                if (viz_ui->top_ctrl_bar) {
                    try { viz_ui->top_ctrl_bar.Opacity(viz_chrome_opacity); } catch (...) {}
                }
                if (viz_ui->top_close_btn) {
                    try { viz_ui->top_close_btn.Opacity(viz_chrome_opacity); } catch (...) {}
                }
                if (viz_ui->lyrics_sync_pill) {
                    try { viz_ui->lyrics_sync_pill.Opacity(viz_chrome_opacity); } catch (...) {}
                }
            }
        }

        ensure_audio_shm_open();
        std::array<float, 32> raw_spec{};
        std::array<float, 64> raw_scope{};
        float raw_beat = 0.0f;
        float live_lufs = -70.0f;
        float live_bpm = 0.0f;
        std::string live_key;
        std::uint32_t sr_hz = 0u;
        std::uint32_t bits = 0u;
        bool has_spec_signal = false;
        bool has_scope_signal = false;

        if (const auto* s = audio_shm.get()) {
            for (std::size_t i = 0; i < 32u; ++i) {
                const float v = s->spectrum_32[i].load(std::memory_order_relaxed);
                if (std::isfinite(v) && v > 0.0005f) {
                    raw_spec[i] = std::clamp(v, 0.0f, 1.0f);
                    has_spec_signal = true;
                }
            }
            if (!has_spec_signal) {
                // Graceful fallback to 10-band spectrum if 32-band feed is idle
                for (std::size_t i = 0; i < 32u; ++i) {
                    const float pos = (static_cast<float>(i) / 31.0f) * static_cast<float>(kEqBandCount - 1u);
                    const auto idx0 = static_cast<std::size_t>(pos);
                    const std::size_t idx1 = std::min(idx0 + 1u, kEqBandCount - 1u);
                    const float frac = pos - static_cast<float>(idx0);
                    const float v0 = std::isfinite(s->band_energy[idx0]) ? std::clamp(s->band_energy[idx0], 0.0f, 1.0f) : 0.0f;
                    const float v1 = std::isfinite(s->band_energy[idx1]) ? std::clamp(s->band_energy[idx1], 0.0f, 1.0f) : 0.0f;
                    const float interp = v0 * (1.0f - frac) + v1 * frac;
                    if (interp > 0.0005f) {
                        raw_spec[i] = interp;
                        has_spec_signal = true;
                    }
                }
            }
            for (std::size_t i = 0; i < 64u; ++i) {
                const float v = s->scope_64[i].load(std::memory_order_relaxed);
                if (std::isfinite(v)) {
                    raw_scope[i] = std::clamp(v, -1.0f, 1.0f);
                    if (std::abs(raw_scope[i]) > 0.0005f) {
                        has_scope_signal = true;
                    }
                }
            }
            const float bp = s->beat_pulse.load(std::memory_order_relaxed);
            if (std::isfinite(bp)) {
                raw_beat = std::clamp(bp, 0.0f, 1.0f);
            }
            live_lufs = s->momentary_lufs;
            live_bpm = s->live_bpm.load(std::memory_order_relaxed);
            live_key = read_shm_cstr_safe(s->live_key_label);
            sr_hz = s->sample_rate_hz.load(std::memory_order_relaxed);
            bits = s->bit_depth.load(std::memory_order_relaxed);
        }

        if (!has_spec_signal) {
            // Subtle calm ambient wave when paused/standby so the stage stays graceful and alive
            for (std::size_t i = 0; i < 32u; ++i) {
                const double fi = static_cast<double>(i) * 0.28;
                raw_spec[i] = static_cast<float>(0.055 + 0.035 * std::sin(viz_phase * 0.8 + fi));
            }
        }
        if (!has_scope_signal) {
            for (std::size_t i = 0; i < 64u; ++i) {
                const double t = static_cast<double>(i) / 63.0;
                const double env = std::sin(t * 3.14159265358979323846);
                raw_scope[i] = static_cast<float>(0.06 * env * std::sin(viz_phase * 1.4 + t * 9.42477));
            }
        }
        if (raw_beat <= 0.001f && has_spec_signal) {
            raw_beat = std::clamp((raw_spec[0] + raw_spec[1] + raw_spec[2] + raw_spec[3]) * 0.30f, 0.0f, 1.0f);
        }

        // Fast-attack, silky-decay envelope smoothing
        viz_smooth_beat = (raw_beat > viz_smooth_beat)
                              ? (viz_smooth_beat * 0.35f + raw_beat * 0.65f)
                              : (viz_smooth_beat * 0.84f + raw_beat * 0.16f);

        for (std::size_t i = 0; i < 32u; ++i) {
            const float target = raw_spec[i];
            viz_smooth_spec[i] = (target > viz_smooth_spec[i])
                                     ? (viz_smooth_spec[i] * 0.32f + target * 0.68f)
                                     : (viz_smooth_spec[i] * 0.78f + target * 0.22f);
            if (viz_smooth_spec[i] >= viz_peak_hold[i]) {
                viz_peak_hold[i] = viz_smooth_spec[i];
            } else {
                viz_peak_hold[i] = std::max(viz_smooth_spec[i], viz_peak_hold[i] - 0.014f);
            }
        }

        // Beat-reactive background aurora
        try {
            if (viz_ui->aurora_border) {
                viz_ui->aurora_border.Opacity(std::clamp(0.42 + 0.48 * static_cast<double>(viz_smooth_beat), 0.35, 0.96));
            }
            if (viz_ui->aurora_brush) {
                const double r = 0.56 + 0.18 * static_cast<double>(viz_smooth_beat);
                viz_ui->aurora_brush.RadiusX(r);
                viz_ui->aurora_brush.RadiusY(r);
            }
        } catch (...) {}

        const std::uint8_t mode = visualizer_mode.load(std::memory_order_acquire);

        // Mode 0: Cinema Bars (32 mirrored glowing rounded bars + peak-hold caps)
        if (mode == 0u) {
            double max_upper_h = 240.0;
            if (viz_ui->bars_stage) {
                try {
                    const double sh = viz_ui->bars_stage.ActualHeight();
                    if (std::isfinite(sh) && sh > 120.0) {
                        max_upper_h = std::clamp(sh * 0.56, 120.0, 420.0);
                    }
                } catch (...) {}
            }
            const std::size_t n_upper = viz_ui->bar_upper.size();
            const std::size_t n_lower = viz_ui->bar_lower.size();
            const std::size_t n_xf = viz_ui->bar_peak_xform.size();
            for (std::size_t i = 0; i < 32u; ++i) {
                const double level = static_cast<double>(viz_smooth_spec[i]);
                const double peak = static_cast<double>(viz_peak_hold[i]);
                const double upper_h = std::clamp(6.0 + level * max_upper_h, 6.0, max_upper_h);
                const double lower_h = std::clamp(upper_h * 0.36, 3.0, max_upper_h * 0.38);
                const double peak_h = std::clamp(6.0 + peak * max_upper_h, 6.0, max_upper_h);
                try {
                    if (i < n_upper && viz_ui->bar_upper[i]) {
                        viz_ui->bar_upper[i].Height(upper_h);
                        viz_ui->bar_upper[i].Opacity(std::clamp(0.72 + 0.28 * level, 0.70, 1.0));
                    }
                    if (i < n_lower && viz_ui->bar_lower[i]) {
                        viz_ui->bar_lower[i].Height(lower_h);
                    }
                    if (i < n_xf && viz_ui->bar_peak_xform[i]) {
                        viz_ui->bar_peak_xform[i].Y(-(peak_h + 6.0));
                    }
                } catch (...) {}
            }
        }
        // Mode 1: Radial Halo (32 radial rotated bars + glowing beat-reactive center badge)
        else if (mode == 1u) {
            const std::size_t n_rad = viz_ui->radial_bars.size();
            for (std::size_t i = 0; i < 32u; ++i) {
                const double level = static_cast<double>(viz_smooth_spec[i]);
                const double bar_h = std::clamp(12.0 + level * 124.0, 12.0, 138.0);
                try {
                    if (i < n_rad && viz_ui->radial_bars[i]) {
                        viz_ui->radial_bars[i].Height(bar_h);
                        viz_ui->radial_bars[i].Opacity(std::clamp(0.58 + 0.42 * level, 0.55, 1.0));
                    }
                } catch (...) {}
            }
            try {
                const double badge_s = 1.0 + 0.065 * static_cast<double>(viz_smooth_beat);
                if (viz_ui->radial_badge_scale) {
                    viz_ui->radial_badge_scale.ScaleX(badge_s);
                    viz_ui->radial_badge_scale.ScaleY(badge_s);
                }
                const double glow_s = 1.0 + 0.16 * static_cast<double>(viz_smooth_beat);
                if (viz_ui->radial_glow_scale) {
                    viz_ui->radial_glow_scale.ScaleX(glow_s);
                    viz_ui->radial_glow_scale.ScaleY(glow_s);
                }
                if (viz_ui->radial_glow) {
                    viz_ui->radial_glow.Opacity(std::clamp(0.45 + 0.50 * static_cast<double>(viz_smooth_beat), 0.40, 0.95));
                }
            } catch (...) {}
        }
        // Mode 2: Oscilloscope Ribbon (64-pt Polyline + secondary dim trail)
        else if (mode == 2u) {
            try {
                if (viz_ui->scope_canvas) {
                    double cw = viz_ui->scope_canvas.ActualWidth();
                    double ch = viz_ui->scope_canvas.ActualHeight();
                    if (!std::isfinite(cw) || cw < 120.0) cw = 840.0;
                    if (!std::isfinite(ch) || ch < 80.0) ch = 320.0;

                    const double mid_y = ch * 0.5;
                    const double amp_y = ch * 0.42;

                    muxm::PointCollection primary_pts;
                    muxm::PointCollection trail_pts;
                    for (std::size_t i = 0; i < 64u; ++i) {
                        const float x = static_cast<float>((static_cast<double>(i) / 63.0) * cw);
                        const float y_cur = static_cast<float>(mid_y - static_cast<double>(raw_scope[i]) * amp_y);
                        const float y_tr = static_cast<float>(mid_y - static_cast<double>(viz_prev_scope[i]) * amp_y);
                        primary_pts.Append(winrt::Windows::Foundation::Point{x, y_cur});
                        trail_pts.Append(winrt::Windows::Foundation::Point{x, y_tr});
                        viz_prev_scope[i] = viz_prev_scope[i] * 0.55f + raw_scope[i] * 0.45f;
                    }
                    if (viz_ui->scope_trail) {
                        viz_ui->scope_trail.Points(trail_pts);
                    }
                    if (viz_ui->scope_primary) {
                        viz_ui->scope_primary.Points(primary_pts);
                    }
                }
                if (viz_ui->scope_beat_dot) {
                    viz_ui->scope_beat_dot.Opacity(std::clamp(0.32 + 0.68 * static_cast<double>(viz_smooth_beat), 0.30, 1.0));
                }
            } catch (...) {}
        }
        // Mode 3: Lyrics Cinema (direct 60 Hz CoreMedia hardware clock lyrics + progress bar + bass glow + 16 mini bars)
        bool live_clock_handled_lyrics = false;
        if (mode == 3u) {
            // Query CoreMedia sub-millisecond hardware clock directly on EVERY 16 ms frame (0 ms lag!)
            live_clock_handled_lyrics = update_lyrics_cinema_from_live_clock_on_ui_thread();
            viz_lyric_flip_boost *= 0.80;
            if (viz_lyric_flip_boost < 0.005) viz_lyric_flip_boost = 0.0;

            try {
                const double glow_s = 1.0 + 0.20 * static_cast<double>(viz_smooth_beat);
                if (viz_ui->lyrics_glow_scale) {
                    viz_ui->lyrics_glow_scale.ScaleX(glow_s);
                    viz_ui->lyrics_glow_scale.ScaleY(glow_s);
                }
                if (viz_ui->lyrics_glow) {
                    viz_ui->lyrics_glow.Opacity(std::clamp(0.38 + 0.48 * static_cast<double>(viz_smooth_beat), 0.35, 0.90));
                }
                if (viz_ui->lyrics_cur_scale) {
                    const double ts = 1.0 + 0.024 * static_cast<double>(viz_smooth_beat) + 0.036 * viz_lyric_flip_boost;
                    viz_ui->lyrics_cur_scale.ScaleX(ts);
                    viz_ui->lyrics_cur_scale.ScaleY(ts);
                }
            } catch (...) {}

            const std::size_t n_mini = viz_ui->lyrics_mini_bars.size();
            for (std::size_t i = 0; i < 16u; ++i) {
                const double paired = 0.5 * (static_cast<double>(viz_smooth_spec[i * 2u]) +
                                             static_cast<double>(viz_smooth_spec[i * 2u + 1u]));
                const double h = std::clamp(4.0 + paired * 42.0, 4.0, 46.0);
                try {
                    if (i < n_mini && viz_ui->lyrics_mini_bars[i]) {
                        viz_ui->lyrics_mini_bars[i].Height(h);
                        viz_ui->lyrics_mini_bars[i].Opacity(std::clamp(0.36 + 0.44 * paired, 0.35, 0.82));
                    }
                } catch (...) {}
            }
        }

        // Refresh track metadata / telemetry / lyrics at ~5 Hz to avoid unnecessary TextBlock invalidations
        ++viz_meta_tick_div;
        if (viz_meta_tick_div >= 8) {
            viz_meta_tick_div = 0;
            refresh_visualizer_metadata_on_ui_thread(live_lufs, live_bpm, live_key, sr_hz, bits);
            if (mode == 3u) {
                refresh_visualizer_lyrics_on_ui_thread(live_clock_handled_lyrics);
            }
        }
    }

    void build_visualizer_on_ui_thread(std::uint8_t initial_mode) {
        if (!main_window) return;
        const std::uint8_t clamped_mode = (initial_mode <= 3u) ? initial_mode : 0u;
        teardown_visualizer_on_ui_thread();

        auto host = find_main_window_root_grid(main_window);
        if (!host) {
            log("CinemaVisualizer: main window root Grid not found.");
            return;
        }

        const EffectivePalette pal = resolve_effective_palette();
        // Rich theatrical dark backdrop tinted gently by the active theme's canvas & accent
        const auto cinema_bg_base = pal.is_light
                                        ? blend_rgb(betteram::core::Rgba8{14, 15, 22, 255}, pal.accent, 0.08f)
                                        : blend_rgb(scale_rgb(pal.canvas, 0.58f), betteram::core::Rgba8{10, 11, 16, 255}, 0.55f);
        const auto cinema_surface = with_alpha(blend_rgb(cinema_bg_base, pal.elevated, 0.35f), 224);
        const auto cinema_ink_primary = betteram::core::Rgba8{246, 247, 252, 255};
        const auto cinema_ink_secondary = betteram::core::Rgba8{176, 180, 194, 255};
        const auto accent_hi = lighten_rgb(pal.accent, 0.34f);
        const auto accent_peak = lighten_rgb(pal.accent, 0.58f);

        try {
            auto ui = std::make_shared<VisualizerUiRefs>();
            ui->mode_buttons.reserve(4u);
            ui->mode_panels.reserve(4u);
            ui->bar_upper.reserve(32u);
            ui->bar_lower.reserve(32u);
            ui->bar_peak.reserve(32u);
            ui->bar_peak_xform.reserve(32u);
            ui->radial_bars.reserve(32u);
            ui->lyrics_mini_bars.reserve(16u);

            muxc::Grid root;
            root.Name(L"BETTERAM_CinemaVisualizer");
            root.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            root.VerticalAlignment(mux::VerticalAlignment::Stretch);
            root.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(cinema_bg_base, 255))));

            // 1. Beat-reactive ambient aurora backdrop
            muxc::Border aurora;
            aurora.IsHitTestVisible(false);
            aurora.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            aurora.VerticalAlignment(mux::VerticalAlignment::Stretch);
            aurora.Opacity(0.55);
            try {
                muxm::RadialGradientBrush rbg;
                rbg.MappingMode(muxm::BrushMappingMode::RelativeToBoundingBox);
                rbg.Center(winrt::Windows::Foundation::Point{0.5f, 0.48f});
                rbg.GradientOrigin(winrt::Windows::Foundation::Point{0.5f, 0.48f});
                rbg.RadiusX(0.60);
                rbg.RadiusY(0.60);
                muxm::GradientStop s0; s0.Offset(0.0); s0.Color(to_winrt_color(with_alpha(pal.accent, 88)));
                muxm::GradientStop s1; s1.Offset(0.52); s1.Color(to_winrt_color(with_alpha(scale_rgb(pal.accent, 0.55f), 34)));
                muxm::GradientStop s2; s2.Offset(1.0); s2.Color(wui::Color{0, cinema_bg_base.r, cinema_bg_base.g, cinema_bg_base.b});
                rbg.GradientStops().Append(s0);
                rbg.GradientStops().Append(s1);
                rbg.GradientStops().Append(s2);
                aurora.Background(rbg);
                ui->aurora_brush = rbg;
            } catch (...) {
                muxm::LinearGradientBrush lbg;
                lbg.StartPoint({0.2f, 0.0f});
                lbg.EndPoint({0.8f, 1.0f});
                muxm::GradientStop s0; s0.Offset(0.0); s0.Color(to_winrt_color(with_alpha(pal.accent, 64)));
                muxm::GradientStop s1; s1.Offset(1.0); s1.Color(wui::Color{0, cinema_bg_base.r, cinema_bg_base.g, cinema_bg_base.b});
                lbg.GradientStops().Append(s0);
                lbg.GradientStops().Append(s1);
                aurora.Background(lbg);
            }
            root.Children().Append(aurora);
            ui->aurora_border = aurora;

            // -----------------------------------------------------------------
            // Mode 0: Cinema Bars (32 mirrored glowing rounded bars + peak caps)
            // -----------------------------------------------------------------
            muxc::Grid mode0_stage;
            mode0_stage.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            mode0_stage.VerticalAlignment(mux::VerticalAlignment::Stretch);
            mode0_stage.Margin(mux::Thickness{56.0, 102.0, 56.0, 134.0});

            muxc::RowDefinition m0_r0; m0_r0.Height(mux::GridLength{2.0, mux::GridUnitType::Star});
            muxc::RowDefinition m0_r1; m0_r1.Height(mux::GridLength{1.0, mux::GridUnitType::Star});
            mode0_stage.RowDefinitions().Append(m0_r0);
            mode0_stage.RowDefinitions().Append(m0_r1);

            muxm::LinearGradientBrush upper_bar_brush;
            upper_bar_brush.StartPoint({0.5f, 1.0f});
            upper_bar_brush.EndPoint({0.5f, 0.0f});
            {
                muxm::GradientStop g0; g0.Offset(0.0); g0.Color(to_winrt_color(with_alpha(pal.accent, 215)));
                muxm::GradientStop g1; g1.Offset(0.65); g1.Color(to_winrt_color(accent_hi));
                muxm::GradientStop g2; g2.Offset(1.0); g2.Color(to_winrt_color(accent_peak));
                upper_bar_brush.GradientStops().Append(g0);
                upper_bar_brush.GradientStops().Append(g1);
                upper_bar_brush.GradientStops().Append(g2);
            }

            muxm::LinearGradientBrush lower_bar_brush;
            lower_bar_brush.StartPoint({0.5f, 0.0f});
            lower_bar_brush.EndPoint({0.5f, 1.0f});
            {
                muxm::GradientStop g0; g0.Offset(0.0); g0.Color(to_winrt_color(with_alpha(pal.accent, 115)));
                muxm::GradientStop g1; g1.Offset(1.0); g1.Color(wui::Color{0, pal.accent.r, pal.accent.g, pal.accent.b});
                lower_bar_brush.GradientStops().Append(g0);
                lower_bar_brush.GradientStops().Append(g1);
            }
            const muxm::SolidColorBrush peak_brush(to_winrt_color(accent_peak));

            for (std::size_t i = 0; i < 32u; ++i) {
                muxc::ColumnDefinition col;
                col.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                mode0_stage.ColumnDefinitions().Append(col);

                const int ci = static_cast<int>(i);

                mux::Shapes::Rectangle upper;
                upper.RadiusX(4.0);
                upper.RadiusY(4.0);
                upper.Height(14.0);
                upper.Margin(mux::Thickness{3.0, 0.0, 3.0, 2.0});
                upper.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                upper.VerticalAlignment(mux::VerticalAlignment::Bottom);
                upper.Fill(upper_bar_brush);
                muxc::Grid::SetRow(upper, 0);
                muxc::Grid::SetColumn(upper, ci);
                mode0_stage.Children().Append(upper);
                ui->bar_upper.push_back(upper);

                mux::Shapes::Rectangle peak_cap;
                peak_cap.RadiusX(1.5);
                peak_cap.RadiusY(1.5);
                peak_cap.Height(3.0);
                peak_cap.Margin(mux::Thickness{3.0, 0.0, 3.0, 2.0});
                peak_cap.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                peak_cap.VerticalAlignment(mux::VerticalAlignment::Bottom);
                peak_cap.Fill(peak_brush);
                muxm::TranslateTransform peak_xf;
                peak_xf.Y(-20.0);
                peak_cap.RenderTransform(peak_xf);
                muxc::Grid::SetRow(peak_cap, 0);
                muxc::Grid::SetColumn(peak_cap, ci);
                mode0_stage.Children().Append(peak_cap);
                ui->bar_peak.push_back(peak_cap);
                ui->bar_peak_xform.push_back(peak_xf);

                mux::Shapes::Rectangle lower;
                lower.RadiusX(4.0);
                lower.RadiusY(4.0);
                lower.Height(6.0);
                lower.Margin(mux::Thickness{3.0, 2.0, 3.0, 0.0});
                lower.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                lower.VerticalAlignment(mux::VerticalAlignment::Top);
                lower.Fill(lower_bar_brush);
                muxc::Grid::SetRow(lower, 1);
                muxc::Grid::SetColumn(lower, ci);
                mode0_stage.Children().Append(lower);
                ui->bar_lower.push_back(lower);
            }
            // Subtle center mirror horizon hairline
            muxc::Border horizon;
            horizon.IsHitTestVisible(false);
            horizon.Height(1.0);
            horizon.VerticalAlignment(mux::VerticalAlignment::Bottom);
            horizon.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            horizon.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.accent, 95))));
            muxc::Grid::SetRow(horizon, 0);
            muxc::Grid::SetColumnSpan(horizon, 32);
            mode0_stage.Children().Append(horizon);

            root.Children().Append(mode0_stage);
            ui->bars_stage = mode0_stage;
            ui->mode_panels.push_back(mode0_stage.as<mux::UIElement>());

            // -----------------------------------------------------------------
            // Mode 1: Radial Halo (32 bars in 360° circle + beat-reactive center badge)
            // -----------------------------------------------------------------
            muxc::Grid mode1_stage;
            mode1_stage.Width(540.0);
            mode1_stage.Height(540.0);
            mode1_stage.HorizontalAlignment(mux::HorizontalAlignment::Center);
            mode1_stage.VerticalAlignment(mux::VerticalAlignment::Center);
            mode1_stage.Margin(mux::Thickness{0.0, 28.0, 0.0, 20.0});

            muxc::Border halo_glow;
            halo_glow.IsHitTestVisible(false);
            halo_glow.Width(420.0);
            halo_glow.Height(420.0);
            halo_glow.CornerRadius(mux::CornerRadius{210.0, 210.0, 210.0, 210.0});
            halo_glow.HorizontalAlignment(mux::HorizontalAlignment::Center);
            halo_glow.VerticalAlignment(mux::VerticalAlignment::Center);
            halo_glow.RenderTransformOrigin(winrt::Windows::Foundation::Point{0.5f, 0.5f});
            muxm::ScaleTransform halo_glow_sc;
            halo_glow.RenderTransform(halo_glow_sc);
            try {
                muxm::RadialGradientBrush hbg;
                hbg.MappingMode(muxm::BrushMappingMode::RelativeToBoundingBox);
                hbg.Center(winrt::Windows::Foundation::Point{0.5f, 0.5f});
                hbg.GradientOrigin(winrt::Windows::Foundation::Point{0.5f, 0.5f});
                hbg.RadiusX(0.5);
                hbg.RadiusY(0.5);
                muxm::GradientStop g0; g0.Offset(0.0); g0.Color(to_winrt_color(with_alpha(pal.accent, 130)));
                muxm::GradientStop g1; g1.Offset(0.65); g1.Color(to_winrt_color(with_alpha(pal.accent, 42)));
                muxm::GradientStop g2; g2.Offset(1.0); g2.Color(wui::Color{0, pal.accent.r, pal.accent.g, pal.accent.b});
                hbg.GradientStops().Append(g0);
                hbg.GradientStops().Append(g1);
                hbg.GradientStops().Append(g2);
                halo_glow.Background(hbg);
            } catch (...) {
                halo_glow.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.accent, 44))));
            }
            mode1_stage.Children().Append(halo_glow);
            ui->radial_glow = halo_glow;
            ui->radial_glow_scale = halo_glow_sc;

            muxc::Canvas radial_canvas;
            radial_canvas.Width(540.0);
            radial_canvas.Height(540.0);
            radial_canvas.IsHitTestVisible(false);

            muxm::LinearGradientBrush radial_bar_brush;
            radial_bar_brush.StartPoint({0.5f, 0.0f});
            radial_bar_brush.EndPoint({0.5f, 1.0f});
            {
                muxm::GradientStop g0; g0.Offset(0.0); g0.Color(to_winrt_color(pal.accent));
                muxm::GradientStop g1; g1.Offset(0.65); g1.Color(to_winrt_color(accent_hi));
                muxm::GradientStop g2; g2.Offset(1.0); g2.Color(to_winrt_color(accent_peak));
                radial_bar_brush.GradientStops().Append(g0);
                radial_bar_brush.GradientStops().Append(g1);
                radial_bar_brush.GradientStops().Append(g2);
            }

            constexpr double kHaloCenter = 270.0;
            constexpr double kHaloInnerR = 118.0;
            constexpr double kHaloBarW = 6.0;
            for (std::size_t i = 0; i < 32u; ++i) {
                mux::Shapes::Rectangle rbar;
                rbar.Width(kHaloBarW);
                rbar.Height(18.0);
                rbar.RadiusX(3.0);
                rbar.RadiusY(3.0);
                rbar.Fill(radial_bar_brush);
                muxc::Canvas::SetLeft(rbar, kHaloCenter - kHaloBarW * 0.5);
                muxc::Canvas::SetTop(rbar, kHaloCenter + kHaloInnerR);

                muxm::RotateTransform rot;
                rot.CenterX(kHaloBarW * 0.5);
                rot.CenterY(-kHaloInnerR);
                rot.Angle(180.0 + static_cast<double>(i) * (360.0 / 32.0));
                rbar.RenderTransform(rot);

                radial_canvas.Children().Append(rbar);
                ui->radial_bars.push_back(rbar);
            }
            mode1_stage.Children().Append(radial_canvas);

            muxc::Border center_badge;
            center_badge.Width(218.0);
            center_badge.Height(218.0);
            center_badge.CornerRadius(mux::CornerRadius{109.0, 109.0, 109.0, 109.0});
            center_badge.HorizontalAlignment(mux::HorizontalAlignment::Center);
            center_badge.VerticalAlignment(mux::VerticalAlignment::Center);
            center_badge.Padding(mux::Thickness{20.0, 20.0, 20.0, 20.0});
            center_badge.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(cinema_bg_base, 224))));
            center_badge.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            center_badge.RenderTransformOrigin(winrt::Windows::Foundation::Point{0.5f, 0.5f});
            muxm::ScaleTransform badge_sc;
            center_badge.RenderTransform(badge_sc);

            muxc::StackPanel badge_stack;
            badge_stack.VerticalAlignment(mux::VerticalAlignment::Center);
            badge_stack.HorizontalAlignment(mux::HorizontalAlignment::Center);
            badge_stack.Spacing(6.0);

            muxc::TextBlock r_title;
            r_title.Text(L"Better Apple Music");
            r_title.FontSize(16.0);
            r_title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Bold());
            r_title.TextAlignment(mux::TextAlignment::Center);
            r_title.TextWrapping(mux::TextWrapping::Wrap);
            r_title.TextTrimming(mux::TextTrimming::CharacterEllipsis);
            r_title.MaxLines(2);
            r_title.Foreground(muxm::SolidColorBrush(to_winrt_color(cinema_ink_primary)));

            muxc::TextBlock r_artist;
            r_artist.Text(L"Apple Music");
            r_artist.FontSize(12.0);
            r_artist.TextAlignment(mux::TextAlignment::Center);
            r_artist.TextTrimming(mux::TextTrimming::CharacterEllipsis);
            r_artist.MaxLines(1);
            r_artist.Foreground(muxm::SolidColorBrush(to_winrt_color(cinema_ink_secondary)));

            muxc::Border r_meta_pill;
            r_meta_pill.HorizontalAlignment(mux::HorizontalAlignment::Center);
            r_meta_pill.Margin(mux::Thickness{0.0, 4.0, 0.0, 0.0});
            r_meta_pill.Padding(mux::Thickness{8.0, 2.0, 8.0, 2.0});
            r_meta_pill.CornerRadius(mux::CornerRadius{8.0, 8.0, 8.0, 8.0});
            r_meta_pill.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            r_meta_pill.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});

            muxc::TextBlock r_meta;
            r_meta.Text(L"-- BPM");
            r_meta.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
            r_meta.FontSize(10.5);
            r_meta.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            r_meta.Foreground(muxm::SolidColorBrush(to_winrt_color(accent_peak)));
            r_meta_pill.Child(r_meta);

            badge_stack.Children().Append(r_title);
            badge_stack.Children().Append(r_artist);
            badge_stack.Children().Append(r_meta_pill);
            center_badge.Child(badge_stack);
            mode1_stage.Children().Append(center_badge);

            root.Children().Append(mode1_stage);
            ui->radial_badge = center_badge;
            ui->radial_badge_scale = badge_sc;
            ui->radial_title_txt = r_title;
            ui->radial_artist_txt = r_artist;
            ui->radial_meta_txt = r_meta;
            ui->mode_panels.push_back(mode1_stage.as<mux::UIElement>());

            // -----------------------------------------------------------------
            // Mode 2: Oscilloscope Ribbon (64-pt Polyline + dim trail + telemetry strip)
            // -----------------------------------------------------------------
            muxc::Grid mode2_stage;
            mode2_stage.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            mode2_stage.VerticalAlignment(mux::VerticalAlignment::Stretch);
            mode2_stage.Margin(mux::Thickness{48.0, 100.0, 48.0, 132.0});

            muxc::RowDefinition m2_r0; m2_r0.Height(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::RowDefinition m2_r1; m2_r1.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
            mode2_stage.RowDefinitions().Append(m2_r0);
            mode2_stage.RowDefinitions().Append(m2_r1);

            muxc::Grid scope_frame;
            scope_frame.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            scope_frame.VerticalAlignment(mux::VerticalAlignment::Stretch);
            scope_frame.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            scope_frame.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Grid::SetRow(scope_frame, 0);

            muxc::Border center_axis;
            center_axis.IsHitTestVisible(false);
            center_axis.Height(1.0);
            center_axis.VerticalAlignment(mux::VerticalAlignment::Center);
            center_axis.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            center_axis.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.hairline, 70))));
            scope_frame.Children().Append(center_axis);

            muxc::Canvas scope_canvas;
            scope_canvas.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            scope_canvas.VerticalAlignment(mux::VerticalAlignment::Stretch);
            scope_canvas.IsHitTestVisible(false);

            mux::Shapes::Polyline trail_poly;
            trail_poly.Stroke(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.accent, 88))));
            trail_poly.StrokeThickness(6.5);
            trail_poly.StrokeLineJoin(muxm::PenLineJoin::Round);
            trail_poly.StrokeStartLineCap(muxm::PenLineCap::Round);
            trail_poly.StrokeEndLineCap(muxm::PenLineCap::Round);

            mux::Shapes::Polyline primary_poly;
            primary_poly.Stroke(muxm::SolidColorBrush(to_winrt_color(accent_hi)));
            primary_poly.StrokeThickness(2.75);
            primary_poly.StrokeLineJoin(muxm::PenLineJoin::Round);
            primary_poly.StrokeStartLineCap(muxm::PenLineCap::Round);
            primary_poly.StrokeEndLineCap(muxm::PenLineCap::Round);

            scope_canvas.Children().Append(trail_poly);
            scope_canvas.Children().Append(primary_poly);
            scope_frame.Children().Append(scope_canvas);
            mode2_stage.Children().Append(scope_frame);

            muxc::Border telemetry_strip;
            telemetry_strip.HorizontalAlignment(mux::HorizontalAlignment::Center);
            telemetry_strip.Margin(mux::Thickness{0.0, 14.0, 0.0, 0.0});
            telemetry_strip.Padding(mux::Thickness{4.0, 2.0, 4.0, 2.0});
            telemetry_strip.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            telemetry_strip.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Grid::SetRow(telemetry_strip, 1);

            muxc::StackPanel t_row;
            t_row.Orientation(muxc::Orientation::Horizontal);
            t_row.Spacing(14.0);
            t_row.VerticalAlignment(mux::VerticalAlignment::Center);

            muxc::Border beat_dot;
            beat_dot.Width(8.0);
            beat_dot.Height(8.0);
            beat_dot.CornerRadius(mux::CornerRadius{4.0, 4.0, 4.0, 4.0});
            beat_dot.VerticalAlignment(mux::VerticalAlignment::Center);
            beat_dot.Background(muxm::SolidColorBrush(to_winrt_color(pal.accent)));

            auto make_mono_label = [&](const wchar_t* initial, betteram::core::Rgba8 col) -> muxc::TextBlock {
                muxc::TextBlock tb;
                tb.Text(initial);
                tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                tb.FontSize(11.5);
                tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                tb.Foreground(muxm::SolidColorBrush(to_winrt_color(col)));
                tb.VerticalAlignment(mux::VerticalAlignment::Center);
                return tb;
            };

            auto lufs_tb = make_mono_label(L"--.- LUFS", accent_peak);
            auto sbpm_tb = make_mono_label(L"-- BPM", cinema_ink_primary);
            auto sfmt_tb = make_mono_label(L"Audio Standby", cinema_ink_secondary);

            t_row.Children().Append(beat_dot);
            t_row.Children().Append(lufs_tb);
            t_row.Children().Append(sbpm_tb);
            t_row.Children().Append(sfmt_tb);
            telemetry_strip.Child(t_row);
            mode2_stage.Children().Append(telemetry_strip);

            root.Children().Append(mode2_stage);
            ui->scope_canvas = scope_canvas;
            ui->scope_primary = primary_poly;
            ui->scope_trail = trail_poly;
            ui->scope_lufs_txt = lufs_tb;
            ui->scope_bpm_txt = sbpm_tb;
            ui->scope_fmt_txt = sfmt_tb;
            ui->scope_beat_dot = beat_dot;
            ui->mode_panels.push_back(mode2_stage.as<mux::UIElement>());

            // -----------------------------------------------------------------
            // Mode 3: Lyrics Cinema (bass glow + massive centered lyrics + 16 mini bars)
            // -----------------------------------------------------------------
            muxc::Grid mode3_stage;
            mode3_stage.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            mode3_stage.VerticalAlignment(mux::VerticalAlignment::Stretch);
            mode3_stage.Margin(mux::Thickness{48.0, 92.0, 48.0, 118.0});

            muxc::Border lyrics_glow;
            lyrics_glow.IsHitTestVisible(false);
            lyrics_glow.Width(520.0);
            lyrics_glow.Height(520.0);
            lyrics_glow.CornerRadius(mux::CornerRadius{260.0, 260.0, 260.0, 260.0});
            lyrics_glow.HorizontalAlignment(mux::HorizontalAlignment::Center);
            lyrics_glow.VerticalAlignment(mux::VerticalAlignment::Center);
            lyrics_glow.RenderTransformOrigin(winrt::Windows::Foundation::Point{0.5f, 0.5f});
            muxm::ScaleTransform lyrics_glow_sc;
            lyrics_glow.RenderTransform(lyrics_glow_sc);
            try {
                muxm::RadialGradientBrush lgb;
                lgb.MappingMode(muxm::BrushMappingMode::RelativeToBoundingBox);
                lgb.Center(winrt::Windows::Foundation::Point{0.5f, 0.5f});
                lgb.GradientOrigin(winrt::Windows::Foundation::Point{0.5f, 0.5f});
                lgb.RadiusX(0.5);
                lgb.RadiusY(0.5);
                muxm::GradientStop g0; g0.Offset(0.0); g0.Color(to_winrt_color(with_alpha(pal.accent, 115)));
                muxm::GradientStop g1; g1.Offset(0.6); g1.Color(to_winrt_color(with_alpha(pal.accent, 32)));
                muxm::GradientStop g2; g2.Offset(1.0); g2.Color(wui::Color{0, pal.accent.r, pal.accent.g, pal.accent.b});
                lgb.GradientStops().Append(g0);
                lgb.GradientStops().Append(g1);
                lgb.GradientStops().Append(g2);
                lyrics_glow.Background(lgb);
            } catch (...) {
                lyrics_glow.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.accent, 36))));
            }
            mode3_stage.Children().Append(lyrics_glow);
            ui->lyrics_glow = lyrics_glow;
            ui->lyrics_glow_scale = lyrics_glow_sc;

            muxc::StackPanel lyrics_stack;
            lyrics_stack.HorizontalAlignment(mux::HorizontalAlignment::Center);
            lyrics_stack.VerticalAlignment(mux::VerticalAlignment::Center);
            lyrics_stack.MaxWidth(920.0);
            lyrics_stack.Spacing(18.0);
            lyrics_stack.Margin(mux::Thickness{24.0, 0.0, 24.0, 56.0});

            muxc::TextBlock l_cur;
            l_cur.Text(L"Lyrics Cinema");
            l_cur.FontSize(40.0);
            l_cur.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Bold());
            l_cur.TextAlignment(mux::TextAlignment::Center);
            l_cur.TextWrapping(mux::TextWrapping::Wrap);
            l_cur.Foreground(muxm::SolidColorBrush(to_winrt_color(cinema_ink_primary)));
            l_cur.RenderTransformOrigin(winrt::Windows::Foundation::Point{0.5f, 0.5f});
            muxm::ScaleTransform l_cur_sc;
            l_cur.RenderTransform(l_cur_sc);

            // 60 Hz glowing karaoke line-progress bar right below the active lyric line
            muxc::Border l_prog_track;
            l_prog_track.Width(340.0);
            l_prog_track.Height(4.0);
            l_prog_track.CornerRadius(mux::CornerRadius{2.0, 2.0, 2.0, 2.0});
            l_prog_track.HorizontalAlignment(mux::HorizontalAlignment::Center);
            l_prog_track.Background(muxm::SolidColorBrush(wui::Color{44, 255, 255, 255}));
            l_prog_track.Visibility(mux::Visibility::Collapsed);

            muxc::Border l_prog_fill;
            l_prog_fill.Width(4.0);
            l_prog_fill.Height(4.0);
            l_prog_fill.CornerRadius(mux::CornerRadius{2.0, 2.0, 2.0, 2.0});
            l_prog_fill.HorizontalAlignment(mux::HorizontalAlignment::Left);
            {
                muxm::LinearGradientBrush pbr;
                pbr.StartPoint({0.0f, 0.5f});
                pbr.EndPoint({1.0f, 0.5f});
                muxm::GradientStop p0; p0.Offset(0.0); p0.Color(to_winrt_color(pal.accent));
                muxm::GradientStop p1; p1.Offset(1.0); p1.Color(to_winrt_color(accent_peak));
                pbr.GradientStops().Append(p0);
                pbr.GradientStops().Append(p1);
                l_prog_fill.Background(pbr);
            }
            l_prog_track.Child(l_prog_fill);

            muxc::TextBlock l_next;
            l_next.Text(L"Waiting for live synced lyrics...");
            l_next.FontSize(22.0);
            l_next.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            l_next.TextAlignment(mux::TextAlignment::Center);
            l_next.TextWrapping(mux::TextWrapping::Wrap);
            l_next.Opacity(0.48);
            l_next.Foreground(muxm::SolidColorBrush(to_winrt_color(cinema_ink_secondary)));

            lyrics_stack.Children().Append(l_cur);
            lyrics_stack.Children().Append(l_prog_track);
            lyrics_stack.Children().Append(l_next);
            mode3_stage.Children().Append(lyrics_stack);

            // Subtle bottom 16-bar mini spectrum
            muxc::StackPanel mini_bars_row;
            mini_bars_row.Orientation(muxc::Orientation::Horizontal);
            mini_bars_row.Spacing(6.0);
            mini_bars_row.HorizontalAlignment(mux::HorizontalAlignment::Center);
            mini_bars_row.VerticalAlignment(mux::VerticalAlignment::Bottom);
            mini_bars_row.Height(50.0);
            mini_bars_row.IsHitTestVisible(false);

            const muxm::SolidColorBrush mini_bar_br(to_winrt_color(with_alpha(accent_hi, 195)));
            for (std::size_t i = 0; i < 16u; ++i) {
                mux::Shapes::Rectangle mb;
                mb.Width(8.0);
                mb.Height(8.0);
                mb.RadiusX(4.0);
                mb.RadiusY(4.0);
                mb.VerticalAlignment(mux::VerticalAlignment::Bottom);
                mb.Fill(mini_bar_br);
                mini_bars_row.Children().Append(mb);
                ui->lyrics_mini_bars.push_back(mb);
            }
            mode3_stage.Children().Append(mini_bars_row);

            root.Children().Append(mode3_stage);
            ui->lyrics_cur_txt = l_cur;
            ui->lyrics_cur_scale = l_cur_sc;
            ui->lyrics_prog_track = l_prog_track;
            ui->lyrics_prog_fill = l_prog_fill;
            ui->lyrics_next_txt = l_next;
            ui->mode_panels.push_back(mode3_stage.as<mux::UIElement>());

            // -----------------------------------------------------------------
            // Shared Borderless Cinema Editorial Footer (open typography over soft vignette)
            // -----------------------------------------------------------------
            muxc::Border footer;
            footer.IsHitTestVisible(false);
            footer.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            footer.VerticalAlignment(mux::VerticalAlignment::Bottom);
            footer.Margin(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            footer.Padding(mux::Thickness{48.0, 32.0, 48.0, 28.0});
            footer.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            {
                muxm::LinearGradientBrush vig;
                vig.StartPoint({0.5f, 0.0f});
                vig.EndPoint({0.5f, 1.0f});
                muxm::GradientStop v0; v0.Offset(0.0); v0.Color(wui::Color{0, 0, 0, 0});
                muxm::GradientStop v1; v1.Offset(1.0); v1.Color(wui::Color{118, 0, 0, 0});
                vig.GradientStops().Append(v0);
                vig.GradientStops().Append(v1);
                footer.Background(vig);
            }

            muxc::Grid footer_grid;
            muxc::ColumnDefinition fc0; fc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::ColumnDefinition fc1; fc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            footer_grid.ColumnDefinitions().Append(fc0);
            footer_grid.ColumnDefinitions().Append(fc1);

            muxc::StackPanel f_left;
            f_left.Spacing(2.0);
            f_left.VerticalAlignment(mux::VerticalAlignment::Center);
            muxc::Grid::SetColumn(f_left, 0);

            muxc::TextBlock f_title;
            f_title.Text(L"Better Apple Music");
            f_title.FontSize(17.5);
            f_title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            f_title.TextTrimming(mux::TextTrimming::CharacterEllipsis);
            f_title.MaxLines(1);
            f_title.Foreground(muxm::SolidColorBrush(to_winrt_color(cinema_ink_primary)));

            muxc::TextBlock f_sub;
            f_sub.Text(L"Apple Music");
            f_sub.FontSize(12.5);
            f_sub.TextTrimming(mux::TextTrimming::CharacterEllipsis);
            f_sub.MaxLines(1);
            f_sub.Opacity(0.68);
            f_sub.Foreground(muxm::SolidColorBrush(to_winrt_color(cinema_ink_secondary)));

            f_left.Children().Append(f_title);
            f_left.Children().Append(f_sub);

            muxc::StackPanel f_right;
            f_right.Orientation(muxc::Orientation::Horizontal);
            f_right.Spacing(14.0);
            f_right.VerticalAlignment(mux::VerticalAlignment::Bottom);
            muxc::Grid::SetColumn(f_right, 1);

            auto make_footer_meta = [&](const wchar_t* init_txt, bool subtle, muxc::TextBlock& out_tb) -> muxc::TextBlock {
                muxc::TextBlock tb;
                tb.Text(init_txt);
                tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                tb.FontSize(11.5);
                tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::Normal());
                tb.Opacity(subtle ? 0.56 : 0.78);
                tb.Foreground(muxm::SolidColorBrush(to_winrt_color(subtle ? cinema_ink_secondary : cinema_ink_primary)));
                out_tb = tb;
                return tb;
            };

            muxc::TextBlock f_fmt_tb{nullptr};
            muxc::TextBlock f_bpm_tb{nullptr};
            f_right.Children().Append(make_footer_meta(L"Audio Standby", true, f_fmt_tb));
            f_right.Children().Append(make_footer_meta(L"-- BPM", false, f_bpm_tb));

            footer_grid.Children().Append(f_left);
            footer_grid.Children().Append(f_right);
            footer.Child(footer_grid);
            root.Children().Append(footer);

            ui->footer_bar = footer;
            ui->footer_title_txt = f_title;
            ui->footer_sub_txt = f_sub;
            ui->footer_fmt_txt = f_fmt_tb;
            ui->footer_bpm_txt = f_bpm_tb;

            // -----------------------------------------------------------------
            // Top-Center Whisper-Quiet Borderless Mode Switcher (spaced out)
            // + Independent Top-Right Close Button
            // -----------------------------------------------------------------
            muxc::Border ctrl_pill;
            ctrl_pill.HorizontalAlignment(mux::HorizontalAlignment::Center);
            ctrl_pill.VerticalAlignment(mux::VerticalAlignment::Top);
            ctrl_pill.Margin(mux::Thickness{0.0, 36.0, 0.0, 0.0});
            ctrl_pill.Padding(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            ctrl_pill.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            ctrl_pill.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Canvas::SetZIndex(ctrl_pill, 20);

            muxc::StackPanel ctrl_row;
            ctrl_row.Orientation(muxc::Orientation::Horizontal);
            ctrl_row.Spacing(14.0);
            ctrl_row.VerticalAlignment(mux::VerticalAlignment::Center);

            constexpr std::array<const wchar_t*, 4> kModeLabels = {
                L"Bars",
                L"Halo",
                L"Scope",
                L"Lyrics",
            };

            auto alive_ref = alive;
            for (std::uint8_t m = 0; m < 4u; ++m) {
                muxc::Button mbtn;
                mbtn.Content(winrt::box_value(kModeLabels[m]));
                mbtn.FontSize(12.5);
                mbtn.Padding(mux::Thickness{16.0, 6.0, 16.0, 6.0});
                mbtn.CornerRadius(mux::CornerRadius{10.0, 10.0, 10.0, 10.0});
                mbtn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                mbtn.Click([this, alive_ref, m](auto const&, auto const&) {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    try {
                        viz_last_pointer_move = std::chrono::steady_clock::now();
                        update_visualizer_mode_ui_on_ui_thread(m);
                        if (m == 3u) {
                            refresh_visualizer_lyrics_on_ui_thread();
                        }
                        tick_visualizer_on_ui_thread();
                    } catch (...) {}
                });
                ctrl_row.Children().Append(mbtn);
                ui->mode_buttons.push_back(mbtn);
            }
            ctrl_pill.Child(ctrl_row);
            root.Children().Append(ctrl_pill);
            ui->top_ctrl_bar = ctrl_pill;

            muxc::Button close_btn;
            close_btn.Content(winrt::box_value(L"\x00D7"));
            close_btn.FontSize(16.0);
            close_btn.Width(32.0);
            close_btn.Height(32.0);
            close_btn.MinWidth(32.0);
            close_btn.MinHeight(32.0);
            close_btn.HorizontalAlignment(mux::HorizontalAlignment::Right);
            close_btn.VerticalAlignment(mux::VerticalAlignment::Top);
            close_btn.Margin(mux::Thickness{0.0, 36.0, 28.0, 0.0});
            close_btn.Padding(mux::Thickness{0.0, 0.0, 0.0, 2.0});
            close_btn.CornerRadius(mux::CornerRadius{16.0, 16.0, 16.0, 16.0});
            close_btn.Background(muxm::SolidColorBrush(wui::Color{24, 255, 255, 255}));
            close_btn.Foreground(muxm::SolidColorBrush(wui::Color{225, 255, 255, 255}));
            close_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Canvas::SetZIndex(close_btn, 20);
            try {
                muxc::ToolTipService::SetToolTip(close_btn, winrt::box_value(L"Close (Esc)"));
            } catch (...) {}
            close_btn.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try {
                    teardown_visualizer_on_ui_thread();
                } catch (...) {}
            });
            root.Children().Append(close_btn);
            ui->top_close_btn = close_btn;

            // Top-Left Whisper-Quiet Borderless Lyric Sync Controls (Mode 3 Lyrics Cinema only)
            muxc::Border sync_pill;
            sync_pill.HorizontalAlignment(mux::HorizontalAlignment::Left);
            sync_pill.VerticalAlignment(mux::VerticalAlignment::Top);
            sync_pill.Margin(mux::Thickness{28.0, 36.0, 0.0, 0.0});
            sync_pill.Padding(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            sync_pill.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
            sync_pill.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Canvas::SetZIndex(sync_pill, 20);

            muxc::StackPanel sync_row;
            sync_row.Orientation(muxc::Orientation::Horizontal);
            sync_row.Spacing(4.0);
            sync_row.VerticalAlignment(mux::VerticalAlignment::Center);

            muxc::TextBlock sync_lbl;
            sync_lbl.Text(L"Sync +0.22s");
            sync_lbl.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
            sync_lbl.FontSize(11.5);
            sync_lbl.Margin(mux::Thickness{0.0, 0.0, 6.0, 0.0});
            sync_lbl.VerticalAlignment(mux::VerticalAlignment::Center);
            sync_lbl.Foreground(muxm::SolidColorBrush(wui::Color{178, 232, 236, 245}));

            auto make_sync_btn = [&](const wchar_t* txt, double delta, bool reset) {
                muxc::Button sb;
                sb.Content(winrt::box_value(txt));
                sb.FontSize(11.5);
                sb.Padding(mux::Thickness{9.0, 4.0, 9.0, 4.0});
                sb.MinWidth(26.0);
                sb.CornerRadius(mux::CornerRadius{7.0, 7.0, 7.0, 7.0});
                sb.Background(muxm::SolidColorBrush(wui::Color{20, 255, 255, 255}));
                sb.Foreground(muxm::SolidColorBrush(wui::Color{225, 255, 255, 255}));
                sb.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                sb.Click([this, alive_ref, delta, reset](auto const&, auto const&) {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    viz_last_pointer_move = std::chrono::steady_clock::now();
                    LyricSyncAdjustCallback acb;
                    {
                        std::scoped_lock lk(viz_lyric_cb_mu);
                        acb = lyric_sync_adjust_cb;
                    }
                    if (acb) {
                        try {
                            const double new_off = acb(delta, reset);
                            if (viz_ui && viz_ui->lyrics_sync_label_txt) {
                                viz_ui->lyrics_sync_label_txt.Text(format_sync_offset_label(new_off));
                            }
                            update_lyrics_cinema_from_live_clock_on_ui_thread();
                        } catch (...) {}
                    }
                });
                return sb;
            };

            sync_row.Children().Append(sync_lbl);
            sync_row.Children().Append(make_sync_btn(L"\x2212" L"0.1s", -0.10, false));
            sync_row.Children().Append(make_sync_btn(L"+0.1s", +0.10, false));
            sync_row.Children().Append(make_sync_btn(L"Reset", 0.0, true));
            sync_pill.Child(sync_row);
            root.Children().Append(sync_pill);
            ui->lyrics_sync_pill = sync_pill;
            ui->lyrics_sync_label_txt = sync_lbl;

            // Wake top chrome smoothly whenever pointer moves anywhere over Cinema stage
            viz_last_pointer_move = std::chrono::steady_clock::now();
            viz_chrome_opacity = 1.0;
            root.PointerMoved([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                viz_last_pointer_move = std::chrono::steady_clock::now();
            });
            (void)cinema_surface;

            // Hook Escape (+ live '[' / ']' / '0' lyric sync shortcuts in Lyrics Cinema) cleanly!
            if (auto esc_el = main_window.Content().try_as<mux::UIElement>()) {
                try {
                    viz_esc_token = esc_el.PreviewKeyDown(
                        [this, alive_ref](auto const&, mux::Input::KeyRoutedEventArgs const& args) {
                            if (!alive_ref->load(std::memory_order_acquire)) return;
                            try {
                                if (!visualizer_open.load(std::memory_order_acquire)) return;
                                const auto k = args.Key();
                                if (k == winrt::Windows::System::VirtualKey::Escape) {
                                    args.Handled(true);
                                    teardown_visualizer_on_ui_thread();
                                } else if (visualizer_mode.load(std::memory_order_acquire) == 3u) {
                                    const int vk = static_cast<int>(k);
                                    double delta = 0.0;
                                    bool do_reset = false;
                                    bool matched = false;
                                    if (vk == VK_OEM_4) { delta = -0.10; matched = true; }      // '[' later
                                    else if (vk == VK_OEM_6) { delta = +0.10; matched = true; } // ']' earlier
                                    else if (k == winrt::Windows::System::VirtualKey::Number0) { do_reset = true; matched = true; }
                                    if (matched) {
                                        args.Handled(true);
                                        LyricSyncAdjustCallback acb;
                                        {
                                            std::scoped_lock lk(viz_lyric_cb_mu);
                                            acb = lyric_sync_adjust_cb;
                                        }
                                        if (acb) {
                                            const double new_off = acb(delta, do_reset);
                                            if (viz_ui && viz_ui->lyrics_sync_label_txt) {
                                                viz_ui->lyrics_sync_label_txt.Text(format_sync_offset_label(new_off));
                                            }
                                            update_lyrics_cinema_from_live_clock_on_ui_thread();
                                        }
                                    }
                                }
                            } catch (...) {}
                        });
                    viz_esc_target = winrt::make_weak(esc_el);
                    viz_esc_hooked = true;
                } catch (...) {}
            }

            span_all_grid_cells(host, root);
            muxc::Canvas::SetZIndex(root, 150);
            host.Children().Append(root);

            viz_host_grid = winrt::make_weak(host);
            ui->root_grid = root;
            viz_ui = std::move(ui);
            visualizer_open.store(true, std::memory_order_release);
            viz_smooth_spec.fill(0.0f);
            viz_peak_hold.fill(0.0f);
            viz_prev_scope.fill(0.0f);
            viz_smooth_beat = 0.0f;
            viz_meta_tick_div = 8; // Trigger immediate metadata + lyrics populate on first tick

            ensure_audio_shm_open();
            if (auto* s = audio_shm.get()) {
                s->visualizer_enabled.store(std::uint8_t{1}, std::memory_order_release);
                s->visualizer_mode.store(clamped_mode, std::memory_order_release);
            }

            update_visualizer_mode_ui_on_ui_thread(clamped_mode);
            probe_live_playback_on_ui_thread();
            refresh_visualizer_lyrics_on_ui_thread();
            tick_visualizer_on_ui_thread();

            if (dispatcher) {
                if (!viz_timer) {
                    viz_timer = dispatcher.CreateTimer();
                    viz_timer.Interval(std::chrono::milliseconds(16)); // 60 fps sub-frame sync, active ONLY while visualizer is visible!
                    viz_timer.IsRepeating(true);
                    viz_timer.Tick([this, alive_ref](auto const&, auto const&) {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        try {
                            tick_visualizer_on_ui_thread();
                        } catch (...) {}
                    });
                }
                viz_timer.Start();
            }
        } catch (const winrt::hresult_error& ex) {
            log("CinemaVisualizer build hresult_error: " + std::to_string(ex.code().value));
            teardown_visualizer_on_ui_thread();
        } catch (...) {
            log("CinemaVisualizer build unknown exception.");
            teardown_visualizer_on_ui_thread();
        }
    }

    // -------------------------------------------------------------------------
    // Native Playbar Sing Microphone Button (#BETTERAM_PlaybarSingBtn) &
    // Floating BetterAM Sing Pro Popover (#BETTERAM_SingPopover, ZIndex=165)
    // -------------------------------------------------------------------------

    void notify_sing_changed() {
        SingChangeCallback cb_copy;
        {
            std::scoped_lock lk(sing_cb_mu);
            cb_copy = sing_change_cb;
        }
        if (cb_copy) {
            try {
                cb_copy();
            } catch (...) {}
        }
    }

    void clear_sing_popover_refs() {
        sing_popover_host_grid = nullptr;
        if (sing_ui) {
            sing_ui->clear_popover();
        }
        sing_last_vocal_pct = -1;
        sing_last_inst_pct = -1;
        sing_last_reverb_pct = -1;
    }

    void refresh_playbar_sing_button_style_on_ui_thread() {
        if (!sing_ui || !sing_ui->playbar_btn) return;
        auto& btn = sing_ui->playbar_btn;

        ensure_audio_shm_open();
        bool sing_active = false;
        if (const auto* s = audio_shm.get()) {
            sing_active = (s->sing_karaoke_enabled.load(std::memory_order_acquire) != 0u) ||
                          (s->sing_vocal_isolate.load(std::memory_order_acquire) != 0u);
        }
        const bool is_open = sing_popover_open.load(std::memory_order_acquire);
        const EffectivePalette pal = resolve_effective_palette();

        try {
            if (sing_btn_in_transport_grid) {
                const double right_m = (active_fx.playbar_position == 0u) ? 148.0 : 12.0;
                btn.Margin(mux::Thickness{0.0, 0.0, right_m, 0.0});
            }
            auto apply_mic_brush = [&](const muxm::SolidColorBrush& br) {
                if (sing_ui->playbar_mic_capsule) sing_ui->playbar_mic_capsule.Fill(br);
                if (sing_ui->playbar_mic_cup) sing_ui->playbar_mic_cup.Stroke(br);
                if (sing_ui->playbar_mic_stem) sing_ui->playbar_mic_stem.Fill(br);
                if (sing_ui->playbar_mic_base) sing_ui->playbar_mic_base.Fill(br);
            };
            if (sing_active) {
                const auto fg_c = contrast_ink_for_bg(pal.accent);
                const muxm::SolidColorBrush fg_br(fg_c);
                btn.Background(muxm::SolidColorBrush(to_winrt_color(pal.accent)));
                btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                btn.Foreground(fg_br);
                apply_mic_brush(fg_br);
                if (sing_ui->playbar_dot) {
                    sing_ui->playbar_dot.Background(fg_br);
                    sing_ui->playbar_dot.Visibility(mux::Visibility::Visible);
                }
            } else if (is_open) {
                const muxm::SolidColorBrush fg_br(to_winrt_color(pal.ink_primary));
                btn.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.elevated, 224))));
                btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                btn.Foreground(fg_br);
                apply_mic_brush(fg_br);
                if (sing_ui->playbar_dot) {
                    sing_ui->playbar_dot.Visibility(mux::Visibility::Collapsed);
                }
            } else {
                const muxm::SolidColorBrush fg_br(to_winrt_color(pal.ink_secondary));
                btn.Background(muxm::SolidColorBrush(wui::Color{0, 0, 0, 0}));
                btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                btn.Foreground(fg_br);
                apply_mic_brush(fg_br);
                if (sing_ui->playbar_dot) {
                    sing_ui->playbar_dot.Visibility(mux::Visibility::Collapsed);
                }
            }
        } catch (...) {}
    }

    void stop_all_xaml_timers_on_ui_thread() {
        auto stop_t = [](auto& t) {
            if (t) {
                try { t.Stop(); } catch (...) {}
                t = nullptr;
            }
        };
        stop_t(nav_restyle_timer);
        stop_t(scroll_sync_timer);
        stop_t(mini_restyle_timer);
        stop_t(fx_anim_timer);
        stop_t(playback_poll_timer);
        stop_t(theme_anim_timer);
        stop_t(viz_timer);
        stop_t(toast_timer);
        stop_t(ab_loop_timer);
        stop_t(sing_popover_timer);
        stop_t(sing_persist_timer);
    }

    void on_main_window_closed_on_ui_thread() {
        if (window_closing) return;
        window_closing = true;
        alive->store(false, std::memory_order_release);
        stop_all_xaml_timers_on_ui_thread();
        theme_anim_active = false;
        theme_veil_parent = nullptr;
        theme_veil_grid = nullptr;
        theme_veil_curtain = nullptr;
        theme_veil_curtain_xform = nullptr;
        theme_veil_sweep = nullptr;
        theme_veil_sweep_xform = nullptr;
        if (exchange_ui) {
            try { exchange_ui->shutdown_on_ui_thread(); } catch (...) {}
        }
        detach_miniplayer_closed_hook();
        if (main_closed_hooked && main_window) {
            try { main_window.Closed(main_closed_token); } catch (...) {}
        }
        main_closed_hooked = false;
        main_closed_token = {};
        main_saved.clear();
        mini_saved.clear();
        fx_saved = {};
        content_frame = nullptr;
        modal_presenter = nullptr;
        mini_window = nullptr;
        mini_window_abi = nullptr;
        if (viz_ui) viz_ui.reset();
        if (sing_ui) {
            sing_ui->clear_playbar();
            sing_ui->clear_popover();
        }
        main_window = nullptr;
        log("MainWindow.Closed received; stopped all XAML timers and released WinUI references cleanly.");
    }

    void ensure_playbar_sing_button_mounted_on_ui_thread() {
        if (window_closing || !alive->load(std::memory_order_acquire) || !main_window || !sing_ui) return;
        try {
            if (auto root_fe = main_window.Content().try_as<mux::FrameworkElement>()) {
                sing_root_el = winrt::make_weak(root_fe);
            }
        } catch (...) {}

        if (sing_ui->playbar_btn) {
            try {
                if (muxm::VisualTreeHelper::GetParent(sing_ui->playbar_btn)) {
                    refresh_playbar_sing_button_style_on_ui_thread();
                    return;
                }
            } catch (...) {}
            sing_ui->clear_playbar();
            sing_btn_host_panel = nullptr;
        }

        try {
            auto root_dep = main_window.Content().try_as<mux::DependencyObject>();
            if (!root_dep) return;

            muxc::Panel host_panel{nullptr};
            mux::FrameworkElement lyrics_anchor{nullptr};
            bool in_transport_grid = false;

            auto transport_fe = find_named_element(root_dep, L"TransportBar", 2000);
            if (transport_fe) {
                lyrics_anchor = find_named_element(transport_fe, L"LyricsToggleButton", 400);
            }
            if (!lyrics_anchor) {
                lyrics_anchor = find_named_element(root_dep, L"LyricsToggleButton", 2000);
            }
            if (lyrics_anchor) {
                if (auto lp = muxm::VisualTreeHelper::GetParent(lyrics_anchor).try_as<muxc::StackPanel>()) {
                    host_panel = lp.as<muxc::Panel>();
                }
            }
            if (!host_panel) {
                if (auto nptb = find_named_element(transport_fe ? transport_fe.as<mux::DependencyObject>() : root_dep,
                                                   L"NowPlayingToggleButtons", 1200)) {
                    if (auto sp = nptb.try_as<muxc::StackPanel>()) {
                        host_panel = sp.as<muxc::Panel>();
                    }
                }
            }
            if (!host_panel && transport_fe) {
                if (auto tg = transport_fe.try_as<muxc::Grid>()) {
                    host_panel = tg.as<muxc::Panel>();
                    in_transport_grid = true;
                }
            }
            if (!host_panel) return;

            remove_named_children_from_panel(host_panel, L"BETTERAM_PlaybarSingBtn");

            muxc::Button btn;
            btn.Name(L"BETTERAM_PlaybarSingBtn");
            btn.Width(32.0);
            btn.Height(32.0);
            btn.MinWidth(32.0);
            btn.MinHeight(32.0);
            btn.Padding(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            btn.CornerRadius(mux::CornerRadius{6.0, 6.0, 6.0, 6.0});
            btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            btn.VerticalAlignment(mux::VerticalAlignment::Center);
            if (in_transport_grid) {
                btn.HorizontalAlignment(mux::HorizontalAlignment::Right);
                const double right_m = (active_fx.playbar_position == 0u) ? 148.0 : 12.0;
                btn.Margin(mux::Thickness{0.0, 0.0, right_m, 0.0});
                if (auto tg = host_panel.try_as<muxc::Grid>()) {
                    span_all_grid_cells(tg, btn);
                }
            } else {
                btn.Margin(mux::Thickness{2.0, 0.0, 4.0, 0.0});
            }

            muxc::Grid icon_box;
            icon_box.Width(26.0);
            icon_box.Height(26.0);

            // Crisp font-independent 16x16 vector microphone (immune to Apple Music's private icon font overrides!)
            muxc::Canvas mic_canvas;
            mic_canvas.Width(16.0);
            mic_canvas.Height(16.0);
            mic_canvas.HorizontalAlignment(mux::HorizontalAlignment::Center);
            mic_canvas.VerticalAlignment(mux::VerticalAlignment::Center);

            mux::Shapes::Rectangle mic_capsule;
            mic_capsule.Width(5.5);
            mic_capsule.Height(8.5);
            mic_capsule.RadiusX(2.75);
            mic_capsule.RadiusY(2.75);
            muxc::Canvas::SetLeft(mic_capsule, 5.25);
            muxc::Canvas::SetTop(mic_capsule, 1.0);

            mux::Shapes::Path mic_cup;
            mic_cup.StrokeThickness(1.45);
            mic_cup.StrokeStartLineCap(muxm::PenLineCap::Round);
            mic_cup.StrokeEndLineCap(muxm::PenLineCap::Round);
            muxm::PathGeometry cup_geo;
            muxm::PathFigure cup_fig;
            cup_fig.StartPoint(winrt::Windows::Foundation::Point{3.0f, 6.8f});
            cup_fig.IsClosed(false);
            muxm::LineSegment cup_l1;
            cup_l1.Point(winrt::Windows::Foundation::Point{3.0f, 7.6f});
            muxm::ArcSegment cup_arc;
            cup_arc.Point(winrt::Windows::Foundation::Point{13.0f, 7.6f});
            cup_arc.Size(winrt::Windows::Foundation::Size{5.0f, 4.6f});
            cup_arc.SweepDirection(muxm::SweepDirection::Counterclockwise);
            cup_arc.IsLargeArc(false);
            muxm::LineSegment cup_l2;
            cup_l2.Point(winrt::Windows::Foundation::Point{13.0f, 6.8f});
            cup_fig.Segments().Append(cup_l1);
            cup_fig.Segments().Append(cup_arc);
            cup_fig.Segments().Append(cup_l2);
            cup_geo.Figures().Append(cup_fig);
            mic_cup.Data(cup_geo);

            mux::Shapes::Rectangle mic_stem;
            mic_stem.Width(1.5);
            mic_stem.Height(2.6);
            muxc::Canvas::SetLeft(mic_stem, 7.25);
            muxc::Canvas::SetTop(mic_stem, 12.1);

            mux::Shapes::Rectangle mic_base;
            mic_base.Width(6.5);
            mic_base.Height(1.5);
            mic_base.RadiusX(0.75);
            mic_base.RadiusY(0.75);
            muxc::Canvas::SetLeft(mic_base, 4.75);
            muxc::Canvas::SetTop(mic_base, 14.1);

            mic_canvas.Children().Append(mic_capsule);
            mic_canvas.Children().Append(mic_cup);
            mic_canvas.Children().Append(mic_stem);
            mic_canvas.Children().Append(mic_base);

            muxc::Border active_dot;
            active_dot.Width(5.0);
            active_dot.Height(5.0);
            active_dot.CornerRadius(mux::CornerRadius{2.5, 2.5, 2.5, 2.5});
            active_dot.HorizontalAlignment(mux::HorizontalAlignment::Right);
            active_dot.VerticalAlignment(mux::VerticalAlignment::Top);
            active_dot.Margin(mux::Thickness{0.0, 1.0, 1.0, 0.0});
            active_dot.Visibility(mux::Visibility::Collapsed);

            icon_box.Children().Append(mic_canvas);
            icon_box.Children().Append(active_dot);
            btn.Content(icon_box);

            try {
                muxc::ToolTipService::SetToolTip(
                    btn, winrt::box_value(L"BetterAM Sing \u2014 Live Karaoke, Vocals & Mic"));
            } catch (...) {}

            auto alive_ref = alive;
            btn.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try {
                    toggle_sing_popover_on_ui_thread();
                } catch (...) {}
            });

            bool inserted = false;
            if (!in_transport_grid && lyrics_anchor) {
                auto children = host_panel.Children();
                const std::uint32_t count = children.Size();
                void* lyrics_abi = winrt::get_abi(lyrics_anchor);
                for (std::uint32_t i = 0u; i < count; ++i) {
                    if (auto ch = children.GetAt(i)) {
                        if (auto fe = ch.try_as<mux::FrameworkElement>()) {
                            if (winrt::get_abi(fe) == lyrics_abi) {
                                children.InsertAt(i, btn);
                                inserted = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (!inserted) {
                host_panel.Children().Append(btn);
            }

            sing_btn_in_transport_grid = in_transport_grid;
            sing_btn_host_panel = winrt::make_weak(host_panel);
            sing_ui->playbar_btn = btn;
            sing_ui->playbar_mic_capsule = mic_capsule;
            sing_ui->playbar_mic_cup = mic_cup;
            sing_ui->playbar_mic_stem = mic_stem;
            sing_ui->playbar_mic_base = mic_base;
            sing_ui->playbar_dot = active_dot;
            refresh_playbar_sing_button_style_on_ui_thread();
            log("Mounted native #BETTERAM_PlaybarSingBtn into Apple Music transport bar.");
        } catch (const winrt::hresult_error& ex) {
            log("ensure_playbar_sing_button hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {}
    }

    void update_sing_popover_anchor_on_ui_thread() {
        if (!sing_ui || !sing_ui->popover_border) return;
        auto& pop = sing_ui->popover_border;
        try {
            pop.HorizontalAlignment(mux::HorizontalAlignment::Right);
            if (active_fx.playbar_position == 1u) {
                pop.VerticalAlignment(mux::VerticalAlignment::Bottom);
                pop.Margin(mux::Thickness{16.0, 16.0, 18.0, 68.0});
            } else if (active_fx.playbar_position == 2u) {
                pop.VerticalAlignment(mux::VerticalAlignment::Bottom);
                pop.Margin(mux::Thickness{16.0, 16.0, 18.0, 86.0});
            } else {
                pop.VerticalAlignment(mux::VerticalAlignment::Top);
                const double top_m = active_fx.floating_pill_bar ? 68.0 : 60.0;
                pop.Margin(mux::Thickness{16.0, top_m, 18.0, 16.0});
            }
        } catch (...) {}
    }

    void teardown_sing_popover_on_ui_thread() {
        if (sing_popover_timer) {
            try { sing_popover_timer.Stop(); } catch (...) {}
        }
        if (sing_esc_hooked) {
            if (auto target = sing_esc_target.get()) {
                try { target.PreviewKeyDown(sing_esc_token); } catch (...) {}
            }
            sing_esc_hooked = false;
            sing_esc_token = {};
            sing_esc_target = nullptr;
        }
        if (auto host = sing_popover_host_grid.get()) {
            remove_named_children_from_panel(host, L"BETTERAM_SingPopover");
        }
        if (auto root_grid = find_main_window_root_grid(main_window)) {
            remove_named_children_from_panel(root_grid, L"BETTERAM_SingPopover");
        }
        clear_sing_popover_refs();
        sing_popover_open.store(false, std::memory_order_release);
        refresh_playbar_sing_button_style_on_ui_thread();
    }

    void toggle_sing_popover_on_ui_thread() {
        if (sing_popover_open.load(std::memory_order_acquire) && sing_ui && sing_ui->popover_border) {
            teardown_sing_popover_on_ui_thread();
        } else {
            build_sing_popover_on_ui_thread();
        }
    }

    void step_sing_pitch_on_ui_thread(int delta) {
        ensure_audio_shm_open();
        if (auto* s = audio_shm.get()) {
            const int cur = static_cast<int>(s->sing_pitch_semitones.load(std::memory_order_acquire));
            const int next = std::clamp(cur + delta, -6, 6);
            s->sing_pitch_semitones.store(static_cast<std::int8_t>(next), std::memory_order_release);
            s->control_generation.fetch_add(1ULL, std::memory_order_acq_rel);
        }
        sync_sing_popover_controls_from_shm_on_ui_thread(false);
        notify_sing_changed();
    }

    void set_sing_pitch_on_ui_thread(int semitones) {
        ensure_audio_shm_open();
        if (auto* s = audio_shm.get()) {
            const int next = std::clamp(semitones, -6, 6);
            s->sing_pitch_semitones.store(static_cast<std::int8_t>(next), std::memory_order_release);
            s->control_generation.fetch_add(1ULL, std::memory_order_acq_rel);
        }
        sync_sing_popover_controls_from_shm_on_ui_thread(false);
        notify_sing_changed();
    }

    void sync_sing_popover_controls_from_shm_on_ui_thread(bool force_sliders) {
        if (!sing_ui || !sing_ui->popover_border) return;
        ensure_audio_shm_open();

        bool karaoke_on = false;
        bool isolate_on = false;
        std::uint8_t engine_mode = 0u;
        float vocal_lvl = 0.15f;
        float inst_lvl = 1.0f;
        int pitch_st = 0;
        bool mic_on = false;
        float mic_reverb = 0.35f;
        bool voc_ft_ready = false;
        bool inst_hq_ready = false;

        if (const auto* s = audio_shm.get()) {
            karaoke_on = (s->sing_karaoke_enabled.load(std::memory_order_acquire) != 0u);
            isolate_on = (s->sing_vocal_isolate.load(std::memory_order_acquire) != 0u);
            engine_mode = s->sing_engine_mode.load(std::memory_order_acquire);
            if (engine_mode > 2u) engine_mode = 0u;
            const float vl = s->sing_vocal_level.load(std::memory_order_acquire);
            vocal_lvl = std::isfinite(vl) ? std::clamp(vl, 0.0f, 1.5f) : 0.15f;
            const float il = s->sing_inst_level.load(std::memory_order_acquire);
            inst_lvl = std::isfinite(il) ? std::clamp(il, 0.0f, 1.5f) : 1.0f;
            pitch_st = std::clamp(static_cast<int>(s->sing_pitch_semitones.load(std::memory_order_acquire)), -6, 6);
            mic_on = (s->sing_mic_enabled.load(std::memory_order_acquire) != 0u);
            const float rv = s->sing_mic_reverb.load(std::memory_order_acquire);
            mic_reverb = std::isfinite(rv) ? std::clamp(rv, 0.0f, 1.0f) : 0.35f;
            voc_ft_ready = (s->sing_model_voc_ft_ready.load(std::memory_order_acquire) != 0u);
            inst_hq_ready = (s->sing_model_inst_hq_ready.load(std::memory_order_acquire) != 0u);
        }

        const bool sing_on = karaoke_on || isolate_on;
        const int vocal_pct = std::clamp(static_cast<int>(std::lround(static_cast<double>(vocal_lvl) * 100.0)), 0, 150);
        const int inst_pct = std::clamp(static_cast<int>(std::lround(static_cast<double>(inst_lvl) * 100.0)), 0, 150);
        const int reverb_pct = std::clamp(static_cast<int>(std::lround(static_cast<double>(mic_reverb) * 100.0)), 0, 100);

        const EffectivePalette pal = resolve_effective_palette();
        const auto accent_fg = contrast_ink_for_bg(pal.accent);
        const auto idle_bg = to_winrt_color(with_alpha(pal.is_light ? pal.canvas : pal.surface, 232));
        const auto sel_neutral_bg = to_winrt_color(with_alpha(pal.is_light ? pal.ink_primary : pal.elevated, pal.is_light ? 24 : 255));
        const auto accent_bg = to_winrt_color(pal.accent);
        const auto ink_p = to_winrt_color(pal.ink_primary);
        const auto ink_s = to_winrt_color(pal.ink_secondary);

        struct ScopedSyncFlag {
            bool& flag;
            explicit ScopedSyncFlag(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedSyncFlag() { flag = false; }
            ScopedSyncFlag(const ScopedSyncFlag&) = delete;
            ScopedSyncFlag& operator=(const ScopedSyncFlag&) = delete;
        };
        ScopedSyncFlag sync_guard(sing_ui_syncing);

        try {
            if (sing_ui->pop_master_btn) {
                sing_ui->pop_master_btn.Content(winrt::box_value(sing_on ? L"Disable Sing" : L"Enable Sing"));
                sing_ui->pop_master_btn.Background(muxm::SolidColorBrush(sing_on ? accent_bg : idle_bg));
                sing_ui->pop_master_btn.Foreground(muxm::SolidColorBrush(sing_on ? accent_fg : ink_p));
                sing_ui->pop_master_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            }

            for (std::size_t m = 0u; m < 3u; ++m) {
                if (sing_ui->pop_mode_btns[m]) {
                    const bool sel = (m == static_cast<std::size_t>(engine_mode));
                    sing_ui->pop_mode_btns[m].Background(muxm::SolidColorBrush(sel ? sel_neutral_bg : idle_bg));
                    sing_ui->pop_mode_btns[m].Foreground(muxm::SolidColorBrush(sel ? ink_p : ink_s));
                    sing_ui->pop_mode_btns[m].BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                }
            }

            if (sing_ui->pop_model_hint_txt) {
                std::wstring htxt;
                if (engine_mode == 1u && !voc_ft_ready) {
                    htxt = L"Studio AI model not downloaded yet (using instant mode).";
                } else if (engine_mode == 2u && !inst_hq_ready) {
                    htxt = L"Instrumental HQ model not downloaded yet (using instant mode).";
                } else if (!voc_ft_ready && !inst_hq_ready) {
                    htxt = L"Download AI vocal models in BetterAM > Lyrics & Sing.";
                }
                if (sing_ui->pop_model_hint_txt.Text() != htxt) sing_ui->pop_model_hint_txt.Text(htxt);
                sing_ui->pop_model_hint_txt.Visibility(htxt.empty() ? mux::Visibility::Collapsed : mux::Visibility::Visible);
            }

            // Highlight matching Quick Mix Preset cleanly with tonal fill (zero wireframe border)
            int matched_preset = -1;
            if (sing_on) {
                if (!isolate_on && vocal_pct <= 2 && std::abs(inst_pct - 100) <= 3) matched_preset = 0;
                else if (!isolate_on && std::abs(vocal_pct - 20) <= 3 && std::abs(inst_pct - 100) <= 3) matched_preset = 1;
                else if (isolate_on && std::abs(vocal_pct - 100) <= 3 && inst_pct <= 2) matched_preset = 2;
                else if (!isolate_on && std::abs(vocal_pct - 135) <= 4 && std::abs(inst_pct - 85) <= 4) matched_preset = 3;
            }
            for (std::size_t p = 0u; p < 4u; ++p) {
                const bool sel = (static_cast<int>(p) == matched_preset);
                if (sing_ui->pop_preset_btns[p]) {
                    sing_ui->pop_preset_btns[p].Background(muxm::SolidColorBrush(
                        sel ? sel_neutral_bg : idle_bg));
                    sing_ui->pop_preset_btns[p].BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                }
                if (sing_ui->pop_preset_title_txts[p]) {
                    sing_ui->pop_preset_title_txts[p].Foreground(
                        muxm::SolidColorBrush(sel ? to_winrt_color(pal.accent) : ink_p));
                }
                if (sing_ui->pop_preset_sub_txts[p]) {
                    sing_ui->pop_preset_sub_txts[p].Foreground(muxm::SolidColorBrush(ink_s));
                }
            }

            if (force_sliders || vocal_pct != sing_last_vocal_pct) {
                sing_last_vocal_pct = vocal_pct;
                if (sing_ui->pop_vocal_slider) {
                    sing_ui->pop_vocal_slider.Value(static_cast<double>(vocal_pct));
                }
                if (sing_ui->pop_vocal_val_txt) {
                    const std::wstring wv = std::to_wstring(vocal_pct) + L"%";
                    if (sing_ui->pop_vocal_val_txt.Text() != wv) sing_ui->pop_vocal_val_txt.Text(wv);
                }
            }
            if (force_sliders || inst_pct != sing_last_inst_pct) {
                sing_last_inst_pct = inst_pct;
                if (sing_ui->pop_inst_slider) {
                    sing_ui->pop_inst_slider.Value(static_cast<double>(inst_pct));
                }
                if (sing_ui->pop_inst_val_txt) {
                    const std::wstring wi = std::to_wstring(inst_pct) + L"%";
                    if (sing_ui->pop_inst_val_txt.Text() != wi) sing_ui->pop_inst_val_txt.Text(wi);
                }
            }
            if (force_sliders || reverb_pct != sing_last_reverb_pct) {
                sing_last_reverb_pct = reverb_pct;
                if (sing_ui->pop_reverb_slider) {
                    sing_ui->pop_reverb_slider.Value(static_cast<double>(reverb_pct));
                }
                if (sing_ui->pop_reverb_val_txt) {
                    const std::wstring wr = std::to_wstring(reverb_pct) + L"%";
                    if (sing_ui->pop_reverb_val_txt.Text() != wr) sing_ui->pop_reverb_val_txt.Text(wr);
                }
            }

            if (sing_ui->pop_pitch_txt) {
                std::wstring pstr;
                if (pitch_st > 0) pstr = L"+" + std::to_wstring(pitch_st) + L" st";
                else pstr = std::to_wstring(pitch_st) + L" st";
                if (sing_ui->pop_pitch_txt.Text() != pstr) sing_ui->pop_pitch_txt.Text(pstr);
                sing_ui->pop_pitch_txt.Foreground(muxm::SolidColorBrush(pitch_st != 0 ? accent_fg : ink_p));
            }
            if (sing_ui->pop_pitch_badge) {
                sing_ui->pop_pitch_badge.Background(muxm::SolidColorBrush(pitch_st != 0 ? accent_bg : idle_bg));
                sing_ui->pop_pitch_badge.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            }

            if (sing_ui->pop_mic_btn) {
                sing_ui->pop_mic_btn.Content(winrt::box_value(mic_on ? L"Mic Sing-Along: ON" : L"Mic Sing-Along"));
                sing_ui->pop_mic_btn.Background(muxm::SolidColorBrush(mic_on ? accent_bg : idle_bg));
                sing_ui->pop_mic_btn.Foreground(muxm::SolidColorBrush(mic_on ? accent_fg : ink_p));
                sing_ui->pop_mic_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            }
        } catch (...) {}

        refresh_playbar_sing_button_style_on_ui_thread();
    }

    void tick_sing_popover_on_ui_thread() {
        if (!sing_popover_open.load(std::memory_order_acquire) || !sing_ui || !sing_ui->popover_border) {
            if (sing_popover_timer) {
                try { sing_popover_timer.Stop(); } catch (...) {}
            }
            return;
        }

        ensure_audio_shm_open();
        bool sing_on = false;
        bool neural_active = false;
        bool gpu_dml = false;
        float infer_ms = 0.0f;
        bool mic_on = false;
        float mic_db = -96.0f;
        float pitch_hz = 0.0f;
        float pitch_cents = 0.0f;
        std::uint32_t note_packed = 0x00002D2Du;

        if (const auto* s = audio_shm.get()) {
            sing_on = (s->sing_karaoke_enabled.load(std::memory_order_acquire) != 0u) ||
                      (s->sing_vocal_isolate.load(std::memory_order_acquire) != 0u);
            neural_active = (s->sing_neural_active.load(std::memory_order_acquire) != 0u);
            gpu_dml = (s->sing_gpu_directml.load(std::memory_order_acquire) != 0u);
            const float ms = s->sing_inference_ms.load(std::memory_order_relaxed);
            infer_ms = std::isfinite(ms) ? std::clamp(ms, 0.0f, 9999.0f) : 0.0f;
            mic_on = (s->sing_mic_enabled.load(std::memory_order_acquire) != 0u);
            const float db = s->sing_mic_level_db.load(std::memory_order_relaxed);
            mic_db = std::isfinite(db) ? std::clamp(db, -96.0f, 6.0f) : -96.0f;
            const float hz = s->sing_pitch_hz.load(std::memory_order_relaxed);
            pitch_hz = std::isfinite(hz) ? std::clamp(hz, 0.0f, 4000.0f) : 0.0f;
            const float cts = s->sing_pitch_cents.load(std::memory_order_relaxed);
            pitch_cents = std::isfinite(cts) ? std::clamp(cts, -50.0f, 50.0f) : 0.0f;
            note_packed = s->sing_pitch_note_packed.load(std::memory_order_relaxed);
        }

        const EffectivePalette pal = resolve_effective_palette();

        try {
            // 1. Live Header Status Badge ("Neural GPU • 22 ms" / "Neural CPU • 34 ms" / "Instant DSP" / "Off")
            std::wstring status_text;
            bool badge_accent = false;
            if (!sing_on) {
                status_text = L"Off";
            } else if (neural_active) {
                badge_accent = true;
                const int ms_i = static_cast<int>(std::lround(static_cast<double>(infer_ms)));
                status_text = gpu_dml ? L"Neural GPU" : L"Neural CPU";
                if (ms_i > 0) {
                    status_text += L" \u2022 " + std::to_wstring(ms_i) + L" ms";
                }
            } else {
                badge_accent = true;
                status_text = L"Instant DSP";
            }
            if (sing_ui->pop_status_txt) {
                if (sing_ui->pop_status_txt.Text() != status_text) sing_ui->pop_status_txt.Text(status_text);
                sing_ui->pop_status_txt.Foreground(muxm::SolidColorBrush(
                    badge_accent ? to_winrt_color(pal.accent) : to_winrt_color(pal.ink_secondary)));
            }
            if (sing_ui->pop_status_pill) {
                sing_ui->pop_status_pill.Background(muxm::SolidColorBrush(to_winrt_color(
                    badge_accent ? with_alpha(pal.accent, pal.is_light ? 34 : 46)
                                 : with_alpha(pal.surface, 200))));
                sing_ui->pop_status_pill.BorderBrush(muxm::SolidColorBrush(to_winrt_color(
                    badge_accent ? with_alpha(pal.accent, 170)
                                 : with_alpha(pal.hairline, 130))));
            }

            // 2. Live Sung Note & Pitch Meter ("Note: A4 (+3c)")
            const auto note_chars = unpack_sing_note4(note_packed);
            const std::string note_str(note_chars.data());
            const bool voiced = (pitch_hz > 20.0f && !note_str.empty() && note_str != "--");

            if (sing_ui->pop_note_txt) {
                std::wstring ntxt = L"Note: --";
                wui::Color ncolor = to_winrt_color(pal.ink_primary);
                if (voiced) {
                    const int cents_i = static_cast<int>(std::lround(static_cast<double>(pitch_cents)));
                    std::ostringstream oss;
                    oss << "Note: " << note_str << " (" << (cents_i >= 0 ? "+" : "") << cents_i << "c)";
                    ntxt = utf8_to_wide(oss.str());
                    const int abs_c = std::abs(cents_i);
                    if (abs_c <= 12) {
                        ncolor = wui::Color{255, 52, 211, 153}; // Crisp emerald on-pitch
                    } else if (abs_c <= 28) {
                        ncolor = wui::Color{255, 251, 191, 36}; // Warm amber slight drift
                    } else {
                        ncolor = to_winrt_color(pal.accent);
                    }
                }
                if (sing_ui->pop_note_txt.Text() != ntxt) sing_ui->pop_note_txt.Text(ntxt);
                sing_ui->pop_note_txt.Foreground(muxm::SolidColorBrush(ncolor));
            }
            if (sing_ui->pop_pitch_hz_txt) {
                std::wstring htxt;
                if (voiced) {
                    htxt = std::to_wstring(static_cast<int>(std::lround(static_cast<double>(pitch_hz)))) + L" Hz";
                } else {
                    htxt = mic_on ? L"Listening..." : L"Mic Off";
                }
                if (sing_ui->pop_pitch_hz_txt.Text() != htxt) sing_ui->pop_pitch_hz_txt.Text(htxt);
            }

            // 3. Live Mic Input Level Bar + dB Readout
            if (sing_ui->pop_mic_db_txt) {
                std::wstring dtxt;
                if (!mic_on) {
                    dtxt = L"Off";
                } else if (mic_db <= -85.0f) {
                    dtxt = L"Muted";
                } else {
                    dtxt = std::to_wstring(static_cast<int>(std::lround(static_cast<double>(mic_db)))) + L" dB";
                }
                if (sing_ui->pop_mic_db_txt.Text() != dtxt) sing_ui->pop_mic_db_txt.Text(dtxt);
            }
            if (sing_ui->pop_mic_bar) {
                double track_w = 324.0;
                if (sing_ui->pop_mic_track) {
                    const double aw = sing_ui->pop_mic_track.ActualWidth();
                    if (std::isfinite(aw) && aw > 40.0) track_w = aw;
                }
                const double norm = mic_on ? std::clamp((static_cast<double>(mic_db) + 60.0) / 60.0, 0.0, 1.0) : 0.0;
                sing_ui->pop_mic_bar.Width(track_w * norm);
                const wui::Color bar_c = (mic_db > -6.0f && mic_on)
                                             ? wui::Color{255, 244, 63, 94}
                                             : (mic_db > -18.0f && mic_on)
                                                   ? wui::Color{255, 52, 211, 153}
                                                   : to_winrt_color(pal.accent);
                sing_ui->pop_mic_bar.Background(muxm::SolidColorBrush(bar_c));
            }
        } catch (...) {}

        sync_sing_popover_controls_from_shm_on_ui_thread(false);
    }

    void build_sing_popover_on_ui_thread() {
        if (!main_window || !sing_ui) return;
        teardown_sing_popover_on_ui_thread();

        auto host = find_main_window_root_grid(main_window);
        if (!host) return;

        try {
            if (auto root_fe = main_window.Content().try_as<mux::FrameworkElement>()) {
                sing_root_el = winrt::make_weak(root_fe);
            }
        } catch (...) {}

        const EffectivePalette pal = resolve_effective_palette();
        const auto card_bg = with_alpha(pal.is_light ? pal.surface : pal.elevated, 250);
        const auto section_bg = with_alpha(pal.is_light ? pal.canvas : pal.surface, 224);
        const auto border_c = with_alpha(blend_rgb(pal.accent, pal.hairline, 0.56f), 215);
        const auto hairline_c = with_alpha(pal.hairline, 145);

        try {
            muxc::Border pop;
            pop.Name(L"BETTERAM_SingPopover");
            pop.Width(376.0);
            pop.MaxHeight(580.0);
            pop.CornerRadius(mux::CornerRadius{14.0, 14.0, 14.0, 14.0});
            pop.Background(muxm::SolidColorBrush(to_winrt_color(card_bg)));
            pop.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            (void)border_c;
            (void)hairline_c;

            muxc::ScrollViewer sv;
            sv.VerticalScrollBarVisibility(muxc::ScrollBarVisibility::Auto);
            sv.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
            sv.Padding(mux::Thickness{14.0, 12.0, 14.0, 14.0});

            muxc::StackPanel body;
            body.Spacing(10.0);

            auto alive_ref = alive;

            // Helper: crisp compact section caption
            auto make_caption = [&](const wchar_t* label) -> muxc::TextBlock {
                muxc::TextBlock tb;
                tb.Text(label);
                tb.FontSize(10.0);
                tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
                return tb;
            };

            // Helper: elevated inner card
            auto make_section_card = [&]() -> muxc::Border {
                muxc::Border c;
                c.CornerRadius(mux::CornerRadius{10.0, 10.0, 10.0, 10.0});
                c.Padding(mux::Thickness{10.0, 8.0, 10.0, 8.0});
                c.Background(muxm::SolidColorBrush(to_winrt_color(section_bg)));
                c.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                return c;
            };

            // -----------------------------------------------------------------
            // 1. Header: "BetterAM Sing Pro" + Live Status Badge + Close button
            // -----------------------------------------------------------------
            muxc::Grid hdr;
            muxc::ColumnDefinition hc0; hc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::ColumnDefinition hc1; hc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            muxc::ColumnDefinition hc2; hc2.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            hdr.ColumnDefinitions().Append(hc0);
            hdr.ColumnDefinitions().Append(hc1);
            hdr.ColumnDefinitions().Append(hc2);
            hdr.ColumnSpacing(8.0);

            muxc::StackPanel title_row;
            title_row.Orientation(muxc::Orientation::Horizontal);
            title_row.Spacing(7.0);
            title_row.VerticalAlignment(mux::VerticalAlignment::Center);
            muxc::Grid::SetColumn(title_row, 0);

            muxc::TextBlock hdr_icon;
            hdr_icon.FontFamily(muxm::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
            hdr_icon.Text(L"\uE720");
            hdr_icon.FontSize(14.5);
            hdr_icon.VerticalAlignment(mux::VerticalAlignment::Center);
            hdr_icon.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.accent)));

            muxc::TextBlock hdr_title;
            hdr_title.Text(L"BetterAM Sing");
            hdr_title.FontSize(14.0);
            hdr_title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            hdr_title.VerticalAlignment(mux::VerticalAlignment::Center);
            hdr_title.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));

            title_row.Children().Append(hdr_icon);
            title_row.Children().Append(hdr_title);
            hdr.Children().Append(title_row);

            muxc::Border status_pill;
            status_pill.CornerRadius(mux::CornerRadius{9.0, 9.0, 9.0, 9.0});
            status_pill.Padding(mux::Thickness{8.0, 2.5, 8.0, 2.5});
            status_pill.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            status_pill.VerticalAlignment(mux::VerticalAlignment::Center);
            muxc::Grid::SetColumn(status_pill, 1);

            muxc::TextBlock status_tb;
            status_tb.Text(L"Off");
            status_tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
            status_tb.FontSize(10.5);
            status_tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            status_pill.Child(status_tb);
            hdr.Children().Append(status_pill);

            muxc::Button close_btn;
            close_btn.Content(winrt::box_value(L"\u00D7"));
            close_btn.Width(26.0);
            close_btn.Height(26.0);
            close_btn.MinWidth(26.0);
            close_btn.MinHeight(26.0);
            close_btn.Padding(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            close_btn.FontSize(14.5);
            close_btn.CornerRadius(mux::CornerRadius{6.0, 6.0, 6.0, 6.0});
            close_btn.Background(muxm::SolidColorBrush(to_winrt_color(section_bg)));
            close_btn.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
            close_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Grid::SetColumn(close_btn, 2);
            close_btn.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try {
                    teardown_sing_popover_on_ui_thread();
                } catch (...) {}
            });
            hdr.Children().Append(close_btn);
            body.Children().Append(hdr);

            sing_ui->pop_status_pill = status_pill;
            sing_ui->pop_status_txt = status_tb;

            // -----------------------------------------------------------------
            // 2. Master Toggle + One-Click Karaoke Night Mode
            // -----------------------------------------------------------------
            muxc::Grid master_row;
            muxc::ColumnDefinition mc0; mc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::ColumnDefinition mc1; mc1.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            master_row.ColumnDefinitions().Append(mc0);
            master_row.ColumnDefinitions().Append(mc1);
            master_row.ColumnSpacing(8.0);

            muxc::Button master_btn;
            master_btn.Content(winrt::box_value(L"Enable Sing"));
            master_btn.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            master_btn.Height(34.0);
            master_btn.FontSize(12.0);
            master_btn.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            master_btn.CornerRadius(mux::CornerRadius{8.0, 8.0, 8.0, 8.0});
            master_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Grid::SetColumn(master_btn, 0);
            master_btn.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try {
                    ensure_audio_shm_open();
                    if (auto* s = audio_shm.get()) {
                        const bool was_on = (s->sing_karaoke_enabled.load(std::memory_order_acquire) != 0u) ||
                                            (s->sing_vocal_isolate.load(std::memory_order_acquire) != 0u);
                        if (was_on) {
                            s->sing_karaoke_enabled.store(std::uint8_t{0}, std::memory_order_release);
                            s->sing_vocal_isolate.store(std::uint8_t{0}, std::memory_order_release);
                        } else {
                            s->sing_karaoke_enabled.store(std::uint8_t{1}, std::memory_order_release);
                            s->sing_vocal_isolate.store(std::uint8_t{0}, std::memory_order_release);
                        }
                        s->control_generation.fetch_add(1ULL, std::memory_order_acq_rel);
                    }
                    sync_sing_popover_controls_from_shm_on_ui_thread(false);
                    tick_sing_popover_on_ui_thread();
                    notify_sing_changed();
                } catch (...) {}
            });

            muxc::Button night_btn;
            night_btn.Content(winrt::box_value(L"Karaoke Night"));
            night_btn.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            night_btn.Height(34.0);
            night_btn.FontSize(12.0);
            night_btn.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            night_btn.CornerRadius(mux::CornerRadius{8.0, 8.0, 8.0, 8.0});
            night_btn.Background(muxm::SolidColorBrush(to_winrt_color(section_bg)));
            night_btn.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
            night_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Grid::SetColumn(night_btn, 1);
            try {
                muxc::ToolTipService::SetToolTip(
                    night_btn,
                    winrt::box_value(L"Enables Sing + Neural Studio (when ready) + Centered & Focused Lyrics"));
            } catch (...) {}
            night_btn.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try {
                    ensure_audio_shm_open();
                    if (auto* s = audio_shm.get()) {
                        const bool voc_ready = (s->sing_model_voc_ft_ready.load(std::memory_order_acquire) != 0u);
                        s->sing_karaoke_enabled.store(std::uint8_t{1}, std::memory_order_release);
                        s->sing_vocal_isolate.store(std::uint8_t{0}, std::memory_order_release);
                        s->sing_engine_mode.store(voc_ready ? std::uint8_t{1} : std::uint8_t{0}, std::memory_order_release);
                        const float cur_v = s->sing_vocal_level.load(std::memory_order_acquire);
                        if (!std::isfinite(cur_v) || cur_v > 0.50f) {
                            s->sing_vocal_level.store(0.15f, std::memory_order_release);
                        }
                        const float cur_i = s->sing_inst_level.load(std::memory_order_acquire);
                        if (!std::isfinite(cur_i) || cur_i < 0.15f) {
                            s->sing_inst_level.store(1.0f, std::memory_order_release);
                        }
                        s->lyrics_centered_focus.store(std::uint8_t{1}, std::memory_order_release);
                        s->control_generation.fetch_add(1ULL, std::memory_order_acq_rel);
                    }
                    {
                        std::scoped_lock lk(fx_mu);
                        pending_fx.lyrics_centered_focus = true;
                    }
                    apply_visual_effects_on_ui_thread();
                    sync_sing_popover_controls_from_shm_on_ui_thread(true);
                    tick_sing_popover_on_ui_thread();
                    notify_sing_changed();
                } catch (...) {}
            });

            master_row.Children().Append(master_btn);
            master_row.Children().Append(night_btn);
            body.Children().Append(master_row);

            sing_ui->pop_master_btn = master_btn;
            sing_ui->pop_karaoke_night_btn = night_btn;

            // -----------------------------------------------------------------
            // 3. Engine Mode Pills (Instant DSP | Neural Studio GPU | Neural Inst HQ)
            // -----------------------------------------------------------------
            muxc::StackPanel engine_sec;
            engine_sec.Spacing(5.0);
            engine_sec.Children().Append(make_caption(L"SEPARATION ENGINE"));

            muxc::Grid mode_grid;
            for (int c = 0; c < 3; ++c) {
                muxc::ColumnDefinition cd;
                cd.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                mode_grid.ColumnDefinitions().Append(cd);
            }
            mode_grid.ColumnSpacing(6.0);

            constexpr std::array<const wchar_t*, 3> kEngineLabels = {
                L"Instant DSP",
                L"Neural Studio",
                L"Neural Inst HQ",
            };
            constexpr std::array<const wchar_t*, 3> kEngineTips = {
                L"Zero-latency vocal reduction (CPU)",
                L"Studio AI vocal separation (GPU)",
                L"Ultra-clean instrumental backing (GPU)",
            };
            for (std::uint8_t m = 0u; m < 3u; ++m) {
                muxc::Button mbtn;
                mbtn.Content(winrt::box_value(kEngineLabels[m]));
                mbtn.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                mbtn.Height(30.0);
                mbtn.Padding(mux::Thickness{4.0, 2.0, 4.0, 2.0});
                mbtn.FontSize(11.0);
                mbtn.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                mbtn.CornerRadius(mux::CornerRadius{7.0, 7.0, 7.0, 7.0});
                mbtn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                muxc::Grid::SetColumn(mbtn, static_cast<int>(m));
                try {
                    muxc::ToolTipService::SetToolTip(mbtn, winrt::box_value(kEngineTips[m]));
                } catch (...) {}
                mbtn.Click([this, alive_ref, m](auto const&, auto const&) {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    try {
                        ensure_audio_shm_open();
                        if (auto* s = audio_shm.get()) {
                            s->sing_engine_mode.store(m, std::memory_order_release);
                            s->control_generation.fetch_add(1ULL, std::memory_order_acq_rel);
                        }
                        sync_sing_popover_controls_from_shm_on_ui_thread(false);
                        tick_sing_popover_on_ui_thread();
                        notify_sing_changed();
                    } catch (...) {}
                });
                mode_grid.Children().Append(mbtn);
                sing_ui->pop_mode_btns[m] = mbtn;
            }
            engine_sec.Children().Append(mode_grid);

            muxc::TextBlock model_hint;
            model_hint.FontSize(10.0);
            model_hint.TextWrapping(mux::TextWrapping::Wrap);
            model_hint.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
            model_hint.Visibility(mux::Visibility::Collapsed);
            engine_sec.Children().Append(model_hint);
            sing_ui->pop_model_hint_txt = model_hint;

            body.Children().Append(engine_sec);

            // -----------------------------------------------------------------
            // 4. Quick Mix Presets (2x2 Grid)
            // -----------------------------------------------------------------
            muxc::StackPanel preset_sec;
            preset_sec.Spacing(5.0);
            preset_sec.Children().Append(make_caption(L"QUICK MIX PRESETS"));

            muxc::Grid preset_grid;
            muxc::ColumnDefinition pc0; pc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::ColumnDefinition pc1; pc1.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            preset_grid.ColumnDefinitions().Append(pc0);
            preset_grid.ColumnDefinitions().Append(pc1);
            muxc::RowDefinition pr0; pr0.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
            muxc::RowDefinition pr1; pr1.Height(mux::GridLength{0.0, mux::GridUnitType::Auto});
            preset_grid.RowDefinitions().Append(pr0);
            preset_grid.RowDefinitions().Append(pr1);
            preset_grid.ColumnSpacing(6.0);
            preset_grid.RowSpacing(6.0);

            struct SingPresetDef {
                const wchar_t* title;
                const wchar_t* sub;
                float vocal;
                float inst;
                bool isolate;
            };
            constexpr std::array<SingPresetDef, 4> kPresets = {{
                {L"Pure Karaoke", L"Voc 0% \u00B7 Inst 100%", 0.0f, 1.0f, false},
                {L"Guide Vocal", L"Voc 20% \u00B7 Inst 100%", 0.20f, 1.0f, false},
                {L"AI Acapella", L"Voc 100% \u00B7 Inst 0%", 1.0f, 0.0f, true},
                {L"Vocal Boost", L"Voc 135% \u00B7 Inst 85%", 1.35f, 0.85f, false},
            }};

            for (std::size_t idx = 0u; idx < 4u; ++idx) {
                const auto& pd = kPresets[idx];
                muxc::Button pbtn;
                pbtn.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
                pbtn.HorizontalContentAlignment(mux::HorizontalAlignment::Left);
                pbtn.Padding(mux::Thickness{9.0, 6.0, 9.0, 6.0});
                pbtn.CornerRadius(mux::CornerRadius{7.0, 7.0, 7.0, 7.0});
                pbtn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                muxc::Grid::SetRow(pbtn, static_cast<int>(idx / 2u));
                muxc::Grid::SetColumn(pbtn, static_cast<int>(idx % 2u));

                muxc::StackPanel pstack;
                pstack.Spacing(1.0);

                muxc::TextBlock ptb;
                ptb.Text(pd.title);
                ptb.FontSize(11.5);
                ptb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());

                muxc::TextBlock psb;
                psb.Text(pd.sub);
                psb.FontSize(9.5);
                psb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));

                pstack.Children().Append(ptb);
                pstack.Children().Append(psb);
                pbtn.Content(pstack);

                pbtn.Click([this, alive_ref, v = pd.vocal, inst = pd.inst, iso = pd.isolate](auto const&, auto const&) {
                    if (!alive_ref->load(std::memory_order_acquire)) return;
                    try {
                        ensure_audio_shm_open();
                        if (auto* s = audio_shm.get()) {
                            s->sing_karaoke_enabled.store(std::uint8_t{1}, std::memory_order_release);
                            s->sing_vocal_isolate.store(iso ? std::uint8_t{1} : std::uint8_t{0}, std::memory_order_release);
                            s->sing_vocal_level.store(v, std::memory_order_release);
                            s->sing_inst_level.store(inst, std::memory_order_release);
                            // Auto-select Neural Studio GPU when clicking AI Acapella / Karaoke presets if Voc_FT is ready!
                            if (s->sing_engine_mode.load(std::memory_order_acquire) == 0u &&
                                s->sing_model_voc_ft_ready.load(std::memory_order_acquire) != 0u) {
                                s->sing_engine_mode.store(std::uint8_t{1}, std::memory_order_release);
                            }
                            s->control_generation.fetch_add(1ULL, std::memory_order_acq_rel);
                        }
                        sync_sing_popover_controls_from_shm_on_ui_thread(true);
                        tick_sing_popover_on_ui_thread();
                        notify_sing_changed();
                    } catch (...) {}
                });

                preset_grid.Children().Append(pbtn);
                sing_ui->pop_preset_btns[idx] = pbtn;
                sing_ui->pop_preset_title_txts[idx] = ptb;
                sing_ui->pop_preset_sub_txts[idx] = psb;
            }
            preset_sec.Children().Append(preset_grid);
            body.Children().Append(preset_sec);

            // -----------------------------------------------------------------
            // 5. Dual Sliders: Vocals (0%-150%) & Instrumental (0%-150%)
            // -----------------------------------------------------------------
            muxc::Border sliders_card = make_section_card();
            muxc::StackPanel sliders_stack;
            sliders_stack.Spacing(6.0);

            auto build_slider_block = [&](const wchar_t* label, double max_val,
                                          muxc::Slider& out_sl, muxc::TextBlock& out_val) -> muxc::StackPanel {
                muxc::StackPanel block;
                block.Spacing(2.0);

                muxc::Grid row;
                muxc::ColumnDefinition sc0; sc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
                muxc::ColumnDefinition sc1; sc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
                row.ColumnDefinitions().Append(sc0);
                row.ColumnDefinitions().Append(sc1);

                muxc::TextBlock ltb;
                ltb.Text(label);
                ltb.FontSize(11.5);
                ltb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                ltb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                muxc::Grid::SetColumn(ltb, 0);

                muxc::TextBlock vtb;
                vtb.Text(L"0%");
                vtb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
                vtb.FontSize(11.0);
                vtb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                vtb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.accent)));
                muxc::Grid::SetColumn(vtb, 1);

                row.Children().Append(ltb);
                row.Children().Append(vtb);

                muxc::Slider sl;
                sl.Minimum(0.0);
                sl.Maximum(max_val);
                sl.StepFrequency(1.0);
                sl.HorizontalAlignment(mux::HorizontalAlignment::Stretch);

                block.Children().Append(row);
                block.Children().Append(sl);
                out_sl = sl;
                out_val = vtb;
                return block;
            };

            muxc::Slider voc_sl{nullptr};
            muxc::TextBlock voc_val{nullptr};
            sliders_stack.Children().Append(build_slider_block(L"Vocals (0% \u2013 150%)", 150.0, voc_sl, voc_val));
            voc_sl.ValueChanged([this, alive_ref](auto const&, muxc::Primitives::RangeBaseValueChangedEventArgs const& e) {
                if (!alive_ref->load(std::memory_order_acquire) || sing_ui_syncing) return;
                try {
                    const int pct = std::clamp(static_cast<int>(std::lround(e.NewValue())), 0, 150);
                    sing_last_vocal_pct = pct;
                    ensure_audio_shm_open();
                    if (auto* s = audio_shm.get()) {
                        s->sing_vocal_level.store(static_cast<float>(pct) / 100.0f, std::memory_order_release);
                    }
                    if (sing_ui && sing_ui->pop_vocal_val_txt) {
                        sing_ui->pop_vocal_val_txt.Text(std::to_wstring(pct) + L"%");
                    }
                    sync_sing_popover_controls_from_shm_on_ui_thread(false);
                    if (dispatcher) {
                        if (!sing_persist_timer) {
                            sing_persist_timer = dispatcher.CreateTimer();
                            sing_persist_timer.Interval(std::chrono::milliseconds(350));
                            sing_persist_timer.IsRepeating(false);
                            sing_persist_timer.Tick([this, alive_ref](auto const&, auto const&) {
                                if (!alive_ref->load(std::memory_order_acquire)) return;
                                notify_sing_changed();
                            });
                        }
                        sing_persist_timer.Stop();
                        sing_persist_timer.Start();
                    }
                } catch (...) {}
            });

            muxc::Slider inst_sl{nullptr};
            muxc::TextBlock inst_val{nullptr};
            sliders_stack.Children().Append(build_slider_block(L"Instrumental (0% \u2013 150%)", 150.0, inst_sl, inst_val));
            inst_sl.ValueChanged([this, alive_ref](auto const&, muxc::Primitives::RangeBaseValueChangedEventArgs const& e) {
                if (!alive_ref->load(std::memory_order_acquire) || sing_ui_syncing) return;
                try {
                    const int pct = std::clamp(static_cast<int>(std::lround(e.NewValue())), 0, 150);
                    sing_last_inst_pct = pct;
                    ensure_audio_shm_open();
                    if (auto* s = audio_shm.get()) {
                        s->sing_inst_level.store(static_cast<float>(pct) / 100.0f, std::memory_order_release);
                    }
                    if (sing_ui && sing_ui->pop_inst_val_txt) {
                        sing_ui->pop_inst_val_txt.Text(std::to_wstring(pct) + L"%");
                    }
                    sync_sing_popover_controls_from_shm_on_ui_thread(false);
                    if (dispatcher) {
                        if (!sing_persist_timer) {
                            sing_persist_timer = dispatcher.CreateTimer();
                            sing_persist_timer.Interval(std::chrono::milliseconds(350));
                            sing_persist_timer.IsRepeating(false);
                            sing_persist_timer.Tick([this, alive_ref](auto const&, auto const&) {
                                if (!alive_ref->load(std::memory_order_acquire)) return;
                                notify_sing_changed();
                            });
                        }
                        sing_persist_timer.Stop();
                        sing_persist_timer.Start();
                    }
                } catch (...) {}
            });

            sliders_card.Child(sliders_stack);
            body.Children().Append(sliders_card);
            sing_ui->pop_vocal_slider = voc_sl;
            sing_ui->pop_vocal_val_txt = voc_val;
            sing_ui->pop_inst_slider = inst_sl;
            sing_ui->pop_inst_val_txt = inst_val;

            // -----------------------------------------------------------------
            // 6. Key / Pitch Transposer (- | badge | + | Reset, -6..+6 st)
            // -----------------------------------------------------------------
            muxc::Border pitch_card = make_section_card();
            muxc::StackPanel pitch_stack;
            pitch_stack.Spacing(6.0);

            muxc::Grid pitch_hdr;
            muxc::ColumnDefinition phc0; phc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::ColumnDefinition phc1; phc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            pitch_hdr.ColumnDefinitions().Append(phc0);
            pitch_hdr.ColumnDefinitions().Append(phc1);

            muxc::TextBlock pitch_lbl;
            pitch_lbl.Text(L"Key / Pitch Transposer");
            pitch_lbl.FontSize(11.5);
            pitch_lbl.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            pitch_lbl.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
            muxc::Grid::SetColumn(pitch_lbl, 0);

            muxc::TextBlock pitch_sub;
            pitch_sub.Text(L"Zero Tempo Change");
            pitch_sub.FontSize(10.0);
            pitch_sub.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
            muxc::Grid::SetColumn(pitch_sub, 1);

            pitch_hdr.Children().Append(pitch_lbl);
            pitch_hdr.Children().Append(pitch_sub);
            pitch_stack.Children().Append(pitch_hdr);

            muxc::Grid pitch_ctrl;
            muxc::ColumnDefinition k0; k0.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            muxc::ColumnDefinition k1; k1.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::ColumnDefinition k2; k2.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            muxc::ColumnDefinition k3; k3.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            pitch_ctrl.ColumnDefinitions().Append(k0);
            pitch_ctrl.ColumnDefinitions().Append(k1);
            pitch_ctrl.ColumnDefinitions().Append(k2);
            pitch_ctrl.ColumnDefinitions().Append(k3);
            pitch_ctrl.ColumnSpacing(6.0);

            auto make_pitch_btn = [&](const wchar_t* txt, double w) -> muxc::Button {
                muxc::Button b;
                b.Content(winrt::box_value(txt));
                if (w > 0.0) {
                    b.Width(w);
                    b.MinWidth(w);
                    b.Padding(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                } else {
                    b.Padding(mux::Thickness{10.0, 0.0, 10.0, 0.0});
                }
                b.Height(28.0);
                b.FontSize(12.0);
                b.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                b.CornerRadius(mux::CornerRadius{6.0, 6.0, 6.0, 6.0});
                b.Background(muxm::SolidColorBrush(to_winrt_color(card_bg)));
                b.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
                b.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
                return b;
            };

            muxc::Button pitch_dec = make_pitch_btn(L"\u2212", 34.0);
            muxc::Grid::SetColumn(pitch_dec, 0);
            pitch_dec.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try { step_sing_pitch_on_ui_thread(-1); } catch (...) {}
            });

            muxc::Border pitch_badge;
            pitch_badge.Height(28.0);
            pitch_badge.CornerRadius(mux::CornerRadius{6.0, 6.0, 6.0, 6.0});
            pitch_badge.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Grid::SetColumn(pitch_badge, 1);

            muxc::TextBlock pitch_val_tb;
            pitch_val_tb.Text(L"0 st");
            pitch_val_tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
            pitch_val_tb.FontSize(12.0);
            pitch_val_tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            pitch_val_tb.HorizontalAlignment(mux::HorizontalAlignment::Center);
            pitch_val_tb.VerticalAlignment(mux::VerticalAlignment::Center);
            pitch_badge.Child(pitch_val_tb);

            muxc::Button pitch_inc = make_pitch_btn(L"+", 34.0);
            muxc::Grid::SetColumn(pitch_inc, 2);
            pitch_inc.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try { step_sing_pitch_on_ui_thread(+1); } catch (...) {}
            });

            muxc::Button pitch_rst = make_pitch_btn(L"Reset", 0.0);
            muxc::Grid::SetColumn(pitch_rst, 3);
            pitch_rst.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try { set_sing_pitch_on_ui_thread(0); } catch (...) {}
            });

            pitch_ctrl.Children().Append(pitch_dec);
            pitch_ctrl.Children().Append(pitch_badge);
            pitch_ctrl.Children().Append(pitch_inc);
            pitch_ctrl.Children().Append(pitch_rst);
            pitch_stack.Children().Append(pitch_ctrl);
            pitch_card.Child(pitch_stack);
            body.Children().Append(pitch_card);

            sing_ui->pop_pitch_badge = pitch_badge;
            sing_ui->pop_pitch_txt = pitch_val_tb;

            // -----------------------------------------------------------------
            // 7. Live Mic Sing-Along Row + Hall Reverb + Sung Note & Pitch Meter
            // -----------------------------------------------------------------
            muxc::Border mic_card = make_section_card();
            muxc::StackPanel mic_stack;
            mic_stack.Spacing(7.0);

            muxc::Grid mic_top;
            muxc::ColumnDefinition mt0; mt0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::ColumnDefinition mt1; mt1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            mic_top.ColumnDefinitions().Append(mt0);
            mic_top.ColumnDefinitions().Append(mt1);
            mic_top.ColumnSpacing(8.0);

            muxc::Button mic_btn;
            mic_btn.Content(winrt::box_value(L"Mic Sing-Along"));
            mic_btn.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            mic_btn.Height(30.0);
            mic_btn.FontSize(11.5);
            mic_btn.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            mic_btn.CornerRadius(mux::CornerRadius{7.0, 7.0, 7.0, 7.0});
            mic_btn.BorderThickness(mux::Thickness{0.0, 0.0, 0.0, 0.0});
            muxc::Grid::SetColumn(mic_btn, 0);
            mic_btn.Click([this, alive_ref](auto const&, auto const&) {
                if (!alive_ref->load(std::memory_order_acquire)) return;
                try {
                    ensure_audio_shm_open();
                    if (auto* s = audio_shm.get()) {
                        const bool next_mic = (s->sing_mic_enabled.load(std::memory_order_acquire) == 0u);
                        s->sing_mic_enabled.store(next_mic ? std::uint8_t{1} : std::uint8_t{0}, std::memory_order_release);
                        s->control_generation.fetch_add(1ULL, std::memory_order_acq_rel);
                    }
                    sync_sing_popover_controls_from_shm_on_ui_thread(false);
                    tick_sing_popover_on_ui_thread();
                    notify_sing_changed();
                } catch (...) {}
            });

            muxc::TextBlock mic_db_tb;
            mic_db_tb.Text(L"Off");
            mic_db_tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
            mic_db_tb.FontSize(10.5);
            mic_db_tb.VerticalAlignment(mux::VerticalAlignment::Center);
            mic_db_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
            muxc::Grid::SetColumn(mic_db_tb, 1);

            mic_top.Children().Append(mic_btn);
            mic_top.Children().Append(mic_db_tb);
            mic_stack.Children().Append(mic_top);

            muxc::Slider rev_sl{nullptr};
            muxc::TextBlock rev_val{nullptr};
            mic_stack.Children().Append(build_slider_block(L"Hall Reverb", 100.0, rev_sl, rev_val));
            rev_sl.ValueChanged([this, alive_ref](auto const&, muxc::Primitives::RangeBaseValueChangedEventArgs const& e) {
                if (!alive_ref->load(std::memory_order_acquire) || sing_ui_syncing) return;
                try {
                    const int pct = std::clamp(static_cast<int>(std::lround(e.NewValue())), 0, 100);
                    sing_last_reverb_pct = pct;
                    ensure_audio_shm_open();
                    if (auto* s = audio_shm.get()) {
                        s->sing_mic_reverb.store(static_cast<float>(pct) / 100.0f, std::memory_order_release);
                        s->control_generation.fetch_add(1ULL, std::memory_order_acq_rel);
                    }
                    if (sing_ui && sing_ui->pop_reverb_val_txt) {
                        sing_ui->pop_reverb_val_txt.Text(std::to_wstring(pct) + L"%");
                    }
                    notify_sing_changed();
                } catch (...) {}
            });

            // Live Sung Note & Pitch Meter + Mic Input Level Bar
            muxc::Grid note_row;
            muxc::ColumnDefinition nc0; nc0.Width(mux::GridLength{1.0, mux::GridUnitType::Star});
            muxc::ColumnDefinition nc1; nc1.Width(mux::GridLength{0.0, mux::GridUnitType::Auto});
            note_row.ColumnDefinitions().Append(nc0);
            note_row.ColumnDefinitions().Append(nc1);

            muxc::TextBlock note_tb;
            note_tb.Text(L"Note: --");
            note_tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
            note_tb.FontSize(11.5);
            note_tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            note_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_primary)));
            muxc::Grid::SetColumn(note_tb, 0);

            muxc::TextBlock hz_tb;
            hz_tb.Text(L"Mic Off");
            hz_tb.FontFamily(muxm::FontFamily(L"Cascadia Mono, Consolas"));
            hz_tb.FontSize(10.0);
            hz_tb.VerticalAlignment(mux::VerticalAlignment::Center);
            hz_tb.Foreground(muxm::SolidColorBrush(to_winrt_color(pal.ink_secondary)));
            muxc::Grid::SetColumn(hz_tb, 1);

            note_row.Children().Append(note_tb);
            note_row.Children().Append(hz_tb);
            mic_stack.Children().Append(note_row);

            muxc::Border mic_track;
            mic_track.Height(6.0);
            mic_track.CornerRadius(mux::CornerRadius{3.0, 3.0, 3.0, 3.0});
            mic_track.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
            mic_track.Background(muxm::SolidColorBrush(to_winrt_color(with_alpha(pal.hairline, 110))));

            muxc::Border mic_bar;
            mic_bar.Height(6.0);
            mic_bar.Width(0.0);
            mic_bar.HorizontalAlignment(mux::HorizontalAlignment::Left);
            mic_bar.CornerRadius(mux::CornerRadius{3.0, 3.0, 3.0, 3.0});
            mic_bar.Background(muxm::SolidColorBrush(to_winrt_color(pal.accent)));
            mic_track.Child(mic_bar);
            mic_stack.Children().Append(mic_track);

            mic_card.Child(mic_stack);
            body.Children().Append(mic_card);

            sing_ui->pop_mic_btn = mic_btn;
            sing_ui->pop_mic_db_txt = mic_db_tb;
            sing_ui->pop_reverb_slider = rev_sl;
            sing_ui->pop_reverb_val_txt = rev_val;
            sing_ui->pop_note_txt = note_tb;
            sing_ui->pop_pitch_hz_txt = hz_tb;
            sing_ui->pop_mic_track = mic_track;
            sing_ui->pop_mic_bar = mic_bar;

            sv.Content(body);
            pop.Child(sv);

            // Hook Escape key cleanly on MainWindow Content (revoked immediately on close/teardown!)
            if (auto esc_el = main_window.Content().try_as<mux::UIElement>()) {
                try {
                    sing_esc_token = esc_el.PreviewKeyDown(
                        [this, alive_ref](auto const&, mux::Input::KeyRoutedEventArgs const& args) {
                            if (!alive_ref->load(std::memory_order_acquire)) return;
                            try {
                                if (args.Key() == winrt::Windows::System::VirtualKey::Escape &&
                                    sing_popover_open.load(std::memory_order_acquire)) {
                                    args.Handled(true);
                                    teardown_sing_popover_on_ui_thread();
                                }
                            } catch (...) {}
                        });
                    sing_esc_target = winrt::make_weak(esc_el);
                    sing_esc_hooked = true;
                } catch (...) {}
            }

            span_all_grid_cells(host, pop);
            muxc::Canvas::SetZIndex(pop, 165);
            host.Children().Append(pop);

            sing_popover_host_grid = winrt::make_weak(host);
            sing_ui->popover_border = pop;
            sing_popover_open.store(true, std::memory_order_release);

            update_sing_popover_anchor_on_ui_thread();
            sync_sing_popover_controls_from_shm_on_ui_thread(true);
            tick_sing_popover_on_ui_thread();

            // 10 Hz telemetry timer — active ONLY while #BETTERAM_SingPopover is open!
            if (dispatcher) {
                if (!sing_popover_timer) {
                    sing_popover_timer = dispatcher.CreateTimer();
                    sing_popover_timer.Interval(std::chrono::milliseconds(100));
                    sing_popover_timer.IsRepeating(true);
                    sing_popover_timer.Tick([this, alive_ref](auto const&, auto const&) {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        try {
                            tick_sing_popover_on_ui_thread();
                        } catch (...) {}
                    });
                }
                sing_popover_timer.Start();
            }
        } catch (const winrt::hresult_error& ex) {
            log("SingPopover build hresult_error: " + std::to_string(ex.code().value));
            teardown_sing_popover_on_ui_thread();
        } catch (...) {
            log("SingPopover build unknown exception.");
            teardown_sing_popover_on_ui_thread();
        }
    }

    void dump_tree_on_ui_thread() {
        if (!main_window) return;
        auto root = main_window.Content();
        if (!root) return;

        std::error_code ec;
        std::filesystem::create_directories(log_dir, ec);
        std::ofstream ofs(log_dir / "xaml-tree.txt", std::ios::trunc);

        struct Node {
            mux::DependencyObject obj;
            int depth;
        };
        std::vector<Node> stack;
        stack.push_back({root, 0});
        int count = 0;

        while (!stack.empty() && count < 800) {
            const auto n = stack.back();
            stack.pop_back();
            ++count;

            std::string name;
            if (auto fe = n.obj.try_as<mux::FrameworkElement>()) {
                name = wide_to_utf8(fe.Name());
            }
            const std::string cls = wide_to_utf8(winrt::get_class_name(n.obj));
            ofs << std::string(static_cast<std::size_t>(n.depth) * 2, ' ') << cls;
            if (!name.empty()) ofs << " #" << name;
            ofs << "\n";

            const int children = muxm::VisualTreeHelper::GetChildrenCount(n.obj);
            if (children > 0 && children <= 48 && n.depth < 20) {
                for (int i = children - 1; i >= 0; --i) {
                    if (auto ch = muxm::VisualTreeHelper::GetChild(n.obj, i)) {
                        stack.push_back({ch, n.depth + 1});
                    }
                }
            }
        }
        log("Dumped live XAML visual tree (" + std::to_string(count) + " nodes) to xaml-tree.txt");
    }
};

LiveXamlEngine::LiveXamlEngine(std::filesystem::path log_dir, ExchangeActions actions)
    : impl_(std::make_unique<Impl>()) {
    impl_->log_dir = std::move(log_dir);
    LiveExchangeUi::Callbacks cb{};
    cb.on_apply_theme = std::move(actions.on_apply_theme);
    cb.on_clear_theme = std::move(actions.on_clear_theme);
    cb.on_apply_dsp = std::move(actions.on_apply_dsp);
    cb.on_save_setting = std::move(actions.on_save_setting);
    cb.on_read_setting = std::move(actions.on_read_setting);
    cb.on_effects_mask_changed = std::move(actions.on_effects_mask_changed);
    cb.on_log = [raw = impl_.get()](const std::string& m) { raw->log(m); };
    cb.data_root = impl_->log_dir.parent_path();
    impl_->exchange_ui = std::make_unique<LiveExchangeUi>(std::move(cb));
}

LiveXamlEngine::~LiveXamlEngine() {
    if (!impl_) return;
    if (impl_->alive) {
        impl_->alive->store(false, std::memory_order_release);
    }
    // 100% reversible UI teardown of #BETTERAM_SingPopover & #BETTERAM_PlaybarSingBtn without capturing this/impl_!
    try {
        auto dq = impl_->dispatcher;
        auto pop_timer = impl_->sing_popover_timer;
        auto persist_timer = impl_->sing_persist_timer;
        auto esc_target = impl_->sing_esc_target;
        const auto esc_token = impl_->sing_esc_token;
        const bool esc_hooked = impl_->sing_esc_hooked;
        auto pop_host = impl_->sing_popover_host_grid;
        auto btn_host = impl_->sing_btn_host_panel;
        auto root_el_weak = impl_->sing_root_el;
        auto ui_refs = std::move(impl_->sing_ui);
        auto v_timer = impl_->viz_timer;
        auto v_esc_target = impl_->viz_esc_target;
        const auto v_esc_token = impl_->viz_esc_token;
        const bool v_esc_hooked = impl_->viz_esc_hooked;
        auto v_host = impl_->viz_host_grid;
        auto v_ui_refs = std::move(impl_->viz_ui);
        auto sc_slider = impl_->hooked_scrubber;
        const auto sc_token = impl_->hooked_scrubber_token;
        const bool sc_hooked = (impl_->hooked_scrubber_abi != nullptr);

        if (dq) {
            auto cleanup = [pop_timer, persist_timer, esc_target, esc_token, esc_hooked, pop_host, btn_host, root_el_weak, ui_refs,
                            v_timer, v_esc_target, v_esc_token, v_esc_hooked, v_host, v_ui_refs,
                            sc_slider, sc_token, sc_hooked]() {
                if (sc_hooked) {
                    if (auto sl = sc_slider.get()) {
                        try { sl.ValueChanged(sc_token); } catch (...) {}
                    }
                }
                if (persist_timer) {
                    try { persist_timer.Stop(); } catch (...) {}
                }
                if (v_timer) {
                    try { v_timer.Stop(); } catch (...) {}
                }
                if (v_esc_hooked) {
                    if (auto t = v_esc_target.get()) {
                        try { t.PreviewKeyDown(v_esc_token); } catch (...) {}
                    }
                }
                if (auto h = v_host.get()) {
                    remove_named_children_from_panel(h, L"BETTERAM_CinemaVisualizer");
                }
                if (v_ui_refs) {
                    v_ui_refs->clear();
                }
                if (pop_timer) {
                    try { pop_timer.Stop(); } catch (...) {}
                }
                if (esc_hooked) {
                    if (auto t = esc_target.get()) {
                        try { t.PreviewKeyDown(esc_token); } catch (...) {}
                    }
                }
                if (auto h = pop_host.get()) {
                    remove_named_children_from_panel(h, L"BETTERAM_SingPopover");
                }
                if (auto h = btn_host.get()) {
                    remove_named_children_from_panel(h, L"BETTERAM_PlaybarSingBtn");
                }
                if (auto rfe = root_el_weak.get()) {
                    try {
                        auto rdep = rfe.as<mux::DependencyObject>();
                        if (auto rg = rfe.try_as<muxc::Grid>()) {
                            remove_named_children_from_panel(rg, L"BETTERAM_SingPopover");
                        }
                        if (auto pr = find_named_element(rdep, L"PageRoot", 300)) {
                            if (auto p = pr.try_as<muxc::Panel>()) {
                                remove_named_children_from_panel(p, L"BETTERAM_SingPopover");
                            }
                        }
                        if (auto lfe = find_named_element(rdep, L"LyricsToggleButton", 2000)) {
                            if (auto lp = muxm::VisualTreeHelper::GetParent(lfe).try_as<muxc::Panel>()) {
                                remove_named_children_from_panel(lp, L"BETTERAM_PlaybarSingBtn");
                            }
                        }
                        if (auto nt = find_named_element(rdep, L"NowPlayingToggleButtons", 2000)) {
                            if (auto np = nt.try_as<muxc::Panel>()) {
                                remove_named_children_from_panel(np, L"BETTERAM_PlaybarSingBtn");
                            }
                        }
                        if (auto tb = find_named_element(rdep, L"TransportBar", 2000)) {
                            if (auto tp = tb.try_as<muxc::Panel>()) {
                                remove_named_children_from_panel(tp, L"BETTERAM_PlaybarSingBtn");
                            }
                        }
                    } catch (...) {}
                }
                if (ui_refs) {
                    ui_refs->clear_all();
                }
            };
            if (dq.HasThreadAccess()) {
                cleanup();
            } else {
                dq.TryEnqueue(std::move(cleanup));
            }
        }
    } catch (...) {}
}

void LiveXamlEngine::log_line(const std::string& msg) {
    impl_->log(msg);
}

bool LiveXamlEngine::try_attach_main_window() {
    HMODULE amp_utils = GetModuleHandleW(L"AMP.Utils.dll");
    if (!amp_utils) {
        impl_->log("AMP.Utils.dll not yet loaded in process.");
        return false;
    }

    impl_->resolve_amp_utils_exports();
    if (!impl_->get_app_prop_fn && !impl_->try_get_app_prop_fn) {
        impl_->log("SharedUtils::GetAppProperty export not found in AMP.Utils.dll.");
        return false;
    }

    try {
        const winrt::hstring key(L"MainWindow");
        const auto obj = impl_->try_get_app_prop_fn
                             ? impl_->try_get_app_prop_fn(key)
                             : impl_->get_app_prop_fn(key);
        if (!obj) {
            impl_->log("GetAppProperty(MainWindow) returned null.");
            return false;
        }
        auto win = obj.try_as<mux::Window>();
        if (!win) {
            impl_->log("GetAppProperty(MainWindow) did not cast to Microsoft.UI.Xaml.Window.");
            return false;
        }
        auto dq = win.DispatcherQueue();
        if (!dq) {
            impl_->log("MainWindow DispatcherQueue unavailable.");
            return false;
        }
        impl_->main_window = std::move(win);
        impl_->dispatcher = std::move(dq);
        attached_.store(true, std::memory_order_release);
        impl_->log("Attached cleanly to Apple Music MainWindow WinUI 3 DispatcherQueue!");
        Impl* raw = impl_.get();
        auto alive_ref = impl_->alive;
        impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
            if (!alive_ref->load(std::memory_order_acquire)) return;
            try {
                if (raw->main_window && !raw->main_closed_hooked) {
                    raw->main_closed_token = raw->main_window.Closed([raw, alive_ref](auto const&, auto const&) {
                        if (!alive_ref->load(std::memory_order_acquire)) return;
                        raw->on_main_window_closed_on_ui_thread();
                    });
                    raw->main_closed_hooked = true;
                }
                raw->ensure_playback_poll_timer_started();
                raw->ensure_playbar_sing_button_mounted_on_ui_thread();
            } catch (...) {}
        });
        return true;
    } catch (const winrt::hresult_error& ex) {
        impl_->log("WinRT error querying MainWindow: hr=" + std::to_string(ex.code().value));
        return false;
    } catch (...) {
        impl_->log("Unknown exception querying MainWindow.");
        return false;
    }
}

void LiveXamlEngine::apply_snapshot_async(std::shared_ptr<const betteram::core::CompiledThemeSnapshot> snapshot) {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, snap = std::move(snapshot)]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->apply_snapshot_on_ui_thread(snap);
        } catch (const winrt::hresult_error& ex) {
            raw->log("UI apply hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {
            raw->log("UI apply unknown exception.");
        }
    });
}

void LiveXamlEngine::set_visual_effects_async(LiveVisualEffectFlags flags) {
    {
        std::scoped_lock lk(impl_->fx_mu);
        if (impl_->has_applied_fx && impl_->pending_fx == flags) {
            // Pure audio/DSP toggle — zero visual flags changed, so skip tearing down & re-walking XAML!
            return;
        }
        impl_->pending_fx = flags;
    }
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->apply_visual_effects_on_ui_thread();
        } catch (const winrt::hresult_error& ex) {
            raw->log("Visual FX apply hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {
            raw->log("Visual FX apply unknown exception.");
        }
    });
}

LiveVisualEffectFlags LiveXamlEngine::get_visual_effects() const {
    std::scoped_lock lk(impl_->fx_mu);
    return impl_->pending_fx;
}

void LiveXamlEngine::set_playbar_position_async(std::uint8_t position) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.playbar_position = (position <= 2u) ? position : 0u;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_lyrics_centered_focus_async(bool enabled) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.lyrics_centered_focus = enabled;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_animated_covers_async(bool enabled) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.animated_covers = enabled;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_spinning_artwork_async(bool enabled) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.spinning_artwork = enabled;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_hover_time_preview_async(bool enabled) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.hover_time_preview = enabled;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_song_info_panel_async(bool enabled) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.song_info_panel = enabled;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_layout_style_async(std::uint8_t style) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.layout_style = (style <= 5u) ? style : 0u;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_artwork_backdrop_async(bool enabled) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.artwork_backdrop = enabled;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_accent_override_async(bool dynamic_song_accent, std::uint32_t custom_accent_argb) {
    LiveVisualEffectFlags next{};
    {
        std::scoped_lock lk(impl_->fx_mu);
        impl_->pending_fx.dynamic_song_accent = dynamic_song_accent;
        impl_->pending_fx.custom_accent_argb = custom_accent_argb;
        next = impl_->pending_fx;
    }
    set_visual_effects_async(next);
}

void LiveXamlEngine::set_playback_observer(PlaybackObserver observer) {
    {
        std::scoped_lock lk(impl_->playback_mu);
        impl_->playback_observer = std::move(observer);
        impl_->has_notified_playback = false;
    }
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->ensure_playback_poll_timer_started();
            raw->probe_live_playback_on_ui_thread();
        } catch (...) {}
    });
}

LivePlaybackSnapshot LiveXamlEngine::get_live_playback_snapshot() const {
    std::scoped_lock lk(impl_->playback_mu);
    return impl_->latest_playback;
}

void LiveXamlEngine::update_playback_metadata_async(
    std::string title,
    std::string artist,
    std::string album,
    double position_sec,
    double duration_sec,
    bool is_playing) {
    const std::uint64_t now_ms = GetTickCount64();
    {
        std::scoped_lock lk(impl_->playback_mu);
        impl_->ext_title = std::move(title);
        impl_->ext_artist = std::move(artist);
        impl_->ext_album = std::move(album);
        impl_->ext_position_sec = std::isfinite(position_sec) ? std::max(0.0, position_sec) : 0.0;
        impl_->ext_duration_sec = std::isfinite(duration_sec) ? std::max(0.0, duration_sec) : 0.0;
        impl_->ext_is_playing = is_playing;
        impl_->ext_updated_tick_ms = now_ms;
    }
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->probe_live_playback_on_ui_thread();
        } catch (...) {}
    });
}

void LiveXamlEngine::update_live_hud_async(std::string quality_badge_text, float energy_level) {
    {
        std::scoped_lock lk(impl_->hud_mu);
        if (!quality_badge_text.empty()) {
            impl_->hud_badge_text = std::move(quality_badge_text);
        }
        impl_->hud_energy_level = std::clamp(energy_level, 0.0f, 1.0f);
    }
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    if (!impl_->hud_fx_interested.load(std::memory_order_acquire)) return;
    if (impl_->hud_update_pending.exchange(true, std::memory_order_acq_rel)) return;

    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        raw->hud_update_pending.store(false, std::memory_order_release);
        try {
            raw->update_live_hud_on_ui_thread();
        } catch (...) {}
    });
}

void LiveXamlEngine::set_visualizer_async(bool enabled, std::uint8_t mode) {
    const std::uint8_t clamped = (mode <= 3u) ? mode : 0u;
    impl_->visualizer_mode.store(clamped, std::memory_order_release);
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, enabled, clamped]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            if (enabled) {
                if (raw->visualizer_open.load(std::memory_order_acquire) && raw->viz_ui && raw->viz_ui->root_grid) {
                    raw->update_visualizer_mode_ui_on_ui_thread(clamped);
                    if (clamped == 3u) {
                        raw->refresh_visualizer_lyrics_on_ui_thread();
                    }
                    raw->tick_visualizer_on_ui_thread();
                } else {
                    raw->build_visualizer_on_ui_thread(clamped);
                }
            } else {
                raw->teardown_visualizer_on_ui_thread();
            }
        } catch (const winrt::hresult_error& ex) {
            raw->log("set_visualizer hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {
            raw->log("set_visualizer unknown exception.");
        }
    });
}

void LiveXamlEngine::toggle_visualizer_async() {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            if (raw->visualizer_open.load(std::memory_order_acquire)) {
                raw->teardown_visualizer_on_ui_thread();
            } else {
                raw->build_visualizer_on_ui_thread(raw->visualizer_mode.load(std::memory_order_acquire));
            }
        } catch (const winrt::hresult_error& ex) {
            raw->log("toggle_visualizer hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {}
    });
}

void LiveXamlEngine::set_visualizer_mode_async(std::uint8_t mode) {
    const std::uint8_t clamped = (mode <= 3u) ? mode : 0u;
    impl_->visualizer_mode.store(clamped, std::memory_order_release);
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, clamped]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            if (raw->visualizer_open.load(std::memory_order_acquire) && raw->viz_ui && raw->viz_ui->root_grid) {
                raw->update_visualizer_mode_ui_on_ui_thread(clamped);
                if (clamped == 3u) {
                    raw->refresh_visualizer_lyrics_on_ui_thread();
                }
                raw->tick_visualizer_on_ui_thread();
            } else {
                raw->ensure_audio_shm_open();
                if (auto* s = raw->audio_shm.get()) {
                    s->visualizer_mode.store(clamped, std::memory_order_release);
                }
            }
        } catch (...) {}
    });
}

void LiveXamlEngine::push_visualizer_lyrics_async(std::string current_line, std::string next_line) {
    {
        std::scoped_lock lk(impl_->viz_lyrics_mu);
        impl_->viz_pushed_cur_lyric = trim_utf8_copy(current_line);
        impl_->viz_pushed_next_lyric = trim_utf8_copy(next_line);
        impl_->viz_pushed_lyric_tick_ms = GetTickCount64();
    }
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    if (!impl_->visualizer_open.load(std::memory_order_acquire)) return;
    if (impl_->visualizer_mode.load(std::memory_order_acquire) != 3u) return;

    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            if (raw->visualizer_open.load(std::memory_order_acquire)) {
                raw->refresh_visualizer_lyrics_on_ui_thread();
            }
        } catch (...) {}
    });
}

void LiveXamlEngine::set_live_lyric_query_callback(LiveLyricQueryCallback cb) {
    if (!impl_) return;
    std::scoped_lock lk(impl_->viz_lyric_cb_mu);
    impl_->live_lyric_query_cb = std::move(cb);
}

void LiveXamlEngine::set_lyric_sync_adjust_callback(LyricSyncAdjustCallback cb) {
    if (!impl_) return;
    std::scoped_lock lk(impl_->viz_lyric_cb_mu);
    impl_->lyric_sync_adjust_cb = std::move(cb);
}

bool LiveXamlEngine::is_visualizer_open() const {
    return impl_ && impl_->visualizer_open.load(std::memory_order_acquire);
}

void LiveXamlEngine::set_sing_change_callback(SingChangeCallback cb) {
    if (!impl_) return;
    std::scoped_lock lk(impl_->sing_cb_mu);
    impl_->sing_change_cb = std::move(cb);
}

void LiveXamlEngine::toggle_sing_popover_async() {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->ensure_playbar_sing_button_mounted_on_ui_thread();
            raw->toggle_sing_popover_on_ui_thread();
        } catch (const winrt::hresult_error& ex) {
            raw->log("toggle_sing_popover hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {}
    });
}

void LiveXamlEngine::set_sing_popover_open_async(bool open) {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, open]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->ensure_playbar_sing_button_mounted_on_ui_thread();
            if (open) {
                if (!raw->sing_popover_open.load(std::memory_order_acquire) || !raw->sing_ui || !raw->sing_ui->popover_border) {
                    raw->build_sing_popover_on_ui_thread();
                } else {
                    raw->update_sing_popover_anchor_on_ui_thread();
                    raw->tick_sing_popover_on_ui_thread();
                }
            } else {
                raw->teardown_sing_popover_on_ui_thread();
            }
        } catch (const winrt::hresult_error& ex) {
            raw->log("set_sing_popover_open hresult_error: " + std::to_string(ex.code().value));
        } catch (...) {}
    });
}

bool LiveXamlEngine::is_sing_popover_open() const {
    return impl_ && impl_->sing_popover_open.load(std::memory_order_acquire);
}

void LiveXamlEngine::show_toast_async(std::string title, std::string subtitle, int duration_ms) {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue(
        [raw, alive_ref, t = std::move(title), s = std::move(subtitle), duration_ms]() {
            if (!alive_ref->load(std::memory_order_acquire)) return;
            try {
                raw->show_toast_on_ui_thread(t, s, duration_ms);
            } catch (const winrt::hresult_error& ex) {
                raw->log("show_toast_async hresult_error: " + std::to_string(ex.code().value));
            } catch (...) {}
        });
}

void LiveXamlEngine::seek_to_seconds_async(double sec) {
    if (!std::isfinite(sec)) return;
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, sec]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->seek_to_seconds_on_ui_thread(sec);
        } catch (...) {}
    });
}

void LiveXamlEngine::set_ab_loop_async(bool active, double a_sec, double b_sec) {
    const bool valid = active &&
                       std::isfinite(a_sec) &&
                       std::isfinite(b_sec) &&
                       a_sec >= 0.0 &&
                       a_sec < b_sec;
    {
        std::scoped_lock lk(impl_->ab_mu);
        impl_->ab_loop_active = valid;
        impl_->ab_loop_a_sec = valid ? a_sec : 0.0;
        impl_->ab_loop_b_sec = valid ? b_sec : 0.0;
        impl_->ab_last_seek_tick_ms = 0u;
    }
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, valid, a_sec, b_sec]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->set_ab_loop_on_ui_thread(valid, a_sec, b_sec);
        } catch (...) {}
    });
}

void LiveXamlEngine::trigger_transport_action_async(std::uint32_t action_code) {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, action_code]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->trigger_transport_action_on_ui_thread(action_code);
        } catch (...) {}
    });
}

void LiveXamlEngine::mount_exchange_async() {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    if (exchange_mounted_.load(std::memory_order_acquire)) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    auto* mounted_flag = &exchange_mounted_;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, mounted_flag]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            if (raw->main_window && raw->exchange_ui) {
                if (auto root = raw->main_window.Content().try_as<mux::FrameworkElement>()) {
                    if (raw->exchange_ui->attach_to_visual_tree(root)) {
                        mounted_flag->store(true, std::memory_order_release);
                        raw->hook_content_frame_navigation(root);
                        raw->ensure_sync_timer_started();
                        // Always-available in-window Ctrl+Alt+C shortcut to toggle BetterAM Exchange
                        // even if the sidebar is collapsed (e.g. Zen Focus Mode or narrow window).
                        try {
                            root.PreviewKeyDown([raw, alive_ref](auto const&, mux::Input::KeyRoutedEventArgs const& args) {
                                if (!alive_ref->load(std::memory_order_acquire)) return;
                                try {
                                    if (args.Key() == winrt::Windows::System::VirtualKey::C &&
                                        (GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
                                        (GetKeyState(VK_MENU) & 0x8000) != 0 &&
                                        raw->exchange_ui) {
                                        args.Handled(true);
                                        raw->exchange_ui->toggle_open();
                                    }
                                } catch (...) {}
                            });
                        } catch (...) {}
                        if (raw->current_snapshot) {
                            raw->exchange_ui->apply_theme_snapshot(raw->current_snapshot);
                        }
                        raw->apply_visual_effects_on_ui_thread();
                    }
                }
            }
        } catch (const winrt::hresult_error& ex) {
            raw->log("mount_exchange hresult_error: " + std::to_string(ex.code().value) + " " + wide_to_utf8(ex.message()));
        } catch (...) {
            raw->log("mount_exchange unknown exception.");
        }
    });
}

void LiveXamlEngine::set_exchange_open_async(bool open) {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref, open]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            if (raw->main_window && raw->exchange_ui) {
                if (auto root = raw->main_window.Content().try_as<mux::FrameworkElement>()) {
                    static_cast<void>(raw->exchange_ui->attach_to_visual_tree(root));
                }
                raw->exchange_ui->set_open(open);
            }
        } catch (const winrt::hresult_error& ex) {
            raw->log("set_exchange_open hresult_error: " + std::to_string(ex.code().value) + " " + wide_to_utf8(ex.message()));
        } catch (...) {
            raw->log("set_exchange_open unknown exception.");
        }
    });
}

void LiveXamlEngine::tick_exchange_rehearsal_async() {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            if (raw->exchange_ui) raw->exchange_ui->tick_rehearsal();
        } catch (...) {}
    });
}

void LiveXamlEngine::dump_xaml_tree_async() {
    if (!attached_.load(std::memory_order_acquire) || !impl_->dispatcher) return;
    Impl* raw = impl_.get();
    auto alive_ref = impl_->alive;
    impl_->dispatcher.TryEnqueue([raw, alive_ref]() {
        if (!alive_ref->load(std::memory_order_acquire)) return;
        try {
            raw->dump_tree_on_ui_thread();
        } catch (...) {}
    });
}

} // namespace betteram::runtime
