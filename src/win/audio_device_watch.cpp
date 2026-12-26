#include "audio_device_watch.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <mmsystem.h>
#include <initguid.h>
#include <combaseapi.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <Audioclient.h>
#include <Functiondiscoverykeys_devpkey.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <thread>
#include <utility>

namespace betteram::win {

namespace {

constexpr UINT kDrvReserved = 0x0800U;
constexpr UINT kDrvQueryFunctionInstanceId = kDrvReserved + 17U;
constexpr UINT kDrvQueryFunctionInstanceIdSize = kDrvReserved + 18U;

[[nodiscard]] std::string format_hresult_hex(HRESULT hr) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    const std::uint32_t u = static_cast<std::uint32_t>(hr);
    std::string out = "0x";
    out.reserve(10U);
    for (int shift = 28; shift >= 0; shift -= 4) {
        out.push_back(kHex[(u >> static_cast<unsigned>(shift)) & 0x0FU]);
    }
    return out;
}

[[nodiscard]] std::string wide_to_utf8(const wchar_t* w) {
    if (!w || !*w) {
        return {};
    }
    const std::size_t wlen_sz = std::wcslen(w);
    if (wlen_sz == 0U || wlen_sz > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    const int wlen = static_cast<int>(wlen_sz);
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w, wlen, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, 0, w, wlen, out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(written));
    return out;
}

[[nodiscard]] char ascii_tolower(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

[[nodiscard]] bool contains_ascii_icase(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    const std::size_t last_start = haystack.size() - needle.size();
    for (std::size_t i = 0; i <= last_start; ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (ascii_tolower(haystack[i + j]) != ascii_tolower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::string normalize_ascii_lower_trimmed(std::string_view input) {
    std::size_t begin = 0;
    while (begin < input.size() && static_cast<unsigned char>(input[begin]) <= 0x20U) {
        ++begin;
    }
    std::size_t end = input.size();
    while (end > begin && static_cast<unsigned char>(input[end - 1]) <= 0x20U) {
        --end;
    }
    std::string out;
    out.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i) {
        out.push_back(ascii_tolower(input[i]));
    }
    return out;
}

[[nodiscard]] float sanitize_finite_float(float value) noexcept {
    return std::isfinite(value) ? value : 0.0f;
}

[[nodiscard]] DeviceAudioProfile sanitize_profile(DeviceAudioProfile profile) {
    for (float& gain : profile.band_gains_db) {
        gain = sanitize_finite_float(gain);
    }
    profile.preamp_db = sanitize_finite_float(profile.preamp_db);
    if (profile.eq_preset_id.empty()) {
        profile.eq_preset_id = "studio_monitors";
    }
    return profile;
}

[[nodiscard]] bool read_text_file(const std::filesystem::path& path, std::string& out, std::string* error_out) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        if (error_out) {
            *error_out = "Device profiles file does not exist";
        }
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        if (error_out) {
            *error_out = "Failed to open device profiles file for reading";
        }
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        if (error_out) {
            *error_out = "I/O error while reading device profiles file";
        }
        return false;
    }
    out = oss.str();
    return true;
}

[[nodiscard]] bool write_text_file_atomic(
    const std::filesystem::path& path,
    std::string_view content,
    std::string* error_out) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            if (error_out) {
                *error_out = "Failed to create directory for device profiles file";
            }
            return false;
        }
    }

    static std::atomic<std::uint64_t> temp_counter{0};
    const std::uint64_t seq = temp_counter.fetch_add(1U, std::memory_order_relaxed);
    std::filesystem::path tmp_path = path;
    tmp_path += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(seq);

    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            if (error_out) {
                *error_out = "Failed to open temporary device profiles file for writing";
            }
            return false;
        }
        if (!content.empty()) {
            ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp_path, ec);
            if (error_out) {
                *error_out = "I/O error while writing temporary device profiles file";
            }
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
            if (error_out) {
                *error_out = "Failed to atomically replace device profiles file";
            }
            return false;
        }
    }
    return true;
}

