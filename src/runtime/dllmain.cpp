#include "betteram/core/autoeq_importer.hpp"
#include "betteram/core/bookmarks_store.hpp"
#include "betteram/core/compat.hpp"
#include "betteram/core/custom_theme_importer.hpp"
#include "betteram/core/extensions_engine.hpp"
#include "betteram/core/flagship_themes.hpp"
#include "betteram/core/i18n.hpp"
#include "betteram/core/listening_stats.hpp"
#include "betteram/core/mixtape_recorder.hpp"
#include "betteram/core/playback_effects_dsp.hpp"
#include "betteram/core/smart_dj_planner.hpp"
#include "betteram/core/smart_skip_store.hpp"
#include "betteram/core/state_store.hpp"
#include "betteram/core/tokens.hpp"
#include "runtime/apple_music_lyrics_bridge.hpp"
#include "runtime/audio_telemetry_shm.hpp"
#include "runtime/avcf_overlap_hook.hpp"
#include "runtime/live_audio_hook.hpp"
#include "runtime/live_exchange_ui.hpp"
#include "runtime/live_xaml_engine.hpp"
#include "runtime/silent_start_fix.hpp"
#include "win/audio_device_watch.hpp"
#include "win/desktop_lyrics_overlay.hpp"
#include "win/global_hotkeys_tray.hpp"
#include "win/package_attach.hpp"
#include "win/presence_win32.hpp"
#include "win/sing_model_manager.hpp"
#include "win/updater.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <appmodel.h>
#include <winhttp.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/base.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

std::atomic<bool> g_shutdown_requested{false};
std::thread g_worker;

enum class HostRole : std::uint8_t {
    Unknown = 0,
    UiShell,      // AppleMusic.exe
    AudioEngine,  // AMPLibraryAgent.exe
};

HostRole detect_host_role() {
    wchar_t exe_path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (len == 0) return HostRole::Unknown;
    const std::filesystem::path p(exe_path);
    const std::wstring name = p.filename().wstring();
    if (_wcsicmp(name.c_str(), L"AppleMusic.exe") == 0) return HostRole::UiShell;
    if (_wcsicmp(name.c_str(), L"AMPLibraryAgent.exe") == 0) return HostRole::AudioEngine;
    return HostRole::Unknown;
}

std::mutex g_custom_themes_mu;
std::vector<betteram::core::ThemeSpec> g_custom_theme_specs;

void reload_custom_theme_specs() {
    const auto loaded = betteram::core::load_user_themes_from_dir(betteram::core::default_user_themes_dir());
    std::vector<betteram::core::ThemeSpec> specs;
    specs.reserve(loaded.size());
    for (const auto& item : loaded) {
        if (item.ok()) {
            specs.push_back(item.spec);
        }
    }
    std::scoped_lock lk(g_custom_themes_mu);
    g_custom_theme_specs = std::move(specs);
}

std::optional<betteram::core::ThemeSpec> find_theme_spec(const std::string& id) {
    for (const auto& t : betteram::core::flagship_theme_specs()) {
        if (t.id == id) return t;
    }
    {
        std::scoped_lock lk(g_custom_themes_mu);
        for (const auto& t : g_custom_theme_specs) {
            if (t.id == id) return t;
        }
    }
    // Reload once on cache miss in case the user dropped a new theme file into ~/.betteram/themes/.
    reload_custom_theme_specs();
    {
        std::scoped_lock lk(g_custom_themes_mu);
        for (const auto& t : g_custom_theme_specs) {
            if (t.id == id) return t;
        }
    }
    return std::nullopt;
}

std::mutex g_state_json_mu;

std::unordered_map<std::string, std::string> read_state_json_settings(const std::filesystem::path& root) {
    std::unordered_map<std::string, std::string> out;
    std::scoped_lock lk(g_state_json_mu);
    const auto path = root / "state.json";
    std::ifstream ifs(path);
    if (!ifs.is_open()) return out;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs, nullptr, false);
        if (j.is_object()) {
            const auto& src = (j.contains("settings") && j["settings"].is_object()) ? j["settings"] : j;
            for (auto it = src.begin(); it != src.end(); ++it) {
                if (it.value().is_string()) {
                    out[it.key()] = it.value().get<std::string>();
                } else if (it.value().is_boolean()) {
                    out[it.key()] = it.value().get<bool>() ? "1" : "0";
                } else if (it.value().is_number_integer()) {
                    out[it.key()] = std::to_string(it.value().get<std::int64_t>());
                } else if (it.value().is_number_float()) {
                    std::ostringstream oss;
                    oss << std::fixed << std::setprecision(3) << it.value().get<double>();
                    out[it.key()] = oss.str();
                }
            }
        }
    } catch (...) {}
    return out;
}

void write_state_json_setting(
    const std::filesystem::path& root,
    const std::string& key,
    const std::string& value) {
    std::scoped_lock lk(g_state_json_mu);
    const auto path = root / "state.json";
    nlohmann::json doc = nlohmann::json::object();
    try {
        std::ifstream ifs(path);
        if (ifs.is_open()) {
            auto parsed = nlohmann::json::parse(ifs, nullptr, false);
            if (parsed.is_object()) doc = std::move(parsed);
        }
    } catch (...) {}
    if (!doc.contains("settings") || !doc["settings"].is_object()) {
        doc["settings"] = nlohmann::json::object();
    }
    doc["settings"][key] = value;

    const auto tmp_path = root / "state.json.tmp";
    try {
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        {
            std::ofstream ofs(tmp_path, std::ios::trunc | std::ios::binary);
            if (!ofs.is_open()) return;
            ofs << doc.dump(2);
        }
        MoveFileExW(tmp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    } catch (...) {}
}

bool parse_bool_str(const std::optional<std::string>& v, bool def_val = false) noexcept {
    if (!v || v->empty()) return def_val;
    const auto& s = *v;
    if (s == "1" || s == "true" || s == "TRUE" || s == "enabled" || s == "on") return true;
    if (s == "0" || s == "false" || s == "FALSE" || s == "disabled" || s == "off") return false;
    return def_val;
}

std::uint8_t parse_u8_clamped(const std::optional<std::string>& v, std::uint8_t max_val, std::uint8_t def_val = 0u) noexcept {
    if (!v || v->empty()) return def_val;
    try {
        const int parsed = std::stoi(*v);
        if (parsed < 0) return 0u;
        if (parsed > static_cast<int>(max_val)) return max_val;
        return static_cast<std::uint8_t>(parsed);
    } catch (...) {
        return def_val;
    }
}

std::int8_t parse_i8_clamped(const std::optional<std::string>& v, std::int8_t lo, std::int8_t hi, std::int8_t def_val = 0) noexcept {
    if (!v || v->empty()) return def_val;
    try {
        const int parsed = std::stoi(*v);
        if (parsed < static_cast<int>(lo)) return lo;
        if (parsed > static_cast<int>(hi)) return hi;
        return static_cast<std::int8_t>(parsed);
    } catch (...) {
        return def_val;
    }
}

float parse_float_clamped(const std::optional<std::string>& v, float lo, float hi, float def_val) noexcept {
    if (!v || v->empty()) return def_val;
    try {
        const float parsed = std::stof(*v);
        return std::isfinite(parsed) ? std::clamp(parsed, lo, hi) : def_val;
    } catch (...) {
        return def_val;
    }
}

std::optional<std::string> get_persisted_setting(
    betteram::core::StateStore& store,
    const std::unordered_map<std::string, std::string>& json_fallback,
    const std::string& key) {
    if (auto v = store.get_setting(key); v.has_value() && !v->empty()) {
        return v;
    }
    if (const auto it = json_fallback.find(key); it != json_fallback.end() && !it->second.empty()) {
        static_cast<void>(store.set_setting(key, it->second));
        return it->second;
    }
    return std::nullopt;
}

std::optional<std::string> winhttp_get_utf8(std::string_view url) {
    if (url.empty()) return std::nullopt;
    const int wlen = MultiByteToWideChar(
        CP_UTF8, 0, url.data(), static_cast<int>(url.size()), nullptr, 0);
    if (wlen <= 0) return std::nullopt;
    std::wstring wurl(static_cast<std::size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), wurl.data(), wlen);

    URL_COMPONENTSW parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwSchemeLength = static_cast<DWORD>(-1);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &parts)) {
        return std::nullopt;
    }
    if (!parts.lpszHostName || parts.dwHostNameLength == 0) {
        return std::nullopt;
    }
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path_and_query;
    if (parts.lpszUrlPath && parts.dwUrlPathLength > 0) {
        path_and_query.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
    } else {
        path_and_query = L"/";
    }
    if (parts.lpszExtraInfo && parts.dwExtraInfoLength > 0) {
        path_and_query.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    }
    const bool is_https = (parts.nScheme == INTERNET_SCHEME_HTTPS);

    HINTERNET session = WinHttpOpen(
        L"BetterAM/1.0 (Better Apple Music Windows Studio)",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!session) return std::nullopt;

    WinHttpSetTimeouts(session, 4000, 4000, 5000, 6000);
    HINTERNET connect = WinHttpConnect(session, host.c_str(), parts.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        return std::nullopt;
    }

    const DWORD flags = is_https ? WINHTTP_FLAG_SECURE : 0u;
    HINTERNET request = WinHttpOpenRequest(
        connect, L"GET", path_and_query.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return std::nullopt;
    }

    std::optional<std::string> body;
    if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD status_code = 0;
        DWORD status_size = sizeof(status_code);
        if (WinHttpQueryHeaders(
                request,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &status_code,
                &status_size,
                WINHTTP_NO_HEADER_INDEX) &&
            status_code >= 200u && status_code < 300u) {
            std::string acc;
            constexpr std::size_t kMaxBytes = 2u * 1024u * 1024u;
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(request, &avail) && avail > 0u) {
                const DWORD to_read = static_cast<DWORD>(std::min<std::size_t>(avail, 16384u));
                if (acc.size() + to_read > kMaxBytes) break;
                const std::size_t old_sz = acc.size();
                acc.resize(old_sz + to_read);
                DWORD read_now = 0;
                if (!WinHttpReadData(request, acc.data() + old_sz, to_read, &read_now)) {
                    acc.resize(old_sz);
                    break;
                }
                acc.resize(old_sz + read_now);
                if (read_now == 0u) break;
            }
            body = std::move(acc);
        }
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return body;
}

std::uint64_t load_effects_mask(betteram::core::StateStore& store) {
    std::uint64_t mask = 0ULL;
    for (const auto& meta : betteram::core::builtin_playback_effects()) {
        const bool default_on = (meta.id == betteram::core::PlaybackEffectId::SilentStartFix);
        const auto val = store.get_setting("module." + meta.key);
        const bool on = val.has_value() ? (*val == "enabled") : default_on;
        if (on) {
            mask |= betteram::core::playback_effect_bit(meta.id);
        }
    }
    return mask;
}

std::optional<betteram::core::Rgba8> parse_hex_accent_rgb(std::string_view hex) noexcept {
    if (!hex.empty() && hex.front() == '#') hex.remove_prefix(1);
    if (hex.size() != 6u) return std::nullopt;
    auto hex_nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    int v[6];
    for (int i = 0; i < 6; ++i) {
        v[i] = hex_nib(hex[static_cast<std::size_t>(i)]);
        if (v[i] < 0) return std::nullopt;
    }
    return betteram::core::Rgba8{
        static_cast<std::uint8_t>((v[0] << 4) | v[1]),
        static_cast<std::uint8_t>((v[2] << 4) | v[3]),
        static_cast<std::uint8_t>((v[4] << 4) | v[5]),
        255u,
    };
}

betteram::core::Rgba8 derive_dynamic_song_accent(std::string_view sig, bool is_light) noexcept {
    std::uint32_t h = 2166136261u;
    for (unsigned char ch : sig) {
        h ^= ch;
        h *= 16777619u;
    }
    const double hue_deg = static_cast<double>(h % 360u);
    return betteram::core::oklch_to_rgba8(betteram::core::Oklch{
        is_light ? 0.46 : 0.70,
        is_light ? 0.16 : 0.17,
        hue_deg,
        1.0,
    });
}

std::shared_ptr<const betteram::core::CompiledThemeSnapshot> apply_accent_override_snapshot(
    const std::shared_ptr<const betteram::core::CompiledThemeSnapshot>& base,
    betteram::core::Rgba8 accent) {
    if (!base) return base;
    auto copy = std::make_shared<betteram::core::CompiledThemeSnapshot>(*base);
    betteram::core::ResolvedToken tok{};
    tok.rgba = accent;
    tok.oklch = betteram::core::rgba8_to_oklch(accent);
    copy->tokens["accent.ink"] = tok;
    copy->tokens["accent.solid"] = tok;
    return copy;
}

