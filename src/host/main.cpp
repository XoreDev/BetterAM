#include "betteram/core/compat.hpp"
#include "betteram/core/state_store.hpp"
#include "win/package_attach.hpp"
#include "win/pe_exports.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <TlHelp32.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

// betteram-host is a WIN32 (SUBSYSTEM:WINDOWS) executable so Windows NEVER flashes a
// console window during MSIX --attach or sign-in --register-quiet. For interactive CLI
// invocations (--doctor, --register, etc.), attach to the caller's existing console if needed.
void attach_parent_console_if_needed() {
    const HANDLE out_h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out_h && out_h != INVALID_HANDLE_VALUE && GetFileType(out_h) != FILE_TYPE_UNKNOWN) {
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f_out = nullptr;
        FILE* f_err = nullptr;
        freopen_s(&f_out, "CONOUT$", "w", stdout);
        freopen_s(&f_err, "CONOUT$", "w", stderr);
        std::ios::sync_with_stdio();
    }
}

bool is_process_named(std::uint32_t pid, const wchar_t* target_exe) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(path));
    bool match = false;
    if (QueryFullProcessImageNameW(h, 0, path, &len)) {
        const std::filesystem::path p(path);
        match = (_wcsicmp(p.filename().c_str(), target_exe) == 0);
    }
    CloseHandle(h);
    return match;
}

std::string make_launch_id() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    return "launch-" + std::to_string(ms);
}

