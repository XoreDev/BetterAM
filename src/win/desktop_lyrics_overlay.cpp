#include "desktop_lyrics_overlay.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <objidl.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Gdiplus {
using std::max;
using std::min;
} // namespace Gdiplus

#pragma warning(push)
#pragma warning(disable : 4458)
#include <gdiplus.h>
#pragma warning(pop)

namespace betteram::win {

namespace {

// ============================================================================
// Constants
// ============================================================================

constexpr std::size_t kMaxHttpResponseBytes = 512U * 1024U;
constexpr std::uint32_t kLrclibTimeoutMs = 4000U;
constexpr std::size_t kMaxLrcCacheEntries = 500U;
constexpr double kLastLineFallbackDurationSec = 5.0;
constexpr int kMinOverlayWidth = 320;
constexpr int kMaxOverlayWidth = 2400;
constexpr float kMinFontSizePt = 12.0f;
constexpr float kMaxFontSizePt = 64.0f;
constexpr float kMinOpacity = 0.15f;
constexpr float kMaxOpacity = 1.0f;
constexpr int kMinSavedCoord = -16384;
constexpr int kMaxSavedCoord = 16384;
constexpr UINT_PTR kTickTimerId = 1U;
constexpr UINT kTickIntervalMs = 16U; // 60 Hz sub-frame real-time lyrics sync & silky progress bar
constexpr UINT kMsgApplyUpdate = WM_APP + 1U;
constexpr UINT kMsgShutdown = WM_APP + 2U;
constexpr const wchar_t* kOverlayWindowClass = L"BetterAMDesktopLyricsOverlayWnd";
constexpr auto kLiveOverrideTtl = std::chrono::seconds(15);
constexpr auto kMissCooldown = std::chrono::minutes(5);

// ============================================================================
// String, UTF-8, URL & File Helpers
// ============================================================================

[[nodiscard]] char ascii_tolower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

[[nodiscard]] bool is_ascii_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] bool is_ascii_alpha(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

[[nodiscard]] std::string trim_ascii_ws(std::string_view input) {
    std::size_t start = 0;
    while (start < input.size() && static_cast<unsigned char>(input[start]) <= 0x20U) {
        ++start;
    }
    std::size_t end = input.size();
    while (end > start && static_cast<unsigned char>(input[end - 1]) <= 0x20U) {
        --end;
    }
    return std::string(input.substr(start, end - start));
}

[[nodiscard]] std::string deduplicate_marquee_text(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    bool prev_ws = true;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const unsigned char u = static_cast<unsigned char>(input[i]);
        if (u == 0xC2U && i + 1U < input.size() && static_cast<unsigned char>(input[i + 1U]) == 0xA0U) {
            ++i;
            if (!prev_ws) { out.push_back(' '); prev_ws = true; }
            continue;
        }
        if (u <= 0x20U) {
            if (!prev_ws) { out.push_back(' '); prev_ws = true; }
        } else {
            out.push_back(static_cast<char>(u));
            prev_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    if (out.size() >= 3U && (out.size() % 2U) == 1U) {
        const std::size_t half = out.size() / 2U;
        if (out[half] == ' ' &&
            std::string_view(out.data(), half) == std::string_view(out.data() + half + 1U, half)) {
            out.resize(half);
        }
    }
    return out;
}

[[nodiscard]] std::string strip_featured_suffix(std::string_view title) {
    std::string lower;
    lower.reserve(title.size());
    for (const char ch : title) {
        lower.push_back(ascii_tolower(ch));
    }
    static constexpr std::array<std::string_view, 6> kMarkers = {
        " (feat.", " [feat.", " (ft.", " [ft.", " (with ", " [with "
    };
    std::size_t cut = std::string::npos;
    for (const auto m : kMarkers) {
        if (const auto pos = lower.find(m); pos != std::string::npos) {
            cut = std::min(cut, pos);
        }
    }
    if (cut != std::string::npos && cut > 0U) {
        return trim_ascii_ws(title.substr(0U, cut));
    }
    return trim_ascii_ws(title);
}

[[nodiscard]] std::string extract_primary_artist(std::string_view artist) {
    std::string lower;
    lower.reserve(artist.size());
    for (const char ch : artist) {
        lower.push_back(ascii_tolower(ch));
    }
    static constexpr std::array<std::string_view, 7> kSeps = {
        ",", " & ", " feat.", " ft.", " featuring ", " x ", " and "
    };
    std::size_t cut = std::string::npos;
    for (const auto sep : kSeps) {
        if (const auto pos = lower.find(sep); pos != std::string::npos) {
            cut = std::min(cut, pos);
        }
    }
    if (cut != std::string::npos && cut > 0U) {
        return trim_ascii_ws(artist.substr(0U, cut));
    }
    return trim_ascii_ws(artist);
}

[[nodiscard]] std::string normalize_key_segment(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    bool prev_space = true;
    for (const char ch : input) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u <= 0x20U) {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(ascii_tolower(ch));
            prev_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::string url_encode_utf8(std::string_view input) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size() * 2U);
    for (const char ch : input) {
        const unsigned char u = static_cast<unsigned char>(ch);
        const bool unreserved =
            (u >= 'A' && u <= 'Z') ||
            (u >= 'a' && u <= 'z') ||
            (u >= '0' && u <= '9') ||
            u == '-' || u == '_' || u == '.' || u == '~';
        if (unreserved) {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[(u >> 4U) & 0x0FU]);
            out.push_back(kHex[u & 0x0FU]);
        }
    }
    return out;
}

[[nodiscard]] std::wstring utf8_to_wide(std::string_view input) {
    if (input.empty()) {
        return {};
    }
    if (input.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    const int src_len = static_cast<int>(input.size());
    const int needed = MultiByteToWideChar(CP_UTF8, 0, input.data(), src_len, nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(CP_UTF8, 0, input.data(), src_len, out.data(), needed);
    if (written <= 0) {
        return {};
    }
    return out;
}

[[nodiscard]] bool read_text_file(const std::filesystem::path& path, std::string& out) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        return false;
    }
    out = oss.str();
    return true;
}

[[nodiscard]] bool write_text_file_atomic(const std::filesystem::path& path, std::string_view content) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return false;
        }
    }

    std::filesystem::path tmp_path = path;
    tmp_path += L".tmp";

    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        if (!content.empty()) {
            ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            return false;
        }
    }

    if (!MoveFileExW(
            tmp_path.c_str(),
            path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::rename(tmp_path, path, ec);
        if (ec) {
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    return true;
}

[[nodiscard]] DesktopLyricsConfig sanitize_config(DesktopLyricsConfig cfg) noexcept {
    cfg.width = std::clamp(cfg.width, kMinOverlayWidth, kMaxOverlayWidth);
    if (static_cast<std::uint8_t>(cfg.width_mode) > static_cast<std::uint8_t>(DesktopLyricsWidthMode::Wide)) {
        cfg.width_mode = DesktopLyricsWidthMode::Auto;
    }
    cfg.monitor_index = std::clamp(cfg.monitor_index, 0, 15);
    if (static_cast<std::uint8_t>(cfg.anchor) > static_cast<std::uint8_t>(DesktopLyricsAnchor::Custom)) {
        cfg.anchor = DesktopLyricsAnchor::BottomCenter;
    }
    if (!std::isfinite(cfg.font_size_pt)) {
        cfg.font_size_pt = 24.0f;
    }
    cfg.font_size_pt = std::clamp(cfg.font_size_pt, kMinFontSizePt, kMaxFontSizePt);

    if (!std::isfinite(cfg.opacity)) {
        cfg.opacity = 0.92f;
    }
    cfg.opacity = std::clamp(cfg.opacity, kMinOpacity, kMaxOpacity);

    if (!(cfg.pos_x == -1 && cfg.pos_y == -1)) {
        cfg.pos_x = std::clamp(cfg.pos_x, kMinSavedCoord, kMaxSavedCoord);
        cfg.pos_y = std::clamp(cfg.pos_y, kMinSavedCoord, kMaxSavedCoord);
    }
    if (!std::isfinite(cfg.timing_offset_sec)) {
        cfg.timing_offset_sec = 0.22f;
    }
    cfg.timing_offset_sec = std::clamp(cfg.timing_offset_sec, -3.0f, 3.0f);
    return cfg;
}

[[nodiscard]] bool parse_hex_rgba(std::string_view text, std::uint32_t& out) noexcept {
    std::string_view s = text;
    if (!s.empty() && s.front() == '#') {
        s.remove_prefix(1);
    } else if (s.size() >= 2U && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2);
    }
    if (s.size() != 6U && s.size() != 8U) {
        return false;
    }
    std::uint32_t val = 0;
    for (const char ch : s) {
        val <<= 4U;
        if (ch >= '0' && ch <= '9') {
            val |= static_cast<std::uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            val |= static_cast<std::uint32_t>(10 + (ch - 'a'));
        } else if (ch >= 'A' && ch <= 'F') {
            val |= static_cast<std::uint32_t>(10 + (ch - 'A'));
        } else {
            return false;
        }
    }
    if (s.size() == 6U) {
        val = (val << 8U) | 0xFFU;
    }
    out = val;
    return true;
}

// ============================================================================
// LRC Parsing Helpers
// ============================================================================

// Attempts to parse inner tag content (between '[' and ']') as mm:ss, mm:ss.xx, mm:ss.xxx, or mm:ss:xx.
[[nodiscard]] bool parse_lrc_timestamp_body(std::string_view body, double& time_sec_out) noexcept {
    if (body.size() < 4U) {
        return false;
    }

    std::size_t pos = 0;
    const std::size_t min_start = pos;
    while (pos < body.size() && is_ascii_digit(body[pos])) {
        ++pos;
    }
    const std::size_t min_digits = pos - min_start;
    if (min_digits == 0U || min_digits > 4U || pos >= body.size() || body[pos] != ':') {
        return false;
    }

    int minutes = 0;
    for (std::size_t i = min_start; i < pos; ++i) {
        minutes = minutes * 10 + (body[i] - '0');
    }
    ++pos; // consume ':'

    const std::size_t sec_start = pos;
    while (pos < body.size() && is_ascii_digit(body[pos])) {
        ++pos;
    }
    const std::size_t sec_digits = pos - sec_start;
    if (sec_digits == 0U || sec_digits > 2U) {
        return false;
    }

    int seconds = 0;
    for (std::size_t i = sec_start; i < pos; ++i) {
        seconds = seconds * 10 + (body[i] - '0');
    }
    if (seconds < 0 || seconds >= 60) {
        return false;
    }

    double frac_sec = 0.0;
    if (pos < body.size()) {
        if (body[pos] != '.' && body[pos] != ':') {
            return false;
        }
        ++pos;
        const std::size_t frac_start = pos;
        while (pos < body.size() && is_ascii_digit(body[pos])) {
            ++pos;
        }
        const std::size_t frac_digits = pos - frac_start;
        if (frac_digits == 0U || pos != body.size()) {
            return false;
        }

        const std::size_t used = std::min<std::size_t>(frac_digits, 3U);
        int frac_val = 0;
        double denom = 1.0;
        for (std::size_t i = 0; i < used; ++i) {
            frac_val = frac_val * 10 + (body[frac_start + i] - '0');
            denom *= 10.0;
        }
        frac_sec = static_cast<double>(frac_val) / denom;
    }

    time_sec_out = static_cast<double>(minutes) * 60.0 + static_cast<double>(seconds) + frac_sec;
    return true;
}

// Detects LRC metadata tags such as [ar:...], [ti:...], [al:...], [by:...], [length:...], [offset:...].
[[nodiscard]] bool is_lrc_metadata_tag_body(std::string_view body) noexcept {
    const std::size_t colon = body.find(':');
    if (colon == std::string_view::npos || colon == 0U || colon > 12U) {
        return false;
    }
    for (std::size_t i = 0; i < colon; ++i) {
        if (!is_ascii_alpha(body[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline char to_ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] inline bool is_ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

// Parses LRC [offset:+/-ms] metadata tag. Positive value shifts lyrics earlier by offset_ms.
[[nodiscard]] bool parse_lrc_offset_tag_sec(std::string_view body, double& out_sec) noexcept {
    const std::size_t colon = body.find(':');
    if (colon != 6U) {
        return false;
    }
    constexpr std::string_view kKey = "offset";
    for (std::size_t i = 0; i < 6U; ++i) {
        if (to_ascii_lower(body[i]) != kKey[i]) {
            return false;
        }
    }
    const std::string val = trim_ascii_ws(body.substr(colon + 1U));
    if (val.empty()) {
        return false;
    }
    try {
        std::size_t consumed = 0;
        const double ms = std::stod(val, &consumed);
        if (consumed == 0U || !std::isfinite(ms)) {
            return false;
        }
        out_sec = std::clamp(ms / 1000.0, -30.0, 30.0);
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (to_ascii_lower(a[i]) != to_ascii_lower(b[i])) {
            return false;
        }
    }
    return true;
}

void append_utf8_codepoint(std::string& out, std::uint32_t cp) {
    if (cp == 0U || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
        return;
    }
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

[[nodiscard]] std::string decode_xml_entities(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] != '&') {
            out.push_back(input[i]);
            continue;
        }
        const std::size_t semi = input.find(';', i + 1U);
        if (semi == std::string_view::npos || semi - i > 12U) {
            out.push_back(input[i]);
            continue;
        }
        const std::string_view ent = input.substr(i + 1U, semi - i - 1U);
        if (ent == "amp") {
            out.push_back('&');
        } else if (ent == "lt") {
            out.push_back('<');
        } else if (ent == "gt") {
            out.push_back('>');
        } else if (ent == "quot") {
            out.push_back('"');
        } else if (ent == "apos") {
            out.push_back('\'');
        } else if (ent == "nbsp") {
            out.push_back(' ');
        } else if (ent.size() >= 2U && ent[0] == '#') {
            std::uint32_t cp = 0U;
            bool ok = true;
            if (ent[1] == 'x' || ent[1] == 'X') {
                if (ent.size() == 2U) {
                    ok = false;
                }
                for (std::size_t k = 2U; k < ent.size() && ok; ++k) {
                    const char c = ent[k];
                    std::uint32_t d = 0U;
                    if (c >= '0' && c <= '9') d = static_cast<std::uint32_t>(c - '0');
                    else if (c >= 'a' && c <= 'f') d = 10U + static_cast<std::uint32_t>(c - 'a');
                    else if (c >= 'A' && c <= 'F') d = 10U + static_cast<std::uint32_t>(c - 'A');
                    else ok = false;
                    cp = (cp << 4U) | d;
                }
            } else {
                for (std::size_t k = 1U; k < ent.size() && ok; ++k) {
                    if (!is_ascii_digit(ent[k])) {
                        ok = false;
                    } else {
                        cp = cp * 10U + static_cast<std::uint32_t>(ent[k] - '0');
                    }
                }
            }
            if (ok && cp > 0U) {
                append_utf8_codepoint(out, cp);
            } else {
                out.append(input.substr(i, semi - i + 1U));
            }
        } else {
            out.append(input.substr(i, semi - i + 1U));
        }
        i = semi;
    }
    return out;
}

// Parses TTML clock expressions: "HH:MM:SS.mmm", "MM:SS.mmm", "SS.mmm", "SS.mmms", "1234ms".
[[nodiscard]] bool parse_ttml_time_sec(std::string_view raw, double& out_sec) noexcept {
    const std::string s = trim_ascii_ws(raw);
    if (s.empty()) {
        return false;
    }

    // Handle millisecond suffix ("12500ms") or second suffix ("12.5s").
    if (s.size() >= 3U && to_ascii_lower(s[s.size() - 2U]) == 'm' && to_ascii_lower(s.back()) == 's') {
        try {
            std::size_t idx = 0;
            const double ms = std::stod(s.substr(0U, s.size() - 2U), &idx);
            if (idx > 0U && std::isfinite(ms) && ms >= 0.0) {
                out_sec = ms / 1000.0;
                return true;
            }
        } catch (...) {}
        return false;
    }
    if (s.size() >= 2U && to_ascii_lower(s.back()) == 's' && s.find(':') == std::string::npos) {
        try {
            std::size_t idx = 0;
            const double sec = std::stod(s.substr(0U, s.size() - 1U), &idx);
            if (idx > 0U && std::isfinite(sec) && sec >= 0.0) {
                out_sec = sec;
                return true;
            }
        } catch (...) {}
        return false;
    }

    // Split on ':' -> 1, 2, or 3 parts (SS.mmm | MM:SS.mmm | HH:MM:SS.mmm)
    std::array<std::string_view, 3> parts{};
    std::size_t count = 0U;
    std::size_t start = 0U;
    while (start <= s.size() && count < 3U) {
        const std::size_t colon = s.find(':', start);
        if (colon == std::string::npos) {
            parts[count++] = std::string_view(s).substr(start);
            break;
        }
        parts[count++] = std::string_view(s).substr(start, colon - start);
        start = colon + 1U;
    }
    if (count == 0U || (start <= s.size() && count == 3U && s.find(':', start) != std::string::npos)) {
        return false;
    }

    auto parse_part = [](std::string_view sv, double& v) noexcept -> bool {
        if (sv.empty()) return false;
        try {
            std::size_t idx = 0;
            v = std::stod(std::string(sv), &idx);
            return idx == sv.size() && std::isfinite(v) && v >= 0.0;
        } catch (...) {
            return false;
        }
    };

    if (count == 1U) {
        return parse_part(parts[0], out_sec);
    }
    if (count == 2U) {
        double m = 0.0;
        double sec = 0.0;
        if (!parse_part(parts[0], m) || !parse_part(parts[1], sec)) return false;
        out_sec = m * 60.0 + sec;
        return true;
    }
    double h = 0.0;
    double m = 0.0;
    double sec = 0.0;
    if (!parse_part(parts[0], h) || !parse_part(parts[1], m) || !parse_part(parts[2], sec)) return false;
    out_sec = h * 3600.0 + m * 60.0 + sec;
    return true;
}

// Extracts an XML attribute value (single- or double-quoted) from a tag header slice (e.g. `begin="0:09.12"`).
[[nodiscard]] std::string extract_xml_attr(std::string_view tag_attrs, std::string_view attr_name) {
    std::size_t pos = 0U;
    while (pos < tag_attrs.size()) {
        while (pos < tag_attrs.size() && is_ascii_space(tag_attrs[pos])) ++pos;
        if (pos >= tag_attrs.size()) break;

        const std::size_t name_start = pos;
        while (pos < tag_attrs.size() && !is_ascii_space(tag_attrs[pos]) && tag_attrs[pos] != '=' && tag_attrs[pos] != '/' && tag_attrs[pos] != '>') {
            ++pos;
        }
        const std::string_view found_name = tag_attrs.substr(name_start, pos - name_start);
        while (pos < tag_attrs.size() && is_ascii_space(tag_attrs[pos])) ++pos;
        if (pos >= tag_attrs.size() || tag_attrs[pos] != '=') {
            continue;
        }
        ++pos;
        while (pos < tag_attrs.size() && is_ascii_space(tag_attrs[pos])) ++pos;
        if (pos >= tag_attrs.size() || (tag_attrs[pos] != '"' && tag_attrs[pos] != '\'')) {
            continue;
        }
        const char quote = tag_attrs[pos++];
        const std::size_t val_start = pos;
        const std::size_t val_end = tag_attrs.find(quote, val_start);
        if (val_end == std::string_view::npos) {
            break;
        }
        pos = val_end + 1U;
        if (iequals_ascii(found_name, attr_name)) {
            return std::string(tag_attrs.substr(val_start, val_end - val_start));
        }
    }
    return {};
}

[[nodiscard]] bool tokens_overlap(std::string_view a, std::string_view b) {
    const std::string na = normalize_key_segment(a);
    const std::string nb = normalize_key_segment(b);
    if (na.empty() || nb.empty()) {
        return true;
    }
    if (na == nb || na.find(nb) != std::string::npos || nb.find(na) != std::string::npos) {
        return true;
    }
    auto split_tokens = [](std::string_view s) {
        std::vector<std::string_view> out;
        std::size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() && (s[i] == ' ' || s[i] == '-' || s[i] == '_' || s[i] == '&' || s[i] == ',')) ++i;
            const std::size_t st = i;
            while (i < s.size() && s[i] != ' ' && s[i] != '-' && s[i] != '_' && s[i] != '&' && s[i] != ',') ++i;
            if (i - st >= 2U) {
                out.push_back(s.substr(st, i - st));
            }
        }
        return out;
    };
    const auto ta = split_tokens(na);
    const auto tb = split_tokens(nb);
    if (ta.empty() || tb.empty()) {
        return true;
    }
    for (const auto x : ta) {
        for (const auto y : tb) {
            if (x == y) return true;
            // Handle common Arabic transliteration spelling pairs (Mohamed/Mohammed, Alsalim/Salim)
            if (x.size() >= 4U && y.size() >= 4U &&
                (x.find(y) != std::string_view::npos || y.find(x) != std::string_view::npos)) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] std::optional<ParsedSyncedLyrics> extract_lrclib_object(const nlohmann::json& obj) {
    if (!obj.is_object()) {
        return std::nullopt;
    }

    double entry_dur = 0.0;
    if (const auto d_it = obj.find("duration"); d_it != obj.end() && d_it->is_number()) {
        const double v = d_it->get<double>();
        if (std::isfinite(v) && v > 0.0) {
            entry_dur = v;
        }
    }

    if (const auto it = obj.find("syncedLyrics"); it != obj.end() && it->is_string()) {
        const std::string& raw_lrc = it->get_ref<const std::string&>();
        ParsedSyncedLyrics parsed = parse_lrc_text(raw_lrc);
        if (parsed.synced && !parsed.lines.empty()) {
            parsed.source = "LRCLIB";
            parsed.duration_sec = entry_dur;
            return parsed;
        }
    }

    if (const auto it = obj.find("plainLyrics"); it != obj.end() && it->is_string()) {
        const std::string& raw_plain = it->get_ref<const std::string&>();
        ParsedSyncedLyrics plain = parse_plain_lyrics_text(raw_plain, "LRCLIB (plain)");
        if (!plain.lines.empty()) {
            plain.duration_sec = entry_dur;
            return plain;
        }
    }

    return std::nullopt;
}

// ============================================================================
// WinHTTP HTTPS GET Helper for LRCLIB
// ============================================================================

struct WinHttpHandle {
    HINTERNET handle{nullptr};

    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET h) noexcept : handle(h) {}
    ~WinHttpHandle() { reset(); }

    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;

    WinHttpHandle(WinHttpHandle&& other) noexcept : handle(other.handle) {
        other.handle = nullptr;
    }
    WinHttpHandle& operator=(WinHttpHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle = other.handle;
            other.handle = nullptr;
        }
        return *this;
    }

    void reset() noexcept {
        if (handle) {
            WinHttpCloseHandle(handle);
            handle = nullptr;
        }
    }

    [[nodiscard]] explicit operator bool() const noexcept { return handle != nullptr; }
};

struct HttpGetResult {
    bool transport_ok{false};
    DWORD status_code{0};
    std::string body;
};

[[nodiscard]] HttpGetResult winhttp_get_https(
    std::string_view url_utf8,
    std::uint32_t timeout_ms,
    const std::atomic<bool>& cancel_flag) {
    HttpGetResult out{};
    if (cancel_flag.load(std::memory_order_acquire)) {
        return out;
    }

    const std::wstring url_w = utf8_to_wide(url_utf8);
    if (url_w.empty()) {
        return out;
    }

    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(url_w.c_str(), static_cast<DWORD>(url_w.size()), 0, &uc)) {
        return out;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS || !uc.lpszHostName || uc.dwHostNameLength == 0U) {
        return out;
    }

    const std::wstring host_w(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path_w = (uc.lpszUrlPath && uc.dwUrlPathLength > 0U)
                              ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength)
                              : std::wstring(L"/");
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0U) {
        path_w.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    const std::uint32_t clamped_ms = std::clamp(timeout_ms, 500U, 15000U);
    const int timeout_i = static_cast<int>(clamped_ms);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(clamped_ms);

    constexpr const wchar_t* kUserAgent = L"BetterAM/1.0 (Better Apple Music Desktop Lyrics)";

    WinHttpHandle session(WinHttpOpen(
        kUserAgent,
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0));
    if (!session) {
        session = WinHttpHandle(WinHttpOpen(
            kUserAgent,
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0));
    }
    if (!session) {
        return out;
    }

    static_cast<void>(WinHttpSetTimeouts(session.handle, timeout_i, timeout_i, timeout_i, timeout_i));

    WinHttpHandle connect(WinHttpConnect(session.handle, host_w.c_str(), uc.nPort, 0));
    if (!connect) {
        return out;
    }

    WinHttpHandle request(WinHttpOpenRequest(
        connect.handle,
        L"GET",
        path_w.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE));
    if (!request) {
        return out;
    }

    static_cast<void>(WinHttpSetTimeouts(request.handle, timeout_i, timeout_i, timeout_i, timeout_i));

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    static_cast<void>(WinHttpSetOption(
        request.handle,
        WINHTTP_OPTION_REDIRECT_POLICY,
        &redirect_policy,
        sizeof(redirect_policy)));

    constexpr const wchar_t* kHeaders = L"Accept: application/json\r\n";
    if (!WinHttpSendRequest(
            request.handle,
            kHeaders,
            static_cast<DWORD>(-1L),
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0)) {
        return out;
    }

    if (!WinHttpReceiveResponse(request.handle, nullptr)) {
        return out;
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    if (!WinHttpQueryHeaders(
            request.handle,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status_code,
            &status_size,
            WINHTTP_NO_HEADER_INDEX)) {
        return out;
    }
    out.status_code = status_code;

    for (;;) {
        if (cancel_flag.load(std::memory_order_acquire) ||
            std::chrono::steady_clock::now() > deadline) {
            return out;
        }

        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.handle, &available)) {
            return out;
        }
        if (available == 0U) {
            break;
        }

        const std::size_t chunk = std::min<std::size_t>(available, 32U * 1024U);
        if (out.body.size() + chunk > kMaxHttpResponseBytes) {
            return out;
        }

        const std::size_t prev_size = out.body.size();
        out.body.resize(prev_size + chunk);
        DWORD bytes_read = 0;
        if (!WinHttpReadData(
                request.handle,
                out.body.data() + prev_size,
                static_cast<DWORD>(chunk),
                &bytes_read)) {
            return out;
        }
        out.body.resize(prev_size + bytes_read);
        if (bytes_read == 0U) {
            break;
        }
    }

    out.transport_ok = true;
    return out;
}

