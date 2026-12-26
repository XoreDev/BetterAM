#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace betteram::win {

// Mirrors Win32 RegisterHotKey modifier bitflags without pulling <Windows.h> into public headers.
inline constexpr std::uint32_t kHotkeyModAlt = 0x0001U;
inline constexpr std::uint32_t kHotkeyModControl = 0x0002U;
inline constexpr std::uint32_t kHotkeyModShift = 0x0004U;
inline constexpr std::uint32_t kHotkeyModWin = 0x0008U;
inline constexpr std::uint32_t kHotkeyModNoRepeat = 0x4000U;

enum class StudioAction : std::uint32_t {
    PlayPause = 0,
    NextTrack,
    PrevTrack,
    MixNow,
    ToggleAutoMix,
    ToggleSing,
    ToggleDesktopLyrics,
    ToggleVisualizer,
    CyclePlaybar,
    VolumeUp,
    VolumeDown,
    OpenExchange,
};

struct HotkeyBinding {
    StudioAction action{StudioAction::PlayPause};
    std::uint32_t modifiers{0};
    std::uint32_t vk{0};
    std::string label;
};

struct HotkeyTrayStatus {
    bool running{false};
    bool hotkeys_enabled{false};
    bool tray_enabled{false};
    bool tray_active{false};
    std::uint32_t registered_hotkey_count{0};
    std::uint32_t conflict_count{0};
};

// Default non-conflicting Ctrl+Alt (+ MOD_NOREPEAT) studio hotkey table.
[[nodiscard]] std::vector<HotkeyBinding> default_studio_hotkey_bindings();

// Formats a Win32 modifier bitmask and virtual-key code into a human-readable shortcut label (e.g. "Ctrl+Alt+Up").
[[nodiscard]] std::string format_hotkey_label(std::uint32_t modifiers, std::uint32_t vk);

// Human-readable name for a StudioAction.
[[nodiscard]] std::string_view studio_action_name(StudioAction action) noexcept;

// Formats the tray icon hover tooltip ("BetterAM • Title — Artist").
[[nodiscard]] std::string format_tray_tooltip(
    std::string_view title,
    std::string_view artist,
    bool is_playing);

// Native Win32 global hotkey + system tray controller with dedicated message-loop thread
// and programmatic 32x32 crimson/obsidian BetterAM tray icon.
class GlobalHotkeysAndTray {
public:
    using ActionCallback = std::function<void(StudioAction)>;
    using Status = HotkeyTrayStatus;

    GlobalHotkeysAndTray();
    ~GlobalHotkeysAndTray();

    GlobalHotkeysAndTray(const GlobalHotkeysAndTray&) = delete;
    GlobalHotkeysAndTray& operator=(const GlobalHotkeysAndTray&) = delete;
    GlobalHotkeysAndTray(GlobalHotkeysAndTray&&) = delete;
    GlobalHotkeysAndTray& operator=(GlobalHotkeysAndTray&&) = delete;

    [[nodiscard]] static std::vector<HotkeyBinding> default_bindings();

    void set_on_action(ActionCallback callback);
    void set_bindings(std::vector<HotkeyBinding> bindings);
    [[nodiscard]] std::vector<HotkeyBinding> get_bindings() const;

    // Starts the dedicated Win32 message-loop thread with hidden BetterAMTrayMessageWindow.
    bool start(ActionCallback on_action = {}, bool hotkeys_enabled = true, bool tray_enabled = true);

    // Posts shutdown/WM_QUIT, unregisters all hotkeys, removes tray icon, destroys icon & window, and joins cleanly.
    void stop();

    [[nodiscard]] bool is_running() const noexcept;

    // Dynamically enables or disables global hotkey registration and system tray icon at runtime.
    void set_hotkeys_enabled(bool enabled);
    void set_tray_enabled(bool enabled);

    // Updates the live tray tooltip ("BetterAM • Title — Artist") and Play/Pause menu state.
    void update_now_playing(std::string_view title, std::string_view artist, bool is_playing);

    [[nodiscard]] HotkeyTrayStatus get_status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace betteram::win
