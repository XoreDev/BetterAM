#pragma once

#include "win/desktop_lyrics_overlay.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/Windows.Foundation.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace betteram::runtime {

namespace detail {

// Exact WinRT ABI GUIDs and vtable layouts verified from Apple Music for Windows
// (AMP.Services.winmd / AMP.Services.CommonModels.winmd).
inline constexpr GUID kIidAmpPlayerStatics = {
    0x34D100F9u, 0x0F0Au, 0x5980u, {0x8Fu, 0x04u, 0x7Au, 0xF5u, 0x7Fu, 0xDBu, 0x29u, 0xB0u}
};

inline constexpr GUID kIidAmpPlayer = {
    0x17D33871u, 0x0F1Au, 0x5864u, {0xA0u, 0xB3u, 0x49u, 0x23u, 0xC9u, 0xD4u, 0xAAu, 0x79u}
};

inline constexpr GUID kIidAmpNowPlayingItem = {
    0xEF795F24u, 0x429Fu, 0x5D31u, {0xA8u, 0xAFu, 0xD7u, 0xCEu, 0x38u, 0x76u, 0x02u, 0xF0u}
};

inline constexpr GUID kIidAmpLyricsInfo = {
    0x8DC3CA60u, 0xB650u, 0x5649u, {0xB9u, 0x01u, 0xD1u, 0x52u, 0xB6u, 0xC1u, 0x10u, 0xF4u}
};

struct AmpRectAbi {
    float x;
    float y;
    float width;
    float height;
};

struct AmpSizeAbi {
    float width;
    float height;
};

struct __declspec(novtable) IAmpPlayerStaticsAbi : IInspectable {
    virtual HRESULT __stdcall get_Current(void** value) noexcept = 0;
};

struct __declspec(novtable) IAmpPlayerAbi : IInspectable {
    virtual HRESULT __stdcall get_NowPlayingItem(void** value) noexcept = 0;
    virtual HRESULT __stdcall get_PlayerState(void** value) noexcept = 0;
    virtual HRESULT __stdcall StartOrQueueLibraryPlaybackAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall StartVUIPlaybackAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall CreateAndPlayStationAsync(void*, void*, void**) noexcept = 0;
    virtual HRESULT __stdcall EnsureObjectGraphAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall EnsureObjectGraphAsync2(std::int64_t, void**) noexcept = 0;
    virtual HRESULT __stdcall PlayAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall PauseAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall StopAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall GoBackAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall SkipPreviousAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall SkipNextAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall ClearAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall SetShuffleModeAsync(std::int32_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SetRepeatModeAsync(std::int32_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SetTargetPlayRateAsync(double, void**) noexcept = 0;
    virtual HRESULT __stdcall SetPositionAsync(std::int64_t, bool, void**) noexcept = 0;
    virtual HRESULT __stdcall SetPositionWithConfirmationAsync(std::int64_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SetPositionAsync2(std::int64_t, bool, bool, void**) noexcept = 0;
    virtual HRESULT __stdcall SetPositionAsync3(std::int64_t, bool, std::uint32_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SetPositionWithConfirmationAsync2(std::int64_t, std::uint32_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SeekToDateAsync(std::int64_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SeekToDateAsync2(std::int64_t, std::uint32_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SeekToDateWithConfirmationAsync(std::int64_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SeekToDateWithConfirmationAsync2(std::int64_t, std::uint32_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SetVolumeAsync(double, void**) noexcept = 0;
    virtual HRESULT __stdcall SetMuteAsync(bool, void**) noexcept = 0;
    virtual HRESULT __stdcall CreateEQPresetAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall DeleteEQPresetAsync(std::uint64_t, void**) noexcept = 0;
    virtual HRESULT __stdcall GetCurrentEQPresetAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall GetEQEnabledAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall GetEQPresetsAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall RenameEQPresetAsync(std::uint64_t, void*, void**) noexcept = 0;
    virtual HRESULT __stdcall SetCurrentEQPresetAsync(std::uint64_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SetCurrentEQPresetEnabledAsync(std::uint64_t, bool, void**) noexcept = 0;
    virtual HRESULT __stdcall SetEQBandLevelAsync(std::uint64_t, std::int32_t, std::int32_t, void**) noexcept = 0;
    virtual HRESULT __stdcall SetEQPresetValuesAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall SetVideoDisplayFrameAsync(AmpRectAbi, AmpRectAbi, void**) noexcept = 0;
    virtual HRESULT __stdcall UpdateAlternateTracksAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall SelectAudibleAlternateTrackAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall SelectLegibleAlternateTrackAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall SelectVisualAlternateTrackAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall UpdateLegibleAlternateTrackStyleAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall SelectCaptionStylePresetAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall ShowCaptionPreviewAsync(void*, void**) noexcept = 0;
    virtual HRESULT __stdcall HideCaptionPreviewAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall GetCaptionStylePresetsAsync(void**) noexcept = 0;
    virtual HRESULT __stdcall GetNowPlayingLyricsAsync(std::int32_t lyrics_source, void** async_action) noexcept = 0;
};

struct __declspec(novtable) IAmpNowPlayingItemAbi : IInspectable {
    virtual HRESULT __stdcall get_Subtitle(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_Artist(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_Album(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_TrackNumber(std::int32_t*) noexcept = 0;
    virtual HRESULT __stdcall get_TrackCount(std::int32_t*) noexcept = 0;
    virtual HRESULT __stdcall get_Artwork(void**) noexcept = 0;
    virtual HRESULT __stdcall get_PlaybackMediaType(std::int32_t*) noexcept = 0;
    virtual HRESULT __stdcall get_ExplicitState(std::int32_t*) noexcept = 0;
    virtual HRESULT __stdcall get_VideoRatingString(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_RottonTomatoRating(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_RottonTomatoScore(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_CommonSenseRating(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_ISOReleaseDate(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_Name(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_TVShowName(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_Genre(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_Description(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_Accessibility(void**) noexcept = 0;
    virtual HRESULT __stdcall get_IsPlaceholder(bool*) noexcept = 0;
    virtual HRESULT __stdcall get_IsRadio(bool*) noexcept = 0;
    virtual HRESULT __stdcall get_IsRadioLiveStream(bool*) noexcept = 0;
    virtual HRESULT __stdcall get_Reactions(void**) noexcept = 0;
    virtual HRESULT __stdcall get_ShowCanonicalId(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_ScrubberMode(std::int32_t*) noexcept = 0;
    virtual HRESULT __stdcall get_CurrentPosition(std::int64_t*) noexcept = 0;
    virtual HRESULT __stdcall get_Duration(std::int64_t*) noexcept = 0;
    virtual HRESULT __stdcall get_LoadTimeIsValid(bool*) noexcept = 0;
    virtual HRESULT __stdcall get_LoadTime(std::int64_t*) noexcept = 0;
    virtual HRESULT __stdcall get_MinLoadTime(std::int64_t*) noexcept = 0;
    virtual HRESULT __stdcall get_CanBePositioned(bool*) noexcept = 0;
    virtual HRESULT __stdcall get_LiveMode(std::int32_t*) noexcept = 0;
    virtual HRESULT __stdcall get_CurrentDate(std::uint64_t*) noexcept = 0;
    virtual HRESULT __stdcall get_AudioFormat(std::int32_t*) noexcept = 0;
    virtual HRESULT __stdcall get_AudioFormatSampleRate(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_AudioFormatBitDepth(HSTRING*) noexcept = 0;
    virtual HRESULT __stdcall get_HLSMetadata(void**) noexcept = 0;
    virtual HRESULT __stdcall get_HasVideo(bool*) noexcept = 0;
    virtual HRESULT __stdcall get_VideoPresentationSize(AmpSizeAbi*) noexcept = 0;
    virtual HRESULT __stdcall get_MaximumVideoResolution(AmpSizeAbi*) noexcept = 0;
    virtual HRESULT __stdcall get_VideoColorCapability(std::int32_t*) noexcept = 0;
    virtual HRESULT __stdcall get_PlayQueueItemID(std::uint64_t*) noexcept = 0;
    virtual HRESULT __stdcall get_LyricsInfo(void** value) noexcept = 0;
};

struct __declspec(novtable) IAmpLyricsInfoAbi : IInspectable {
    virtual HRESULT __stdcall get_LyricsState(std::int32_t* value) noexcept = 0;
    virtual HRESULT __stdcall get_LyricsSource(std::int32_t* value) noexcept = 0;
    virtual HRESULT __stdcall get_ContentDescriptor(void** value) noexcept = 0;
    virtual HRESULT __stdcall get_IsEditable(bool* value) noexcept = 0;
    virtual HRESULT __stdcall get_RequiresReporting(bool* value) noexcept = 0;
    virtual HRESULT __stdcall get_MetricsJSON(HSTRING* value) noexcept = 0;
    virtual HRESULT __stdcall HaveLyrics(bool* value) noexcept = 0;
    virtual HRESULT __stdcall GetStaticLyrics(HSTRING* value) noexcept = 0;
    virtual HRESULT __stdcall GetTTML(HSTRING* value) noexcept = 0;
    virtual HRESULT __stdcall GetLanguage(HSTRING* value) noexcept = 0;
};

template <typename T>
struct ComScope {
    T* ptr{nullptr};

    ComScope() = default;
    explicit ComScope(T* p) noexcept : ptr(p) {}
    ~ComScope() { reset(); }

    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    ComScope(ComScope&& other) noexcept : ptr(other.ptr) { other.ptr = nullptr; }
    ComScope& operator=(ComScope&& other) noexcept {
        if (this != &other) {
            reset(other.ptr);
            other.ptr = nullptr;
        }
        return *this;
    }

    void reset(T* next = nullptr) noexcept {
        if (ptr) {
            ptr->Release();
        }
        ptr = next;
    }

    [[nodiscard]] void** put_void() noexcept {
        reset();
        return reinterpret_cast<void**>(&ptr);
    }

    [[nodiscard]] explicit operator bool() const noexcept { return ptr != nullptr; }
    T* operator->() const noexcept { return ptr; }
};

[[nodiscard]] inline std::string hstring_to_utf8(HSTRING hs) {
    if (!hs) return {};
    UINT32 len = 0u;
    const wchar_t* raw = WindowsGetStringRawBuffer(hs, &len);
    if (!raw || len == 0u) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, raw, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, raw, static_cast<int>(len), out.data(), needed, nullptr, nullptr);
    return out;
}

[[nodiscard]] inline std::string take_hstring_utf8(HSTRING hs) {
    std::string out = hstring_to_utf8(hs);
    if (hs) {
        WindowsDeleteString(hs);
    }
    return out;
}

[[nodiscard]] inline std::string normalize_ascii_lower_trim(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    bool prev_sp = true;
    for (const char c : sv) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!prev_sp) {
                out.push_back(' ');
                prev_sp = true;
            }
        } else {
            const unsigned char uc = static_cast<unsigned char>(c);
            out.push_back((uc >= 'A' && uc <= 'Z') ? static_cast<char>(uc - 'A' + 'a') : c);
            prev_sp = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] inline bool track_title_matches_loosely(std::string_view expected, std::string_view actual) {
    if (expected.empty() || actual.empty()) {
        return true;
    }
    const std::string ne = normalize_ascii_lower_trim(expected);
    const std::string na = normalize_ascii_lower_trim(actual);
    if (ne.empty() || na.empty()) {
        return true;
    }
    return ne == na || ne.find(na) != std::string::npos || na.find(ne) != std::string::npos;
}

} // namespace detail

// Queries Apple Music's in-process WinRT player (AMP.Services.Player::Current) for official
// TTML synced lyrics or static lyrics — works even when Apple Music's Lyrics panel is closed!
[[nodiscard]] inline std::optional<betteram::win::ParsedSyncedLyrics> fetch_apple_music_native_lyrics(
    std::string_view expected_title,
    std::string_view /*expected_artist*/,
    std::string_view /*expected_album*/,
    const std::atomic<bool>& cancel_flag,
    const std::function<void(const std::string&)>& log_fn = {}) {
    if (cancel_flag.load(std::memory_order_acquire)) {
        return std::nullopt;
    }

    const HRESULT ro_hr = RoInitialize(RO_INIT_MULTITHREADED);
    const bool need_ro_uninit = (ro_hr == S_OK || ro_hr == S_FALSE);
    struct RoGuard {
        bool active;
        ~RoGuard() {
            if (active) RoUninitialize();
        }
    } ro_guard{need_ro_uninit};

    try {
        constexpr wchar_t kPlayerClassName[] = L"AMP.Services.Player";
        HSTRING_HEADER class_hdr{};
        HSTRING class_hs = nullptr;
        if (FAILED(WindowsCreateStringReference(
                kPlayerClassName,
                static_cast<UINT32>(std::size(kPlayerClassName) - 1u),
                &class_hdr,
                &class_hs))) {
            return std::nullopt;
        }

        detail::ComScope<detail::IAmpPlayerStaticsAbi> statics;
        HRESULT fac_hr = E_FAIL;
        // WinUI 3 packaged apps resolve AMP.Services.Player via AMP.Services.dll!DllGetActivationFactory
        // (side-by-side manifest) rather than global AppxManifest registration, so query the loaded DLL first!
        if (HMODULE amp_mod = GetModuleHandleW(L"AMP.Services.dll")) {
            using DllGetActivationFactoryFn = HRESULT(WINAPI*)(HSTRING, void**);
            if (auto fn = reinterpret_cast<DllGetActivationFactoryFn>(
                    GetProcAddress(amp_mod, "DllGetActivationFactory"))) {
                detail::ComScope<IInspectable> raw_factory;
                fac_hr = fn(class_hs, raw_factory.put_void());
                if (SUCCEEDED(fac_hr) && raw_factory) {
                    fac_hr = raw_factory->QueryInterface(detail::kIidAmpPlayerStatics, statics.put_void());
                }
            }
        }
        if (FAILED(fac_hr) || !statics) {
            fac_hr = RoGetActivationFactory(class_hs, detail::kIidAmpPlayerStatics, statics.put_void());
        }
        if (FAILED(fac_hr) || !statics) {
            if (log_fn) {
                log_fn("[NativeLyrics] ActivationFactory failed hr=0x" + std::to_string(static_cast<unsigned long>(fac_hr)));
            }
            return std::nullopt;
        }

        detail::ComScope<IInspectable> player_insp;
        const HRESULT cur_hr = statics->get_Current(player_insp.put_void());
        if (FAILED(cur_hr) || !player_insp) {
            if (log_fn) {
                log_fn("[NativeLyrics] Player::Current failed hr=0x" + std::to_string(static_cast<unsigned long>(cur_hr)));
            }
            return std::nullopt;
        }

        detail::ComScope<detail::IAmpPlayerAbi> player;
        const HRESULT qi_hr = player_insp->QueryInterface(detail::kIidAmpPlayer, player.put_void());
        if (FAILED(qi_hr) || !player) {
            if (log_fn) {
                log_fn("[NativeLyrics] QI IPlayer failed hr=0x" + std::to_string(static_cast<unsigned long>(qi_hr)));
            }
            return std::nullopt;
        }

        auto get_now_playing = [&]() -> detail::ComScope<detail::IAmpNowPlayingItemAbi> {
            detail::ComScope<IInspectable> raw_item;
            detail::ComScope<detail::IAmpNowPlayingItemAbi> item;
            if (SUCCEEDED(player->get_NowPlayingItem(raw_item.put_void())) && raw_item) {
                static_cast<void>(raw_item->QueryInterface(detail::kIidAmpNowPlayingItem, item.put_void()));
            }
            return item;
        };

        auto get_lyrics_info = [&](detail::IAmpNowPlayingItemAbi* item) -> detail::ComScope<detail::IAmpLyricsInfoAbi> {
            detail::ComScope<detail::IAmpLyricsInfoAbi> info;
            if (!item) return info;
            detail::ComScope<IInspectable> raw_info;
            if (SUCCEEDED(item->get_LyricsInfo(raw_info.put_void())) && raw_info) {
                static_cast<void>(raw_info->QueryInterface(detail::kIidAmpLyricsInfo, info.put_void()));
            }
            return info;
        };

        auto item = get_now_playing();
        if (!item) {
            return std::nullopt;
        }

        HSTRING name_hs = nullptr;
        if (SUCCEEDED(item->get_Name(&name_hs))) {
            const std::string live_name = detail::take_hstring_utf8(name_hs);
            if (!detail::track_title_matches_loosely(expected_title, live_name)) {
                return std::nullopt;
            }
        }

        auto info = get_lyrics_info(item.ptr);
        std::int32_t state = 0; // 0=Unknown, 1=NoLyrics, 2=StaticLyrics, 3=TTML, 4=Error
        if (info) {
            static_cast<void>(info->get_LyricsState(&state));
        }

        // If lyrics haven't been loaded yet (state == Unknown / 0 or info == null), ask Apple Music's
        // player service to fetch them asynchronously (LyricsSource::Any == 0) even with Lyrics pane closed!
        if (!info || state == 0) {
            void* raw_action = nullptr;
            const HRESULT async_hr = player->GetNowPlayingLyricsAsync(0 /* LyricsSource::Any */, &raw_action);
            if (SUCCEEDED(async_hr) && raw_action) {
                winrt::Windows::Foundation::IAsyncAction action{raw_action, winrt::take_ownership_from_abi};
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
                while (!cancel_flag.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < deadline) {
                    const auto st = action.Status();
                    if (st != winrt::Windows::Foundation::AsyncStatus::Started) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
                }
            }
            if (cancel_flag.load(std::memory_order_acquire)) {
                return std::nullopt;
            }
            item = get_now_playing();
            if (!item) {
                return std::nullopt;
            }
            HSTRING post_name_hs = nullptr;
            if (SUCCEEDED(item->get_Name(&post_name_hs))) {
                const std::string live_name = detail::take_hstring_utf8(post_name_hs);
                if (!detail::track_title_matches_loosely(expected_title, live_name)) {
                    return std::nullopt;
                }
            }
            info = get_lyrics_info(item.ptr);
            state = 0;
            if (info) {
                static_cast<void>(info->get_LyricsState(&state));
            }
        }

        if (!info) {
            if (log_fn) {
                log_fn("[NativeLyrics] NowPlayingItem::LyricsInfo was null after fetch for '" + std::string(expected_title) + "'.");
            }
            return std::nullopt;
        }

        bool have_lyrics = false;
        static_cast<void>(info->HaveLyrics(&have_lyrics));
        if (!have_lyrics && state != 2 && state != 3) {
            if (log_fn) {
                log_fn("[NativeLyrics] No Apple Music lyrics available (state=" + std::to_string(state) +
                       ", have=" + std::to_string(have_lyrics ? 1 : 0) + ") for '" + std::string(expected_title) + "'.");
            }
            return std::nullopt;
        }

        double item_dur_sec = 0.0;
        std::int64_t dur_ticks = 0;
        if (SUCCEEDED(item->get_Duration(&dur_ticks)) && dur_ticks > 0) {
            item_dur_sec = static_cast<double>(dur_ticks) / 10000000.0;
        }

        // 1. Prefer official Apple Music TTML timed lyrics (0 ms master sync!).
        HSTRING ttml_hs = nullptr;
        if (SUCCEEDED(info->GetTTML(&ttml_hs)) && ttml_hs) {
            const std::string ttml = detail::take_hstring_utf8(ttml_hs);
            if (!ttml.empty()) {
                auto parsed = betteram::win::parse_ttml_lyrics(ttml);
                if (!parsed.lines.empty()) {
                    if (parsed.duration_sec <= 1.0 && item_dur_sec > 1.0) {
                        parsed.duration_sec = item_dur_sec;
                    }
                    if (log_fn) {
                        log_fn("[NativeLyrics] Loaded Apple Music TTML (" +
                               std::to_string(parsed.lines.size()) + " lines, synced=" +
                               (parsed.synced ? "true" : "false") + ") for '" +
                               std::string(expected_title) + "'.");
                    }
                    return parsed;
                }
            }
        }

        // 2. Fallback to official Apple Music static lyrics (e.g. Arabic/regional tracks without TTML timing).
        HSTRING static_hs = nullptr;
        if (SUCCEEDED(info->GetStaticLyrics(&static_hs)) && static_hs) {
            const std::string plain_txt = detail::take_hstring_utf8(static_hs);
            if (!plain_txt.empty()) {
                auto parsed = betteram::win::parse_plain_lyrics_text(plain_txt, "Apple Music");
                if (!parsed.lines.empty()) {
                    if (item_dur_sec > 1.0) {
                        parsed.duration_sec = item_dur_sec;
                    }
                    if (log_fn) {
                        log_fn("[NativeLyrics] Loaded Apple Music static lyrics (" +
                               std::to_string(parsed.lines.size()) + " lines) for '" +
                               std::string(expected_title) + "'.");
                    }
                    return parsed;
                }
            }
        }
    } catch (...) {
        return std::nullopt;
    }

    return std::nullopt;
}

} // namespace betteram::runtime