// ============================================================================
// GDI+ Layered Overlay Rendering Helpers
// ============================================================================

struct GdiplusScope {
    ULONG_PTR token{0};
    bool ok{false};

    GdiplusScope() noexcept {
        Gdiplus::GdiplusStartupInput input{};
        ok = (Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok);
    }

    ~GdiplusScope() {
        if (ok) {
            Gdiplus::GdiplusShutdown(token);
        }
    }

    GdiplusScope(const GdiplusScope&) = delete;
    GdiplusScope& operator=(const GdiplusScope&) = delete;
};

struct RgbaColor {
    std::uint8_t r{250};
    std::uint8_t g{70};
    std::uint8_t b{89};
    std::uint8_t a{255};
};

[[nodiscard]] RgbaColor unpack_rgba(std::uint32_t rgba) noexcept {
    return RgbaColor{
        static_cast<std::uint8_t>((rgba >> 24U) & 0xFFU),
        static_cast<std::uint8_t>((rgba >> 16U) & 0xFFU),
        static_cast<std::uint8_t>((rgba >> 8U) & 0xFFU),
        static_cast<std::uint8_t>(rgba & 0xFFU),
    };
}

[[nodiscard]] Gdiplus::Color make_color(
    std::uint8_t a,
    std::uint8_t r,
    std::uint8_t g,
    std::uint8_t b) noexcept {
    return Gdiplus::Color(
        static_cast<BYTE>(a),
        static_cast<BYTE>(r),
        static_cast<BYTE>(g),
        static_cast<BYTE>(b));
}

void add_rounded_rect_path(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& rect, float radius) {
    const float max_r = std::min(rect.Width, rect.Height) * 0.5f;
    const float r = std::clamp(radius, 0.5f, std::max(0.5f, max_r));
    const float d = r * 2.0f;

    path.AddArc(rect.X, rect.Y, d, d, 180.0f, 90.0f);
    path.AddArc(rect.X + rect.Width - d, rect.Y, d, d, 270.0f, 90.0f);
    path.AddArc(rect.X + rect.Width - d, rect.Y + rect.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(rect.X, rect.Y + rect.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

[[nodiscard]] float query_window_dpi(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static const GetDpiForWindowFn fn = []() noexcept -> GetDpiForWindowFn {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (!user32) {
            return nullptr;
        }
        return reinterpret_cast<GetDpiForWindowFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "GetDpiForWindow")));
    }();

    if (fn && hwnd) {
        const UINT dpi = fn(hwnd);
        if (dpi >= 72U && dpi <= 480U) {
            return static_cast<float>(dpi);
        }
    }

    HDC screen_dc = GetDC(nullptr);
    float fallback_dpi = 96.0f;
    if (screen_dc) {
        const int log_y = GetDeviceCaps(screen_dc, LOGPIXELSY);
        if (log_y >= 72 && log_y <= 480) {
            fallback_dpi = static_cast<float>(log_y);
        }
        ReleaseDC(nullptr, screen_dc);
    }
    return fallback_dpi;
}

[[nodiscard]] int compute_overlay_height(
    float font_size_pt,
    float dpi,
    bool has_secondary,
    bool show_progress_bar,
    bool unlocked) noexcept {
    const float dpi_scale = dpi / 96.0f;
    const float primary_em = font_size_pt * (dpi / 72.0f);
    const float secondary_em = primary_em * 0.68f;
    const float shadow_pad = 24.0f * dpi_scale;
    const float pad_top = (unlocked ? 20.0f : 15.0f) * dpi_scale;
    const float pad_bot = (show_progress_bar ? 20.0f : 15.0f) * dpi_scale;
    const float primary_h = primary_em * 1.32f;
    const float line_gap = has_secondary ? (4.5f * dpi_scale) : 0.0f;
    const float secondary_h = has_secondary ? (secondary_em * 1.34f) : 0.0f;
    const float raw = shadow_pad + pad_top + pad_bot + primary_h + line_gap + secondary_h;
    return std::clamp(static_cast<int>(std::lround(raw)), 68, 300);
}

void configure_lyric_string_format(
    Gdiplus::StringFormat& fmt,
    bool is_rtl,
    bool for_rendering) {
    INT flags = Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsMeasureTrailingSpaces;
    if (is_rtl) {
        flags |= Gdiplus::StringFormatFlagsDirectionRightToLeft;
    }
    fmt.SetFormatFlags(flags);
    if (for_rendering) {
        fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
        fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    }
}

[[nodiscard]] float measure_lyric_text_width_px(
    Gdiplus::Graphics& g,
    const std::wstring& w,
    bool is_rtl,
    const Gdiplus::FontFamily& family,
    INT font_style,
    float em_size_px,
    float dpi_scale) noexcept {
    if (w.empty() || em_size_px <= 1.0f) {
        return 0.0f;
    }
    Gdiplus::Font font(&family, em_size_px, font_style, Gdiplus::UnitPixel);
    Gdiplus::StringFormat fmt;
    configure_lyric_string_format(fmt, is_rtl, false);
    const Gdiplus::RectF layout(0.0f, 0.0f, 4096.0f, std::max(128.0f, em_size_px * 3.0f));
    Gdiplus::RectF bounds{};
    if (g.MeasureString(w.c_str(), static_cast<INT>(w.size()), &font, layout, &fmt, &bounds) != Gdiplus::Ok) {
        return 0.0f;
    }
    // Add a clean RTL shaping cushion for connected Arabic cursive glyphs and diacritics so they never ellipsize.
    const float rtl_cushion = is_rtl ? (18.0f * dpi_scale) : (4.0f * dpi_scale);
    return std::max(0.0f, bounds.Width) + rtl_cushion;
}

[[nodiscard]] int resolve_overlay_target_width(
    HWND hwnd,
    const std::string& primary_line,
    const std::string& secondary_line,
    float font_size_pt,
    const DesktopLyricsConfig& cfg,
    int prev_auto_tier_width) noexcept {
    const float dpi = query_window_dpi(hwnd);
    const float dpi_scale = dpi / 96.0f;

    // Fixed width modes (Compact 520 / Balanced 680 / Wide 960): honor user's exact preset directly!
    if (cfg.width_mode != DesktopLyricsWidthMode::Auto) {
        int base_dip = cfg.width;
        switch (cfg.width_mode) {
            case DesktopLyricsWidthMode::Compact:  base_dip = 520; break;
            case DesktopLyricsWidthMode::Balanced: base_dip = 680; break;
            case DesktopLyricsWidthMode::Wide:     base_dip = 960; break;
            case DesktopLyricsWidthMode::Auto:     break;
        }
        const int scaled = static_cast<int>(std::lround(static_cast<float>(base_dip) * dpi_scale));
        return std::clamp(scaled, kMinOverlayWidth, kMaxOverlayWidth);
    }

    // Auto mode: measure with the EXACT same StringFormat & fonts as draw_clean_lyric_line,
    // then resolve into 3 calm tiers (Compact / Balanced / Wide) with shrink hysteresis.
    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) {
        return std::clamp(static_cast<int>(std::lround(680.0f * dpi_scale)), kMinOverlayWidth, kMaxOverlayWidth);
    }

    float content_w = 0.0f;
    {
        Gdiplus::Graphics g(screen_dc);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        Gdiplus::FontFamily display_family(L"Segoe UI Variable Display");
        Gdiplus::FontFamily text_family(L"Segoe UI Variable Text");
        Gdiplus::FontFamily segoe_family(L"Segoe UI");
        const Gdiplus::FontFamily* primary_fam = display_family.IsAvailable()
                                                     ? &display_family
                                                     : (segoe_family.IsAvailable()
                                                            ? &segoe_family
                                                            : Gdiplus::FontFamily::GenericSansSerif());
        const Gdiplus::FontFamily* secondary_fam = text_family.IsAvailable() ? &text_family : primary_fam;
        const Gdiplus::FontFamily* rtl_fam = segoe_family.IsAvailable() ? &segoe_family : primary_fam;

        const float primary_em = font_size_pt * (dpi / 72.0f);
        const float secondary_em = primary_em * 0.68f;

        const bool p_rtl = contains_rtl_script(primary_line);
        const bool s_rtl = contains_rtl_script(secondary_line);
        const float pw = measure_lyric_text_width_px(
            g, utf8_to_wide(primary_line), p_rtl, *(p_rtl ? rtl_fam : primary_fam), Gdiplus::FontStyleBold, primary_em, dpi_scale);
        const float sw = measure_lyric_text_width_px(
            g, utf8_to_wide(secondary_line), s_rtl, *(s_rtl ? rtl_fam : secondary_fam), Gdiplus::FontStyleRegular, secondary_em, dpi_scale);
        content_w = std::max(pw, sw * 0.96f);
    }
    ReleaseDC(nullptr, screen_dc);

    // Exact match to render_layered_frame(): pad_x = (34 + 12) * dpi_scale on each side = 92 * dpi_scale total.
    const float pad_total = 92.0f * dpi_scale;
    return resolve_auto_lyrics_tier_width(content_w, pad_total, dpi_scale, prev_auto_tier_width);
}