[[nodiscard]] HRESULT create_mm_device_enumerator(IMMDeviceEnumerator** out_enumerator) noexcept {
    if (!out_enumerator) {
        return E_POINTER;
    }
    *out_enumerator = nullptr;
    // Prefer CLSCTX_INPROC_SERVER first (works cleanly in packaged MSIX/AppContainer contexts).
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(out_enumerator));
    if (SUCCEEDED(hr) && *out_enumerator) {
        return hr;
    }
    hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(out_enumerator));
    return hr;
}

[[nodiscard]] std::optional<AudioEndpointInfo> extract_endpoint_info(IMMDevice* device) {
    if (!device) {
        return std::nullopt;
    }

    AudioEndpointInfo info{};

    LPWSTR raw_id = nullptr;
    if (SUCCEEDED(device->GetId(&raw_id)) && raw_id) {
        info.endpoint_id = wide_to_utf8(raw_id);
        CoTaskMemFree(raw_id);
    }

    bool form_factor_is_headphone = false;
    IPropertyStore* props = nullptr;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
            info.friendly_name = wide_to_utf8(pv.pwszVal);
        }
        PropVariantClear(&pv);

        if (info.friendly_name.empty()) {
            PROPVARIANT pv_desc;
            PropVariantInit(&pv_desc);
            if (SUCCEEDED(props->GetValue(PKEY_Device_DeviceDesc, &pv_desc)) && pv_desc.vt == VT_LPWSTR) {
                info.friendly_name = wide_to_utf8(pv_desc.pwszVal);
            }
            PropVariantClear(&pv_desc);
        }

        PROPVARIANT pv_form;
        PropVariantInit(&pv_form);
        if (SUCCEEDED(props->GetValue(PKEY_AudioEndpoint_FormFactor, &pv_form)) && pv_form.vt == VT_UI4) {
            form_factor_is_headphone =
                (pv_form.ulVal == static_cast<ULONG>(Headphones)) ||
                (pv_form.ulVal == static_cast<ULONG>(Headset));
        }
        PropVariantClear(&pv_form);

        props->Release();
    }

    info.is_bluetooth_or_headphone_hint =
        form_factor_is_headphone || infer_bluetooth_or_headphone_hint(info.friendly_name);

    if (info.endpoint_id.empty() && info.friendly_name.empty()) {
        return std::nullopt;
    }
    return info;
}

