#include "presence_win32.hpp"

#include <ShObjIdl.h>
#include <combaseapi.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>

namespace betteram::win {

namespace {

// ============================================================================
// Existing Win32 Window Presence Sampling
// ============================================================================

[[nodiscard]] bool is_rect_fully_covered_by_above_windows(HWND target) noexcept {
    RECT target_rect{};
    if (!GetWindowRect(target, &target_rect)) return false;
    if (target_rect.right <= target_rect.left || target_rect.bottom <= target_rect.top) {
        return true;
    }

    HWND walker = GetWindow(target, GW_HWNDPREV);
    while (walker) {
        if (IsWindowVisible(walker) && !IsIconic(walker)) {
            const LONG_PTR ex = GetWindowLongPtrW(walker, GWL_EXSTYLE);
            const bool layered_transparent = (ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT);
            if (!layered_transparent) {
                RECT r{};
                if (GetWindowRect(walker, &r)) {
                    if (r.left <= target_rect.left && r.top <= target_rect.top &&
                        r.right >= target_rect.right && r.bottom >= target_rect.bottom) {
                        return true;
                    }
                }
            }
        }
        walker = GetWindow(walker, GW_HWNDPREV);
    }
    return false;
}

[[nodiscard]] bool query_reduced_motion() noexcept {
    BOOL client_anim = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &client_anim, 0)) {
        return client_anim == FALSE;
    }
    return false;
}

[[nodiscard]] bool query_battery_saver() noexcept {
    SYSTEM_POWER_STATUS sps{};
    if (GetSystemPowerStatus(&sps)) {
        return sps.SystemStatusFlag != 0;
    }
    return false;
}

[[nodiscard]] bool query_on_current_virtual_desktop(HWND hwnd) noexcept {
    IVirtualDesktopManager* vdm = nullptr;
    const HRESULT hr = CoCreateInstance(
        CLSID_VirtualDesktopManager,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&vdm));
    if (FAILED(hr) || !vdm) {
        return true; // Assume visible if COM unavailable in current apartment.
    }
    BOOL on_desktop = TRUE;
    const HRESULT qhr = vdm->IsWindowOnCurrentVirtualDesktop(hwnd, &on_desktop);
    vdm->Release();
    return FAILED(qhr) ? true : (on_desktop != FALSE);
}

// ============================================================================
// String, UTF-8, File I/O & URL Helpers
// ============================================================================

constexpr std::size_t kMaxHttpResponseBytes = 512U * 1024U;
constexpr std::size_t kMaxDiscordFrameBytes = 1024U * 1024U;
constexpr std::size_t kMaxArtworkCacheEntries = 2000U;
constexpr std::size_t kMaxScrobbleQueueEntries = 500U;
constexpr std::uint32_t kItunesTimeoutMs = 3500U;
constexpr std::uint32_t kLastFmTimeoutMs = 5000U;
constexpr double kNowPlayingDelaySec = 5.0;
constexpr double kMinScrobbleTrackSec = 30.0;
constexpr double kMaxScrobbleThresholdSec = 240.0;

[[nodiscard]] char ascii_tolower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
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

[[nodiscard]] std::string make_track_identity_key(const TrackPlaybackState& state) {
    return normalize_key_segment(state.artist) + "\x1F" +
           normalize_key_segment(state.title) + "\x1F" +
           normalize_key_segment(state.album);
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

// Clamps a UTF-8 string to Discord's [2..max_bytes] field limits without splitting multi-byte codepoints.
[[nodiscard]] std::string clamp_discord_field(std::string_view input, std::size_t max_bytes = 128U) {
    std::string s = trim_ascii_ws(input);
    if (s.empty()) {
        return {};
    }
    if (s.size() == 1U) {
        s.push_back(' ');
        return s;
    }
    if (s.size() <= max_bytes) {
        return s;
    }
    const std::size_t limit = (max_bytes > 3U) ? (max_bytes - 3U) : max_bytes;
    std::size_t cut = limit;
    while (cut > 0U && (static_cast<unsigned char>(s[cut]) & 0xC0U) == 0x80U) {
        --cut;
    }
    s.resize(cut);
    if (max_bytes > 3U) {
        s.append("...");
    }
    if (s.size() == 1U) {
        s.push_back(' ');
    }
    return s;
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

[[nodiscard]] std::int64_t current_unix_epoch_sec() noexcept {
    const auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
}

[[nodiscard]] double current_monotonic_sec() noexcept {
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(now.time_since_epoch()).count();
}

// ============================================================================
// WinHTTP HTTPS Client Helper (GET & POST)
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

struct HttpResponse {
    bool transport_ok{false};
    DWORD status_code{0};
    std::string body;
    std::string error;
};

[[nodiscard]] HttpResponse winhttp_request_https(
    const wchar_t* verb,
    std::string_view url_utf8,
    std::string_view request_body,
    const wchar_t* extra_headers,
    std::uint32_t timeout_ms,
    std::size_t max_response_bytes) {
    HttpResponse out{};

    const std::wstring url_w = utf8_to_wide(url_utf8);
    if (url_w.empty()) {
        out.error = "Invalid UTF-8 URL";
        return out;
    }

    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(url_w.c_str(), static_cast<DWORD>(url_w.size()), 0, &uc)) {
        out.error = "WinHttpCrackUrl failed (" + std::to_string(GetLastError()) + ")";
        return out;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS || !uc.lpszHostName || uc.dwHostNameLength == 0U) {
        out.error = "HTTPS URL with valid host required";
        return out;
    }

    const std::wstring host_w(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path_w = (uc.lpszUrlPath && uc.dwUrlPathLength > 0U)
                              ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength)
                              : std::wstring(L"/");
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0U) {
        path_w.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    const std::uint32_t clamped_timeout = std::clamp(timeout_ms, 250U, 20000U);
    const int timeout_i = static_cast<int>(clamped_timeout);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(clamped_timeout);

    WinHttpHandle session(WinHttpOpen(
        L"BetterAM/1.0 (Windows)",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0));
    if (!session) {
        session = WinHttpHandle(WinHttpOpen(
            L"BetterAM/1.0 (Windows)",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0));
    }
    if (!session) {
        out.error = "WinHttpOpen failed (" + std::to_string(GetLastError()) + ")";
        return out;
    }

    static_cast<void>(WinHttpSetTimeouts(session.handle, timeout_i, timeout_i, timeout_i, timeout_i));

    WinHttpHandle connect(WinHttpConnect(session.handle, host_w.c_str(), uc.nPort, 0));
    if (!connect) {
        out.error = "WinHttpConnect failed (" + std::to_string(GetLastError()) + ")";
        return out;
    }

    WinHttpHandle request(WinHttpOpenRequest(
        connect.handle,
        verb,
        path_w.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE));
    if (!request) {
        out.error = "WinHttpOpenRequest failed (" + std::to_string(GetLastError()) + ")";
        return out;
    }

    static_cast<void>(WinHttpSetTimeouts(request.handle, timeout_i, timeout_i, timeout_i, timeout_i));

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    if (!WinHttpSetOption(
            request.handle,
            WINHTTP_OPTION_REDIRECT_POLICY,
            &redirect_policy,
            sizeof(redirect_policy))) {
        out.error = "WinHttpSetOption(REDIRECT_POLICY) failed (" + std::to_string(GetLastError()) + ")";
        return out;
    }

    const LPCWSTR headers = (extra_headers && *extra_headers) ? extra_headers : WINHTTP_NO_ADDITIONAL_HEADERS;
    const DWORD headers_len = (extra_headers && *extra_headers) ? static_cast<DWORD>(-1L) : 0U;

    if (request_body.size() > static_cast<std::size_t>(std::numeric_limits<DWORD>::max())) {
        out.error = "Request body too large";
        return out;
    }

    std::string body_copy(request_body);
    LPVOID body_ptr = body_copy.empty() ? WINHTTP_NO_REQUEST_DATA : static_cast<LPVOID>(body_copy.data());
    const DWORD body_len = static_cast<DWORD>(body_copy.size());

    if (!WinHttpSendRequest(request.handle, headers, headers_len, body_ptr, body_len, body_len, 0)) {
        out.error = "WinHttpSendRequest failed (" + std::to_string(GetLastError()) + ")";
        return out;
    }

    if (!WinHttpReceiveResponse(request.handle, nullptr)) {
        out.error = "WinHttpReceiveResponse failed (" + std::to_string(GetLastError()) + ")";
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
        out.error = "WinHttpQueryHeaders failed (" + std::to_string(GetLastError()) + ")";
        return out;
    }
    out.status_code = status_code;

    for (;;) {
        if (std::chrono::steady_clock::now() > deadline) {
            out.error = "WinHTTP response read timed out";
            return out;
        }

        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.handle, &available)) {
            out.error = "WinHttpQueryDataAvailable failed (" + std::to_string(GetLastError()) + ")";
            return out;
        }
        if (available == 0U) {
            break;
        }

        const std::size_t chunk = std::min<std::size_t>(available, 32U * 1024U);
        if (out.body.size() + chunk > max_response_bytes) {
            out.error = "HTTP response exceeded max size";
            return out;
        }

        const std::size_t prev = out.body.size();
        out.body.resize(prev + chunk);
        DWORD bytes_read = 0;
        if (!WinHttpReadData(request.handle, out.body.data() + prev, static_cast<DWORD>(chunk), &bytes_read)) {
            out.body.resize(prev);
            out.error = "WinHttpReadData failed (" + std::to_string(GetLastError()) + ")";
            return out;
        }
        out.body.resize(prev + bytes_read);
        if (bytes_read == 0U) {
            break;
        }
    }

    out.transport_ok = true;
    return out;
}

