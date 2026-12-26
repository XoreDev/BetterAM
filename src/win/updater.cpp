#include "win/updater.hpp"

#include "betteram/core/crypto.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <vector>

namespace betteram::win {

namespace {

struct WinHttpGuard {
    HINTERNET h{nullptr};
    ~WinHttpGuard() {
        if (h) WinHttpCloseHandle(h);
    }
};

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string trim_ascii(std::string_view s) {
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool is_safe_https_download_url(std::string_view url) {
    return url.rfind("https://github.com/", 0u) == 0u ||
           url.rfind("https://api.github.com/", 0u) == 0u ||
           url.rfind("https://objects.githubusercontent.com/", 0u) == 0u ||
           url.rfind("https://release-assets.githubusercontent.com/", 0u) == 0u;
}

bool http_get_to_string(
    std::string_view url,
    std::string& body_out,
    DWORD& status_out,
    std::uint32_t timeout_ms,
    std::size_t max_bytes,
    std::string* error_out) {
    body_out.clear();
    status_out = 0;
    if (!is_safe_https_download_url(url)) {
        if (error_out) *error_out = "Blocked non-GitHub HTTPS URL";
        return false;
    }

    const std::wstring wurl = utf8_to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host_buf[256]{};
    wchar_t path_buf[2048]{};
    uc.lpszHostName = host_buf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host_buf));
    uc.lpszUrlPath = path_buf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path_buf));
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc) ||
        uc.nScheme != INTERNET_SCHEME_HTTPS) {
        if (error_out) *error_out = "Invalid HTTPS URL";
        return false;
    }

    WinHttpGuard session{WinHttpOpen(
        L"BetterAM/1.0 (Better Apple Music Updater)",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0)};
    if (!session.h) {
        session.h = WinHttpOpen(
            L"BetterAM/1.0 (Better Apple Music Updater)",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
    }
    if (!session.h) {
        if (error_out) *error_out = "WinHttpOpen failed";
        return false;
    }

    const int to_i = static_cast<int>(std::clamp(timeout_ms, 2000u, 60000u));
    WinHttpSetTimeouts(session.h, to_i, to_i, to_i, to_i);

    WinHttpGuard connect{WinHttpConnect(session.h, host_buf, uc.nPort, 0)};
    if (!connect.h) {
        if (error_out) *error_out = "WinHttpConnect failed";
        return false;
    }

    WinHttpGuard req{WinHttpOpenRequest(
        connect.h,
        L"GET",
        path_buf,
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE)};
    if (!req.h) {
        if (error_out) *error_out = "WinHttpOpenRequest failed";
        return false;
    }

    static constexpr wchar_t kHeaders[] = L"Accept: application/vnd.github+json\r\n";
    if (!WinHttpSendRequest(
            req.h,
            kHeaders,
            static_cast<DWORD>(-1),
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        if (error_out) *error_out = "Network request to GitHub failed";
        return false;
    }

    DWORD status_len = sizeof(status_out);
    WinHttpQueryHeaders(
        req.h,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,
        &status_out,
        &status_len,
        WINHTTP_NO_HEADER_INDEX);

    if (status_out < 200 || status_out >= 300) {
        if (error_out) *error_out = "GitHub returned HTTP " + std::to_string(status_out);
        return false;
    }

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail) || avail == 0) break;
        if (body_out.size() + avail > max_bytes) {
            if (error_out) *error_out = "Download exceeded maximum safety size";
            return false;
        }
        const std::size_t old_sz = body_out.size();
        body_out.resize(old_sz + avail);
        DWORD read_n = 0;
        if (!WinHttpReadData(req.h, body_out.data() + old_sz, avail, &read_n)) {
            if (error_out) *error_out = "WinHttpReadData failed";
            return false;
        }
        body_out.resize(old_sz + read_n);
        if (read_n == 0) break;
    }
    return true;
}

bool run_powershell_hidden(const std::wstring& ps_cmd, DWORD timeout_ms = 25000) {
    std::wstring cmd =
        L"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -Command \"" +
        ps_cmd + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    const DWORD wait = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD code = 1;
    if (wait == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (wait == WAIT_OBJECT_0 && code == 0);
}

} // namespace