[[nodiscard]] std::optional<AudioEndpointInfo> query_winmm_default_render_endpoint(
    IMMDeviceEnumerator* optional_enumerator) {
    using WaveOutGetNumDevsFn = UINT(WINAPI*)();
    using WaveOutGetDevCapsWFn = MMRESULT(WINAPI*)(UINT_PTR, LPWAVEOUTCAPSW, UINT);
    using WaveOutMessageFn = MMRESULT(WINAPI*)(HWAVEOUT, UINT, DWORD_PTR, DWORD_PTR);

    bool loaded_here = false;
    HMODULE winmm = GetModuleHandleW(L"winmm.dll");
    if (!winmm) {
        winmm = LoadLibraryW(L"winmm.dll");
        loaded_here = (winmm != nullptr);
    }
    if (!winmm) {
        return std::nullopt;
    }

    struct ModuleGuard {
        HMODULE mod{nullptr};
        bool free_on_exit{false};
        ~ModuleGuard() {
            if (free_on_exit && mod) {
                FreeLibrary(mod);
            }
        }
    } guard{winmm, loaded_here};

    const auto p_num_devs =
        reinterpret_cast<WaveOutGetNumDevsFn>(GetProcAddress(winmm, "waveOutGetNumDevs"));
    const auto p_get_caps =
        reinterpret_cast<WaveOutGetDevCapsWFn>(GetProcAddress(winmm, "waveOutGetDevCapsW"));
    const auto p_message =
        reinterpret_cast<WaveOutMessageFn>(GetProcAddress(winmm, "waveOutMessage"));

    std::wstring endpoint_id_w;
    if (p_message) {
        const auto mapper = reinterpret_cast<HWAVEOUT>(static_cast<UINT_PTR>(WAVE_MAPPER));
        DWORD id_bytes = 0;
        if (p_message(
                mapper,
                kDrvQueryFunctionInstanceIdSize,
                reinterpret_cast<DWORD_PTR>(&id_bytes),
                0) == MMSYSERR_NOERROR &&
            id_bytes >= sizeof(wchar_t) &&
            id_bytes <= 4096U) {
            std::wstring buf(static_cast<std::size_t>(id_bytes / sizeof(wchar_t)) + 1U, L'\0');
            if (p_message(
                    mapper,
                    kDrvQueryFunctionInstanceId,
                    reinterpret_cast<DWORD_PTR>(buf.data()),
                    static_cast<DWORD_PTR>(id_bytes)) == MMSYSERR_NOERROR) {
                const std::size_t nul = buf.find(L'\0');
                if (nul != std::wstring::npos) {
                    buf.resize(nul);
                }
                endpoint_id_w = std::move(buf);
            }
        }
    }

    // If we retrieved the exact WASAPI endpoint ID from WinMM, prefer resolving its full friendly name via COM.
    if (optional_enumerator && !endpoint_id_w.empty()) {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(optional_enumerator->GetDevice(endpoint_id_w.c_str(), &dev)) && dev) {
            DWORD state = 0;
            const bool active = SUCCEEDED(dev->GetState(&state)) && (state == DEVICE_STATE_ACTIVE);
            auto info = extract_endpoint_info(dev);
            dev->Release();
            if (active && info && !info->friendly_name.empty()) {
                return info;
            }
        }
    }

    if (!p_get_caps) {
        return std::nullopt;
    }

    WAVEOUTCAPSW caps{};
    bool got_caps = (p_get_caps(static_cast<UINT_PTR>(WAVE_MAPPER), &caps, sizeof(caps)) == MMSYSERR_NOERROR);
    if (!got_caps && p_num_devs && p_num_devs() > 0U) {
        got_caps = (p_get_caps(0U, &caps, sizeof(caps)) == MMSYSERR_NOERROR);
    }
    if (!got_caps) {
        return std::nullopt;
    }

    caps.szPname[(sizeof(caps.szPname) / sizeof(wchar_t)) - 1U] = L'\0';
    AudioEndpointInfo info{};
    info.endpoint_id = wide_to_utf8(endpoint_id_w.c_str());
    info.friendly_name = wide_to_utf8(caps.szPname);
    info.is_bluetooth_or_headphone_hint = infer_bluetooth_or_headphone_hint(info.friendly_name);
    if (info.endpoint_id.empty() && info.friendly_name.empty()) {
        return std::nullopt;
    }
    return info;
}

