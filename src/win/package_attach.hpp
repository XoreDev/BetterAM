#pragma once

#include "betteram/core/compat.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace betteram::win {

struct InstalledAppleMusic {
    std::string package_full_name;
    std::string version_string;
    betteram::core::PackageVersion version{};
    std::filesystem::path install_dir;
};

// Discover AppleInc.AppleMusicWin via Win32 AppModel APIs (read-only, no admin required).
[[nodiscard]] std::optional<InstalledAppleMusic> find_apple_music_package(std::string* error_out = nullptr);

// Resolve %USERPROFILE%\.betteram (outside MSIX-virtualized AppData).
[[nodiscard]] std::filesystem::path betteram_data_root();

// One-time safe migration from legacy %USERPROFILE%\.betteram -> %USERPROFILE%\.betteram
// (preserves settings, themes, EQ presets, bookmarks, listening stats, and downloaded Sing AI models).
bool migrate_legacy_betteram_data_root(std::string* note_out = nullptr);

// Per-user logon reboot persistence (re-runs `betteram-host.exe --register-quiet` on sign-in
// because Windows clears MSIX IPackageDebugSettings::EnableDebugging across reboots).
[[nodiscard]] bool install_logon_autoregister(
    const std::filesystem::path& host_exe_path,
    std::string* error_out = nullptr);

[[nodiscard]] bool remove_logon_autoregister(std::string* error_out = nullptr);

[[nodiscard]] bool is_logon_autoregister_installed();

// Per-user Add/Remove Programs (Settings -> Installed Apps) registration under HKCU.
[[nodiscard]] bool register_add_remove_programs(
    const std::filesystem::path& install_dir,
    const std::filesystem::path& setup_exe_path,
    std::string_view version_str,
    std::string* error_out = nullptr);

[[nodiscard]] bool unregister_add_remove_programs();

// Check whether the Microsoft Visual C++ 2015-2022 x64 Redistributable DLLs are present.
[[nodiscard]] bool is_vcredist_available();

// Per-user IPackageDebugSettings::EnableDebugging / DisableDebugging registration.
[[nodiscard]] bool register_package_debugger(
    const std::string& package_full_name,
    const std::filesystem::path& host_exe_path,
    std::string* error_out = nullptr);

[[nodiscard]] bool unregister_package_debugger(
    const std::string& package_full_name,
    std::string* error_out = nullptr);

// Load betteram-runtime.dll into target process via LoadLibraryW remote thread (with RAII + timeout).
[[nodiscard]] bool inject_runtime_dll(
    std::uint32_t pid,
    const std::filesystem::path& runtime_dll_path,
    std::string* error_out = nullptr);

// Resume a suspended main thread (called by --attach after injection or safe-mode bypass).
[[nodiscard]] bool resume_thread_by_id(std::uint32_t tid, std::string* error_out = nullptr);

} // namespace betteram::win
