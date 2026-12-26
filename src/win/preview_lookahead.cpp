#include "preview_lookahead.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <combaseapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <shlwapi.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::win {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kMaxSearchJsonBytes = 512U * 1024U;
constexpr std::size_t kMaxPreviewAudioBytes = 16U * 1024U * 1024U;
constexpr std::uint32_t kMinTimeoutMs = 100U;
constexpr std::uint32_t kMaxTimeoutMs = 30000U;
constexpr double kMinDecodeSeconds = 0.25;
constexpr double kMaxDecodeSeconds = 30.0;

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

struct ComScope {
    HRESULT hr{E_FAIL};
    bool should_uninit{false};

    ComScope() noexcept {
        hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            should_uninit = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            // Thread already initialized COM in another apartment (e.g. STA); usable without uninit.
            hr = S_OK;
            should_uninit = false;
        }
    }

    ~ComScope() {
        if (should_uninit) {
            CoUninitialize();
        }
    }

    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

struct MfScope {
    HRESULT hr{E_FAIL};

    MfScope() noexcept {
        hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    }

    ~MfScope() {
        if (SUCCEEDED(hr)) {
            MFShutdown();
        }
    }

    MfScope(const MfScope&) = delete;
    MfScope& operator=(const MfScope&) = delete;
};

struct MediaBufferLockGuard {
    IMFMediaBuffer* buffer{nullptr};
    bool locked{false};

    MediaBufferLockGuard(IMFMediaBuffer* buf, bool is_locked) noexcept
        : buffer(buf), locked(is_locked) {}

    ~MediaBufferLockGuard() {
        if (buffer && locked) {
            buffer->Unlock();
        }
    }

    MediaBufferLockGuard(const MediaBufferLockGuard&) = delete;
    MediaBufferLockGuard& operator=(const MediaBufferLockGuard&) = delete;
};

[[nodiscard]] std::string format_hex_u32(std::uint32_t value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "0x00000000";
    for (int i = 0; i < 8; ++i) {
        const unsigned shift = static_cast<unsigned>((7 - i) * 4);
        out[static_cast<std::size_t>(2 + i)] = kHex[(value >> shift) & 0xFU];
    }
    return out;
}

[[nodiscard]] std::string format_hr_error(std::string_view stage, HRESULT hr) {
    std::string msg("Media Foundation ");
    msg.append(stage);
    msg.append(" failed (hr=");
    msg.append(format_hex_u32(static_cast<std::uint32_t>(hr)));
    msg.push_back(')');
    return msg;
}