// ============================================================================
// iTunes Search API Artwork Lookup
// ============================================================================

[[nodiscard]] std::string query_itunes_artwork_https(
    std::string_view title,
    std::string_view artist,
    std::string_view album) {
    std::string term;
    const std::string artist_t = trim_ascii_ws(artist);
    const std::string title_t = trim_ascii_ws(title);
    const std::string album_t = trim_ascii_ws(album);

    if (!artist_t.empty()) {
        term = artist_t;
    }
    if (!title_t.empty()) {
        if (!term.empty()) term.push_back(' ');
        term.append(title_t);
    } else if (!album_t.empty()) {
        if (!term.empty()) term.push_back(' ');
        term.append(album_t);
    }
    if (term.empty()) {
        return {};
    }

    const std::string url =
        "https://itunes.apple.com/search?term=" + url_encode_utf8(term) + "&entity=song&limit=1";

    const HttpResponse resp = winhttp_request_https(
        L"GET",
        url,
        {},
        L"Accept: application/json\r\n",
        kItunesTimeoutMs,
        kMaxHttpResponseBytes);
    if (!resp.transport_ok || resp.status_code < 200U || resp.status_code >= 300U || resp.body.empty()) {
        return {};
    }

    const auto parsed = nlohmann::json::parse(resp.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return {};
    }
    const auto results_it = parsed.find("results");
    if (results_it == parsed.end() || !results_it->is_array() || results_it->empty()) {
        return {};
    }
    const auto& first = (*results_it)[0];
    if (!first.is_object()) {
        return {};
    }

    for (const char* key : {"artworkUrl100", "artworkUrl60", "artworkUrl30"}) {
        const auto it = first.find(key);
        if (it != first.end() && it->is_string()) {
            const std::string upgraded = upgrade_itunes_artwork_url(it->get<std::string>());
            if (upgraded.starts_with("https://")) {
                return upgraded;
            }
        }
    }
    return {};
}

// ============================================================================
// Last.fm Web Services 2.0 HTTP Helpers
// ============================================================================

struct LastFmCallResult {
    bool ok{false};
    bool permanent_error{false};
    int lfm_error_code{0};
    std::string error_message;
    nlohmann::json body;
};

[[nodiscard]] bool is_permanent_lastfm_error(int code) noexcept {
    // 4: Auth failed, 6: Invalid params, 9: Invalid session key, 10: Invalid API key,
    // 13: Invalid method signature, 14: Unauthorized token, 15: Token expired, 26: Suspended API key.
    switch (code) {
        case 4:
        case 6:
        case 9:
        case 10:
        case 13:
        case 14:
        case 15:
        case 26:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] LastFmCallResult post_lastfm_signed(
    const std::map<std::string, std::string>& signed_params,
    std::string_view api_secret) {
    LastFmCallResult out{};

    const std::string api_sig = compute_lastfm_api_sig(signed_params, api_secret);

    std::string form_body;
    form_body.reserve(256U);
    for (const auto& [k, v] : signed_params) {
        if (!form_body.empty()) {
            form_body.push_back('&');
        }
        form_body.append(url_encode_utf8(k));
        form_body.push_back('=');
        form_body.append(url_encode_utf8(v));
    }
    if (!form_body.empty()) {
        form_body.push_back('&');
    }
    form_body.append("api_sig=");
    form_body.append(api_sig);
    form_body.append("&format=json");

    const HttpResponse resp = winhttp_request_https(
        L"POST",
        "https://ws.audioscrobbler.com/2.0/",
        form_body,
        L"Content-Type: application/x-www-form-urlencoded; charset=utf-8\r\nAccept: application/json\r\n",
        kLastFmTimeoutMs,
        kMaxHttpResponseBytes);

    if (!resp.transport_ok) {
        out.error_message = resp.error.empty() ? "Network request failed" : resp.error;
        return out;
    }

    auto parsed = nlohmann::json::parse(resp.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        out.error_message = "Invalid JSON response from Last.fm (HTTP " + std::to_string(resp.status_code) + ")";
        return out;
    }

    if (const auto err_it = parsed.find("error"); err_it != parsed.end() && err_it->is_number_integer()) {
        out.lfm_error_code = err_it->get<int>();
        out.permanent_error = is_permanent_lastfm_error(out.lfm_error_code);
        if (const auto msg_it = parsed.find("message"); msg_it != parsed.end() && msg_it->is_string()) {
            out.error_message = msg_it->get<std::string>();
        } else {
            out.error_message = "Last.fm API error " + std::to_string(out.lfm_error_code);
        }
        out.body = std::move(parsed);
        return out;
    }

    if (resp.status_code < 200U || resp.status_code >= 300U) {
        out.error_message = "Last.fm HTTP status " + std::to_string(resp.status_code);
        out.body = std::move(parsed);
        return out;
    }

    out.ok = true;
    out.body = std::move(parsed);
    return out;
}

[[nodiscard]] LastFmCallResult send_lastfm_now_playing(
    const SocialConfig& cfg,
    const TrackPlaybackState& track) {
    std::map<std::string, std::string> params;
    params["method"] = "track.updateNowPlaying";
    params["api_key"] = cfg.lastfm_api_key;
    params["sk"] = cfg.lastfm_session_key;
    params["artist"] = trim_ascii_ws(track.artist);
    params["track"] = trim_ascii_ws(track.title);
    const std::string album_t = trim_ascii_ws(track.album);
    if (!album_t.empty()) {
        params["album"] = album_t;
    }
    if (std::isfinite(track.duration_sec) && track.duration_sec >= 1.0) {
        params["duration"] = std::to_string(static_cast<std::int64_t>(std::llround(track.duration_sec)));
    }
    return post_lastfm_signed(params, cfg.lastfm_api_secret);
}

[[nodiscard]] LastFmCallResult send_lastfm_scrobble(
    const SocialConfig& cfg,
    const PendingScrobble& item) {
    std::map<std::string, std::string> params;
    params["method"] = "track.scrobble";
    params["api_key"] = cfg.lastfm_api_key;
    params["sk"] = cfg.lastfm_session_key;
    params["artist"] = item.artist;
    params["track"] = item.track;
    params["timestamp"] = std::to_string(item.timestamp_unix);
    if (!item.album.empty()) {
        params["album"] = item.album;
    }
    if (std::isfinite(item.duration_sec) && item.duration_sec >= 1.0) {
        params["duration"] = std::to_string(static_cast<std::int64_t>(std::llround(item.duration_sec)));
    }
    return post_lastfm_signed(params, cfg.lastfm_api_secret);
}

[[nodiscard]] bool lastfm_has_credentials(const SocialConfig& cfg) noexcept {
    return !cfg.lastfm_api_key.empty() &&
           !cfg.lastfm_api_secret.empty() &&
           !cfg.lastfm_session_key.empty();
}

// ============================================================================
// Discord Windows Named Pipe Client (\\.\pipe\discord-ipc-0..9)
// ============================================================================

class DiscordIpcPipeClient {
public:
    DiscordIpcPipeClient() = default;
    ~DiscordIpcPipeClient() { close(); }

    DiscordIpcPipeClient(const DiscordIpcPipeClient&) = delete;
    DiscordIpcPipeClient& operator=(const DiscordIpcPipeClient&) = delete;

    [[nodiscard]] bool is_connected() const noexcept {
        return pipe_ != INVALID_HANDLE_VALUE;
    }

    [[nodiscard]] const std::string& connected_client_id() const noexcept {
        return connected_client_id_;
    }

    void close() noexcept {
        if (pipe_ != INVALID_HANDLE_VALUE) {
            CloseHandle(pipe_);
            pipe_ = INVALID_HANDLE_VALUE;
        }
        connected_client_id_.clear();
    }

    [[nodiscard]] bool connect(std::string_view client_id, const std::atomic<bool>& stop_flag) {
        close();

        const std::string effective_id =
            client_id.empty() ? std::string(kDefaultDiscordClientId) : std::string(client_id);

        for (int index = 0; index <= 9; ++index) {
            if (stop_flag.load(std::memory_order_relaxed)) {
                return false;
            }

            const std::wstring pipe_path = L"\\\\.\\pipe\\discord-ipc-" + std::to_wstring(index);
            HANDLE h = CreateFileW(
                pipe_path.c_str(),
                GENERIC_READ | GENERIC_WRITE,
                0,
                nullptr,
                OPEN_EXISTING,
                0,
                nullptr);
            if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
                if (WaitNamedPipeW(pipe_path.c_str(), 120U)) {
                    h = CreateFileW(
                        pipe_path.c_str(),
                        GENERIC_READ | GENERIC_WRITE,
                        0,
                        nullptr,
                        OPEN_EXISTING,
                        0,
                        nullptr);
                }
            }
            if (h == INVALID_HANDLE_VALUE) {
                continue;
            }

            pipe_ = h;
            const std::string handshake_json = build_discord_handshake_json(effective_id);
            if (!send_frame(DiscordIpcOpcode::Handshake, handshake_json)) {
                close();
                continue;
            }

            DecodedDiscordIpcFrame reply{};
            if (!read_frame_with_timeout(1500U, stop_flag, reply)) {
                close();
                continue;
            }

            if (reply.opcode != DiscordIpcOpcode::Frame) {
                close();
                continue;
            }

            const auto parsed = nlohmann::json::parse(reply.payload, nullptr, false);
            if (!parsed.is_discarded() && parsed.is_object()) {
                if (const auto evt = parsed.find("evt"); evt != parsed.end() && evt->is_string()) {
                    if (evt->get<std::string>() == "ERROR") {
                        close();
                        continue;
                    }
                }
            }

            connected_client_id_ = effective_id;
            return true;
        }

        return false;
    }

    [[nodiscard]] bool send_frame(DiscordIpcOpcode opcode, std::string_view json_payload) {
        if (pipe_ == INVALID_HANDLE_VALUE) {
            return false;
        }
        const std::vector<std::uint8_t> frame = encode_discord_ipc_frame(opcode, json_payload);
        std::size_t offset = 0U;
        while (offset < frame.size()) {
            const std::size_t remaining = frame.size() - offset;
            const DWORD to_write = static_cast<DWORD>(std::min<std::size_t>(remaining, 64U * 1024U));
            DWORD written = 0;
            if (!WriteFile(pipe_, frame.data() + offset, to_write, &written, nullptr) || written == 0U) {
                close();
                return false;
            }
            offset += static_cast<std::size_t>(written);
        }
        return true;
    }

    // Non-blocking drain of pending Discord IPC frames; handles PING -> PONG and detects CLOSE/disconnect.
    [[nodiscard]] bool poll_incoming(const std::atomic<bool>& stop_flag) {
        if (pipe_ == INVALID_HANDLE_VALUE) {
            return false;
        }

        for (int guard = 0; guard < 16; ++guard) {
            DWORD avail = 0;
            if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) {
                close();
                return false;
            }
            if (avail < 8U) {
                return true;
            }

            DecodedDiscordIpcFrame msg{};
            if (!read_frame_with_timeout(250U, stop_flag, msg)) {
                close();
                return false;
            }
            if (msg.opcode == DiscordIpcOpcode::Ping) {
                if (!send_frame(DiscordIpcOpcode::Pong, msg.payload)) {
                    return false;
                }
            } else if (msg.opcode == DiscordIpcOpcode::Close) {
                close();
                return false;
            }
        }
        return true;
    }