// Resolves the best active Windows render endpoint with full fallback resilience:
// 1. Default eRender/eConsole (if DEVICE_STATE_ACTIVE)
// 2. Default eRender/eMultimedia (if DEVICE_STATE_ACTIVE)
// 3. Default eRender/eCommunications (if DEVICE_STATE_ACTIVE)
// 4. First active device from EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE)
//    (handles packaged apps with a stale per-app Volume Mixer default endpoint!)
// 5. WinMM WAVE_MAPPER / waveOutGetDevCapsW fallback
// 6. Any non-active default endpoint returned in steps 1-3 as last resort.
[[nodiscard]] std::optional<AudioEndpointInfo> query_best_render_endpoint(
    IMMDeviceEnumerator* enumerator,
    HRESULT* last_hr_out = nullptr) {
    HRESULT last_hr = S_OK;
    std::optional<AudioEndpointInfo> inactive_fallback;

    if (enumerator) {
        constexpr std::array<ERole, 3> kRoles = {eConsole, eMultimedia, eCommunications};
        for (const ERole role : kRoles) {
            IMMDevice* device = nullptr;
            const HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, role, &device);
            last_hr = hr;
            if (FAILED(hr) || !device) {
                continue;
            }
            DWORD state = 0;
            const bool is_active = SUCCEEDED(device->GetState(&state)) && (state == DEVICE_STATE_ACTIVE);
            auto info = extract_endpoint_info(device);
            device->Release();

            if (info && !info->friendly_name.empty()) {
                if (is_active) {
                    if (last_hr_out) {
                        *last_hr_out = S_OK;
                    }
                    return info;
                }
                if (!inactive_fallback) {
                    inactive_fallback = std::move(info);
                }
            }
        }

        IMMDeviceCollection* collection = nullptr;
        const HRESULT enum_hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
        last_hr = enum_hr;
        if (SUCCEEDED(enum_hr) && collection) {
            UINT count = 0;
            if (SUCCEEDED(collection->GetCount(&count))) {
                std::optional<AudioEndpointInfo> id_only_fallback;
                for (UINT i = 0; i < count; ++i) {
                    IMMDevice* device = nullptr;
                    if (FAILED(collection->Item(i, &device)) || !device) {
                        continue;
                    }
                    auto info = extract_endpoint_info(device);
                    device->Release();
                    if (!info) {
                        continue;
                    }
                    if (!info->friendly_name.empty()) {
                        collection->Release();
                        if (last_hr_out) {
                            *last_hr_out = S_OK;
                        }
                        return info;
                    }
                    if (!id_only_fallback) {
                        id_only_fallback = std::move(info);
                    }
                }
                if (id_only_fallback) {
                    collection->Release();
                    if (last_hr_out) {
                        *last_hr_out = S_OK;
                    }
                    return id_only_fallback;
                }
            }
            collection->Release();
        }
    }

    if (auto winmm_info = query_winmm_default_render_endpoint(enumerator)) {
        if (last_hr_out) {
            *last_hr_out = S_OK;
        }
        return winmm_info;
    }

    if (last_hr_out) {
        *last_hr_out = last_hr;
    }
    return inactive_fallback;
}

// Shared signal object decoupled from LiveAudioDeviceWatcher lifetime so late COM RPC callbacks
// during UnregisterEndpointNotificationCallback cannot touch destroyed watcher state.
struct WatcherSignal {
    std::mutex mutex;
    std::condition_variable cv;
    bool refresh_requested{false};
    bool stop_requested{false};

    void request_refresh() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stop_requested) {
                return;
            }
            refresh_requested = true;
        }
        cv.notify_all();
    }

    void request_stop() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stop_requested = true;
        }
        cv.notify_all();
    }
};

