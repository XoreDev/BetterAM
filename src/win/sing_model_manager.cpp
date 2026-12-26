#include "sing_model_manager.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace betteram::win {

namespace {

constexpr DWORD kChunkBytes = 64U * 1024U;
constexpr int kResolveTimeoutMs = 15000;
constexpr int kConnectTimeoutMs = 15000;
constexpr int kSendTimeoutMs = 30000;
constexpr int kReceiveTimeoutMs = 30000;

struct WinHttpHandle {
    HINTERNET handle{nullptr};

    WinHttpHandle() noexcept = default;
    explicit WinHttpHandle(HINTERNET h) noexcept : handle(h) {}
    ~WinHttpHandle() {
        reset();
    }

    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;

    void reset(HINTERNET h = nullptr) noexcept {
        if (handle) {
            WinHttpCloseHandle(handle);
        }
        handle = h;
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return handle != nullptr;
    }
};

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
    out.resize(static_cast<std::size_t>(written));
    return out;
}

[[nodiscard]] bool is_nonempty_regular_file(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return false;
    }
    const std::uintmax_t sz = std::filesystem::file_size(path, ec);
    return !ec && sz > 0U;
}

[[nodiscard]] std::filesystem::path current_module_directory() {
    HMODULE mod = nullptr;
    const BOOL ok = GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&current_module_directory),
        &mod);
    if (!ok || !mod) {
        return {};
    }
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0U) {
            return {};
        }
        if (len < static_cast<DWORD>(buf.size())) {
            buf.resize(static_cast<std::size_t>(len));
            return std::filesystem::path(buf).parent_path();
        }
        if (buf.size() >= 32768U) {
            return {};
        }
        buf.resize(buf.size() * 2U, L'\0');
    }
}

[[nodiscard]] std::uint64_t parse_u64_wide(const wchar_t* s) noexcept {
    if (!s) {
        return 0U;
    }
    std::uint64_t val = 0U;
    bool any_digit = false;
    while (*s == L' ' || *s == L'\t') {
        ++s;
    }
    while (*s >= L'0' && *s <= L'9') {
        const std::uint64_t digit = static_cast<std::uint64_t>(*s - L'0');
        if (val > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
            return 0U;
        }
        val = val * 10U + digit;
        any_digit = true;
        ++s;
    }
    return any_digit ? val : 0U;
}

[[nodiscard]] std::uint64_t query_content_length(HINTERNET request) noexcept {
    if (!request) {
        return 0U;
    }
    wchar_t buf[64]{};
    DWORD buf_bytes = sizeof(buf);
    if (!WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_CONTENT_LENGTH,
            WINHTTP_HEADER_NAME_BY_INDEX,
            buf,
            &buf_bytes,
            WINHTTP_NO_HEADER_INDEX)) {
        return 0U;
    }
    buf[(sizeof(buf) / sizeof(wchar_t)) - 1U] = L'\0';
    return parse_u64_wide(buf);
}