[[nodiscard]] POINT compute_overlay_position(
    const DesktopLyricsConfig& cfg,
    int& win_w_inout,
    int win_h,
    int custom_center_x = -99999) noexcept {
    const auto monitors = enumerate_desktop_lyrics_monitors();
    DesktopLyricsMonitorInfo target{};
    if (!monitors.empty()) {
        const std::size_t idx = (cfg.monitor_index >= 0 &&
                                 static_cast<std::size_t>(cfg.monitor_index) < monitors.size())
                                    ? static_cast<std::size_t>(cfg.monitor_index)
                                    : 0U;
        target = monitors[idx];
    } else {
        RECT work{};
        if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
            work.left = 0;
            work.top = 0;
            work.right = GetSystemMetrics(SM_CXSCREEN);
            work.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
        target.work_left = static_cast<int>(work.left);
        target.work_top = static_cast<int>(work.top);
        target.work_right = static_cast<int>(work.right);
        target.work_bottom = static_cast<int>(work.bottom);
    }

    // Clamp overlay width so it never overflows narrower or portrait secondary monitors.
    const int mon_w = std::max(kMinOverlayWidth, target.work_right - target.work_left);
    if (win_w_inout > mon_w - 24) {
        win_w_inout = std::max(kMinOverlayWidth, mon_w - 24);
    }

    if (cfg.anchor == DesktopLyricsAnchor::Custom && !(cfg.pos_x == -1 && cfg.pos_y == -1)) {
        // Keep a custom-dragged overlay horizontally centered around its dragged center as width morphs.
        int desired_x = cfg.pos_x;
        if (custom_center_x != -99999) {
            desired_x = custom_center_x - (win_w_inout / 2);
            const int min_x = target.work_left + 12;
            const int max_x = std::max(min_x, target.work_right - win_w_inout - 12);
            desired_x = std::clamp(desired_x, min_x, max_x);
        }
        RECT candidate{
            desired_x,
            cfg.pos_y,
            desired_x + win_w_inout,
            cfg.pos_y + win_h,
        };
        if (MonitorFromRect(&candidate, MONITOR_DEFAULTTONULL) != nullptr) {
            return POINT{desired_x, cfg.pos_y};
        }
        // Custom position is off-screen (e.g. monitor disconnected): fall back to BottomCenter on active monitor.
        const auto [fx, fy] = compute_anchored_overlay_point(
            DesktopLyricsAnchor::BottomCenter, target, win_w_inout, win_h);
        return POINT{fx, fy};
    }

    const auto [px, py] = compute_anchored_overlay_point(
        cfg.anchor, target, win_w_inout, win_h, cfg.pos_x, cfg.pos_y);
    return POINT{px, py};
}

void draw_clean_lyric_line(
    Gdiplus::Graphics& g,
    const std::wstring& text,
    bool is_rtl,
    const Gdiplus::FontFamily& family,
    INT font_style,
    float em_size_px,
    const Gdiplus::RectF& layout_rect,
    const Gdiplus::Color& fill_color,
    bool strong_floating_shadow,
    float dpi_scale) {
    if (text.empty() || layout_rect.Width < 4.0f || layout_rect.Height < 4.0f) {
        return;
    }

    // Graceful auto-fit: if a very long lyric exceeds the active capsule width (e.g. fixed Compact mode),
    // gently scale down to 82% (floor 14pt) before falling back to ellipsis truncation.
    float draw_em = em_size_px;
    const float measured_w = measure_lyric_text_width_px(g, text, is_rtl, family, font_style, em_size_px, dpi_scale);
    if (measured_w > layout_rect.Width && measured_w > 1.0f) {
        const float min_em = 14.0f * (dpi_scale * (96.0f / 72.0f));
        const float ratio = std::clamp(layout_rect.Width / measured_w, 0.82f, 1.0f);
        draw_em = std::max(std::min(em_size_px, min_em), em_size_px * ratio);
    }

    Gdiplus::StringFormat fmt;
    configure_lyric_string_format(fmt, is_rtl, true);

    // Always render through Uniscribe DrawString so connected Arabic calligraphy and Latin
    // share identical smooth anti-aliasing without any dark rectangular outline artifacts.
    Gdiplus::Font font(&family, draw_em, font_style, Gdiplus::UnitPixel);

    if (strong_floating_shadow) {
        // Pure floating text (Backdrop OFF): soft layered cinema shadow for clean legibility on any wallpaper.
        const float d1 = 1.2f * dpi_scale;
        const float d2 = 2.6f * dpi_scale;
        Gdiplus::SolidBrush soft_wide(make_color(58, 0, 0, 0));
        constexpr std::array<std::pair<float, float>, 4> kSoftDirs = {{
            {-1.0f, 0.8f}, {1.0f, 0.8f}, {0.0f, -0.6f}, {0.0f, 1.4f},
        }};
        for (const auto [dx, dy] : kSoftDirs) {
            Gdiplus::RectF sr = layout_rect;
            sr.X += dx * d1;
            sr.Y += dy * d1;
            g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, sr, &fmt, &soft_wide);
        }
        Gdiplus::SolidBrush drop_brush(make_color(128, 0, 0, 0));
        Gdiplus::RectF dr = layout_rect;
        dr.Y += d2;
        g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, dr, &fmt, &drop_brush);
    } else {
        // Smoked glass pill (Backdrop ON): delicate 1.4px downward shadow only — razor-clean glyphs.
        Gdiplus::SolidBrush drop_brush(make_color(96, 0, 0, 0));
        Gdiplus::RectF dr = layout_rect;
        dr.Y += 1.4f * dpi_scale;
        g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, dr, &fmt, &drop_brush);
    }

    Gdiplus::SolidBrush fill_brush(fill_color);
    g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, layout_rect, &fmt, &fill_brush);
}

struct RenderFrameModel {
    bool should_show{false};
    int width{680};
    int height{92};
    float font_size_pt{21.0f};
    float opacity{0.96f};
    std::uint32_t accent_rgba{0xFA4659FFu};
    bool show_backdrop{true};
    bool click_through_locked{true};
    bool show_progress_bar{false};
    double line_progress{0.0};
    std::string primary_line;
    std::string secondary_line;
};

[[nodiscard]] bool render_layered_frame(HWND hwnd, const RenderFrameModel& frame) noexcept {
    if (!hwnd || frame.width <= 0 || frame.height <= 0) {
        return false;
    }

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) {
        return false;
    }

    HDC mem_dc = CreateCompatibleDC(screen_dc);
    if (!mem_dc) {
        ReleaseDC(nullptr, screen_dc);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = frame.width;
    bmi.bmiHeader.biHeight = -frame.height; // top-down 32-bit DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dib_bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
    if (!dib || !dib_bits) {
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, screen_dc);
        return false;
    }

    const std::size_t byte_count =
        static_cast<std::size_t>(frame.width) * static_cast<std::size_t>(frame.height) * 4U;
    std::memset(dib_bits, 0, byte_count);

    HGDIOBJ old_bmp = SelectObject(mem_dc, dib);

    {
        Gdiplus::Bitmap surface(
            frame.width,
            frame.height,
            frame.width * 4,
            PixelFormat32bppPARGB,
            static_cast<BYTE*>(dib_bits));
        Gdiplus::Graphics g(&surface);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);

        const float w = static_cast<float>(frame.width);
        const float h = static_cast<float>(frame.height);
        const RgbaColor accent = unpack_rgba(frame.accent_rgba);
        const float dpi = query_window_dpi(hwnd);
        const float dpi_scale = dpi / 96.0f;

        // 1. Modern floating smoked-glass capsule (or pure floating text when Backdrop is OFF).
        // Smooth unified surface + delicate 1px vertical specular glass rim + feathered ambient elevation.
        const bool draw_pill = frame.show_backdrop || !frame.click_through_locked;
        const float gutter = 12.0f * dpi_scale;
        const Gdiplus::RectF pill_rect(
            gutter,
            gutter * 0.72f,
            std::max(28.0f, w - gutter * 2.0f),
            std::max(28.0f, h - gutter * 2.0f));
        if (draw_pill) {
            const float corner_r = std::min(24.0f * dpi_scale, pill_rect.Height * 0.46f);

            // Soft feathered ambient drop shadow (4 concentric wide layers for modern floating depth).
            if (frame.show_backdrop) {
                constexpr std::array<std::pair<float, std::uint8_t>, 4> kShadowPasses = {{
                    {8.5f, 8U},
                    {5.5f, 13U},
                    {3.0f, 19U},
                    {1.3f, 24U},
                }};
                for (const auto [spread, alpha] : kShadowPasses) {
                    const float s = spread * dpi_scale;
                    const Gdiplus::RectF sr(
                        pill_rect.X - s * 0.45f,
                        pill_rect.Y + s * 0.78f,
                        pill_rect.Width + s * 0.90f,
                        pill_rect.Height + s * 0.55f);
                    Gdiplus::GraphicsPath sp;
                    add_rounded_rect_path(sp, sr, corner_r + s * 0.30f);
                    Gdiplus::SolidBrush sb(make_color(alpha, 0, 0, 0));
                    g.FillPath(&sb, &sp);
                }
            }

            Gdiplus::GraphicsPath pill_path;
            add_rounded_rect_path(pill_path, pill_rect, corner_r);

            // Smooth unified obsidian-frosted glass fill (zero mid-pill sheen seam, zero radial banding!).
            const std::uint8_t top_alpha = frame.show_backdrop ? 208U : 112U;
            const std::uint8_t bot_alpha = frame.show_backdrop ? 226U : 132U;
            Gdiplus::LinearGradientBrush bg_brush(
                pill_rect,
                make_color(top_alpha, 20, 21, 27),
                make_color(bot_alpha, 12, 13, 18),
                Gdiplus::LinearGradientModeVertical);
            g.FillPath(&bg_brush, &pill_path);

            // Signature crisp 1px glass edge rim (top highlight fading softly to bottom rim).
            {
                const float inset = 0.65f * dpi_scale;
                const Gdiplus::RectF rim_rect(
                    pill_rect.X + inset,
                    pill_rect.Y + inset,
                    std::max(12.0f, pill_rect.Width - inset * 2.0f),
                    std::max(12.0f, pill_rect.Height - inset * 2.0f));
                Gdiplus::GraphicsPath rim_path;
                add_rounded_rect_path(rim_path, rim_rect, std::max(4.0f, corner_r - inset));
                const std::uint8_t rim_top_a = frame.click_through_locked ? 38U : 72U;
                const std::uint8_t rim_bot_a = frame.click_through_locked ? 10U : 28U;
                Gdiplus::LinearGradientBrush rim_brush(
                    rim_rect,
                    frame.click_through_locked
                        ? make_color(rim_top_a, 255, 255, 255)
                        : make_color(rim_top_a, accent.r, accent.g, accent.b),
                    make_color(rim_bot_a, 255, 255, 255),
                    Gdiplus::LinearGradientModeVertical);
                Gdiplus::Pen rim_pen(&rim_brush, 1.0f * dpi_scale);
                g.DrawPath(&rim_pen, &rim_path);
            }

            if (!frame.click_through_locked) {
                // Subtle calm top-center drag handle pill while unlocked.
                const float handle_w = 36.0f * dpi_scale;
                const float handle_h = 3.0f * dpi_scale;
                const Gdiplus::RectF handle_rect(
                    (w - handle_w) * 0.5f,
                    pill_rect.Y + 6.5f * dpi_scale,
                    handle_w,
                    handle_h);
                Gdiplus::GraphicsPath handle_path;
                add_rounded_rect_path(handle_path, handle_rect, handle_h * 0.5f);
                Gdiplus::SolidBrush handle_brush(make_color(118, 255, 255, 255));
                g.FillPath(&handle_brush, &handle_path);
            }
        }

        // 2. Select crisp modern Windows font families (Display for active lyric, Text for upcoming line).
        Gdiplus::FontFamily display_family(L"Segoe UI Variable Display");
        Gdiplus::FontFamily text_family(L"Segoe UI Variable Text");
        Gdiplus::FontFamily segoe_family(L"Segoe UI");
        const Gdiplus::FontFamily* primary_family = display_family.IsAvailable()
                                                        ? &display_family
                                                        : (segoe_family.IsAvailable()
                                                               ? &segoe_family
                                                               : Gdiplus::FontFamily::GenericSansSerif());
        const Gdiplus::FontFamily* secondary_family = text_family.IsAvailable()
                                                          ? &text_family
                                                          : primary_family;

        const std::wstring primary_w = utf8_to_wide(frame.primary_line);
        const std::wstring secondary_w = utf8_to_wide(frame.secondary_line);
        const bool has_secondary = !secondary_w.empty();
        const bool show_prog = frame.show_progress_bar && !primary_w.empty();

        const float pad_x = (34.0f + 12.0f) * dpi_scale;
        const float text_w = std::max(40.0f, w - pad_x * 2.0f);
        const float primary_em_px = frame.font_size_pt * (dpi / 72.0f);
        const float secondary_em_px = primary_em_px * 0.68f;

        const float primary_h = primary_em_px * 1.32f;
        const float secondary_h = has_secondary ? (secondary_em_px * 1.34f) : 0.0f;
        const float line_gap = has_secondary ? (4.5f * dpi_scale) : 0.0f;
        const float content_h = primary_h + line_gap + secondary_h;

        // Vertically center the paired lyric block cleanly inside the capsule, reserving calm bottom breathing room for the hairline.
        const float top_reserve = frame.click_through_locked ? 0.0f : (5.0f * dpi_scale);
        const float bot_reserve = show_prog ? (6.0f * dpi_scale) : 0.0f;
        const float usable_h = std::max(content_h, pill_rect.Height - top_reserve - bot_reserve);
        const float start_y = pill_rect.Y + top_reserve + std::max(8.0f * dpi_scale, (usable_h - content_h) * 0.5f);
        const float secondary_y = start_y + primary_h + line_gap;

        const Gdiplus::RectF primary_rect(pad_x, start_y, text_w, primary_h);
        const Gdiplus::RectF secondary_rect(pad_x, secondary_y, text_w, secondary_h);

        // 3. Active lyric line: crisp pure white with subtle depth shadow (no dark box behind Arabic script).
        const bool primary_rtl = contains_rtl_script(frame.primary_line);
        const bool secondary_rtl = contains_rtl_script(frame.secondary_line);
        const Gdiplus::FontFamily* rtl_family = segoe_family.IsAvailable() ? &segoe_family : primary_family;
        const bool pure_floating_mode = !draw_pill;

        draw_clean_lyric_line(
            g,
            primary_w,
            primary_rtl,
            *(primary_rtl ? rtl_family : primary_family),
            Gdiplus::FontStyleBold,
            primary_em_px,
            primary_rect,
            make_color(252, 255, 255, 255),
            pure_floating_mode,
            dpi_scale);

        // 4. Upcoming lyric line paired cleanly right below active line (natural Apple Music hierarchy).
        if (has_secondary) {
            draw_clean_lyric_line(
                g,
                secondary_w,
                secondary_rtl,
                *(secondary_rtl ? rtl_family : secondary_family),
                Gdiplus::FontStyleRegular,
                secondary_em_px,
                secondary_rect,
                make_color(148, 224, 228, 240),
                pure_floating_mode,
                dpi_scale);
        }

        // 5. Sleek razor-thin inset progress hairline tucked neatly at the bottom of the capsule
        //    (never wedged between the two lyric lines!).
        if (show_prog) {
            const float bar_w = std::clamp(text_w * 0.28f, 72.0f * dpi_scale, 168.0f * dpi_scale);
            const float bar_h = 2.0f * dpi_scale;
            const float bar_x = (w - bar_w) * 0.5f;
            const float progress_y = draw_pill
                                         ? (pill_rect.GetBottom() - 8.5f * dpi_scale)
                                         : (secondary_y + secondary_h + 6.0f * dpi_scale);
            const Gdiplus::RectF track_rect(bar_x, progress_y, bar_w, bar_h);

            Gdiplus::GraphicsPath track_path;
            add_rounded_rect_path(track_path, track_rect, bar_h * 0.5f);
            Gdiplus::SolidBrush track_brush(make_color(24, 255, 255, 255));
            g.FillPath(&track_brush, &track_path);

            const float clamped_prog = static_cast<float>(std::clamp(frame.line_progress, 0.0, 1.0));
            const float fill_w = std::max(bar_h, bar_w * clamped_prog);
            if (clamped_prog > 0.005f) {
                const float fill_x = primary_rtl ? (bar_x + bar_w - fill_w) : bar_x;
                const Gdiplus::RectF fill_rect(fill_x, progress_y, fill_w, bar_h);
                Gdiplus::GraphicsPath fill_path;
                add_rounded_rect_path(fill_path, fill_rect, bar_h * 0.5f);
                Gdiplus::LinearGradientBrush prog_brush(
                    fill_rect,
                    make_color(195, accent.r, accent.g, accent.b),
                    make_color(245,
                               static_cast<std::uint8_t>(std::min(255, static_cast<int>(accent.r) + 28)),
                               static_cast<std::uint8_t>(std::min(255, static_cast<int>(accent.g) + 28)),
                               static_cast<std::uint8_t>(std::min(255, static_cast<int>(accent.b) + 28))),
                    Gdiplus::LinearGradientModeHorizontal);
                g.FillPath(&prog_brush, &fill_path);
            }
        }

        g.Flush(Gdiplus::FlushIntentionSync);
    }

    POINT src_pt{0, 0};
    SIZE win_size{frame.width, frame.height};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.BlendFlags = 0;
    blend.SourceConstantAlpha = static_cast<BYTE>(
        std::clamp(std::lround(frame.opacity * 255.0f), 0L, 255L));
    blend.AlphaFormat = AC_SRC_ALPHA;

    const BOOL updated = UpdateLayeredWindow(
        hwnd,
        screen_dc,
        nullptr,
        &win_size,
        mem_dc,
        &src_pt,
        0,
        &blend,
        ULW_ALPHA);

    SelectObject(mem_dc, old_bmp);
    DeleteObject(dib);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    return updated != FALSE;
}

} // namespace