class EndpointNotificationClient final : public IMMNotificationClient {
public:
    explicit EndpointNotificationClient(std::shared_ptr<WatcherSignal> signal) noexcept
        : signal_(std::move(signal)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IMMNotificationClient))) {
            *ppvObject = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(ULONG{1}, std::memory_order_relaxed) + ULONG{1};
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = ref_count_.fetch_sub(ULONG{1}, std::memory_order_acq_rel) - ULONG{1};
        if (remaining == ULONG{0}) {
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR /*pwstrDeviceId*/, DWORD /*dwNewState*/) override {
        if (signal_) {
            signal_->request_refresh();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR /*pwstrDeviceId*/) override {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR /*pwstrDeviceId*/) override {
        if (signal_) {
            signal_->request_refresh();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(
        EDataFlow flow,
        ERole role,
        LPCWSTR /*pwstrDefaultDeviceId*/) override {
        if (flow == eRender && (role == eConsole || role == eMultimedia)) {
            if (signal_) {
                signal_->request_refresh();
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(
        LPCWSTR /*pwstrDeviceId*/,
        const PROPERTYKEY /*key*/) override {
        return S_OK;
    }

private:
    ~EndpointNotificationClient() = default;

    std::atomic<ULONG> ref_count_{1U};
    std::shared_ptr<WatcherSignal> signal_;
};

} // namespace

// ============================================================================
// Existing Read-Only Endpoint Query (Preserved + Resilient Fallbacks)
// ============================================================================

std::optional<DefaultAudioEndpointInfo> query_default_audio_endpoint(std::string* error_out) {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool need_uninit = SUCCEEDED(com_hr);

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = create_mm_device_enumerator(&enumerator);
    if (FAILED(hr) || !enumerator) {
        if (error_out) {
            *error_out = "CoCreateInstance(MMDeviceEnumerator) failed (" + format_hresult_hex(hr) + ")";
        }
        if (need_uninit) {
            CoUninitialize();
        }
        return std::nullopt;
    }

    IMMDevice* device = nullptr;
    IMMDevice* inactive_device = nullptr;
    constexpr std::array<ERole, 3> kRoles = {eMultimedia, eConsole, eCommunications};
    for (const ERole role : kRoles) {
        IMMDevice* candidate = nullptr;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, role, &candidate);
        if (SUCCEEDED(hr) && candidate) {
            DWORD state = 0;
            if (SUCCEEDED(candidate->GetState(&state)) && state == DEVICE_STATE_ACTIVE) {
                device = candidate;
                break;
            }
            if (!inactive_device) {
                inactive_device = candidate;
            } else {
                candidate->Release();
            }
        }
    }

    if (!device) {
        IMMDeviceCollection* collection = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) && collection) {
            UINT count = 0;
            if (SUCCEEDED(collection->GetCount(&count)) && count > 0U) {
                static_cast<void>(collection->Item(0U, &device));
            }
            collection->Release();
        }
    }

    if (!device && inactive_device) {
        device = inactive_device;
        inactive_device = nullptr;
    }
    if (inactive_device) {
        inactive_device->Release();
        inactive_device = nullptr;
    }

    enumerator->Release();
    if (!device) {
        if (error_out) {
            *error_out = "No active default audio render endpoint (" + format_hresult_hex(hr) + ")";
        }
        if (need_uninit) {
            CoUninitialize();
        }
        return std::nullopt;
    }

    DefaultAudioEndpointInfo info{};

    IPropertyStore* props = nullptr;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
            info.friendly_name = wide_to_utf8(pv.pwszVal);
        }
        PropVariantClear(&pv);
        props->Release();
    }

    IAudioClient* audio_client = nullptr;
    if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&audio_client))) &&
        audio_client) {
        WAVEFORMATEX* wfx = nullptr;
        if (SUCCEEDED(audio_client->GetMixFormat(&wfx)) && wfx) {
            info.mix_format.codec = "WASAPI Shared PCM";
            info.mix_format.sample_rate_hz = wfx->nSamplesPerSec;
            info.mix_format.bit_depth = wfx->wBitsPerSample;
            info.mix_format.channels = wfx->nChannels;
            CoTaskMemFree(wfx);
        }
        audio_client->Release();
    }

    device->Release();
    if (need_uninit) {
        CoUninitialize();
    }
    return info;
}

// ============================================================================
// AudioEndpointInfo Helpers & LiveAudioDeviceWatcher
// ============================================================================

bool infer_bluetooth_or_headphone_hint(std::string_view friendly_name) noexcept {
    if (friendly_name.empty()) {
        return false;
    }
    static constexpr std::array<std::string_view, 25> kHints = {
        "headphone",
        "headset",
        "earbud",
        "earphone",
        "airpod",
        "buds",
        "bluetooth",
        "hands-free",
        "bth",
        "in-ear",
        "over-ear",
        "on-ear",
        "iem",
        "wh-1000",
        "wf-1000",
        "qc35",
        "qc45",
        "qc ultra",
        "hd 600",
        "hd600",
        "hd 650",
        "hd650",
        "hd 800",
        "dt 770",
        "dt 990",
    };

    for (const std::string_view token : kHints) {
        if (contains_ascii_icase(friendly_name, token)) {
            return true;
        }
    }
    return false;
}

std::optional<AudioEndpointInfo> query_default_console_audio_endpoint(std::string* error_out) {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool need_uninit = SUCCEEDED(com_hr);

    IMMDeviceEnumerator* enumerator = nullptr;
    const HRESULT create_hr = create_mm_device_enumerator(&enumerator);

    HRESULT query_hr = create_hr;
    auto info = query_best_render_endpoint(enumerator, &query_hr);

    if (enumerator) {
        enumerator->Release();
    }
    if (need_uninit) {
        CoUninitialize();
    }
    if (!info && error_out) {
        *error_out = "No active default console audio render endpoint (com=" +
                     format_hresult_hex(com_hr) + ", enum=" + format_hresult_hex(create_hr) +
                     ", query=" + format_hresult_hex(query_hr) + ")";
    }
    return info;
}

