#include "global_hotkeys_tray.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <shellapi.h>

#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace betteram::win {

static_assert(kHotkeyModAlt == MOD_ALT, "kHotkeyModAlt must match Win32 MOD_ALT");
static_assert(kHotkeyModControl == MOD_CONTROL, "kHotkeyModControl must match Win32 MOD_CONTROL");
static_assert(kHotkeyModShift == MOD_SHIFT, "kHotkeyModShift must match Win32 MOD_SHIFT");
static_assert(kHotkeyModWin == MOD_WIN, "kHotkeyModWin must match Win32 MOD_WIN");
static_assert(kHotkeyModNoRepeat == MOD_NOREPEAT, "kHotkeyModNoRepeat must match Win32 MOD_NOREPEAT");

namespace {

constexpr const wchar_t* kWindowClassName = L"BetterAMTrayMessageWindow";
constexpr UINT kTrayIconId = 1U;
constexpr UINT kWmTrayCallback = WM_APP + 1U;
constexpr UINT kWmSyncState = WM_APP + 2U;
constexpr UINT kWmUpdateTray = WM_APP + 3U;
constexpr UINT kWmShutdown = WM_APP + 4U;

constexpr int kHotkeyIdBase = 100;
constexpr UINT kMenuIdBase = 4000U;

struct RegisteredHotkeyEntry {
    int id{0};
    StudioAction action{StudioAction::PlayPause};
};

[[nodiscard]] std::string trim_ascii_ws(std::string_view input) {
    std::size_t begin = 0;
    while (begin < input.size() && static_cast<unsigned char>(input[begin]) <= 0x20U) {
        ++begin;
    }
    std::size_t end = input.size();
    while (end > begin && static_cast<unsigned char>(input[end - 1]) <= 0x20U) {
        --end;
    }
    return std::string(input.substr(begin, end - begin));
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

void copy_tip_to_nid(NOTIFYICONDATAW& nid, std::string_view utf8_tip) {
    std::memset(nid.szTip, 0, sizeof(nid.szTip));
    std::wstring wide = utf8_to_wide(utf8_tip);
    if (wide.empty()) {
        wide = L"BetterAM";
    }
    constexpr std::size_t kMaxChars = (sizeof(nid.szTip) / sizeof(wchar_t)) - 1U;
    if (wide.size() > kMaxChars) {
        wide.resize(kMaxChars - 3U);
        wide.append(L"...");
    }
    std::memcpy(nid.szTip, wide.c_str(), (wide.size() + 1U) * sizeof(wchar_t));
}

[[nodiscard]] std::string format_vk_name(std::uint32_t vk) {
    if (vk == 0U) {
        return {};
    }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::string(1U, static_cast<char>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return "F" + std::to_string((vk - VK_F1) + 1U);
    }

    switch (vk) {
        case VK_UP:
            return "Up";
        case VK_DOWN:
            return "Down";
        case VK_LEFT:
            return "Left";
        case VK_RIGHT:
            return "Right";
        case VK_SPACE:
            return "Space";
        case VK_RETURN:
            return "Enter";
        case VK_ESCAPE:
            return "Esc";
        case VK_TAB:
            return "Tab";
        case VK_BACK:
            return "Backspace";
        case VK_DELETE:
            return "Delete";
        case VK_INSERT:
            return "Insert";
        case VK_HOME:
            return "Home";
        case VK_END:
            return "End";
        case VK_PRIOR:
            return "PageUp";
        case VK_NEXT:
            return "PageDown";
        case VK_MEDIA_PLAY_PAUSE:
            return "MediaPlayPause";
        case VK_MEDIA_NEXT_TRACK:
            return "MediaNext";
        case VK_MEDIA_PREV_TRACK:
            return "MediaPrev";
        case VK_MEDIA_STOP:
            return "MediaStop";
        case VK_VOLUME_UP:
            return "VolumeUp";
        case VK_VOLUME_DOWN:
            return "VolumeDown";
        case VK_VOLUME_MUTE:
            return "VolumeMute";
        case VK_OEM_PLUS:
            return "+";
        case VK_OEM_MINUS:
            return "-";
        case VK_OEM_4:
            return "[";
        case VK_OEM_6:
            return "]";
        default: {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out = "VK_0x";
            out.push_back(kHex[(vk >> 4U) & 0x0FU]);
            out.push_back(kHex[vk & 0x0FU]);
            return out;
        }
    }
}

[[nodiscard]] std::uint32_t pack_argb(float r, float g, float b, float a) noexcept {
    const auto to_u8 = [](float v) noexcept -> std::uint32_t {
        const float clamped = std::clamp(v, 0.0f, 1.0f);
        return static_cast<std::uint32_t>(clamped * 255.0f + 0.5f);
    };
    return (to_u8(a) << 24U) | (to_u8(r) << 16U) | (to_u8(g) << 8U) | to_u8(b);
}

[[nodiscard]] float smoothstep(float edge0, float edge1, float x) noexcept {
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

[[nodiscard]] float rounded_box_sdf(float px, float py, float half_w, float half_h, float radius) noexcept {
    const float qx = std::fabs(px) - half_w + radius;
    const float qy = std::fabs(py) - half_h + radius;
    const float out_x = std::max(qx, 0.0f);
    const float out_y = std::max(qy, 0.0f);
    const float outside = std::sqrt(out_x * out_x + out_y * out_y);
    const float inside = std::min(std::max(qx, qy), 0.0f);
    return outside + inside - radius;
}

// Builds a crisp 32x32 BetterAM Soundwave Note icon via CreateIconIndirect (zero external .ico dependency).
[[nodiscard]] HICON create_betteram_tray_icon() noexcept {
    constexpr int kSize = 32;

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = kSize;
    bi.bV5Height = -kSize; // top-down DIB
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000U;
    bi.bV5GreenMask = 0x0000FF00U;
    bi.bV5BlueMask = 0x000000FFU;
    bi.bV5AlphaMask = 0xFF000000U;

    void* raw_bits = nullptr;
    HBITMAP color_bmp = CreateDIBSection(
        nullptr,
        reinterpret_cast<const BITMAPINFO*>(&bi),
        DIB_RGB_COLORS,
        &raw_bits,
        nullptr,
        0);
    if (!color_bmp || !raw_bits) {
        if (color_bmp) {
            DeleteObject(color_bmp);
        }
        return nullptr;
    }

    auto* pixels = static_cast<std::uint32_t*>(raw_bits);
    constexpr float kCenter = 15.5f;

    auto seg_sdf = [](float px, float py, float ax, float ay, float bx, float by, float rad) noexcept -> float {
        const float pax = px - ax;
        const float pay = py - ay;
        const float bax = bx - ax;
        const float bay = by - ay;
        const float denom = bax * bax + bay * bay;
        const float h = (denom > 1e-6f) ? std::clamp((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
        const float dx = pax - bax * h;
        const float dy = pay - bay * h;
        return std::sqrt(dx * dx + dy * dy) - rad;
    };

    for (int y = 0; y < kSize; ++y) {
        const float fy = static_cast<float>(y) - kCenter;
        const float v_grad = static_cast<float>(y) / static_cast<float>(kSize - 1);
        for (int x = 0; x < kSize; ++x) {
            const float fx = static_cast<float>(x) - kCenter;

            // Apple-style crimson-to-coral squircle badge (#FF566E -> #FA233B -> #D9122F)
            const float box_d = rounded_box_sdf(fx, fy, 14.5f, 14.5f, 6.8f);
            const float badge_alpha = 1.0f - smoothstep(-0.7f, 0.7f, box_d);
            if (badge_alpha <= 0.001f) {
                pixels[static_cast<std::size_t>(y * kSize + x)] = 0U;
                continue;
            }

            float r = 1.000f - 0.145f * v_grad;
            float g = 0.337f - 0.265f * v_grad;
            float b = 0.431f - 0.245f * v_grad;

            // Subtle top glass sheen
            const float sheen = std::max(0.0f, 1.0f - v_grad * 1.9f) * 0.14f;
            r = std::min(1.0f, r + sheen);
            g = std::min(1.0f, g + sheen);
            b = std::min(1.0f, b + sheen);

            // Map pixel coordinates into 512x512 logo space matching assets/betteram-logo.svg
            const float ux = (static_cast<float>(x) + 0.5f) * (512.0f / static_cast<float>(kSize));
            const float uy = (static_cast<float>(y) + 0.5f) * (512.0f / static_cast<float>(kSize));

            // 1. Tilted oval notehead around (144, 348) rotated -18 deg
            const float dxn = ux - 144.0f;
            const float dyn = uy - 348.0f;
            constexpr float kCos = 0.9510565f;
            constexpr float kSin = 0.3090170f;
            const float rx = dxn * kCos - dyn * kSin;
            const float ry = dxn * kSin + dyn * kCos;
            const float ell_len = std::sqrt((rx / 48.0f) * (rx / 48.0f) + (ry / 36.0f) * (ry / 36.0f));
            const float d_head = (ell_len - 1.0f) * 38.0f;

            // 2. Left stem, angled top beam, and short right beam cap
            const float d_stem = seg_sdf(ux, uy, 188.0f, 336.0f, 188.0f, 152.0f, 21.0f);
            const float d_beam = seg_sdf(ux, uy, 188.0f, 150.0f, 320.0f, 124.0f, 23.0f);
            const float d_cap  = seg_sdf(ux, uy, 320.0f, 124.0f, 320.0f, 170.0f, 20.0f);

            // 3. Three rounded vertical EQ / soundwave bars
            const float d_bar1 = seg_sdf(ux, uy, 271.0f, 279.0f, 271.0f, 345.0f, 16.0f);
            const float d_bar2 = seg_sdf(ux, uy, 320.0f, 233.0f, 320.0f, 365.0f, 16.0f);
            const float d_bar3 = seg_sdf(ux, uy, 369.0f, 289.0f, 369.0f, 335.0f, 16.0f);

            const float d_glyph = std::min({d_head, d_stem, d_beam, d_cap, d_bar1, d_bar2, d_bar3});
            const float emblem = 1.0f - smoothstep(-9.0f, 9.0f, d_glyph);

            r = r * (1.0f - emblem) + 1.0f * emblem;
            g = g * (1.0f - emblem) + 1.0f * emblem;
            b = b * (1.0f - emblem) + 1.0f * emblem;

            pixels[static_cast<std::size_t>(y * kSize + x)] = pack_argb(r, g, b, badge_alpha);
        }
    }

    // Zero-initialized 1bpp AND mask so Windows renders using the 32-bit DIB alpha channel cleanly.
    constexpr std::size_t kMaskBytes = static_cast<std::size_t>((kSize / 8) * kSize);
    std::array<std::uint8_t, kMaskBytes> mask_bits{};
    HBITMAP mask_bmp = CreateBitmap(kSize, kSize, 1, 1, mask_bits.data());
    if (!mask_bmp) {
        DeleteObject(color_bmp);
        return nullptr;
    }

    ICONINFO icon_info{};
    icon_info.fIcon = TRUE;
    icon_info.hbmMask = mask_bmp;
    icon_info.hbmColor = color_bmp;

    HICON icon = CreateIconIndirect(&icon_info);
    DeleteObject(color_bmp);
    DeleteObject(mask_bmp);
    return icon;
}

[[nodiscard]] HINSTANCE current_module_instance() noexcept {
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&current_module_instance),
            &mod) &&
        mod) {
        return static_cast<HINSTANCE>(mod);
    }
    return GetModuleHandleW(nullptr);
}

} // namespace

// ============================================================================
// Free Formatting & Default Table Helpers
// ============================================================================

std::vector<HotkeyBinding> default_studio_hotkey_bindings() {
    constexpr std::uint32_t kDefaultMods = kHotkeyModControl | kHotkeyModAlt | kHotkeyModNoRepeat;
    return {
        HotkeyBinding{StudioAction::MixNow, kDefaultMods, static_cast<std::uint32_t>('M'), "Ctrl+Alt+M"},
        HotkeyBinding{StudioAction::ToggleAutoMix, kDefaultMods, static_cast<std::uint32_t>('A'), "Ctrl+Alt+A"},
        HotkeyBinding{StudioAction::ToggleSing, kDefaultMods, static_cast<std::uint32_t>('S'), "Ctrl+Alt+S"},
        HotkeyBinding{StudioAction::ToggleDesktopLyrics, kDefaultMods, static_cast<std::uint32_t>('L'), "Ctrl+Alt+L"},
        HotkeyBinding{StudioAction::ToggleVisualizer, kDefaultMods, static_cast<std::uint32_t>('V'), "Ctrl+Alt+V"},
        HotkeyBinding{StudioAction::CyclePlaybar, kDefaultMods, static_cast<std::uint32_t>('B'), "Ctrl+Alt+B"},
        HotkeyBinding{StudioAction::VolumeUp, kDefaultMods, static_cast<std::uint32_t>(VK_UP), "Ctrl+Alt+Up"},
        HotkeyBinding{StudioAction::VolumeDown, kDefaultMods, static_cast<std::uint32_t>(VK_DOWN), "Ctrl+Alt+Down"},
    };
}

std::string format_hotkey_label(std::uint32_t modifiers, std::uint32_t vk) {
    std::string out;
    if ((modifiers & kHotkeyModControl) != 0U) {
        out += "Ctrl+";
    }
    if ((modifiers & kHotkeyModAlt) != 0U) {
        out += "Alt+";
    }
    if ((modifiers & kHotkeyModShift) != 0U) {
        out += "Shift+";
    }
    if ((modifiers & kHotkeyModWin) != 0U) {
        out += "Win+";
    }

    const std::string key = format_vk_name(vk);
    if (key.empty()) {
        if (!out.empty() && out.back() == '+') {
            out.pop_back();
        }
        return out;
    }
    out += key;
    return out;
}

std::string_view studio_action_name(StudioAction action) noexcept {
    switch (action) {
        case StudioAction::PlayPause:
            return "Play / Pause";
        case StudioAction::NextTrack:
            return "Next Track";
        case StudioAction::PrevTrack:
            return "Previous Track";
        case StudioAction::MixNow:
            return "Mix Now";
        case StudioAction::ToggleAutoMix:
            return "Toggle AutoMix";
        case StudioAction::ToggleSing:
            return "Toggle Sing";
        case StudioAction::ToggleDesktopLyrics:
            return "Toggle Desktop Lyrics";
        case StudioAction::ToggleVisualizer:
            return "Toggle Cinema Visualizer";
        case StudioAction::CyclePlaybar:
            return "Cycle Playbar";
        case StudioAction::VolumeUp:
            return "Volume Up";
        case StudioAction::VolumeDown:
            return "Volume Down";
        case StudioAction::OpenExchange:
            return "Open BetterAM";
    }
    return "Unknown Action";
}

std::string format_tray_tooltip(std::string_view title, std::string_view artist, bool is_playing) {
    const std::string clean_title = trim_ascii_ws(title);
    const std::string clean_artist = trim_ascii_ws(artist);
    if (clean_title.empty() && clean_artist.empty()) {
        return "BetterAM";
    }

    // UTF-8: bullet U+2022 (\xE2\x80\xA2), em-dash U+2014 (\xE2\x80\x94)
    std::string tip = "BetterAM \xE2\x80\xA2 ";
    if (!clean_title.empty() && !clean_artist.empty()) {
        tip += clean_title;
        tip += " \xE2\x80\x94 ";
        tip += clean_artist;
    } else if (!clean_title.empty()) {
        tip += clean_title;
    } else {
        tip += clean_artist;
    }
    if (!is_playing) {
        tip += " (Paused)";
    }
    return tip;
}

// ============================================================================
// GlobalHotkeysAndTray::Impl
// ============================================================================

struct GlobalHotkeysAndTray::Impl {
    mutable std::mutex mutex;
    std::condition_variable startup_cv;