// ============================================================================
// Public Free Functions
// ============================================================================

std::filesystem::path default_desktop_lyrics_data_dir() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetEnvironmentVariableW(
        L"USERPROFILE",
        buf,
        static_cast<DWORD>(std::size(buf)));
    if (len > 0U && len < static_cast<DWORD>(std::size(buf))) {
        return std::filesystem::path(buf) / L".betteram";
    }
    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec) {
        return cwd / L".betteram";
    }
    return std::filesystem::path(L".betteram");
}

std::string_view desktop_lyrics_anchor_to_string(DesktopLyricsAnchor anchor) noexcept {
    switch (anchor) {
        case DesktopLyricsAnchor::BottomCenter: return "bottom_center";
        case DesktopLyricsAnchor::TopCenter:    return "top_center";
        case DesktopLyricsAnchor::TopLeft:      return "top_left";
        case DesktopLyricsAnchor::TopRight:     return "top_right";
        case DesktopLyricsAnchor::MiddleLeft:   return "middle_left";
        case DesktopLyricsAnchor::MiddleCenter: return "middle_center";
        case DesktopLyricsAnchor::MiddleRight:  return "middle_right";
        case DesktopLyricsAnchor::BottomLeft:   return "bottom_left";
        case DesktopLyricsAnchor::BottomRight:  return "bottom_right";
        case DesktopLyricsAnchor::Custom:       return "custom";
    }
    return "bottom_center";
}

DesktopLyricsAnchor parse_desktop_lyrics_anchor(std::string_view name) noexcept {
    const std::string norm = normalize_key_segment(name);
    if (norm == "top_center" || norm == "top") return DesktopLyricsAnchor::TopCenter;
    if (norm == "top_left") return DesktopLyricsAnchor::TopLeft;
    if (norm == "top_right") return DesktopLyricsAnchor::TopRight;
    if (norm == "middle_left" || norm == "left") return DesktopLyricsAnchor::MiddleLeft;
    if (norm == "middle_center" || norm == "center") return DesktopLyricsAnchor::MiddleCenter;
    if (norm == "middle_right" || norm == "right") return DesktopLyricsAnchor::MiddleRight;
    if (norm == "bottom_left") return DesktopLyricsAnchor::BottomLeft;
    if (norm == "bottom_right") return DesktopLyricsAnchor::BottomRight;
    if (norm == "custom") return DesktopLyricsAnchor::Custom;
    return DesktopLyricsAnchor::BottomCenter;
}

std::vector<DesktopLyricsMonitorInfo> enumerate_desktop_lyrics_monitors() {
    struct RawMon {
        bool is_primary{false};
        int mon_left{0};
        int mon_top{0};
        int mon_w{0};
        int mon_h{0};
        int work_left{0};
        int work_top{0};
        int work_right{0};
        int work_bottom{0};
    };
    std::vector<RawMon> raw;
    auto enum_cb = [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* list = reinterpret_cast<std::vector<RawMon>*>(lp);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi)) {
            RawMon m{};
            m.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            m.mon_left = static_cast<int>(mi.rcMonitor.left);
            m.mon_top = static_cast<int>(mi.rcMonitor.top);
            m.mon_w = std::max(1, static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left));
            m.mon_h = std::max(1, static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top));
            m.work_left = static_cast<int>(mi.rcWork.left);
            m.work_top = static_cast<int>(mi.rcWork.top);
            m.work_right = static_cast<int>(mi.rcWork.right);
            m.work_bottom = static_cast<int>(mi.rcWork.bottom);
            list->push_back(m);
        }
        return TRUE;
    };
    EnumDisplayMonitors(nullptr, nullptr, enum_cb, reinterpret_cast<LPARAM>(&raw));

    // Deterministic order: Primary monitor is always Monitor 1 (index 0), followed by
    // secondary/tertiary monitors sorted left-to-right, then top-to-bottom.
    std::sort(raw.begin(), raw.end(), [](const RawMon& a, const RawMon& b) noexcept {
        if (a.is_primary != b.is_primary) return a.is_primary;
        if (a.mon_left != b.mon_left) return a.mon_left < b.mon_left;
        return a.mon_top < b.mon_top;
    });

    std::vector<DesktopLyricsMonitorInfo> out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        DesktopLyricsMonitorInfo info{};
        info.index = static_cast<int>(i);
        info.is_primary = raw[i].is_primary;
        info.work_left = raw[i].work_left;
        info.work_top = raw[i].work_top;
        info.work_right = raw[i].work_right;
        info.work_bottom = raw[i].work_bottom;
        info.label = "Monitor " + std::to_string(i + 1U) +
                     (info.is_primary ? " (Primary)" : "") +
                     " \xC2\xB7 " + std::to_string(raw[i].mon_w) +
                     "\xC3\x97" + std::to_string(raw[i].mon_h);
        out.push_back(std::move(info));
    }

    if (out.empty()) {
        RECT work{};
        if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
            work.left = 0;
            work.top = 0;
            work.right = GetSystemMetrics(SM_CXSCREEN);
            work.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
        DesktopLyricsMonitorInfo fallback{};
        fallback.index = 0;
        fallback.is_primary = true;
        fallback.work_left = static_cast<int>(work.left);
        fallback.work_top = static_cast<int>(work.top);
        fallback.work_right = static_cast<int>(work.right);
        fallback.work_bottom = static_cast<int>(work.bottom);
        fallback.label = "Monitor 1 (Primary)";
        out.push_back(std::move(fallback));
    }
    return out;
}

std::pair<int, int> compute_anchored_overlay_point(
    DesktopLyricsAnchor anchor,
    const DesktopLyricsMonitorInfo& monitor,
    int win_w,
    int win_h,
    int custom_x,
    int custom_y) noexcept {
    constexpr int kEdgeMarginX = 28;
    constexpr int kEdgeMarginTop = 28;
    constexpr int kEdgeMarginBottom = 92; // Sits cleanly above Apple Music's Floating Pill Playbar

    if (anchor == DesktopLyricsAnchor::Custom && !(custom_x == -1 && custom_y == -1)) {
        return {custom_x, custom_y};
    }

    const int work_w = std::max(1, monitor.work_right - monitor.work_left);
    const int work_h = std::max(1, monitor.work_bottom - monitor.work_top);

    const int x_left = monitor.work_left + kEdgeMarginX;
    const int x_center = monitor.work_left + (work_w - win_w) / 2;
    const int x_right = std::max(monitor.work_left, monitor.work_right - win_w - kEdgeMarginX);

    const int y_top = monitor.work_top + kEdgeMarginTop;
    const int y_mid = monitor.work_top + (work_h - win_h) / 2;
    const int y_bot = std::max(monitor.work_top, monitor.work_bottom - win_h - kEdgeMarginBottom);

    switch (anchor) {
        case DesktopLyricsAnchor::TopLeft:      return {x_left, y_top};
        case DesktopLyricsAnchor::TopCenter:    return {x_center, y_top};
        case DesktopLyricsAnchor::TopRight:     return {x_right, y_top};
        case DesktopLyricsAnchor::MiddleLeft:   return {x_left, y_mid};
        case DesktopLyricsAnchor::MiddleCenter: return {x_center, y_mid};
        case DesktopLyricsAnchor::MiddleRight:  return {x_right, y_mid};
        case DesktopLyricsAnchor::BottomLeft:   return {x_left, y_bot};
        case DesktopLyricsAnchor::BottomRight:  return {x_right, y_bot};
        case DesktopLyricsAnchor::BottomCenter:
        case DesktopLyricsAnchor::Custom:
        default:
            return {x_center, y_bot};
    }
}

bool contains_rtl_script(std::string_view utf8) noexcept {
    std::size_t i = 0U;
    while (i < utf8.size()) {
        const auto b0 = static_cast<unsigned char>(utf8[i]);
        std::uint32_t cp = 0U;
        if (b0 < 0x80U) {
            ++i;
            continue;
        }
        if ((b0 & 0xE0U) == 0xC0U && i + 1U < utf8.size()) {
            const auto b1 = static_cast<unsigned char>(utf8[i + 1U]);
            cp = ((b0 & 0x1FU) << 6U) | (b1 & 0x3FU);
            i += 2U;
        } else if ((b0 & 0xF0U) == 0xE0U && i + 2U < utf8.size()) {
            const auto b1 = static_cast<unsigned char>(utf8[i + 1U]);
            const auto b2 = static_cast<unsigned char>(utf8[i + 2U]);
            cp = ((b0 & 0x0FU) << 12U) | ((b1 & 0x3FU) << 6U) | (b2 & 0x3FU);
            i += 3U;
        } else if ((b0 & 0xF8U) == 0xF0U && i + 3U < utf8.size()) {
            const auto b1 = static_cast<unsigned char>(utf8[i + 1U]);
            const auto b2 = static_cast<unsigned char>(utf8[i + 2U]);
            const auto b3 = static_cast<unsigned char>(utf8[i + 3U]);
            cp = ((b0 & 0x07U) << 18U) | ((b1 & 0x3FU) << 12U) | ((b2 & 0x3FU) << 6U) | (b3 & 0x3FU);
            i += 4U;
        } else {
            ++i;
            continue;
        }

        if ((cp >= 0x0590U && cp <= 0x05FFU) || // Hebrew
            (cp >= 0x0600U && cp <= 0x06FFU) || // Arabic
            (cp >= 0x0700U && cp <= 0x077FU) || // Syriac + Arabic Supplement
            (cp >= 0x08A0U && cp <= 0x08FFU) || // Arabic Extended-A
            (cp >= 0xFB50U && cp <= 0xFDFFU) || // Arabic Presentation Forms-A
            (cp >= 0xFE70U && cp <= 0xFEFFU)) { // Arabic Presentation Forms-B
            return true;
        }
    }
    return false;
}

ParsedSyncedLyrics parse_plain_lyrics_text(std::string_view plain_text, std::string_view source) {
    ParsedSyncedLyrics plain{};
    if (plain_text.empty()) {
        return plain;
    }
    if (plain_text.size() >= 3U &&
        static_cast<unsigned char>(plain_text[0]) == 0xEFU &&
        static_cast<unsigned char>(plain_text[1]) == 0xBBU &&
        static_cast<unsigned char>(plain_text[2]) == 0xBFU) {
        plain_text.remove_prefix(3U);
    }

    std::size_t pos = 0U;
    while (pos <= plain_text.size()) {
        std::size_t next = plain_text.find('\n', pos);
        if (next == std::string_view::npos) {
            next = plain_text.size();
        }
        std::string cleaned = trim_ascii_ws(plain_text.substr(pos, next - pos));
        if (!cleaned.empty()) {
            plain.lines.push_back(SyncedLyricLine{0.0, std::move(cleaned)});
        }
        if (next == plain_text.size()) {
            break;
        }
        pos = next + 1U;
    }
    if (!plain.lines.empty()) {
        plain.synced = false;
        plain.source = std::string(source);
    }
    return plain;
}

ParsedSyncedLyrics parse_ttml_lyrics(std::string_view ttml_xml) {
    ParsedSyncedLyrics result{};
    if (ttml_xml.empty()) {
        return result;
    }
    if (ttml_xml.size() >= 3U &&
        static_cast<unsigned char>(ttml_xml[0]) == 0xEFU &&
        static_cast<unsigned char>(ttml_xml[1]) == 0xBBU &&
        static_cast<unsigned char>(ttml_xml[2]) == 0xBFU) {
        ttml_xml.remove_prefix(3U);
    }

    // Parse optional <body dur="..."> for song duration metadata.
    for (std::size_t p = 0U; p < ttml_xml.size(); ++p) {
        const std::size_t lt = ttml_xml.find('<', p);
        if (lt == std::string_view::npos) break;
        const std::size_t gt = ttml_xml.find('>', lt + 1U);
        if (gt == std::string_view::npos) break;
        const std::string_view tag = ttml_xml.substr(lt + 1U, gt - lt - 1U);
        if (tag.size() >= 4U && iequals_ascii(tag.substr(0U, 4U), "body") &&
            (tag.size() == 4U || is_ascii_space(tag[4]))) {
            const std::string dur_attr = extract_xml_attr(tag.substr(4U), "dur");
            double d = 0.0;
            if (!dur_attr.empty() && parse_ttml_time_sec(dur_attr, d)) {
                result.duration_sec = d;
            }
            break;
        }
        p = gt;
    }

    // Walk all <p ...>...</p> lyric line elements.
    std::size_t pos = 0U;
    bool any_timed = false;
    while (pos < ttml_xml.size()) {
        const std::size_t lt = ttml_xml.find('<', pos);
        if (lt == std::string_view::npos) break;
        const std::size_t gt = ttml_xml.find('>', lt + 1U);
        if (gt == std::string_view::npos) break;

        const std::string_view open_tag = ttml_xml.substr(lt + 1U, gt - lt - 1U);
        pos = gt + 1U;

        // Match `<p>` or `<p ...>` (never `<param`, `<pre`, `</p>`).
        if (open_tag.empty() || to_ascii_lower(open_tag[0]) != 'p') {
            continue;
        }
        if (open_tag.size() > 1U && !is_ascii_space(open_tag[1]) && open_tag[1] != '/') {
            continue;
        }
        if (!open_tag.empty() && open_tag.back() == '/') {
            continue; // self-closing empty <p/>
        }

        // Find matching </p>
        std::size_t close_p = std::string_view::npos;
        std::size_t scan = pos;
        while (scan < ttml_xml.size()) {
            const std::size_t clt = ttml_xml.find("</", scan);
            if (clt == std::string_view::npos) break;
            const std::size_t cgt = ttml_xml.find('>', clt + 2U);
            if (cgt == std::string_view::npos) break;
            const std::string_view cname = trim_ascii_ws(ttml_xml.substr(clt + 2U, cgt - clt - 2U));
            if (iequals_ascii(cname, "p")) {
                close_p = clt;
                pos = cgt + 1U;
                break;
            }
            scan = cgt + 1U;
        }
        if (close_p == std::string_view::npos) {
            break;
        }

        const std::string begin_attr = extract_xml_attr(open_tag.substr(1U), "begin");
        double begin_sec = 0.0;
        const bool has_begin = !begin_attr.empty() && parse_ttml_time_sec(begin_attr, begin_sec);

        // Extract visible text inside <p>...</p>, skipping x-roman and x-translation spans.
        const std::string_view inner = ttml_xml.substr(gt + 1U, close_p - (gt + 1U));
        std::string raw_text;
        raw_text.reserve(inner.size());
        int skip_depth = 0;
        std::size_t k = 0U;
        while (k < inner.size()) {
            if (inner[k] != '<') {
                const std::size_t next_lt = inner.find('<', k);
                const std::size_t end_k = (next_lt == std::string_view::npos) ? inner.size() : next_lt;
                if (skip_depth == 0) {
                    raw_text.append(inner.substr(k, end_k - k));
                }
                k = end_k;
                continue;
            }
            const std::size_t end_tag = inner.find('>', k + 1U);
            if (end_tag == std::string_view::npos) break;
            const std::string_view subtag = inner.substr(k + 1U, end_tag - k - 1U);
            k = end_tag + 1U;

            if (!subtag.empty() && subtag[0] == '/') {
                if (skip_depth > 0) {
                    --skip_depth;
                }
                continue;
            }
            const bool self_closing = !subtag.empty() && subtag.back() == '/';
            // Turn <br/> into a space.
            if (subtag.size() >= 2U && iequals_ascii(subtag.substr(0U, 2U), "br") &&
                (subtag.size() == 2U || subtag[2] == '/' || is_ascii_space(subtag[2]))) {
                if (skip_depth == 0) {
                    raw_text.push_back(' ');
                }
                continue;
            }
            if (!self_closing) {
                if (skip_depth > 0) {
                    ++skip_depth;
                } else {
                    const std::string role = extract_xml_attr(subtag, "ttm:role");
                    if (iequals_ascii(role, "x-roman") || iequals_ascii(role, "x-translation")) {
                        skip_depth = 1;
                    }
                }
            }
        }

        const std::string decoded = decode_xml_entities(raw_text);
        // Collapse ASCII whitespace runs cleanly without disturbing UTF-8 multibyte chars.
        std::string collapsed;
        collapsed.reserve(decoded.size());
        bool prev_sp = true;
        for (const char c : decoded) {
            if (is_ascii_space(c)) {
                if (!prev_sp) {
                    collapsed.push_back(' ');
                    prev_sp = true;
                }
            } else {
                collapsed.push_back(c);
                prev_sp = false;
            }
        }
        if (!collapsed.empty() && collapsed.back() == ' ') {
            collapsed.pop_back();
        }
        if (collapsed.empty()) {
            continue;
        }
        if (has_begin) {
            any_timed = true;
            result.lines.push_back(SyncedLyricLine{begin_sec, std::move(collapsed)});
        } else {
            result.lines.push_back(SyncedLyricLine{0.0, std::move(collapsed)});
        }
    }

    if (!result.lines.empty()) {
        if (any_timed) {
            std::stable_sort(
                result.lines.begin(),
                result.lines.end(),
                [](const SyncedLyricLine& a, const SyncedLyricLine& b) noexcept {
                    return a.time_sec < b.time_sec;
                });
            result.synced = true;
            result.source = "Apple Music TTML";
        } else {
            result.synced = false;
            result.source = "Apple Music";
        }
    }
    return result;
}