struct LiveAudioDeviceWatcher::Impl {
    mutable std::mutex state_mutex;
    DeviceChangedCallback callback;
    std::optional<AudioEndpointInfo> current_endpoint;

    std::mutex lifecycle_mutex;
    std::condition_variable startup_cv;
    bool startup_complete{false};
    bool startup_ok{false};
    std::atomic<bool> running{false};
    std::shared_ptr<WatcherSignal> signal;
    std::thread worker;

    void notify_callback(const AudioEndpointInfo& info) {
        DeviceChangedCallback cb_copy;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            current_endpoint = info;
            cb_copy = callback;
        }
        if (cb_copy) {
            cb_copy(info);
        }
    }

    void worker_loop(std::shared_ptr<WatcherSignal> sig, bool notify_initial) {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool need_uninit = SUCCEEDED(com_hr);

        IMMDeviceEnumerator* enumerator = nullptr;
        EndpointNotificationClient* client = nullptr;
        bool registered = false;
        std::optional<AudioEndpointInfo> last_emitted;

        if (SUCCEEDED(com_hr) || com_hr == RPC_E_CHANGED_MODE) {
            const HRESULT hr = create_mm_device_enumerator(&enumerator);
            if (SUCCEEDED(hr) && enumerator) {
                last_emitted = query_best_render_endpoint(enumerator);
                if (last_emitted) {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    current_endpoint = last_emitted;
                }

                client = new EndpointNotificationClient(sig);
                if (SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(client))) {
                    registered = true;
                } else {
                    client->Release();
                    client = nullptr;
                }
            }
        }

        if (!last_emitted) {
            last_emitted = query_winmm_default_render_endpoint(enumerator);
            if (last_emitted) {
                std::lock_guard<std::mutex> lock(state_mutex);
                current_endpoint = last_emitted;
            }
        }

        const bool init_ok = (enumerator != nullptr && registered);
        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex);
            startup_ok = init_ok;
            startup_complete = true;
            running.store(init_ok, std::memory_order_release);
        }
        startup_cv.notify_all();

        if (init_ok) {
            if (notify_initial && last_emitted) {
                bool stopped_early = false;
                {
                    std::lock_guard<std::mutex> lock(sig->mutex);
                    stopped_early = sig->stop_requested;
                }
                if (!stopped_early) {
                    notify_callback(*last_emitted);
                }
            }

            for (;;) {
                {
                    std::unique_lock<std::mutex> lock(sig->mutex);
                    sig->cv.wait(lock, [&sig]() {
                        return sig->stop_requested || sig->refresh_requested;
                    });
                    if (sig->stop_requested) {
                        break;
                    }
                    sig->refresh_requested = false;
                }

                const auto refreshed = query_best_render_endpoint(enumerator);
                if (refreshed && (!last_emitted || *refreshed != *last_emitted)) {
                    last_emitted = refreshed;
                    notify_callback(*refreshed);
                } else if (!refreshed && last_emitted) {
                    last_emitted.reset();
                    AudioEndpointInfo empty_info{};
                    notify_callback(empty_info);
                }
            }
        }

        if (enumerator && client) {
            if (registered) {
                static_cast<void>(enumerator->UnregisterEndpointNotificationCallback(client));
            }
            client->Release();
            client = nullptr;
        }
        if (enumerator) {
            enumerator->Release();
            enumerator = nullptr;
        }
        if (need_uninit) {
            CoUninitialize();
        }

        running.store(false, std::memory_order_release);
    }
};

LiveAudioDeviceWatcher::LiveAudioDeviceWatcher()
    : impl_(std::make_unique<Impl>()) {}

LiveAudioDeviceWatcher::~LiveAudioDeviceWatcher() {
    stop();
}

void LiveAudioDeviceWatcher::set_on_device_changed(DeviceChangedCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->callback = std::move(callback);
}