    ActionCallback on_action;
    std::vector<HotkeyBinding> bindings{default_studio_hotkey_bindings()};

    bool desired_hotkeys_enabled{true};
    bool desired_tray_enabled{true};
    bool tray_active{false};
    std::uint32_t registered_hotkey_count{0};
    std::uint32_t conflict_count{0};

    std::string now_playing_title;
    std::string now_playing_artist;
    bool now_playing_is_playing{false};
    std::string formatted_tooltip{"BetterAM"};

    bool startup_complete{false};
    bool startup_ok{false};
    std::atomic<bool> running{false};

    HWND hwnd{nullptr};
    HICON tray_icon{nullptr};
    DWORD worker_win_tid{0};
    UINT taskbar_created_msg{0};
    std::thread::id worker_std_tid{};
    std::thread worker;

    // Owned exclusively by the Win32 message-loop thread:
    std::vector<RegisteredHotkeyEntry> registered_hotkeys;

    void dispatch_action(StudioAction action) {
        ActionCallback cb_copy;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb_copy = on_action;
        }
        if (cb_copy) {
            cb_copy(action);
        }
    }

    void unregister_all_hotkeys_on_thread() {
        if (hwnd) {
            for (const auto& entry : registered_hotkeys) {
                UnregisterHotKey(hwnd, entry.id);
            }
        }
        registered_hotkeys.clear();

        std::lock_guard<std::mutex> lock(mutex);
        registered_hotkey_count = 0;
        conflict_count = 0;
    }