[[nodiscard]] bool atomic_replace_file(const std::filesystem::path& tmp_path, const std::filesystem::path& dst_path) {
    if (MoveFileExW(
            tmp_path.c_str(),
            dst_path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    std::error_code ec;
    std::filesystem::rename(tmp_path, dst_path, ec);
    return !ec;
}

struct DownloadTask {
    std::string filename;
    std::filesystem::path target_path;
    std::vector<std::string> urls;
};

} // namespace

struct SingModelManager::Impl {
    std::filesystem::path models_dir;
    bool using_default_dir{false};

    mutable std::mutex state_mutex;
    bool downloading{false};
    float download_progress{0.0f};
    std::uint64_t bytes_downloaded{0U};
    std::uint64_t bytes_total{0U};
    std::string live_status_text;
    std::string terminal_error_text;

    std::atomic<bool> cancel_requested{false};
    std::mutex handle_mutex;
    HINTERNET active_request{nullptr};

    std::mutex lifecycle_mutex;
    std::thread worker;

    // Closes active WinHTTP request handle at most once (race-free cancellation).
    void close_active_request() noexcept {
        HINTERNET to_close = nullptr;
        {
            std::lock_guard<std::mutex> lock(handle_mutex);
            to_close = active_request;
            active_request = nullptr;
        }
        if (to_close) {
            WinHttpCloseHandle(to_close);
        }
    }

    // Registers an opened request handle; returns false and closes it immediately if cancelled.
    [[nodiscard]] bool register_active_request(HINTERNET req) noexcept {
        if (!req) {
            return false;
        }
        std::lock_guard<std::mutex> lock(handle_mutex);
        if (cancel_requested.load(std::memory_order_acquire)) {
            WinHttpCloseHandle(req);
            return false;
        }
        active_request = req;
        return true;
    }

    void update_progress(
        const std::string& filename,
        std::size_t file_index,
        std::size_t total_files,
        std::uint64_t file_downloaded,
        std::uint64_t file_total) {
        double file_frac = 0.0;
        if (file_total > 0U) {
            file_frac = std::clamp(
                static_cast<double>(file_downloaded) / static_cast<double>(file_total),
                0.0,
                1.0);
        }
        const double overall = (total_files > 0U)
            ? std::clamp((static_cast<double>(file_index) + file_frac) / static_cast<double>(total_files), 0.0, 1.0)
            : 0.0;

        std::string text;
        if (file_total > 0U) {
            const int pct = std::clamp(static_cast<int>(std::llround(file_frac * 100.0)), 0, 100);
            text = "Downloading " + filename + " (" + std::to_string(pct) + "%)";
        } else {
            text = "Downloading " + filename + "...";
        }

        std::lock_guard<std::mutex> lock(state_mutex);
        download_progress = static_cast<float>(overall);
        bytes_downloaded = file_downloaded;
        bytes_total = file_total;
        live_status_text = std::move(text);
    }

    [[nodiscard]] bool download_single_url(
        const DownloadTask& task,
        std::string_view url,
        std::size_t file_index,
        std::size_t total_files,
        std::string& error_out) {
        if (cancel_requested.load(std::memory_order_acquire)) {
            error_out = "Download cancelled";
            return false;
        }

        const std::wstring url_w = utf8_to_wide(url);
        if (url_w.empty()) {
            error_out = "Invalid download URL";
            return false;
        }

        URL_COMPONENTSW uc{};
        uc.dwStructSize = sizeof(uc);
        uc.dwHostNameLength = static_cast<DWORD>(-1);
        uc.dwUrlPathLength = static_cast<DWORD>(-1);
        uc.dwExtraInfoLength = static_cast<DWORD>(-1);

        if (!WinHttpCrackUrl(url_w.c_str(), static_cast<DWORD>(url_w.size()), 0U, &uc) ||
            !uc.lpszHostName ||
            uc.dwHostNameLength == 0U) {
            error_out = "Failed to parse model URL";
            return false;
        }

        const std::wstring host_buf(uc.lpszHostName, uc.dwHostNameLength);
        std::wstring path_buf = (uc.lpszUrlPath && uc.dwUrlPathLength > 0U)
            ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength)
            : std::wstring(L"/");
        if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0U) {
            path_buf.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
        }

        WinHttpHandle session(WinHttpOpen(
            L"BetterAMSing/1.0",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0U));
        if (!session) {
            session.reset(WinHttpOpen(
                L"BetterAMSing/1.0",
                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                WINHTTP_NO_PROXY_NAME,
                WINHTTP_NO_PROXY_BYPASS,
                0U));
        }
        if (!session) {
            error_out = "WinHTTP session init failed";
            return false;
        }

        static_cast<void>(WinHttpSetTimeouts(
            session.handle,
            kResolveTimeoutMs,
            kConnectTimeoutMs,
            kSendTimeoutMs,
            kReceiveTimeoutMs));

        WinHttpHandle connect(WinHttpConnect(session.handle, host_buf.c_str(), uc.nPort, 0U));
        if (!connect) {
            error_out = "Failed to connect to model host";
            return false;
        }

        const DWORD open_flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0U;
        HINTERNET raw_req = WinHttpOpenRequest(
            connect.handle,
            L"GET",
            path_buf.c_str(),
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            open_flags);
        if (!register_active_request(raw_req)) {
            error_out = cancel_requested.load(std::memory_order_acquire)
                ? "Download cancelled"
                : "Failed to open HTTP request";
            return false;
        }

        struct ActiveRequestGuard {
            Impl* owner;
            ~ActiveRequestGuard() { owner->close_active_request(); }
        } req_guard{this};

        DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        static_cast<void>(WinHttpSetOption(
            raw_req,
            WINHTTP_OPTION_REDIRECT_POLICY,
            &redirect_policy,
            sizeof(redirect_policy)));

        if (!WinHttpSendRequest(
                raw_req,
                WINHTTP_NO_ADDITIONAL_HEADERS,
                0U,
                WINHTTP_NO_REQUEST_DATA,
                0U,
                0U,
                0U)) {
            error_out = cancel_requested.load(std::memory_order_acquire)
                ? "Download cancelled"
                : "Failed to send model download request";
            return false;
        }

        if (!WinHttpReceiveResponse(raw_req, nullptr)) {
            error_out = cancel_requested.load(std::memory_order_acquire)
                ? "Download cancelled"
                : "Failed to receive model download response";
            return false;
        }

        DWORD status_code = 0U;
        DWORD status_size = sizeof(status_code);
        if (!WinHttpQueryHeaders(
                raw_req,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &status_code,
                &status_size,
                WINHTTP_NO_HEADER_INDEX) ||
            status_code != 200U) {
            error_out = "HTTP status " + std::to_string(status_code) + " downloading " + task.filename;
            return false;
        }

        const std::uint64_t total_len = query_content_length(raw_req);
        update_progress(task.filename, file_index, total_files, 0U, total_len);

        std::error_code ec;
        std::filesystem::create_directories(models_dir, ec);
        if (ec) {
            error_out = "Failed to create models directory";
            return false;
        }

        static std::atomic<std::uint64_t> tmp_seq{0U};
        const std::uint64_t seq = tmp_seq.fetch_add(1U, std::memory_order_relaxed);
        std::filesystem::path tmp_path = task.target_path;
        tmp_path += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(seq);

        auto remove_tmp = [&tmp_path]() {
            std::error_code rem_ec;
            std::filesystem::remove(tmp_path, rem_ec);
        };

        std::uint64_t downloaded = 0U;
        {
            std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) {
                error_out = "Failed to open temporary model file for writing";
                return false;
            }

            std::vector<char> chunk_buf(kChunkBytes);
            for (;;) {
                if (cancel_requested.load(std::memory_order_acquire)) {
                    ofs.close();
                    remove_tmp();
                    error_out = "Download cancelled";
                    return false;
                }

                DWORD bytes_read = 0U;
                if (!WinHttpReadData(raw_req, chunk_buf.data(), kChunkBytes, &bytes_read)) {
                    ofs.close();
                    remove_tmp();
                    error_out = cancel_requested.load(std::memory_order_acquire)
                        ? "Download cancelled"
                        : "Network error while reading model stream";
                    return false;
                }
                if (bytes_read == 0U) {
                    break;
                }

                ofs.write(chunk_buf.data(), static_cast<std::streamsize>(bytes_read));
                if (!ofs.good()) {
                    ofs.close();
                    remove_tmp();
                    error_out = "Disk write error while saving model";
                    return false;
                }

                downloaded += static_cast<std::uint64_t>(bytes_read);
                update_progress(task.filename, file_index, total_files, downloaded, total_len);
            }

            ofs.flush();
            if (!ofs.good()) {
                ofs.close();
                remove_tmp();
                error_out = "Disk flush error while saving model";
                return false;
            }
        }

        if (cancel_requested.load(std::memory_order_acquire)) {
            remove_tmp();
            error_out = "Download cancelled";
            return false;
        }

        if (downloaded == 0U || (total_len > 0U && downloaded < total_len)) {
            remove_tmp();
            error_out = "Incomplete model download for " + task.filename;
            return false;
        }

        if (!atomic_replace_file(tmp_path, task.target_path)) {
            remove_tmp();
            error_out = "Failed to finalize model file " + task.filename;
            return false;
        }

        return true;
    }

    void run_download_queue(std::vector<DownloadTask> tasks) {
        std::string failure_reason;
        bool all_ok = true;

        for (std::size_t idx = 0; idx < tasks.size(); ++idx) {
            if (cancel_requested.load(std::memory_order_acquire)) {
                all_ok = false;
                failure_reason = "Download cancelled";
                break;
            }

            const DownloadTask& task = tasks[idx];
            bool file_ok = false;
            std::string last_url_err;

            for (const std::string& url : task.urls) {
                if (cancel_requested.load(std::memory_order_acquire)) {
                    last_url_err = "Download cancelled";
                    break;
                }
                if (download_single_url(task, url, idx, tasks.size(), last_url_err)) {
                    file_ok = true;
                    break;
                }
            }

            if (!file_ok) {
                all_ok = false;
                failure_reason = last_url_err.empty()
                    ? ("Failed to download " + task.filename)
                    : last_url_err;
                break;
            }
        }

        std::lock_guard<std::mutex> lock(state_mutex);
        downloading = false;
        if (all_ok) {
            download_progress = 1.0f;
            live_status_text.clear();
            terminal_error_text.clear();
        } else {
            live_status_text.clear();
            terminal_error_text = failure_reason;
        }
    }
};

