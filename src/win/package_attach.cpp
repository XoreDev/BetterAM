#include "package_attach.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <ShObjIdl_core.h>
#include <appmodel.h>
#include <combaseapi.h>

#include <cstdlib>
#include <vector>

namespace betteram::win {

namespace {

constexpr wchar_t kAppleMusicFamily[] = L"AppleInc.AppleMusicWin_nzyj5cx40ttqa";

struct HandleGuard {
    HANDLE h{nullptr};
    ~HandleGuard() {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};

struct ComGuard {
    HRESULT hr{E_FAIL};
    ComGuard() { hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); }
    ~ComGuard() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

} // namespace

std::optional<InstalledAppleMusic> find_apple_music_package(std::string* error_out) {
    UINT32 count = 0;
    UINT32 buffer_len = 0;
    LONG rc = GetPackagesByPackageFamily(kAppleMusicFamily, &count, nullptr, &buffer_len, nullptr);
    if (rc != ERROR_INSUFFICIENT_BUFFER || count == 0) {
        if (error_out) *error_out = "AppleInc.AppleMusicWin MSIX package not found for current user";
        return std::nullopt;
    }

    std::vector<PWSTR> names(count);
    std::vector<wchar_t> buffer(buffer_len);
    rc = GetPackagesByPackageFamily(kAppleMusicFamily, &count, names.data(), &buffer_len, buffer.data());
    if (rc != ERROR_SUCCESS || count == 0) {
        if (error_out) *error_out = "GetPackagesByPackageFamily failed";
        return std::nullopt;
    }

    const std::wstring full_name_w(names[0]);
    UINT32 path_len = 0;
    rc = GetPackagePathByFullName(full_name_w.c_str(), &path_len, nullptr);
    if (rc != ERROR_INSUFFICIENT_BUFFER || path_len == 0) {
        if (error_out) *error_out = "GetPackagePathByFullName failed";
        return std::nullopt;
    }

    std::wstring path_w(path_len, L'\0');
    rc = GetPackagePathByFullName(full_name_w.c_str(), &path_len, path_w.data());
    if (rc != ERROR_SUCCESS) {
        if (error_out) *error_out = "GetPackagePathByFullName read failed";
        return std::nullopt;
    }
    while (!path_w.empty() && path_w.back() == L'\0') path_w.pop_back();

    // Parse version from PackageFullName: <Name>_<Version>_<Arch>_<ResId>_<PublisherId>
    const std::string full_name = wide_to_utf8(full_name_w);
    const std::size_t first_us = full_name.find('_');
    const std::size_t second_us = (first_us != std::string::npos) ? full_name.find('_', first_us + 1) : std::string::npos;
    if (first_us == std::string::npos || second_us == std::string::npos) {
        if (error_out) *error_out = "Unexpected PackageFullName format: " + full_name;
        return std::nullopt;
    }

    const std::string ver_str = full_name.substr(first_us + 1, second_us - first_us - 1);
    const auto parsed_ver = betteram::core::parse_package_version(ver_str);
    if (!parsed_ver) {
        if (error_out) *error_out = "Unable to parse MSIX version: " + ver_str;
        return std::nullopt;
    }

    return InstalledAppleMusic{
        .package_full_name = full_name,
        .version_string = ver_str,
        .version = *parsed_ver,
        .install_dir = std::filesystem::path(path_w),
    };
}

std::filesystem::path betteram_data_root() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::filesystem::path(buf) / L".betteram";
    }
    return std::filesystem::temp_directory_path() / L".betteram";
}

namespace {

constexpr wchar_t kLogonTaskName[] = L"BetterAM\\AutoRegister";
constexpr wchar_t kRunRegSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunRegValue[] = L"BetterAMAutoRegister";
constexpr wchar_t kUninstallSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\BetterAM";

bool run_hidden_command(std::wstring cmdline, DWORD* exit_code_out = nullptr, DWORD timeout_ms = 12000) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(
            nullptr,
            cmdline.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        return false;
    }
    const DWORD wait = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD code = 1;
    if (wait == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exit_code_out) *exit_code_out = code;
    return (wait == WAIT_OBJECT_0 && code == 0);
}

bool set_hkcu_reg_sz(HKEY key, const wchar_t* name, const std::wstring& value) {
    const DWORD bytes = static_cast<DWORD>((value.size() + 1u) * sizeof(wchar_t));
    return RegSetValueExW(
               key,
               name,
               0,
               REG_SZ,
               reinterpret_cast<const BYTE*>(value.c_str()),
               bytes) == ERROR_SUCCESS;
}