std::optional<SemVer> parse_semver(std::string_view text) {
    std::string s = trim_ascii(text);
    if (s.empty()) return std::nullopt;
    if (s.front() == 'v' || s.front() == 'V') {
        s.erase(s.begin());
    }
    // Strip optional pre-release or build metadata suffix (-beta.1 / +build)
    const std::size_t cut = s.find_first_of("-+");
    if (cut != std::string::npos) {
        s.resize(cut);
    }

    std::uint32_t parts[3]{0, 0, 0};
    std::size_t start = 0;
    int idx = 0;
    while (idx < 3 && start <= s.size()) {
        const std::size_t dot = s.find('.', start);
        const std::string_view token = (dot == std::string::npos)
            ? std::string_view(s).substr(start)
            : std::string_view(s).substr(start, dot - start);
        if (token.empty()) return std::nullopt;
        std::uint32_t val = 0;
        for (char c : token) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
            if (val > 1000000u) return std::nullopt;
            val = val * 10u + static_cast<std::uint32_t>(c - '0');
        }
        parts[idx++] = val;
        if (dot == std::string::npos) break;
        start = dot + 1u;
    }
    if (idx < 2) return std::nullopt;
    return SemVer{parts[0], parts[1], parts[2]};
}

bool is_newer_semver(std::string_view candidate, std::string_view current) {
    const auto cand = parse_semver(candidate);
    const auto cur = parse_semver(current);
    if (!cand || !cur) return false;
    if (cand->major != cur->major) return cand->major > cur->major;
    if (cand->minor != cur->minor) return cand->minor > cur->minor;
    return cand->patch > cur->patch;
}

bool is_valid_github_repo_slug(std::string_view slug) {
    const std::size_t slash = slug.find('/');
    if (slash == std::string_view::npos || slash == 0u || slash + 1u >= slug.size()) {
        return false;
    }
    if (slug.find('/', slash + 1u) != std::string_view::npos) {
        return false;
    }
    for (char c : slug) {
        if (c == '/') continue;
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    return true;
}

std::optional<std::string> find_sha256_in_sums_text(
    std::string_view sums_text,
    std::string_view asset_filename) {
    if (asset_filename.empty()) return std::nullopt;
    const std::string want_lower = to_lower_ascii(asset_filename);
    std::istringstream iss{std::string(sums_text)};
    std::string line;
    while (std::getline(iss, line)) {
        const std::string t = trim_ascii(line);
        if (t.size() < 66u) continue;
        const std::string hex = to_lower_ascii(std::string_view(t).substr(0, 64));
        bool all_hex = true;
        for (char c : hex) {
            if (!std::isxdigit(static_cast<unsigned char>(c))) {
                all_hex = false;
                break;
            }
        }
        if (!all_hex) continue;
        std::string rest = trim_ascii(std::string_view(t).substr(64));
        if (!rest.empty() && rest.front() == '*') {
            rest.erase(rest.begin());
            rest = trim_ascii(rest);
        }
        if (to_lower_ascii(rest) == want_lower) {
            return hex;
        }
    }
    return std::nullopt;
}

UpdateCheckResult parse_github_release_json(
    std::string_view json_body,
    std::string_view current_version) {
    UpdateCheckResult out{};
    out.current_version = std::string(current_version);
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(json_body);
    } catch (const std::exception& ex) {
        out.status_message = std::string("Invalid release JSON: ") + ex.what();
        return out;
    }
    if (!doc.is_object() || !doc.contains("tag_name") || !doc["tag_name"].is_string()) {
        out.status_message = "Release metadata missing tag_name";
        return out;
    }

    out.tag_name = doc["tag_name"].get<std::string>();
    const auto parsed = parse_semver(out.tag_name);
    if (!parsed) {
        out.status_message = "Unrecognized release tag: " + out.tag_name;
        return out;
    }
    out.latest_version = std::to_string(parsed->major) + "." +
                         std::to_string(parsed->minor) + "." +
                         std::to_string(parsed->patch);
    out.release_url = doc.value("html_url", "");
    out.release_notes = doc.value("body", "");
    if (out.release_notes.size() > 600u) {
        out.release_notes.resize(597u);
        out.release_notes += "...";
    }

    if (doc.contains("assets") && doc["assets"].is_array()) {
        for (const auto& a : doc["assets"]) {
            if (!a.is_object()) continue;
            const std::string name = a.value("name", "");
            const std::string dl = a.value("browser_download_url", "");
            const std::string lower = to_lower_ascii(name);
            if (lower == "sha256sums.txt" && is_safe_https_download_url(dl)) {
                out.checksums_download_url = dl;
            } else if (lower.find("win64.zip") != std::string::npos &&
                       is_safe_https_download_url(dl)) {
                out.asset_name = name;
                out.asset_download_url = dl;
            }
        }
    }

    out.ok = true;
    out.update_available = is_newer_semver(out.latest_version, out.current_version);
    if (out.update_available) {
        out.status_message = "Update available: v" + out.latest_version +
                             " (installed v" + out.current_version + ").";
    } else {
        out.status_message = "You are up to date (v" + out.current_version + ").";
    }
    return out;
}