    void sync_hotkeys_on_thread() {
        unregister_all_hotkeys_on_thread();

        bool enable = false;
        std::vector<HotkeyBinding> binding_copy;
        {
            std::lock_guard<std::mutex> lock(mutex);
            enable = desired_hotkeys_enabled;
            binding_copy = bindings;
        }

        if (!enable || !hwnd) {
            return;
        }

        std::uint32_t reg_count = 0;
        std::uint32_t conflicts = 0;
        int next_id = kHotkeyIdBase;

        for (const auto& binding : binding_copy) {
            if (binding.vk == 0U) {
                continue;
            }
            const int id = next_id++;
            if (RegisterHotKey(
                    hwnd,
                    id,
                    static_cast<UINT>(binding.modifiers),
                    static_cast<UINT>(binding.vk)) != FALSE) {
                registered_hotkeys.push_back(RegisteredHotkeyEntry{id, binding.action});
                ++reg_count;
            } else {
                ++conflicts;
            }
        }

        std::lock_guard<std::mutex> lock(mutex);
        registered_hotkey_count = reg_count;
        conflict_count = conflicts;
    }

    void remove_tray_icon_on_thread() {
        bool was_active = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            was_active = tray_active;
            tray_active = false;
        }
        if (was_active && hwnd) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(NOTIFYICONDATAW);
            nid.hWnd = hwnd;
            nid.uID = kTrayIconId;
            static_cast<void>(Shell_NotifyIconW(NIM_DELETE, &nid));
        }
    }

    void sync_tray_on_thread() {
        bool want_tray = false;
        bool currently_active = false;
        std::string tip_copy;
        {
            std::lock_guard<std::mutex> lock(mutex);
            want_tray = desired_tray_enabled;
            currently_active = tray_active;
            tip_copy = formatted_tooltip;
        }

        if (!want_tray) {
            if (currently_active) {
                remove_tray_icon_on_thread();
            }
            return;
        }

        if (!hwnd) {
            return;
        }

        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(NOTIFYICONDATAW);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_MESSAGE | NIF_TIP | (tray_icon ? NIF_ICON : 0U);
        nid.uCallbackMessage = kWmTrayCallback;
        nid.hIcon = tray_icon;
        copy_tip_to_nid(nid, tip_copy);

        if (!currently_active) {
            const BOOL added = Shell_NotifyIconW(NIM_ADD, &nid);
            std::lock_guard<std::mutex> lock(mutex);
            tray_active = (added != FALSE);
        } else {
            static_cast<void>(Shell_NotifyIconW(NIM_MODIFY, &nid));
        }
    }

    void update_tray_tip_on_thread() {
        bool currently_active = false;
        std::string tip_copy;
        {
            std::lock_guard<std::mutex> lock(mutex);
            currently_active = tray_active;
            tip_copy = formatted_tooltip;
        }
        if (!currently_active || !hwnd) {
            return;
        }

        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(NOTIFYICONDATAW);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_TIP;
        copy_tip_to_nid(nid, tip_copy);
        static_cast<void>(Shell_NotifyIconW(NIM_MODIFY, &nid));
    }

    void handle_hotkey_on_thread(int hotkey_id) {
        for (const auto& entry : registered_hotkeys) {
            if (entry.id == hotkey_id) {
                dispatch_action(entry.action);
                return;
            }
        }
    }

    void show_tray_context_menu_on_thread() {
        if (!hwnd) {
            return;
        }

        bool is_playing = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            is_playing = now_playing_is_playing;
        }

        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return;
        }

        const auto add_item = [menu](StudioAction action, const wchar_t* text) {
            const UINT_PTR cmd_id = static_cast<UINT_PTR>(kMenuIdBase + static_cast<UINT>(action));
            AppendMenuW(menu, MF_STRING, cmd_id, text);
        };

        add_item(StudioAction::PlayPause, is_playing ? L"Pause" : L"Play / Pause");
        add_item(StudioAction::NextTrack, L"Next Track");
        add_item(StudioAction::PrevTrack, L"Previous Track");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        add_item(StudioAction::MixNow, L"Mix Now\tCtrl+Alt+M");
        add_item(StudioAction::ToggleAutoMix, L"Toggle AutoMix\tCtrl+Alt+A");
        add_item(StudioAction::ToggleSing, L"Toggle Sing\tCtrl+Alt+S");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        add_item(StudioAction::ToggleDesktopLyrics, L"Toggle Desktop Lyrics\tCtrl+Alt+L");
        add_item(StudioAction::ToggleVisualizer, L"Toggle Cinema Visualizer\tCtrl+Alt+V");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        add_item(StudioAction::OpenExchange, L"Open BetterAM");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);

        const UINT selected = static_cast<UINT>(TrackPopupMenu(
            menu,
            TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
            pt.x,
            pt.y,
            0,
            hwnd,
            nullptr));

        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);

        constexpr UINT kMaxAction = static_cast<UINT>(StudioAction::OpenExchange);
        if (selected >= kMenuIdBase && (selected - kMenuIdBase) <= kMaxAction) {
            const auto action = static_cast<StudioAction>(selected - kMenuIdBase);
            dispatch_action(action);
        }
    }

    static LRESULT CALLBACK window_proc(HWND hwnd_param, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            if (cs && cs->lpCreateParams) {
                SetWindowLongPtrW(
                    hwnd_param,
                    GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            }
            return DefWindowProcW(hwnd_param, msg, wparam, lparam);
        }

        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd_param, GWLP_USERDATA));
        if (!self) {
            return DefWindowProcW(hwnd_param, msg, wparam, lparam);
        }

        if (self->taskbar_created_msg != 0U && msg == self->taskbar_created_msg) {
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                self->tray_active = false;
            }
            self->sync_tray_on_thread();
            return 0;
        }

        switch (msg) {
            case WM_HOTKEY:
                self->handle_hotkey_on_thread(static_cast<int>(wparam));
                return 0;

            case kWmTrayCallback: {
                const UINT tray_event = LOWORD(static_cast<DWORD>(lparam));
                if (tray_event == WM_RBUTTONUP || tray_event == WM_CONTEXTMENU) {
                    self->show_tray_context_menu_on_thread();
                    return 0;
                }
                if (tray_event == WM_LBUTTONDBLCLK) {
                    self->dispatch_action(StudioAction::OpenExchange);
                    return 0;
                }
                return 0;
            }

            case kWmSyncState:
                self->sync_hotkeys_on_thread();
                self->sync_tray_on_thread();
                return 0;

            case kWmUpdateTray:
                self->update_tray_tip_on_thread();
                return 0;

            case kWmShutdown:
                PostQuitMessage(0);
                return 0;

            case WM_NCDESTROY:
                SetWindowLongPtrW(hwnd_param, GWLP_USERDATA, 0);
                return DefWindowProcW(hwnd_param, msg, wparam, lparam);

            default:
                return DefWindowProcW(hwnd_param, msg, wparam, lparam);
        }
    }

    void notify_state_sync() {
        HWND target = nullptr;
        std::thread::id worker_tid{};
        {
            std::lock_guard<std::mutex> lock(mutex);
            target = hwnd;
            worker_tid = worker_std_tid;
        }
        if (!target) {
            return;
        }
        if (std::this_thread::get_id() == worker_tid) {
            PostMessageW(target, kWmSyncState, 0, 0);
        } else {
            DWORD_PTR ignored_result = 0;
            static_cast<void>(SendMessageTimeoutW(
                target,
                kWmSyncState,
                0,
                0,
                SMTO_ABORTIFHUNG | SMTO_NORMAL,
                500U,
                &ignored_result));
        }
    }

    void worker_loop() {
        const HINSTANCE hinst = current_module_instance();

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.lpfnWndProc = &Impl::window_proc;
        wc.hInstance = hinst;
        wc.lpszClassName = kWindowClassName;

        const ATOM atom = RegisterClassExW(&wc);
        const bool class_ok = (atom != 0) || (GetLastError() == ERROR_CLASS_ALREADY_EXISTS);

        taskbar_created_msg = RegisterWindowMessageW(L"TaskbarCreated");

        HWND created_hwnd = nullptr;
        if (class_ok) {
            created_hwnd = CreateWindowExW(
                0,
                kWindowClassName,
                kWindowClassName,
                WS_OVERLAPPED,
                0,
                0,
                0,
                0,
                nullptr,
                nullptr,
                hinst,
                this);
        }

        HICON created_icon = nullptr;
        if (created_hwnd) {
            created_icon = create_betteram_tray_icon();
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            hwnd = created_hwnd;
            tray_icon = created_icon;
            worker_win_tid = GetCurrentThreadId();
            worker_std_tid = std::this_thread::get_id();
        }

        if (created_hwnd) {
            sync_hotkeys_on_thread();
            sync_tray_on_thread();
        }

        const bool ok = (created_hwnd != nullptr);
        {
            std::lock_guard<std::mutex> lock(mutex);
            startup_ok = ok;
            startup_complete = true;
            running.store(ok, std::memory_order_release);
        }
        startup_cv.notify_all();

        if (ok) {
            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }

        unregister_all_hotkeys_on_thread();
        remove_tray_icon_on_thread();

        if (created_hwnd) {
            DestroyWindow(created_hwnd);
        }
        if (created_icon) {
            DestroyIcon(created_icon);
        }
        if (class_ok) {
            static_cast<void>(UnregisterClassW(kWindowClassName, hinst));
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            hwnd = nullptr;
            tray_icon = nullptr;
            worker_win_tid = 0;
            worker_std_tid = std::thread::id{};
            tray_active = false;
            registered_hotkey_count = 0;
            conflict_count = 0;
            running.store(false, std::memory_order_release);
        }
    }
};