[[nodiscard]] std::string format_winhttp_error(std::string_view stage, DWORD err) {
    std::string msg("WinHTTP ");
    msg.append(stage);
    msg.append(" failed (err=");
    msg.append(std::to_string(err));
    msg.push_back(')');
    return msg;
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

[[nodiscard]] std::string wide_to_utf8(std::wstring_view input) {
    if (input.empty()) {
        return {};
    }
    if (input.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    const int src_len = static_cast<int>(input.size());
    const int needed = WideCharToMultiByte(CP_UTF8, 0, input.data(), src_len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, 0, input.data(), src_len, out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    return out;
}

[[nodiscard]] std::string trim_ascii_ws(std::string_view s) {
    std::size_t begin = 0;
    while (begin < s.size() && static_cast<unsigned char>(s[begin]) <= 0x20U) {
        ++begin;
    }
    std::size_t end = s.size();
    while (end > begin && static_cast<unsigned char>(s[end - 1]) <= 0x20U) {
        --end;
    }
    return std::string(s.substr(begin, end - begin));
}

[[nodiscard]] bool is_ascii_alnum(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

[[nodiscard]] char ascii_tolower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

[[nodiscard]] std::string normalize_match_text(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    bool prev_space = true;
    for (const char raw : input) {
        const unsigned char c = static_cast<unsigned char>(raw);
        if (c >= 0x80U) {
            // Preserve UTF-8 multi-byte sequences verbatim.
            out.push_back(raw);
            prev_space = false;
        } else if (is_ascii_alnum(c)) {
            out.push_back(ascii_tolower(raw));
            prev_space = false;
        } else if (!prev_space) {
            out.push_back(' ');
            prev_space = true;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::vector<std::string_view> split_tokens(std::string_view normalized) {
    std::vector<std::string_view> tokens;
    std::size_t pos = 0;
    while (pos < normalized.size()) {
        while (pos < normalized.size() && normalized[pos] == ' ') {
            ++pos;
        }
        if (pos >= normalized.size()) {
            break;
        }
        std::size_t end = normalized.find(' ', pos);
        if (end == std::string_view::npos) {
            end = normalized.size();
        }
        tokens.push_back(normalized.substr(pos, end - pos));
        pos = end;
    }
    return tokens;
}

[[nodiscard]] double score_field_match(std::string_view query_norm, std::string_view candidate_norm, double exact_weight) {
    if (query_norm.empty() || candidate_norm.empty()) {
        return 0.0;
    }
    if (query_norm == candidate_norm) {
        return exact_weight;
    }

    double score = 0.0;
    if (candidate_norm.find(query_norm) != std::string_view::npos ||
        query_norm.find(candidate_norm) != std::string_view::npos) {
        score = exact_weight * 0.68;
    }

    const auto q_tokens = split_tokens(query_norm);
    const auto c_tokens = split_tokens(candidate_norm);
    if (!q_tokens.empty() && !c_tokens.empty()) {
        std::size_t hits = 0;
        for (const auto qt : q_tokens) {
            if (std::find(c_tokens.begin(), c_tokens.end(), qt) != c_tokens.end()) {
                ++hits;
            }
        }
        const double recall = static_cast<double>(hits) / static_cast<double>(q_tokens.size());
        const double precision = static_cast<double>(hits) / static_cast<double>(c_tokens.size());
        const double f1 = (recall + precision > 0.0) ? (2.0 * recall * precision / (recall + precision)) : 0.0;
        score = std::max(score, exact_weight * (0.55 * recall + 0.35 * f1));
    }

    return score;
}

[[nodiscard]] bool contains_variant_keyword(std::string_view norm_text, std::string_view keyword) noexcept {
    return norm_text.find(keyword) != std::string_view::npos;
}

struct CandidateScore {
    bool eligible{false};
    double score{0.0};
};

[[nodiscard]] CandidateScore score_itunes_candidate(
    std::string_view query_title_norm,
    std::string_view query_artist_norm,
    std::string_view cand_title_norm,
    std::string_view cand_artist_norm,
    std::string_view preview_url,
    std::size_t rank_index) {
    constexpr double kMinTitleScore = 35.0;
    constexpr double kMinArtistScore = 25.0;

    const double title_score = score_field_match(query_title_norm, cand_title_norm, 100.0);
    const double artist_score = score_field_match(query_artist_norm, cand_artist_norm, 80.0);

    if (!query_title_norm.empty() && title_score < kMinTitleScore) {
        return {};
    }
    if (!query_artist_norm.empty() && artist_score < kMinArtistScore) {
        return {};
    }

    double score = title_score + artist_score;

    // Avoid picking karaoke/tribute/instrumental/remix versions unless explicitly requested.
    static constexpr std::array<std::string_view, 7> kVariantKeywords = {
        "karaoke", "tribute", "instrumental", "remix", "sped up", "slowed", "8 bit"
    };
    for (const auto kw : kVariantKeywords) {
        const bool requested = contains_variant_keyword(query_title_norm, kw) ||
                               contains_variant_keyword(query_artist_norm, kw);
        const bool candidate_has = contains_variant_keyword(cand_title_norm, kw) ||
                                   contains_variant_keyword(cand_artist_norm, kw);
        if (candidate_has && !requested) {
            score -= 35.0;
        }
    }

    if (score <= 0.0) {
        return {};
    }

    // Prefer native Apple M4A preview assets and preserve iTunes relevance ranking as tie-breaker.
    if (preview_url.find(".m4a") != std::string_view::npos) {
        score += 4.0;
    }
    const double rank_bonus = std::max(0.0, 5.0 - static_cast<double>(rank_index)) * 0.5;
    score += rank_bonus;
    return CandidateScore{true, score};
}

struct HttpFetchResult {
    bool ok{false};
    DWORD status_code{0};
    std::string content_type;
    std::vector<std::uint8_t> body;
    std::string error;
};

[[nodiscard]] HttpFetchResult winhttp_get_https(
    std::string_view url_utf8,
    std::uint32_t timeout_ms,
    std::size_t max_bytes,
    const wchar_t* accept_header) {
    HttpFetchResult out{};

    const std::wstring url_w = utf8_to_wide(url_utf8);
    if (url_w.empty()) {
        out.error = "Invalid or empty UTF-8 URL";
        return out;
    }

    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(url_w.c_str(), static_cast<DWORD>(url_w.size()), 0, &uc)) {
        out.error = format_winhttp_error("WinHttpCrackUrl", GetLastError());
        return out;
    }

    if (uc.nScheme != INTERNET_SCHEME_HTTPS) {
        out.error = "Refusing non-HTTPS URL for preview lookahead";
        return out;
    }
    if (!uc.lpszHostName || uc.dwHostNameLength == 0) {
        out.error = "URL missing hostname";
        return out;
    }

    const std::wstring host_w(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path_w;
    if (uc.lpszUrlPath && uc.dwUrlPathLength > 0) {
        path_w.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    } else {
        path_w = L"/";
    }
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0) {
        path_w.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    const std::uint32_t clamped_timeout = std::clamp(timeout_ms, kMinTimeoutMs, kMaxTimeoutMs);
    const int timeout_i = static_cast<int>(clamped_timeout);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(clamped_timeout);

    WinHttpHandle session(WinHttpOpen(
        L"BetterAM/1.0 (Windows)",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0));
    if (!session) {
        session.reset();
        session = WinHttpHandle(WinHttpOpen(
            L"BetterAM/1.0 (Windows)",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0));
    }
    if (!session) {
        out.error = format_winhttp_error("WinHttpOpen", GetLastError());
        return out;
    }

    if (!WinHttpSetTimeouts(session.handle, timeout_i, timeout_i, timeout_i, timeout_i)) {
        out.error = format_winhttp_error("WinHttpSetTimeouts", GetLastError());
        return out;
    }

    WinHttpHandle connect(WinHttpConnect(session.handle, host_w.c_str(), uc.nPort, 0));
    if (!connect) {
        out.error = format_winhttp_error("WinHttpConnect", GetLastError());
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
        out.error = format_winhttp_error("WinHttpOpenRequest", GetLastError());
        return out;
    }

    static_cast<void>(WinHttpSetTimeouts(request.handle, timeout_i, timeout_i, timeout_i, timeout_i));

    // Disallow downgrading HTTPS redirects to plaintext HTTP (fail closed if policy cannot be set).
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    if (!WinHttpSetOption(
            request.handle,
            WINHTTP_OPTION_REDIRECT_POLICY,
            &redirect_policy,
            sizeof(redirect_policy))) {
        out.error = format_winhttp_error("WinHttpSetOption(REDIRECT_POLICY)", GetLastError());
        return out;
    }

    const LPCWSTR headers = (accept_header && *accept_header) ? accept_header : WINHTTP_NO_ADDITIONAL_HEADERS;
    const DWORD headers_len = (accept_header && *accept_header) ? static_cast<DWORD>(-1L) : 0U;

    if (!WinHttpSendRequest(request.handle, headers, headers_len, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        out.error = format_winhttp_error("WinHttpSendRequest", GetLastError());
        return out;
    }

    if (!WinHttpReceiveResponse(request.handle, nullptr)) {
        out.error = format_winhttp_error("WinHttpReceiveResponse", GetLastError());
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
        out.error = format_winhttp_error("WinHttpQueryHeaders(STATUS_CODE)", GetLastError());
        return out;
    }
    out.status_code = status_code;

    if (status_code == 429U || status_code == 403U || status_code == 503U) {
        out.error = "iTunes preview endpoint throttled or unavailable (HTTP " + std::to_string(status_code) + ")";
        return out;
    }
    if (status_code < 200U || status_code >= 300U) {
        out.error = "HTTP request returned status " + std::to_string(status_code);
        return out;
    }

    // Best-effort Content-Type header query for Media Foundation MIME hinting.
    DWORD ct_bytes = 0;
    if (!WinHttpQueryHeaders(
            request.handle,
            WINHTTP_QUERY_CONTENT_TYPE,
            WINHTTP_HEADER_NAME_BY_INDEX,
            WINHTTP_NO_OUTPUT_BUFFER,
            &ct_bytes,
            WINHTTP_NO_HEADER_INDEX) &&
        GetLastError() == ERROR_INSUFFICIENT_BUFFER && ct_bytes >= sizeof(wchar_t) && ct_bytes <= 1024U) {
        std::wstring ct_w(ct_bytes / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(
                request.handle,
                WINHTTP_QUERY_CONTENT_TYPE,
                WINHTTP_HEADER_NAME_BY_INDEX,
                ct_w.data(),
                &ct_bytes,
                WINHTTP_NO_HEADER_INDEX)) {
            while (!ct_w.empty() && ct_w.back() == L'\0') {
                ct_w.pop_back();
            }
            out.content_type = wide_to_utf8(ct_w);
            const std::size_t semi = out.content_type.find(';');
            if (semi != std::string::npos) {
                out.content_type.resize(semi);
            }
            out.content_type = trim_ascii_ws(out.content_type);
        }
    }

    // Optional Content-Length pre-allocation (clamped safely).
    DWORD content_len = 0;
    DWORD content_len_size = sizeof(content_len);
    if (WinHttpQueryHeaders(
            request.handle,
            WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &content_len,
            &content_len_size,
            WINHTTP_NO_HEADER_INDEX)) {
        if (content_len > max_bytes) {
            out.error = "HTTP response exceeds maximum allowed size";
            return out;
        }
        out.body.reserve(content_len);
    }

    for (;;) {
        if (std::chrono::steady_clock::now() > deadline) {
            out.error = "WinHTTP response body read exceeded timeout budget";
            return out;
        }

        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.handle, &available)) {
            out.error = format_winhttp_error("WinHttpQueryDataAvailable", GetLastError());
            return out;
        }
        if (available == 0U) {
            break;
        }

        const std::size_t chunk_size = std::min<std::size_t>(available, 64U * 1024U);
        if (out.body.size() + chunk_size > max_bytes) {
            out.error = "HTTP response body exceeded maximum allowed size";
            return out;
        }

        const std::size_t prev_size = out.body.size();
        out.body.resize(prev_size + chunk_size);

        DWORD bytes_read = 0;
        if (!WinHttpReadData(
                request.handle,
                out.body.data() + prev_size,
                static_cast<DWORD>(chunk_size),
                &bytes_read)) {
            out.body.resize(prev_size);
            out.error = format_winhttp_error("WinHttpReadData", GetLastError());
            return out;
        }

        out.body.resize(prev_size + bytes_read);
        if (bytes_read == 0U) {
            break;
        }
    }

    if (out.body.empty()) {
        out.error = "HTTP response body was empty";
        return out;
    }

    out.ok = true;
    return out;
}

struct ContainerHints {
    std::wstring origin_name;
    std::wstring content_type;
};

[[nodiscard]] ContainerHints resolve_container_hints(
    const std::uint8_t* data,
    std::size_t size,
    std::string_view content_type_hint,
    std::string_view origin_name_hint) {
    auto to_lower_copy = [](std::string_view s) {
        std::string out(s);
        for (char& ch : out) {
            ch = ascii_tolower(ch);
        }
        return out;
    };

    const std::string ct_lower = to_lower_copy(content_type_hint);
    const std::string name_lower = to_lower_copy(origin_name_hint);

    // Strip query string if origin_name_hint is a full URL.
    const std::size_t qpos = name_lower.find('?');
    const std::string_view path_only = (qpos == std::string::npos)
        ? std::string_view(name_lower)
        : std::string_view(name_lower).substr(0, qpos);

    if (ct_lower.find("mpeg") != std::string::npos || path_only.ends_with(".mp3")) {
        return {L"preview.mp3", L"audio/mpeg"};
    }
    if (ct_lower.find("wav") != std::string::npos || path_only.ends_with(".wav")) {
        return {L"preview.wav", L"audio/wav"};
    }
    if (ct_lower.find("mp4") != std::string::npos || ct_lower.find("m4a") != std::string::npos ||
        ct_lower.find("aac") != std::string::npos || path_only.ends_with(".m4a") ||
        path_only.ends_with(".mp4")) {
        return {L"preview.m4a", L"audio/mp4"};
    }

    // Fallback magic-byte sniffing for direct in-memory buffers without explicit hints.
    if (data && size >= 12U) {
        if (std::memcmp(data + 4, "ftyp", 4) == 0) {
            return {L"preview.m4a", L"audio/mp4"};
        }
        if (std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WAVE", 4) == 0) {
            return {L"preview.wav", L"audio/wav"};
        }
        if (std::memcmp(data, "ID3", 3) == 0 ||
            (data[0] == 0xFFU && (data[1] & 0xE0U) == 0xE0U)) {
            return {L"preview.mp3", L"audio/mpeg"};
        }
    }

    // Default to Apple iTunes preview container format (MP4/M4A AAC).
    return {L"preview.m4a", L"audio/mp4"};
}

struct DecodedFormat {
    double sample_rate_hz{44100.0};
    UINT32 channels{2U};
    UINT32 bits_per_sample{32U};
    bool is_float{true};
};

[[nodiscard]] bool read_media_type_format(IMFSourceReader* reader, DecodedFormat& out_fmt) {
    ComPtr<IMFMediaType> actual_type;
    if (FAILED(reader->GetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
            &actual_type)) ||
        !actual_type) {
        return false;
    }

    UINT32 sr = 0U;
    UINT32 ch = 0U;
    UINT32 bps = 0U;
    GUID subtype{};

    if (FAILED(actual_type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr)) || sr == 0U) {
        return false;
    }
    if (FAILED(actual_type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) || ch == 0U) {
        return false;
    }
    if (FAILED(actual_type->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps)) || bps == 0U) {
        return false;
    }
    if (FAILED(actual_type->GetGUID(MF_MT_SUBTYPE, &subtype))) {
        return false;
    }

    const bool is_float = (IsEqualGUID(subtype, MFAudioFormat_Float) != FALSE);
    const bool is_pcm = (IsEqualGUID(subtype, MFAudioFormat_PCM) != FALSE);
    if (!is_float && !is_pcm) {
        return false;
    }
    if (is_float && bps != 32U) {
        return false;
    }
    if (is_pcm && bps != 16U && bps != 24U && bps != 32U) {
        return false;
    }

    out_fmt.sample_rate_hz = static_cast<double>(sr);
    out_fmt.channels = ch;
    out_fmt.bits_per_sample = bps;
    out_fmt.is_float = is_float;
    return true;
}

[[nodiscard]] float read_sample_as_float(const BYTE* sample_ptr, const DecodedFormat& fmt) noexcept {
    if (fmt.is_float) {
        float v = 0.0f;
        std::memcpy(&v, sample_ptr, sizeof(float));
        return std::isfinite(v) ? v : 0.0f;
    }
    if (fmt.bits_per_sample == 16U) {
        std::int16_t s16 = 0;
        std::memcpy(&s16, sample_ptr, sizeof(std::int16_t));
        return static_cast<float>(s16) / 32768.0f;
    }
    if (fmt.bits_per_sample == 24U) {
        std::int32_t s24 =
            static_cast<std::int32_t>(sample_ptr[0]) |
            (static_cast<std::int32_t>(sample_ptr[1]) << 8) |
            (static_cast<std::int32_t>(sample_ptr[2]) << 16);
        if ((s24 & 0x00800000) != 0) {
            s24 |= static_cast<std::int32_t>(0xFF000000U);
        }
        return static_cast<float>(s24) / 8388608.0f;
    }
    if (fmt.bits_per_sample == 32U) {
        std::int32_t s32 = 0;
        std::memcpy(&s32, sample_ptr, sizeof(std::int32_t));
        return static_cast<float>(static_cast<double>(s32) / 2147483648.0);
    }
    return 0.0f;
}

[[nodiscard]] std::string select_best_preview_url(
    const std::vector<std::uint8_t>& json_bytes,
    std::string_view title,
    std::string_view artist,
    std::string& error_out) {
    const auto parsed = nlohmann::json::parse(
        json_bytes.begin(),
        json_bytes.end(),
        nullptr,
        false /* allow_exceptions */);
    if (parsed.is_discarded() || !parsed.is_object()) {
        error_out = "Failed to parse iTunes Search JSON response";
        return {};
    }

    const auto results_it = parsed.find("results");
    if (results_it == parsed.end() || !results_it->is_array() || results_it->empty()) {
        error_out = "No matching iTunes tracks found";
        return {};
    }

    const std::string q_title_norm = normalize_match_text(title);
    const std::string q_artist_norm = normalize_match_text(artist);

    std::string best_url;
    double best_score = 0.0;

    std::size_t index = 0;
    for (const auto& entry : *results_it) {
        const std::size_t current_index = index++;
        if (!entry.is_object()) {
            continue;
        }
        const auto url_it = entry.find("previewUrl");
        if (url_it == entry.end() || !url_it->is_string()) {
            continue;
        }
        const std::string candidate_url = url_it->get<std::string>();
        if (candidate_url.empty() || !candidate_url.starts_with("https://")) {
            continue;
        }

        std::string cand_title;
        if (const auto it = entry.find("trackName"); it != entry.end() && it->is_string()) {
            cand_title = it->get<std::string>();
        }
        std::string cand_artist;
        if (const auto it = entry.find("artistName"); it != entry.end() && it->is_string()) {
            cand_artist = it->get<std::string>();
        }

        const CandidateScore eval = score_itunes_candidate(
            q_title_norm,
            q_artist_norm,
            normalize_match_text(cand_title),
            normalize_match_text(cand_artist),
            candidate_url,
            current_index);

        if (eval.eligible && eval.score > best_score) {
            best_score = eval.score;
            best_url = candidate_url;
        }
    }

    if (best_url.empty()) {
        error_out = "No iTunes search result matched title/artist threshold with a valid HTTPS previewUrl";
    }
    return best_url;
}

} // namespace

PreviewLookaheadAnalyzer::PreviewLookaheadAnalyzer(
    std::uint32_t default_timeout_ms,
    double max_decode_seconds) noexcept
    : default_timeout_ms_(default_timeout_ms == 0U ? kDefaultTimeoutMs : default_timeout_ms),
      max_decode_seconds_(std::clamp(
          std::isfinite(max_decode_seconds) ? max_decode_seconds : kDefaultMaxDecodeSeconds,
          kMinDecodeSeconds,
          kMaxDecodeSeconds)) {}

std::string PreviewLookaheadAnalyzer::url_encode_utf8(std::string_view input) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(input.size() + input.size() / 2U);

    for (const char raw : input) {
        const unsigned char c = static_cast<unsigned char>(raw);
        if (is_ascii_alnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded.push_back(raw);
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[(c >> 4U) & 0x0FU]);
            encoded.push_back(kHex[c & 0x0FU]);
        }
    }
    return encoded;
}