ParsedSyncedLyrics parse_lrc_text(std::string_view lrc_text) {
    ParsedSyncedLyrics result{};
    if (lrc_text.empty()) {
        return result;
    }

    // Strip optional UTF-8 BOM.
    if (lrc_text.size() >= 3U &&
        static_cast<unsigned char>(lrc_text[0]) == 0xEFU &&
        static_cast<unsigned char>(lrc_text[1]) == 0xBBU &&
        static_cast<unsigned char>(lrc_text[2]) == 0xBFU) {
        lrc_text.remove_prefix(3U);
    }

    double lrc_offset_sec = 0.0;
    std::size_t cursor = 0;
    while (cursor <= lrc_text.size()) {
        std::size_t line_end = cursor;
        while (line_end < lrc_text.size() && lrc_text[line_end] != '\n' && lrc_text[line_end] != '\r') {
            ++line_end;
        }

        std::string_view line = lrc_text.substr(cursor, line_end - cursor);

        // Advance past \r\n, \n, or \r.
        if (line_end < lrc_text.size()) {
            if (lrc_text[line_end] == '\r' && line_end + 1U < lrc_text.size() && lrc_text[line_end + 1U] == '\n') {
                cursor = line_end + 2U;
            } else {
                cursor = line_end + 1U;
            }
        } else {
            cursor = lrc_text.size() + 1U;
        }

        // Trim leading spaces before scanning bracket tags.
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            line.remove_prefix(1U);
        }
        if (line.empty()) {
            continue;
        }

        std::vector<double> timestamps;
        std::size_t pos = 0;
        while (pos < line.size()) {
            while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
                ++pos;
            }
            if (pos >= line.size() || line[pos] != '[') {
                break;
            }
            const std::size_t close = line.find(']', pos + 1U);
            if (close == std::string_view::npos) {
                break;
            }

            const std::string_view inner = line.substr(pos + 1U, close - (pos + 1U));
            double ts = 0.0;
            if (parse_lrc_timestamp_body(inner, ts)) {
                timestamps.push_back(ts);
                pos = close + 1U;
            } else if (is_lrc_metadata_tag_body(inner)) {
                double parsed_off = 0.0;
                if (parse_lrc_offset_tag_sec(inner, parsed_off)) {
                    lrc_offset_sec = parsed_off;
                }
                pos = close + 1U;
            } else {
                // Non-tag bracketed lyric text (e.g. "[Chorus]") begins here.
                break;
            }
        }

        if (timestamps.empty()) {
            continue;
        }

        const std::string cleaned_text = trim_ascii_ws(line.substr(pos));
        if (cleaned_text.empty()) {
            continue;
        }

        for (const double ts : timestamps) {
            const double adjusted_ts = std::max(0.0, ts - lrc_offset_sec);
            result.lines.push_back(SyncedLyricLine{adjusted_ts, cleaned_text});
        }
    }

    if (!result.lines.empty()) {
        std::stable_sort(
            result.lines.begin(),
            result.lines.end(),
            [](const SyncedLyricLine& a, const SyncedLyricLine& b) noexcept {
                return a.time_sec < b.time_sec;
            });
        result.synced = true;
        result.source = "lrc";
    }
    return result;
}

ActiveLyricPair resolve_active_lyric_line(
    const ParsedSyncedLyrics& lyrics,
    double position_sec,
    double duration_sec) {
    ActiveLyricPair out{};
    if (lyrics.lines.empty()) {
        return out;
    }

    if (!std::isfinite(position_sec) || position_sec < 0.0) {
        position_sec = 0.0;
    }

    if (!lyrics.synced) {
        out.has_lyrics = true;
        if (std::isfinite(duration_sec) && duration_sec > 5.0 && lyrics.lines.size() > 1U) {
            const double intro = std::clamp(duration_sec * 0.05, 2.0, 12.0);
            const double outro = std::clamp(duration_sec * 0.04, 2.0, 10.0);
            const double active_span = std::max(1.0, duration_sec - intro - outro);

            if (position_sec < intro) {
                out.current_line.clear();
                out.next_line = lyrics.lines[0].text;
                out.line_progress = 0.0;
                return out;
            }

            double total_weight = 0.0;
            for (const auto& ln : lyrics.lines) {
                total_weight += std::clamp(static_cast<double>(ln.text.size()), 14.0, 72.0);
            }
            if (total_weight <= 0.0) {
                total_weight = static_cast<double>(lyrics.lines.size()) * 24.0;
            }

            const double frac = std::clamp((position_sec - intro) / active_span, 0.0, 0.999999);
            const double target_w = frac * total_weight;
            double acc = 0.0;
            std::size_t idx = lyrics.lines.size() - 1U;
            double line_prog = 1.0;
            for (std::size_t i = 0; i < lyrics.lines.size(); ++i) {
                const double w = std::clamp(static_cast<double>(lyrics.lines[i].text.size()), 14.0, 72.0);
                if (acc + w > target_w || i + 1U == lyrics.lines.size()) {
                    idx = i;
                    line_prog = (w > 1e-6) ? std::clamp((target_w - acc) / w, 0.0, 1.0) : 1.0;
                    break;
                }
                acc += w;
            }

            out.current_line = lyrics.lines[idx].text;
            if (idx + 1U < lyrics.lines.size()) {
                out.next_line = lyrics.lines[idx + 1U].text;
            }
            out.line_progress = line_prog;
            return out;
        }

        out.current_line = lyrics.lines[0].text;
        if (lyrics.lines.size() > 1U) {
            out.next_line = lyrics.lines[1].text;
        }
        out.line_progress = 0.0;
        return out;
    }

    const auto it = std::upper_bound(
        lyrics.lines.begin(),
        lyrics.lines.end(),
        position_sec,
        [](double pos, const SyncedLyricLine& line) noexcept {
            return pos < line.time_sec;
        });

    out.has_lyrics = true;

    // Before first timestamped line: upcoming line is lines[0].
    if (it == lyrics.lines.begin()) {
        out.current_line.clear();
        out.next_line = lyrics.lines[0].text;
        out.line_progress = 0.0;
        return out;
    }

    const std::size_t idx = static_cast<std::size_t>(std::distance(lyrics.lines.begin(), it) - 1);
    out.current_line = lyrics.lines[idx].text;

    if (idx + 1U < lyrics.lines.size()) {
        out.next_line = lyrics.lines[idx + 1U].text;
        const double span = lyrics.lines[idx + 1U].time_sec - lyrics.lines[idx].time_sec;
        if (span > 1e-6) {
            out.line_progress = std::clamp((position_sec - lyrics.lines[idx].time_sec) / span, 0.0, 1.0);
        } else {
            out.line_progress = 1.0;
        }
    } else {
        out.next_line.clear();
        const double elapsed = std::max(0.0, position_sec - lyrics.lines[idx].time_sec);
        out.line_progress = std::clamp(elapsed / kLastLineFallbackDurationSec, 0.0, 1.0);
    }

    return out;
}

std::string build_lrclib_url(
    std::string_view track,
    std::string_view artist,
    std::string_view album,
    double duration_sec) {
    const std::string t = trim_ascii_ws(track);
    const std::string a = trim_ascii_ws(artist);
    const std::string al = trim_ascii_ws(album);

    std::string url = "https://lrclib.net/api/get?track_name=";
    url.append(url_encode_utf8(t));
    url.append("&artist_name=");
    url.append(url_encode_utf8(a));
    if (!al.empty()) {
        url.append("&album_name=");
        url.append(url_encode_utf8(al));
    }
    if (std::isfinite(duration_sec) && duration_sec > 0.0) {
        const auto rounded_sec = static_cast<long long>(std::llround(duration_sec));
        if (rounded_sec > 0) {
            url.append("&duration=");
            url.append(std::to_string(rounded_sec));
        }
    }
    return url;
}

std::string build_lrclib_search_url(std::string_view track, std::string_view artist) {
    const std::string a = trim_ascii_ws(artist);
    const std::string t = trim_ascii_ws(track);
    std::string q;
    if (!a.empty() && !t.empty()) {
        q = a + " " + t;
    } else if (!t.empty()) {
        q = t;
    } else {
        q = a;
    }
    return "https://lrclib.net/api/search?q=" + url_encode_utf8(q);
}

std::optional<ParsedSyncedLyrics> parse_lrclib_json(
    std::string_view json_body,
    double target_duration_sec,
    std::string_view expected_artist,
    std::string_view expected_title) {
    if (json_body.empty()) {
        return std::nullopt;
    }

    const nlohmann::json doc = nlohmann::json::parse(json_body, nullptr, false);
    if (doc.is_discarded()) {
        return std::nullopt;
    }

    if (doc.is_object()) {
        return extract_lrclib_object(doc);
    }

    if (doc.is_array()) {
        // Score every candidate by duration proximity + artist/title alignment so Arabic & international
        // tracks with 10-20 conflicting community uploads never pick a radio edit or wrong artist.
        std::optional<ParsedSyncedLyrics> best_synced;
        double best_synced_score = std::numeric_limits<double>::infinity();
        std::optional<ParsedSyncedLyrics> best_plain;
        double best_plain_score = std::numeric_limits<double>::infinity();
        const bool have_target_dur = std::isfinite(target_duration_sec) && target_duration_sec > 5.0;

        for (const auto& entry : doc) {
            auto candidate = extract_lrclib_object(entry);
            if (!candidate.has_value()) {
                continue;
            }

            double score = 0.0;
            if (have_target_dur) {
                double dur_diff = 18.0;
                if (candidate->duration_sec > 5.0) {
                    dur_diff = std::abs(candidate->duration_sec - target_duration_sec);
                } else if (candidate->synced && !candidate->lines.empty()) {
                    // Fallback sanity check against last timestamp when duration field is missing
                    const double last_ts = candidate->lines.back().time_sec;
                    if (last_ts > target_duration_sec + 12.0) {
                        dur_diff = last_ts - target_duration_sec;
                    }
                }
                score += dur_diff;
            }

            if (entry.is_object()) {
                if (!expected_artist.empty()) {
                    if (const auto a_it = entry.find("artistName"); a_it != entry.end() && a_it->is_string()) {
                        if (!tokens_overlap(expected_artist, a_it->get_ref<const std::string&>())) {
                            score += 35.0;
                        }
                    }
                }
                if (!expected_title.empty()) {
                    if (const auto t_it = entry.find("trackName"); t_it != entry.end() && t_it->is_string()) {
                        if (!tokens_overlap(expected_title, t_it->get_ref<const std::string&>())) {
                            score += 45.0;
                        }
                    }
                }
            }

            if (candidate->synced) {
                if (!have_target_dur && expected_artist.empty() && expected_title.empty()) {
                    return candidate;
                }
                if (!best_synced.has_value() || score + 0.05 < best_synced_score) {
                    best_synced = std::move(candidate);
                    best_synced_score = score;
                    if (have_target_dur && best_synced_score <= 0.35) {
                        return best_synced;
                    }
                }
            } else {
                if (!best_plain.has_value() || score + 0.05 < best_plain_score) {
                    best_plain = std::move(candidate);
                    best_plain_score = score;
                }
            }
        }
        // Reject wildly mismatched synced results (e.g. completely wrong song/artist) if a better plain match exists.
        if (best_synced.has_value() && (!best_plain.has_value() || best_synced_score <= 30.0)) {
            return best_synced;
        }
        return best_plain.has_value() ? best_plain : best_synced;
    }

    return std::nullopt;
}

std::string make_lyrics_cache_key(
    std::string_view artist,
    std::string_view title,
    std::string_view album) {
    const std::string a = normalize_key_segment(artist);
    const std::string t = normalize_key_segment(title);
    const std::string al = normalize_key_segment(album);
    if (!al.empty()) {
        return a + "|" + t + "|" + al;
    }
    return a + "|" + t;
}

std::string_view desktop_lyrics_width_mode_to_string(DesktopLyricsWidthMode mode) noexcept {
    switch (mode) {
        case DesktopLyricsWidthMode::Auto:     return "auto";
        case DesktopLyricsWidthMode::Compact:  return "compact";
        case DesktopLyricsWidthMode::Balanced: return "balanced";
        case DesktopLyricsWidthMode::Wide:     return "wide";
    }
    return "auto";
}

DesktopLyricsWidthMode parse_desktop_lyrics_width_mode(std::string_view name) noexcept {
    const std::string lower = normalize_key_segment(name);
    if (lower == "compact")  return DesktopLyricsWidthMode::Compact;
    if (lower == "balanced") return DesktopLyricsWidthMode::Balanced;
    if (lower == "wide")     return DesktopLyricsWidthMode::Wide;
    return DesktopLyricsWidthMode::Auto;
}

int resolve_auto_lyrics_tier_width(
    float measured_content_px,
    float pad_total_px,
    float dpi_scale,
    int prev_tier_width) noexcept {
    const float safe_scale = std::clamp(dpi_scale, 0.75f, 3.0f);
    const int tier_compact  = std::clamp(static_cast<int>(std::lround(500.0f * safe_scale)), kMinOverlayWidth, kMaxOverlayWidth);
    const int tier_balanced = std::clamp(static_cast<int>(std::lround(680.0f * safe_scale)), kMinOverlayWidth, kMaxOverlayWidth);
    const int tier_wide     = std::clamp(static_cast<int>(std::lround(960.0f * safe_scale)), kMinOverlayWidth, kMaxOverlayWidth);
    const int tier_ultra    = std::clamp(static_cast<int>(std::lround(1160.0f * safe_scale)), kMinOverlayWidth, kMaxOverlayWidth);

    const float needed = std::max(0.0f, measured_content_px) + std::max(0.0f, pad_total_px);
    const float upshift_guard = 12.0f * safe_scale;

    int raw_tier = tier_compact;
    if (needed <= static_cast<float>(tier_compact) - upshift_guard) {
        raw_tier = tier_compact;
    } else if (needed <= static_cast<float>(tier_balanced) - upshift_guard) {
        raw_tier = tier_balanced;
    } else if (needed <= static_cast<float>(tier_wide) - upshift_guard) {
        raw_tier = tier_wide;
    } else {
        const int stretched = ((static_cast<int>(std::ceil(needed)) + 23) / 24) * 24;
        raw_tier = std::clamp(stretched, tier_wide, tier_ultra);
    }

    // Shrink hysteresis: expand upward immediately, but only shrink down if the line is comfortably
    // narrower than the lower tier so alternating line lengths never cause jittery flickering.
    if (prev_tier_width > 0 && raw_tier < prev_tier_width) {
        const float shrink_margin = 48.0f * safe_scale;
        if (needed > static_cast<float>(raw_tier) - shrink_margin) {
            return prev_tier_width;
        }
    }
    return raw_tier;
}