private:
    [[nodiscard]] bool read_exact_with_timeout(
        std::uint8_t* dst,
        std::size_t count,
        std::uint32_t timeout_ms,
        const std::atomic<bool>& stop_flag) {
        if (pipe_ == INVALID_HANDLE_VALUE) {
            return false;
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::size_t got = 0U;
        while (got < count) {
            if (stop_flag.load(std::memory_order_relaxed)) {
                return false;
            }
            DWORD avail = 0;
            if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) {
                return false;
            }
            if (avail == 0U) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                continue;
            }
            const std::size_t want = std::min<std::size_t>(count - got, static_cast<std::size_t>(avail));
            DWORD read_now = 0;
            if (!ReadFile(pipe_, dst + got, static_cast<DWORD>(want), &read_now, nullptr) || read_now == 0U) {
                return false;
            }
            got += static_cast<std::size_t>(read_now);
        }
        return true;
    }

    [[nodiscard]] bool read_frame_with_timeout(
        std::uint32_t timeout_ms,
        const std::atomic<bool>& stop_flag,
        DecodedDiscordIpcFrame& out) {
        std::array<std::uint8_t, 8> header{};
        if (!read_exact_with_timeout(header.data(), header.size(), timeout_ms, stop_flag)) {
            return false;
        }

        const std::uint32_t raw_op =
            static_cast<std::uint32_t>(header[0]) |
            (static_cast<std::uint32_t>(header[1]) << 8U) |
            (static_cast<std::uint32_t>(header[2]) << 16U) |
            (static_cast<std::uint32_t>(header[3]) << 24U);
        const std::uint32_t payload_len =
            static_cast<std::uint32_t>(header[4]) |
            (static_cast<std::uint32_t>(header[5]) << 8U) |
            (static_cast<std::uint32_t>(header[6]) << 16U) |
            (static_cast<std::uint32_t>(header[7]) << 24U);

        if (raw_op > static_cast<std::uint32_t>(DiscordIpcOpcode::Pong) ||
            payload_len > kMaxDiscordFrameBytes) {
            return false;
        }

        std::string payload(payload_len, '\0');
        if (payload_len > 0U) {
            if (!read_exact_with_timeout(
                    reinterpret_cast<std::uint8_t*>(payload.data()),
                    payload_len,
                    timeout_ms,
                    stop_flag)) {
                return false;
            }
        }

        out.ok = true;
        out.opcode = static_cast<DiscordIpcOpcode>(raw_op);
        out.payload_length = payload_len;
        out.payload = std::move(payload);
        return true;
    }

    HANDLE pipe_{INVALID_HANDLE_VALUE};
    std::string connected_client_id_;
};

} // namespace

// ============================================================================
// Existing Win32 Window Presence Implementation
// ============================================================================

betteram::core::PresenceInput sample_window_presence(HWND hwnd, bool playback_active) noexcept {
    betteram::core::PresenceInput out{};
    out.playback_active = playback_active;
    out.reduced_motion = query_reduced_motion();
    out.battery_saver = query_battery_saver();

    if (!hwnd || !IsWindow(hwnd)) {
        out.window_visible = false;
        return out;
    }

    out.window_visible = (IsWindowVisible(hwnd) != FALSE);
    out.window_minimized = (IsIconic(hwnd) != FALSE);
    if (!out.window_visible || out.window_minimized) {
        return out;
    }

    out.on_current_desktop = query_on_current_virtual_desktop(hwnd);
    out.window_occluded = is_rect_fully_covered_by_above_windows(hwnd);
    return out;
}

// ============================================================================
// Paths, MD5, Last.fm Signing & Scrobble Threshold
// ============================================================================

std::filesystem::path default_betteram_data_dir() {
    DWORD needed = GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0);
    if (needed > 1U) {
        std::wstring profile(static_cast<std::size_t>(needed), L'\0');
        const DWORD written = GetEnvironmentVariableW(L"USERPROFILE", profile.data(), needed);
        if (written > 0U && written < needed) {
            profile.resize(static_cast<std::size_t>(written));
            return std::filesystem::path(profile) / L".betteram";
        }
    }
    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec && !cwd.empty()) {
        return cwd / L".betteram";
    }
    return std::filesystem::path(L".betteram");
}