bool LiveAudioDeviceWatcher::start(DeviceChangedCallback on_device_changed, bool notify_initial) {
    stop();

    if (on_device_changed) {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        impl_->callback = std::move(on_device_changed);
    }

    auto sig = std::make_shared<WatcherSignal>();
    {
        std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
        impl_->startup_complete = false;
        impl_->startup_ok = false;
        impl_->signal = sig;
    }

    impl_->worker = std::thread(&Impl::worker_loop, impl_.get(), sig, notify_initial);

    bool ok = false;
    {
        std::unique_lock<std::mutex> lock(impl_->lifecycle_mutex);
        impl_->startup_cv.wait(lock, [this]() { return impl_->startup_complete; });
        ok = impl_->startup_ok;
    }

    if (!ok) {
        stop();
    }
    return ok;
}

void LiveAudioDeviceWatcher::stop() {
    std::shared_ptr<WatcherSignal> sig;
    {
        std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
        sig = impl_->signal;
    }
    if (sig) {
        sig->request_stop();
    }
    if (impl_->worker.joinable()) {
        if (impl_->worker.get_id() == std::this_thread::get_id()) {
            // Stop requested from inside callback; signal was set so worker will exit
            // right after the callback unwinds, and the owner thread will join on stop/dtor.
            return;
        }
        impl_->worker.join();
    }
    {
        std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
        impl_->signal.reset();
        impl_->running.store(false, std::memory_order_release);
    }
}

bool LiveAudioDeviceWatcher::is_running() const noexcept {
    return impl_->running.load(std::memory_order_acquire);
}

std::optional<AudioEndpointInfo> LiveAudioDeviceWatcher::current_endpoint() const {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    return impl_->current_endpoint;
}

// ============================================================================
// DeviceProfileStore
// ============================================================================

DeviceProfileStore::DeviceProfileStore(std::filesystem::path file_path)
    : file_path_(file_path.empty() ? default_profiles_path() : std::move(file_path)) {}

std::filesystem::path DeviceProfileStore::default_profiles_path() {
    std::filesystem::path base;
    const DWORD needed = GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0);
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
    return base / L".betteram" / L"device_profiles.json";
}

bool DeviceProfileStore::load(std::string* error_out) {
    std::string content;
    if (!read_text_file(file_path_, content, error_out)) {
        return false;
    }
    return deserialize_json(content, error_out);
}

bool DeviceProfileStore::save(std::string* error_out) const {
    const std::string json_text = serialize_json();
    return write_text_file_atomic(file_path_, json_text, error_out);
}

void DeviceProfileStore::upsert_profile(const DeviceAudioProfile& profile) {
    DeviceAudioProfile clean = sanitize_profile(profile);
    std::lock_guard<std::mutex> lock(mutex_);

    if (!clean.endpoint_id.empty()) {
        for (auto& existing : profiles_) {
            if (existing.endpoint_id == clean.endpoint_id) {
                existing = std::move(clean);
                return;
            }
        }
    } else if (!clean.friendly_name.empty()) {
        const std::string target_name = normalize_ascii_lower_trimmed(clean.friendly_name);
        for (auto& existing : profiles_) {
            if (existing.endpoint_id.empty() &&
                normalize_ascii_lower_trimmed(existing.friendly_name) == target_name) {
                existing = std::move(clean);
                return;
            }
        }
    }

    profiles_.push_back(std::move(clean));
}

bool DeviceProfileStore::remove_profile(std::string_view endpoint_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto old_size = profiles_.size();
    profiles_.erase(
        std::remove_if(
            profiles_.begin(),
            profiles_.end(),
            [endpoint_id](const DeviceAudioProfile& p) { return p.endpoint_id == endpoint_id; }),
        profiles_.end());
    return profiles_.size() != old_size;
}

std::optional<DeviceAudioProfile> DeviceProfileStore::find_profile(
    std::string_view endpoint_id,
    std::string_view friendly_name) const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!endpoint_id.empty()) {
        for (const auto& p : profiles_) {
            if (!p.endpoint_id.empty() && p.endpoint_id == endpoint_id) {
                return p;
            }
        }
    }

    const std::string target_name = normalize_ascii_lower_trimmed(friendly_name);
    if (!target_name.empty()) {
        for (const auto& p : profiles_) {
            if (normalize_ascii_lower_trimmed(p.friendly_name) == target_name) {
                return p;
            }
        }
    }

    return std::nullopt;
}