bool set_hkcu_reg_dword(HKEY key, const wchar_t* name, DWORD value) {
    return RegSetValueExW(
               key,
               name,
               0,
               REG_DWORD,
               reinterpret_cast<const BYTE*>(&value),
               sizeof(value)) == ERROR_SUCCESS;
}

} // namespace

bool migrate_legacy_betteram_data_root(std::string* note_out) {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return false;
    }
    const std::filesystem::path legacy_root = std::filesystem::path(buf) / L".betteram";
    const std::filesystem::path new_root = std::filesystem::path(buf) / L".betteram";

    std::error_code ec;
    if (!std::filesystem::exists(legacy_root, ec)) {
        return false;
    }
    const std::filesystem::path new_db = new_root / L"betteram.db";
    if (std::filesystem::exists(new_db, ec)) {
        return false; // Already migrated or freshly initialized.
    }

    std::filesystem::create_directories(new_root, ec);
    if (ec) {
        return false;
    }

    std::size_t copied_items = 0;
    const auto legacy_db = legacy_root / L"betteram.db";
    if (std::filesystem::exists(legacy_db, ec)) {
        std::filesystem::copy_file(legacy_db, new_db, std::filesystem::copy_options::skip_existing, ec);
        if (!ec) ++copied_items;
    }

    for (const auto& entry : std::filesystem::directory_iterator(legacy_root, ec)) {
        const auto fname = entry.path().filename();
        const std::wstring fl = fname.wstring();
        // Skip old binaries, runtime SHM/logs, and legacy DB files already mapped above.
        if (_wcsicmp(fl.c_str(), L"bin") == 0 ||
            _wcsicmp(fl.c_str(), L"logs") == 0 ||
            _wcsicmp(fl.c_str(), L"betteram.db") == 0 ||
            _wcsicmp(fl.c_str(), L"betteram.db-wal") == 0 ||
            _wcsicmp(fl.c_str(), L"betteram.db-shm") == 0 ||
            _wcsicmp(fl.c_str(), L"audio_live.shm") == 0) {
            continue;
        }
        const auto dest = new_root / fname;
        std::error_code copy_ec;
        if (entry.is_directory(copy_ec)) {
            std::filesystem::copy(
                entry.path(),
                dest,
                std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing,
                copy_ec);
            if (!copy_ec) ++copied_items;
        } else if (entry.is_regular_file(copy_ec)) {
            std::filesystem::copy_file(
                entry.path(),
                dest,
                std::filesystem::copy_options::skip_existing,
                copy_ec);
            if (!copy_ec) ++copied_items;
        }
    }

    if (note_out) {
        *note_out = "Migrated " + std::to_string(copied_items) + " item(s) from .betteram to .betteram";
    }
    return copied_items > 0;
}

bool install_logon_autoregister(
    const std::filesystem::path& host_exe_path,
    std::string* error_out) {
    const std::wstring abs_host = std::filesystem::absolute(host_exe_path).wstring();
    const std::wstring task_cmd = L"\\\"" + abs_host + L"\\\" --register-quiet";
    const std::wstring schtasks_cmd =
        L"schtasks.exe /Create /TN \"" + std::wstring(kLogonTaskName) +
        L"\" /TR \"" + task_cmd + L"\" /SC ONLOGON /RL LIMITED /F";

    DWORD code = 0;
    if (run_hidden_command(schtasks_cmd, &code)) {
        // Clean up any legacy HKCU\Run fallback so we don't fire twice on sign-in.
        HKEY run_key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegSubKey, 0, KEY_SET_VALUE, &run_key) == ERROR_SUCCESS) {
            RegDeleteValueW(run_key, kRunRegValue);
            RegCloseKey(run_key);
        }
        return true;
    }

    // Fallback: HKCU\Software\Microsoft\Windows\CurrentVersion\Run (standard-user, zero admin).
    HKEY run_key = nullptr;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kRunRegSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &run_key,
            nullptr) == ERROR_SUCCESS) {
        const std::wstring val = L"\"" + abs_host + L"\" --register-quiet";
        const bool ok = set_hkcu_reg_sz(run_key, kRunRegValue, val);
        RegCloseKey(run_key);
        if (ok) return true;
    }

    if (error_out) {
        *error_out = "Unable to register logon persistence via Task Scheduler or HKCU\\Run";
    }
    return false;
}