std::string md5_hex(std::string_view input) {
    static constexpr std::array<std::uint32_t, 64> kTable = {
        0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU,
        0xf57c0fafU, 0x4787c62aU, 0xa8304613U, 0xfd469501U,
        0x698098d8U, 0x8b44f7afU, 0xffff5bb1U, 0x895cd7beU,
        0x6b901122U, 0xfd987193U, 0xa679438eU, 0x49b40821U,
        0xf61e2562U, 0xc040b340U, 0x265e5a51U, 0xe9b6c7aaU,
        0xd62f105dU, 0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U,
        0x21e1cde6U, 0xc33707d6U, 0xf4d50d87U, 0x455a14edU,
        0xa9e3e905U, 0xfcefa3f8U, 0x676f02d9U, 0x8d2a4c8aU,
        0xfffa3942U, 0x8771f681U, 0x6d9d6122U, 0xfde5380cU,
        0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U,
        0x289b7ec6U, 0xeaa127faU, 0xd4ef3085U, 0x04881d05U,
        0xd9d4d039U, 0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U,
        0xf4292244U, 0x432aff97U, 0xab9423a7U, 0xfc93a039U,
        0x655b59c3U, 0x8f0ccc92U, 0xffeff47dU, 0x85845dd1U,
        0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U,
        0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU, 0xeb86d391U
    };

    std::vector<std::uint8_t> msg;
    msg.reserve(input.size() + 72U);
    for (const char c : input) {
        msg.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(c)));
    }

    const std::uint64_t bit_len = static_cast<std::uint64_t>(input.size()) * 8ULL;
    msg.push_back(0x80U);
    while ((msg.size() % 64U) != 56U) {
        msg.push_back(0x00U);
    }
    for (unsigned int i = 0U; i < 8U; ++i) {
        msg.push_back(static_cast<std::uint8_t>((bit_len >> (i * 8U)) & 0xFFULL));
    }

    std::uint32_t a0 = 0x67452301U;
    std::uint32_t b0 = 0xEFCDAB89U;
    std::uint32_t c0 = 0x98BADCFEU;
    std::uint32_t d0 = 0x10325476U;

    // Explicit 4-round RFC 1321 steps with std::rotl (avoids MSVC /O2 miscompilation on branchy loop).
    auto step_f = [](std::uint32_t& a, std::uint32_t b, std::uint32_t c, std::uint32_t d,
                     std::uint32_t x, int s, std::uint32_t t) noexcept {
        a = b + std::rotl(a + ((b & c) | ((~b) & d)) + x + t, s);
    };
    auto step_g = [](std::uint32_t& a, std::uint32_t b, std::uint32_t c, std::uint32_t d,
                     std::uint32_t x, int s, std::uint32_t t) noexcept {
        a = b + std::rotl(a + ((d & b) | ((~d) & c)) + x + t, s);
    };
    auto step_h = [](std::uint32_t& a, std::uint32_t b, std::uint32_t c, std::uint32_t d,
                     std::uint32_t x, int s, std::uint32_t t) noexcept {
        a = b + std::rotl(a + (b ^ c ^ d) + x + t, s);
    };
    auto step_i = [](std::uint32_t& a, std::uint32_t b, std::uint32_t c, std::uint32_t d,
                     std::uint32_t x, int s, std::uint32_t t) noexcept {
        a = b + std::rotl(a + (c ^ (b | (~d))) + x + t, s);
    };

    for (std::size_t chunk = 0U; chunk < msg.size(); chunk += 64U) {
        std::array<std::uint32_t, 16> m{};
        for (std::size_t j = 0U; j < 16U; ++j) {
            const std::size_t off = chunk + j * 4U;
            m[j] = static_cast<std::uint32_t>(msg[off]) |
                   (static_cast<std::uint32_t>(msg[off + 1U]) << 8U) |
                   (static_cast<std::uint32_t>(msg[off + 2U]) << 16U) |
                   (static_cast<std::uint32_t>(msg[off + 3U]) << 24U);
        }

        std::uint32_t a = a0;
        std::uint32_t b = b0;
        std::uint32_t c = c0;
        std::uint32_t d = d0;

        // Round 1
        step_f(a, b, c, d, m[ 0],  7, kTable[ 0]); step_f(d, a, b, c, m[ 1], 12, kTable[ 1]);
        step_f(c, d, a, b, m[ 2], 17, kTable[ 2]); step_f(b, c, d, a, m[ 3], 22, kTable[ 3]);
        step_f(a, b, c, d, m[ 4],  7, kTable[ 4]); step_f(d, a, b, c, m[ 5], 12, kTable[ 5]);
        step_f(c, d, a, b, m[ 6], 17, kTable[ 6]); step_f(b, c, d, a, m[ 7], 22, kTable[ 7]);
        step_f(a, b, c, d, m[ 8],  7, kTable[ 8]); step_f(d, a, b, c, m[ 9], 12, kTable[ 9]);
        step_f(c, d, a, b, m[10], 17, kTable[10]); step_f(b, c, d, a, m[11], 22, kTable[11]);
        step_f(a, b, c, d, m[12],  7, kTable[12]); step_f(d, a, b, c, m[13], 12, kTable[13]);
        step_f(c, d, a, b, m[14], 17, kTable[14]); step_f(b, c, d, a, m[15], 22, kTable[15]);

        // Round 2
        step_g(a, b, c, d, m[ 1],  5, kTable[16]); step_g(d, a, b, c, m[ 6],  9, kTable[17]);
        step_g(c, d, a, b, m[11], 14, kTable[18]); step_g(b, c, d, a, m[ 0], 20, kTable[19]);
        step_g(a, b, c, d, m[ 5],  5, kTable[20]); step_g(d, a, b, c, m[10],  9, kTable[21]);
        step_g(c, d, a, b, m[15], 14, kTable[22]); step_g(b, c, d, a, m[ 4], 20, kTable[23]);
        step_g(a, b, c, d, m[ 9],  5, kTable[24]); step_g(d, a, b, c, m[14],  9, kTable[25]);
        step_g(c, d, a, b, m[ 3], 14, kTable[26]); step_g(b, c, d, a, m[ 8], 20, kTable[27]);
        step_g(a, b, c, d, m[13],  5, kTable[28]); step_g(d, a, b, c, m[ 2],  9, kTable[29]);
        step_g(c, d, a, b, m[ 7], 14, kTable[30]); step_g(b, c, d, a, m[12], 20, kTable[31]);

        // Round 3
        step_h(a, b, c, d, m[ 5],  4, kTable[32]); step_h(d, a, b, c, m[ 8], 11, kTable[33]);
        step_h(c, d, a, b, m[11], 16, kTable[34]); step_h(b, c, d, a, m[14], 23, kTable[35]);
        step_h(a, b, c, d, m[ 1],  4, kTable[36]); step_h(d, a, b, c, m[ 4], 11, kTable[37]);
        step_h(c, d, a, b, m[ 7], 16, kTable[38]); step_h(b, c, d, a, m[10], 23, kTable[39]);
        step_h(a, b, c, d, m[13],  4, kTable[40]); step_h(d, a, b, c, m[ 0], 11, kTable[41]);
        step_h(c, d, a, b, m[ 3], 16, kTable[42]); step_h(b, c, d, a, m[ 6], 23, kTable[43]);
        step_h(a, b, c, d, m[ 9],  4, kTable[44]); step_h(d, a, b, c, m[12], 11, kTable[45]);
        step_h(c, d, a, b, m[15], 16, kTable[46]); step_h(b, c, d, a, m[ 2], 23, kTable[47]);

        // Round 4
        step_i(a, b, c, d, m[ 0],  6, kTable[48]); step_i(d, a, b, c, m[ 7], 10, kTable[49]);
        step_i(c, d, a, b, m[14], 15, kTable[50]); step_i(b, c, d, a, m[ 5], 21, kTable[51]);
        step_i(a, b, c, d, m[12],  6, kTable[52]); step_i(d, a, b, c, m[ 3], 10, kTable[53]);
        step_i(c, d, a, b, m[10], 15, kTable[54]); step_i(b, c, d, a, m[ 1], 21, kTable[55]);
        step_i(a, b, c, d, m[ 8],  6, kTable[56]); step_i(d, a, b, c, m[15], 10, kTable[57]);
        step_i(c, d, a, b, m[ 6], 15, kTable[58]); step_i(b, c, d, a, m[13], 21, kTable[59]);
        step_i(a, b, c, d, m[ 4],  6, kTable[60]); step_i(d, a, b, c, m[11], 10, kTable[61]);
        step_i(c, d, a, b, m[ 2], 15, kTable[62]); step_i(b, c, d, a, m[ 9], 21, kTable[63]);

        a0 += a;
        b0 += b;
        c0 += c;
        d0 += d;
    }

    const std::array<std::uint32_t, 4> words = {a0, b0, c0, d0};
    static constexpr char kHex[] = "0123456789abcdef";
    std::string digest;
    digest.reserve(32U);
    for (const std::uint32_t w : words) {
        for (unsigned int byte_idx = 0U; byte_idx < 4U; ++byte_idx) {
            const std::uint8_t b = static_cast<std::uint8_t>((w >> (byte_idx * 8U)) & 0xFFU);
            digest.push_back(kHex[(b >> 4U) & 0x0FU]);
            digest.push_back(kHex[b & 0x0FU]);
        }
    }
    return digest;
}

std::string compute_lastfm_api_sig(
    const std::map<std::string, std::string>& params,
    std::string_view api_secret) {
    std::string canonical;
    canonical.reserve(256U);
    for (const auto& [key, value] : params) {
        if (key == "format" || key == "callback") {
            continue;
        }
        canonical.append(key);
        canonical.append(value);
    }
    canonical.append(api_secret);
    return md5_hex(canonical);
}

double compute_scrobble_threshold_sec(double duration_sec) noexcept {
    if (!std::isfinite(duration_sec) || duration_sec < kMinScrobbleTrackSec) {
        return -1.0;
    }
    return std::min(duration_sec * 0.5, kMaxScrobbleThresholdSec);
}

// ============================================================================
// Discord IPC Framing & JSON Payloads
// ============================================================================

std::vector<std::uint8_t> encode_discord_ipc_frame(
    DiscordIpcOpcode opcode,
    std::string_view json_payload) {
    const std::uint32_t op = static_cast<std::uint32_t>(opcode);
    const std::uint32_t len = static_cast<std::uint32_t>(json_payload.size());

    std::vector<std::uint8_t> out;
    out.resize(8U + json_payload.size());

    out[0] = static_cast<std::uint8_t>(op & 0xFFU);
    out[1] = static_cast<std::uint8_t>((op >> 8U) & 0xFFU);
    out[2] = static_cast<std::uint8_t>((op >> 16U) & 0xFFU);
    out[3] = static_cast<std::uint8_t>((op >> 24U) & 0xFFU);

    out[4] = static_cast<std::uint8_t>(len & 0xFFU);
    out[5] = static_cast<std::uint8_t>((len >> 8U) & 0xFFU);
    out[6] = static_cast<std::uint8_t>((len >> 16U) & 0xFFU);
    out[7] = static_cast<std::uint8_t>((len >> 24U) & 0xFFU);

    if (!json_payload.empty()) {
        std::memcpy(out.data() + 8U, json_payload.data(), json_payload.size());
    }
    return out;
}