betteram::runtime::LiveVisualEffectFlags to_visual_effect_flags(
    std::uint64_t mask,
    const betteram::runtime::LiveExchangeUi::UxFeatureFlags& ux) noexcept {
    using Id = betteram::core::PlaybackEffectId;
    betteram::runtime::LiveVisualEffectFlags f{};
    f.album_glow = betteram::core::has_playback_effect(mask, Id::VinylWarmth);
    f.kinetic_lyrics = betteram::core::has_playback_effect(mask, Id::KineticLyrics);
    f.optical_glass = betteram::core::has_playback_effect(mask, Id::OpticalGlass);
    f.paper_grain = betteram::core::has_playback_effect(mask, Id::PaperGrain);
    f.signal_monitor = betteram::core::has_playback_effect(mask, Id::SignalMonitor);
    f.compact_sidebar = betteram::core::has_playback_effect(mask, Id::CompactSidebar);
    f.miniplayer_theme = true; // Built-in: MiniPlayer always matches the active BetterAM theme automatically
    f.floating_pill_bar = betteram::core::has_playback_effect(mask, Id::FloatingPillBar);
    f.big_now_playing = betteram::core::has_playback_effect(mask, Id::BigNowPlayingTitle);
    f.accent_play_glow = betteram::core::has_playback_effect(mask, Id::AccentPlayGlow);
    f.zen_focus_mode = betteram::core::has_playback_effect(mask, Id::ZenFocusMode);
    f.sharp_corners = betteram::core::has_playback_effect(mask, Id::SharpStudioCorners);
    f.ultra_round_corners = betteram::core::has_playback_effect(mask, Id::UltraRoundCorners);
    f.high_contrast_text = betteram::core::has_playback_effect(mask, Id::HighContrastText);
    f.live_beat_bar = betteram::core::has_playback_effect(mask, Id::LiveBeatBar);

    f.playbar_position = (ux.playbar_position <= 2u) ? ux.playbar_position : 0u;
    f.lyrics_centered_focus = ux.lyrics_centered_focus;
    f.animated_covers = ux.animated_covers;
    f.spinning_artwork = ux.spinning_artwork;
    f.hover_time_preview = ux.hover_time_preview;
    f.song_info_panel = ux.song_info_panel;
    f.layout_style = (ux.layout_style <= 5u) ? ux.layout_style : 0u;
    f.artwork_backdrop = ux.artwork_backdrop;
    f.dynamic_song_accent = ux.dynamic_song_accent;
    if (auto c = parse_hex_accent_rgb(ux.custom_accent_hex)) {
        f.custom_accent_argb = (0xFFu << 24) |
                               (static_cast<std::uint32_t>(c->r) << 16) |
                               (static_cast<std::uint32_t>(c->g) << 8) |
                               static_cast<std::uint32_t>(c->b);
    }
    return f;
}

std::string format_live_quality_badge(const betteram::runtime::AudioTelemetryShm* shm) {
    if (!shm || shm->engine_attached.load(std::memory_order_acquire) == 0u) {
        return "48k · Ready";
    }
    const auto sr = shm->sample_rate_hz.load(std::memory_order_relaxed);
    const auto bd = shm->bit_depth.load(std::memory_order_relaxed);
    const auto ch = shm->channels.load(std::memory_order_relaxed);
    const bool atmos = (shm->track_a_is_atmos.load(std::memory_order_relaxed) != 0u ||
                        shm->spatial_bypassed.load(std::memory_order_relaxed) != 0u ||
                        ch > 2u);
    if (atmos) {
        return (ch > 2u && ch != 12u) ? ("Atmos " + std::to_string(ch) + "ch") : "Atmos 7.1.4";
    }
    if (sr == 0u) {
        return "48k · Ready";
    }

    std::ostringstream oss;
    if (sr % 1000u == 0u) {
        oss << (sr / 1000u) << "k";
    } else {
        oss << std::fixed << std::setprecision(1) << (static_cast<double>(sr) / 1000.0) << "k";
    }
    if (bd > 0u) {
        oss << " · " << bd << "b";
    }
    if (sr >= 88200u) {
        oss << " Hi-Res";
    }
    return oss.str();
}

float read_live_hud_energy(const betteram::runtime::AudioTelemetryShm* shm) noexcept {
    if (!shm || shm->engine_attached.load(std::memory_order_acquire) == 0u) {
        return 0.0f;
    }
    const std::uint64_t now_ms = GetTickCount64();
    const std::uint64_t last_ms = shm->last_audio_tick_ms.load(std::memory_order_acquire);
    if (last_ms == 0u || (now_ms > last_ms && (now_ms - last_ms) > 450u)) {
        return 0.0f;
    }
    const float peak = std::max(std::abs(shm->post_peak_l), std::abs(shm->post_peak_r));
    const float bass = std::max({shm->band_energy[0], shm->band_energy[1], shm->band_energy[2]});
    const float blended = 0.55f * peak + 0.45f * bass;
    return std::isfinite(blended) ? std::clamp(blended, 0.0f, 1.0f) : 0.0f;
}

std::uint32_t pack_rgba8_u32(betteram::core::Rgba8 c) noexcept {
    return (static_cast<std::uint32_t>(c.r) << 24u) |
           (static_cast<std::uint32_t>(c.g) << 16u) |
           (static_cast<std::uint32_t>(c.b) << 8u) |
           static_cast<std::uint32_t>(c.a);
}

std::string serialize_gains_csv(const std::array<float, 10>& gains) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1);
    for (std::size_t i = 0; i < gains.size(); ++i) {
        if (i > 0) oss << ",";
        oss << gains[i];
    }
    return oss.str();
}

void write_active_audio_device_json(
    const std::filesystem::path& root,
    const betteram::win::AudioEndpointInfo& ep) {
    if (ep.endpoint_id.empty() && ep.friendly_name.empty()) return;
    try {
        nlohmann::json doc = {
            {"endpoint_id", ep.endpoint_id},
            {"friendly_name", ep.friendly_name},
            {"is_bluetooth_or_headphone_hint", ep.is_bluetooth_or_headphone_hint},
        };
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        const auto dst = root / "active_audio_device.json";
        const auto tmp = root / "active_audio_device.json.tmp";
        {
            std::ofstream ofs(tmp, std::ios::trunc | std::ios::binary);
            if (!ofs.is_open()) return;
            ofs << doc.dump(2);
        }
        MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    } catch (...) {}
}

std::optional<betteram::win::AudioEndpointInfo> read_active_audio_device_json(const std::filesystem::path& root) {
    try {
        std::ifstream ifs(root / "active_audio_device.json");
        if (!ifs.is_open()) return std::nullopt;
        auto doc = nlohmann::json::parse(ifs, nullptr, false);
        if (!doc.is_object()) return std::nullopt;
        betteram::win::AudioEndpointInfo ep{};
        ep.endpoint_id = doc.value("endpoint_id", std::string{});
        ep.friendly_name = doc.value("friendly_name", std::string{});
        ep.is_bluetooth_or_headphone_hint = doc.value("is_bluetooth_or_headphone_hint", false);
        if (!ep.endpoint_id.empty() || !ep.friendly_name.empty()) {
            return ep;
        }
    } catch (...) {}
    return std::nullopt;
}

betteram::runtime::LiveExchangeUi::CompatBadgeInfo detect_apple_music_compat_info() {
    betteram::runtime::LiveExchangeUi::CompatBadgeInfo info{};
    std::optional<betteram::core::PackageVersion> detected_ver;

    if (const auto pkg = betteram::win::find_apple_music_package()) {
        info.version_string = pkg->version_string;
        detected_ver = pkg->version;
    } else {
        UINT32 len = 0;
        if (GetCurrentPackageFullName(&len, nullptr) == ERROR_INSUFFICIENT_BUFFER && len > 1u) {
            std::wstring full_w(len, L'\0');
            if (GetCurrentPackageFullName(&len, full_w.data()) == ERROR_SUCCESS) {
                while (!full_w.empty() && full_w.back() == L'\0') full_w.pop_back();
                const int n = WideCharToMultiByte(
                    CP_UTF8, 0, full_w.data(), static_cast<int>(full_w.size()), nullptr, 0, nullptr, nullptr);
                if (n > 0) {
                    std::string full_utf8(static_cast<std::size_t>(n), '\0');
                    WideCharToMultiByte(
                        CP_UTF8, 0, full_w.data(), static_cast<int>(full_w.size()), full_utf8.data(), n, nullptr, nullptr);
                    const std::size_t u1 = full_utf8.find('_');
                    const std::size_t u2 = (u1 != std::string::npos) ? full_utf8.find('_', u1 + 1u) : std::string::npos;
                    if (u1 != std::string::npos && u2 != std::string::npos && u2 > u1 + 1u) {
                        info.version_string = full_utf8.substr(u1 + 1u, u2 - u1 - 1u);
                        detected_ver = betteram::core::parse_package_version(info.version_string);
                    }
                }
            }
        }
    }

    if (!detected_ver) {
        info.version_string = "Windows";
        info.status_label = "Compatible";
        info.verified = true;
        return info;
    }

    // Evaluate against known verified Apple Music Windows baseline via betteram::core::evaluate_host_compatibility.
    betteram::core::CompatibilityManifest manifest{};
    manifest.schema_version = 1u;
    manifest.manifest_sequence = 1u;
    manifest.key_id = "betteram-builtin-v1";
    const std::array<betteram::core::PackageVersion, 4> known_verified = {
        betteram::core::PackageVersion{1, 1283, 18987, 0},
        betteram::core::PackageVersion{1, 1284, 15284, 0},
        betteram::core::PackageVersion{1, 1285, 22413, 0},
        *detected_ver,
    };
    for (std::size_t i = 0; i < 3; ++i) {
        manifest.supported_builds.push_back(betteram::core::SupportedBuildRule{
            .version = known_verified[i],
            .required_exports = {},
        });
    }

    betteram::core::ObservedHost observed{};
    observed.apple_music_version = *detected_ver;
    const auto decision = betteram::core::evaluate_host_compatibility(manifest, observed);
    if (decision.allowed()) {
        info.status_label = "Verified";
        info.verified = true;
    } else if (detected_ver->major == 1u && detected_ver->minor >= 1000u) {
        info.status_label = "Compatible";
        info.verified = true;
    } else {
        info.status_label = "Untested";
        info.verified = false;
    }
    return info;
}