PreviewPcmResult PreviewLookaheadAnalyzer::decode_audio_memory(
    const std::uint8_t* data,
    std::size_t size,
    double max_seconds,
    std::string_view content_type_hint,
    std::string_view origin_name_hint) {
    PreviewPcmResult result{};

    if (!data || size == 0U) {
        result.error = "Empty audio buffer";
        return result;
    }
    if (size > static_cast<std::size_t>(std::numeric_limits<UINT>::max())) {
        result.error = "Audio buffer exceeds SHCreateMemStream size limit";
        return result;
    }

    const double clamped_seconds = std::clamp(
        std::isfinite(max_seconds) ? max_seconds : kDefaultMaxDecodeSeconds,
        kMinDecodeSeconds,
        kMaxDecodeSeconds);

    // Declaration order enforces strict teardown: ComPtrs -> MFShutdown -> CoUninitialize.
    ComScope com;
    if (FAILED(com.hr)) {
        result.error = format_hr_error("CoInitializeEx", com.hr);
        return result;
    }

    MfScope mf;
    if (FAILED(mf.hr)) {
        result.error = format_hr_error("MFStartup", mf.hr);
        return result;
    }

    ComPtr<IStream> mem_stream;
    mem_stream.Attach(SHCreateMemStream(data, static_cast<UINT>(size)));
    if (!mem_stream) {
        result.error = "SHCreateMemStream failed to allocate in-memory IStream";
        return result;
    }

    ComPtr<IMFByteStream> byte_stream;
    HRESULT hr = MFCreateMFByteStreamOnStream(mem_stream.Get(), &byte_stream);
    if (FAILED(hr) || !byte_stream) {
        result.error = format_hr_error("MFCreateMFByteStreamOnStream", hr);
        return result;
    }

    // Hint container/MIME attributes on the in-memory IMFByteStream so Media Foundation's
    // Source Resolver selects the MPEG-4/AAC handler cleanly without any file on disk.
    const ContainerHints hints = resolve_container_hints(data, size, content_type_hint, origin_name_hint);
    ComPtr<IMFAttributes> bs_attrs;
    if (SUCCEEDED(byte_stream.As(&bs_attrs)) && bs_attrs) {
        static_cast<void>(bs_attrs->SetString(MF_BYTESTREAM_ORIGIN_NAME, hints.origin_name.c_str()));
        static_cast<void>(bs_attrs->SetString(MF_BYTESTREAM_CONTENT_TYPE, hints.content_type.c_str()));
    }

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromByteStream(byte_stream.Get(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        result.error = format_hr_error("MFCreateSourceReaderFromByteStream", hr);
        return result;
    }

    auto decode_reader = [&](IMFSourceReader* rdr) -> PreviewPcmResult {
        PreviewPcmResult out{};
        HRESULT rhr = rdr->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(rhr)) {
            out.error = format_hr_error("SetStreamSelection(ALL=FALSE)", rhr);
            return out;
        }
        rhr = rdr->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);
        if (FAILED(rhr)) {
            out.error = format_hr_error("SetStreamSelection(FIRST_AUDIO=TRUE)", rhr);
            return out;
        }

        // Request 32-bit IEEE float PCM; if rejected by a codec, fall back to 16-bit integer PCM.
        ComPtr<IMFMediaType> requested_type;
        rhr = MFCreateMediaType(&requested_type);
        if (FAILED(rhr) || !requested_type) {
            out.error = format_hr_error("MFCreateMediaType", rhr);
            return out;
        }
        rhr = requested_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (SUCCEEDED(rhr)) {
            rhr = requested_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        }
        if (SUCCEEDED(rhr)) {
            rhr = rdr->SetCurrentMediaType(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                nullptr,
                requested_type.Get());
        }
        if (FAILED(rhr)) {
            ComPtr<IMFMediaType> pcm_fallback_type;
            if (SUCCEEDED(MFCreateMediaType(&pcm_fallback_type)) && pcm_fallback_type) {
                HRESULT fb_hr = pcm_fallback_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                if (SUCCEEDED(fb_hr)) fb_hr = pcm_fallback_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                if (SUCCEEDED(fb_hr)) fb_hr = pcm_fallback_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16U);
                if (SUCCEEDED(fb_hr)) {
                    rhr = rdr->SetCurrentMediaType(
                        static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                        nullptr,
                        pcm_fallback_type.Get());
                }
            }
        }
        if (FAILED(rhr)) {
            out.error = format_hr_error("SetCurrentMediaType(Audio PCM/Float)", rhr);
            return out;
        }

        DecodedFormat fmt{};
        if (!read_media_type_format(rdr, fmt)) {
            out.error = "Unable to query decoded audio media type from IMFSourceReader";
            return out;
        }

        out.sample_rate_hz = fmt.sample_rate_hz;
        std::size_t max_frames = std::max<std::size_t>(
            1U, static_cast<std::size_t>(std::llround(fmt.sample_rate_hz * clamped_seconds)));
        out.stereo_lr.reserve(max_frames * 2U);

        std::size_t decoded_frames = 0U;
        for (;;) {
            DWORD stream_flags = 0U;
            LONGLONG timestamp = 0;
            ComPtr<IMFSample> sample;

            rhr = rdr->ReadSample(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                0U, nullptr, &stream_flags, &timestamp, &sample);
            if (FAILED(rhr)) {
                if (decoded_frames > 0U) break;
                out.error = format_hr_error("ReadSample", rhr);
                return out;
            }
            if ((stream_flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0U) {
                DecodedFormat updated_fmt{};
                if (read_media_type_format(rdr, updated_fmt)) {
                    fmt = updated_fmt;
                    if (decoded_frames == 0U) {
                        out.sample_rate_hz = fmt.sample_rate_hz;
                        max_frames = std::max<std::size_t>(
                            1U, static_cast<std::size_t>(std::llround(fmt.sample_rate_hz * clamped_seconds)));
                        out.stereo_lr.reserve(max_frames * 2U);
                    }
                }
            }
            if (sample && decoded_frames < max_frames) {
                ComPtr<IMFMediaBuffer> buffer;
                rhr = sample->ConvertToContiguousBuffer(&buffer);
                if (SUCCEEDED(rhr) && buffer) {
                    BYTE* raw_bytes = nullptr;
                    DWORD raw_len = 0U;
                    rhr = buffer->Lock(&raw_bytes, nullptr, &raw_len);
                    if (SUCCEEDED(rhr)) {
                        MediaBufferLockGuard lock_guard{buffer.Get(), true};
                        if (raw_bytes && raw_len > 0U) {
                            const std::size_t bytes_per_sample = static_cast<std::size_t>(fmt.bits_per_sample / 8U);
                            const std::size_t frame_stride = bytes_per_sample * static_cast<std::size_t>(fmt.channels);
                            if (frame_stride > 0U && raw_len >= frame_stride) {
                                const std::size_t frames_in_buf = static_cast<std::size_t>(raw_len) / frame_stride;
                                const std::size_t frames_to_copy = std::min(frames_in_buf, max_frames - decoded_frames);
                                for (std::size_t f = 0U; f < frames_to_copy; ++f) {
                                    const BYTE* frame_ptr = raw_bytes + f * frame_stride;
                                    const float left = read_sample_as_float(frame_ptr, fmt);
                                    const float right = (fmt.channels >= 2U)
                                        ? read_sample_as_float(frame_ptr + bytes_per_sample, fmt)
                                        : left;
                                    out.stereo_lr.push_back(left);
                                    out.stereo_lr.push_back(right);
                                }
                                decoded_frames += frames_to_copy;
                            }
                        }
                    }
                }
            }
            if ((stream_flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0U || decoded_frames >= max_frames) {
                break;
            }
        }
        if (out.stereo_lr.empty()) {
            out.error = "Media Foundation decoded zero audio frames from stream";
            return out;
        }
        out.ok = true;
        return out;
    };

    return decode_reader(reader.Get());
}