std::string serialize_desktop_lyrics_config_json(const DesktopLyricsConfig& raw_cfg) {
    const DesktopLyricsConfig cfg = sanitize_config(raw_cfg);
    nlohmann::json j = {
        {"enabled", cfg.enabled},
        {"click_through_locked", cfg.click_through_locked},
        {"pos_x", cfg.pos_x},
        {"pos_y", cfg.pos_y},
        {"monitor_index", cfg.monitor_index},
        {"anchor", std::string(desktop_lyrics_anchor_to_string(cfg.anchor))},
        {"width_mode", std::string(desktop_lyrics_width_mode_to_string(cfg.width_mode))},
        {"width", cfg.width},
        {"font_size_pt", cfg.font_size_pt},
        {"opacity", cfg.opacity},
        {"accent_rgba", cfg.accent_rgba},
        {"show_backdrop", cfg.show_backdrop},
        {"timing_offset_sec", cfg.timing_offset_sec},
    };
    return j.dump(2);
}

bool deserialize_desktop_lyrics_config_json(
    std::string_view json_text,
    DesktopLyricsConfig& out,
    std::string* error_out) {
    const nlohmann::json j = nlohmann::json::parse(json_text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        if (error_out) {
            *error_out = "Invalid JSON object for desktop_lyrics config";
        }
        return false;
    }

    DesktopLyricsConfig cfg{};
    if (const auto it = j.find("enabled"); it != j.end() && it->is_boolean()) {
        cfg.enabled = it->get<bool>();
    }
    if (const auto it = j.find("click_through_locked"); it != j.end() && it->is_boolean()) {
        cfg.click_through_locked = it->get<bool>();
    }
    if (const auto it = j.find("pos_x"); it != j.end() && it->is_number_integer()) {
        cfg.pos_x = it->get<int>();
    }
    if (const auto it = j.find("pos_y"); it != j.end() && it->is_number_integer()) {
        cfg.pos_y = it->get<int>();
    }
    if (const auto it = j.find("monitor_index"); it != j.end() && it->is_number_integer()) {
        cfg.monitor_index = it->get<int>();
    }
    if (const auto it = j.find("anchor"); it != j.end()) {
        if (it->is_string()) {
            cfg.anchor = parse_desktop_lyrics_anchor(it->get_ref<const std::string&>());
        } else if (it->is_number_integer()) {
            const int v = it->get<int>();
            if (v >= 0 && v <= static_cast<int>(DesktopLyricsAnchor::Custom)) {
                cfg.anchor = static_cast<DesktopLyricsAnchor>(v);
            }
        }
    } else if (!(cfg.pos_x == -1 && cfg.pos_y == -1)) {
        // Legacy desktop_lyrics.json with explicit pos_x/pos_y but no anchor field -> preserve custom drag position.
        cfg.anchor = DesktopLyricsAnchor::Custom;
    }
    if (const auto it = j.find("width_mode"); it != j.end()) {
        if (it->is_string()) {
            cfg.width_mode = parse_desktop_lyrics_width_mode(it->get_ref<const std::string&>());
        } else if (it->is_number_integer()) {
            const int v = it->get<int>();
            if (v >= 0 && v <= static_cast<int>(DesktopLyricsWidthMode::Wide)) {
                cfg.width_mode = static_cast<DesktopLyricsWidthMode>(v);
            }
        }
    }
    if (const auto it = j.find("width"); it != j.end() && it->is_number_integer()) {
        cfg.width = it->get<int>();
    }
    if (const auto it = j.find("font_size_pt"); it != j.end() && it->is_number()) {
        cfg.font_size_pt = it->get<float>();
    }
    if (const auto it = j.find("opacity"); it != j.end() && it->is_number()) {
        cfg.opacity = it->get<float>();
    }
    if (const auto it = j.find("accent_rgba"); it != j.end()) {
        if (it->is_number_unsigned()) {
            cfg.accent_rgba = it->get<std::uint32_t>();
        } else if (it->is_number_integer()) {
            cfg.accent_rgba = static_cast<std::uint32_t>(it->get<std::int64_t>());
        } else if (it->is_string()) {
            std::uint32_t parsed_rgba = cfg.accent_rgba;
            if (parse_hex_rgba(it->get_ref<const std::string&>(), parsed_rgba)) {
                cfg.accent_rgba = parsed_rgba;
            }
        }
    }
    if (const auto it = j.find("show_backdrop"); it != j.end() && it->is_boolean()) {
        cfg.show_backdrop = it->get<bool>();
    }
    if (const auto it = j.find("timing_offset_sec"); it != j.end() && it->is_number()) {
        cfg.timing_offset_sec = it->get<float>();
    }

    out = sanitize_config(cfg);
    return true;
}

// ============================================================================
// DesktopLyricsOverlay UI Window State & Win32 WndProc
// ============================================================================

struct DesktopLyricsOverlay::UiWindowState {
    DesktopLyricsOverlay* owner{nullptr};
    HWND hwnd{nullptr};
    bool in_size_move{false};
    bool is_visible{false};
    bool applied_locked{true};
    int applied_x{-99999};
    int applied_y{-99999};
    int applied_w{0};
    int applied_h{0};
    int custom_center_x{-99999};
    int auto_tier_width{0};
    int shrink_candidate_tier{0};
    bool shrink_pending{false};
    std::chrono::steady_clock::time_point shrink_hold_since{};
    float animated_width{0.0f};
    bool has_animated_width{false};
    std::chrono::steady_clock::time_point last_morph_time{};
    std::string last_render_signature;

    void apply_and_render();
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
};

void DesktopLyricsOverlay::UiWindowState::apply_and_render() {
    if (!hwnd || !owner) {
        return;
    }

    RenderFrameModel model{};
    DesktopLyricsConfig cfg{};
    LineChangeCallback cb_copy;
    std::string emit_cur;
    std::string emit_next;
    bool should_emit_cb = false;
    {
        std::lock_guard<std::mutex> lock(owner->mutex_);
        cfg = owner->config_;

        model.width = cfg.width;
        model.font_size_pt = cfg.font_size_pt;
        model.opacity = cfg.opacity;
        model.accent_rgba = cfg.accent_rgba;
        model.show_backdrop = cfg.show_backdrop;
        model.click_through_locked = cfg.click_through_locked;

        const auto now = std::chrono::steady_clock::now();
        const bool have_native_ttml =
            owner->has_track_ && owner->active_lyrics_.synced &&
            !owner->active_lyrics_.lines.empty() &&
            owner->active_lyrics_.source == "Apple Music TTML";
        const bool have_synced_lrc =
            owner->has_track_ && owner->active_lyrics_.synced && !owner->active_lyrics_.lines.empty();
        // When Apple Music's live Lyrics pane is actively providing official lines, prefer it over
        // community LRCLIB (which can be delayed on Arabic/international tracks), while letting our
        // 60 Hz official Apple Music TTML + CoreMedia clock take top priority!
        const bool live_fresh =
            !have_native_ttml &&
            owner->has_live_override_ &&
            !owner->live_current_line_.empty() &&
            (now - owner->live_override_time_) <= kLiveOverrideTtl;

        // Compute live lyric pair whenever either Desktop Lyrics OR an external consumer (Lyrics Cinema) is active.
        std::string resolved_cur;
        std::string resolved_next;
        double resolved_progress = 0.0;
        bool resolved_synced = false;
        bool resolved_has_lines = false;
        if (cfg.enabled || owner->external_consumer_active_) {
            if (have_native_ttml || (!live_fresh && (have_synced_lrc || (owner->has_track_ && !owner->active_lyrics_.lines.empty())))) {
                double pos_sec = owner->compute_live_position_sec_locked(now);
                if (owner->active_lyrics_.synced) {
                    // Official Apple Music TTML is mastered directly to the CoreMedia clock (0 ms tap lag),
                    // so apply only minimal 1-frame VSync lead (0.04s) + user's per-track fine-tune offset.
                    const double base_lead = (owner->active_lyrics_.source == "Apple Music TTML")
                                                 ? 0.04
                                                 : static_cast<double>(owner->config_.timing_offset_sec);
                    pos_sec += base_lead + owner->active_lyrics_.timing_offset_sec;
                    pos_sec = std::max(0.0, pos_sec);
                }
                const ActiveLyricPair pair =
                    resolve_active_lyric_line(owner->active_lyrics_, pos_sec, owner->duration_sec_);
                resolved_has_lines = true;
                if (pair.current_line.empty()) {
                    resolved_cur = "\xE2\x99\xAA  " + owner->current_title_;
                    if (!owner->current_artist_.empty()) {
                        resolved_cur += " \xC2\xB7 " + owner->current_artist_;
                    }
                    resolved_next = pair.next_line;
                    resolved_synced = false;
                } else {
                    resolved_cur = pair.current_line;
                    resolved_next = pair.next_line;
                    resolved_progress = pair.line_progress;
                    resolved_synced = owner->active_lyrics_.synced ||
                                      (owner->duration_sec_ > 5.0 && owner->active_lyrics_.lines.size() > 1U);
                }
            } else if (live_fresh) {
                resolved_has_lines = true;
                resolved_cur = owner->live_current_line_;
                resolved_next = owner->live_next_line_;
                resolved_synced = false;
            } else if (owner->external_consumer_active_ && owner->has_track_) {
                resolved_cur = owner->current_title_;
                resolved_next = owner->fetch_in_flight_ ? "Loading synced lyrics..." : owner->current_artist_;
            }

            if (owner->external_consumer_active_ && owner->line_change_cb_ && !resolved_cur.empty()) {
                if (resolved_cur != owner->last_emitted_cur_ || resolved_next != owner->last_emitted_next_) {
                    owner->last_emitted_cur_ = resolved_cur;
                    owner->last_emitted_next_ = resolved_next;
                    emit_cur = resolved_cur;
                    emit_next = resolved_next;
                    cb_copy = owner->line_change_cb_;
                    should_emit_cb = true;
                }
            }
        }

        if (!cfg.enabled) {
            model.should_show = false;
        } else if (resolved_has_lines) {
            model.should_show = true;
            model.primary_line = resolved_cur;
            model.secondary_line = resolved_next;
            model.line_progress = resolved_progress;
            model.show_progress_bar = resolved_synced;
        } else if (!cfg.click_through_locked) {
            // Always visible while unlocked so user can drag & position immediately.
            model.should_show = true;
            model.primary_line = owner->fetch_in_flight_
                                     ? "\xE2\x99\xAA  Searching LRCLIB..."
                                     : "Better Apple Music Lyrics";
            model.secondary_line = "Drag anywhere to position \xE2\x80\xA2 Lock click-through when ready";
            model.show_progress_bar = false;
        } else if (owner->fetch_in_flight_ && owner->has_track_) {
            model.should_show = true;
            model.primary_line = "\xE2\x99\xAA  " + owner->current_title_;
            model.secondary_line = "Searching synced lyrics...";
            model.show_progress_bar = false;
        } else {
            model.should_show = false;
        }
    }

    if (should_emit_cb && cb_copy) {
        try {
            cb_copy(std::move(emit_cur), std::move(emit_next));
        } catch (...) {}
    }

    if (!model.should_show) {
        if (is_visible) {
            ShowWindow(hwnd, SW_HIDE);
            is_visible = false;
            has_animated_width = false;
            auto_tier_width = 0;
            shrink_pending = false;
            last_render_signature.clear();
        }
        return;
    }

    const float dpi = query_window_dpi(hwnd);
    const bool has_secondary = !model.secondary_line.empty();
    const auto now_tick = std::chrono::steady_clock::now();

    int desired_width = resolve_overlay_target_width(
        hwnd,
        model.primary_line,
        model.secondary_line,
        model.font_size_pt,
        cfg,
        (cfg.width_mode == DesktopLyricsWidthMode::Auto) ? auto_tier_width : 0);

    // In Auto mode, expand immediately when a longer line arrives, and wait 0.9s before shrinking down
    // so alternating short/long lines feel calm and stable.
    if (cfg.width_mode == DesktopLyricsWidthMode::Auto) {
        if (auto_tier_width <= 0 || desired_width >= auto_tier_width) {
            auto_tier_width = desired_width;
            shrink_pending = false;
        } else {
            if (!shrink_pending || shrink_candidate_tier != desired_width) {
                shrink_pending = true;
                shrink_candidate_tier = desired_width;
                shrink_hold_since = now_tick;
            } else if ((now_tick - shrink_hold_since) >= std::chrono::milliseconds(900)) {
                auto_tier_width = desired_width;
                shrink_pending = false;
            }
            desired_width = auto_tier_width;
        }
    } else {
        auto_tier_width = 0;
        shrink_pending = false;
    }

    // Smooth 60 Hz ease-out morphing (~165 ms to 95%) between widths (snaps cleanly on initial show or drag).
    if (!has_animated_width || !is_visible || in_size_move) {
        animated_width = static_cast<float>(desired_width);
        has_animated_width = true;
        last_morph_time = now_tick;
    } else {
        const float dt = std::clamp(
            std::chrono::duration<float>(now_tick - last_morph_time).count(),
            0.001f,
            0.050f);
        last_morph_time = now_tick;
        const float diff = static_cast<float>(desired_width) - animated_width;
        if (std::abs(diff) <= 1.5f) {
            animated_width = static_cast<float>(desired_width);
        } else {
            const float alpha = 1.0f - std::exp(-dt / 0.055f);
            animated_width += diff * alpha;
        }
    }

    model.width = std::clamp(static_cast<int>(std::lround(animated_width)), kMinOverlayWidth, kMaxOverlayWidth);
    model.height = compute_overlay_height(
        model.font_size_pt, dpi, has_secondary, model.show_progress_bar, !model.click_through_locked);

    if (cfg.anchor != DesktopLyricsAnchor::Custom) {
        custom_center_x = -99999;
    } else if (custom_center_x == -99999 && cfg.pos_x != -1) {
        custom_center_x = cfg.pos_x + ((applied_w > 0) ? (applied_w / 2) : (model.width / 2));
    }

    // Compute position (and clamp width cleanly to the target monitor) BEFORE rendering the DIB!
    const POINT target_pt = in_size_move ? POINT{applied_x, applied_y}
                                         : compute_overlay_position(cfg, model.width, model.height, custom_center_x);

    // Apply click-through extended style when lock state changes.
    bool style_changed = false;
    if (applied_locked != model.click_through_locked) {
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (model.click_through_locked) {
            ex |= WS_EX_TRANSPARENT;
        } else {
            ex &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
        }
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
        applied_locked = model.click_through_locked;
        style_changed = true;
    }

    // Quantize progress to ~60 steps to skip redundant repaints when static/paused.
    const int prog_bucket = model.show_progress_bar
                                ? static_cast<int>(std::lround(model.line_progress * 60.0))
                                : -1;
    std::string sig;
    sig.reserve(model.primary_line.size() + model.secondary_line.size() + 96U);
    sig.append(model.primary_line);
    sig.push_back('\x1F');
    sig.append(model.secondary_line);
    sig.push_back('\x1F');
    sig.append(std::to_string(prog_bucket));
    sig.push_back('|');
    sig.append(std::to_string(model.width));
    sig.push_back('x');
    sig.append(std::to_string(model.height));
    sig.push_back('|');
    sig.append(std::to_string(static_cast<int>(std::lround(model.font_size_pt * 10.0f))));
    sig.push_back('|');
    sig.append(std::to_string(static_cast<int>(std::lround(model.opacity * 255.0f))));
    sig.push_back('|');
    sig.append(std::to_string(model.accent_rgba));
    sig.push_back('|');
    sig.push_back(model.show_backdrop ? 'B' : 'N');
    sig.push_back(model.click_through_locked ? 'L' : 'U');

    // Render updated layered pixels before showing window to avoid any 1-frame stale flash.
    if (sig != last_render_signature) {
        if (render_layered_frame(hwnd, model)) {
            last_render_signature = std::move(sig);
        }
    }

    // Apply window geometry & topmost visibility (skip moving while user is actively dragging).
    if (!in_size_move) {
        const POINT pt = target_pt;
        const bool geom_changed =
            (pt.x != applied_x) || (pt.y != applied_y) ||
            (model.width != applied_w) || (model.height != applied_h);
        if (geom_changed || !is_visible || style_changed) {
            UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW;
            if (style_changed) {
                flags |= SWP_FRAMECHANGED;
            }
            SetWindowPos(
                hwnd,
                HWND_TOPMOST,
                pt.x,
                pt.y,
                model.width,
                model.height,
                flags);
            applied_x = pt.x;
            applied_y = pt.y;
            applied_w = model.width;
            applied_h = model.height;
            is_visible = true;
        }
    }
}