std::uint32_t find_running_process_pid(const wchar_t* exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    std::uint32_t found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) == 0) {
                found = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool has_other_process_named(const wchar_t* exe_name, std::uint32_t exclude_pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID != exclude_pid && _wcsicmp(pe.szExeFile, exe_name) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool is_process_alive(std::uint32_t pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    const bool alive = (WaitForSingleObject(h, 0) == WAIT_TIMEOUT);
    CloseHandle(h);
    return alive;
}

bool is_module_loaded_in_pid(std::uint32_t pid, const wchar_t* dll_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool loaded = false;
    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsicmp(me.szModule, dll_name) == 0) {
                loaded = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return loaded;
}

void print_usage() {
    std::cout
        << "BetterAM Host Supervisor (betteram-host)\n"
        << "Usage:\n"
        << "  betteram-host --doctor                Read-only host & Apple Music diagnostics\n"
        << "  betteram-host --register              Register per-user MSIX package attach\n"
        << "  betteram-host --register-quiet        Silently register MSIX attach (used at Windows sign-in)\n"
        << "  betteram-host --unregister            Remove per-user MSIX package attach\n"
        << "  betteram-host --attach-running        Attach runtime DLL to currently running AppleMusic.exe\n"
        << "  betteram-host --attach -p PID [-tid TID]  Attach runtime DLL with Safe Mode gate\n"
        << "  betteram-host --reset-safe-mode       Clear 2-strike Safe Mode tripwire\n";
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        attach_parent_console_if_needed();
        print_usage();
        return 0;
    }

    const std::string& cmd = args[0];

    if (cmd == "--register-quiet") {
        betteram::win::migrate_legacy_betteram_data_root();
        std::string err;
        const auto pkg = betteram::win::find_apple_music_package(&err);
        if (pkg) {
            const auto self_exe = std::filesystem::absolute(argv[0]);
            static_cast<void>(betteram::win::register_package_debugger(pkg->package_full_name, self_exe, &err));
        }
        return 0;
    }

    if (cmd != "--attach") {
        attach_parent_console_if_needed();
    }

    const std::filesystem::path data_root = betteram::win::betteram_data_root();
    betteram::win::migrate_legacy_betteram_data_root();
    std::error_code ec;
    std::filesystem::create_directories(data_root, ec);
    const std::filesystem::path db_path = data_root / "betteram.db";

    betteram::core::StateStore store;
    std::string db_err;
    if (!store.open(db_path.string(), &db_err)) {
        // CRITICAL: If Windows invoked --attach on a suspended MSIX process, NEVER exit without resuming tid!
        if (cmd == "--attach") {
            std::uint32_t tid = 0;
            for (std::size_t i = 1; i + 1 < args.size(); ++i) {
                if (args[i] == "-tid" || args[i] == "--tid") {
                    tid = static_cast<std::uint32_t>(std::strtoul(args[++i].c_str(), nullptr, 10));
                }
            }
            std::string rerr;
            static_cast<void>(betteram::win::resume_thread_by_id(tid, &rerr));
            return 0;
        }
        std::cerr << "[betteram-host] StateStore open failed: " << db_err << "\n";
        return 1;
    }

    if (cmd == "--doctor") {
        std::cout << "BetterAM Data Root : " << data_root.string() << "\n";
        std::cout << "SQLite Schema      : v" << store.schema_version() << "\n";
        std::cout << "Reboot Persistence : " << (betteram::win::is_logon_autoregister_installed() ? "ON" : "off") << "\n";
        std::cout << "VC++ Runtime       : " << (betteram::win::is_vcredist_available() ? "OK" : "MISSING") << "\n";
        const auto health = store.launch_health();
        std::cout << "Safe Mode Active   : " << (health.safe_mode_active ? "YES" : "no")
                  << " (strikes=" << health.consecutive_unhealthy << ", last=" << health.last_status << ")\n";

        std::string pkg_err;
        const auto pkg = betteram::win::find_apple_music_package(&pkg_err);
        if (!pkg) {
            std::cout << "Apple Music MSIX  : NOT FOUND (" << pkg_err << ")\n";
            return 0;
        }

        std::cout << "Apple Music MSIX  : " << pkg->package_full_name << "\n";
        std::cout << "Install Location  : " << pkg->install_dir.string() << "\n";

        for (const char* dll : {"AMP.Utils.dll", "AVFoundationCF.dll"}) {
            const auto p = pkg->install_dir / dll;
            std::unordered_set<std::string> exps;
            std::string perr;
            if (betteram::win::read_pe_exports(p, exps, &perr)) {
                std::cout << "PE Exports (" << dll << "): " << exps.size() << " symbols\n";
            } else {
                std::cout << "PE Exports (" << dll << "): unavailable (" << perr << ")\n";
            }
        }
        return 0;
    }

    if (cmd == "--reset-safe-mode") {
        if (!store.reset_safe_mode()) {
            std::cerr << "[betteram-host] Failed to reset Safe Mode.\n";
            return 1;
        }
        std::cout << "[betteram-host] Safe Mode cleared.\n";
        return 0;
    }

    if (cmd == "--register" || cmd == "--unregister") {
        std::string err;
        const auto pkg = betteram::win::find_apple_music_package(&err);
        if (!pkg) {
            std::cerr << "[betteram-host] " << err << "\n";
            return 1;
        }
        if (cmd == "--register") {
            const auto self_exe = std::filesystem::absolute(argv[0]);
            if (!betteram::win::register_package_debugger(pkg->package_full_name, self_exe, &err)) {
                std::cerr << "[betteram-host] " << err << "\n";
                return 1;
            }
            std::cout << "[betteram-host] Registered attach for " << pkg->package_full_name << "\n";
            return 0;
        }
        if (!betteram::win::unregister_package_debugger(pkg->package_full_name, &err)) {
            std::cerr << "[betteram-host] " << err << "\n";
            return 1;
        }
        std::cout << "[betteram-host] Unregistered attach for " << pkg->package_full_name << "\n";
        return 0;
    }

    if (cmd == "--attach-running") {
        const std::uint32_t pid = find_running_process_pid(L"AppleMusic.exe");
        const std::uint32_t agent_pid = find_running_process_pid(L"AMPLibraryAgent.exe");
        if (pid == 0 && agent_pid == 0) {
            std::cerr << "[betteram-host] Neither AppleMusic.exe nor AMPLibraryAgent.exe is currently running.\n";
            return 1;
        }
        const auto health = store.launch_health();
        if (health.safe_mode_active) {
            std::cerr << "[betteram-host] Safe Mode active; run --reset-safe-mode first.\n";
            return 1;
        }
        const auto runtime_dll = std::filesystem::absolute(argv[0]).parent_path() / "betteram-runtime.dll";
        if (pid != 0) {
            if (is_module_loaded_in_pid(pid, L"betteram-runtime.dll")) {
                std::cout << "[betteram-host] betteram-runtime.dll already loaded in AppleMusic.exe (PID " << pid << ").\n";
            } else {
                std::string inj_err;
                if (!betteram::win::inject_runtime_dll(pid, runtime_dll, &inj_err)) {
                    std::cerr << "[betteram-host] AppleMusic attach failed: " << inj_err << "\n";
                    return 1;
                }
                std::cout << "[betteram-host] Attached betteram-runtime.dll to AppleMusic.exe (PID " << pid << ").\n";
            }
        }
        if (agent_pid != 0) {
            if (is_module_loaded_in_pid(agent_pid, L"betteram-runtime.dll")) {
                std::cout << "[betteram-host] betteram-runtime.dll already loaded in AMPLibraryAgent.exe (PID " << agent_pid << ").\n";
            } else {
                std::string inj_err;
                if (betteram::win::inject_runtime_dll(agent_pid, runtime_dll, &inj_err)) {
                    std::cout << "[betteram-host] Attached live AudioEngine to AMPLibraryAgent.exe (PID " << agent_pid << ").\n";
                } else {
                    std::cerr << "[betteram-host] AMPLibraryAgent attach warning: " << inj_err << "\n";
                }
            }
        }
        return 0;
    }

    if (cmd == "--attach") {
        // Subsystem is WIN32: zero console window is ever created or flashed.

        std::uint32_t pid = 0;
        std::uint32_t tid = 0;
        for (std::size_t i = 1; i + 1 < args.size(); ++i) {
            if (args[i] == "-p" || args[i] == "--pid") {
                pid = static_cast<std::uint32_t>(std::strtoul(args[++i].c_str(), nullptr, 10));
            } else if (args[i] == "-tid" || args[i] == "--tid") {
                tid = static_cast<std::uint32_t>(std::strtoul(args[++i].c_str(), nullptr, 10));
            }
        }
        if (pid == 0) {
            return 1;
        }

        const bool is_ui = is_process_named(pid, L"AppleMusic.exe");
        const bool is_agent = is_process_named(pid, L"AMPLibraryAgent.exe");

        // Immediately resume unrelated helper EXEs (RestartAgent, SharedHelper, etc.) without touching them.
        if (!is_ui && !is_agent) {
            std::string rerr;
            static_cast<void>(betteram::win::resume_thread_by_id(tid, &rerr));
            return 0;
        }

        const auto runtime_dll = std::filesystem::absolute(argv[0]).parent_path() / "betteram-runtime.dll";

        if (is_agent) {
            // Resume AMPLibraryAgent.exe first so COM / WASAPI initialize cleanly, then load AudioEngine!
            std::string rerr;
            static_cast<void>(betteram::win::resume_thread_by_id(tid, &rerr));
            if (store.launch_health().safe_mode_active) return 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            if (!is_module_loaded_in_pid(pid, L"betteram-runtime.dll")) {
                std::string inj_err;
                static_cast<void>(betteram::win::inject_runtime_dll(pid, runtime_dll, &inj_err));
            }
            return 0;
        }

        // CRITICAL: Always resume the suspended MSIX main thread FIRST so Windows completes NT loader
        // initialization before we inspect modules or call CreateRemoteThread(LoadLibraryW)!
        std::string rerr;
        static_cast<void>(betteram::win::resume_thread_by_id(tid, &rerr));

        // If another AppleMusic.exe instance is already running, this process is a transient MSIX
        // single-instance activation redirect that exits in ~50 ms. Never count it as a crash strike
        // or overwrite last_launch_id for the real running UI instance!
        if (has_other_process_named(L"AppleMusic.exe", pid)) {
            return 0;
        }

        if (store.launch_health().safe_mode_active) {
            return 0;
        }

        // Wait cleanly until AppleMusic.exe finishes loading AMP.Utils.dll (up to 10 seconds).
        // If a transient background activation exits before AMP.Utils.dll loads, do not burn a strike.
        bool amp_utils_loaded = false;
        for (int wait_step = 0; wait_step < 40; ++wait_step) {
            if (!is_process_alive(pid)) return 0;
            if (is_module_loaded_in_pid(pid, L"AMP.Utils.dll")) {
                amp_utils_loaded = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        if (!amp_utils_loaded || !is_process_alive(pid)) {
            return 0;
        }

        const std::string launch_id = make_launch_id();
        const auto health = store.begin_launch(launch_id);
        if (health.safe_mode_active) {
            return 0;
        }

        if (!is_module_loaded_in_pid(pid, L"betteram-runtime.dll")) {
            std::string inj_err;
            static_cast<void>(betteram::win::inject_runtime_dll(pid, runtime_dll, &inj_err));
        }

        // Also ensure AMPLibraryAgent.exe (which Windows often keeps alive across launches) gets the live AudioEngine!
        if (const std::uint32_t agent_pid = find_running_process_pid(L"AMPLibraryAgent.exe"); agent_pid != 0) {
            if (!is_module_loaded_in_pid(agent_pid, L"betteram-runtime.dll")) {
                std::string inj_err;
                static_cast<void>(betteram::win::inject_runtime_dll(agent_pid, runtime_dll, &inj_err));
            }
        }
        return 0;
    }

    print_usage();
    return 1;
}