SingModelManager::SingModelManager(std::filesystem::path models_dir)
    : impl_(std::make_unique<Impl>()) {
    if (models_dir.empty()) {
        impl_->models_dir = default_models_dir();
        impl_->using_default_dir = true;
    } else {
        impl_->models_dir = std::move(models_dir);
        impl_->using_default_dir = false;
    }
}

SingModelManager::~SingModelManager() {
    stop();
}

std::filesystem::path SingModelManager::default_models_dir() {
    std::filesystem::path base;
    const DWORD needed = GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0U);
    if (needed > 1U) {
        std::wstring buf(static_cast<std::size_t>(needed), L'\0');
        const DWORD written = GetEnvironmentVariableW(L"USERPROFILE", buf.data(), needed);
        if (written > 0U && written < needed) {
            buf.resize(static_cast<std::size_t>(written));
            base = std::filesystem::path(buf);
        }
    }
    if (base.empty()) {
        std::error_code ec;
        base = std::filesystem::current_path(ec);
        if (ec || base.empty()) {
            base = std::filesystem::temp_directory_path(ec);
        }
    }
    return base / L".betteram" / L"models";
}

const std::filesystem::path& SingModelManager::models_dir() const noexcept {
    return impl_->models_dir;
}

SingModelPackStatus SingModelManager::inspect_status() const {
    SingModelPackStatus status{};
    status.models_dir = impl_->models_dir;

    const std::filesystem::path ort_path = impl_->models_dir / L"onnxruntime.dll";
    const std::filesystem::path voc_ft_path = impl_->models_dir / L"UVR-MDX-NET-Voc_FT.onnx";
    const std::filesystem::path inst_hq_path = impl_->models_dir / L"UVR-MDX-NET-Inst_HQ_3.onnx";

    status.onnxruntime_ready = is_nonempty_regular_file(ort_path);
    if (!status.onnxruntime_ready && impl_->using_default_dir) {
        const std::filesystem::path mod_dir = current_module_directory();
        if (!mod_dir.empty() && is_nonempty_regular_file(mod_dir / L"onnxruntime.dll")) {
            status.onnxruntime_ready = true;
        }
    }
    status.voc_ft_ready = is_nonempty_regular_file(voc_ft_path);
    status.inst_hq_ready = is_nonempty_regular_file(inst_hq_path);

    std::string live_text;
    std::string error_text;
    {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        status.downloading = impl_->downloading;
        status.download_progress = impl_->download_progress;
        status.bytes_downloaded = impl_->bytes_downloaded;
        status.bytes_total = impl_->bytes_total;
        live_text = impl_->live_status_text;
        error_text = impl_->terminal_error_text;
    }

    if (status.downloading) {
        status.status_text = live_text.empty() ? "Downloading neural sing models..." : live_text;
    } else if (!error_text.empty() && !(status.voc_ft_ready && status.inst_hq_ready)) {
        status.status_text = error_text;
    } else if (status.voc_ft_ready && status.inst_hq_ready && status.onnxruntime_ready) {
        status.status_text = "Neural Studio Ready (Voc_FT + Inst_HQ_3)";
    } else if (status.voc_ft_ready && status.onnxruntime_ready) {
        status.status_text = "Neural Studio Ready (Voc_FT)";
    } else if (status.inst_hq_ready && status.onnxruntime_ready) {
        status.status_text = "Neural Studio Ready (Inst_HQ_3)";
    } else if (status.voc_ft_ready || status.inst_hq_ready) {
        status.status_text = "Models Installed (ONNX Runtime Missing)";
    } else if (status.onnxruntime_ready) {
        status.status_text = "Neural Runtime Ready (Download Models)";
    } else {
        status.status_text = "Neural Models Not Installed";
    }

    return status;
}