// ============================================================================
// GlobalHotkeysAndTray Public API
// ============================================================================

GlobalHotkeysAndTray::GlobalHotkeysAndTray()
    : impl_(std::make_unique<Impl>()) {}

GlobalHotkeysAndTray::~GlobalHotkeysAndTray() {
    stop();
}

std::vector<HotkeyBinding> GlobalHotkeysAndTray::default_bindings() {
    return default_studio_hotkey_bindings();
}

void GlobalHotkeysAndTray::set_on_action(ActionCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->on_action = std::move(callback);
}

void GlobalHotkeysAndTray::set_bindings(std::vector<HotkeyBinding> bindings) {
    for (auto& b : bindings) {
        if (b.label.empty() && b.vk != 0U) {
            b.label = format_hotkey_label(b.modifiers, b.vk);
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->bindings = std::move(bindings);
    }
    impl_->notify_state_sync();
}

std::vector<HotkeyBinding> GlobalHotkeysAndTray::get_bindings() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->bindings;
}

bool GlobalHotkeysAndTray::start(ActionCallback on_action, bool hotkeys_enabled, bool tray_enabled) {
    stop();

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (on_action) {
            impl_->on_action = std::move(on_action);
        }
        impl_->desired_hotkeys_enabled = hotkeys_enabled;
        impl_->desired_tray_enabled = tray_enabled;
        impl_->startup_complete = false;
        impl_->startup_ok = false;
    }

    impl_->worker = std::thread(&Impl::worker_loop, impl_.get());

    bool ok = false;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        impl_->startup_cv.wait(lock, [this]() { return impl_->startup_complete; });
        ok = impl_->startup_ok;
    }

    if (!ok) {
        stop();
    }
    return ok;
}