bool remove_logon_autoregister(std::string* error_out) {
    (void)error_out;
    DWORD code = 0;
    const std::wstring del_cmd = L"schtasks.exe /Delete /TN \"" + std::wstring(kLogonTaskName) + L"\" /F";
    static_cast<void>(run_hidden_command(del_cmd, &code));

    HKEY run_key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegSubKey, 0, KEY_SET_VALUE, &run_key) == ERROR_SUCCESS) {
        RegDeleteValueW(run_key, kRunRegValue);
        RegCloseKey(run_key);
    }
    return true;
}

bool is_logon_autoregister_installed() {
    DWORD code = 1;
    const std::wstring query_cmd = L"schtasks.exe /Query /TN \"" + std::wstring(kLogonTaskName) + L"\"";
    if (run_hidden_command(query_cmd, &code)) {
        return true;
    }
    HKEY run_key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegSubKey, 0, KEY_QUERY_VALUE, &run_key) == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD size = 0;
        const LONG rc = RegQueryValueExW(run_key, kRunRegValue, nullptr, &type, nullptr, &size);
        RegCloseKey(run_key);
        if (rc == ERROR_SUCCESS && size > 0) return true;
    }
    return false;
}

bool register_add_remove_programs(
    const std::filesystem::path& install_dir,
    const std::filesystem::path& setup_exe_path,
    std::string_view version_str,
    std::string* error_out) {
    HKEY key = nullptr;
    const LONG rc = RegCreateKeyExW(
        HKEY_CURRENT_USER,
        kUninstallSubKey,
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE,
        nullptr,
        &key,
        nullptr);
    if (rc != ERROR_SUCCESS || !key) {
        if (error_out) *error_out = "Failed to open HKCU Uninstall registry key";
        return false;
    }

    const std::wstring abs_dir = std::filesystem::absolute(install_dir).wstring();
    const std::wstring abs_setup = std::filesystem::absolute(setup_exe_path).wstring();
    const std::wstring ver_w = utf8_to_wide(version_str.empty() ? "1.0.0" : version_str);

    bool ok = true;
    ok = set_hkcu_reg_sz(key, L"DisplayName", L"Better Apple Music (BetterAM)") && ok;
    ok = set_hkcu_reg_sz(key, L"DisplayVersion", ver_w) && ok;
    ok = set_hkcu_reg_sz(key, L"Publisher", L"BetterAM") && ok;
    ok = set_hkcu_reg_sz(key, L"InstallLocation", abs_dir) && ok;
    ok = set_hkcu_reg_sz(key, L"DisplayIcon", abs_setup) && ok;
    ok = set_hkcu_reg_sz(key, L"UninstallString", L"\"" + abs_setup + L"\" --uninstall-gui") && ok;
    ok = set_hkcu_reg_sz(key, L"QuietUninstallString", L"\"" + abs_setup + L"\" --uninstall") && ok;
    ok = set_hkcu_reg_dword(key, L"NoModify", 1u) && ok;
    ok = set_hkcu_reg_dword(key, L"NoRepair", 0u) && ok;
    RegCloseKey(key);
    if (!ok && error_out) {
        *error_out = "Failed writing one or more Add/Remove Programs values";
    }
    return ok;
}

bool unregister_add_remove_programs() {
    const LONG rc = RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallSubKey);
    return (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
}

bool is_vcredist_available() {
    wchar_t path_buf[MAX_PATH]{};
    const DWORD a = SearchPathW(nullptr, L"VCRUNTIME140.dll", nullptr, MAX_PATH, path_buf, nullptr);
    const DWORD b = SearchPathW(nullptr, L"MSVCP140.dll", nullptr, MAX_PATH, path_buf, nullptr);
    return (a > 0 && b > 0);
}