bool SingModelManager::start_download_async(bool include_inst_hq) {
    std::lock_guard<std::mutex> lifecycle_lock(impl_->lifecycle_mutex);

    {
        std::lock_guard<std::mutex> state_lock(impl_->state_mutex);
        if (impl_->downloading) {
            return false;
        }
    }

    if (impl_->worker.joinable()) {
        if (impl_->worker.get_id() == std::this_thread::get_id()) {
            return false;
        }
        impl_->worker.join();
    }

    std::vector<DownloadTask> tasks;
    const std::filesystem::path voc_ft_path = impl_->models_dir / L"UVR-MDX-NET-Voc_FT.onnx";
    if (!is_nonempty_regular_file(voc_ft_path)) {
        tasks.push_back(DownloadTask{
            std::string(kVocFtModelFilename),
            voc_ft_path,
            {std::string(kVocFtPrimaryUrl), std::string(kVocFtFallbackUrl)},
        });
    }

    if (include_inst_hq) {
        const std::filesystem::path inst_hq_path = impl_->models_dir / L"UVR-MDX-NET-Inst_HQ_3.onnx";
        if (!is_nonempty_regular_file(inst_hq_path)) {
            tasks.push_back(DownloadTask{
                std::string(kInstHqModelFilename),
                inst_hq_path,
                {std::string(kInstHqPrimaryUrl)},
            });
        }
    }

    if (tasks.empty()) {
        std::lock_guard<std::mutex> state_lock(impl_->state_mutex);
        impl_->downloading = false;
        impl_->download_progress = 1.0f;
        impl_->live_status_text.clear();
        impl_->terminal_error_text.clear();
        return true;
    }

    impl_->cancel_requested.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> state_lock(impl_->state_mutex);
        impl_->downloading = true;
        impl_->download_progress = 0.0f;
        impl_->bytes_downloaded = 0U;
        impl_->bytes_total = 0U;
        impl_->terminal_error_text.clear();
        impl_->live_status_text = "Downloading " + tasks.front().filename + " (0%)";
    }

    impl_->worker = std::thread([this, queue = std::move(tasks)]() mutable {
        impl_->run_download_queue(std::move(queue));
    });
    return true;
}

void SingModelManager::cancel_download() {
    if (!impl_) {
        return;
    }
    impl_->cancel_requested.store(true, std::memory_order_release);
    impl_->close_active_request();

    std::lock_guard<std::mutex> lifecycle_lock(impl_->lifecycle_mutex);
    if (impl_->worker.joinable()) {
        if (impl_->worker.get_id() != std::this_thread::get_id()) {
            impl_->worker.join();
        }
    }
    {
        std::lock_guard<std::mutex> state_lock(impl_->state_mutex);
        impl_->downloading = false;
        impl_->live_status_text.clear();
    }
}

void SingModelManager::stop() {
    cancel_download();
}

} // namespace betteram::win