DecodedDiscordIpcFrame decode_discord_ipc_frame(const std::uint8_t* data, std::size_t size) {
    DecodedDiscordIpcFrame out{};
    if (!data || size < 8U) {
        return out;
    }

    const std::uint32_t raw_op =
        static_cast<std::uint32_t>(data[0]) |
        (static_cast<std::uint32_t>(data[1]) << 8U) |
        (static_cast<std::uint32_t>(data[2]) << 16U) |
        (static_cast<std::uint32_t>(data[3]) << 24U);
    const std::uint32_t payload_len =
        static_cast<std::uint32_t>(data[4]) |
        (static_cast<std::uint32_t>(data[5]) << 8U) |
        (static_cast<std::uint32_t>(data[6]) << 16U) |
        (static_cast<std::uint32_t>(data[7]) << 24U);

    if (raw_op > static_cast<std::uint32_t>(DiscordIpcOpcode::Pong)) {
        return out;
    }
    if (payload_len > size - 8U) {
        return out;
    }

    out.ok = true;
    out.opcode = static_cast<DiscordIpcOpcode>(raw_op);
    out.payload_length = payload_len;
    out.payload.assign(reinterpret_cast<const char*>(data + 8U), payload_len);
    return out;
}

std::string build_discord_handshake_json(std::string_view client_id) {
    const std::string effective_id =
        client_id.empty() ? std::string(kDefaultDiscordClientId) : std::string(client_id);
    nlohmann::json j = {
        {"v", 1},
        {"client_id", effective_id}
    };
    return j.dump();
}

std::string build_discord_set_activity_json(
    const TrackPlaybackState& track,
    std::string_view artwork_url,
    std::int64_t now_epoch_sec,
    std::uint32_t pid,
    std::string_view nonce) {
    nlohmann::json activity = nlohmann::json::object();
    activity["type"] = 2; // Listening
    activity["status_display_type"] = 1; // Show artist/track in member list cleanly

    const std::string details = clamp_discord_field(track.title);
    if (!details.empty()) {
        activity["details"] = details;
    }

    const std::string artist_t = trim_ascii_ws(track.artist);
    const std::string album_t = trim_ascii_ws(track.album);
    // Clean 3-line official Discord Listening hierarchy (no duplicate album name!):
    //   Line 1 (details):    Song Title
    //   Line 2 (state):      Artist
    //   Line 3 (large_text): Album
    std::string raw_state = !artist_t.empty() ? artist_t : album_t;
    const std::string state_field = clamp_discord_field(raw_state);
    if (!state_field.empty()) {
        activity["state"] = state_field;
    }

    // Build clickable Apple Music URL for the song (for details_url, large_url & "Listen on Apple Music" button).
    std::string search_q;
    if (!artist_t.empty()) search_q += artist_t;
    if (!details.empty()) {
        if (!search_q.empty()) search_q.push_back(' ');
        search_q += details;
    }
    const std::string listen_url = !search_q.empty()
                                       ? ("https://music.apple.com/search?term=" + url_encode_utf8(search_q))
                                       : std::string("https://music.apple.com/");
    if (!details.empty() && listen_url.size() <= 256U) {
        activity["details_url"] = listen_url;
    }

    if (track.is_playing && std::isfinite(track.duration_sec) && track.duration_sec > 0.0) {
        const double safe_pos = std::isfinite(track.position_sec)
                                    ? std::clamp(track.position_sec, 0.0, track.duration_sec)
                                    : 0.0;
        const std::int64_t start_ts = now_epoch_sec - static_cast<std::int64_t>(std::llround(safe_pos));
        const std::int64_t end_ts = start_ts + static_cast<std::int64_t>(std::llround(track.duration_sec));
        activity["timestamps"] = {
            {"start", start_ts},
            {"end", end_ts}
        };
    }

    nlohmann::json assets = nlohmann::json::object();
    const bool has_custom_art =
        !artwork_url.empty() && (artwork_url.starts_with("https://") || artwork_url.starts_with("http://"));
    assets["large_image"] = has_custom_art ? std::string(artwork_url) : std::string(kAppleMusicIconUrl);

    // Only place Album in large_text when it doesn't duplicate state; fallback to "Apple Music".
    std::string large_text;
    if (!album_t.empty() && album_t != state_field) {
        large_text = clamp_discord_field(album_t);
    } else if (!details.empty() && details != state_field) {
        large_text = details;
    } else {
        large_text = "Apple Music";
    }
    assets["large_text"] = large_text;
    if (listen_url.size() <= 256U) {
        assets["large_url"] = listen_url;
    }

    // Crisp official Apple Music red logo badge in the bottom-right corner of the album cover!
    assets["small_image"] = std::string(kAppleMusicIconUrl);
    if (!track.is_playing) {
        assets["small_text"] = "Apple Music \xE2\x80\xA2 Paused";
    } else if (track.is_atmos) {
        assets["small_text"] = "Apple Music \xE2\x80\xA2 Dolby Atmos";
    } else if (track.is_lossless) {
        assets["small_text"] = "Apple Music \xE2\x80\xA2 Lossless";
    } else {
        assets["small_text"] = "Apple Music";
    }
    activity["assets"] = std::move(assets);

    if (listen_url.size() <= 256U) {
        activity["buttons"] = nlohmann::json::array({
            {{"label", "Listen on Apple Music"}, {"url", listen_url}}
        });
    }

    nlohmann::json payload = {
        {"cmd", "SET_ACTIVITY"},
        {"args", {
            {"pid", pid},
            {"activity", std::move(activity)}
        }},
        {"nonce", std::string(nonce)}
    };
    return payload.dump();
}

std::string build_discord_clear_activity_json(std::uint32_t pid, std::string_view nonce) {
    nlohmann::json payload = {
        {"cmd", "SET_ACTIVITY"},
        {"args", {
            {"pid", pid},
            {"activity", nullptr}
        }},
        {"nonce", std::string(nonce)}
    };
    return payload.dump();
}

// ============================================================================
// SocialConfig Serialization & Artwork Cache Helpers
// ============================================================================

std::string serialize_social_config_json(const SocialConfig& cfg) {
    nlohmann::json j = {
        {"discord_enabled", cfg.discord_enabled},
        {"discord_client_id", cfg.discord_client_id.empty() ? std::string(kDefaultDiscordClientId) : cfg.discord_client_id},
        {"lastfm_enabled", cfg.lastfm_enabled},
        {"lastfm_api_key", cfg.lastfm_api_key},
        {"lastfm_api_secret", cfg.lastfm_api_secret},
        {"lastfm_session_key", cfg.lastfm_session_key},
        {"lastfm_username", cfg.lastfm_username}
    };
    return j.dump(2);
}

bool deserialize_social_config_json(
    std::string_view json_text,
    SocialConfig& out,
    std::string* error_out) {
    const auto parsed = nlohmann::json::parse(json_text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        if (error_out) {
            *error_out = "Invalid JSON object in social config";
        }
        return false;
    }

    SocialConfig cfg{};
    if (const auto it = parsed.find("discord_enabled"); it != parsed.end() && it->is_boolean()) {
        cfg.discord_enabled = it->get<bool>();
    }
    if (const auto it = parsed.find("discord_client_id"); it != parsed.end() && it->is_string()) {
        const std::string cid = trim_ascii_ws(it->get<std::string>());
        cfg.discord_client_id = cid.empty() ? std::string(kDefaultDiscordClientId) : cid;
    }
    if (const auto it = parsed.find("lastfm_enabled"); it != parsed.end() && it->is_boolean()) {
        cfg.lastfm_enabled = it->get<bool>();
    }
    if (const auto it = parsed.find("lastfm_api_key"); it != parsed.end() && it->is_string()) {
        cfg.lastfm_api_key = trim_ascii_ws(it->get<std::string>());
    }
    if (const auto it = parsed.find("lastfm_api_secret"); it != parsed.end() && it->is_string()) {
        cfg.lastfm_api_secret = trim_ascii_ws(it->get<std::string>());
    }
    if (const auto it = parsed.find("lastfm_session_key"); it != parsed.end() && it->is_string()) {
        cfg.lastfm_session_key = trim_ascii_ws(it->get<std::string>());
    }
    if (const auto it = parsed.find("lastfm_username"); it != parsed.end() && it->is_string()) {
        cfg.lastfm_username = trim_ascii_ws(it->get<std::string>());
    }

    out = std::move(cfg);
    return true;
}

std::string make_artwork_cache_key(
    std::string_view artist,
    std::string_view album,
    std::string_view title) {
    const std::string norm_artist = normalize_key_segment(artist);
    const std::string norm_album = normalize_key_segment(album);
    const std::string norm_title = normalize_key_segment(title);
    if (!norm_album.empty()) {
        return norm_artist + "|" + norm_album;
    }
    return norm_artist + "|" + norm_title;
}

std::string upgrade_itunes_artwork_url(std::string_view raw_url) {
    std::string out(raw_url);
    for (const std::string_view pattern : {"100x100bb", "60x60bb", "30x30bb"}) {
        const std::size_t pos = out.rfind(pattern);
        if (pos != std::string::npos) {
            out.replace(pos, pattern.size(), "600x600bb");
            break;
        }
    }
    return out;
}

// ============================================================================
// ScrobbleSessionTracker
// ============================================================================

ScrobbleSessionTracker::ScrobbleSessionTracker(double max_step_sec) noexcept
    : max_step_sec_(max_step_sec > 0.0 ? max_step_sec : 300.0) {}

void ScrobbleSessionTracker::reset() noexcept {
    has_track_ = false;
    track_key_.clear();
    title_.clear();
    artist_.clear();
    album_.clear();
    duration_sec_ = 0.0;
    listened_sec_ = 0.0;
    last_mono_sec_ = 0.0;
    last_position_sec_ = 0.0;
    started_epoch_sec_ = 0;
    was_playing_ = false;
    now_playing_sent_ = false;
    scrobbled_ = false;
}