UpdateCheckResult check_github_latest_release(
    std::string_view repo_slug,
    std::string_view current_version,
    std::uint32_t timeout_ms) {
    UpdateCheckResult out{};
    out.current_version = std::string(current_version);
    if (!is_valid_github_repo_slug(repo_slug)) {
        out.status_message = "Invalid GitHub repository format (expected owner/repo).";
        return out;
    }

    const std::string api_url =
        "https://api.github.com/repos/" + std::string(repo_slug) + "/releases/latest";
    std::string body;
    DWORD status = 0;
    std::string err;
    if (!http_get_to_string(api_url, body, status, timeout_ms, 512u * 1024u, &err)) {
        if (status == 404) {
            out.ok = true;
            out.update_available = false;
            out.status_message = "You're on the latest version (v" + out.current_version + ").";
        } else {
            out.status_message = "Couldn't check for updates right now. Please try again later.";
        }
        return out;
    }

    out = parse_github_release_json(body, current_version);
    if (out.ok && out.update_available && !out.checksums_download_url.empty() && !out.asset_name.empty()) {
        std::string sums_body;
        DWORD sums_status = 0;
        std::string sums_err;
        if (http_get_to_string(out.checksums_download_url, sums_body, sums_status, timeout_ms, 64u * 1024u, &sums_err)) {
            if (const auto expected = find_sha256_in_sums_text(sums_body, out.asset_name)) {
                out.expected_sha256 = *expected;
            }
        }
    }
    return out;
}

UpdateInstallResult download_and_install_update(
    const UpdateCheckResult& release,
    const std::filesystem::path& data_root,
    std::uint32_t timeout_ms) {
    UpdateInstallResult res{};
    if (!release.ok || !release.update_available || release.asset_download_url.empty()) {
        res.message = "No downloadable release package is available.";
        return res;
    }
    if (!is_safe_https_download_url(release.asset_download_url)) {
        res.message = "Refused update URL outside GitHub release hosts.";
        return res;
    }

    std::string zip_bytes;
    DWORD status = 0;
    std::string err;
    if (!http_get_to_string(
            release.asset_download_url,
            zip_bytes,
            status,
            timeout_ms,
            64u * 1024u * 1024u,
            &err)) {
        res.message = "Download failed: " + err;
        return res;
    }

    const auto digest = betteram::core::sha256(zip_bytes);
    const std::string actual_hex = betteram::core::to_hex_lower(digest);
    if (!release.expected_sha256.empty()) {
        if (actual_hex != to_lower_ascii(release.expected_sha256)) {
            res.message = "SHA-256 verification failed! Aborting install for safety.";
            return res;
        }
        res.sha256_verified = true;
    }

    std::error_code ec;
    const auto updates_dir = data_root / "updates";
    std::filesystem::create_directories(updates_dir, ec);
    const std::string safe_ver = release.latest_version.empty() ? "latest" : release.latest_version;
    res.downloaded_zip = updates_dir / ("BetterAM-" + safe_ver + "-win64.zip");
    res.staged_dir = updates_dir / ("staged-" + safe_ver);

    {
        std::ofstream ofs(res.downloaded_zip, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            res.message = "Unable to write downloaded update archive.";
            return res;
        }
        ofs.write(zip_bytes.data(), static_cast<std::streamsize>(zip_bytes.size()));
    }

    std::filesystem::remove_all(res.staged_dir, ec);
    std::filesystem::create_directories(res.staged_dir, ec);

    const std::wstring ps =
        L"Expand-Archive -LiteralPath '" + res.downloaded_zip.wstring() +
        L"' -DestinationPath '" + res.staged_dir.wstring() + L"' -Force";
    if (!run_powershell_hidden(ps)) {
        res.message = "Failed to extract update archive.";
        return res;
    }

    const auto staged_setup = res.staged_dir / "betteram-setup.exe";
    if (!std::filesystem::exists(staged_setup, ec)) {
        res.message = "Update archive is missing betteram-setup.exe.";
        return res;
    }

    // Launch staged installer with --install --no-attach so the next Apple Music launch uses the new binaries cleanly.
    std::wstring cmd = L"\"" + staged_setup.wstring() + L"\" --install --no-attach";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        res.message = "Failed to launch staged betteram-setup.exe.";
        return res;
    }
    const DWORD wait = WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 1;
    if (wait == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (wait != WAIT_OBJECT_0 || code != 0) {
        res.message = "Staged update installer returned an error (close Apple Music and retry).";
        return res;
    }

    res.ok = true;
    res.message = "Installed Better Apple Music v" + safe_ver +
                  (res.sha256_verified ? " (SHA-256 verified). " : ". ") +
                  "Restart Apple Music to load the update.";
    return res;
}

} // namespace betteram::win
