#include "silent_start_fix.hpp"

#include "betteram/core/dj_automix_dsp.hpp"
#include "betteram/core/ios_automix_planner.hpp"
#include "betteram/core/playback_effects_dsp.hpp"
#include "betteram/core/state_store.hpp"
#include "betteram/core/tap_transition_dsp.hpp"
#include "betteram/core/track_analyzer.hpp"
#include "runtime/audio_telemetry_shm.hpp"
#include "track_b_analyzer.hpp"
#include "win/preview_lookahead.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <numbers>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace betteram::runtime {

namespace {

namespace wmc = winrt::Windows::Media::Control;
using Microsoft::WRL::ComPtr;

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

template <std::size_t N>
std::string read_shm_cstr(const char (&src)[N]) {
    char buf[N + 1u]{};
    std::memcpy(buf, src, N);
    buf[N] = '\0';
    return std::string(buf);
}

bool contains_icase(std::wstring_view hay, std::wstring_view needle) {
    if (needle.empty() || hay.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            wchar_t a = hay[i + j];
            wchar_t b = needle[j];
            if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
            if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
            if (a != b) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

std::unordered_set<DWORD> find_apple_music_pids() {
    std::unordered_set<DWORD> pids;
    pids.insert(GetCurrentProcessId());
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"AppleMusic.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"AMPLibraryAgent.exe") == 0) {
                pids.insert(pe.th32ProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

wmc::GlobalSystemMediaTransportControlsSession find_apple_music_smtc_session(
    const wmc::GlobalSystemMediaTransportControlsSessionManager& mgr) {
    if (!mgr) return nullptr;
    try {
        const auto sessions = mgr.GetSessions();
        for (const auto& s : sessions) {
            const auto id = s.SourceAppUserModelId();
            if (contains_icase(id, L"AppleMusic") || contains_icase(id, L"AppleInc.AppleMusic")) {
                return s;
            }
        }
        if (auto cur = mgr.GetCurrentSession()) {
            const auto id = cur.SourceAppUserModelId();
            if (contains_icase(id, L"AppleMusic") || contains_icase(id, L"AppleInc.AppleMusic")) {
                return cur;
            }
        }
    } catch (...) {}
    return nullptr;
}

betteram::core::DualDeckStyle map_dual_deck_style(std::uint32_t raw_style) noexcept {
    switch (raw_style) {
        case 1u: return betteram::core::DualDeckStyle::ClubBeatmatch;
        case 2u: return betteram::core::DualDeckStyle::EchoThrow;
        case 3u: return betteram::core::DualDeckStyle::SmoothCrossfade;
        case 4u: return betteram::core::DualDeckStyle::CrossoverSweep;
        case 5u: return betteram::core::DualDeckStyle::LoopDrop;
        default: return betteram::core::DualDeckStyle::SmartAuto;
    }
}

std::uint32_t parse_style_setting(std::string_view v) noexcept {
    if (v == "bass-swap" || v == "club-beatmatch") return 1u;
    if (v == "echo" || v == "echo-throw") return 2u;
    if (v == "smooth" || v == "smooth-blend") return 3u;
    if (v == "crossover" || v == "crossover-sweep") return 4u;
    if (v == "loop-drop" || v == "loop") return 5u;
    return 0u;
}

bool parse_bool_setting(const std::optional<std::string>& v, bool default_val) noexcept {
    if (!v || v->empty()) return default_val;
    if (*v == "0" || *v == "false" || *v == "disabled" || *v == "off") return false;
    return true;
}

std::uint32_t parse_atmos_mode_setting(const std::optional<std::string>& v) noexcept {
    if (!v || v->empty()) return 0u; // 0 = Native Atmos Mix (default)
    if (*v == "stereo" || *v == "prefer-stereo" || *v == "1") return 1u;
    if (*v == "skip" || *v == "skip-atmos" || *v == "2") return 2u;
    return 0u;
}

const char* short_archetype_badge(betteram::core::TapTransitionArchetype arch) noexcept {
    switch (arch) {
        case betteram::core::TapTransitionArchetype::BeatmatchBassSwap: return "Club Beatmatch";
        case betteram::core::TapTransitionArchetype::CrossoverSweep:    return "Crossover Sweep";
        case betteram::core::TapTransitionArchetype::EchoOutThrow:      return "Echo Throw";
        case betteram::core::TapTransitionArchetype::LoopRollDrop:      return "Loop Drop";
        case betteram::core::TapTransitionArchetype::RhythmicStabTease: return "Beat Tease";
        case betteram::core::TapTransitionArchetype::SoftJoinBloom:     return "Smooth Blend";
        case betteram::core::TapTransitionArchetype::PassThrough:       return "Gapless";
    }
    return "Smooth Blend";
}

std::string format_camelot_short(int num, char letter) {
    if (num < 1 || num > 12) return {};
    const char upper = (letter == 'b' || letter == 'B') ? 'B' : ((letter == 'a' || letter == 'A') ? 'A' : '\0');
    if (upper == '\0') return {};
    return std::to_string(num) + std::string(1u, upper);
}

const char* harmonic_badge_label(
    betteram::core::HarmonicCompatibility harm,
    betteram::core::DualDeckArchetype arch) noexcept {
    switch (harm) {
        case betteram::core::HarmonicCompatibility::ExactMatch:
            return "Exact Match";
        case betteram::core::HarmonicCompatibility::AdjacentEnergy:
            return "Compatible";
        case betteram::core::HarmonicCompatibility::CompatibleJump:
            return "Energy Boost";
        case betteram::core::HarmonicCompatibility::Clash:
            return "Key Clash";
        case betteram::core::HarmonicCompatibility::Unknown:
            if (arch == betteram::core::DualDeckArchetype::EchoWashDropIn) return "Tempo Bridge";
            if (arch == betteram::core::DualDeckArchetype::GaplessAlbumLock) return "Album Gapless";
            if (arch == betteram::core::DualDeckArchetype::LoopRollDrop) return "Rhythmic Drop";
            if (arch == betteram::core::DualDeckArchetype::RhythmicStabTease) return "Beat Tease";
            if (arch == betteram::core::DualDeckArchetype::SoftJoinBloom) return "Soft Bloom";
            return "";
    }
    return "";
}

} // namespace

struct SilentStartFix::Impl {
    std::filesystem::path data_root;
    LogCallback on_log;
    std::atomic<bool> enabled{true};
    std::atomic<bool> automix_enabled{false};
    std::atomic<bool> skip_intros_enabled{false};
    std::atomic<bool> sleep_timer_enabled{false};
    std::atomic<std::uint64_t> effects_mask_prop{0ULL};
    std::atomic<bool> has_effects_mask_prop{false};
    std::atomic<bool> running{false};
    std::atomic<std::uint32_t> rescued{0};
    std::atomic<std::uint32_t> automix_count{0};
    std::atomic<bool> smtc_event_hint{false};
    std::thread worker;

    // Single-slot non-blocking Up Next preview lookahead worker (strictly joined in stop())
    std::thread lookahead_worker;
    std::mutex lookahead_mu;
    std::condition_variable lookahead_cv;
    bool lookahead_stop{false};
    bool lookahead_has_job{false};
    std::string lookahead_req_key;
    std::string lookahead_req_title;
    std::string lookahead_req_artist;
    std::string lookahead_req_local_path;
    double lookahead_req_ref_bpm{0.0};
    std::optional<betteram::core::TrackAnalysisRecord> cached_track_b_analysis;
    std::unordered_map<std::string, betteram::core::TrackAnalysisRecord> session_track_b_cache;
    std::atomic<std::uint64_t> lookahead_result_gen{0};
    std::string last_enqueued_up_next_key;

    AudioTelemetryShmHandle shm;
    ComPtr<IMMDeviceEnumerator> enumerator;
    std::unordered_set<DWORD> cached_am_pids;
    std::chrono::steady_clock::time_point last_pid_refresh{};
    std::chrono::steady_clock::time_point last_smtc_retry{};

    wmc::GlobalSystemMediaTransportControlsSessionManager smtc_mgr{nullptr};
    wmc::GlobalSystemMediaTransportControlsSession hooked_session{nullptr};
    winrt::event_token tok_playback{};
    winrt::event_token tok_media{};

    bool was_playing{false};
    std::string last_track_key;      // Display key "Title - Artist"
    std::string cur_title;
    std::string cur_artist;
    std::string cur_album;
    std::uint32_t cur_track_number{0};
    std::string cur_cache_key;       // Normalized "title|artist" for SQLite track_analysis
    std::optional<betteram::core::TrackAnalysisRecord> cached_track_a_analysis;
    bool track_cache_saved{false};
    std::int64_t last_pos_ticks{0};
    std::int64_t start_pos_ticks{0};
    bool started_from_beginning{true};
    bool confirmed_audible{false};
    int attempts_on_track{0};
    std::chrono::steady_clock::time_point silent_since{};
    bool tracking_silence{false};
    std::chrono::steady_clock::time_point track_started_at{};
    std::uint64_t track_started_tick_ms{0u};
    std::chrono::steady_clock::time_point paused_since{};
    std::uint32_t last_seen_in_proc_rescues{0u};
    std::chrono::steady_clock::time_point last_attempt_at{};

    // Native Dual-Deck BetterAM AutoMix plan sync state
    bool last_published_am_on{false};
    bool last_published_native_active{false};
    std::uint32_t last_published_style{0};
    betteram::core::DualDeckArchetype last_published_archetype{betteram::core::DualDeckArchetype::SmoothOverlap};
    std::uint32_t last_published_tap_archetype{0u};
    bool last_published_skip_same_album{true};
    bool last_published_harmonic_key_lock{true};
    bool last_published_spatial_handoff{true};
    bool last_published_beat_quantized{true};
    std::uint32_t last_published_atmos_mode{0u};
    std::uint32_t last_published_atmos_pair{0u};
    std::string last_published_track_a_key;
    std::string last_published_track_b_key;
    std::uint64_t last_published_lookahead_gen{0};
    float last_published_advance_sec{-1.0f};
    float last_published_cue_in_sec{-1.0f};
    std::chrono::steady_clock::time_point last_plan_publish_at{};
    std::chrono::steady_clock::time_point mix_now_freeze_until{};
    bool has_published_plan{false};
    bool plan_locked_for_track{false};
    bool same_album_gapless_active{false};
    bool atmos_skip_active{false};
    double track_a_recent_lufs{-70.0};
    double track_a_recent_vocal{0.0};
    SmartOutroDetector smart_outro_detector{};
    std::chrono::steady_clock::time_point last_smart_outro_tick{};

    // Legacy single-stream fallback / Intro-Skip / Sleep Timer state
    bool automix_prebloom_started{false};
    std::chrono::steady_clock::time_point prebloom_started_at{};
    bool automix_skipped_this_track{false};
    bool waiting_for_track_b{false};
    std::uint64_t last_seen_manual_mix_gen{0};
    std::chrono::steady_clock::time_point outro_condition_since{};
    bool tracking_outro_condition{false};
    std::chrono::steady_clock::time_point outro_silence_since{};
    bool tracking_outro_silence{false};
    std::chrono::steady_clock::time_point self_seek_ignore_until{};
    bool sleep_armed{false};
    bool sleep_is_quick_10m{false};
    std::chrono::steady_clock::time_point sleep_started_at{};
    bool focus_armed{false};
    std::chrono::steady_clock::time_point focus_started_at{};
    bool stop_after_armed_state{false};
    std::string stop_after_track_key;
    bool fade_in_active{false};
    std::chrono::steady_clock::time_point fade_in_started_at{};
    bool skit_skipped_this_track{false};
    int intro_skip_hops_this_track{0};
    bool tracking_intro_silence{false};
    std::chrono::steady_clock::time_point intro_silence_since{};
    bool pending_track_change_for_timers{false};

    [[nodiscard]] std::uint64_t resolve_active_effects_mask() const noexcept {
        if (const auto* s = shm.get(); s && s->control_generation.load(std::memory_order_acquire) > 0u) {
            return s->effects_enabled_mask.load(std::memory_order_acquire);
        }
        if (has_effects_mask_prop.load(std::memory_order_acquire)) {
            return effects_mask_prop.load(std::memory_order_acquire);
        }
        std::uint64_t m = 0ULL;
        // Built-in bug fix: Silent-Start Audio Fix is always active unconditionally.
        m |= betteram::core::playback_effect_bit(betteram::core::PlaybackEffectId::SilentStartFix);
        if (automix_enabled.load(std::memory_order_acquire)) {
            m |= betteram::core::playback_effect_bit(betteram::core::PlaybackEffectId::Automix);
        }
        if (skip_intros_enabled.load(std::memory_order_acquire)) {
            m |= betteram::core::playback_effect_bit(betteram::core::PlaybackEffectId::SmartIntroSkip);
        }
        if (sleep_timer_enabled.load(std::memory_order_acquire)) {
            m |= betteram::core::playback_effect_bit(betteram::core::PlaybackEffectId::SleepFade);
        }
        return m;
    }

    static std::string format_mm_ss(std::int64_t total_sec) {
        const std::int64_t clamped = std::max<std::int64_t>(0, total_sec);
        const std::int64_t mm = clamped / 60;
        const std::int64_t ss = clamped % 60;
        std::ostringstream oss;
        oss << mm << ":" << std::setw(2) << std::setfill('0') << ss;
        return oss.str();
    }

    void clear_one_shot_effect(betteram::core::PlaybackEffectId id, const char* key) {
        const std::uint64_t bit = betteram::core::playback_effect_bit(id);
        effects_mask_prop.fetch_and(~bit, std::memory_order_acq_rel);
        if (id == betteram::core::PlaybackEffectId::SleepFade) {
            sleep_timer_enabled.store(false, std::memory_order_release);
        }
        if (!data_root.empty() && key && *key) {
            betteram::core::StateStore st;
            if (st.open((data_root / "betteram.db").string())) {
                static_cast<void>(st.set_setting(std::string("module.") + key, "disabled"));
            }
        }
        if (auto* s = shm.get()) {
            s->effects_enabled_mask.fetch_and(~bit, std::memory_order_acq_rel);
            s->effects_ui_sync_gen.fetch_add(1u, std::memory_order_release);
        }
    }

    void log(const std::string& msg) const {
        if (on_log) on_log("[SilentStartFix] " + msg);
    }

    void load_automix_settings_to_shm() {
        auto* s = shm.get();
        if (!s || data_root.empty()) return;
        betteram::core::StateStore st;
        if (!st.open((data_root / "betteram.db").string())) return;

        const bool skip_album = parse_bool_setting(
            st.get_setting(betteram::core::kSettingAutomixSkipSameAlbum), true);
        const bool key_lock = parse_bool_setting(
            st.get_setting(betteram::core::kSettingAutomixHarmonicKeyLock), true);
        const bool spatial = parse_bool_setting(
            st.get_setting(betteram::core::kSettingAutomixSpatialHandoff), true);
        const bool beat_quant = parse_bool_setting(
            st.get_setting(betteram::core::kSettingAutomixBeatQuantizedMixNow), true);
        const bool smart_outro = parse_bool_setting(
            st.get_setting(betteram::core::kSettingAutomixSmartOutroTrim), true);
        const std::uint32_t atmos_mode = parse_atmos_mode_setting(
            st.get_setting(betteram::core::kSettingAutomixAtmosMode));

        s->automix_skip_same_album.store(skip_album ? 1u : 0u, std::memory_order_release);
        s->automix_harmonic_key_lock.store(key_lock ? 1u : 0u, std::memory_order_release);
        s->automix_spatial_handoff.store(spatial ? 1u : 0u, std::memory_order_release);
        s->automix_beat_quantized_mix_now.store(beat_quant ? 1u : 0u, std::memory_order_release);
        s->automix_smart_outro_trim.store(smart_outro ? 1u : 0u, std::memory_order_release);
        s->automix_atmos_mode.store(atmos_mode, std::memory_order_release);

        if (auto style_v = st.get_setting("automix.style")) {
            s->automix_style.store(parse_style_setting(*style_v), std::memory_order_release);
        }
        if (auto blend_v = st.get_setting("automix.blend_sec")) {
            try {
                const float bs = std::clamp(std::stof(*blend_v), 3.0f, 12.0f);
                s->automix_blend_seconds.store(bs, std::memory_order_release);
            } catch (...) {}
        }
    }

    void enqueue_up_next_lookahead(
        const std::string& up_key,
        const std::string& title,
        const std::string& artist,
        const std::string& local_path,
        double ref_track_a_bpm) {
        if (up_key.empty() || title.empty() || up_key == last_enqueued_up_next_key) return;
        last_enqueued_up_next_key = up_key;

        bool instant_session_hit = false;
        {
            std::lock_guard<std::mutex> lock(lookahead_mu);
            const auto it = session_track_b_cache.find(up_key);
            if (it != session_track_b_cache.end() && it->second.bpm >= 40.0) {
                cached_track_b_analysis = it->second;
                instant_session_hit = true;
            } else {
                if (cached_track_b_analysis && cached_track_b_analysis->track_key != up_key) {
                    cached_track_b_analysis.reset();
                }
                lookahead_req_key = up_key;
                lookahead_req_title = title;
                lookahead_req_artist = artist;
                lookahead_req_local_path = local_path;
                lookahead_req_ref_bpm = ref_track_a_bpm;
                lookahead_has_job = true;
            }
        }
        if (instant_session_hit) {
            lookahead_result_gen.fetch_add(1u, std::memory_order_release);
        } else {
            lookahead_cv.notify_one();
        }
    }

    void lookahead_thread_main() {
        while (true) {
            std::string req_key;
            std::string req_title;
            std::string req_artist;
            std::string req_local_path;
            double req_ref_bpm = 0.0;
            {
                std::unique_lock<std::mutex> lock(lookahead_mu);
                lookahead_cv.wait(lock, [this]() { return lookahead_stop || lookahead_has_job; });
                if (lookahead_stop) break;
                req_key = std::move(lookahead_req_key);
                req_title = std::move(lookahead_req_title);
                req_artist = std::move(lookahead_req_artist);
                req_local_path = std::move(lookahead_req_local_path);
                req_ref_bpm = lookahead_req_ref_bpm;
                lookahead_has_job = false;
            }

            if (req_key.empty() || req_title.empty()) continue;

            // 1. Check local SQLite track_analysis cache first (zero network latency on repeat listens!)
            std::optional<betteram::core::TrackAnalysisRecord> found;
            if (!data_root.empty()) {
                betteram::core::StateStore st;
                if (st.open((data_root / "betteram.db").string())) {
                    found = st.get_track_analysis(req_key);
                }
            }

            // Use cached SQLite record immediately when it already has complete BPM + intro LUFS metrics.
            if (found && found->bpm >= 40.0 && found->intro_lufs > -65.0) {
                {
                    std::lock_guard<std::mutex> lock(lookahead_mu);
                    if (lookahead_stop) break;
                    if (session_track_b_cache.size() >= 256u) {
                        session_track_b_cache.clear();
                    }
                    session_track_b_cache[req_key] = *found;
                    if (!lookahead_has_job) {
                        cached_track_b_analysis = *found;
                    }
                }
                lookahead_result_gen.fetch_add(1u, std::memory_order_release);
                continue;
            }

            // 2. If Apple's AVCFURLAsset exposed a local file:// path, decode its real opening directly via Media Foundation!
            //    Otherwise fall back to the 30s public iTunes preview in-memory (zero temp files, strict 3.0s timeout).
            betteram::win::PreviewPcmResult preview{};
            bool used_local_file = false;
            if (!req_local_path.empty()) {
                preview = betteram::win::PreviewLookaheadAnalyzer::decode_local_audio_file(req_local_path, 20.0);
                used_local_file = preview.ok && preview.stereo_lr.size() >= 2u;
            }
            if (!used_local_file) {
                preview = betteram::win::fetch_and_decode_itunes_preview(req_title, req_artist, 3000u);
            }
            {
                std::lock_guard<std::mutex> lock(lookahead_mu);
                if (lookahead_stop) break;
            }
            if (!preview.ok || preview.stereo_lr.size() < 2u) {
                // Offline / timed out: fall back cleanly to any partial SQLite record if present.
                if (found) {
                    {
                        std::lock_guard<std::mutex> lock(lookahead_mu);
                        if (lookahead_stop) break;
                        session_track_b_cache[req_key] = *found;
                        if (!lookahead_has_job) {
                            cached_track_b_analysis = *found;
                        }
                    }
                    lookahead_result_gen.fetch_add(1u, std::memory_order_release);
                }
                continue;
            }

            const std::size_t frames = preview.stereo_lr.size() / 2u;
            const auto intro = analyze_track_b_intro(
                preview.stereo_lr.data(), frames, preview.sample_rate_hz, req_ref_bpm);
            if (!intro.valid) continue;

            betteram::core::TrackAnalysisRecord rec = found.value_or(betteram::core::TrackAnalysisRecord{});
            rec.track_key = req_key;
            if (intro.raw_bpm >= 40.0) {
                rec.bpm = intro.raw_bpm;
                rec.bpm_conf = intro.bpm_conf;
            }
            if (intro.key.camelot_number >= 1 && intro.key.camelot_number <= 12 &&
                (intro.key.camelot_letter == 'A' || intro.key.camelot_letter == 'B')) {
                rec.camelot_num = intro.key.camelot_number;
                rec.camelot_letter = std::string(1u, intro.key.camelot_letter);
                rec.key_conf = static_cast<double>(intro.key.confidence);
            }
            rec.intro_silence_sec = intro.intro_silence_sec;
            rec.first_beat_sec = intro.first_beat_sec;
            rec.avg_lufs = intro.avg_lufs;
            rec.intro_lufs = intro.intro_lufs;
            rec.intro_vocal_presence = intro.intro_vocal_presence;
            rec.updated_at = static_cast<std::int64_t>(std::time(nullptr));

            if (!data_root.empty()) {
                betteram::core::StateStore st;
                if (st.open((data_root / "betteram.db").string())) {
                    static_cast<void>(st.upsert_track_analysis(rec));
                }
            }

            {
                std::lock_guard<std::mutex> lock(lookahead_mu);
                if (lookahead_stop) break;
                if (session_track_b_cache.size() >= 256u) {
                    session_track_b_cache.clear();
                }
                session_track_b_cache[req_key] = rec;
                if (!lookahead_has_job) {
                    cached_track_b_analysis = rec;
                }
            }
            lookahead_result_gen.fetch_add(1u, std::memory_order_release);

            std::ostringstream oss;
            oss << "BetterAM AutoMix lookahead analyzed '" << req_title << "' -> ";
            if (intro.bpm >= 40.0) oss << static_cast<int>(std::lround(intro.bpm)) << " BPM";
            else oss << "unknown BPM";
            if (rec.camelot_num >= 1 && rec.camelot_num <= 12 && !rec.camelot_letter.empty()) {
                oss << ", " << rec.camelot_num << rec.camelot_letter;
            }
            oss << ", silence=" << std::fixed << std::setprecision(2) << rec.intro_silence_sec << "s"
                << ", beat1=" << rec.first_beat_sec << "s"
                << ", intro=" << std::setprecision(1) << rec.intro_lufs << " LUFS"
                << ", vocal=" << std::setprecision(2) << rec.intro_vocal_presence << ".";
            log(oss.str());
        }
    }

    void load_cached_track_hint(const std::string& cache_key) {
        cached_track_a_analysis.reset();
        if (data_root.empty() || cache_key.empty() || !shm.get()) return;
        betteram::core::StateStore st;
        if (!st.open((data_root / "betteram.db").string())) return;
        const auto rec = st.get_track_analysis(cache_key);
        if (!rec) return;
        cached_track_a_analysis = rec;

        auto* s = shm.get();
        bool pushed = false;
        if (rec->bpm >= 40.0 && rec->bpm <= 240.0) {
            s->hint_bpm.store(static_cast<float>(rec->bpm), std::memory_order_relaxed);
            pushed = true;
        }
        if (rec->camelot_num >= 1 && rec->camelot_num <= 12 && !rec->camelot_letter.empty()) {
            const bool is_maj = (rec->camelot_letter[0] == 'B' || rec->camelot_letter[0] == 'b');
            s->hint_camelot_num.store(rec->camelot_num, std::memory_order_relaxed);
            s->hint_camelot_is_major.store(is_maj ? 1u : 0u, std::memory_order_relaxed);
            pushed = true;
        }
        if (pushed) {
            s->hint_generation.fetch_add(1u, std::memory_order_release);
        }
    }

    void maybe_save_track_analysis_cache() {
        if (track_cache_saved || data_root.empty() || cur_cache_key.empty() || !shm.get()) return;
        const auto* s = shm.get();
        const float bpm_conf = s->live_bpm_confidence.load(std::memory_order_relaxed);
        const float key_conf = s->live_key_confidence.load(std::memory_order_relaxed);
        if (bpm_conf < 0.28f && key_conf < 0.28f) return;

        const float bpm = s->live_bpm.load(std::memory_order_relaxed);
        const int cnum = s->live_camelot_num.load(std::memory_order_relaxed);
        const char clet = (s->live_camelot_is_major.load(std::memory_order_relaxed) != 0) ? 'B' : 'A';
        if (bpm < 40.0f || bpm > 240.0f) return;

        betteram::core::StateStore st;
        if (!st.open((data_root / "betteram.db").string())) return;

        betteram::core::TrackAnalysisRecord rec =
            st.get_track_analysis(cur_cache_key).value_or(betteram::core::TrackAnalysisRecord{});
        rec.track_key = cur_cache_key;
        if (bpm_conf >= 0.28f || rec.bpm < 40.0) {
            rec.bpm = static_cast<double>(bpm);
            rec.bpm_conf = static_cast<double>(bpm_conf);
        }
        if (key_conf >= 0.28f && cnum >= 1 && cnum <= 12) {
            rec.camelot_num = cnum;
            rec.camelot_letter = std::string(1u, clet);
            rec.key_conf = static_cast<double>(key_conf);
        }
        if (s->momentary_lufs > -60.0f && s->momentary_lufs < 0.0f && rec.avg_lufs <= -65.0) {
            rec.avg_lufs = static_cast<double>(s->momentary_lufs);
        }
        rec.updated_at = static_cast<std::int64_t>(std::time(nullptr));

        if (st.upsert_track_analysis(rec)) {
            cached_track_a_analysis = rec;
            track_cache_saved = true;
        }
    }

    void save_detected_outro_drop(double outro_drop_sec) {
        if (data_root.empty() || cur_cache_key.empty() || !std::isfinite(outro_drop_sec) || outro_drop_sec <= 30.0) {
            return;
        }
        betteram::core::StateStore st;
        if (!st.open((data_root / "betteram.db").string())) return;
        betteram::core::TrackAnalysisRecord rec =
            st.get_track_analysis(cur_cache_key).value_or(betteram::core::TrackAnalysisRecord{});
        rec.track_key = cur_cache_key;
        rec.outro_drop_sec = outro_drop_sec;
        rec.updated_at = static_cast<std::int64_t>(std::time(nullptr));
        if (st.upsert_track_analysis(rec)) {
            cached_track_a_analysis = rec;
        }
    }

    void sync_ios_automix_plan_to_shm(
        std::int64_t pos_ticks,
        std::int64_t end_ticks,
        bool am_on,
        std::chrono::steady_clock::time_point now) {
        auto* s = shm.get();
        if (!s) return;

        const bool native_active = (s->avcf_native_overlap_active.load(std::memory_order_acquire) != 0);
        const bool overlap_now =
            (s->avcf_overlap_in_progress.load(std::memory_order_acquire) != 0) ||
            (s->dual_wasapi_streams_active.load(std::memory_order_acquire) >= 2u);
        const std::uint32_t style_raw = s->automix_style.load(std::memory_order_relaxed);
        const bool skip_same_album = (s->automix_skip_same_album.load(std::memory_order_acquire) != 0u);
        const bool harmonic_key_lock = (s->automix_harmonic_key_lock.load(std::memory_order_acquire) != 0u);
        const bool spatial_handoff = (s->automix_spatial_handoff.load(std::memory_order_acquire) != 0u);
        const bool beat_quant_mix_now = (s->automix_beat_quantized_mix_now.load(std::memory_order_acquire) != 0u);

        // Smooth Track A's recent loudness & vocal presence when playing outside active overlap
        // so loudness_jump_db reflects Track A's true outro loudness!
        if (!overlap_now) {
            const float mom_lufs = s->momentary_lufs;
            if (std::isfinite(mom_lufs) && mom_lufs > -60.0f && mom_lufs < 0.0f) {
                if (track_a_recent_lufs <= -60.0) {
                    track_a_recent_lufs = static_cast<double>(mom_lufs);
                } else {
                    track_a_recent_lufs = track_a_recent_lufs * 0.90 + static_cast<double>(mom_lufs) * 0.10;
                }
            }
            const float live_voc = s->vocal_activity.load(std::memory_order_relaxed);
            if (std::isfinite(live_voc) && live_voc >= 0.0f && live_voc <= 1.0f) {
                track_a_recent_vocal = track_a_recent_vocal * 0.85 + static_cast<double>(live_voc) * 0.15;
            }
        }

        // Read live Track A BPM early so Track B lookahead can octave-resolve against it immediately
        const float live_bpm = s->live_bpm.load(std::memory_order_relaxed);
        const float live_bpm_conf = s->live_bpm_confidence.load(std::memory_order_relaxed);
        const float live_key_conf = s->live_key_confidence.load(std::memory_order_relaxed);
        const int live_cnum = s->live_camelot_num.load(std::memory_order_relaxed);
        const char live_clet = (s->live_camelot_is_major.load(std::memory_order_relaxed) != 0) ? 'B' : 'A';

        double track_a_bpm_ref = 0.0;
        if (live_bpm_conf >= 0.22f && live_bpm >= 40.0f && live_bpm <= 240.0f) {
            track_a_bpm_ref = static_cast<double>(live_bpm);
        } else if (cached_track_a_analysis && cached_track_a_analysis->bpm >= 40.0) {
            track_a_bpm_ref = cached_track_a_analysis->bpm;
        }

        // Read Up Next + Apple Asset Metadata published by AMPLibraryAgent's AVCFQueuePlayer hook
        const std::string un_title = read_shm_cstr(s->up_next_title);
        const std::string un_artist = read_shm_cstr(s->up_next_artist);
        const std::string un_album = read_shm_cstr(s->up_next_album);
        const std::string un_local_path = read_shm_cstr(s->track_b_local_path);
        const float un_dur = s->up_next_duration_sec.load(std::memory_order_relaxed);
        const std::uint32_t atmos_mode = s->automix_atmos_mode.load(std::memory_order_acquire);
        const bool track_a_atmos = (s->track_a_is_atmos.load(std::memory_order_relaxed) != 0u);
        const bool track_b_atmos = (s->track_b_is_atmos.load(std::memory_order_relaxed) != 0u);
        const double track_a_sc_lufs = static_cast<double>(s->track_a_soundcheck_lufs.load(std::memory_order_relaxed));
        const double track_b_sc_lufs = static_cast<double>(s->track_b_soundcheck_lufs.load(std::memory_order_relaxed));
        const double track_a_meta_bpm = static_cast<double>(s->track_a_meta_bpm.load(std::memory_order_relaxed));
        const double track_b_meta_bpm = static_cast<double>(s->track_b_meta_bpm.load(std::memory_order_relaxed));
        const std::uint32_t track_a_meta_trkn = s->track_a_meta_track_num.load(std::memory_order_relaxed);
        const std::uint32_t track_b_meta_trkn = s->track_b_meta_track_num.load(std::memory_order_relaxed);

        const std::string un_key = (!un_title.empty())
            ? betteram::core::make_track_analysis_key(un_title, un_artist)
            : std::string{};

        if (!un_key.empty()) {
            enqueue_up_next_lookahead(un_key, un_title, un_artist, un_local_path, track_a_bpm_ref);
        } else {
            last_enqueued_up_next_key.clear();
        }

        // Freeze plan updates for 15s after manual Mix Now so trigger_mix_now's
        // advanceTime / forwardPlaybackEndTime are never overwritten!
        if (now < mix_now_freeze_until) {
            return;
        }

        std::optional<betteram::core::TrackAnalysisRecord> track_b_rec;
        const std::uint64_t la_gen = lookahead_result_gen.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lock(lookahead_mu);
            if (!un_key.empty()) {
                if (cached_track_b_analysis && cached_track_b_analysis->track_key == un_key) {
                    track_b_rec = cached_track_b_analysis;
                } else if (const auto it = session_track_b_cache.find(un_key); it != session_track_b_cache.end()) {
                    track_b_rec = it->second;
                }
            }
        }

        // Build Track A profile (live DSP telemetry + Apple asset metadata + cached structural metadata)
        betteram::core::TrackMixProfile prof_a{};
        prof_a.title = cur_title;
        prof_a.artist = cur_artist;
        prof_a.album = cur_album;
        prof_a.track_number = (cur_track_number > 0u) ? cur_track_number : track_a_meta_trkn;
        prof_a.duration_sec = (end_ticks > 0) ? (static_cast<double>(end_ticks) / 10'000'000.0) : 0.0;

        if (live_bpm_conf >= 0.22f && live_bpm >= 40.0f && live_bpm <= 240.0f) {
            prof_a.bpm = static_cast<double>(live_bpm);
            prof_a.bpm_conf = static_cast<double>(live_bpm_conf);
        } else if (cached_track_a_analysis && cached_track_a_analysis->bpm >= 40.0) {
            prof_a.bpm = cached_track_a_analysis->bpm;
            prof_a.bpm_conf = cached_track_a_analysis->bpm_conf;
        } else if (track_a_meta_bpm >= 45.0 && track_a_meta_bpm <= 220.0) {
            prof_a.bpm = track_a_meta_bpm;
            prof_a.bpm_conf = 0.72;
        }

        if (live_key_conf >= 0.25f && live_cnum >= 1 && live_cnum <= 12) {
            prof_a.camelot_num = live_cnum;
            prof_a.camelot_letter = live_clet;
            prof_a.key_conf = static_cast<double>(live_key_conf);
        } else if (cached_track_a_analysis &&
                   cached_track_a_analysis->camelot_num >= 1 &&
                   cached_track_a_analysis->camelot_num <= 12 &&
                   !cached_track_a_analysis->camelot_letter.empty()) {
            prof_a.camelot_num = cached_track_a_analysis->camelot_num;
            prof_a.camelot_letter = cached_track_a_analysis->camelot_letter[0];
            prof_a.key_conf = cached_track_a_analysis->key_conf;
        }

        prof_a.rolling_energy_rms = static_cast<double>(s->rolling_energy_rms.load(std::memory_order_relaxed));
        prof_a.short_energy_rms = static_cast<double>(s->short_energy_rms.load(std::memory_order_relaxed));
        prof_a.outro_vocal_presence = std::clamp(track_a_recent_vocal, 0.0, 1.0);
        if (cached_track_a_analysis) {
            prof_a.outro_drop_sec = cached_track_a_analysis->outro_drop_sec;
            prof_a.first_beat_sec = cached_track_a_analysis->first_beat_sec;
            if (cached_track_a_analysis->avg_lufs > -60.0) {
                prof_a.avg_lufs = cached_track_a_analysis->avg_lufs;
            }
        }
        // Apple's exact Sound Check (iTunNORM) LUFS overrides uncalibrated defaults immediately!
        if (track_a_sc_lufs > -55.0 && track_a_sc_lufs < -1.0) {
            prof_a.avg_lufs = track_a_sc_lufs;
        }
        if (track_a_recent_lufs > -60.0) {
            prof_a.outro_lufs = track_a_recent_lufs;
        } else if (track_a_sc_lufs > -55.0 && track_a_sc_lufs < -1.0) {
            prof_a.outro_lufs = track_a_sc_lufs;
        }

        // Build Track B profile (Up Next metadata + Apple asset metadata + lookahead/SQLite analysis)
        betteram::core::TrackMixProfile prof_b{};
        prof_b.title = un_title;
        prof_b.artist = un_artist;
        prof_b.album = un_album;
        prof_b.track_number = track_b_meta_trkn;
        prof_b.duration_sec = (un_dur > 0.0f) ? static_cast<double>(un_dur) : 0.0;
        if (track_b_rec) {
            prof_b.bpm = resolve_bpm_octave(track_b_rec->bpm, prof_a.bpm);
            prof_b.bpm_conf = track_b_rec->bpm_conf;
            prof_b.camelot_num = track_b_rec->camelot_num;
            if (!track_b_rec->camelot_letter.empty()) {
                prof_b.camelot_letter = track_b_rec->camelot_letter[0];
            }
            prof_b.key_conf = track_b_rec->key_conf;
            prof_b.intro_silence_sec = track_b_rec->intro_silence_sec;
            prof_b.first_beat_sec = track_b_rec->first_beat_sec;
            if (track_b_rec->avg_lufs > -60.0) {
                prof_b.avg_lufs = track_b_rec->avg_lufs;
            }
            if (track_b_rec->intro_lufs > -60.0) {
                prof_b.intro_lufs = track_b_rec->intro_lufs;
            }
            prof_b.intro_vocal_presence = std::clamp(track_b_rec->intro_vocal_presence, 0.0, 1.0);
        }
        if (prof_b.bpm < 40.0 && track_b_meta_bpm >= 45.0 && track_b_meta_bpm <= 220.0) {
            prof_b.bpm = resolve_bpm_octave(track_b_meta_bpm, prof_a.bpm);
            prof_b.bpm_conf = 0.72;
        }
        if (track_b_sc_lufs > -55.0 && track_b_sc_lufs < -1.0) {
            prof_b.avg_lufs = track_b_sc_lufs;
            if (prof_b.intro_lufs <= -60.0) {
                prof_b.intro_lufs = track_b_sc_lufs;
            }
        }

        betteram::core::AutoMixPlannerOptions plan_opts{};
        plan_opts.skip_same_album = skip_same_album;
        plan_opts.harmonic_key_lock = harmonic_key_lock;
        plan_opts.allow_creative_archetypes = true;

        const auto plan = betteram::core::plan_ios_automix(
            prof_a, prof_b, map_dual_deck_style(style_raw), plan_opts);

        // Same-Album Gapless Protection & Dolby Atmos Skip Policy
        const bool same_album_skip =
            skip_same_album && is_same_album_continuity(cur_album, un_album);
        const bool atmos_skip = (atmos_mode == 2u) && (track_a_atmos || track_b_atmos);
        const bool effective_gapless =
            same_album_skip || atmos_skip || !plan.enable_overlap ||
            (plan.archetype == betteram::core::DualDeckArchetype::GaplessAlbumLock);
        same_album_gapless_active = am_on && same_album_skip;
        atmos_skip_active = am_on && atmos_skip;

        // Smooth Atmos <-> Stereo & SoundCheck loudness compensation
        const double sc_or_avg_a = (track_a_sc_lufs > -55.0) ? track_a_sc_lufs : prof_a.avg_lufs;
        const double sc_or_avg_b = (track_b_sc_lufs > -55.0) ? track_b_sc_lufs : prof_b.avg_lufs;
        const float atmos_trim_db = (am_on && !effective_gapless)
            ? compute_atmos_transition_trim_db(track_a_atmos, track_b_atmos, sc_or_avg_a, sc_or_avg_b)
            : 0.0f;
        s->avcf_atmos_gain_trim_db.store(atmos_trim_db, std::memory_order_relaxed);

        const float req_adv = (am_on && !effective_gapless)
            ? static_cast<float>(std::clamp(plan.advance_time_sec, 0.0, 24.0))
            : 0.0f;
        float req_cue = (am_on && !effective_gapless)
            ? static_cast<float>(std::clamp(plan.track_b_cue_in_sec, 0.0, 8.0))
            : 0.0f;
        if (betteram::core::has_playback_effect(resolve_active_effects_mask(), betteram::core::PlaybackEffectId::SmartIntroSkip) &&
            track_b_rec.has_value() && track_b_rec->intro_silence_sec >= 1.2) {
            const float intro_cue = static_cast<float>(std::clamp(track_b_rec->intro_silence_sec - 0.15, 0.0, 8.0));
            req_cue = std::max(req_cue, intro_cue);
        }
        const float req_ratio = (am_on && !effective_gapless)
            ? static_cast<float>(std::clamp(plan.tempo_ramp_target_ratio, 0.92, 1.08))
            : 1.0f;
        const auto resolved_tap_arch = (am_on && !effective_gapless)
            ? plan.tap_archetype
            : betteram::core::TapTransitionArchetype::PassThrough;
        const std::uint32_t req_arch_u32 = static_cast<std::uint32_t>(resolved_tap_arch);
        const float req_pitch_st = (am_on && !effective_gapless && harmonic_key_lock)
            ? static_cast<float>(std::clamp(plan.semitone_nudge, -1.0, 1.0))
            : 0.0f;

        const double track_a_outro_lufs = (prof_a.outro_lufs < -1.0) ? prof_a.outro_lufs : prof_a.avg_lufs;
        const double track_b_intro_lufs = (prof_b.intro_lufs < -1.0) ? prof_b.intro_lufs : prof_b.avg_lufs;
        const float loudness_jump_db = (track_b_rec.has_value())
            ? compute_loudness_jump_db(track_b_intro_lufs, track_a_outro_lufs)
            : static_cast<float>(std::clamp(plan.loudness_jump_db, -24.0, 24.0));
        const float beat_period_sec = static_cast<float>(std::clamp(plan.beat_period_sec, 0.25, 1.25));
        const float bass_swap_pt = static_cast<float>(std::clamp(plan.bass_swap_point, 0.35, 0.65));
        const float vocal_carve_db = static_cast<float>(std::clamp(plan.vocal_carve_depth_db, -12.0, 0.0));

        // Always keep UI-only Up Next & planned transition badges fresh without rebuilding AudioMix.
        const float up_bpm = (prof_b.bpm >= 40.0 && prof_b.bpm <= 240.0)
            ? static_cast<float>(prof_b.bpm)
            : 0.0f;
        s->up_next_bpm.store(up_bpm, std::memory_order_relaxed);

        const std::string key_a_short = format_camelot_short(prof_a.camelot_num, prof_a.camelot_letter);
        const std::string key_b_short = format_camelot_short(prof_b.camelot_num, prof_b.camelot_letter);
        copy_cstr(s->up_next_key_label, sizeof(s->up_next_key_label), key_b_short.c_str());
        copy_cstr(s->up_next_harmonic_label, sizeof(s->up_next_harmonic_label),
                  same_album_skip ? "Album Gapless" : harmonic_badge_label(plan.harmonic, plan.archetype));
        copy_cstr(s->planned_archetype_label, sizeof(s->planned_archetype_label),
                  same_album_skip ? "Gapless Album Continuity" : betteram::core::dual_deck_archetype_label(plan.archetype));
        s->planned_advance_sec.store(
            !effective_gapless ? static_cast<float>(plan.advance_time_sec) : 0.0f,
            std::memory_order_relaxed);

        const double badge_bpm = (prof_b.bpm >= 40.0) ? prof_b.bpm : prof_a.bpm;
        std::string mix_badge = atmos_skip
            ? std::string("Atmos Native (Skipped)")
            : format_live_mix_badge(
                  short_archetype_badge(resolved_tap_arch),
                  badge_bpm,
                  key_a_short,
                  key_b_short,
                  same_album_skip);
        if (!atmos_skip && (track_a_atmos || track_b_atmos)) {
            if (track_a_atmos && track_b_atmos) {
                mix_badge += " \xE2\x80\xA2 Atmos";
            } else if (track_a_atmos) {
                mix_badge += " \xE2\x80\xA2 Atmos\xE2\x86\x92" "Stereo";
            } else {
                mix_badge += " \xE2\x80\xA2 Stereo\xE2\x86\x92" "Atmos";
            }
        }
        copy_cstr(s->live_mix_badge, sizeof(s->live_mix_badge), mix_badge.c_str());
        if (atmos_skip_active && !overlap_now) {
            copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Atmos Native (Skipped)");
        } else if (same_album_gapless_active && !overlap_now) {
            copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Gapless Album Continuity");
        }

        // Publish lightweight in-memory JIT AutoMix plan (zero AVFoundationCF calls until adv_ts - 0.90s!):
        //  - When AutoMix is OFF: only publish a single clear when toggled ON -> OFF.
        //  - When AutoMix is ON : publish as soon as settled or Track A+B are known, and immediately
        //    refresh the in-memory JIT target whenever Up Next changes (Shuffle), Track B lookahead
        //    completes, or any style/toggle/Atmos state changes!
        const std::uint32_t atmos_pair_bits = (track_a_atmos ? 1u : 0u) | (track_b_atmos ? 2u : 0u);
        const bool toggled_off = !am_on && last_published_am_on;
        const bool toggled_on = am_on && !last_published_am_on;
        const bool style_changed = has_published_plan && (style_raw != last_published_style);
        const bool toggles_changed = has_published_plan &&
            (skip_same_album != last_published_skip_same_album ||
             harmonic_key_lock != last_published_harmonic_key_lock ||
             spatial_handoff != last_published_spatial_handoff ||
             beat_quant_mix_now != last_published_beat_quantized ||
             atmos_mode != last_published_atmos_mode ||
             atmos_pair_bits != last_published_atmos_pair);
        const bool track_changed_key = (!cur_cache_key.empty() && cur_cache_key != last_published_track_a_key);
        const bool up_next_changed = (!un_key.empty() && un_key != last_published_track_b_key);
        const bool lookahead_completed = (la_gen != last_published_lookahead_gen) && track_b_rec.has_value();
        const bool native_just_activated = native_active && !last_published_native_active;

        if (!am_on) {
            if (!toggled_off) {
                last_published_native_active = native_active;
                last_published_style = style_raw;
                return;
            }
            plan_locked_for_track = false;
        } else {
            if (track_changed_key) {
                plan_locked_for_track = false;
            }
            const double cur_sec = (pos_ticks >= 0) ? (static_cast<double>(pos_ticks) / 10'000'000.0) : 0.0;
            const double end_sec = (end_ticks > 0) ? (static_cast<double>(end_ticks) / 10'000'000.0) : 0.0;
            const double rem_sec = (end_sec > 0.0 && end_sec >= cur_sec) ? (end_sec - cur_sec) : -1.0;
            const bool both_ready = (prof_a.bpm >= 40.0) && track_b_rec.has_value();
            const bool settled_or_short = (cur_sec >= 8.0) || (rem_sec >= 0.0 && rem_sec <= 35.0) || both_ready;

            if (plan_locked_for_track) {
                if (!toggled_on && !style_changed && !toggles_changed && !native_just_activated &&
                    !up_next_changed && !lookahead_completed) {
                    return;
                }
            } else {
                if (!settled_or_short && !style_changed && !toggles_changed) {
                    return;
                }
            }
        }

        s->avcf_requested_advance_sec.store(req_adv, std::memory_order_relaxed);
        s->avcf_requested_cue_in_sec.store(req_cue, std::memory_order_relaxed);
        s->avcf_requested_tempo_ratio.store(req_ratio, std::memory_order_relaxed);
        s->avcf_transition_archetype.store(req_arch_u32, std::memory_order_relaxed);
        s->avcf_source_bpm.store(static_cast<float>(prof_a.bpm), std::memory_order_relaxed);
        s->avcf_target_bpm.store(static_cast<float>(prof_b.bpm), std::memory_order_relaxed);
        s->avcf_pitch_semitones.store(req_pitch_st, std::memory_order_relaxed);
        s->avcf_loudness_jump_db.store(loudness_jump_db, std::memory_order_relaxed);
        s->avcf_beat_period_sec.store(beat_period_sec, std::memory_order_relaxed);
        s->avcf_bass_swap_point.store(bass_swap_pt, std::memory_order_relaxed);
        s->avcf_vocal_carve_depth_db.store(vocal_carve_db, std::memory_order_relaxed);
        s->avcf_plan_gen.fetch_add(1u, std::memory_order_release);

        has_published_plan = true;
        plan_locked_for_track = am_on;
        last_published_am_on = am_on;
        last_published_native_active = native_active;
        last_published_style = style_raw;
        last_published_archetype = plan.archetype;
        last_published_tap_archetype = req_arch_u32;
        last_published_skip_same_album = skip_same_album;
        last_published_harmonic_key_lock = harmonic_key_lock;
        last_published_spatial_handoff = spatial_handoff;
        last_published_beat_quantized = beat_quant_mix_now;
        last_published_atmos_mode = atmos_mode;
        last_published_atmos_pair = atmos_pair_bits;
        last_published_track_a_key = cur_cache_key;
        last_published_track_b_key = un_key;
        last_published_lookahead_gen = la_gen;
        last_published_advance_sec = req_adv;
        last_published_cue_in_sec = req_cue;
        last_plan_publish_at = now;
    }

    void set_live_fade(float target_gain, const char* status_text = nullptr) {
        if (auto* s = shm.get()) {
            s->live_fade_gain_target.store(std::clamp(target_gain, 0.0f, 1.0f), std::memory_order_release);
            if (status_text) {
                copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), status_text);
            }
        }
    }

    bool is_windows_muted() {
        if (!enumerator) {
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
                return false;
            }
        }
        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) || !device) return false;
        ComPtr<IAudioEndpointVolume> ep_vol;
        if (SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(ep_vol.GetAddressOf()))) && ep_vol) {
            BOOL muted = FALSE;
            if (SUCCEEDED(ep_vol->GetMute(&muted)) && muted) return true;
        }
        return false;
    }

    // Zero-lag PCM peak check: reads directly from AMPLibraryAgent.exe shared memory first!
    // Falls back to Windows WASAPI session peak meter if AMPLibraryAgent isn't attached.
    float query_live_audio_peak() {
        if (auto* s = shm.get(); s && s->engine_attached.load(std::memory_order_acquire) != 0) {
            if (is_windows_muted()) return 1.0f;
            const std::uint64_t now_ms = GetTickCount64();
            const std::uint64_t last_ms = s->last_audio_tick_ms.load(std::memory_order_acquire);
            if (last_ms == 0 || now_ms < last_ms || (now_ms - last_ms) > 120u) {
                return 0.0f; // Zero non-silent WASAPI buffers written in last 120 ms!
            }
            return std::max(s->pre_peak_l, s->pre_peak_r);
        }

        // Fallback: external Windows WASAPI session meter
        if (!enumerator) {
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
                return -1.0f;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (cached_am_pids.empty() ||
            std::chrono::duration_cast<std::chrono::seconds>(now - last_pid_refresh).count() >= 5) {
            cached_am_pids = find_apple_music_pids();
            last_pid_refresh = now;
        }
        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) || !device) return -1.0f;
        ComPtr<IAudioSessionManager2> mgr;
        if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) return -1.0f;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(mgr->GetSessionEnumerator(&sessions)) || !sessions) return -1.0f;
        int count = 0;
        if (FAILED(sessions->GetCount(&count)) || count <= 0) return -1.0f;

        bool found = false;
        float max_peak = 0.0f;
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> ctrl;
            if (FAILED(sessions->GetSession(i, &ctrl)) || !ctrl) continue;
            ComPtr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) continue;
            DWORD pid = 0;
            ctrl2->GetProcessId(&pid);
            bool is_am = cached_am_pids.contains(pid);
            if (!is_am) {
                LPWSTR sid = nullptr;
                if (SUCCEEDED(ctrl2->GetSessionIdentifier(&sid)) && sid) {
                    is_am = contains_icase(sid, L"AppleMusic") || contains_icase(sid, L"AMPLibraryAgent");
                    CoTaskMemFree(sid);
                }
            }
            if (!is_am) continue;

            ComPtr<ISimpleAudioVolume> vol;
            if (SUCCEEDED(ctrl.As(&vol)) && vol) {
                BOOL muted = FALSE;
                float master = 1.0f;
                if (SUCCEEDED(vol->GetMute(&muted)) && muted) return 1.0f;
                if (SUCCEEDED(vol->GetMasterVolume(&master)) && master < 0.01f) return 1.0f;
            }
            ComPtr<IAudioMeterInformation> meter;
            if (SUCCEEDED(ctrl.As(&meter)) && meter) {
                float p = 0.0f;
                if (SUCCEEDED(meter->GetPeakValue(&p))) {
                    found = true;
                    max_peak = std::max(max_peak, p);
                }
            }
        }
        return found ? max_peak : (is_windows_muted() ? 1.0f : 0.0f);
    }

    void ensure_smtc_session() {
        const auto now = std::chrono::steady_clock::now();
        if (!smtc_mgr) {
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_smtc_retry).count() < 1000) {
                return;
            }
            last_smtc_retry = now;
            try {
                smtc_mgr = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
            } catch (...) {
                smtc_mgr = nullptr;
            }
        }
        if (!smtc_mgr) return;

        auto session = find_apple_music_smtc_session(smtc_mgr);
        if (!session) {
            hooked_session = nullptr;
            return;
        }

        if (!hooked_session || hooked_session != session) {
            if (hooked_session) {
                try {
                    hooked_session.PlaybackInfoChanged(tok_playback);
                    hooked_session.MediaPropertiesChanged(tok_media);
                } catch (...) {}
            }
            hooked_session = session;
            try {
                tok_playback = hooked_session.PlaybackInfoChanged([this](auto const&, auto const&) {
                    smtc_event_hint.store(true, std::memory_order_release);
                });
                tok_media = hooked_session.MediaPropertiesChanged([this](auto const&, auto const&) {
                    smtc_event_hint.store(true, std::memory_order_release);
                });
            } catch (...) {}
        }
    }

    void reset_for_new_start(
        const std::string& display_key,
        const std::string& cache_key,
        std::int64_t pos_ticks,
        std::chrono::steady_clock::time_point now) {
        const bool was_track_change = (!last_track_key.empty() && !display_key.empty() && display_key != last_track_key);
        const bool first_track = last_track_key.empty();
        const bool resumed_after_long_pause =
            (paused_since.time_since_epoch().count() > 0) &&
            (std::chrono::duration_cast<std::chrono::milliseconds>(now - paused_since).count() >= 3000);
        last_track_key = display_key;
        cur_cache_key = cache_key;
        track_cache_saved = false;
        started_from_beginning = (pos_ticks < 25'000'000LL);
        start_pos_ticks = started_from_beginning ? 0LL : pos_ticks;
        // Only arm silent-start detection on a real track change or fresh resume after a long pause
        // (never re-arm on brief SMTC buffering/paused flickers or backward timeline jitter mid-song!).
        if (was_track_change || first_track || resumed_after_long_pause) {
            confirmed_audible = false;
            attempts_on_track = 0;
            tracking_silence = false;
            track_started_at = now;
            track_started_tick_ms = GetTickCount64();
        }
        automix_prebloom_started = false;
        automix_skipped_this_track = false;
        tracking_outro_condition = false;
        tracking_outro_silence = false;
        skit_skipped_this_track = false;
        intro_skip_hops_this_track = 0;
        tracking_intro_silence = false;
        pending_track_change_for_timers = was_track_change;
        last_smart_outro_tick = now;

        // Arm 1.2s soft fade-in on track start when FadeInStarts is enabled (never fighting active native overlap).
        const bool native_ov = shm.get() && (
            shm.get()->avcf_overlap_in_progress.load(std::memory_order_acquire) != 0 ||
            shm.get()->dual_wasapi_streams_active.load(std::memory_order_acquire) >= 2u);
        const bool fade_in_on = betteram::core::has_playback_effect(
            resolve_active_effects_mask(), betteram::core::PlaybackEffectId::FadeInStarts);
        if (fade_in_on && started_from_beginning && !native_ov) {
            fade_in_active = true;
            fade_in_started_at = now;
            set_live_fade(0.05f);
        } else {
            fade_in_active = false;
        }
        if (was_track_change) {
            has_published_plan = false;
            plan_locked_for_track = false;
            same_album_gapless_active = false;
            track_a_recent_lufs = -70.0;
            track_a_recent_vocal = 0.0;
            smart_outro_detector.reset();
            mix_now_freeze_until = {};
        } else if (pos_ticks < 25'000'000LL) {
            smart_outro_detector.reset();
        } else {
            // Seeking backwards mid-song: keep learned body reference, reset hold timers so early outro can re-arm
            smart_outro_detector.silence_hold_sec = 0.0;
            smart_outro_detector.fade_hold_sec = 0.0;
            smart_outro_detector.instr_hold_sec = 0.0;
            smart_outro_detector.triggered_this_track = false;
        }

        // Immediately seed AMPLibraryAgent with cached BPM & Camelot key from track_analysis table!
        load_cached_track_hint(cache_key);

        if (waiting_for_track_b && was_track_change) {
            waiting_for_track_b = false;
            if (auto* s = shm.get()) {
                s->automix_track_b_ready_gen.fetch_add(1u, std::memory_order_release);
                copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Smart DJ Overlap Active...");
            }
            log("Track B arrived ('" + display_key + "') — fallback DJ blend engaged!");
        }
    }

    void start_prebloom_now(std::chrono::steady_clock::time_point now, const std::string& reason) {
        if (automix_prebloom_started || automix_skipped_this_track) return;
        automix_prebloom_started = true;
        prebloom_started_at = now;
        if (auto* s = shm.get()) {
            s->automix_enabled.store(1u, std::memory_order_release);
            s->automix_prebloom_gen.fetch_add(1u, std::memory_order_release);
            copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Pre-Mix Reverb Bloom...");
        }
        log("AutoMix Pre-Mix Bloom started (" + reason + ") — fallback single-stream path.");
    }

    void trigger_dual_deck_dj_mix(
        const wmc::GlobalSystemMediaTransportControlsSession& session,
        const std::string& reason) {
        automix_prebloom_started = false;
        automix_skipped_this_track = true;
        waiting_for_track_b = true;
        float live_bpm = 120.0f;
        float blend_sec = 6.5f;
        if (auto* s = shm.get()) {
            live_bpm = s->live_bpm.load(std::memory_order_relaxed);
            blend_sec = s->automix_blend_seconds.load(std::memory_order_relaxed);
            s->automix_enabled.store(1u, std::memory_order_release);
            s->automix_trigger_gen.fetch_add(1u, std::memory_order_release);
            copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Holding Tail -> Cueing Track B...");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(45));
        try {
            const bool ok = session.TrySkipNextAsync().get();
            automix_count.fetch_add(1u, std::memory_order_relaxed);
            log("Fallback DJ AutoMix handoff (" + reason + ", ~" +
                std::to_string(static_cast<int>(std::lround(live_bpm))) + " BPM, " +
                std::to_string(static_cast<int>(std::lround(blend_sec * 10.0f)) / 10) + "s blend) -> next track (" +
                std::string(ok ? "ok" : "rejected") + ").");
        } catch (...) {}
    }

    void tick_automix_and_playback_features(
        const wmc::GlobalSystemMediaTransportControlsSession& session,
        std::int64_t pos_ticks,
        std::int64_t end_ticks,
        float live_peak,
        std::chrono::steady_clock::time_point now) {
        const std::uint64_t mask = resolve_active_effects_mask();
        const bool stop_after_on = betteram::core::has_playback_effect(mask, betteram::core::PlaybackEffectId::StopAfterSong);
        const bool am_on = betteram::core::has_playback_effect(mask, betteram::core::PlaybackEffectId::Automix) && !stop_after_on;
        const bool skip_on = betteram::core::has_playback_effect(mask, betteram::core::PlaybackEffectId::SmartIntroSkip);
        const bool sleep20_on = betteram::core::has_playback_effect(mask, betteram::core::PlaybackEffectId::SleepFade);
        const bool sleep10_on = betteram::core::has_playback_effect(mask, betteram::core::PlaybackEffectId::QuickSleep10m);
        const bool focus_on = betteram::core::has_playback_effect(mask, betteram::core::PlaybackEffectId::FocusFlowTimer);
        const bool skip_skits_on = betteram::core::has_playback_effect(mask, betteram::core::PlaybackEffectId::SkipShortSkits);
        const bool fade_in_on = betteram::core::has_playback_effect(mask, betteram::core::PlaybackEffectId::FadeInStarts);
        const bool track_changed_this_tick = pending_track_change_for_timers;
        pending_track_change_for_timers = false;

        bool native_avcf_active = false;
        bool native_overlap_now = false;

        if (auto* s = shm.get()) {
            s->automix_enabled.store(am_on ? 1u : 0u, std::memory_order_release);
            native_avcf_active = (s->avcf_native_overlap_active.load(std::memory_order_acquire) != 0);
            native_overlap_now =
                (s->avcf_overlap_in_progress.load(std::memory_order_acquire) != 0) ||
                (s->dual_wasapi_streams_active.load(std::memory_order_acquire) >= 2u);

            // Continuously plan & sync iOS 26 dual-deck AutoMix parameters into SHM v5
            sync_ios_automix_plan_to_shm(pos_ticks, end_ticks, am_on, now);

            // Check if the user pressed "Mix Now" in the Advanced tab or Exchange!
            const std::uint64_t manual_gen = s->automix_manual_mix_gen.load(std::memory_order_acquire);
            if (manual_gen != last_seen_manual_mix_gen) {
                last_seen_manual_mix_gen = manual_gen;
                if (native_avcf_active) {
                    const float planned_adv = s->planned_advance_sec.load(std::memory_order_relaxed);
                    const float ui_blend = s->automix_blend_seconds.load(std::memory_order_relaxed);
                    const float mix_now_sec = (planned_adv >= 6.0f)
                        ? std::clamp(planned_adv, 6.0f, 12.0f)
                        : std::clamp(ui_blend, 5.0f, 12.0f);

                    // Compute beat-quantized Mix Now lead-in [0.25s..0.95s] snapped to Track A's next beat boundary
                    const bool beat_quant_on =
                        (s->automix_beat_quantized_mix_now.load(std::memory_order_acquire) != 0u);
                    const double cur_sec = (pos_ticks >= 0) ? (static_cast<double>(pos_ticks) / 10'000'000.0) : 0.0;
                    double bpm_a = static_cast<double>(s->live_bpm.load(std::memory_order_relaxed));
                    double bpm_a_conf = static_cast<double>(s->live_bpm_confidence.load(std::memory_order_relaxed));
                    double first_beat_a = 0.0;
                    if (cached_track_a_analysis) {
                        first_beat_a = cached_track_a_analysis->first_beat_sec;
                        if ((bpm_a_conf < 0.22 || bpm_a < 45.0 || bpm_a > 220.0) &&
                            cached_track_a_analysis->bpm >= 45.0 && cached_track_a_analysis->bpm <= 220.0) {
                            bpm_a = cached_track_a_analysis->bpm;
                            bpm_a_conf = std::max(0.5, cached_track_a_analysis->bpm_conf);
                        }
                    }
                    const float lead_sec = compute_beat_quantized_mix_now_lead_sec(
                        cur_sec, bpm_a, bpm_a_conf, first_beat_a, beat_quant_on);

                    // If current track was gapless-protected, manual Mix Now explicitly forces a musical blend!
                    std::uint32_t cur_arch = s->avcf_transition_archetype.load(std::memory_order_relaxed);
                    if (cur_arch == 0u) {
                        const std::uint32_t st_raw = s->automix_style.load(std::memory_order_relaxed);
                        switch (st_raw) {
                            case 1u: cur_arch = static_cast<std::uint32_t>(betteram::core::TapTransitionArchetype::BeatmatchBassSwap); break;
                            case 2u: cur_arch = static_cast<std::uint32_t>(betteram::core::TapTransitionArchetype::EchoOutThrow); break;
                            case 4u: cur_arch = static_cast<std::uint32_t>(betteram::core::TapTransitionArchetype::CrossoverSweep); break;
                            case 5u: cur_arch = static_cast<std::uint32_t>(betteram::core::TapTransitionArchetype::LoopRollDrop); break;
                            default: cur_arch = static_cast<std::uint32_t>(betteram::core::TapTransitionArchetype::SoftJoinBloom); break;
                        }
                        s->avcf_transition_archetype.store(cur_arch, std::memory_order_relaxed);
                    }
                    if (bpm_a >= 45.0 && bpm_a <= 220.0) {
                        s->avcf_source_bpm.store(static_cast<float>(bpm_a), std::memory_order_relaxed);
                        s->avcf_beat_period_sec.store(
                            static_cast<float>(std::clamp(60.0 / bpm_a, 0.25, 1.25)),
                            std::memory_order_relaxed);
                    }

                    mix_now_freeze_until = now + std::chrono::seconds(15);
                    s->avcf_mix_now_lead_sec.store(lead_sec, std::memory_order_relaxed);
                    s->avcf_requested_advance_sec.store(mix_now_sec, std::memory_order_relaxed);
                    s->avcf_mix_now_gen.fetch_add(1u, std::memory_order_release);
                    copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "BetterAM AutoMix Mixing...");
                    automix_count.fetch_add(1u, std::memory_order_relaxed);
                    std::ostringstream oss;
                    oss << "BetterAM AutoMix Mix Now triggered (" << std::fixed << std::setprecision(1)
                        << mix_now_sec << "s overlap, lead=" << std::setprecision(2) << lead_sec
                        << "s" << (beat_quant_on ? " beat-quantized" : "") << ", arch=" << cur_arch << ").";
                    log(oss.str());
                } else {
                    start_prebloom_now(now, "Manual Mix Now (Fallback)");
                    std::this_thread::sleep_for(std::chrono::milliseconds(850));
                    trigger_dual_deck_dj_mix(session, "Manual Mix Now (Fallback)");
                }
                return;
            }
        }

        // 1. Engine B Playback Automation Timers & One-Shots:
        //    - Stop After Current Song
        //    - Sleep Fade (20m) & Quick Nap (10m) with live countdown & DB auto-clear
        //    - Focus Flow Pomodoro (25m) with live countdown & DB auto-clear
        //    - Soft Track Fade-In (1.2s cosine ramp on track start)
        auto* shm_ptr = shm.get();
        std::string auto_status_text;

        // 1a. Stop After Current Song
        if (stop_after_on) {
            if (!stop_after_armed_state) {
                stop_after_armed_state = true;
                stop_after_track_key = last_track_key;
            } else if (track_changed_this_tick && !stop_after_track_key.empty() &&
                       !last_track_key.empty() && last_track_key != stop_after_track_key) {
                try {
                    static_cast<void>(session.TryPauseAsync().get());
                    static_cast<void>(session.TryChangePlaybackPositionAsync(0LL).get());
                } catch (...) {}
                stop_after_armed_state = false;
                stop_after_track_key.clear();
                if (shm_ptr) {
                    shm_ptr->stop_after_song_armed.store(0u, std::memory_order_release);
                    copy_cstr(shm_ptr->live_automation_status, sizeof(shm_ptr->live_automation_status), "Paused After Song");
                }
                clear_one_shot_effect(betteram::core::PlaybackEffectId::StopAfterSong, "stop-after-song");
                set_live_fade(1.0f);
                log("Stop After Current Song paused cleanly at start of '" + last_track_key + "'.");
                return;
            }
            if (shm_ptr) {
                shm_ptr->stop_after_song_armed.store(1u, std::memory_order_release);
            }
            auto_status_text = "Stop After Song Armed";
        } else {
            stop_after_armed_state = false;
            stop_after_track_key.clear();
            if (shm_ptr) {
                shm_ptr->stop_after_song_armed.store(0u, std::memory_order_release);
            }
        }

        // 1b. Sleep Fade (20:00) & Quick Nap (10:00)
        float sleep_fade_gain = 1.0f;
        const bool any_sleep_on = sleep20_on || sleep10_on;
        const bool want_quick_10m = sleep10_on && !sleep20_on;
        if (any_sleep_on && (!sleep_armed || sleep_is_quick_10m != want_quick_10m)) {
            sleep_armed = true;
            sleep_is_quick_10m = want_quick_10m;
            sleep_started_at = now;
        } else if (!any_sleep_on && sleep_armed) {
            sleep_armed = false;
        }
        if (sleep_armed) {
            const std::int64_t total_sec = sleep_is_quick_10m ? (10 * 60) : (20 * 60);
            constexpr double kSleepFadeSec = 25.0;
            const double elapsed_exact = std::chrono::duration<double>(now - sleep_started_at).count();
            const std::int64_t rem_s = std::max<std::int64_t>(0, total_sec - static_cast<std::int64_t>(elapsed_exact));
            if (shm_ptr) {
                shm_ptr->sleep_timer_remaining_sec.store(static_cast<std::int32_t>(rem_s), std::memory_order_release);
            }
            if (rem_s == 0 || (rem_s <= 45 && track_changed_this_tick)) {
                try { static_cast<void>(session.TryPauseAsync().get()); } catch (...) {}
                const bool was_quick = sleep_is_quick_10m;
                sleep_armed = false;
                if (shm_ptr) {
                    shm_ptr->sleep_timer_remaining_sec.store(-1, std::memory_order_release);
                    copy_cstr(shm_ptr->live_automation_status, sizeof(shm_ptr->live_automation_status), "Sleep Timer Paused");
                }
                clear_one_shot_effect(
                    was_quick ? betteram::core::PlaybackEffectId::QuickSleep10m : betteram::core::PlaybackEffectId::SleepFade,
                    was_quick ? "quick-sleep-10m" : "sleep-fade");
                set_live_fade(1.0f, "Sleep Timer Paused");
                log(std::string(was_quick ? "10m Quick Nap" : "20m Sleep Fade") + " timer paused playback cleanly.");
                return;
            }
            const double rem_exact = std::max(0.0, static_cast<double>(total_sec) - elapsed_exact);
            if (rem_exact <= kSleepFadeSec) {
                const double frac = std::clamp((kSleepFadeSec - rem_exact) / kSleepFadeSec, 0.0, 1.0);
                sleep_fade_gain = std::clamp(
                    static_cast<float>(0.5 * (1.0 + std::cos(std::numbers::pi_v<double> * frac))),
                    0.04f, 1.0f);
            }
            auto_status_text = std::string(sleep_is_quick_10m ? "Nap Timer: " : "Sleep Timer: ") + format_mm_ss(rem_s) + " left";
        } else if (shm_ptr) {
            shm_ptr->sleep_timer_remaining_sec.store(-1, std::memory_order_release);
        }

        // 1c. Focus Flow Pomodoro Timer (25:00 with 20s smooth fade-out)
        float focus_fade_gain = 1.0f;
        if (focus_on && !focus_armed) {
            focus_armed = true;
            focus_started_at = now;
        } else if (!focus_on && focus_armed) {
            focus_armed = false;
        }
        if (focus_armed) {
            constexpr std::int64_t kFocusTotalSec = 25 * 60;
            constexpr double kFocusFadeSec = 20.0;
            const double elapsed_exact = std::chrono::duration<double>(now - focus_started_at).count();
            const std::int64_t rem_s = std::max<std::int64_t>(0, kFocusTotalSec - static_cast<std::int64_t>(elapsed_exact));
            if (shm_ptr) {
                shm_ptr->focus_timer_remaining_sec.store(static_cast<std::int32_t>(rem_s), std::memory_order_release);
            }
            if (rem_s == 0) {
                try { static_cast<void>(session.TryPauseAsync().get()); } catch (...) {}
                focus_armed = false;
                if (shm_ptr) {
                    shm_ptr->focus_timer_remaining_sec.store(-1, std::memory_order_release);
                    copy_cstr(shm_ptr->live_automation_status, sizeof(shm_ptr->live_automation_status), "Focus Timer Complete");
                }
                clear_one_shot_effect(betteram::core::PlaybackEffectId::FocusFlowTimer, "focus-flow-timer");
                set_live_fade(1.0f, "Focus Timer Complete");
                log("25m Focus Flow Pomodoro timer paused playback cleanly.");
                return;
            }
            const double rem_exact = std::max(0.0, static_cast<double>(kFocusTotalSec) - elapsed_exact);
            if (rem_exact <= kFocusFadeSec) {
                const double frac = std::clamp((kFocusFadeSec - rem_exact) / kFocusFadeSec, 0.0, 1.0);
                focus_fade_gain = std::clamp(
                    static_cast<float>(0.5 * (1.0 + std::cos(std::numbers::pi_v<double> * frac))),
                    0.04f, 1.0f);
            }
            if (auto_status_text.empty()) {
                auto_status_text = "Focus Timer: " + format_mm_ss(rem_s) + " left";
            }
        } else if (shm_ptr) {
            shm_ptr->focus_timer_remaining_sec.store(-1, std::memory_order_release);
        }

        // 1d. Soft Track Fade-In (1.2s gentle cosine ramp on track start)
        float fade_in_gain = 1.0f;
        if (!fade_in_on) {
            fade_in_active = false;
        } else if (fade_in_active) {
            const double t = std::clamp(std::chrono::duration<double>(now - fade_in_started_at).count() / 1.2, 0.0, 1.0);
            fade_in_gain = static_cast<float>(0.05 + 0.95 * (0.5 - 0.5 * std::cos(std::numbers::pi_v<double> * t)));
            if (t >= 1.0) {
                fade_in_active = false;
                fade_in_gain = 1.0f;
            }
        }

        const float combined_fade = std::min({sleep_fade_gain, focus_fade_gain, fade_in_gain});
        set_live_fade(combined_fade);
        if (shm_ptr) {
            copy_cstr(shm_ptr->live_automation_status, sizeof(shm_ptr->live_automation_status), auto_status_text.c_str());
        }

        // 2. Live AutoMix status telemetry
        if (auto* s = shm.get()) {
            const auto phase = s->automix_phase.load(std::memory_order_relaxed);
            if (native_overlap_now) {
                copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Native Dual-Deck Overlap Active");
            } else if (phase == 0u) {
                if (am_on) {
                    if (native_avcf_active) {
                        if (atmos_skip_active) {
                            copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Atmos Native (Skipped)");
                        } else if (same_album_gapless_active) {
                            copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Gapless Album Continuity");
                        } else {
                            const float p_adv = s->planned_advance_sec.load(std::memory_order_relaxed);
                            std::ostringstream oss;
                            if (p_adv >= 1.0f) {
                                oss << "BetterAM AutoMix (" << std::fixed << std::setprecision(1) << p_adv << "s)";
                            } else {
                                oss << "Gapless Album Continuity";
                            }
                            copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), oss.str().c_str());
                        }
                    } else {
                        const int bpm = static_cast<int>(std::lround(s->live_bpm.load(std::memory_order_relaxed)));
                        const std::string ready = "AutoMix Ready (~" + std::to_string(bpm) + " BPM)";
                        copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), ready.c_str());
                    }
                } else {
                    copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Idle");
                }
            } else if (phase == 3u) {
                const int pct = static_cast<int>(std::lround(s->automix_progress.load(std::memory_order_relaxed) * 100.0f));
                const std::string st = "DJ Blending Deck A + B (" + std::to_string(pct) + "%)";
                copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), st.c_str());
            }
        }

        // Persist Song A's analyzed BPM & Camelot Key to track_analysis once >= 24s in
        if (!track_cache_saved && pos_ticks >= 240'000'000LL) {
            maybe_save_track_analysis_cache();
        }

        const auto wall_on_track_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - track_started_at).count();

        // 2a-1. Auto-Skip Short Skits / Interludes (< 45 seconds)
        if (skip_skits_on && !skit_skipped_this_track && !native_overlap_now &&
            end_ticks > 50'000'000LL && end_ticks < 450'000'000LL && wall_on_track_ms >= 600) {
            skit_skipped_this_track = true;
            try {
                static_cast<void>(session.TrySkipNextAsync().get());
                const int dur_s = static_cast<int>(end_ticks / 10'000'000LL);
                log("Auto-skipped short skit/interlude (" + std::to_string(dur_s) + "s): '" + last_track_key + "'.");
            } catch (...) {}
            return;
        }

        // 2a-2. Smart Intro Skip — Leading Silent Intro Skip (pos < 10s, gated so it never fights Silent-Start Fix)
        if (skip_on && !native_overlap_now && intro_skip_hops_this_track < 4 && now >= self_seek_ignore_until) {
            const double pos_sec = static_cast<double>(pos_ticks) / 10'000'000.0;
            const bool engine_ok = shm_ptr && (shm_ptr->engine_attached.load(std::memory_order_acquire) != 0);
            const bool wasapi_ok = engine_ok && (shm_ptr->wasapi_stream_active.load(std::memory_order_acquire) != 0);
            if (pos_sec < 10.0 && wall_on_track_ms >= 650 && attempts_on_track == 0 && wasapi_ok) {
                if (intro_skip_hops_this_track == 0 && cached_track_a_analysis &&
                    cached_track_a_analysis->intro_silence_sec > 1.2 &&
                    pos_sec < (cached_track_a_analysis->intro_silence_sec - 0.35)) {
                    const double target_sec = std::max(0.0, cached_track_a_analysis->intro_silence_sec - 0.15);
                    const std::int64_t target_ticks = static_cast<std::int64_t>(target_sec * 10'000'000.0);
                    if (end_ticks <= 0 || target_ticks < (end_ticks - 50'000'000LL)) {
                        intro_skip_hops_this_track = 4;
                        tracking_intro_silence = false;
                        self_seek_ignore_until = now + std::chrono::milliseconds(1800);
                        try {
                            static_cast<void>(session.TryChangePlaybackPositionAsync(target_ticks).get());
                            log("Smart Intro Skip jumped to " + std::to_string(static_cast<int>(target_sec * 10.0) / 10.0) +
                                "s (cached intro silence) on '" + last_track_key + "'.");
                        } catch (...) {}
                    }
                } else if (live_peak >= 0.0f && live_peak < 0.004f) {
                    if (!tracking_intro_silence) {
                        tracking_intro_silence = true;
                        intro_silence_since = now;
                    } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - intro_silence_since).count() >= 1000) {
                        const std::int64_t target_ticks = pos_ticks + 15'000'000LL; // +1.5s hop
                        tracking_intro_silence = false;
                        ++intro_skip_hops_this_track;
                        if (end_ticks <= 0 || target_ticks < (end_ticks - 50'000'000LL)) {
                            self_seek_ignore_until = now + std::chrono::milliseconds(1500);
                            try {
                                static_cast<void>(session.TryChangePlaybackPositionAsync(target_ticks).get());
                                log("Smart Intro Skip jumped +1.5s past silent intro on '" + last_track_key + "'.");
                            } catch (...) {}
                        }
                    }
                } else if (live_peak >= 0.006f) {
                    tracking_intro_silence = false;
                    intro_skip_hops_this_track = 4; // Music is audible; stop intro-skipping this track
                }
            }
        }

        if (!am_on && !skip_on) {
            return;
        }

        const std::uint32_t cur_phase = shm.get() ? shm.get()->automix_phase.load(std::memory_order_relaxed) : 0u;
        if (wall_on_track_ms < 2000 || cur_phase >= 2u || end_ticks < 300'000'000LL || pos_ticks <= 80'000'000LL) {
            return;
        }

        const double rem_sec = static_cast<double>(end_ticks - pos_ticks) / 10'000'000.0;

        // 2b. Native Smart Long-Outro Trim: battles 25s-60s+ silent, fading, or dragging instrumental outros
        // by firing a beat-quantized early native AutoMix (trims forwardPlaybackEndTime cleanly with zero glitches!).
        if (am_on && native_avcf_active && !native_overlap_now && !same_album_gapless_active &&
            !atmos_skip_active && now >= mix_now_freeze_until) {
            if (auto* s = shm.get()) {
                const bool smart_outro_on = (s->automix_smart_outro_trim.load(std::memory_order_acquire) != 0u);
                const double dt_s = (last_smart_outro_tick.time_since_epoch().count() > 0)
                    ? std::clamp(
                          std::chrono::duration<double>(now - last_smart_outro_tick).count(),
                          0.0, 0.50)
                    : 0.05;
                last_smart_outro_tick = now;

                const double cur_sec = static_cast<double>(pos_ticks) / 10'000'000.0;
                const double dur_sec = static_cast<double>(end_ticks) / 10'000'000.0;
                const float planned_adv = s->planned_advance_sec.load(std::memory_order_relaxed);
                const float ui_blend = s->automix_blend_seconds.load(std::memory_order_relaxed);
                const double blend_target = (planned_adv >= 6.0f)
                    ? static_cast<double>(std::clamp(planned_adv, 6.0f, 12.0f))
                    : static_cast<double>(std::clamp(ui_blend, 5.0f, 11.0f));
                const bool has_up_next = (s->up_next_title[0] != '\0');

                SmartOutroSample sample{};
                sample.cur_sec = cur_sec;
                sample.dur_sec = dur_sec;
                sample.planned_blend_sec = blend_target;
                sample.momentary_lufs = static_cast<double>(s->momentary_lufs);
                sample.short_rms = static_cast<double>(s->short_energy_rms.load(std::memory_order_relaxed));
                sample.rolling_rms = static_cast<double>(s->rolling_energy_rms.load(std::memory_order_relaxed));
                sample.vocal_activity = track_a_recent_vocal;
                sample.cached_outro_drop_sec = cached_track_a_analysis ? cached_track_a_analysis->outro_drop_sec : 0.0;
                sample.dt_sec = dt_s;
                sample.enabled = smart_outro_on;
                sample.gapless_protected = same_album_gapless_active;
                sample.has_up_next = has_up_next;

                const SmartOutroDecision dec = smart_outro_detector.update(sample);
                if (dec.trigger) {
                    const bool beat_quant_on =
                        (s->automix_beat_quantized_mix_now.load(std::memory_order_acquire) != 0u);
                    double bpm_a = static_cast<double>(s->live_bpm.load(std::memory_order_relaxed));
                    double bpm_a_conf = static_cast<double>(s->live_bpm_confidence.load(std::memory_order_relaxed));
                    double first_beat_a = cached_track_a_analysis ? cached_track_a_analysis->first_beat_sec : 0.0;
                    if (cached_track_a_analysis &&
                        (bpm_a_conf < 0.22 || bpm_a < 45.0 || bpm_a > 220.0) &&
                        cached_track_a_analysis->bpm >= 45.0 && cached_track_a_analysis->bpm <= 220.0) {
                        bpm_a = cached_track_a_analysis->bpm;
                        bpm_a_conf = std::max(0.5, cached_track_a_analysis->bpm_conf);
                    }
                    const float lead_sec = compute_beat_quantized_mix_now_lead_sec(
                        cur_sec, bpm_a, bpm_a_conf, first_beat_a, beat_quant_on);

                    const float early_blend = dec.force_soft_bloom
                        ? static_cast<float>(std::clamp(blend_target, 5.5, 8.0))
                        : static_cast<float>(std::clamp(blend_target, 6.5, 11.0));
                    if (dec.force_soft_bloom) {
                        s->avcf_transition_archetype.store(
                            static_cast<std::uint32_t>(betteram::core::TapTransitionArchetype::SoftJoinBloom),
                            std::memory_order_relaxed);
                    } else if (s->avcf_transition_archetype.load(std::memory_order_relaxed) == 0u) {
                        s->avcf_transition_archetype.store(
                            static_cast<std::uint32_t>(betteram::core::TapTransitionArchetype::BeatmatchBassSwap),
                            std::memory_order_relaxed);
                    }

                    if (dec.reason != SmartOutroReason::CachedOutroPoint && dec.detected_outro_sec > 30.0) {
                        save_detected_outro_drop(dec.detected_outro_sec);
                    }

                    mix_now_freeze_until = now + std::chrono::seconds(15);
                    s->avcf_mix_now_lead_sec.store(lead_sec, std::memory_order_relaxed);
                    s->avcf_requested_advance_sec.store(early_blend, std::memory_order_relaxed);
                    s->avcf_mix_now_gen.fetch_add(1u, std::memory_order_release);
                    copy_cstr(s->live_automix_status, sizeof(s->live_automix_status), "Smart Outro Trim Mixing...");
                    automix_count.fetch_add(1u, std::memory_order_relaxed);

                    const char* rlabel =
                        (dec.reason == SmartOutroReason::CachedOutroPoint) ? "cached outro point"
                      : (dec.reason == SmartOutroReason::DeadSilentTail) ? "dead/silent tail"
                      : (dec.reason == SmartOutroReason::QuietFadingOutro) ? "quiet fading outro"
                      : "long instrumental outro";
                    std::ostringstream oss;
                    oss << "Smart Outro Trim triggered (" << rlabel
                        << " at " << std::fixed << std::setprecision(1) << cur_sec << "s/" << dur_sec
                        << "s, saved ~" << std::max(0.0, rem_sec - early_blend) << "s, blend="
                        << early_blend << "s, lead=" << std::setprecision(2) << lead_sec << "s).";
                    log(oss.str());
                    return;
                }
            }
        }

        // 3. When Native AVCFQueuePlayer overlap is active, NEVER run legacy SMTC TrySkipNextAsync() loop skip!
        if (am_on && !native_avcf_active && !automix_skipped_this_track) {
            if (automix_prebloom_started) {
                const auto pb_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - prebloom_started_at).count();
                if (pb_ms >= 1600 || rem_sec <= 3.2) {
                    trigger_dual_deck_dj_mix(session, "Fallback Outro Bloom Handoff");
                }
                return;
            }

            float roll_rms = 0.0f;
            float short_rms = 0.0f;
            if (const auto* s = shm.get()) {
                roll_rms = s->rolling_energy_rms.load(std::memory_order_relaxed);
                short_rms = s->short_energy_rms.load(std::memory_order_relaxed);
            }
            const bool deep_fade_outro =
                (rem_sec <= 20.0 && rem_sec >= 5.0 &&
                 ((roll_rms > 0.05f && short_rms < roll_rms * 0.38f) ||
                  (live_peak >= 0.0f && live_peak < 0.045f)));
            const bool low_outro_now =
                deep_fade_outro ||
                (rem_sec <= 11.0 && rem_sec >= 4.5 &&
                 ((roll_rms > 0.05f && short_rms < roll_rms * 0.58f) ||
                  (live_peak >= 0.0f && live_peak < 0.065f)));

            bool sustained_outro = false;
            if (low_outro_now) {
                if (!tracking_outro_condition) {
                    tracking_outro_condition = true;
                    outro_condition_since = now;
                } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - outro_condition_since).count() >= 1100) {
                    sustained_outro = true;
                }
            } else {
                tracking_outro_condition = false;
            }

            if (rem_sec <= 7.5 || sustained_outro) {
                start_prebloom_now(now, sustained_outro ? "Sustained Natural Outro" : "Outro Cue (~7.5s left)");
                return;
            }
        }

        if (skip_on && !native_overlap_now && !automix_skipped_this_track && rem_sec <= 15.0 && rem_sec > 0.6) {
            if (live_peak >= 0.0f && live_peak < 0.0025f) {
                if (!tracking_outro_silence) {
                    tracking_outro_silence = true;
                    outro_silence_since = now;
                } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - outro_silence_since).count() >= 1500) {
                    automix_skipped_this_track = true;
                    tracking_outro_silence = false;
                    try {
                        static_cast<void>(session.TrySkipNextAsync().get());
                        log("Skipped silent outro tail on '" + last_track_key + "'.");
                    } catch (...) {}
                }
            } else {
                tracking_outro_silence = false;
            }
        }
    }

    void poll_once() {
        ensure_smtc_session();
        auto session = hooked_session;
        if (!session) {
            was_playing = false;
            tracking_silence = false;
            return;
        }

        try {
            const auto info = session.GetPlaybackInfo();
            if (!info) return;
            const bool is_playing =
                (info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);

            const auto now = std::chrono::steady_clock::now();
            if (!is_playing) {
                // Ignore the brief 90-140 ms pause inside our own SilentStartFix wakeup pulse so we never
                // reset attempts_on_track or trigger a duplicate track-start loop.
                if (now < self_seek_ignore_until) {
                    return;
                }
                if (was_playing) {
                    paused_since = now;
                }
                was_playing = false;
                tracking_silence = false;
                fade_in_active = false;
                if (!waiting_for_track_b) set_live_fade(1.0f);
                // Keep SHM timer telemetry clean if user toggled timers off while paused
                const std::uint64_t paused_mask = resolve_active_effects_mask();
                if (auto* s = shm.get()) {
                    if (!betteram::core::has_playback_effect(paused_mask, betteram::core::PlaybackEffectId::SleepFade) &&
                        !betteram::core::has_playback_effect(paused_mask, betteram::core::PlaybackEffectId::QuickSleep10m)) {
                        sleep_armed = false;
                        s->sleep_timer_remaining_sec.store(-1, std::memory_order_release);
                    }
                    if (!betteram::core::has_playback_effect(paused_mask, betteram::core::PlaybackEffectId::FocusFlowTimer)) {
                        focus_armed = false;
                        s->focus_timer_remaining_sec.store(-1, std::memory_order_release);
                    }
                    if (!betteram::core::has_playback_effect(paused_mask, betteram::core::PlaybackEffectId::StopAfterSong)) {
                        stop_after_armed_state = false;
                        s->stop_after_song_armed.store(0u, std::memory_order_release);
                    }
                }
                return;
            }

            const bool had_event = smtc_event_hint.exchange(false, std::memory_order_acq_rel);

            std::int64_t pos_ticks = 0;
            std::int64_t end_ticks = 0;
            try {
                if (auto tl = session.GetTimelineProperties()) {
                    pos_ticks = tl.Position().count();
                    end_ticks = tl.EndTime().count();
                }
            } catch (...) {}

            std::string display_key = last_track_key;
            std::string cache_key = cur_cache_key;
            if (!was_playing || had_event || !confirmed_audible || last_track_key.empty()) {
                try {
                    if (auto props = session.TryGetMediaPropertiesAsync().get()) {
                        const std::string title = wide_to_utf8(props.Title());
                        const std::string artist = wide_to_utf8(props.Artist());
                        const std::string album = wide_to_utf8(props.AlbumTitle());
                        const int trk = props.TrackNumber();
                        if (!title.empty()) {
                            cur_title = title;
                            cur_artist = artist;
                            cur_album = album;
                            cur_track_number = (trk > 0) ? static_cast<std::uint32_t>(trk) : 0u;
                            display_key = artist.empty() ? title : (title + " - " + artist);
                            cache_key = betteram::core::make_track_analysis_key(title, artist);
                        }
                    }
                } catch (...) {}
            }

            const bool in_self_seek_window = (now < self_seek_ignore_until);
            const bool just_started = !was_playing && !in_self_seek_window;
            const bool track_changed = (!display_key.empty() && display_key != last_track_key);
            const bool jumped_backward = (!in_self_seek_window && (pos_ticks + 2'000'000LL < last_pos_ticks));
            was_playing = true;
            last_pos_ticks = pos_ticks;

            if (just_started || track_changed || jumped_backward) {
                reset_for_new_start(display_key, cache_key, pos_ticks, now);
            }

            const float peak = query_live_audio_peak();

            // Run Native Dual-Deck AutoMix planner / Fallback / Intro-Skip / Sleep Timer
            tick_automix_and_playback_features(session, pos_ticks, end_ticks, peak, now);

            // Never fire SilentStartFix seeks during active native dual-deck overlap!
            if (const auto* s = shm.get()) {
                if (s->avcf_overlap_in_progress.load(std::memory_order_acquire) != 0 ||
                    s->dual_wasapi_streams_active.load(std::memory_order_acquire) >= 2u) {
                    tracking_silence = false;
                    return;
                }
            }

            // Single-Owner Rule: when AMPLibraryAgent.exe has both LiveAudioHook + AvcfOverlapController
            // attached, Layer 1 (preventive pre-play rate edge) + Layer 2 (in-process dual-point Tap vs
            // WASAPI oracle) own silent-start handling exclusively with 0 ms IPC lag and zero false cuts.
            if (const auto* s = shm.get();
                s && s->engine_attached.load(std::memory_order_acquire) != 0u &&
                s->avcf_native_overlap_active.load(std::memory_order_acquire) != 0u) {
                const std::uint32_t in_proc = s->in_process_silent_rescues.load(std::memory_order_relaxed);
                if (in_proc > last_seen_in_proc_rescues) {
                    rescued.fetch_add(in_proc - last_seen_in_proc_rescues, std::memory_order_relaxed);
                    last_seen_in_proc_rescues = in_proc;
                }
                return;
            }

            // --- Non-Attached Fallback WASAPI Silent-Start Audio Fix ---
            const bool mix_or_fade_active = fade_in_active || (shm.get() && (
                shm.get()->avcf_overlap_in_progress.load(std::memory_order_acquire) != 0u ||
                shm.get()->automix_phase.load(std::memory_order_acquire) != 0u));
            if (mix_or_fade_active || confirmed_audible || attempts_on_track >= 2) {
                return;
            }
            if (attempts_on_track >= 1 &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - last_attempt_at).count() < 1100) {
                return;
            }

            const auto since_start_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - track_started_at).count();
            if (since_start_ms > 12000) {
                confirmed_audible = true;
                return;
            }

            if (peak < 0.0f) return;
            if (peak >= 0.0003f) {
                confirmed_audible = true;
                tracking_silence = false;
                return;
            }

            const bool engine_attached = shm.get() && shm.get()->engine_attached.load(std::memory_order_acquire) != 0;
            const bool wasapi_running = engine_attached && (shm.get()->wasapi_stream_active.load(std::memory_order_acquire) != 0);
            const std::uint64_t now_tick_ms = GetTickCount64();
            const std::uint64_t wasapi_start_ms = engine_attached
                ? shm.get()->wasapi_start_tick_ms.load(std::memory_order_acquire)
                : 0u;
            const bool wasapi_started_recently =
                wasapi_running && wasapi_start_ms > 0u &&
                wasapi_start_ms >= track_started_tick_ms &&
                now_tick_ms >= wasapi_start_ms &&
                (now_tick_ms - wasapi_start_ms) >= 300u;

            // Use real-time CoreMedia hardware clock (0 ms lag) alongside Windows SMTC pos_ticks
            // (SMTC on Apple Music 1.1795+ lags up to 5.5s on cold track starts!).
            double hw_pos_s = 0.0;
            double hw_dur_s = 0.0;
            float hw_rate = 0.0f;
            const bool hw_clock_moving =
                engine_attached &&
                read_live_avcf_clock(shm.get(), hw_pos_s, hw_dur_s, hw_rate) &&
                hw_rate > 0.01f && hw_pos_s >= 0.15;

            const bool timeline_moving =
                (pos_ticks > 1'500'000LL) || hw_clock_moving || wasapi_started_recently;

            const bool uninitialized_wasapi_bug =
                engine_attached && !wasapi_running && timeline_moving && (since_start_ms >= 600);

            bool stuck_zero_pcm = false;
            if (wasapi_running && timeline_moving) {
                if (!tracking_silence) {
                    tracking_silence = true;
                    silent_since = now;
                } else {
                    const auto silent_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(now - silent_since).count();
                    if (silent_ms >= 750) {
                        stuck_zero_pcm = true;
                    }
                }
            } else if (!engine_attached && timeline_moving) {
                if (!tracking_silence) {
                    tracking_silence = true;
                    silent_since = now;
                } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - silent_since).count() >= 1150) {
                    stuck_zero_pcm = true;
                }
            }

            if (!uninitialized_wasapi_bug && !stuck_zero_pcm) {
                return;
            }

            ++attempts_on_track;
            last_attempt_at = now;
            tracking_silence = false;
            self_seek_ignore_until = now + std::chrono::milliseconds(2000);

            const std::int64_t restore_target = started_from_beginning ? 0LL : start_pos_ticks;
            const double restore_target_sec = static_cast<double>(restore_target) / 10'000'000.0;

            bool ok = false;
            const char* method = "smtc";
            const bool native_avcf_available =
                engine_attached && shm.get() &&
                (shm.get()->avcf_native_overlap_active.load(std::memory_order_acquire) != 0u);
            if (attempts_on_track == 1 && native_avcf_available) {
                // Attempt 1: Direct native CoreMedia wakeup inside AMPLibraryAgent.exe
                // (AVCFPlayerSetRate(0) -> 90ms flush -> AVCFPlayerItemSeekToTime(0) -> AVCFPlayerSetRate(1)).
                // Works reliably on Apple Music 1.1795+ where SMTC TryChangePlaybackPositionAsync is ignored!
                shm.get()->pending_seek_target_sec.store(static_cast<float>(restore_target_sec), std::memory_order_release);
                shm.get()->pending_action_code.store(101u, std::memory_order_release);
                shm.get()->pending_action_seq.fetch_add(1u, std::memory_order_release);
                ok = true;
                method = "avcf-native";
            } else {
                // Attempt 2 (or non-AVCF fallback): real SMTC Pause -> Seek(0) -> Play cycle.
                try {
                    static_cast<void>(session.TryPauseAsync().get());
                    std::this_thread::sleep_for(std::chrono::milliseconds(140));
                    static_cast<void>(session.TryChangePlaybackPositionAsync(restore_target).get());
                    std::this_thread::sleep_for(std::chrono::milliseconds(40));
                    ok = session.TryPlayAsync().get();
                } catch (...) {
                    ok = false;
                }
                method = "smtc-pause-play";
            }
            rescued.fetch_add(1u, std::memory_order_relaxed);
            log(std::string(uninitialized_wasapi_bug ? "Root-cause AUDCLNT_E_NOT_INITIALIZED wakeup at 0:00 on '"
                                                     : "Fast 0:00 wakeup on '") +
                (display_key.empty() ? "current track" : display_key) + "' (attempt=" +
                std::to_string(attempts_on_track) + ", via=" + method + ", " +
                std::to_string(since_start_ms) + " ms, wasapi_active=" + (wasapi_running ? "1" : "0") +
                ", " + (ok ? "ok" : "rejected") + ").");
        } catch (...) {
            hooked_session = nullptr;
        }
    }

    void thread_main() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        if (!data_root.empty()) {
            if (shm.open(data_root) && shm.get()) {
                load_automix_settings_to_shm();
                last_seen_manual_mix_gen = shm.get()->automix_manual_mix_gen.load(std::memory_order_acquire);
            }
        }
        while (running.load(std::memory_order_acquire)) {
            poll_once();
            const bool active_watch =
                was_playing && (!confirmed_audible || waiting_for_track_b);
            std::this_thread::sleep_for(std::chrono::milliseconds(active_watch ? 30 : 100));
        }
        set_live_fade(1.0f, "Idle");
        if (hooked_session) {
            try {
                hooked_session.PlaybackInfoChanged(tok_playback);
                hooked_session.MediaPropertiesChanged(tok_media);
            } catch (...) {}
            hooked_session = nullptr;
        }
        shm.close();
        enumerator.Reset();
    }
};