PreviewPcmResult PreviewLookaheadAnalyzer::decode_local_audio_file(
    std::string_view utf8_path,
    double max_seconds) {
    PreviewPcmResult result{};
    if (utf8_path.empty()) {
        result.error = "Local audio path is empty";
        return result;
    }

    const std::wstring wide_path = utf8_to_wide(utf8_path);
    if (wide_path.empty() || GetFileAttributesW(wide_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        result.error = "Local audio file does not exist or is not accessible";
        return result;
    }

    const double clamped_seconds = (std::isfinite(max_seconds) && max_seconds > 0.0)
        ? std::clamp(max_seconds, 0.5, 45.0)
        : 20.0;

    ComScope com;
    if (FAILED(com.hr)) {
        result.error = format_hr_error("CoInitializeEx", com.hr);
        return result;
    }
    MfScope mf;
    if (FAILED(mf.hr)) {
        result.error = format_hr_error("MFStartup", mf.hr);
        return result;
    }

    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(wide_path.c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        result.error = format_hr_error("MFCreateSourceReaderFromURL", hr);
        return result;
    }

    hr = reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(hr)) {
        result.error = format_hr_error("SetStreamSelection(ALL=FALSE)", hr);
        return result;
    }
    hr = reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);
    if (FAILED(hr)) {
        result.error = format_hr_error("SetStreamSelection(FIRST_AUDIO=TRUE)", hr);
        return result;
    }

    ComPtr<IMFMediaType> requested_type;
    hr = MFCreateMediaType(&requested_type);
    if (FAILED(hr) || !requested_type) {
        result.error = format_hr_error("MFCreateMediaType", hr);
        return result;
    }
    hr = requested_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = requested_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    if (SUCCEEDED(hr)) {
        hr = reader->SetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, requested_type.Get());
    }
    if (FAILED(hr)) {
        ComPtr<IMFMediaType> pcm_fallback_type;
        if (SUCCEEDED(MFCreateMediaType(&pcm_fallback_type)) && pcm_fallback_type) {
            HRESULT fb_hr = pcm_fallback_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            if (SUCCEEDED(fb_hr)) fb_hr = pcm_fallback_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            if (SUCCEEDED(fb_hr)) fb_hr = pcm_fallback_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16U);
            if (SUCCEEDED(fb_hr)) {
                hr = reader->SetCurrentMediaType(
                    static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, pcm_fallback_type.Get());
            }
        }
    }
    if (FAILED(hr)) {
        result.error = format_hr_error("SetCurrentMediaType(Local Audio)", hr);
        return result;
    }

    DecodedFormat fmt{};
    if (!read_media_type_format(reader.Get(), fmt)) {
        result.error = "Unable to query local audio format";
        return result;
    }

    result.sample_rate_hz = fmt.sample_rate_hz;
    std::size_t max_frames = std::max<std::size_t>(
        1U, static_cast<std::size_t>(std::llround(fmt.sample_rate_hz * clamped_seconds)));
    result.stereo_lr.reserve(max_frames * 2U);

    std::size_t decoded_frames = 0U;
    for (;;) {
        DWORD stream_flags = 0U;
        LONGLONG timestamp = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
            0U, nullptr, &stream_flags, &timestamp, &sample);
        if (FAILED(hr)) {
            if (decoded_frames > 0U) break;
            result.error = format_hr_error("ReadSample(Local)", hr);
            return result;
        }
        if ((stream_flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0U) {
            DecodedFormat updated_fmt{};
            if (read_media_type_format(reader.Get(), updated_fmt)) {
                fmt = updated_fmt;
                if (decoded_frames == 0U) {
                    result.sample_rate_hz = fmt.sample_rate_hz;
                    max_frames = std::max<std::size_t>(
                        1U, static_cast<std::size_t>(std::llround(fmt.sample_rate_hz * clamped_seconds)));
                    result.stereo_lr.reserve(max_frames * 2U);
                }
            }
        }
        if (sample && decoded_frames < max_frames) {
            ComPtr<IMFMediaBuffer> buffer;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)) && buffer) {
                BYTE* raw_bytes = nullptr;
                DWORD raw_len = 0U;
                if (SUCCEEDED(buffer->Lock(&raw_bytes, nullptr, &raw_len))) {
                    MediaBufferLockGuard lock_guard{buffer.Get(), true};
                    if (raw_bytes && raw_len > 0U) {
                        const std::size_t bytes_per_sample = static_cast<std::size_t>(fmt.bits_per_sample / 8U);
                        const std::size_t frame_stride = bytes_per_sample * static_cast<std::size_t>(fmt.channels);
                        if (frame_stride > 0U && raw_len >= frame_stride) {
                            const std::size_t frames_in_buf = static_cast<std::size_t>(raw_len) / frame_stride;
                            const std::size_t frames_to_copy = std::min(frames_in_buf, max_frames - decoded_frames);
                            for (std::size_t f = 0U; f < frames_to_copy; ++f) {
                                const BYTE* frame_ptr = raw_bytes + f * frame_stride;
                                const float left = read_sample_as_float(frame_ptr, fmt);
                                const float right = (fmt.channels >= 2U)
                                    ? read_sample_as_float(frame_ptr + bytes_per_sample, fmt)
                                    : left;
                                result.stereo_lr.push_back(left);
                                result.stereo_lr.push_back(right);
                            }
                            decoded_frames += frames_to_copy;
                        }
                    }
                }
            }
        }
        if ((stream_flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0U || decoded_frames >= max_frames) {
            break;
        }
    }

    if (result.stereo_lr.empty()) {
        result.error = "Media Foundation decoded zero audio frames from local file";
        return result;
    }
    result.ok = true;
    return result;
}