LRESULT CALLBACK DesktopLyricsOverlay::UiWindowState::wnd_proc(
    HWND hwnd,
    UINT msg,
    WPARAM wp,
    LPARAM lp) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        if (cs && cs->lpCreateParams) {
            SetWindowLongPtrW(
                hwnd,
                GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return TRUE;
    }

    auto* state = reinterpret_cast<UiWindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!state) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_NCHITTEST: {
            bool locked = true;
            if (state->owner) {
                std::lock_guard<std::mutex> lock(state->owner->mutex_);
                locked = state->owner->config_.click_through_locked;
            }
            return locked ? HTTRANSPARENT : HTCAPTION;
        }

        case WM_ENTERSIZEMOVE:
            state->in_size_move = true;
            return 0;

        case WM_EXITSIZEMOVE: {
            state->in_size_move = false;
            RECT rc{};
            if (GetWindowRect(hwnd, &rc) && state->owner) {
                // Detect which monitor the user dragged the overlay onto so monitor_index stays synced.
                const int cx = (rc.left + rc.right) / 2;
                const int cy = (rc.top + rc.bottom) / 2;
                int detected_mon = -1;
                const auto mons = enumerate_desktop_lyrics_monitors();
                for (const auto& m : mons) {
                    if (cx >= m.work_left && cx <= m.work_right &&
                        cy >= m.work_top && cy <= m.work_bottom) {
                        detected_mon = m.index;
                        break;
                    }
                }

                DesktopLyricsConfig saved_cfg{};
                {
                    std::lock_guard<std::mutex> lock(state->owner->mutex_);
                    state->owner->config_.pos_x = static_cast<int>(rc.left);
                    state->owner->config_.pos_y = static_cast<int>(rc.top);
                    state->owner->config_.anchor = DesktopLyricsAnchor::Custom;
                    if (detected_mon >= 0) {
                        state->owner->config_.monitor_index = detected_mon;
                    }
                    state->owner->config_ = sanitize_config(state->owner->config_);
                    saved_cfg = state->owner->config_;
                }
                state->applied_x = saved_cfg.pos_x;
                state->applied_y = saved_cfg.pos_y;
                state->custom_center_x = cx;
                static_cast<void>(write_text_file_atomic(
                    state->owner->config_path_,
                    serialize_desktop_lyrics_config_json(saved_cfg)));
            }
            return 0;
        }

        case WM_TIMER:
            if (wp == kTickTimerId) {
                if (state->owner && state->owner->stop_requested_.load(std::memory_order_seq_cst)) {
                    DestroyWindow(hwnd);
                    return 0;
                }
                state->apply_and_render();
                return 0;
            }
            break;

        case kMsgApplyUpdate:
            state->apply_and_render();
            return 0;

        case kMsgShutdown:
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, kTickTimerId);
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================================
// DesktopLyricsOverlay Lifecycle & Public API
// ============================================================================

DesktopLyricsOverlay::DesktopLyricsOverlay(std::filesystem::path data_dir)
    : data_dir_(data_dir.empty() ? default_desktop_lyrics_data_dir() : std::move(data_dir)),
      config_path_(data_dir_ / L"desktop_lyrics.json"),
      cache_path_(data_dir_ / L"lrc_cache.json") {}

DesktopLyricsOverlay::~DesktopLyricsOverlay() {
    stop();
}

void DesktopLyricsOverlay::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    stop_requested_.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!config_loaded_) {
            std::string raw;
            if (read_text_file(config_path_, raw)) {
                DesktopLyricsConfig loaded{};
                if (deserialize_desktop_lyrics_config_json(raw, loaded)) {
                    config_ = loaded;
                }
            }
            config_loaded_ = true;
        }
    }

    load_lrc_cache_from_disk();

    fetch_thread_ = std::thread([this]() { fetch_thread_main(); });
    ui_thread_ = std::thread([this]() { ui_thread_main(); });
}

void DesktopLyricsOverlay::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    stop_requested_.store(true, std::memory_order_seq_cst);
    fetch_cv_.notify_all();

    const std::uintptr_t hwnd_raw = ui_hwnd_raw_.load(std::memory_order_seq_cst);
    if (hwnd_raw != 0U) {
        PostMessageW(reinterpret_cast<HWND>(hwnd_raw), kMsgShutdown, 0, 0);
    }

    if (ui_thread_.joinable()) {
        ui_thread_.join();
    }
    if (fetch_thread_.joinable()) {
        fetch_thread_.join();
    }

    ui_hwnd_raw_.store(0U, std::memory_order_release);
    ui_thread_id_.store(0U, std::memory_order_release);
}

bool DesktopLyricsOverlay::is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

void DesktopLyricsOverlay::set_config(const DesktopLyricsConfig& cfg) {
    bool wake_fetcher = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = sanitize_config(cfg);
        config_loaded_ = true;

        if ((config_.enabled || external_consumer_active_) &&
            running_.load(std::memory_order_acquire) &&
            has_track_ &&
            active_lyrics_.lines.empty() &&
            !fetch_in_flight_ &&
            !last_lookup_not_found_) {
            const auto now = std::chrono::steady_clock::now();
            const auto miss_it = miss_cooldown_until_.find(current_track_key_);
            const bool cooled_down = (miss_it != miss_cooldown_until_.end() && now < miss_it->second);
            if (!cooled_down) {
                pending_fetch_ = PendingFetchJob{
                    active_track_generation_,
                    current_track_key_,
                    current_title_,
                    current_artist_,
                    current_album_,
                    duration_sec_,
                };
                fetch_in_flight_ = true;
                wake_fetcher = true;
            }
        }
    }
    if (wake_fetcher) {
        fetch_cv_.notify_one();
    }
    notify_ui_update();
}

DesktopLyricsConfig DesktopLyricsOverlay::get_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

bool DesktopLyricsOverlay::load_config() {
    std::string raw;
    if (!read_text_file(config_path_, raw)) {
        return false;
    }
    DesktopLyricsConfig parsed{};
    if (!deserialize_desktop_lyrics_config_json(raw, parsed)) {
        return false;
    }
    set_config(parsed);
    return true;
}

bool DesktopLyricsOverlay::save_config() const {
    DesktopLyricsConfig copy{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        copy = config_;
    }
    return write_text_file_atomic(config_path_, serialize_desktop_lyrics_config_json(copy));
}

bool DesktopLyricsOverlay::save_config(const DesktopLyricsConfig& cfg) {
    set_config(cfg);
    return save_config();
}

void DesktopLyricsOverlay::set_accent_rgba(std::uint32_t rgba) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (config_.accent_rgba == rgba) {
            return;
        }
        config_.accent_rgba = rgba;
    }
    notify_ui_update();
}

void DesktopLyricsOverlay::update_playback(
    std::string_view title,
    std::string_view artist,
    std::string_view album,
    double position_sec,
    double duration_sec,
    bool is_playing,
    double playback_rate) {
    const std::string clean_title = deduplicate_marquee_text(title);
    const std::string clean_artist = deduplicate_marquee_text(artist);
    const std::string clean_album = deduplicate_marquee_text(album);
    const std::string exact_key = make_lyrics_cache_key(clean_artist, clean_title, clean_album);
    const std::string fallback_key = make_lyrics_cache_key(clean_artist, clean_title);
    const double safe_pos = (std::isfinite(position_sec) && position_sec >= 0.0) ? position_sec : 0.0;
    const double safe_dur = (std::isfinite(duration_sec) && duration_sec > 0.0) ? duration_sec : 0.0;
    const double safe_rate = (std::isfinite(playback_rate) && playback_rate >= 0.5 && playback_rate <= 2.0)
                                 ? playback_rate
                                 : 1.0;
    const auto now = std::chrono::steady_clock::now();

    bool wake_fetcher = false;
    bool wake_ui = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (clean_title.empty() && clean_artist.empty()) {
            const bool had_track = has_track_;
            has_track_ = false;
            is_playing_ = false;
            current_track_key_.clear();
            current_fallback_key_.clear();
            current_title_.clear();
            current_artist_.clear();
            current_album_.clear();
            last_reported_pos_sec_ = -1.0;
            active_lyrics_ = ParsedSyncedLyrics{};
            fetch_in_flight_ = false;
            last_lookup_not_found_ = false;
            has_live_override_ = false;
            live_current_line_.clear();
            live_next_line_.clear();
            ++active_track_generation_;
            pending_fetch_.reset();
            wake_ui = had_track;
        } else {
            const bool same_track =
                has_track_ &&
                (exact_key == current_track_key_ ||
                 (!fallback_key.empty() && fallback_key == current_fallback_key_));
            const bool track_changed = !same_track;
            const bool was_playing = is_playing_;
            has_track_ = true;
            duration_sec_ = safe_dur;
            is_playing_ = is_playing;

            if (track_changed || !is_playing || !was_playing) {
                // Track change, pause, or resume: snap anchor immediately.
                anchor_position_sec_ = safe_pos;
                anchor_time_ = now;
                last_reported_pos_sec_ = safe_pos;
                playback_rate_ = safe_rate;
                wake_ui = true;
            } else {
                // Playing same track: prevent backward stutter when integer-second #LCDScrubber
                // repeats the same whole second across polls, while snapping cleanly whenever
                // #LCDScrubber.ValueChanged ticks to a new exact second or the user seeks!
                const double dt = std::chrono::duration<double>(now - anchor_time_).count();
                const double cur_est = anchor_position_sec_ + std::max(0.0, dt) * playback_rate_;
                if (std::abs(safe_rate - playback_rate_) > 0.01) {
                    anchor_position_sec_ = cur_est;
                    anchor_time_ = now;
                    playback_rate_ = safe_rate;
                }
                const bool pos_stepped = (last_reported_pos_sec_ < 0.0) ||
                                         (std::abs(safe_pos - last_reported_pos_sec_) > 0.05);
                const bool drifted_or_seeked = (std::abs(safe_pos - cur_est) > 1.35);
                if (pos_stepped || drifted_or_seeked) {
                    anchor_position_sec_ = safe_pos;
                    anchor_time_ = now;
                    last_reported_pos_sec_ = safe_pos;
                    wake_ui = true;
                }
            }

            if (track_changed) {
                current_track_key_ = exact_key;
                current_fallback_key_ = fallback_key;
                current_title_ = clean_title;
                current_artist_ = clean_artist;
                current_album_ = clean_album;
                active_lyrics_ = ParsedSyncedLyrics{};
                fetch_in_flight_ = false;
                last_lookup_not_found_ = false;
                has_live_override_ = false;
                live_current_line_.clear();
                live_next_line_.clear();
                ++active_track_generation_;
                wake_ui = true;

                // 1. Instant <1 ms lookup from in-memory disk-backed LRC cache.
                auto cache_it = lrc_cache_.find(exact_key);
                if (cache_it == lrc_cache_.end() && fallback_key != exact_key) {
                    cache_it = lrc_cache_.find(fallback_key);
                }

                if (cache_it != lrc_cache_.end()) {
                    active_lyrics_ = cache_it->second;
                    pending_fetch_.reset();
                } else {
                    // 2. Avoid hammering LRCLIB during short negative-miss cooldown.
                    const auto miss_it = miss_cooldown_until_.find(exact_key);
                    const bool cooled_down = (miss_it != miss_cooldown_until_.end() && now < miss_it->second);
                    if (cooled_down) {
                        last_lookup_not_found_ = true;
                        pending_fetch_.reset();
                    } else if (running_.load(std::memory_order_acquire) &&
                               (config_.enabled || external_consumer_active_)) {
                        pending_fetch_ = PendingFetchJob{
                            active_track_generation_,
                            exact_key,
                            clean_title,
                            clean_artist,
                            clean_album,
                            safe_dur,
                        };
                        fetch_in_flight_ = true;
                        wake_fetcher = true;
                    }
                }
            } else if (
                active_lyrics_.lines.empty() &&
                !fetch_in_flight_ &&
                !last_lookup_not_found_ &&
                running_.load(std::memory_order_acquire) &&
                (config_.enabled || external_consumer_active_)) {
                // Overlay or Lyrics Cinema was just opened mid-track: kick off deferred LRCLIB lookup now.
                const auto miss_it = miss_cooldown_until_.find(exact_key);
                const bool cooled_down = (miss_it != miss_cooldown_until_.end() && now < miss_it->second);
                if (!cooled_down) {
                    pending_fetch_ = PendingFetchJob{
                        active_track_generation_,
                        exact_key,
                        clean_title,
                        clean_artist,
                        clean_album,
                        safe_dur,
                    };
                    fetch_in_flight_ = true;
                    wake_fetcher = true;
                }
            }
        }
    }

    if (wake_fetcher) {
        fetch_cv_.notify_one();
    }
    if (wake_ui) {
        notify_ui_update();
    }
}

void DesktopLyricsOverlay::push_live_lyric_lines(std::string current_line, std::string next_line) {
    const std::string clean_cur = trim_ascii_ws(current_line);
    const std::string clean_next = trim_ascii_ws(next_line);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (clean_cur.empty() && clean_next.empty()) {
            has_live_override_ = false;
            live_current_line_.clear();
            live_next_line_.clear();
        } else {
            has_live_override_ = true;
            live_current_line_ = clean_cur;
            live_next_line_ = clean_next;
            live_override_time_ = std::chrono::steady_clock::now();
        }
    }
    notify_ui_update();
}

std::string DesktopLyricsOverlay::get_status_text() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!config_.enabled) {
        return "Overlay hidden";
    }
    const bool have_native_ttml =
        has_track_ && active_lyrics_.synced && !active_lyrics_.lines.empty() &&
        active_lyrics_.source == "Apple Music TTML";
    if (have_native_ttml) {
        return "Synced lyrics active (Apple Music TTML)";
    }
    if (has_live_override_ && !live_current_line_.empty()) {
        const auto now = std::chrono::steady_clock::now();
        if ((now - live_override_time_) <= kLiveOverrideTtl) {
            return "Synced lyrics active (Apple Music Live)";
        }
    }
    if (fetch_in_flight_) {
        return "Loading synced lyrics...";
    }
    if (!active_lyrics_.lines.empty()) {
        if (active_lyrics_.synced) {
            return "Synced lyrics active (" + (active_lyrics_.source.empty() ? std::string("LRCLIB") : active_lyrics_.source) + ")";
        }
        return "Lyrics active (" + (active_lyrics_.source.empty() ? std::string("Apple Music") : active_lyrics_.source) + ")";
    }
    if (!config_.click_through_locked) {
        return "Unlocked, drag to move";
    }
    if (has_track_ && last_lookup_not_found_) {
        return "No lyrics found";
    }
    return "Click-through locked";
}

double DesktopLyricsOverlay::compute_live_position_sec_locked(
    std::chrono::steady_clock::time_point now) const noexcept {
    // 1. Prefer sub-millisecond CoreMedia hardware clock (AVCFPlayerItemGetCurrentTime + QPC)
    // whenever fresh & matching the active track duration — 0 ms UI slider lag!
    if (hardware_clock_provider_) {
        double hw_pos = 0.0;
        double hw_dur = 0.0;
        float hw_rate = 0.0f;
        try {
            if (hardware_clock_provider_(hw_pos, hw_dur, hw_rate) &&
                std::isfinite(hw_pos) && hw_pos >= 0.0) {
                const bool dur_compatible =
                    (duration_sec_ <= 1.0) ||
                    (hw_dur <= 1.0) ||
                    (std::abs(hw_dur - duration_sec_) <= 4.5);
                if (dur_compatible) {
                    return (duration_sec_ > 0.0) ? std::min(hw_pos, duration_sec_) : hw_pos;
                }
            }
        } catch (...) {}
    }

    // 2. Fallback to #LCDScrubber anchor interpolation (used in offline tests or if AudioEngine isn't attached).
    double pos_sec = anchor_position_sec_;
    if (is_playing_) {
        const double dt = std::chrono::duration<double>(now - anchor_time_).count();
        pos_sec += std::max(0.0, dt) * playback_rate_;
        if (duration_sec_ > 0.0) {
            pos_sec = std::min(pos_sec, duration_sec_);
        }
    }
    return std::max(0.0, pos_sec);
}

ActiveLyricPair DesktopLyricsOverlay::get_current_lyric_pair() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    const bool have_native_ttml =
        has_track_ && active_lyrics_.synced && !active_lyrics_.lines.empty() &&
        active_lyrics_.source == "Apple Music TTML";
    if (!have_native_ttml && has_live_override_ && !live_current_line_.empty() &&
        (now - live_override_time_) <= kLiveOverrideTtl) {
        return ActiveLyricPair{live_current_line_, live_next_line_, 0.0, true};
    }
    if (!has_track_ || active_lyrics_.lines.empty()) {
        return {};
    }
    double pos_sec = compute_live_position_sec_locked(now);
    if (active_lyrics_.synced) {
        const double base_lead = (active_lyrics_.source == "Apple Music TTML")
                                     ? 0.04
                                     : static_cast<double>(config_.timing_offset_sec);
        pos_sec += base_lead + active_lyrics_.timing_offset_sec;
        pos_sec = std::max(0.0, pos_sec);
    }
    return resolve_active_lyric_line(active_lyrics_, pos_sec, duration_sec_);
}