void GlobalHotkeysAndTray::stop() {
    HWND target_hwnd = nullptr;
    DWORD target_tid = 0;
    std::thread::id worker_tid{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        target_hwnd = impl_->hwnd;
        target_tid = impl_->worker_win_tid;
        worker_tid = impl_->worker_std_tid;
    }

    if (target_hwnd) {
        PostMessageW(target_hwnd, WM_CANCELMODE, 0, 0);
        PostMessageW(target_hwnd, kWmShutdown, 0, 0);
    } else if (target_tid != 0U) {
        PostThreadMessageW(target_tid, WM_QUIT, 0, 0);
    }

    if (impl_->worker.joinable()) {
        if (impl_->worker.get_id() == std::this_thread::get_id() || worker_tid == std::this_thread::get_id()) {
            return;
        }
        impl_->worker.join();
    }
}

bool GlobalHotkeysAndTray::is_running() const noexcept {
    return impl_->running.load(std::memory_order_acquire);
}

void GlobalHotkeysAndTray::set_hotkeys_enabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->desired_hotkeys_enabled = enabled;
    }
    impl_->notify_state_sync();
}

void GlobalHotkeysAndTray::set_tray_enabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->desired_tray_enabled = enabled;
    }
    impl_->notify_state_sync();
}

void GlobalHotkeysAndTray::update_now_playing(
    std::string_view title,
    std::string_view artist,
    bool is_playing) {
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->now_playing_title = std::string(title);
        impl_->now_playing_artist = std::string(artist);
        impl_->now_playing_is_playing = is_playing;
        impl_->formatted_tooltip = format_tray_tooltip(title, artist, is_playing);
        target = impl_->hwnd;
    }
    if (target) {
        PostMessageW(target, kWmUpdateTray, 0, 0);
    }
}

HotkeyTrayStatus GlobalHotkeysAndTray::get_status() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return HotkeyTrayStatus{
        .running = impl_->running.load(std::memory_order_acquire),
        .hotkeys_enabled = impl_->desired_hotkeys_enabled,
        .tray_enabled = impl_->desired_tray_enabled,
        .tray_active = impl_->tray_active,
        .registered_hotkey_count = impl_->registered_hotkey_count,
        .conflict_count = impl_->conflict_count,
    };
}

} // namespace betteram::win