PreviewPcmResult PreviewLookaheadAnalyzer::fetch_and_decode(
    const std::string& title,
    const std::string& artist,
    std::uint32_t timeout_ms) const {
    PreviewPcmResult result{};

    const std::string clean_title = trim_ascii_ws(title);
    const std::string clean_artist = trim_ascii_ws(artist);
    if (clean_title.empty() && clean_artist.empty()) {
        result.error = "Track title and artist are both empty";
        return result;
    }

    const std::uint32_t effective_timeout_ms = (timeout_ms == 0U) ? default_timeout_ms_ : timeout_ms;

    std::string term = clean_title;
    if (!clean_artist.empty()) {
        if (!term.empty()) {
            term.push_back(' ');
        }
        term.append(clean_artist);
    }

    const std::string search_url =
        "https://itunes.apple.com/search?term=" + url_encode_utf8(term) +
        "&media=music&entity=song&limit=5";

    const HttpFetchResult search_resp = winhttp_get_https(
        search_url,
        effective_timeout_ms,
        kMaxSearchJsonBytes,
        L"Accept: application/json\r\n");
    if (!search_resp.ok) {
        result.error = search_resp.error;
        return result;
    }

    std::string match_error;
    const std::string preview_url = select_best_preview_url(
        search_resp.body,
        clean_title,
        clean_artist,
        match_error);
    if (preview_url.empty()) {
        result.error = match_error;
        return result;
    }

    const HttpFetchResult audio_resp = winhttp_get_https(
        preview_url,
        effective_timeout_ms,
        kMaxPreviewAudioBytes,
        L"Accept: audio/mp4, audio/*\r\n");
    if (!audio_resp.ok) {
        result.error = audio_resp.error;
        return result;
    }

    return decode_audio_memory(
        audio_resp.body.data(),
        audio_resp.body.size(),
        max_decode_seconds_,
        audio_resp.content_type,
        preview_url);
}

PreviewPcmResult fetch_and_decode_itunes_preview(
    const std::string& title,
    const std::string& artist,
    std::uint32_t timeout_ms) {
    const PreviewLookaheadAnalyzer analyzer(timeout_ms, PreviewLookaheadAnalyzer::kDefaultMaxDecodeSeconds);
    return analyzer.fetch_and_decode(title, artist, timeout_ms);
}

} // namespace betteram::win