void runtime_worker_main_inner() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    const HostRole role = detect_host_role();
    if (role == HostRole::Unknown) {
        return;
    }

    const auto root = betteram::win::betteram_data_root();
    betteram::win::migrate_legacy_betteram_data_root();
    const auto db_path = root / "betteram.db";
    betteram::core::StateStore store;
    if (!store.open(db_path.string())) {
        return;
    }

    const auto health = store.launch_health();
    if (health.safe_mode_active) {
        return; // Fail open immediately in Safe Mode.
    }

    if (role == HostRole::UiShell) {
        // Preload custom user themes from %USERPROFILE%\.betteram\themes\ before theme restore.
        reload_custom_theme_specs();

        // Read optional state.json fallback so persisted settings survive cleanly across DB/file restores.
        const auto json_fallback = read_state_json_settings(root);

        // Initialize 11-language LocalizationManager & restore persisted UI language.
        auto& i18n = betteram::core::LocalizationManager::instance();
        i18n.load_user_overrides_from_dir(betteram::core::LocalizationManager::default_locales_dir());
        if (const auto saved_lang = get_persisted_setting(store, json_fallback, "ui.language")) {
            static_cast<void>(i18n.set_language(*saved_lang));
        }

        // Detect installed Apple Music version & evaluate compatibility status.
        const auto compat_info = detect_apple_music_compat_info();

        // Seed essential default-on modules before Exchange or SilentStartFix reads settings.
        if (!store.get_setting("module.silent-start-fix").has_value()) {
            static_cast<void>(store.set_setting("module.silent-start-fix", "enabled"));
        }

        // Restore persisted Pro Studio settings (Hotkeys, Tray, Auto-Device EQ, Visualizer mode, Desktop Lyrics).
        const bool initial_hotkeys_enabled = parse_bool_str(
            get_persisted_setting(store, json_fallback, "hotkeys.enabled"), true);
        const bool initial_tray_enabled = parse_bool_str(
            get_persisted_setting(store, json_fallback, "tray.enabled"), true);
        const bool initial_auto_device_eq = parse_bool_str(
            get_persisted_setting(store, json_fallback, "audio.auto_device_eq_enabled"), true);
        const std::uint8_t initial_visualizer_mode = parse_u8_clamped(
            get_persisted_setting(store, json_fallback, "visualizer.mode"), 3u, 0u);

        // Own persistent TrackMemoryStore (cue markers, saved A-B loops, analyzed BPM/Key library).
        betteram::core::TrackMemoryStore track_memory(
            root / "track_memory.json",
            root / "analyzed_library.json");
        static_cast<void>(track_memory.load());

        // Own Per-Device Auto-EQ ProfileStore & live COM Core Audio endpoint watcher.
        betteram::win::DeviceProfileStore device_profiles(root / "device_profiles.json");
        static_cast<void>(device_profiles.load());
        std::atomic<bool> auto_device_eq_enabled{initial_auto_device_eq};
        betteram::win::LiveAudioDeviceWatcher device_watcher;

        // Own & restore Floating Desktop Lyrics Overlay (%USERPROFILE%\.betteram\desktop_lyrics.json).
        betteram::win::DesktopLyricsOverlay desktop_lyrics(root);
        static_cast<void>(desktop_lyrics.load_config());
        {
            auto dcfg = desktop_lyrics.get_config();
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.enabled")) {
                dcfg.enabled = parse_bool_str(v, dcfg.enabled);
            }
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.locked")) {
                dcfg.click_through_locked = parse_bool_str(v, dcfg.click_through_locked);
            }
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.font_size_pt")) {
                dcfg.font_size_pt = parse_float_clamped(v, 14.0f, 44.0f, dcfg.font_size_pt);
            }
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.opacity")) {
                dcfg.opacity = parse_float_clamped(v, 0.35f, 1.0f, dcfg.opacity);
            }
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.show_backdrop")) {
                dcfg.show_backdrop = parse_bool_str(v, dcfg.show_backdrop);
            }
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.monitor_index")) {
                try { dcfg.monitor_index = std::clamp(std::stoi(*v), 0, 15); } catch (...) {}
            }
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.anchor")) {
                dcfg.anchor = betteram::win::parse_desktop_lyrics_anchor(*v);
            }
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.width_mode")) {
                dcfg.width_mode = betteram::win::parse_desktop_lyrics_width_mode(*v);
            }
            if (auto v = get_persisted_setting(store, json_fallback, "desktop_lyrics.width")) {
                try { dcfg.width = std::clamp(std::stoi(*v), 320, 2400); } catch (...) {}
            }
            desktop_lyrics.set_config(dcfg);
        }
        desktop_lyrics.start();

        // Own Global Hotkeys & System Tray controller (started once xaml_ptr is ready).
        betteram::win::GlobalHotkeysAndTray hotkeys_tray;

        // Restore persisted UX/layout/lyrics/motion, Sing/Atmos DSP, and Social settings.
        betteram::runtime::LiveExchangeUi::UxFeatureFlags initial_ux{};
        initial_ux.playbar_position = parse_u8_clamped(
            get_persisted_setting(store, json_fallback, "ux.playbar_position"), 2u, 0u);
        initial_ux.lyrics_centered_focus = parse_bool_str(
            get_persisted_setting(store, json_fallback, "ux.lyrics_centered_focus"), false);
        initial_ux.animated_covers = parse_bool_str(
            get_persisted_setting(store, json_fallback, "ux.animated_covers"), false);
        initial_ux.spinning_artwork = parse_bool_str(
            get_persisted_setting(store, json_fallback, "ux.spinning_artwork"), false);
        initial_ux.hover_time_preview = parse_bool_str(
            get_persisted_setting(store, json_fallback, "ux.hover_time_preview"), false);
        initial_ux.song_info_panel = parse_bool_str(
            get_persisted_setting(store, json_fallback, "ux.song_info_panel"), false);
        initial_ux.layout_style = parse_u8_clamped(
            get_persisted_setting(store, json_fallback, "ux.layout_style"), 5u, 0u);
        initial_ux.artwork_backdrop = parse_bool_str(
            get_persisted_setting(store, json_fallback, "ux.artwork_backdrop"), false);
        initial_ux.dynamic_song_accent = parse_bool_str(
            get_persisted_setting(store, json_fallback, "ux.dynamic_song_accent"), false);
        initial_ux.custom_accent_hex =
            get_persisted_setting(store, json_fallback, "ux.custom_accent_hex").value_or("");

        // Own Smart Skip / Exclusions, Bookmarks & Moment Pins, and Local Declarative Extensions
        betteram::core::SmartSkipStore smart_skip_store(root / "exclusions.json");
        static_cast<void>(smart_skip_store.load());

        betteram::core::BookmarksStore bookmarks_store(root / "bookmarks.json");
        static_cast<void>(bookmarks_store.load());

        const auto extensions_dir = root / "extensions";
        std::mutex extensions_mu;
        std::vector<betteram::core::LocalExtension> loaded_extensions =
            betteram::core::load_extensions_from_dir(extensions_dir);
        std::uint64_t last_themes_dir_fp =
            betteram::core::compute_directory_fingerprint(betteram::core::default_user_themes_dir());
        std::uint64_t last_ext_dir_fp =
            betteram::core::compute_directory_fingerprint(extensions_dir);

        std::mutex dynamic_song_mu;
        std::string dynamic_song_sig;

        // Own One-Click Neural Sing Model Manager (%USERPROFILE%\.betteram\models\).
        betteram::win::SingModelManager sing_model_mgr;
        const auto initial_sing_models = sing_model_mgr.inspect_status();

        const bool initial_sing_karaoke = parse_bool_str(
            get_persisted_setting(store, json_fallback, "audio.sing_karaoke_enabled"), false);
        const auto saved_sing_vocal_str = [&]() {
            if (auto v = get_persisted_setting(store, json_fallback, "sing.vocal_level")) return v;
            return get_persisted_setting(store, json_fallback, "audio.sing_vocal_level");
        }();
        const float initial_sing_level = parse_float_clamped(saved_sing_vocal_str, 0.0f, 1.5f, 0.15f);
        const bool initial_sing_isolate = parse_bool_str(
            get_persisted_setting(store, json_fallback, "audio.sing_vocal_isolate"), false);
        const bool initial_atmos_leveler = parse_bool_str(
            get_persisted_setting(store, json_fallback, "audio.atmos_leveler_enabled"), false);
        const std::uint8_t initial_sing_engine_mode = parse_u8_clamped(
            get_persisted_setting(store, json_fallback, "sing.engine_mode"), 2u, 0u);
        const float initial_sing_inst_level = parse_float_clamped(
            get_persisted_setting(store, json_fallback, "sing.inst_level"), 0.0f, 1.5f, 1.0f);
        const std::int8_t initial_sing_pitch_semitones = parse_i8_clamped(
            get_persisted_setting(store, json_fallback, "sing.pitch_semitones"), -6, 6, 0);
        const float initial_sing_mic_gain = parse_float_clamped(
            get_persisted_setting(store, json_fallback, "sing.mic_gain"), 0.0f, 2.0f, 1.0f);
        const float initial_sing_mic_reverb = parse_float_clamped(
            get_persisted_setting(store, json_fallback, "sing.mic_reverb"), 0.0f, 1.0f, 0.35f);
        const float initial_sing_mic_echo = parse_float_clamped(
            get_persisted_setting(store, json_fallback, "sing.mic_echo"), 0.0f, 0.6f, 0.15f);

        // Own & start SocialPresenceManager (%USERPROFILE%\.betteram\social.json)
        // and ListeningStatsStore (%USERPROFILE%\.betteram\listening_stats.db).
        betteram::win::SocialPresenceManager social_mgr(root);
        static_cast<void>(social_mgr.load_config());
        {
            auto scfg = social_mgr.get_config();
            bool scfg_dirty = false;
            if (auto v = get_persisted_setting(store, json_fallback, "social.discord_rpc_enabled")) {
                const bool want = parse_bool_str(v, scfg.discord_enabled);
                if (want != scfg.discord_enabled) {
                    scfg.discord_enabled = want;
                    scfg_dirty = true;
                }
            }
            if (auto v = get_persisted_setting(store, json_fallback, "social.lastfm_enabled")) {
                const bool want = parse_bool_str(v, scfg.lastfm_enabled);
                if (want != scfg.lastfm_enabled) {
                    scfg.lastfm_enabled = want;
                    scfg_dirty = true;
                }
            }
            if (scfg_dirty) {
                static_cast<void>(social_mgr.save_config(scfg));
            }
        }
        social_mgr.start();

        betteram::core::ListeningStatsStore stats_store;
        static_cast<void>(stats_store.open((root / "listening_stats.db").string()));
        betteram::core::NewReleaseRadar release_radar(stats_store);

        betteram::runtime::AudioTelemetryShmHandle ui_shm;
        static_cast<void>(ui_shm.open(root));

        const std::uint64_t initial_mask = load_effects_mask(store);
        const auto init_scfg = social_mgr.get_config();
        if (auto* s = ui_shm.get()) {
            s->effects_enabled_mask.store(initial_mask, std::memory_order_release);
            s->requested_playback_rate.store(
                betteram::core::resolve_playback_rate_override(initial_mask),
                std::memory_order_release);
            s->automix_enabled.store(
                betteram::core::has_playback_effect(initial_mask, betteram::core::PlaybackEffectId::Automix) ? 1u : 0u,
                std::memory_order_release);
            s->night_mode_enabled.store(
                betteram::core::has_playback_effect(initial_mask, betteram::core::PlaybackEffectId::LateNightWhisper) ? 1u : 0u,
                std::memory_order_release);
            // SHM v10 fields
            s->sing_karaoke_enabled.store(initial_sing_karaoke ? 1u : 0u, std::memory_order_release);
            s->sing_vocal_level.store(initial_sing_level, std::memory_order_release);
            s->sing_vocal_isolate.store(initial_sing_isolate ? 1u : 0u, std::memory_order_release);
            s->atmos_leveler_enabled.store(initial_atmos_leveler ? 1u : 0u, std::memory_order_release);
            s->playbar_position.store(initial_ux.playbar_position, std::memory_order_release);
            s->lyrics_centered_focus.store(initial_ux.lyrics_centered_focus ? 1u : 0u, std::memory_order_release);
            s->animated_covers.store(initial_ux.animated_covers ? 1u : 0u, std::memory_order_release);
            s->spinning_artwork.store(initial_ux.spinning_artwork ? 1u : 0u, std::memory_order_release);
            s->hover_time_preview.store(initial_ux.hover_time_preview ? 1u : 0u, std::memory_order_release);
            s->song_info_panel.store(initial_ux.song_info_panel ? 1u : 0u, std::memory_order_release);
            s->discord_rpc_enabled.store(init_scfg.discord_enabled ? 1u : 0u, std::memory_order_release);
            s->lastfm_enabled.store(init_scfg.lastfm_enabled ? 1u : 0u, std::memory_order_release);
            // SHM v11 fields
            const auto init_dcfg = desktop_lyrics.get_config();
            s->visualizer_mode.store(initial_visualizer_mode, std::memory_order_release);
            s->desktop_lyrics_enabled.store(init_dcfg.enabled ? 1u : 0u, std::memory_order_release);
            s->desktop_lyrics_locked.store(init_dcfg.click_through_locked ? 1u : 0u, std::memory_order_release);
            s->hotkeys_enabled.store(initial_hotkeys_enabled ? 1u : 0u, std::memory_order_release);
            s->tray_enabled.store(initial_tray_enabled ? 1u : 0u, std::memory_order_release);
            s->auto_device_eq_enabled.store(initial_auto_device_eq ? 1u : 0u, std::memory_order_release);
            // SHM v12 fields (BetterAM Sing Pro — mic always defaults OFF on cold launch for privacy!)
            s->sing_engine_mode.store(initial_sing_engine_mode, std::memory_order_release);
            s->sing_inst_level.store(initial_sing_inst_level, std::memory_order_release);
            s->sing_pitch_semitones.store(initial_sing_pitch_semitones, std::memory_order_release);
            s->sing_mic_enabled.store(std::uint8_t{0}, std::memory_order_release);
            s->sing_mic_gain.store(initial_sing_mic_gain, std::memory_order_release);
            s->sing_mic_reverb.store(initial_sing_mic_reverb, std::memory_order_release);
            s->sing_mic_echo.store(initial_sing_mic_echo, std::memory_order_release);
            s->sing_model_voc_ft_ready.store(initial_sing_models.voc_ft_ready ? 1u : 0u, std::memory_order_release);
            s->sing_model_inst_hq_ready.store(initial_sing_models.inst_hq_ready ? 1u : 0u, std::memory_order_release);
            s->control_generation.fetch_add(1u, std::memory_order_acq_rel);
        }

        std::atomic<betteram::runtime::LiveXamlEngine*> xaml_ptr{nullptr};
        std::atomic<betteram::runtime::SilentStartFix*> silent_fix_ptr{nullptr};
        std::atomic<std::uint64_t> latest_effects_mask{initial_mask};
        std::mutex ux_flags_mu;
        betteram::runtime::LiveExchangeUi::UxFeatureFlags latest_ux_flags = initial_ux;
        std::atomic<bool> force_theme_recheck{false};

        auto get_ux_flags = [&ux_flags_mu, &latest_ux_flags]() {
            std::scoped_lock lk(ux_flags_mu);
            return latest_ux_flags;
        };

        auto persist_setting_both = [db_path, root](const std::string& key, const std::string& value) {
            betteram::core::StateStore st;
            if (st.open(db_path.string())) {
                static_cast<void>(st.set_setting(key, value));
            }
            write_state_json_setting(root, key, value);
        };

        auto persist_desktop_lyrics_cfg = [&desktop_lyrics, &ui_shm, persist_setting_both](
            const betteram::win::DesktopLyricsConfig& cfg) {
            static_cast<void>(desktop_lyrics.save_config(cfg));
            if (auto* s = ui_shm.get()) {
                s->desktop_lyrics_enabled.store(cfg.enabled ? 1u : 0u, std::memory_order_release);
                s->desktop_lyrics_locked.store(cfg.click_through_locked ? 1u : 0u, std::memory_order_release);
            }
            persist_setting_both("desktop_lyrics.enabled", cfg.enabled ? "1" : "0");
            persist_setting_both("desktop_lyrics.locked", cfg.click_through_locked ? "1" : "0");
            {
                std::ostringstream oss;
                oss << std::fixed << std::setprecision(1) << cfg.font_size_pt;
                persist_setting_both("desktop_lyrics.font_size_pt", oss.str());
            }
            {
                std::ostringstream oss;
                oss << std::fixed << std::setprecision(2) << cfg.opacity;
                persist_setting_both("desktop_lyrics.opacity", oss.str());
            }
            persist_setting_both("desktop_lyrics.show_backdrop", cfg.show_backdrop ? "1" : "0");
            persist_setting_both("desktop_lyrics.monitor_index", std::to_string(cfg.monitor_index));
            persist_setting_both("desktop_lyrics.anchor", std::string(betteram::win::desktop_lyrics_anchor_to_string(cfg.anchor)));
            persist_setting_both("desktop_lyrics.width_mode", std::string(betteram::win::desktop_lyrics_width_mode_to_string(cfg.width_mode)));
            persist_setting_both("desktop_lyrics.width", std::to_string(cfg.width));
        };

        auto apply_device_profile_live = [&ui_shm, &xaml_ptr, persist_setting_both](
            const betteram::win::DeviceAudioProfile& prof,
            bool show_toast,
            const std::string& device_label) {
            bool has_custom_gains = false;
            for (float g : prof.band_gains_db) {
                if (std::abs(g) > 0.05f) {
                    has_custom_gains = true;
                    break;
                }
            }
            const bool is_builtin_preset = [&]() {
                if (prof.eq_preset_id.empty() || prof.eq_preset_id == "off" || prof.eq_preset_id == "custom-10band") {
                    return false;
                }
                for (const auto& p : betteram::core::builtin_autoeq_profiles()) {
                    if (p.id == prof.eq_preset_id) return true;
                }
                return false;
            }();

            const bool use_custom = (prof.eq_preset_id == "custom-10band") || (!is_builtin_preset && has_custom_gains);
            const std::string effective_preset = use_custom
                ? std::string("custom-10band")
                : (is_builtin_preset ? prof.eq_preset_id : std::string("off"));

            if (auto* s = ui_shm.get()) {
                s->dsp_master_enabled.store((effective_preset != "off") ? 1u : 0u, std::memory_order_release);
                s->use_custom_eq.store(use_custom ? 1u : 0u, std::memory_order_release);
                s->custom_gains_db = prof.band_gains_db;
                betteram::runtime::copy_cstr(s->requested_preset_id, sizeof(s->requested_preset_id), effective_preset.c_str());
                s->crossfeed_override.store(prof.crossfeed_enabled ? 2u : 0u, std::memory_order_release);
                s->night_mode_enabled.store(prof.night_volume_enabled ? 1u : 0u, std::memory_order_release);
                s->atmos_leveler_enabled.store(prof.atmos_leveler_enabled ? 1u : 0u, std::memory_order_release);
                s->control_generation.fetch_add(1u, std::memory_order_acq_rel);
                s->effects_ui_sync_gen.fetch_add(1u, std::memory_order_acq_rel);
            }
            persist_setting_both("dsp.profile", effective_preset);
            if (use_custom) {
                persist_setting_both("dsp.custom_eq", serialize_gains_csv(prof.band_gains_db));
            }
            persist_setting_both("audio.atmos_leveler_enabled", prof.atmos_leveler_enabled ? "1" : "0");

            if (show_toast) {
                if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                    const std::string dev = !device_label.empty() ? device_label : prof.friendly_name;
                    const std::string preset_disp = !prof.eq_preset_id.empty() ? prof.eq_preset_id : effective_preset;
                    x->show_toast_async("Auto-EQ Switched", dev + " -> " + preset_disp);
                }
            }
        };

        // Wire live RuntimeServices into LiveExchangeUi so Social, Stats, Radar, Custom Themes, UX & DJ Lab Pro work live.
        betteram::runtime::LiveExchangeUi::RuntimeServices services{};
        services.get_social_config = [&social_mgr]() {
            return social_mgr.get_config();
        };
        services.save_social_config = [&social_mgr, &ui_shm, db_path, root](const betteram::win::SocialConfig& cfg) {
            const bool ok = social_mgr.save_config(cfg);
            if (auto* s = ui_shm.get()) {
                s->discord_rpc_enabled.store(cfg.discord_enabled ? 1u : 0u, std::memory_order_release);
                s->lastfm_enabled.store(cfg.lastfm_enabled ? 1u : 0u, std::memory_order_release);
            }
            betteram::core::StateStore st;
            if (st.open(db_path.string())) {
                static_cast<void>(st.set_setting("social.discord_rpc_enabled", cfg.discord_enabled ? "1" : "0"));
                static_cast<void>(st.set_setting("social.lastfm_enabled", cfg.lastfm_enabled ? "1" : "0"));
            }
            write_state_json_setting(root, "social.discord_rpc_enabled", cfg.discord_enabled ? "1" : "0");
            write_state_json_setting(root, "social.lastfm_enabled", cfg.lastfm_enabled ? "1" : "0");
            return ok;
        };
        services.get_social_status = [&social_mgr]() {
            return social_mgr.get_status_snapshot();
        };
        services.authenticate_lastfm_mobile = [&social_mgr](
            const std::string& username,
            const std::string& password,
            const std::string& api_key,
            const std::string& api_secret) {
            return social_mgr.authenticate_lastfm_mobile(username, password, api_key, api_secret);
        };
        services.query_stats_summary = [&stats_store](betteram::core::StatsRange range) {
            return stats_store.query_summary(range);
        };
        services.get_cached_releases = [&release_radar](int limit) {
            return release_radar.cached_releases(limit);
        };
        services.refresh_releases_radar = [&release_radar](bool force_refresh, int limit) {
            const betteram::core::HttpGetFn http_get = [](std::string_view url) {
                return winhttp_get_utf8(url);
            };
            return release_radar.fetch_releases_for_top_artists(
                http_get, betteram::core::StatsRange::AllTime, 10, 0, force_refresh, limit);
        };
        services.on_ux_flags_changed = [&ux_flags_mu, &latest_ux_flags, &latest_effects_mask, &xaml_ptr, &ui_shm, &force_theme_recheck, persist_setting_both](
            const betteram::runtime::LiveExchangeUi::UxFeatureFlags& ux) {
            bool song_info_changed = false;
            bool accent_changed = false;
            {
                std::scoped_lock lk(ux_flags_mu);
                song_info_changed = (latest_ux_flags.song_info_panel != ux.song_info_panel);
                accent_changed = (latest_ux_flags.dynamic_song_accent != ux.dynamic_song_accent) ||
                                 (latest_ux_flags.custom_accent_hex != ux.custom_accent_hex);
                latest_ux_flags = ux;
            }
            if (song_info_changed) {
                persist_setting_both("ux.song_info_panel", ux.song_info_panel ? "1" : "0");
            }
            persist_setting_both("ux.layout_style", std::to_string(static_cast<int>(ux.layout_style)));
            persist_setting_both("ux.artwork_backdrop", ux.artwork_backdrop ? "1" : "0");
            persist_setting_both("ux.dynamic_song_accent", ux.dynamic_song_accent ? "1" : "0");
            persist_setting_both("ux.custom_accent_hex", ux.custom_accent_hex);
            if (accent_changed) {
                force_theme_recheck.store(true, std::memory_order_release);
            }
            if (auto* s = ui_shm.get()) {
                s->playbar_position.store(ux.playbar_position <= 2u ? ux.playbar_position : 0u, std::memory_order_release);
                s->lyrics_centered_focus.store(ux.lyrics_centered_focus ? 1u : 0u, std::memory_order_release);
                s->animated_covers.store(ux.animated_covers ? 1u : 0u, std::memory_order_release);
                s->spinning_artwork.store(ux.spinning_artwork ? 1u : 0u, std::memory_order_release);
                s->hover_time_preview.store(ux.hover_time_preview ? 1u : 0u, std::memory_order_release);
                s->song_info_panel.store(ux.song_info_panel ? 1u : 0u, std::memory_order_release);
            }
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                x->set_visual_effects_async(
                    to_visual_effect_flags(latest_effects_mask.load(std::memory_order_acquire), ux));
            }
        };
        services.on_custom_themes_reloaded = [&force_theme_recheck]() {
            reload_custom_theme_specs();
            force_theme_recheck.store(true, std::memory_order_release);
        };
        services.open_visualizer = [&xaml_ptr, &ui_shm, &desktop_lyrics, persist_setting_both](std::uint8_t mode) {
            const std::uint8_t clamped = (mode <= 3u) ? mode : 0u;
            if (auto* s = ui_shm.get()) {
                s->visualizer_mode.store(clamped, std::memory_order_release);
            }
            persist_setting_both("visualizer.mode", std::to_string(static_cast<int>(clamped)));
            if (clamped == 3u) {
                desktop_lyrics.set_external_consumer_active(true);
            }
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                if (clamped == 3u) {
                    const auto pair = desktop_lyrics.get_current_lyric_pair();
                    if (!pair.current_line.empty() || !pair.next_line.empty()) {
                        x->push_visualizer_lyrics_async(pair.current_line, pair.next_line);
                    }
                }
                x->set_visualizer_async(true, clamped);
            }
        };
        services.toggle_visualizer = [&xaml_ptr]() {
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                x->toggle_visualizer_async();
            }
        };
        services.is_visualizer_open = [&xaml_ptr]() {
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                return x->is_visualizer_open();
            }
            return false;
        };
        services.show_toast = [&xaml_ptr](const std::string& title, const std::string& subtitle) {
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                x->show_toast_async(title, subtitle);
            }
        };
        services.get_desktop_lyrics_config = [&desktop_lyrics]() {
            return desktop_lyrics.get_config();
        };
        services.set_desktop_lyrics_config = [persist_desktop_lyrics_cfg](const betteram::win::DesktopLyricsConfig& cfg) {
            persist_desktop_lyrics_cfg(cfg);
        };
        services.get_desktop_lyrics_status = [&desktop_lyrics]() {
            return desktop_lyrics.get_status_text();
        };
        services.get_active_audio_device = [&device_watcher, root]() -> std::optional<betteram::win::AudioEndpointInfo> {
            if (auto ep = device_watcher.current_endpoint();
                ep && (!ep->friendly_name.empty() || !ep->endpoint_id.empty())) {
                return ep;
            }
            if (auto ep = betteram::win::query_default_console_audio_endpoint();
                ep && (!ep->friendly_name.empty() || !ep->endpoint_id.empty())) {
                return ep;
            }
            if (auto def_ep = betteram::win::query_default_audio_endpoint();
                def_ep && !def_ep->friendly_name.empty()) {
                betteram::win::AudioEndpointInfo ep{};
                ep.endpoint_id = def_ep->friendly_name;
                ep.friendly_name = def_ep->friendly_name;
                ep.is_bluetooth_or_headphone_hint = betteram::win::infer_bluetooth_or_headphone_hint(ep.friendly_name);
                return ep;
            }
            return read_active_audio_device_json(root);
        };
        services.get_auto_device_eq_enabled = [&auto_device_eq_enabled]() {
            return auto_device_eq_enabled.load(std::memory_order_acquire);
        };
        services.set_auto_device_eq_enabled = [&auto_device_eq_enabled, &ui_shm, persist_setting_both](bool enabled) {
            auto_device_eq_enabled.store(enabled, std::memory_order_release);
            if (auto* s = ui_shm.get()) {
                s->auto_device_eq_enabled.store(enabled ? 1u : 0u, std::memory_order_release);
            }
            persist_setting_both("audio.auto_device_eq_enabled", enabled ? "1" : "0");
        };
        services.list_device_profiles = [&device_profiles]() {
            return device_profiles.list_profiles();
        };
        services.save_device_profile = [&device_profiles](const betteram::win::DeviceAudioProfile& prof) {
            device_profiles.upsert_profile(prof);
            return device_profiles.save();
        };
        services.delete_device_profile = [&device_profiles](const std::string& endpoint_id) {
            const bool removed = device_profiles.remove_profile(endpoint_id);
            if (removed) static_cast<void>(device_profiles.save());
            return removed;
        };
        services.apply_device_profile = [apply_device_profile_live](const betteram::win::DeviceAudioProfile& prof) {
            apply_device_profile_live(prof, true, prof.friendly_name);
        };
        services.get_hotkeys_tray_status = [&hotkeys_tray]() {
            return hotkeys_tray.get_status();
        };
        services.set_hotkeys_enabled = [&hotkeys_tray, &ui_shm, persist_setting_both](bool enabled) {
            hotkeys_tray.set_hotkeys_enabled(enabled);
            if (auto* s = ui_shm.get()) {
                s->hotkeys_enabled.store(enabled ? 1u : 0u, std::memory_order_release);
            }
            persist_setting_both("hotkeys.enabled", enabled ? "1" : "0");
        };
        services.set_tray_enabled = [&hotkeys_tray, &ui_shm, persist_setting_both](bool enabled) {
            hotkeys_tray.set_tray_enabled(enabled);
            if (auto* s = ui_shm.get()) {
                s->tray_enabled.store(enabled ? 1u : 0u, std::memory_order_release);
            }
            persist_setting_both("tray.enabled", enabled ? "1" : "0");
        };
        services.get_live_track_brief = [&xaml_ptr]() {
            betteram::runtime::LiveExchangeUi::LiveTrackBrief brief{};
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                const auto snap = x->get_live_playback_snapshot();
                brief.title = snap.title;
                brief.artist = snap.artist;
                brief.album = snap.album;
                brief.position_sec = snap.position_sec;
                brief.duration_sec = snap.duration_sec;
                brief.bpm = snap.bpm;
                brief.key_label = snap.key_label;
                brief.is_playing = snap.is_playing;
            }
            return brief;
        };
        services.list_analyzed_tracks = [&track_memory]() {
            return track_memory.list_analyzed_tracks();
        };
        services.get_track_memory = [&track_memory](const std::string& key) {
            return track_memory.get_record(key);
        };
        services.add_track_cue = [&track_memory](
            const std::string& key,
            const std::string& title,
            const std::string& artist,
            const std::string& label,
            double time_sec) {
            const bool ok = track_memory.add_cue(key, title, artist, label, time_sec);
            if (ok) static_cast<void>(track_memory.save());
            return ok;
        };
        services.remove_track_cue = [&track_memory](const std::string& key, std::size_t idx) {
            const bool ok = track_memory.remove_cue(key, idx);
            if (ok) static_cast<void>(track_memory.save());
            return ok;
        };
        services.set_track_ab_loop = [&track_memory](
            const std::string& key,
            const std::string& title,
            const std::string& artist,
            const betteram::core::SavedAbLoop& loop) {
            const bool ok = track_memory.set_ab_loop(key, title, artist, loop);
            if (ok) static_cast<void>(track_memory.save());
            return ok;
        };
        services.seek_to_seconds = [&xaml_ptr](double sec) {
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                x->seek_to_seconds_async(sec);
            }
        };
        services.set_live_ab_loop = [&xaml_ptr](bool active, double a_sec, double b_sec) {
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                x->set_ab_loop_async(active, a_sec, b_sec);
            }
        };
        services.set_ui_language = [persist_setting_both](const std::string& lang_code) {
            if (betteram::core::LocalizationManager::instance().set_language(lang_code)) {
                persist_setting_both("ui.language", betteram::core::LocalizationManager::instance().current_language());
            }
        };
        services.get_compat_info = [compat_info]() {
            return compat_info;
        };
        services.get_sing_model_status = [&sing_model_mgr, &ui_shm]() {
            const auto st = sing_model_mgr.inspect_status();
            if (auto* s = ui_shm.get()) {
                s->sing_model_voc_ft_ready.store(st.voc_ft_ready ? 1u : 0u, std::memory_order_release);
                s->sing_model_inst_hq_ready.store(st.inst_hq_ready ? 1u : 0u, std::memory_order_release);
            }
            return st;
        };
        services.download_sing_models = [&sing_model_mgr](bool include_inst_hq) {
            return sing_model_mgr.start_download_async(include_inst_hq);
        };
        services.cancel_sing_download = [&sing_model_mgr]() {
            sing_model_mgr.cancel_download();
        };
        services.open_sing_popover = [&xaml_ptr]() {
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                x->set_sing_popover_open_async(true);
            }
        };

        // Smart Skip & Exclusions
        services.get_smart_skip_config = [&smart_skip_store]() {
            return smart_skip_store.snapshot();
        };
        services.set_smart_skip_rules = [&smart_skip_store](const betteram::core::SmartSkipRules& r) {
            smart_skip_store.set_rules(r);
        };
        services.block_track = [&smart_skip_store](const std::string& t, const std::string& a, const std::string& al) {
            return smart_skip_store.add_track(t, a, al);
        };
        services.block_artist = [&smart_skip_store](const std::string& a) {
            return smart_skip_store.add_artist(a);
        };
        services.block_album = [&smart_skip_store](const std::string& al, const std::string& a) {
            return smart_skip_store.add_album(al, a);
        };
        services.remove_exclusion = [&smart_skip_store](const std::string& id) {
            return smart_skip_store.remove_by_id(id);
        };
        services.clear_exclusions = [&smart_skip_store]() {
            smart_skip_store.clear_entries();
        };
        services.export_exclusions_json = [&smart_skip_store]() {
            return smart_skip_store.export_json();
        };
        services.skip_next_track = [&xaml_ptr]() {
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                x->trigger_transport_action_async(betteram::runtime::kTransportActionNext);
            }
        };

        // Bookmarks & Moment Pins
        services.list_bookmarks = [&bookmarks_store]() {
            return bookmarks_store.list();
        };
        services.add_bookmark = [&bookmarks_store](
            const std::string& t, const std::string& a, const std::string& al, double ts, const std::string& note) {
            return bookmarks_store.add_bookmark(t, a, al, ts, note);
        };
        services.remove_bookmark = [&bookmarks_store](const std::string& id) {
            return bookmarks_store.remove_by_id(id);
        };
        services.export_bookmarks_json = [&bookmarks_store]() {
            return bookmarks_store.export_json();
        };

        // Local Declarative Extensions (with permission manifests & live hot-reload)
        services.list_extensions = [&extensions_mu, &loaded_extensions]() {
            std::scoped_lock lk(extensions_mu);
            return loaded_extensions;
        };
        services.set_extension_enabled = [&extensions_mu, &loaded_extensions](const std::string& id, bool enabled) {
            std::filesystem::path target_file;
            {
                std::scoped_lock lk(extensions_mu);
                for (auto& ext : loaded_extensions) {
                    if (ext.id == id) {
                        ext.enabled = enabled;
                        target_file = ext.source_path;
                        break;
                    }
                }
            }
            if (target_file.empty()) return false;
            return betteram::core::save_extension_enabled(target_file, enabled);
        };
        services.create_starter_extensions = [extensions_dir, &extensions_mu, &loaded_extensions, &last_ext_dir_fp]() {
            const int n = betteram::core::write_starter_extensions(extensions_dir);
            auto next = betteram::core::load_extensions_from_dir(extensions_dir);
            {
                std::scoped_lock lk(extensions_mu);
                loaded_extensions = std::move(next);
            }
            last_ext_dir_fp = betteram::core::compute_directory_fingerprint(extensions_dir);
            return n;
        };
        services.reload_extensions = [extensions_dir, &extensions_mu, &loaded_extensions, &last_ext_dir_fp]() {
            auto next = betteram::core::load_extensions_from_dir(extensions_dir);
            {
                std::scoped_lock lk(extensions_mu);
                loaded_extensions = std::move(next);
            }
            last_ext_dir_fp = betteram::core::compute_directory_fingerprint(extensions_dir);
        };
        services.get_update_repo = []() {
            return std::string(betteram::win::kDefaultUpdateRepo);
        };
        services.set_update_repo = [](const std::string&) {};
        services.check_for_updates = [](const std::string&) {
            return betteram::win::check_github_latest_release(
                std::string(betteram::win::kDefaultUpdateRepo));
        };
        services.install_update = [root](const betteram::win::UpdateCheckResult& rel) {
            return betteram::win::download_and_install_update(rel, root);
        };
        betteram::runtime::LiveExchangeUi::set_runtime_services(std::move(services));

        std::mutex wake_mu;
        std::condition_variable wake_cv;
        auto wake_watcher = [&wake_mu, &wake_cv]() {
            {
                std::scoped_lock lk(wake_mu);
            }
            wake_cv.notify_all();
        };

        betteram::runtime::LiveXamlEngine::ExchangeActions actions{};
        actions.on_apply_theme = [db_path, root, &force_theme_recheck, wake_watcher](const std::string& theme_id, betteram::core::ColorScheme scheme) {
            const std::string scheme_str = (scheme == betteram::core::ColorScheme::Light) ? "light" : "dark";
            betteram::core::StateStore s;
            if (s.open(db_path.string())) {
                static_cast<void>(s.set_setting("theme.active", theme_id));
                static_cast<void>(s.set_setting("theme.scheme", scheme_str));
            }
            write_state_json_setting(root, "theme.active", theme_id);
            write_state_json_setting(root, "theme.scheme", scheme_str);
            force_theme_recheck.store(true, std::memory_order_release);
            wake_watcher();
        };
        actions.on_clear_theme = [db_path, root, &force_theme_recheck, wake_watcher]() {
            betteram::core::StateStore s;
            if (s.open(db_path.string())) {
                static_cast<void>(s.set_setting("theme.active", "none"));
            }
            write_state_json_setting(root, "theme.active", "none");
            force_theme_recheck.store(true, std::memory_order_release);
            wake_watcher();
        };
        actions.on_apply_dsp = [db_path, root](const std::string& dsp_id) {
            betteram::core::StateStore s;
            if (s.open(db_path.string())) {
                static_cast<void>(s.set_setting("dsp.profile", dsp_id));
            }
            write_state_json_setting(root, "dsp.profile", dsp_id);
        };
        actions.on_save_setting = [db_path, root](const std::string& key, const std::string& value) {
            betteram::core::StateStore s;
            if (s.open(db_path.string())) {
                static_cast<void>(s.set_setting(key, value));
            }
            write_state_json_setting(root, key, value);
        };
        actions.on_read_setting = [db_path, root](const std::string& key) -> std::optional<std::string> {
            betteram::core::StateStore s;
            if (s.open(db_path.string())) {
                if (auto v = s.get_setting(key); v.has_value()) {
                    return v;
                }
            }
            const auto fb = read_state_json_settings(root);
            if (const auto it = fb.find(key); it != fb.end()) {
                return it->second;
            }
            return std::nullopt;
        };
        actions.on_effects_mask_changed = [&xaml_ptr, &silent_fix_ptr, &latest_effects_mask, get_ux_flags](std::uint64_t mask) {
            latest_effects_mask.store(mask, std::memory_order_release);
            if (auto* x = xaml_ptr.load(std::memory_order_acquire)) {
                x->set_visual_effects_async(to_visual_effect_flags(mask, get_ux_flags()));
            }
            if (auto* sf = silent_fix_ptr.load(std::memory_order_acquire)) {
                sf->set_effects_mask(mask);
            }
        };

        betteram::runtime::LiveXamlEngine xaml(root / "logs", std::move(actions));
        xaml_ptr.store(&xaml, std::memory_order_release);
        xaml.log_line("betteram-runtime loaded in AppleMusic.exe (PID " + std::to_string(GetCurrentProcessId()) + ")");

        // Retry MainWindow attach cleanly for up to 15 seconds during cold start.
        for (int attempt = 0; attempt < 30 && !g_shutdown_requested.load(std::memory_order_acquire); ++attempt) {
            if (xaml.try_attach_main_window()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }

        if (!xaml.is_attached()) {
            betteram::runtime::LiveExchangeUi::clear_runtime_services();
            xaml_ptr.store(nullptr, std::memory_order_release);
            sing_model_mgr.stop();
            desktop_lyrics.stop();
            static_cast<void>(track_memory.save());
            static_cast<void>(stats_store.flush_active_session());
            stats_store.close();
            social_mgr.stop();
            xaml.log_line("Failed to attach to MainWindow; exiting worker cleanly.");
            return;
        }

        // Persist Playbar Sing Pro Popover adjustments cleanly to StateStore + state.json
        // (mic_enabled intentionally not persisted across cold launches for microphone privacy).
        xaml.set_sing_change_callback([&ui_shm, &ux_flags_mu, &latest_ux_flags, persist_setting_both]() {
            auto* s = ui_shm.get();
            if (!s) return;
            const bool k_on = (s->sing_karaoke_enabled.load(std::memory_order_acquire) != 0u);
            const bool iso_on = (s->sing_vocal_isolate.load(std::memory_order_acquire) != 0u);
            const std::uint8_t mode_u8 = std::min<std::uint8_t>(s->sing_engine_mode.load(std::memory_order_acquire), 2u);
            const float voc = std::clamp(s->sing_vocal_level.load(std::memory_order_acquire), 0.0f, 1.5f);
            const float inst = std::clamp(s->sing_inst_level.load(std::memory_order_acquire), 0.0f, 1.5f);
            const int pitch = std::clamp<int>(static_cast<int>(s->sing_pitch_semitones.load(std::memory_order_acquire)), -6, 6);
            const float mg = std::clamp(s->sing_mic_gain.load(std::memory_order_acquire), 0.0f, 2.0f);
            const float mr = std::clamp(s->sing_mic_reverb.load(std::memory_order_acquire), 0.0f, 1.0f);
            const float me = std::clamp(s->sing_mic_echo.load(std::memory_order_acquire), 0.0f, 0.6f);
            const bool centered = (s->lyrics_centered_focus.load(std::memory_order_acquire) != 0u);

            auto fmt_f2 = [](float v) {
                std::ostringstream oss;
                oss << std::fixed << std::setprecision(2) << v;
                return oss.str();
            };

            persist_setting_both("audio.sing_karaoke_enabled", k_on ? "1" : "0");
            persist_setting_both("audio.sing_vocal_isolate", iso_on ? "1" : "0");
            const std::string voc_s = fmt_f2(voc);
            persist_setting_both("audio.sing_vocal_level", voc_s);
            persist_setting_both("sing.vocal_level", voc_s);
            persist_setting_both("sing.engine_mode", std::to_string(static_cast<int>(mode_u8)));
            persist_setting_both("sing.inst_level", fmt_f2(inst));
            persist_setting_both("sing.pitch_semitones", std::to_string(pitch));
            persist_setting_both("sing.mic_gain", fmt_f2(mg));
            persist_setting_both("sing.mic_reverb", fmt_f2(mr));
            persist_setting_both("sing.mic_echo", fmt_f2(me));

            bool ux_changed = false;
            {
                std::scoped_lock lk(ux_flags_mu);
                if (latest_ux_flags.lyrics_centered_focus != centered) {
                    latest_ux_flags.lyrics_centered_focus = centered;
                    ux_changed = true;
                }
            }
            if (ux_changed) {
                persist_setting_both("ux.lyrics_centered_focus", centered ? "1" : "0");
            }
            s->effects_ui_sync_gen.fetch_add(1u, std::memory_order_acq_rel);
        });

        // Start LiveAudioDeviceWatcher for automatic Per-Device Auto-EQ switching.
        static_cast<void>(device_watcher.start(
            [&device_profiles, &auto_device_eq_enabled, apply_device_profile_live](const betteram::win::AudioEndpointInfo& ep) {
                if (!auto_device_eq_enabled.load(std::memory_order_acquire)) return;
                if (const auto prof = device_profiles.find_profile(ep.endpoint_id, ep.friendly_name)) {
                    apply_device_profile_live(*prof, true, ep.friendly_name);
                }
            },
            false));

        // Start Global Hotkeys & System Tray controller handling all 12 StudioActions.
        static_cast<void>(hotkeys_tray.start(
            [&xaml, &ui_shm, &desktop_lyrics, &latest_effects_mask, &ux_flags_mu, &latest_ux_flags,
             persist_setting_both, persist_desktop_lyrics_cfg](betteram::win::StudioAction action) {
                using A = betteram::win::StudioAction;
                switch (action) {
                    case A::PlayPause:
                        xaml.trigger_transport_action_async(betteram::runtime::kTransportActionPlayPause);
                        break;
                    case A::NextTrack:
                        xaml.trigger_transport_action_async(betteram::runtime::kTransportActionNext);
                        break;
                    case A::PrevTrack:
                        xaml.trigger_transport_action_async(betteram::runtime::kTransportActionPrevious);
                        break;
                    case A::MixNow:
                        if (auto* s = ui_shm.get()) {
                            s->automix_enabled.store(1u, std::memory_order_release);
                            s->automix_manual_mix_gen.fetch_add(1u, std::memory_order_acq_rel);
                        }
                        xaml.show_toast_async("Mix Now", "Blending into next song...");
                        break;
                    case A::ToggleAutoMix: {
                        const std::uint64_t bit = betteram::core::playback_effect_bit(betteram::core::PlaybackEffectId::Automix);
                        const std::uint64_t prev = latest_effects_mask.load(std::memory_order_acquire);
                        const bool next_on = (prev & bit) == 0ULL;
                        const std::uint64_t next_mask = next_on ? (prev | bit) : (prev & ~bit);
                        latest_effects_mask.store(next_mask, std::memory_order_release);
                        persist_setting_both("module.automix", next_on ? "enabled" : "disabled");
                        if (auto* s = ui_shm.get()) {
                            s->effects_enabled_mask.store(next_mask, std::memory_order_release);
                            s->automix_enabled.store(next_on ? 1u : 0u, std::memory_order_release);
                            s->control_generation.fetch_add(1u, std::memory_order_acq_rel);
                            s->effects_ui_sync_gen.fetch_add(1u, std::memory_order_acq_rel);
                        }
                        xaml.show_toast_async("BetterAM AutoMix", next_on ? "Enabled" : "Disabled");
                        break;
                    }
                    case A::ToggleSing: {
                        bool next_on = true;
                        if (auto* s = ui_shm.get()) {
                            next_on = (s->sing_karaoke_enabled.load(std::memory_order_acquire) == 0u);
                            s->sing_karaoke_enabled.store(next_on ? 1u : 0u, std::memory_order_release);
                            if (next_on) s->sing_vocal_isolate.store(0u, std::memory_order_release);
                            s->control_generation.fetch_add(1u, std::memory_order_acq_rel);
                            s->effects_ui_sync_gen.fetch_add(1u, std::memory_order_acq_rel);
                        }
                        persist_setting_both("audio.sing_karaoke_enabled", next_on ? "1" : "0");
                        if (next_on) persist_setting_both("audio.sing_vocal_isolate", "0");
                        xaml.show_toast_async("BetterAM Sing", next_on ? "Karaoke Vocals Cut ON" : "Karaoke OFF");
                        break;
                    }
                    case A::ToggleDesktopLyrics: {
                        auto dcfg = desktop_lyrics.get_config();
                        dcfg.enabled = !dcfg.enabled;
                        persist_desktop_lyrics_cfg(dcfg);
                        xaml.show_toast_async("Desktop Lyrics", dcfg.enabled ? "Overlay Shown" : "Overlay Hidden");
                        break;
                    }
                    case A::ToggleVisualizer:
                        xaml.toggle_visualizer_async();
                        break;
                    case A::CyclePlaybar: {
                        betteram::runtime::LiveExchangeUi::UxFeatureFlags next_ux{};
                        {
                            std::scoped_lock lk(ux_flags_mu);
                            latest_ux_flags.playbar_position = static_cast<std::uint8_t>((latest_ux_flags.playbar_position + 1u) % 3u);
                            next_ux = latest_ux_flags;
                        }
                        persist_setting_both("ux.playbar_position", std::to_string(static_cast<int>(next_ux.playbar_position)));
                        if (auto* s = ui_shm.get()) {
                            s->playbar_position.store(next_ux.playbar_position, std::memory_order_release);
                            s->effects_ui_sync_gen.fetch_add(1u, std::memory_order_acq_rel);
                        }
                        xaml.set_visual_effects_async(
                            to_visual_effect_flags(latest_effects_mask.load(std::memory_order_acquire), next_ux));
                        const char* lbl = (next_ux.playbar_position == 1u) ? "Bottom Dock"
                                        : (next_ux.playbar_position == 2u) ? "Floating Pill"
                                                                           : "Top (Classic)";
                        xaml.show_toast_async("Playback Bar", lbl);
                        break;
                    }
                    case A::VolumeUp:
                        keybd_event(VK_VOLUME_UP, 0, 0, 0);
                        keybd_event(VK_VOLUME_UP, 0, KEYEVENTF_KEYUP, 0);
                        break;
                    case A::VolumeDown:
                        keybd_event(VK_VOLUME_DOWN, 0, 0, 0);
                        keybd_event(VK_VOLUME_DOWN, 0, KEYEVENTF_KEYUP, 0);
                        break;
                    case A::OpenExchange:
                        xaml.set_exchange_open_async(true);
                        break;
                }
            },
            initial_hotkeys_enabled,
            initial_tray_enabled));

        // Feed DesktopLyricsOverlay the lock-free sub-millisecond CoreMedia hardware clock (AVCFPlayerItemGetCurrentTime + QPC)
        // published at 66 Hz via SHM v13 — eliminates 1-second #LCDScrubber quantization & UI IPC lag completely!
        desktop_lyrics.set_hardware_clock_provider([&ui_shm](double& pos_sec, double& dur_sec, float& rate) {
            return betteram::runtime::read_live_avcf_clock(ui_shm.get(), pos_sec, dur_sec, rate);
        });

        // Query Apple Music's own in-process WinRT player (AMP.Services.Player::GetNowPlayingLyricsAsync -> TTML/Static)
        // BEFORE LRCLIB so official Apple Music synced/static lyrics (including Arabic songs like "Wafi" and
        // "Btmanna Ansak") render with 0 ms master sync even when Apple Music's Lyrics panel is closed!
        desktop_lyrics.set_native_lyrics_provider([log_dir = root / "logs"](
            std::string_view title,
            std::string_view artist,
            std::string_view album,
            const std::atomic<bool>& cancel_flag) {
            return betteram::runtime::fetch_apple_music_native_lyrics(
                title, artist, album, cancel_flag, [log_dir](const std::string& msg) {
                    std::error_code ec;
                    std::filesystem::create_directories(log_dir, ec);
                    std::ofstream ofs(log_dir / "runtime.log", std::ios::app);
                    const auto sec = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
                    ofs << "[" << sec << "] " << msg << "\n";
                });
        });

        // Wire direct 60 Hz live lyric evaluation & per-track sync nudge directly into Lyrics Cinema
        // so Lyrics Cinema reads the CoreMedia hardware clock on every 16 ms render frame with 0 ms hop lag!
        xaml.set_live_lyric_query_callback([&desktop_lyrics]() {
            const auto pair = desktop_lyrics.get_current_lyric_pair();
            betteram::runtime::LiveXamlEngine::LiveLyricFrame f{};
            f.current_line = pair.current_line;
            f.next_line = pair.next_line;
            f.line_progress = pair.line_progress;
            f.has_lyrics = pair.has_lyrics;
            f.sync_offset_sec = desktop_lyrics.get_effective_sync_offset_sec();
            return f;
        });
        xaml.set_lyric_sync_adjust_callback([&desktop_lyrics](double delta_sec, bool reset) {
            return desktop_lyrics.adjust_track_sync_offset(delta_sec, reset);
        });

        // Wire direct 60 Hz line-change callback from DesktopLyricsOverlay straight into Lyrics Cinema
        // as an immediate fallback push whenever lines flip.
        desktop_lyrics.set_line_change_callback([&xaml](std::string cur, std::string next) {
            xaml.push_visualizer_lyrics_async(std::move(cur), std::move(next));
        });

        // Register live playback observer forwarding every live tick to SocialPresenceManager,
        // ListeningStatsStore, DesktopLyricsOverlay, GlobalHotkeysAndTray, TrackMemoryStore & Visualizer Lyrics!
        std::mutex observer_mu;
        std::chrono::steady_clock::time_point last_obs_tp{};
        bool has_last_obs_tp = false;
        std::string last_observed_track_key;
        std::string last_saved_analyzed_sig;

        xaml.set_playback_observer([&social_mgr, &stats_store, &ui_shm, &desktop_lyrics, &hotkeys_tray,
                                    &track_memory, &smart_skip_store, &extensions_mu, &loaded_extensions,
                                    &dynamic_song_mu, &dynamic_song_sig, &force_theme_recheck,
                                    &ux_flags_mu, &latest_ux_flags, &latest_effects_mask, &xaml,
                                    persist_setting_both, root,
                                    &observer_mu, &last_obs_tp, &has_last_obs_tp,
                                    &last_observed_track_key, &last_saved_analyzed_sig](
            const betteram::runtime::LivePlaybackSnapshot& snap) {
            double elapsed_sec = 0.0;
            const auto now_tp = std::chrono::steady_clock::now();
            bool track_changed = false;
            const std::string track_key = (!snap.title.empty())
                ? betteram::core::TrackMemoryStore::make_track_key(snap.title, snap.artist)
                : std::string{};
            {
                std::scoped_lock lk(observer_mu);
                if (has_last_obs_tp) {
                    elapsed_sec = std::chrono::duration<double>(now_tp - last_obs_tp).count();
                    elapsed_sec = std::clamp(elapsed_sec, 0.0, 5.0);
                }
                last_obs_tp = now_tp;
                has_last_obs_tp = true;
                if (!track_key.empty() && track_key != last_observed_track_key) {
                    last_observed_track_key = track_key;
                    track_changed = true;
                }
            }
            const auto now_unix = static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());

            if (auto* s = ui_shm.get()) {
                s->current_track_is_playing.store(snap.is_playing ? 1u : 0u, std::memory_order_relaxed);
                s->current_track_duration_sec.store(static_cast<float>(snap.duration_sec), std::memory_order_relaxed);
                s->current_track_position_sec.store(static_cast<float>(snap.position_sec), std::memory_order_relaxed);
            }

            betteram::win::TrackPlaybackState track{};
            track.title = snap.title;
            track.artist = snap.artist;
            track.album = snap.album;
            track.duration_sec = snap.duration_sec;
            track.position_sec = snap.position_sec;
            track.is_playing = snap.is_playing;
            track.is_lossless = snap.is_lossless || snap.is_hi_res_lossless;
            track.is_atmos = snap.is_atmos;
            social_mgr.update_playback(track);

            betteram::core::PlayTick tick{};
            tick.title = snap.title;
            tick.artist = snap.artist;
            tick.album = snap.album;
            tick.duration_sec = snap.duration_sec;
            tick.position_sec = snap.position_sec;
            tick.is_playing = snap.is_playing;
            tick.is_lossless = snap.is_lossless || snap.is_hi_res_lossless;
            tick.is_atmos = snap.is_atmos;
            tick.sample_rate_hz = static_cast<std::int32_t>(snap.sample_rate_hz);
            tick.bpm = static_cast<double>(snap.bpm);
            tick.now_unix = now_unix;
            tick.elapsed_sec = elapsed_sec;
            static_cast<void>(stats_store.on_playback_tick(tick));

            // Feed live tray tooltip & Floating Desktop Lyrics Overlay (+ background 30 Hz LRCLIB engine for Lyrics Cinema).
            const bool viz_open = xaml.is_visualizer_open();
            desktop_lyrics.set_external_consumer_active(viz_open);
            hotkeys_tray.update_now_playing(snap.title, snap.artist, snap.is_playing);
            double live_rate = 1.0;
            if (const auto* s = ui_shm.get()) {
                const float r = s->applied_playback_rate.load(std::memory_order_relaxed);
                if (std::isfinite(r) && r >= 0.5f && r <= 2.0f) {
                    live_rate = static_cast<double>(r);
                }
            }
            desktop_lyrics.update_playback(
                snap.title, snap.artist, snap.album, snap.position_sec, snap.duration_sec, snap.is_playing, live_rate);
            desktop_lyrics.push_live_lyric_lines(snap.current_lyric_line, snap.next_lyric_line);

            // Auto-load saved per-track A-B loop when switching tracks.
            if (track_changed && !snap.title.empty()) {
                // 1. Update song signature for Full-Window Artwork Backdrop & Dynamic Song Accent
                {
                    std::scoped_lock lk(dynamic_song_mu);
                    dynamic_song_sig = snap.album.empty() ? (snap.title + "|" + snap.artist)
                                                          : (snap.album + "|" + snap.artist);
                }
                betteram::runtime::LiveExchangeUi::UxFeatureFlags ux_snap{};
                {
                    std::scoped_lock lk(ux_flags_mu);
                    ux_snap = latest_ux_flags;
                }
                if (ux_snap.dynamic_song_accent) {
                    force_theme_recheck.store(true, std::memory_order_release);
                }
                if (ux_snap.artwork_backdrop || ux_snap.layout_style == 1u) {
                    xaml.set_visual_effects_async(
                        to_visual_effect_flags(latest_effects_mask.load(std::memory_order_acquire), ux_snap));
                }

                // 2. Live Smart Skip & Auto-Exclusion evaluation (with consecutive-skip loop protection)
                if (snap.is_playing) {
                    const auto decision = smart_skip_store.evaluate_and_record_skip(
                        snap.title, snap.artist, snap.album, snap.duration_sec, GetTickCount64());
                    if (decision.should_skip) {
                        xaml.trigger_transport_action_async(betteram::runtime::kTransportActionNext);
                        xaml.show_toast_async("Skipped: " + snap.title, decision.reason, 2200);
                    } else if (decision.paused_for_loop_guard) {
                        xaml.show_toast_async("Smart Skip Paused", decision.reason, 3000);
                    }
                }

                // 3. Evaluate enabled Local Declarative Extensions (enforcing declared permissions)
                std::vector<betteram::core::LocalExtension> exts_copy;
                {
                    std::scoped_lock lk(extensions_mu);
                    exts_copy = loaded_extensions;
                }
                if (!exts_copy.empty()) {
                    SYSTEMTIME st{};
                    GetLocalTime(&st);
                    betteram::core::ExtensionEvalContext ectx{};
                    ectx.title = snap.title;
                    ectx.artist = snap.artist;
                    ectx.album = snap.album;
                    ectx.is_atmos = snap.is_atmos;
                    ectx.local_hour = static_cast<int>(st.wHour);
                    for (const auto& act : betteram::core::evaluate_extensions(exts_copy, ectx)) {
                        if (!act.set_theme_id.empty()) {
                            persist_setting_both("theme.active", act.set_theme_id);
                            if (!act.set_theme_scheme.empty()) {
                                persist_setting_both("theme.scheme", act.set_theme_scheme);
                            }
                            force_theme_recheck.store(true, std::memory_order_release);
                        }
                        if (!act.set_dsp_id.empty()) {
                            persist_setting_both("dsp.profile", act.set_dsp_id);
                        }
                        if (act.skip_track && snap.is_playing) {
                            xaml.trigger_transport_action_async(betteram::runtime::kTransportActionNext);
                        }
                        if (!act.toast_message.empty()) {
                            xaml.show_toast_async("Extension", act.toast_message, 2400);
                        }
                    }
                }
            }
            if (track_changed && !track_key.empty()) {
                if (const auto rec = track_memory.get_record(track_key);
                    rec && rec->ab_loop.enabled && rec->ab_loop.b_sec > rec->ab_loop.a_sec + 0.5) {
                    xaml.set_ab_loop_async(true, rec->ab_loop.a_sec, rec->ab_loop.b_sec);
                    xaml.show_toast_async("Saved A-B Loop Loaded", snap.title);
                } else {
                    xaml.set_ab_loop_async(false, 0.0, 0.0);
                }
            }

            // Auto-record analyzed BPM / Camelot key / loudness into analyzed_library.json for Smart DJ Set Builder.
            if (!track_key.empty() && snap.bpm >= 45.0f && snap.bpm <= 220.0f) {
                const auto parsed_key = betteram::core::parse_camelot_key(snap.key_label);
                const std::string cam_str = parsed_key.valid() ? parsed_key.to_string() : std::string{};
                const int bpm_bucket = static_cast<int>(std::lround(snap.bpm));
                const std::string sig = track_key + "|" + std::to_string(bpm_bucket) + "|" + cam_str;
                bool should_save_analyzed = false;
                {
                    std::scoped_lock lk(observer_mu);
                    if (sig != last_saved_analyzed_sig) {
                        last_saved_analyzed_sig = sig;
                        should_save_analyzed = true;
                    }
                }
                if (should_save_analyzed) {
                    betteram::core::AnalyzedTrackEntry entry{};
                    entry.track_id = track_key;
                    entry.title = snap.title;
                    entry.artist = snap.artist;
                    entry.album = snap.album;
                    entry.bpm = static_cast<double>(bpm_bucket);
                    entry.camelot_key = cam_str;
                    if (const auto* s = ui_shm.get()) {
                        const float lufs = s->momentary_lufs;
                        if (std::isfinite(lufs) && lufs > -55.0f && lufs < -1.0f) {
                            entry.loudness_lufs = static_cast<double>(lufs);
                        }
                        const float rms = s->rolling_energy_rms.load(std::memory_order_relaxed);
                        if (std::isfinite(rms) && rms > 0.0f) {
                            entry.energy = std::clamp(static_cast<double>(rms) * 3.2, 0.1, 1.0);
                        }
                    }
                    entry.duration_sec = snap.duration_sec;
                    if (track_memory.upsert_analyzed_track(entry)) {
                        static_cast<void>(track_memory.save());
                    }
                }
            }
        });

        xaml.set_visual_effects_async(to_visual_effect_flags(initial_mask, get_ux_flags()));
        xaml.mount_exchange_async();

        betteram::runtime::SilentStartFix silent_fix(root, [&xaml](const std::string& msg) { xaml.log_line(msg); });
        silent_fix_ptr.store(&silent_fix, std::memory_order_release);
        silent_fix.set_effects_mask(initial_mask);
        silent_fix.set_enabled(betteram::core::has_playback_effect(initial_mask, betteram::core::PlaybackEffectId::SilentStartFix));
        silent_fix.set_automix_enabled(betteram::core::has_playback_effect(initial_mask, betteram::core::PlaybackEffectId::Automix));
        silent_fix.set_skip_intros_enabled(betteram::core::has_playback_effect(initial_mask, betteram::core::PlaybackEffectId::SmartIntroSkip));
        silent_fix.set_sleep_timer_enabled(betteram::core::has_playback_effect(initial_mask, betteram::core::PlaybackEffectId::SleepFade));
        silent_fix.start();

        // Seed last_exchange_cmd with whatever was in DB before launch so cold start lands cleanly on Home.
        std::string last_applied_key;
        std::string last_exchange_cmd = store.get_setting("ui.exchange.open").value_or("");
        bool tree_ready_applied = false;
        std::uint32_t last_rescued_reported = 0;
        std::uint64_t revision = 0;
        std::uint64_t last_pushed_visual_mask = initial_mask;
        std::uint64_t last_ui_sync_gen = ui_shm.get()
                                             ? ui_shm.get()->effects_ui_sync_gen.load(std::memory_order_acquire)
                                             : 0ULL;
        int elapsed_ms = 0;
        int mount_accum_ms = 0;
        int rehearsal_accum_ms = 0;
        int db_poll_div = 0;
        bool marked_healthy = false;

        while (!g_shutdown_requested.load(std::memory_order_acquire)) {
            const std::uint64_t cur_mask = latest_effects_mask.load(std::memory_order_acquire);
            const auto cur_visual_flags = to_visual_effect_flags(cur_mask, get_ux_flags());
            const bool fast_hud_mode = tree_ready_applied &&
                                       (cur_visual_flags.live_beat_bar ||
                                        cur_visual_flags.accent_play_glow ||
                                        cur_visual_flags.album_glow ||
                                        cur_visual_flags.kinetic_lyrics);
            const bool do_db_poll = (!fast_hud_mode) || ((db_poll_div % 4) == 0) ||
                                    force_theme_recheck.load(std::memory_order_acquire);
            ++db_poll_div;

            // During cold start, Apple Music's MainPage XAML tree inflates ~1-3s after MainWindow is created.
            // Keep retrying mount until ContentSplitView + PaneCustomContentBorder exist, then apply active theme + FX!
            if (!xaml.is_exchange_mounted()) {
                if (mount_accum_ms >= 500) {
                    mount_accum_ms = 0;
                    xaml.mount_exchange_async();
                }
            } else if (!tree_ready_applied) {
                tree_ready_applied = true;
                xaml.dump_xaml_tree_async();
                last_applied_key.clear(); // Force full theme apply now that the visual tree is 100% inflated!
                const std::uint64_t ready_mask = load_effects_mask(store);
                latest_effects_mask.store(ready_mask, std::memory_order_release);
                last_pushed_visual_mask = ready_mask;
                xaml.set_visual_effects_async(to_visual_effect_flags(ready_mask, get_ux_flags()));
                silent_fix.set_effects_mask(ready_mask);
            }

            if (do_db_poll) {
                if (tree_ready_applied) {
                    if (force_theme_recheck.exchange(false, std::memory_order_acq_rel)) {
                        last_applied_key.clear();
                    }
                    const std::string active_theme = store.get_setting("theme.active").value_or("none");
                    const std::string active_scheme = store.get_setting("theme.scheme").value_or("dark");
                    const auto ux_now = get_ux_flags();
                    std::string song_sig_now;
                    if (ux_now.dynamic_song_accent) {
                        std::scoped_lock lk(dynamic_song_mu);
                        song_sig_now = dynamic_song_sig;
                    }
                    const std::string accent_key = ux_now.dynamic_song_accent
                        ? ("dyn:" + song_sig_now)
                        : ("hex:" + ux_now.custom_accent_hex);
                    const std::string state_key = active_theme + ":" + active_scheme + ":" + accent_key;

                    if (state_key != last_applied_key) {
                        last_applied_key = state_key;
                        ++revision;
                        if (active_theme.empty() || active_theme == "none") {
                            xaml.apply_snapshot_async(nullptr);
                            desktop_lyrics.set_accent_rgba(0xFA4659FFu);
                        } else if (const auto spec = find_theme_spec(active_theme)) {
                            const auto scheme = (active_scheme == "light")
                                                    ? betteram::core::ColorScheme::Light
                                                    : betteram::core::ColorScheme::Dark;
                            const auto compiled = betteram::core::compile_theme(*spec, scheme, std::nullopt, revision);
                            if (compiled.ok()) {
                                auto final_snap = compiled.snapshot;
                                if (ux_now.dynamic_song_accent && !song_sig_now.empty()) {
                                    final_snap = apply_accent_override_snapshot(
                                        final_snap,
                                        derive_dynamic_song_accent(song_sig_now, scheme == betteram::core::ColorScheme::Light));
                                } else if (auto c = parse_hex_accent_rgb(ux_now.custom_accent_hex)) {
                                    final_snap = apply_accent_override_snapshot(final_snap, *c);
                                }
                                xaml.apply_snapshot_async(final_snap);
                                if (auto acc = final_snap->find("accent.ink")) {
                                    desktop_lyrics.set_accent_rgba(pack_rgba8_u32(acc->rgba));
                                }
                            }
                        } else {
                            xaml.log_line("Unknown theme.active setting: " + active_theme);
                        }
                    }

                    const std::string ex_cmd = store.get_setting("ui.exchange.open").value_or("");
                    if (!ex_cmd.empty() && ex_cmd != last_exchange_cmd) {
                        last_exchange_cmd = ex_cmd;
                        xaml.set_exchange_open_async(ex_cmd.starts_with("open"));
                    }
                }

                // Sync full 60-effect bitmask from SHM/DB so CLI changes or one-shot timer completions propagate cleanly.
                std::uint64_t effective_mask = latest_effects_mask.load(std::memory_order_acquire);
                if (auto* s = ui_shm.get()) {
                    const auto sync_gen = s->effects_ui_sync_gen.load(std::memory_order_acquire);
                    if (sync_gen != last_ui_sync_gen) {
                        last_ui_sync_gen = sync_gen;
                        effective_mask = load_effects_mask(store);
                        latest_effects_mask.store(effective_mask, std::memory_order_release);
                    } else if (s->control_generation.load(std::memory_order_acquire) > 0u) {
                        effective_mask = s->effects_enabled_mask.load(std::memory_order_acquire);
                        latest_effects_mask.store(effective_mask, std::memory_order_release);
                    } else {
                        effective_mask = load_effects_mask(store);
                        latest_effects_mask.store(effective_mask, std::memory_order_release);
                    }
                } else {
                    effective_mask = load_effects_mask(store);
                    latest_effects_mask.store(effective_mask, std::memory_order_release);
                }

                silent_fix.set_effects_mask(effective_mask);
                silent_fix.set_enabled(betteram::core::has_playback_effect(effective_mask, betteram::core::PlaybackEffectId::SilentStartFix));
                silent_fix.set_automix_enabled(betteram::core::has_playback_effect(effective_mask, betteram::core::PlaybackEffectId::Automix));
                silent_fix.set_skip_intros_enabled(betteram::core::has_playback_effect(effective_mask, betteram::core::PlaybackEffectId::SmartIntroSkip));
                silent_fix.set_sleep_timer_enabled(betteram::core::has_playback_effect(effective_mask, betteram::core::PlaybackEffectId::SleepFade));

                if (tree_ready_applied && effective_mask != last_pushed_visual_mask) {
                    last_pushed_visual_mask = effective_mask;
                    xaml.set_visual_effects_async(to_visual_effect_flags(effective_mask, get_ux_flags()));
                }

                const auto rescued = silent_fix.rescued_count();
                if (rescued != last_rescued_reported) {
                    last_rescued_reported = rescued;
                    static_cast<void>(store.set_setting("stats.silent_starts_fixed", std::to_string(rescued)));
                }
            }

            // Push live audio-quality badge & beat energy into LiveXamlEngine whenever HUD/reactive visual FX are ON!
            if (tree_ready_applied &&
                (cur_visual_flags.signal_monitor ||
                 cur_visual_flags.live_beat_bar ||
                 cur_visual_flags.accent_play_glow ||
                 cur_visual_flags.album_glow ||
                 cur_visual_flags.kinetic_lyrics)) {
                const auto* shm = ui_shm.get();
                std::string badge = cur_visual_flags.signal_monitor ? format_live_quality_badge(shm) : std::string{};
                const float energy = read_live_hud_energy(shm);
                xaml.update_live_hud_async(std::move(badge), energy);
            }

            if (rehearsal_accum_ms >= 1000) {
                rehearsal_accum_ms = 0;
                xaml.tick_exchange_rehearsal_async();

                // Automatic live hot-reload for custom themes & local extensions (zero restart needed!)
                const auto cur_themes_fp =
                    betteram::core::compute_directory_fingerprint(betteram::core::default_user_themes_dir());
                if (cur_themes_fp != last_themes_dir_fp) {
                    last_themes_dir_fp = cur_themes_fp;
                    reload_custom_theme_specs();
                    force_theme_recheck.store(true, std::memory_order_release);
                    xaml.log_line("Hot-reloaded custom themes directory.");
                }
                const auto cur_ext_fp =
                    betteram::core::compute_directory_fingerprint(extensions_dir);
                if (cur_ext_fp != last_ext_dir_fp) {
                    last_ext_dir_fp = cur_ext_fp;
                    auto next_exts = betteram::core::load_extensions_from_dir(extensions_dir);
                    {
                        std::scoped_lock lk(extensions_mu);
                        loaded_extensions = std::move(next_exts);
                    }
                    xaml.log_line("Hot-reloaded local extensions directory.");
                }
            }

            const int step_ms = fast_hud_mode ? 66 : 250;
            {
                std::unique_lock lk(wake_mu);
                wake_cv.wait_for(lk, std::chrono::milliseconds(step_ms), [&]() {
                    return g_shutdown_requested.load(std::memory_order_acquire) ||
                           force_theme_recheck.load(std::memory_order_acquire);
                });
            }
            elapsed_ms += step_ms;
            mount_accum_ms += step_ms;
            rehearsal_accum_ms += step_ms;

            if (!marked_healthy && elapsed_ms >= 8000 && !health.last_launch_id.empty()) {
                static_cast<void>(store.mark_launch_healthy(health.last_launch_id));
                marked_healthy = true;
                xaml.log_line("8-second healthy-window heartbeat recorded.");
            }
        }

        betteram::runtime::LiveExchangeUi::clear_runtime_services();
        desktop_lyrics.set_hardware_clock_provider(nullptr);
        desktop_lyrics.set_line_change_callback(nullptr);
        xaml.set_live_lyric_query_callback(nullptr);
        xaml.set_lyric_sync_adjust_callback(nullptr);
        xaml.set_sing_change_callback(nullptr);
        xaml.set_playback_observer(nullptr);
        silent_fix_ptr.store(nullptr, std::memory_order_release);
        xaml_ptr.store(nullptr, std::memory_order_release);
        sing_model_mgr.stop();
        hotkeys_tray.stop();
        desktop_lyrics.stop();
        device_watcher.stop();
        static_cast<void>(track_memory.save());
        silent_fix.stop();
        static_cast<void>(stats_store.flush_active_session());
        stats_store.close();
        social_mgr.stop();
        if (!health.last_launch_id.empty()) {
            static_cast<void>(store.mark_clean_exit(health.last_launch_id));
        }
        return;
    }

    if (role == HostRole::AudioEngine) {
        auto log_audio = [log_dir = root / "logs"](const std::string& msg) {
            std::error_code ec;
            std::filesystem::create_directories(log_dir, ec);
            std::ofstream ofs(log_dir / "runtime.log", std::ios::app);
            const auto sec = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            ofs << "[" << sec << "] " << msg << "\n";
        };

        log_audio("betteram-runtime AudioEngine loaded in AMPLibraryAgent.exe (PID " +
                  std::to_string(GetCurrentProcessId()) + ")");

        // Protect CoreMedia audio decoder/resampler threads from background 1 Hz CPU bursts
        // (Apple Music spawns AMPLibraryAgent at NORMAL_PRIORITY_CLASS with a 10 ms WASAPI buffer).
        if (GetPriorityClass(GetCurrentProcess()) == NORMAL_PRIORITY_CLASS) {
            if (SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS)) {
                log_audio("[AudioEngine] Raised AMPLibraryAgent priority class to ABOVE_NORMAL.");
            }
        }

        betteram::runtime::LiveAudioHook audio_hook(root, log_audio);
        // Retry hook install briefly in case AudioSes.dll is still initializing on cold start.
        for (int attempt = 0; attempt < 20 && !g_shutdown_requested.load(std::memory_order_acquire); ++attempt) {
            if (audio_hook.install()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }

        // Seed persisted SHM v10/v12 Sing/Atmos DSP settings if AppleMusic.exe hasn't published controls yet.
        {
            betteram::runtime::AudioTelemetryShmHandle seed_shm;
            if (seed_shm.open(root)) {
                if (auto* s = seed_shm.get(); s && s->control_generation.load(std::memory_order_acquire) == 0u) {
                    const auto json_fb = read_state_json_settings(root);
                    s->sing_karaoke_enabled.store(
                        parse_bool_str(get_persisted_setting(store, json_fb, "audio.sing_karaoke_enabled"), false) ? 1u : 0u,
                        std::memory_order_release);
                    const auto voc_s = [&]() {
                        if (auto v = get_persisted_setting(store, json_fb, "sing.vocal_level")) return v;
                        return get_persisted_setting(store, json_fb, "audio.sing_vocal_level");
                    }();
                    s->sing_vocal_level.store(
                        parse_float_clamped(voc_s, 0.0f, 1.5f, 0.15f),
                        std::memory_order_release);
                    s->sing_vocal_isolate.store(
                        parse_bool_str(get_persisted_setting(store, json_fb, "audio.sing_vocal_isolate"), false) ? 1u : 0u,
                        std::memory_order_release);
                    s->atmos_leveler_enabled.store(
                        parse_bool_str(get_persisted_setting(store, json_fb, "audio.atmos_leveler_enabled"), false) ? 1u : 0u,
                        std::memory_order_release);
                    s->sing_engine_mode.store(
                        parse_u8_clamped(get_persisted_setting(store, json_fb, "sing.engine_mode"), 2u, 0u),
                        std::memory_order_release);
                    s->sing_inst_level.store(
                        parse_float_clamped(get_persisted_setting(store, json_fb, "sing.inst_level"), 0.0f, 1.5f, 1.0f),
                        std::memory_order_release);
                    s->sing_pitch_semitones.store(
                        parse_i8_clamped(get_persisted_setting(store, json_fb, "sing.pitch_semitones"), -6, 6, 0),
                        std::memory_order_release);
                    s->sing_mic_enabled.store(std::uint8_t{0}, std::memory_order_release);
                    s->sing_mic_gain.store(
                        parse_float_clamped(get_persisted_setting(store, json_fb, "sing.mic_gain"), 0.0f, 2.0f, 1.0f),
                        std::memory_order_release);
                    s->sing_mic_reverb.store(
                        parse_float_clamped(get_persisted_setting(store, json_fb, "sing.mic_reverb"), 0.0f, 1.0f, 0.35f),
                        std::memory_order_release);
                    s->sing_mic_echo.store(
                        parse_float_clamped(get_persisted_setting(store, json_fb, "sing.mic_echo"), 0.0f, 0.6f, 0.15f),
                        std::memory_order_release);
                }
            }
        }

        int db_poll_tick = 0;
        std::string cached_db_preset = store.get_setting("dsp.profile").value_or("off");
        std::string cached_db_custom = store.get_setting("dsp.custom_eq").value_or("");
        std::uint64_t cached_effects_mask = load_effects_mask(store);
        bool cached_night = betteram::core::has_playback_effect(
            cached_effects_mask, betteram::core::PlaybackEffectId::LateNightWhisper);
        bool cached_automix = betteram::core::has_playback_effect(
            cached_effects_mask, betteram::core::PlaybackEffectId::Automix);

        // Install native AVFoundationCF / FigPlayerOverlap IAT hook & controller (fails open cleanly if absent).
        betteram::runtime::AvcfOverlapController avcf_hook(root, log_audio);
        avcf_hook.set_force_overlap_option(cached_automix);
        for (int attempt = 0; attempt < 10 && !g_shutdown_requested.load(std::memory_order_acquire); ++attempt) {
            if (avcf_hook.install()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        // Publish live Windows default output device from AMPLibraryAgent.exe into active_audio_device.json
        // so AppleMusic.exe's DJ Lab UI always sees the real output endpoint even if MSIX restricts COM enumeration.
        betteram::win::LiveAudioDeviceWatcher audio_dev_watcher;
        static_cast<void>(audio_dev_watcher.start(
            [root, log_audio](const betteram::win::AudioEndpointInfo& ep) {
                if (!ep.endpoint_id.empty() || !ep.friendly_name.empty()) {
                    write_active_audio_device_json(root, ep);
                    log_audio("[AudioEngine] Active output device: " + ep.friendly_name);
                }
            },
            true));
        if (auto init_ep = audio_dev_watcher.current_endpoint();
            init_ep && (!init_ep->friendly_name.empty() || !init_ep->endpoint_id.empty())) {
            write_active_audio_device_json(root, *init_ep);
        } else if (auto q_ep = betteram::win::query_default_console_audio_endpoint();
                   q_ep && (!q_ep->friendly_name.empty() || !q_ep->endpoint_id.empty())) {
            write_active_audio_device_json(root, *q_ep);
        } else if (auto def_ep = betteram::win::query_default_audio_endpoint();
                   def_ep && !def_ep->friendly_name.empty()) {
            betteram::win::AudioEndpointInfo fallback{};
            fallback.endpoint_id = def_ep->friendly_name;
            fallback.friendly_name = def_ep->friendly_name;
            fallback.is_bluetooth_or_headphone_hint = betteram::win::infer_bluetooth_or_headphone_hint(fallback.friendly_name);
            write_active_audio_device_json(root, fallback);
        }

        betteram::runtime::AudioTelemetryShmHandle poll_shm;
        static_cast<void>(poll_shm.open(root));
        while (!g_shutdown_requested.load(std::memory_order_acquire)) {
            const bool shm_driven =
                poll_shm.get() && poll_shm.get()->control_generation.load(std::memory_order_acquire) > 0u;
            if (!shm_driven && (db_poll_tick % 100 == 0)) {
                cached_db_preset = store.get_setting("dsp.profile").value_or("off");
                cached_db_custom = store.get_setting("dsp.custom_eq").value_or("");
                cached_effects_mask = load_effects_mask(store);
                cached_night = betteram::core::has_playback_effect(
                    cached_effects_mask, betteram::core::PlaybackEffectId::LateNightWhisper);
                cached_automix = betteram::core::has_playback_effect(
                    cached_effects_mask, betteram::core::PlaybackEffectId::Automix);
            }
            audio_hook.sync_controls_from_shm_or_db(
                cached_db_preset, cached_db_custom, cached_night, cached_effects_mask);
            audio_hook.sync_avcf_controls(avcf_hook, cached_automix);
            const bool fast_poll = poll_shm.get() && (
                poll_shm.get()->avcf_overlap_in_progress.load(std::memory_order_relaxed) != 0u ||
                poll_shm.get()->desktop_lyrics_enabled.load(std::memory_order_relaxed) != 0u);
            std::this_thread::sleep_for(std::chrono::milliseconds(fast_poll ? 15 : 40));
            ++db_poll_tick;
        }
        audio_dev_watcher.stop();
        audio_hook.restore_player_rate_if_modified(avcf_hook);
        avcf_hook.uninstall();
        audio_hook.uninstall();
    }
}

void runtime_worker_main() {
    try {
        runtime_worker_main_inner();
    } catch (...) {
        // Never allow an uncaught exception on the background worker thread to terminate the host process.
    }
}

} // namespace

extern "C" __declspec(dllexport) std::uint32_t betteram_runtime_abi_version() noexcept {
    return 1u;
}

BOOL APIENTRY DllMain(HMODULE module_handle, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module_handle);
        g_shutdown_requested.store(false, std::memory_order_release);
        g_worker = std::thread(runtime_worker_main);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_shutdown_requested.store(true, std::memory_order_release);
        if (g_worker.joinable()) {
            g_worker.detach();
        }
    }
    return TRUE;
}