ScrobbleTickAction ScrobbleSessionTracker::update(
    const TrackPlaybackState& state,
    double monotonic_now_sec,
    std::int64_t wall_epoch_sec) {
    ScrobbleTickAction action{};

    const std::string trimmed_title = trim_ascii_ws(state.title);
    const std::string trimmed_artist = trim_ascii_ws(state.artist);
    if (trimmed_title.empty() || trimmed_artist.empty()) {
        reset();
        return action;
    }

    const std::string new_key = make_track_identity_key(state);
    const double safe_dur = (std::isfinite(state.duration_sec) && state.duration_sec > 0.0)
                                ? state.duration_sec
                                : 0.0;
    const double safe_pos = (std::isfinite(state.position_sec) && state.position_sec >= 0.0)
                                ? state.position_sec
                                : 0.0;

    bool is_new_play = !has_track_ || (new_key != track_key_);
    if (!is_new_play && scrobbled_ && state.is_playing) {
        // Detect looping/replaying the same track from near the beginning after finishing most of it.
        const double wrap_guard = std::max(25.0, duration_sec_ * 0.6);
        if (safe_pos < 10.0 && last_position_sec_ > wrap_guard) {
            is_new_play = true;
        }
    }

    if (is_new_play) {
        has_track_ = true;
        track_key_ = new_key;
        title_ = trimmed_title;
        artist_ = trimmed_artist;
        album_ = trim_ascii_ws(state.album);
        duration_sec_ = safe_dur;
        listened_sec_ = 0.0;
        last_mono_sec_ = monotonic_now_sec;
        last_position_sec_ = safe_pos;
        started_epoch_sec_ = wall_epoch_sec;
        was_playing_ = state.is_playing;
        now_playing_sent_ = false;
        scrobbled_ = false;
        return action;
    }

    if (safe_dur > 0.0) {
        duration_sec_ = safe_dur;
    }

    const double raw_dt = monotonic_now_sec - last_mono_sec_;
    if (was_playing_ && state.is_playing && std::isfinite(raw_dt) && raw_dt > 0.0) {
        listened_sec_ += std::min(raw_dt, max_step_sec_);
    }

    last_mono_sec_ = monotonic_now_sec;
    last_position_sec_ = safe_pos;
    was_playing_ = state.is_playing;

    if (!now_playing_sent_ && state.is_playing && listened_sec_ >= kNowPlayingDelaySec) {
        now_playing_sent_ = true;
        action.send_now_playing = true;
    }

    const double threshold = compute_scrobble_threshold_sec(duration_sec_);
    if (!scrobbled_ && threshold > 0.0 && listened_sec_ >= threshold) {
        scrobbled_ = true;
        action.send_scrobble = true;
        action.scrobble_item = PendingScrobble{
            .artist = artist_,
            .track = title_,
            .album = album_,
            .duration_sec = duration_sec_,
            .timestamp_unix = started_epoch_sec_,
        };
    }

    return action;
}

// ============================================================================
// SocialPresenceManager
// ============================================================================

SocialPresenceManager::SocialPresenceManager(std::filesystem::path data_dir)
    : data_dir_(data_dir.empty() ? default_betteram_data_dir() : std::move(data_dir)),
      config_path_(data_dir_ / L"social.json"),
      artwork_cache_path_(data_dir_ / L"artwork_cache.json"),
      scrobble_queue_path_(data_dir_ / L"scrobble_queue.json") {}

SocialPresenceManager::~SocialPresenceManager() {
    stop();
}

void SocialPresenceManager::start() {
    bool should_load_config = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_.load(std::memory_order_acquire)) {
            return;
        }
        stop_requested_ = false;
        should_load_config = !config_loaded_;
    }

    if (should_load_config) {
        static_cast<void>(load_config());
    }
    load_caches_from_disk();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_.load(std::memory_order_acquire)) {
            return;
        }
        stop_requested_ = false;
        stop_flag_.store(false, std::memory_order_release);
        config_dirty_ = true;
        playback_dirty_ = true;
        running_.store(true, std::memory_order_release);
        worker_ = std::thread(&SocialPresenceManager::worker_loop, this);
    }
}

void SocialPresenceManager::stop() {
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_.load(std::memory_order_acquire) && !worker_.joinable()) {
            return;
        }
        stop_requested_ = true;
        stop_flag_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        to_join = std::move(worker_);
    }
    cv_.notify_all();
    if (to_join.joinable()) {
        to_join.join();
    }
}

bool SocialPresenceManager::is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

void SocialPresenceManager::update_playback(const TrackPlaybackState& state) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        playback_ = state;
        playback_dirty_ = true;
    }
    cv_.notify_one();
}

bool SocialPresenceManager::load_config() {
    std::string text;
    if (!read_text_file(config_path_, text)) {
        std::lock_guard<std::mutex> lock(mutex_);
        config_loaded_ = true;
        return false;
    }

    SocialConfig parsed{};
    if (!deserialize_social_config_json(text, parsed)) {
        std::lock_guard<std::mutex> lock(mutex_);
        config_loaded_ = true;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = std::move(parsed);
        config_loaded_ = true;
        config_dirty_ = true;
        if (!config_.discord_enabled) {
            status_.discord_connected = false;
            status_.discord_status_text = "Discord disabled";
        }
        if (!config_.lastfm_enabled) {
            status_.lastfm_status_text = "Last.fm disabled";
        }
    }
    cv_.notify_one();
    return true;
}

bool SocialPresenceManager::save_config(const SocialConfig& cfg) {
    SocialConfig normalized = cfg;
    normalized.discord_client_id = trim_ascii_ws(normalized.discord_client_id);
    if (normalized.discord_client_id.empty()) {
        normalized.discord_client_id = kDefaultDiscordClientId;
    }
    normalized.lastfm_api_key = trim_ascii_ws(normalized.lastfm_api_key);
    normalized.lastfm_api_secret = trim_ascii_ws(normalized.lastfm_api_secret);
    normalized.lastfm_session_key = trim_ascii_ws(normalized.lastfm_session_key);
    normalized.lastfm_username = trim_ascii_ws(normalized.lastfm_username);

    const std::string json_text = serialize_social_config_json(normalized);
    const bool written = write_text_file_atomic(config_path_, json_text);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = std::move(normalized);
        config_loaded_ = true;
        config_dirty_ = true;
        if (!config_.discord_enabled) {
            status_.discord_status_text = "Discord disabled";
        }
        if (!config_.lastfm_enabled) {
            status_.lastfm_status_text = "Last.fm disabled";
        }
    }
    cv_.notify_one();
    return written;
}

SocialConfig SocialPresenceManager::get_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

SocialStatusSnapshot SocialPresenceManager::get_status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

SocialStatusSnapshot SocialPresenceManager::get_status_snapshot() const {
    return get_status();
}

std::string SocialPresenceManager::build_lastfm_auth_url() const {
    std::string api_key;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        api_key = config_.lastfm_api_key;
    }
    if (api_key.empty()) {
        return {};
    }
    return "https://www.last.fm/api/auth/?api_key=" + url_encode_utf8(api_key);
}

LastFmAuthResult SocialPresenceManager::authenticate_lastfm_mobile(
    std::string_view username,
    std::string_view password,
    std::string_view api_key_override,
    std::string_view api_secret_override) {
    LastFmAuthResult result{};

    SocialConfig cfg = get_config();
    const std::string api_key =
        api_key_override.empty() ? cfg.lastfm_api_key : trim_ascii_ws(api_key_override);
    const std::string api_secret =
        api_secret_override.empty() ? cfg.lastfm_api_secret : trim_ascii_ws(api_secret_override);

    if (api_key.empty() || api_secret.empty()) {
        result.error = "Last.fm API key and secret are required";
        return result;
    }
    if (username.empty() || password.empty()) {
        result.error = "Username and password are required";
        return result;
    }

    std::map<std::string, std::string> params;
    params["method"] = "auth.getMobileSession";
    params["api_key"] = api_key;
    params["username"] = std::string(username);
    params["password"] = std::string(password);

    const LastFmCallResult call = post_lastfm_signed(params, api_secret);
    if (!call.ok) {
        result.error = call.error_message.empty() ? "Last.fm authentication failed" : call.error_message;
        return result;
    }

    const auto session_it = call.body.find("session");
    if (session_it == call.body.end() || !session_it->is_object()) {
        result.error = "Last.fm response missing session object";
        return result;
    }
    const auto key_it = session_it->find("key");
    const auto name_it = session_it->find("name");
    if (key_it == session_it->end() || !key_it->is_string()) {
        result.error = "Last.fm response missing session key";
        return result;
    }

    result.ok = true;
    result.session_key = key_it->get<std::string>();
    result.username = (name_it != session_it->end() && name_it->is_string())
                          ? name_it->get<std::string>()
                          : std::string(username);

    cfg.lastfm_api_key = api_key;
    cfg.lastfm_api_secret = api_secret;
    cfg.lastfm_session_key = result.session_key;
    cfg.lastfm_username = result.username;
    static_cast<void>(save_config(cfg));
    return result;
}