bool register_package_debugger(
    const std::string& package_full_name,
    const std::filesystem::path& host_exe_path,
    std::string* error_out) {
    ComGuard com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) {
        if (error_out) *error_out = "CoInitializeEx failed";
        return false;
    }

    IPackageDebugSettings* dbg = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_PackageDebugSettings,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&dbg));
    if (FAILED(hr) || !dbg) {
        if (error_out) *error_out = "CoCreateInstance(CLSID_PackageDebugSettings) failed";
        return false;
    }

    const std::wstring pkg_w = utf8_to_wide(package_full_name);
    const std::wstring cmd_w = L"\"" + host_exe_path.wstring() + L"\" --attach";
    hr = dbg->EnableDebugging(pkg_w.c_str(), cmd_w.c_str(), nullptr);
    dbg->Release();

    if (FAILED(hr)) {
        if (error_out) *error_out = "IPackageDebugSettings::EnableDebugging failed";
        return false;
    }
    return true;
}

bool unregister_package_debugger(
    const std::string& package_full_name,
    std::string* error_out) {
    ComGuard com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) {
        if (error_out) *error_out = "CoInitializeEx failed";
        return false;
    }

    IPackageDebugSettings* dbg = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_PackageDebugSettings,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&dbg));
    if (FAILED(hr) || !dbg) {
        if (error_out) *error_out = "CoCreateInstance(CLSID_PackageDebugSettings) failed";
        return false;
    }

    const std::wstring pkg_w = utf8_to_wide(package_full_name);
    hr = dbg->DisableDebugging(pkg_w.c_str());
    dbg->Release();

    if (FAILED(hr)) {
        if (error_out) *error_out = "IPackageDebugSettings::DisableDebugging failed";
        return false;
    }
    return true;
}

bool inject_runtime_dll(
    std::uint32_t pid,
    const std::filesystem::path& runtime_dll_path,
    std::string* error_out) {
    if (!std::filesystem::exists(runtime_dll_path)) {
        if (error_out) *error_out = "Runtime DLL does not exist: " + runtime_dll_path.string();
        return false;
    }

    // If a sibling sqlite3.dll sits beside betteram-runtime.dll, preload it in the target process
    // first so LoadLibraryW resolves it cleanly even inside an MSIX packaged directory.
    const auto sibling_sqlite = runtime_dll_path.parent_path() / "sqlite3.dll";
    if (runtime_dll_path.filename() != "sqlite3.dll" && std::filesystem::exists(sibling_sqlite)) {
        std::string ignored;
        static_cast<void>(inject_runtime_dll(pid, sibling_sqlite, &ignored));
    }

    HandleGuard proc{OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE,
        pid)};
    if (!proc.h) {
        if (error_out) *error_out = "OpenProcess failed for PID " + std::to_string(pid);
        return false;
    }

    const std::wstring dll_w = std::filesystem::absolute(runtime_dll_path).wstring();
    const SIZE_T bytes = (dll_w.size() + 1) * sizeof(wchar_t);

    void* remote_mem = VirtualAllocEx(proc.h, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_mem) {
        if (error_out) *error_out = "VirtualAllocEx failed";
        return false;
    }

    bool ok = false;
    SIZE_T written = 0;
    if (WriteProcessMemory(proc.h, remote_mem, dll_w.c_str(), bytes, &written) && written == bytes) {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        auto load_lib = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(k32, "LoadLibraryW"));
        if (load_lib) {
            HandleGuard thread{CreateRemoteThread(proc.h, nullptr, 0, load_lib, remote_mem, 0, nullptr)};
            if (thread.h) {
                const DWORD wait = WaitForSingleObject(thread.h, 8000);
                DWORD exit_code = 0;
                if (wait == WAIT_OBJECT_0 && GetExitCodeThread(thread.h, &exit_code) && exit_code != 0) {
                    ok = true;
                } else if (error_out) {
                    *error_out = "Remote LoadLibraryW timed out or returned null HMODULE";
                }
            } else if (error_out) {
                *error_out = "CreateRemoteThread failed";
            }
        }
    } else if (error_out) {
        *error_out = "WriteProcessMemory failed";
    }

    VirtualFreeEx(proc.h, remote_mem, 0, MEM_RELEASE);
    return ok;
}

bool resume_thread_by_id(std::uint32_t tid, std::string* error_out) {
    if (tid == 0) return true;
    HandleGuard th{OpenThread(THREAD_SUSPEND_RESUME, FALSE, tid)};
    if (!th.h) {
        if (error_out) *error_out = "OpenThread failed for TID " + std::to_string(tid);
        return false;
    }
    const DWORD prev = ResumeThread(th.h);
    if (prev == static_cast<DWORD>(-1)) {
        if (error_out) *error_out = "ResumeThread failed";
        return false;
    }
    return true;
}

} // namespace betteram::win