SilentStartFix::SilentStartFix(std::filesystem::path data_root, LogCallback on_log)
    : impl_(std::make_unique<Impl>()) {
    impl_->data_root = std::move(data_root);
    impl_->on_log = std::move(on_log);
}

SilentStartFix::~SilentStartFix() {
    stop();
}

void SilentStartFix::start() {
    if (impl_->running.exchange(true, std::memory_order_acq_rel)) return;
    {
        std::lock_guard<std::mutex> lock(impl_->lookahead_mu);
        impl_->lookahead_stop = false;
        impl_->lookahead_has_job = false;
    }
    impl_->lookahead_worker = std::thread([this]() { impl_->lookahead_thread_main(); });
    impl_->worker = std::thread([this]() { impl_->thread_main(); });
}

void SilentStartFix::stop() {
    if (!impl_->running.exchange(false, std::memory_order_acq_rel)) return;
    {
        std::lock_guard<std::mutex> lock(impl_->lookahead_mu);
        impl_->lookahead_stop = true;
    }
    impl_->lookahead_cv.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
    if (impl_->lookahead_worker.joinable()) impl_->lookahead_worker.join();
}

void SilentStartFix::set_enabled(bool enabled) noexcept {
    impl_->enabled.store(enabled, std::memory_order_release);
}

bool SilentStartFix::is_enabled() const noexcept {
    return impl_->enabled.load(std::memory_order_acquire);
}

void SilentStartFix::set_automix_enabled(bool enabled) noexcept {
    impl_->automix_enabled.store(enabled, std::memory_order_release);
}

void SilentStartFix::set_skip_intros_enabled(bool enabled) noexcept {
    impl_->skip_intros_enabled.store(enabled, std::memory_order_release);
}

void SilentStartFix::set_sleep_timer_enabled(bool enabled) noexcept {
    impl_->sleep_timer_enabled.store(enabled, std::memory_order_release);
}

void SilentStartFix::set_effects_mask(std::uint64_t mask) noexcept {
    impl_->effects_mask_prop.store(mask, std::memory_order_release);
    impl_->has_effects_mask_prop.store(true, std::memory_order_release);
}

std::uint32_t SilentStartFix::rescued_count() const noexcept {
    return impl_->rescued.load(std::memory_order_relaxed);
}

std::uint32_t SilentStartFix::automix_transitions_count() const noexcept {
    return impl_->automix_count.load(std::memory_order_relaxed);
}

} // namespace betteram::runtime