LastFmAuthResult SocialPresenceManager::fetch_lastfm_session_from_token(
    std::string_view token,
    std::string_view api_key_override,
    std::string_view api_secret_override) {
    LastFmAuthResult result{};

    SocialConfig cfg = get_config();
    const std::string api_key =
        api_key_override.empty() ? cfg.lastfm_api_key : trim_ascii_ws(api_key_override);
    const std::string api_secret =
        api_secret_override.empty() ? cfg.lastfm_api_secret : trim_ascii_ws(api_secret_override);

    if (api_key.empty() || api_secret.empty()) {
        result.error = "Last.fm API key and secret are required";
        return result;
    }
    if (token.empty()) {
        result.error = "Last.fm auth token is required";
        return result;
    }

    std::map<std::string, std::string> params;
    params["method"] = "auth.getSession";
    params["api_key"] = api_key;
    params["token"] = std::string(token);

    const LastFmCallResult call = post_lastfm_signed(params, api_secret);
    if (!call.ok) {
        result.error = call.error_message.empty() ? "Last.fm token exchange failed" : call.error_message;
        return result;
    }

    const auto session_it = call.body.find("session");
    if (session_it == call.body.end() || !session_it->is_object()) {
        result.error = "Last.fm response missing session object";
        return result;
    }
    const auto key_it = session_it->find("key");
    const auto name_it = session_it->find("name");
    if (key_it == session_it->end() || !key_it->is_string()) {
        result.error = "Last.fm response missing session key";
        return result;
    }

    result.ok = true;
    result.session_key = key_it->get<std::string>();
    result.username = (name_it != session_it->end() && name_it->is_string())
                          ? name_it->get<std::string>()
                          : std::string();

    cfg.lastfm_api_key = api_key;
    cfg.lastfm_api_secret = api_secret;
    cfg.lastfm_session_key = result.session_key;
    if (!result.username.empty()) {
        cfg.lastfm_username = result.username;
    }
    static_cast<void>(save_config(cfg));
    return result;
}

std::string SocialPresenceManager::resolve_artwork_url(
    std::string_view title,
    std::string_view artist,
    std::string_view album) {
    const std::string key = make_artwork_cache_key(artist, album, title);
    if (key == "|") {
        return {};
    }

    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = artwork_cache_.find(key); it != artwork_cache_.end()) {
            return it->second;
        }
        if (const auto miss_it = artwork_miss_until_.find(key); miss_it != artwork_miss_until_.end()) {
            if (now < miss_it->second) {
                return {};
            }
            artwork_miss_until_.erase(miss_it);
        }
    }

    const std::string resolved = query_itunes_artwork_https(title, artist, album);
    if (resolved.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        artwork_miss_until_[key] = std::chrono::steady_clock::now() + std::chrono::minutes(5);
        return {};
    }

    std::unordered_map<std::string, std::string> cache_snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (artwork_cache_.size() >= kMaxArtworkCacheEntries && !artwork_cache_.contains(key)) {
            artwork_cache_.erase(artwork_cache_.begin());
        }
        artwork_cache_[key] = resolved;
        artwork_miss_until_.erase(key);
        cache_snapshot = artwork_cache_;
    }

    save_artwork_cache_to_disk(cache_snapshot);
    return resolved;
}

void SocialPresenceManager::load_caches_from_disk() {
    std::unordered_map<std::string, std::string> loaded_art;
    std::string art_text;
    if (read_text_file(artwork_cache_path_, art_text)) {
        const auto parsed = nlohmann::json::parse(art_text, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) {
            for (const auto& [k, v] : parsed.items()) {
                if (v.is_string()) {
                    const std::string url = v.get<std::string>();
                    if (url.starts_with("https://") && loaded_art.size() < kMaxArtworkCacheEntries) {
                        loaded_art.emplace(k, url);
                    }
                }
            }
        }
    }

    std::vector<PendingScrobble> loaded_queue;
    std::string queue_text;
    if (read_text_file(scrobble_queue_path_, queue_text)) {
        const auto parsed = nlohmann::json::parse(queue_text, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_array()) {
            for (const auto& item : parsed) {
                if (!item.is_object() || loaded_queue.size() >= kMaxScrobbleQueueEntries) {
                    continue;
                }
                PendingScrobble ps{};
                if (const auto it = item.find("artist"); it != item.end() && it->is_string()) {
                    ps.artist = it->get<std::string>();
                }
                if (const auto it = item.find("track"); it != item.end() && it->is_string()) {
                    ps.track = it->get<std::string>();
                }
                if (const auto it = item.find("album"); it != item.end() && it->is_string()) {
                    ps.album = it->get<std::string>();
                }
                if (const auto it = item.find("duration_sec"); it != item.end() && it->is_number()) {
                    ps.duration_sec = it->get<double>();
                }
                if (const auto it = item.find("timestamp_unix"); it != item.end() && it->is_number_integer()) {
                    ps.timestamp_unix = it->get<std::int64_t>();
                }
                if (!ps.artist.empty() && !ps.track.empty() && ps.timestamp_unix > 0) {
                    loaded_queue.push_back(std::move(ps));
                }
            }
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (artwork_cache_.empty()) {
        artwork_cache_ = std::move(loaded_art);
    }
    if (pending_scrobbles_.empty()) {
        pending_scrobbles_ = std::move(loaded_queue);
        status_.lastfm_pending_queue_count = pending_scrobbles_.size();
    }
}

void SocialPresenceManager::save_artwork_cache_to_disk(
    const std::unordered_map<std::string, std::string>& cache_copy) const {
    nlohmann::json j = nlohmann::json::object();
    for (const auto& [k, v] : cache_copy) {
        j[k] = v;
    }
    static_cast<void>(write_text_file_atomic(artwork_cache_path_, j.dump(2)));
}

void SocialPresenceManager::save_scrobble_queue_to_disk(
    const std::vector<PendingScrobble>& queue_copy) const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& item : queue_copy) {
        arr.push_back({
            {"artist", item.artist},
            {"track", item.track},
            {"album", item.album},
            {"duration_sec", item.duration_sec},
            {"timestamp_unix", item.timestamp_unix}
        });
    }
    static_cast<void>(write_text_file_atomic(scrobble_queue_path_, arr.dump(2)));
}