void DesktopLyricsOverlay::set_line_change_callback(LineChangeCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    line_change_cb_ = std::move(cb);
    last_emitted_cur_.clear();
    last_emitted_next_.clear();
}

void DesktopLyricsOverlay::set_hardware_clock_provider(HardwareClockProvider provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    hardware_clock_provider_ = std::move(provider);
}

void DesktopLyricsOverlay::set_native_lyrics_provider(NativeLyricsProvider provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    native_lyrics_provider_ = std::move(provider);
}

double DesktopLyricsOverlay::adjust_track_sync_offset(double delta_sec, bool reset) {
    double effective_total = 0.0;
    std::optional<std::unordered_map<std::string, ParsedSyncedLyrics>> cache_snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (reset) {
            active_lyrics_.timing_offset_sec = 0.0;
        } else if (std::isfinite(delta_sec)) {
            active_lyrics_.timing_offset_sec =
                std::clamp(active_lyrics_.timing_offset_sec + delta_sec, -5.0, 5.0);
        }
        if (has_track_ && !current_track_key_.empty()) {
            if (auto it = lrc_cache_.find(current_track_key_); it != lrc_cache_.end()) {
                it->second.timing_offset_sec = active_lyrics_.timing_offset_sec;
                cache_snapshot = lrc_cache_;
            } else if (!current_fallback_key_.empty()) {
                if (auto fit = lrc_cache_.find(current_fallback_key_); fit != lrc_cache_.end()) {
                    fit->second.timing_offset_sec = active_lyrics_.timing_offset_sec;
                    cache_snapshot = lrc_cache_;
                }
            }
        }
        effective_total = static_cast<double>(config_.timing_offset_sec) + active_lyrics_.timing_offset_sec;
        last_emitted_cur_.clear();
        last_emitted_next_.clear();
    }
    if (cache_snapshot.has_value()) {
        save_lrc_cache_to_disk(*cache_snapshot);
    }
    notify_ui_update();
    return effective_total;
}

double DesktopLyricsOverlay::get_effective_sync_offset_sec() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    const double base_lead = (active_lyrics_.source == "Apple Music TTML")
                                 ? 0.04
                                 : static_cast<double>(config_.timing_offset_sec);
    return base_lead + active_lyrics_.timing_offset_sec;
}

bool DesktopLyricsOverlay::is_fetch_in_flight() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return fetch_in_flight_;
}

void DesktopLyricsOverlay::set_external_consumer_active(bool active) {
    bool wake_fetcher = false;
    bool became_active = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (external_consumer_active_ == active) {
            if (!active) {
                return;
            }
        } else {
            external_consumer_active_ = active;
            last_emitted_cur_.clear();
            last_emitted_next_.clear();
            became_active = active;
        }

        if (active &&
            running_.load(std::memory_order_acquire) &&
            has_track_ &&
            active_lyrics_.lines.empty() &&
            !fetch_in_flight_ &&
            !last_lookup_not_found_) {
            const auto now = std::chrono::steady_clock::now();
            const auto miss_it = miss_cooldown_until_.find(current_track_key_);
            const bool cooled_down = (miss_it != miss_cooldown_until_.end() && now < miss_it->second);
            if (!cooled_down) {
                pending_fetch_ = PendingFetchJob{
                    active_track_generation_,
                    current_track_key_,
                    current_title_,
                    current_artist_,
                    current_album_,
                    duration_sec_,
                };
                fetch_in_flight_ = true;
                wake_fetcher = true;
            }
        }
    }
    if (wake_fetcher) {
        fetch_cv_.notify_one();
    }
    if (became_active) {
        notify_ui_update();
    }
}

// ============================================================================
// Private Threads & Cache Persistence
// ============================================================================

void DesktopLyricsOverlay::notify_ui_update() noexcept {
    const std::uintptr_t hwnd_raw = ui_hwnd_raw_.load(std::memory_order_acquire);
    if (hwnd_raw != 0U) {
        PostMessageW(reinterpret_cast<HWND>(hwnd_raw), kMsgApplyUpdate, 0, 0);
    }
}

void DesktopLyricsOverlay::ui_thread_main() {
    ui_thread_id_.store(static_cast<std::uint32_t>(GetCurrentThreadId()), std::memory_order_release);

    GdiplusScope gdiplus{};
    if (!gdiplus.ok) {
        ui_thread_id_.store(0U, std::memory_order_release);
        return;
    }

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSEXW existing{};
    existing.cbSize = sizeof(existing);
    if (!GetClassInfoExW(hinst, kOverlayWindowClass, &existing)) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &UiWindowState::wnd_proc;
        wc.hInstance = hinst;
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32646)); // IDC_SIZEALL
        wc.lpszClassName = kOverlayWindowClass;
        RegisterClassExW(&wc);
    }

    UiWindowState state{};
    state.owner = this;

    DesktopLyricsConfig init_cfg{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        init_cfg = config_;
    }

    DWORD ex_style = WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    if (init_cfg.click_through_locked) {
        ex_style |= WS_EX_TRANSPARENT;
    }
    state.applied_locked = init_cfg.click_through_locked;

    HWND hwnd = CreateWindowExW(
        ex_style,
        kOverlayWindowClass,
        L"Better Apple Music Lyrics",
        WS_POPUP,
        0,
        0,
        init_cfg.width,
        160,
        nullptr,
        nullptr,
        hinst,
        &state);

    if (!hwnd) {
        ui_thread_id_.store(0U, std::memory_order_release);
        return;
    }

    state.hwnd = hwnd;
    ui_hwnd_raw_.store(reinterpret_cast<std::uintptr_t>(hwnd), std::memory_order_seq_cst);

    if (stop_requested_.load(std::memory_order_seq_cst)) {
        DestroyWindow(hwnd);
        ui_hwnd_raw_.store(0U, std::memory_order_release);
        ui_thread_id_.store(0U, std::memory_order_release);
        return;
    }

    SetTimer(hwnd, kTickTimerId, kTickIntervalMs, nullptr);
    state.apply_and_render();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ui_hwnd_raw_.store(0U, std::memory_order_release);
    ui_thread_id_.store(0U, std::memory_order_release);
}

void DesktopLyricsOverlay::fetch_thread_main() {
    for (;;) {
        PendingFetchJob job{};
        {
            std::unique_lock<std::mutex> lock(mutex_);
            fetch_cv_.wait(lock, [this]() {
                return stop_requested_.load(std::memory_order_acquire) || pending_fetch_.has_value();
            });
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            job = std::move(*pending_fetch_);
            pending_fetch_.reset();
        }

        std::optional<ParsedSyncedLyrics> found;
        std::optional<ParsedSyncedLyrics> native_static_fallback;

        // 0. Highest priority: Official in-process Apple Music lyrics (TTML synced or static).
        // Gives 0 ms official master sync for Arabic & global songs (including tracks absent from LRCLIB
        // like "Wafi" by Mohamed Alsalim) without even needing Apple Music's Lyrics panel open!
        NativeLyricsProvider native_cb;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            native_cb = native_lyrics_provider_;
        }
        if (native_cb && !stop_requested_.load(std::memory_order_acquire)) {
            try {
                auto native_res = native_cb(job.title, job.artist, job.album, stop_requested_);
                if (native_res.has_value() && !native_res->lines.empty()) {
                    if (native_res->synced) {
                        found = std::move(native_res);
                    } else {
                        native_static_fallback = std::move(native_res);
                    }
                }
            } catch (...) {}
        }

        // Helper: accept an LRCLIB candidate only when its duration is compatible with Apple Music's duration.
        auto is_duration_acceptable = [&job](const ParsedSyncedLyrics& cand, double max_diff_sec) noexcept -> bool {
            if (!std::isfinite(job.duration_sec) || job.duration_sec <= 5.0) {
                return true;
            }
            if (cand.duration_sec > 5.0) {
                return std::abs(cand.duration_sec - job.duration_sec) <= max_diff_sec;
            }
            return true;
        };

        // 1. Fallback lookup: LRCLIB /api/get exact metadata match.
        if (!stop_requested_.load(std::memory_order_acquire) && (!found.has_value() || !found->synced)) {
            const std::string exact_url =
                build_lrclib_url(job.title, job.artist, job.album, job.duration_sec);
            const HttpGetResult exact_res = winhttp_get_https(exact_url, kLrclibTimeoutMs, stop_requested_);
            if (exact_res.transport_ok && exact_res.status_code == 200U) {
                auto exact_parsed = parse_lrclib_json(exact_res.body, job.duration_sec, job.artist, job.title);
                if (exact_parsed.has_value() &&
                    (!exact_parsed->synced || is_duration_acceptable(*exact_parsed, native_static_fallback.has_value() ? 4.0 : 12.0))) {
                    found = std::move(exact_parsed);
                }
            }
        }

        // 2. Fallback lookup: LRCLIB /api/search if exact lookup missed or lacked synced lyrics.
        if (!stop_requested_.load(std::memory_order_acquire) &&
            (!found.has_value() || !found->synced)) {
            const std::string search_url = build_lrclib_search_url(job.title, job.artist);
            const HttpGetResult search_res =
                winhttp_get_https(search_url, kLrclibTimeoutMs, stop_requested_);
            if (search_res.transport_ok && search_res.status_code == 200U) {
                auto search_parsed = parse_lrclib_json(search_res.body, job.duration_sec, job.artist, job.title);
                if (search_parsed.has_value() &&
                    (!found.has_value() || search_parsed->synced) &&
                    (!search_parsed->synced || is_duration_acceptable(*search_parsed, native_static_fallback.has_value() ? 4.0 : 14.0))) {
                    found = std::move(search_parsed);
                }
            }
        }

        // 3. Second fallback: strip "(feat. ...)" / "[ft. ...]" suffix from title if still missing synced lyrics.
        const std::string base_title = strip_featured_suffix(job.title);
        if (!stop_requested_.load(std::memory_order_acquire) &&
            (!found.has_value() || !found->synced)) {
            if (!base_title.empty() && base_title != job.title) {
                const std::string clean_search_url = build_lrclib_search_url(base_title, job.artist);
                const HttpGetResult clean_res =
                    winhttp_get_https(clean_search_url, kLrclibTimeoutMs, stop_requested_);
                if (clean_res.transport_ok && clean_res.status_code == 200U) {
                    auto clean_parsed = parse_lrclib_json(clean_res.body, job.duration_sec, job.artist, base_title);
                    if (clean_parsed.has_value() &&
                        (!found.has_value() || clean_parsed->synced) &&
                        (!clean_parsed->synced || is_duration_acceptable(*clean_parsed, native_static_fallback.has_value() ? 4.0 : 14.0))) {
                        found = std::move(clean_parsed);
                    }
                }
            }
        }

        // 4. Third fallback: strip secondary/collaborating artists (e.g. "Artist A, B & C" -> "Artist A")
        // so multi-artist collaborations still locate synced LRC entries on LRCLIB.
        if (!stop_requested_.load(std::memory_order_acquire) &&
            (!found.has_value() || !found->synced)) {
            const std::string primary_artist = extract_primary_artist(job.artist);
            const std::string q_title = base_title.empty() ? job.title : base_title;
            if (!primary_artist.empty() && primary_artist != job.artist) {
                const std::string primary_url = build_lrclib_search_url(q_title, primary_artist);
                const HttpGetResult primary_res =
                    winhttp_get_https(primary_url, kLrclibTimeoutMs, stop_requested_);
                if (primary_res.transport_ok && primary_res.status_code == 200U) {
                    auto primary_parsed = parse_lrclib_json(primary_res.body, job.duration_sec, primary_artist, q_title);
                    if (primary_parsed.has_value() &&
                        (!found.has_value() || primary_parsed->synced) &&
                        (!primary_parsed->synced || is_duration_acceptable(*primary_parsed, native_static_fallback.has_value() ? 4.0 : 14.0))) {
                        found = std::move(primary_parsed);
                    }
                }
            }
        }

        // 5. If LRCLIB had no strictly duration-matched synced lyrics, use Apple Music's official static lyrics!
        if ((!found.has_value() || !found->synced) && native_static_fallback.has_value()) {
            found = std::move(native_static_fallback);
        }

        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }

        std::optional<std::unordered_map<std::string, ParsedSyncedLyrics>> cache_snapshot;
        bool should_notify_ui = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (found.has_value()) {
                if (lrc_cache_.size() >= kMaxLrcCacheEntries &&
                    lrc_cache_.find(job.cache_key) == lrc_cache_.end()) {
                    lrc_cache_.erase(lrc_cache_.begin());
                }
                lrc_cache_[job.cache_key] = *found;
                miss_cooldown_until_.erase(job.cache_key);
                cache_snapshot = lrc_cache_;

                if (active_track_generation_ == job.generation) {
                    active_lyrics_ = std::move(*found);
                    fetch_in_flight_ = false;
                    last_lookup_not_found_ = false;
                    should_notify_ui = true;
                }
            } else {
                miss_cooldown_until_[job.cache_key] = std::chrono::steady_clock::now() + kMissCooldown;
                if (active_track_generation_ == job.generation) {
                    fetch_in_flight_ = false;
                    last_lookup_not_found_ = true;
                    should_notify_ui = true;
                }
            }
        }

        if (cache_snapshot.has_value()) {
            save_lrc_cache_to_disk(*cache_snapshot);
        }
        if (should_notify_ui) {
            notify_ui_update();
        }
    }
}

void DesktopLyricsOverlay::load_lrc_cache_from_disk() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cache_loaded_) {
            return;
        }
        cache_loaded_ = true;
    }

    std::string raw;
    if (!read_text_file(cache_path_, raw)) {
        return;
    }

    const nlohmann::json doc = nlohmann::json::parse(raw, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return;
    }

    // Cache v2 stores Apple Music TTML & duration metadata; ignore legacy v1 caches so stale
    // wrong-duration LRCLIB entries (e.g. Arabic songs) automatically upgrade to official TTML.
    const int cache_ver = (doc.contains("version") && doc["version"].is_number_integer())
                              ? doc["version"].get<int>()
                              : 1;
    if (cache_ver < 2) {
        return;
    }

    const auto entries_it = doc.find("entries");
    if (entries_it == doc.end() || !entries_it->is_object()) {
        return;
    }

    std::unordered_map<std::string, ParsedSyncedLyrics> loaded;
    for (const auto& [key, val] : entries_it->items()) {
        if (!val.is_object() || loaded.size() >= kMaxLrcCacheEntries) {
            continue;
        }
        ParsedSyncedLyrics entry{};
        if (const auto s_it = val.find("synced"); s_it != val.end() && s_it->is_boolean()) {
            entry.synced = s_it->get<bool>();
        }
        if (const auto src_it = val.find("source"); src_it != val.end() && src_it->is_string()) {
            entry.source = src_it->get<std::string>();
        }
        if (const auto off_it = val.find("offset"); off_it != val.end() && off_it->is_number()) {
            const double o = off_it->get<double>();
            if (std::isfinite(o)) {
                entry.timing_offset_sec = std::clamp(o, -5.0, 5.0);
            }
        }
        if (const auto dur_it = val.find("duration"); dur_it != val.end() && dur_it->is_number()) {
            const double d = dur_it->get<double>();
            if (std::isfinite(d) && d > 0.0) {
                entry.duration_sec = d;
            }
        }
        if (const auto lines_it = val.find("lines"); lines_it != val.end() && lines_it->is_array()) {
            entry.lines.reserve(lines_it->size());
            for (const auto& item : *lines_it) {
                if (!item.is_object()) {
                    continue;
                }
                const auto t_it = item.find("t");
                const auto text_it = item.find("s");
                if (t_it != item.end() && t_it->is_number() &&
                    text_it != item.end() && text_it->is_string()) {
                    entry.lines.push_back(SyncedLyricLine{
                        t_it->get<double>(),
                        text_it->get<std::string>(),
                    });
                }
            }
        }
        if (!entry.lines.empty()) {
            loaded.emplace(key, std::move(entry));
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [k, v] : loaded) {
        lrc_cache_.try_emplace(k, std::move(v));
    }
}

void DesktopLyricsOverlay::save_lrc_cache_to_disk(
    const std::unordered_map<std::string, ParsedSyncedLyrics>& cache_copy) const {
    nlohmann::json entries = nlohmann::json::object();
    for (const auto& [key, val] : cache_copy) {
        nlohmann::json lines_arr = nlohmann::json::array();
        for (const auto& line : val.lines) {
            lines_arr.push_back({{"t", line.time_sec}, {"s", line.text}});
        }
        entries[key] = {
            {"synced", val.synced},
            {"source", val.source},
            {"offset", val.timing_offset_sec},
            {"duration", val.duration_sec},
            {"lines", std::move(lines_arr)},
        };
    }

    nlohmann::json doc = {
        {"version", 2},
        {"entries", std::move(entries)},
    };
    static_cast<void>(write_text_file_atomic(cache_path_, doc.dump()));
}

} // namespace betteram::win