std::vector<DeviceAudioProfile> DeviceProfileStore::list_profiles() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return profiles_;
}

std::string DeviceProfileStore::serialize_json() const {
    std::vector<DeviceAudioProfile> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = profiles_;
    }

    nlohmann::json arr = nlohmann::json::array();
    for (const auto& p : snapshot) {
        nlohmann::json gains = nlohmann::json::array();
        for (const float g : p.band_gains_db) {
            gains.push_back(sanitize_finite_float(g));
        }

        arr.push_back(nlohmann::json{
            {"endpoint_id", p.endpoint_id},
            {"friendly_name", p.friendly_name},
            {"eq_preset_id", p.eq_preset_id},
            {"band_gains_db", std::move(gains)},
            {"preamp_db", sanitize_finite_float(p.preamp_db)},
            {"crossfeed_enabled", p.crossfeed_enabled},
            {"night_volume_enabled", p.night_volume_enabled},
            {"atmos_leveler_enabled", p.atmos_leveler_enabled},
            {"bass_boost_enabled", p.bass_boost_enabled},
        });
    }

    nlohmann::json root{
        {"schema_version", 1},
        {"profiles", std::move(arr)},
    };
    return root.dump(2);
}

bool DeviceProfileStore::deserialize_json(std::string_view json_text, std::string* error_out) {
    const auto parsed = nlohmann::json::parse(json_text.begin(), json_text.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        if (error_out) {
            *error_out = "Invalid device profiles JSON: root must be a JSON object";
        }
        return false;
    }

    const auto profiles_it = parsed.find("profiles");
    if (profiles_it == parsed.end() || !profiles_it->is_array()) {
        if (error_out) {
            *error_out = "Invalid device profiles JSON: missing 'profiles' array";
        }
        return false;
    }

    std::vector<DeviceAudioProfile> loaded;
    loaded.reserve(profiles_it->size());

    for (const auto& item : *profiles_it) {
        if (!item.is_object()) {
            continue;
        }

        DeviceAudioProfile p{};
        if (const auto it = item.find("endpoint_id"); it != item.end() && it->is_string()) {
            p.endpoint_id = it->get<std::string>();
        }
        if (const auto it = item.find("friendly_name"); it != item.end() && it->is_string()) {
            p.friendly_name = it->get<std::string>();
        }
        if (const auto it = item.find("eq_preset_id"); it != item.end() && it->is_string()) {
            p.eq_preset_id = it->get<std::string>();
        }
        if (const auto it = item.find("band_gains_db"); it != item.end() && it->is_array()) {
            const std::size_t count = std::min<std::size_t>(it->size(), p.band_gains_db.size());
            for (std::size_t i = 0; i < count; ++i) {
                const auto& elem = (*it)[i];
                if (elem.is_number()) {
                    p.band_gains_db[i] = sanitize_finite_float(elem.get<float>());
                }
            }
        }
        if (const auto it = item.find("preamp_db"); it != item.end() && it->is_number()) {
            p.preamp_db = sanitize_finite_float(it->get<float>());
        }
        if (const auto it = item.find("crossfeed_enabled"); it != item.end() && it->is_boolean()) {
            p.crossfeed_enabled = it->get<bool>();
        }
        if (const auto it = item.find("night_volume_enabled"); it != item.end() && it->is_boolean()) {
            p.night_volume_enabled = it->get<bool>();
        }
        if (const auto it = item.find("atmos_leveler_enabled"); it != item.end() && it->is_boolean()) {
            p.atmos_leveler_enabled = it->get<bool>();
        }
        if (const auto it = item.find("bass_boost_enabled"); it != item.end() && it->is_boolean()) {
            p.bass_boost_enabled = it->get<bool>();
        }

        loaded.push_back(sanitize_profile(std::move(p)));
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        profiles_ = std::move(loaded);
    }
    return true;
}

} // namespace betteram::win
