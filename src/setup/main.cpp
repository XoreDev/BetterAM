#include "betteram/core/state_store.hpp"
#include "win/package_attach.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <CommCtrl.h>
#include <TlHelp32.h>
#include <shellapi.h>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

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

constexpr const char* kAppVersion = "1.0.0";
constexpr const wchar_t* kDialogTitle = L"Better Apple Music (BetterAM) Setup";

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool is_process_running(const wchar_t* exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool run_child_hidden(const std::filesystem::path& exe, const std::wstring& args, DWORD* code_out = nullptr) {
    std::wstring cmd = L"\"" + std::filesystem::absolute(exe).wstring() + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(
            nullptr,
            cmd.data(),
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
    const DWORD wait = WaitForSingleObject(pi.hProcess, 15000);
    DWORD exit_code = 1;
    if (wait == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (code_out) *code_out = exit_code;
    return (wait == WAIT_OBJECT_0 && exit_code == 0);
}

void print_usage() {
    std::cout
        << "Better Apple Music Setup (betteram-setup v" << kAppVersion << ")\n"
        << "Standard-user installer & uninstaller (never modifies Apple Music MSIX files).\n"
        << "Run with no arguments to open the 1-click GUI installer.\n\n"
        << "Usage:\n"
        << "  betteram-setup --check                     Verify prerequisites (read-only)\n"
        << "  betteram-setup --install [--dry-run] [--no-attach]\n"
        << "                                             Install to %USERPROFILE%\\.betteram\\bin,\n"
        << "                                             configure reboot persistence, and register attach\n"
        << "  betteram-setup --uninstall [--keep-data]   Unregister attach, remove logon task & binaries\n"
        << "  betteram-setup --uninstall-gui             Interactive Windows uninstall prompt\n";
}

struct InstallOutcome {
    bool ok{false};
    bool apple_music_found{false};
    bool registered{false};
    bool logon_persisted{false};
    bool attached_live{false};
    bool apple_music_running{false};
    std::string migrated_note;
    std::string summary;
    std::string error;
};

InstallOutcome perform_install(
    const std::filesystem::path& self_exe,
    bool dry_run,
    bool allow_live_attach,
    bool verbose_console) {
    InstallOutcome out{};
    const std::filesystem::path root = betteram::win::betteram_data_root();
    const std::filesystem::path bin_dir = root / "bin";
    const std::filesystem::path src_dir = std::filesystem::absolute(self_exe).parent_path();

    if (!dry_run) {
        std::string mig_note;
        if (betteram::win::migrate_legacy_betteram_data_root(&mig_note)) {
            out.migrated_note = mig_note;
            if (verbose_console) std::cout << "[betteram-setup] " << mig_note << "\n";
        }
    }

    // Core required files + optional GPU neural runtime DLLs if present alongside the setup binary.
    const std::vector<std::string> required_files = {
        "betteram-host.exe",
        "betteram-runtime.dll",
        "betteram.exe",
        "betteram-setup.exe",
        "sqlite3.dll",
    };
    const std::vector<std::string> optional_files = {
        "onnxruntime.dll",
        "DirectML.dll",
    };

    auto stage_file = [&](const std::string& fname, bool required) -> bool {
        const auto from = src_dir / fname;
        const auto to = bin_dir / fname;
        std::error_code ec;
        if (!std::filesystem::exists(from, ec)) {
            if (!required) return true;
            // Allow self-reinstall from bin_dir where file is already in place.
            if (std::filesystem::exists(to, ec)) return true;
            out.error = "Missing required file next to installer: " + fname;
            return false;
        }
        if (verbose_console) {
            std::cout << (dry_run ? "[dry-run] " : "") << "Stage " << from.string() << " -> " << to.string() << "\n";
        }
        if (dry_run) return true;

        std::filesystem::create_directories(bin_dir, ec);
        // Skip copying a file onto itself (e.g., running Repair directly from .betteram\bin).
        if (std::filesystem::exists(to, ec) && std::filesystem::equivalent(from, to, ec)) {
            return true;
        }
        std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            // If betteram-runtime.dll or betteram-setup.exe is currently loaded, rename old to .old first.
            std::error_code ren_ec;
            const auto old_path = bin_dir / (fname + ".old");
            std::filesystem::remove(old_path, ren_ec);
            std::filesystem::rename(to, old_path, ren_ec);
            ec.clear();
            std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                out.error = "Could not copy " + fname + " (close Apple Music and try again): " + ec.message();
                return false;
            }
        }
        return true;
    };

    for (const auto& f : required_files) {
        if (!stage_file(f, true)) return out;
    }
    for (const auto& f : optional_files) {
        static_cast<void>(stage_file(f, false));
    }

    if (dry_run) {
        out.ok = true;
        out.summary = "Dry-run install verified cleanly.";
        return out;
    }

    const auto installed_host = bin_dir / "betteram-host.exe";
    const auto installed_setup = bin_dir / "betteram-setup.exe";

    // Reset any stale Safe Mode strikes so a fresh install or update attaches cleanly.
    {
        betteram::core::StateStore store;
        if (store.open((root / "betteram.db").string())) {
            static_cast<void>(store.reset_safe_mode());
        }
    }

    // Install logon reboot persistence so Windows re-registers MSIX attach after every restart.
    std::string logon_err;
    out.logon_persisted = betteram::win::install_logon_autoregister(installed_host, &logon_err);
    if (verbose_console) {
        std::cout << "[betteram-setup] Reboot persistence: "
                  << (out.logon_persisted ? "installed (BetterAM\\AutoRegister)" : ("warning: " + logon_err))
                  << "\n";
    }

    // Register in Windows Settings -> Installed Apps (per-user HKCU).
    std::string arp_err;
    static_cast<void>(betteram::win::register_add_remove_programs(root, installed_setup, kAppVersion, &arp_err));

    // Register MSIX per-user package attach for Apple Music.
    std::string pkg_err;
    const auto pkg = betteram::win::find_apple_music_package(&pkg_err);
    out.apple_music_found = pkg.has_value();
    if (pkg) {
        std::string reg_err;
        out.registered = betteram::win::register_package_debugger(pkg->package_full_name, installed_host, &reg_err);
        if (!out.registered && verbose_console) {
            std::cerr << "[betteram-setup] Register warning: " << reg_err << "\n";
        }
    }

    out.apple_music_running = is_process_running(L"AppleMusic.exe");
    if (allow_live_attach && out.apple_music_running && std::filesystem::exists(installed_host)) {
        DWORD code = 1;
        out.attached_live = run_child_hidden(installed_host, L"--attach-running", &code);
    }

    std::ostringstream sum;
    sum << "Better Apple Music v" << kAppVersion << " installed to " << bin_dir.string() << ".";
    if (!out.migrated_note.empty()) sum << "\n" << out.migrated_note << ".";
    if (out.registered) sum << "\nApple Music auto-attach registered.";
    else if (!out.apple_music_found) sum << "\nApple Music for Windows was not detected yet — install it from Microsoft Store, then re-run Setup.";
    if (out.logon_persisted) sum << "\nSign-in persistence enabled (survives Windows restarts).";
    if (out.attached_live) sum << "\nAttached live to your running Apple Music window!";
    out.summary = sum.str();
    out.ok = true;
    return out;
}

bool perform_uninstall(bool keep_data, bool verbose_console) {
    const std::filesystem::path root = betteram::win::betteram_data_root();
    const std::filesystem::path bin_dir = root / "bin";

    std::string err;
    if (const auto pkg = betteram::win::find_apple_music_package(&err)) {
        static_cast<void>(betteram::win::unregister_package_debugger(pkg->package_full_name, &err));
    }
    static_cast<void>(betteram::win::remove_logon_autoregister(&err));
    static_cast<void>(betteram::win::unregister_add_remove_programs());

    std::error_code ec;
    std::filesystem::remove_all(bin_dir, ec);
    if (!keep_data) {
        std::filesystem::remove_all(root, ec);
    }
    if (verbose_console) {
        std::cout << "Better Apple Music uninstalled cleanly; stock Apple Music untouched.\n";
    }
    return true;
}

void launch_apple_music_app() {
    ShellExecuteW(
        nullptr,
        L"open",
        L"shell:AppsFolder\\AppleInc.AppleMusicWin_nzyj5cx40ttqa!App",
        nullptr,
        nullptr,
        SW_SHOWNORMAL);
}

int run_gui_installer(const std::filesystem::path& self_exe, bool uninstall_only_mode) {
    if (HWND con = GetConsoleWindow()) {
        ShowWindow(con, SW_HIDE);
    }
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    const auto root = betteram::win::betteram_data_root();
    const bool already_installed = std::filesystem::exists(root / "bin" / "betteram-runtime.dll");
    std::string pkg_err;
    const auto pkg = betteram::win::find_apple_music_package(&pkg_err);
    const bool vcredist_ok = betteram::win::is_vcredist_available();

    constexpr int kBtnInstall = 1001;
    constexpr int kBtnUninstallKeep = 1002;
    constexpr int kBtnUninstallAll = 1003;

    if (uninstall_only_mode) {
        TASKDIALOG_BUTTON buttons[] = {
            {kBtnUninstallKeep, L"Uninstall Better Apple Music (Keep My Settings)\nRemoves the runtime, reboot task, and auto-attach while preserving themes and EQ presets."},
            {kBtnUninstallAll, L"Uninstall Everything\nRemoves Better Apple Music and deletes %USERPROFILE%\\.betteram."},
        };
        TASKDIALOGCONFIG cfg{};
        cfg.cbSize = sizeof(cfg);
        cfg.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
        cfg.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        cfg.pszWindowTitle = kDialogTitle;
        cfg.pszMainIcon = TD_SHIELD_ICON;
        cfg.pszMainInstruction = L"Uninstall Better Apple Music (BetterAM)";
        cfg.pszContent = L"Apple Music itself is never modified and will immediately return to its stock appearance.";
        cfg.cButtons = static_cast<UINT>(std::size(buttons));
        cfg.pButtons = buttons;

        int clicked = 0;
        if (SUCCEEDED(TaskDialogIndirect(&cfg, &clicked, nullptr, nullptr))) {
            if (clicked == kBtnUninstallKeep || clicked == kBtnUninstallAll) {
                perform_uninstall(clicked == kBtnUninstallKeep, false);
                TaskDialog(
                    nullptr,
                    nullptr,
                    kDialogTitle,
                    L"Better Apple Music Uninstalled",
                    L"Auto-attach and sign-in persistence have been removed. Stock Apple Music is completely untouched.",
                    TDCBF_OK_BUTTON,
                    TD_INFORMATION_ICON,
                    nullptr);
            }
        }
        return 0;
    }

    std::wstring content;
    if (pkg) {
        content = L"Detected Apple Music for Windows v" + utf8_to_wide(pkg->version_string) + L".\n";
    } else {
        content = L"Apple Music for Windows (Microsoft Store) was not detected yet.\n";
    }
    content += L"Install folder: " + (root / "bin").wstring() + L"\n";
    content += L"Standard-user install (no admin required, never modifies Apple Music MSIX files).";
    if (!vcredist_ok) {
        content += L"\n\nNote: Visual C++ 2015-2022 x64 Redistributable was not detected. If Apple Music does not load BetterAM, install VC++ Redistributable x64 from Microsoft.";
    }

    std::vector<TASKDIALOG_BUTTON> buttons;
    buttons.push_back({
        kBtnInstall,
        already_installed
            ? L"Update / Repair Better Apple Music\nStages the latest binaries, keeps all themes & settings, and refreshes auto-attach."
            : L"Install Better Apple Music (Recommended)\nInstalls BetterAM, enables automatic sign-in persistence, and attaches to Apple Music."});
    if (already_installed) {
        buttons.push_back({
            kBtnUninstallKeep,
            L"Uninstall (Keep Settings)\nRemoves BetterAM cleanly while keeping your themes, bookmarks, and listening history."});
        buttons.push_back({
            kBtnUninstallAll,
            L"Uninstall Everything\nRemoves BetterAM and deletes %USERPROFILE%\\.betteram."});
    }

    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
    cfg.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    cfg.pszWindowTitle = kDialogTitle;
    cfg.pszMainIcon = TD_INFORMATION_ICON;
    cfg.pszMainInstruction = already_installed
        ? L"Better Apple Music v1.0.0"
        : L"Install Better Apple Music v1.0.0";
    cfg.pszContent = content.c_str();
    cfg.cButtons = static_cast<UINT>(buttons.size());
    cfg.pButtons = buttons.data();
    cfg.nDefaultButton = kBtnInstall;

    int clicked = 0;
    if (FAILED(TaskDialogIndirect(&cfg, &clicked, nullptr, nullptr))) {
        return 1;
    }

    if (clicked == kBtnInstall) {
        const InstallOutcome res = perform_install(self_exe, false, true, false);
        if (!res.ok) {
            const std::wstring err_w = utf8_to_wide(res.error);
            TaskDialog(
                nullptr,
                nullptr,
                kDialogTitle,
                L"Installation Could Not Complete",
                err_w.c_str(),
                TDCBF_OK_BUTTON,
                TD_ERROR_ICON,
                nullptr);
            return 1;
        }

        const std::wstring sum_w = utf8_to_wide(res.summary);
        if (res.apple_music_found && !res.apple_music_running) {
            constexpr int kBtnLaunch = 2001;
            TASKDIALOG_BUTTON done_btns[] = {
                {kBtnLaunch, L"Launch Apple Music Now\nOpens Apple Music with BetterAM ready in the sidebar."},
            };
            TASKDIALOGCONFIG done_cfg{};
            done_cfg.cbSize = sizeof(done_cfg);
            done_cfg.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
            done_cfg.dwCommonButtons = TDCBF_CLOSE_BUTTON;
            done_cfg.pszWindowTitle = kDialogTitle;
            done_cfg.pszMainIcon = TD_INFORMATION_ICON;
            done_cfg.pszMainInstruction = L"Better Apple Music Is Ready";
            done_cfg.pszContent = sum_w.c_str();
            done_cfg.cButtons = 1;
            done_cfg.pButtons = done_btns;
            int done_click = 0;
            if (SUCCEEDED(TaskDialogIndirect(&done_cfg, &done_click, nullptr, nullptr)) && done_click == kBtnLaunch) {
                launch_apple_music_app();
            }
        } else {
            TaskDialog(
                nullptr,
                nullptr,
                kDialogTitle,
                L"Better Apple Music Is Ready",
                sum_w.c_str(),
                TDCBF_OK_BUTTON,
                TD_INFORMATION_ICON,
                nullptr);
        }
        return 0;
    }

    if (clicked == kBtnUninstallKeep || clicked == kBtnUninstallAll) {
        perform_uninstall(clicked == kBtnUninstallKeep, false);
        TaskDialog(
            nullptr,
            nullptr,
            kDialogTitle,
            L"Better Apple Music Uninstalled",
            L"Auto-attach and sign-in persistence have been removed. Stock Apple Music is untouched.",
            TDCBF_OK_BUTTON,
            TD_INFORMATION_ICON,
            nullptr);
        return 0;
    }

    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

    const std::filesystem::path self_exe = std::filesystem::absolute(argv[0]);

    // Double-clicking betteram-setup.exe with no CLI flags launches the 1-click GUI wizard.
    if (args.empty()) {
        return run_gui_installer(self_exe, false);
    }

    const std::string& cmd = args[0];
    if (cmd == "--uninstall-gui") {
        return run_gui_installer(self_exe, true);
    }

    attach_parent_console_if_needed();

    if (cmd == "--help" || cmd == "-h") {
        print_usage();
        return 0;
    }

    const std::filesystem::path root = betteram::win::betteram_data_root();
    const std::filesystem::path bin_dir = root / "bin";

    if (cmd == "--check") {
        std::string err;
        const auto pkg = betteram::win::find_apple_music_package(&err);
        std::cout << "Install Target     : " << bin_dir.string() << "\n";
        std::cout << "VC++ Runtime x64   : " << (betteram::win::is_vcredist_available() ? "OK" : "MISSING") << "\n";
        std::cout << "Reboot Persistence : " << (betteram::win::is_logon_autoregister_installed() ? "ON" : "off") << "\n";
        if (pkg) {
            std::cout << "Apple Music        : READY (" << pkg->package_full_name << ")\n";
        } else {
            std::cout << "Apple Music        : NOT FOUND (" << err << ")\n";
        }
        return 0;
    }

    if (cmd == "--install") {
        bool dry_run = false;
        bool allow_attach = true;
        for (const auto& a : args) {
            if (a == "--dry-run") dry_run = true;
            else if (a == "--no-attach") allow_attach = false;
        }
        const InstallOutcome res = perform_install(self_exe, dry_run, allow_attach, true);
        if (!res.ok) {
            std::cerr << "[betteram-setup] Error: " << res.error << "\n";
            return 1;
        }
        std::cout << res.summary << "\n";
        return 0;
    }

    if (cmd == "--uninstall") {
        bool keep_data = false;
        for (const auto& a : args) {
            if (a == "--keep-data") keep_data = true;
        }
        perform_uninstall(keep_data, true);
        return 0;
    }

    print_usage();
    return 1;
}