void SocialPresenceManager::worker_loop() {
    DiscordIpcPipeClient discord_pipe;
    ScrobbleSessionTracker scrobble_tracker(10.0);

    std::uint64_t nonce_counter = 0U;
    const std::uint32_t current_pid = static_cast<std::uint32_t>(GetCurrentProcessId());

    auto next_discord_reconnect = std::chrono::steady_clock::now();
    std::chrono::seconds discord_backoff(2);

    auto next_queue_retry = std::chrono::steady_clock::now();
    std::chrono::seconds queue_backoff(30);

    bool activity_currently_set = false;
    std::string last_sent_track_key;
    std::string last_sent_artwork_url;
    bool last_sent_lossless = false;
    bool last_sent_atmos = false;
    double last_sent_start_mono = 0.0;
    double last_sent_position_sec = 0.0;

    std::string active_artwork_key;
    std::string active_artwork_url;

    auto next_nonce = [&nonce_counter]() -> std::string {
        ++nonce_counter;
        return "betteram-" + std::to_string(nonce_counter);
    };

    for (;;) {
        SocialConfig cfg_snap{};
        TrackPlaybackState pb_snap{};
        bool do_stop = false;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(1000), [this]() {
                return stop_requested_ || playback_dirty_ || config_dirty_;
            });
            do_stop = stop_requested_;
            playback_dirty_ = false;
            config_dirty_ = false;
            cfg_snap = config_;
            pb_snap = playback_;
        }

        if (do_stop) {
            stop_flag_.store(true, std::memory_order_release);
            if (discord_pipe.is_connected()) {
                static_cast<void>(discord_pipe.send_frame(
                    DiscordIpcOpcode::Frame,
                    build_discord_clear_activity_json(current_pid, next_nonce())));
                discord_pipe.close();
            }
            std::lock_guard<std::mutex> lock(mutex_);
            status_.discord_connected = false;
            status_.discord_status_text = cfg_snap.discord_enabled ? "Discord stopped" : "Discord disabled";
            break;
        }

        const auto steady_now = std::chrono::steady_clock::now();
        const double mono_now = current_monotonic_sec();
        const std::int64_t wall_now = current_unix_epoch_sec();

        const std::string current_track_key = make_track_identity_key(pb_snap);
        const bool has_valid_track = !trim_ascii_ws(pb_snap.title).empty();

        // 1. Resolve high-res iTunes artwork URL (in-memory + disk cached) when track changes.
        if (has_valid_track && (cfg_snap.discord_enabled || pb_snap.is_playing)) {
            const std::string art_key = make_artwork_cache_key(pb_snap.artist, pb_snap.album, pb_snap.title);
            if (art_key != active_artwork_key) {
                active_artwork_key = art_key;
                active_artwork_url = resolve_artwork_url(pb_snap.title, pb_snap.artist, pb_snap.album);
                std::lock_guard<std::mutex> lock(mutex_);
                status_.last_artwork_url = active_artwork_url;
            }
        } else if (!has_valid_track) {
            if (!active_artwork_url.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                status_.last_artwork_url.clear();
            }
            active_artwork_key.clear();
            active_artwork_url.clear();
        }

        // 2. Discord Rich Presence IPC lifecycle & updates.
        if (!cfg_snap.discord_enabled) {
            if (discord_pipe.is_connected()) {
                if (activity_currently_set) {
                    static_cast<void>(discord_pipe.send_frame(
                        DiscordIpcOpcode::Frame,
                        build_discord_clear_activity_json(current_pid, next_nonce())));
                    activity_currently_set = false;
                }
                discord_pipe.close();
            }
            discord_backoff = std::chrono::seconds(2);
            next_discord_reconnect = steady_now;
            std::lock_guard<std::mutex> lock(mutex_);
            status_.discord_connected = false;
            status_.discord_status_text = "Discord disabled";
        } else {
            const std::string desired_cid = cfg_snap.discord_client_id.empty()
                                                ? std::string(kDefaultDiscordClientId)
                                                : cfg_snap.discord_client_id;
            if (discord_pipe.is_connected() && discord_pipe.connected_client_id() != desired_cid) {
                if (activity_currently_set) {
                    static_cast<void>(discord_pipe.send_frame(
                        DiscordIpcOpcode::Frame,
                        build_discord_clear_activity_json(current_pid, next_nonce())));
                    activity_currently_set = false;
                }
                discord_pipe.close();
                discord_backoff = std::chrono::seconds(2);
                next_discord_reconnect = steady_now;
            }

            if (!discord_pipe.is_connected() && steady_now >= next_discord_reconnect) {
                if (discord_pipe.connect(desired_cid, stop_flag_)) {
                    discord_backoff = std::chrono::seconds(2);
                    activity_currently_set = false;
                    last_sent_track_key.clear();
                } else {
                    next_discord_reconnect = steady_now + discord_backoff;
                    discord_backoff = std::min(discord_backoff * 2, std::chrono::seconds(30));
                }
            }

            if (discord_pipe.is_connected()) {
                if (!discord_pipe.poll_incoming(stop_flag_)) {
                    activity_currently_set = false;
                    next_discord_reconnect = steady_now + discord_backoff;
                    discord_backoff = std::min(discord_backoff * 2, std::chrono::seconds(30));
                }
            }

            if (discord_pipe.is_connected()) {
                if (!has_valid_track || !pb_snap.is_playing) {
                    if (activity_currently_set) {
                        if (discord_pipe.send_frame(
                                DiscordIpcOpcode::Frame,
                                build_discord_clear_activity_json(current_pid, next_nonce()))) {
                            activity_currently_set = false;
                            last_sent_track_key.clear();
                        } else {
                            activity_currently_set = false;
                            next_discord_reconnect = steady_now + discord_backoff;
                            discord_backoff = std::min(discord_backoff * 2, std::chrono::seconds(30));
                        }
                    }
                    std::lock_guard<std::mutex> lock(mutex_);
                    status_.discord_connected = discord_pipe.is_connected();
                    status_.discord_status_text = discord_pipe.is_connected()
                                                      ? (has_valid_track
                                                             ? "Connected to Discord \xE2\x80\xA2 Paused"
                                                             : "Connected to Discord \xE2\x80\xA2 Idle")
                                                      : "Discord not running";
                } else {
                    const double expected_pos = last_sent_position_sec + (mono_now - last_sent_start_mono);
                    const double safe_pos = std::isfinite(pb_snap.position_sec) ? pb_snap.position_sec : 0.0;
                    const bool seeked = activity_currently_set && (std::abs(safe_pos - expected_pos) > 3.5);
                    const bool needs_update =
                        !activity_currently_set ||
                        (current_track_key != last_sent_track_key) ||
                        (active_artwork_url != last_sent_artwork_url) ||
                        (pb_snap.is_lossless != last_sent_lossless) ||
                        (pb_snap.is_atmos != last_sent_atmos) ||
                        seeked;

                    if (needs_update) {
                        const std::string json_payload = build_discord_set_activity_json(
                            pb_snap,
                            active_artwork_url,
                            wall_now,
                            current_pid,
                            next_nonce());
                        if (discord_pipe.send_frame(DiscordIpcOpcode::Frame, json_payload)) {
                            activity_currently_set = true;
                            last_sent_track_key = current_track_key;
                            last_sent_artwork_url = active_artwork_url;
                            last_sent_lossless = pb_snap.is_lossless;
                            last_sent_atmos = pb_snap.is_atmos;
                            last_sent_start_mono = mono_now;
                            last_sent_position_sec = safe_pos;
                        } else {
                            activity_currently_set = false;
                            next_discord_reconnect = steady_now + discord_backoff;
                            discord_backoff = std::min(discord_backoff * 2, std::chrono::seconds(30));
                        }
                    }

                    std::lock_guard<std::mutex> lock(mutex_);
                    status_.discord_connected = discord_pipe.is_connected();
                    status_.discord_status_text =
                        discord_pipe.is_connected()
                            ? "Connected to Discord \xE2\x80\xA2 Showing track"
                            : "Discord not running";
                }
            } else {
                std::lock_guard<std::mutex> lock(mutex_);
                status_.discord_connected = false;
                status_.discord_status_text = "Discord not running";
            }
        }

        // 3. Last.fm Now Playing + Scrobbling + Offline Retry Queue.
        const ScrobbleTickAction scrobble_action = scrobble_tracker.update(pb_snap, mono_now, wall_now);

        if (!cfg_snap.lastfm_enabled) {
            std::lock_guard<std::mutex> lock(mutex_);
            status_.lastfm_status_text = "Last.fm disabled";
        } else if (!lastfm_has_credentials(cfg_snap)) {
            std::lock_guard<std::mutex> lock(mutex_);
            status_.lastfm_status_text = cfg_snap.lastfm_api_key.empty()
                                             ? "Last.fm API key required"
                                             : "Last.fm not signed in";
        } else {
            std::string lastfm_error_note;

            if (scrobble_action.send_now_playing) {
                const LastFmCallResult np_res = send_lastfm_now_playing(cfg_snap, pb_snap);
                if (!np_res.ok && np_res.permanent_error) {
                    lastfm_error_note = "Last.fm error: " + np_res.error_message;
                }
            }

            if (scrobble_action.send_scrobble) {
                const LastFmCallResult sc_res = send_lastfm_scrobble(cfg_snap, scrobble_action.scrobble_item);
                if (sc_res.ok) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ++status_.lastfm_scrobble_count;
                } else if (sc_res.permanent_error) {
                    lastfm_error_note = "Last.fm error: " + sc_res.error_message;
                } else {
                    std::vector<PendingScrobble> queue_snapshot;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        if (pending_scrobbles_.size() >= kMaxScrobbleQueueEntries) {
                            pending_scrobbles_.erase(pending_scrobbles_.begin());
                        }
                        pending_scrobbles_.push_back(scrobble_action.scrobble_item);
                        status_.lastfm_pending_queue_count = pending_scrobbles_.size();
                        queue_snapshot = pending_scrobbles_;
                    }
                    save_scrobble_queue_to_disk(queue_snapshot);
                    next_queue_retry = steady_now + queue_backoff;
                }
            }

            // Periodically flush offline scrobble queue.
            if (steady_now >= next_queue_retry) {
                PendingScrobble next_item{};
                bool has_queued = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!pending_scrobbles_.empty()) {
                        next_item = pending_scrobbles_.front();
                        has_queued = true;
                    }
                }

                if (has_queued) {
                    int flushed_this_tick = 0;
                    while (has_queued && flushed_this_tick < 5 && !stop_flag_.load(std::memory_order_relaxed)) {
                        const LastFmCallResult retry_res = send_lastfm_scrobble(cfg_snap, next_item);
                        if (retry_res.ok) {
                            std::vector<PendingScrobble> queue_snapshot;
                            {
                                std::lock_guard<std::mutex> lock(mutex_);
                                if (!pending_scrobbles_.empty()) {
                                    pending_scrobbles_.erase(pending_scrobbles_.begin());
                                }
                                ++status_.lastfm_scrobble_count;
                                status_.lastfm_pending_queue_count = pending_scrobbles_.size();
                                queue_snapshot = pending_scrobbles_;
                                has_queued = !pending_scrobbles_.empty();
                                if (has_queued) {
                                    next_item = pending_scrobbles_.front();
                                }
                            }
                            save_scrobble_queue_to_disk(queue_snapshot);
                            queue_backoff = std::chrono::seconds(30);
                            ++flushed_this_tick;
                        } else if (retry_res.permanent_error) {
                            lastfm_error_note = "Last.fm error: " + retry_res.error_message;
                            next_queue_retry = steady_now + std::chrono::minutes(5);
                            break;
                        } else {
                            next_queue_retry = steady_now + queue_backoff;
                            queue_backoff = std::min(queue_backoff * 2, std::chrono::seconds(300));
                            break;
                        }
                    }
                }
            }

            std::lock_guard<std::mutex> lock(mutex_);
            if (!lastfm_error_note.empty()) {
                status_.lastfm_status_text = lastfm_error_note;
            } else if (!pending_scrobbles_.empty()) {
                status_.lastfm_status_text =
                    "Last.fm offline (" + std::to_string(pending_scrobbles_.size()) + " queued)";
            } else {
                status_.lastfm_status_text =
                    "Last.fm ready (" + std::to_string(status_.lastfm_scrobble_count) + " scrobbled)";
            }
        }
    }
}

} // namespace betteram::win
