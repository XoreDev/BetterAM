#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>

namespace betteram::runtime {

inline constexpr std::uint32_t kAudioShmMagic = 0x43414431u; // "CAD1"
inline constexpr std::uint32_t kAudioShmVersion = 14u;
inline constexpr std::size_t kEqBandCount = 10u;

inline constexpr std::array<double, kEqBandCount> kStandardEqFreqsHz = {
    32.0, 64.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0
};

inline constexpr std::array<const char*, kEqBandCount> kStandardEqLabels = {
    "32", "64", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"
};

inline void copy_cstr(char* dst, std::size_t dst_cap, const char* src) noexcept {
    if (!dst || dst_cap == 0) return;
    std::memset(dst, 0, dst_cap);
    if (!src) return;
    const std::size_t len = std::min(std::strlen(src), dst_cap - 1);
    std::memcpy(dst, src, len);
    dst[len] = '\0';
}

inline std::uint32_t pack_sing_note4(const char* src) noexcept {
    if (!src || src[0] == '\0') return 0x00002D2Du; // "--"
    std::uint32_t packed = 0u;
    for (std::uint32_t i = 0u; i < 4u && src[i] != '\0'; ++i) {
        packed |= (static_cast<std::uint32_t>(static_cast<unsigned char>(src[i])) << (i * 8u));
    }
    return packed != 0u ? packed : 0x00002D2Du;
}

inline std::array<char, 5> unpack_sing_note4(std::uint32_t packed) noexcept {
    std::array<char, 5> out{};
    for (std::size_t i = 0u; i < 4u; ++i) {
        out[i] = static_cast<char>((packed >> (i * 8u)) & 0xFFu);
    }
    out[4] = '\0';
    return out;
}

// Lock-free cross-process shared memory layout mapped to %USERPROFILE%\.betteram\audio_live.shm
// Producer (telemetry): AMPLibraryAgent.exe live WASAPI COM vtable hook
// Producer (controls) : AppleMusic.exe Advanced EQ Monitor / BetterAM Exchange UI
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct alignas(64) AudioTelemetryShm {
    std::uint32_t magic;
    std::uint32_t version;

    // --- Telemetry written by AMPLibraryAgent.exe ---
    std::atomic<std::uint32_t> engine_attached;     // 1 when WASAPI hook is installed
    std::atomic<std::uint32_t> agent_pid;
    std::atomic<std::uint64_t> buffers_processed;
    std::atomic<std::uint64_t> last_audio_tick_ms;  // GetTickCount64() of last non-silent buffer
    std::atomic<std::uint32_t> wasapi_stream_active;// 1 = IAudioClient::Start succeeded & running, 0 = stopped/uninitialized!
    std::atomic<std::uint64_t> wasapi_init_gen;     // ++ every time AMPLibraryAgent initializes a new IAudioClient
    std::atomic<std::uint64_t> wasapi_start_tick_ms;// GetTickCount64() when current IAudioClient::Start() ran
    std::atomic<std::uint32_t> sample_rate_hz;
    std::atomic<std::uint32_t> bit_depth;
    std::atomic<std::uint32_t> channels;
    std::atomic<std::uint32_t> is_ieee_float;
    std::atomic<std::uint32_t> spatial_bypassed;
    std::atomic<std::uint32_t> last_dsp_us;

    float pre_peak_l;
    float pre_peak_r;
    float post_peak_l;
    float post_peak_r;
    float rms_l;
    float rms_r;
    float momentary_lufs;
    float active_preamp_db;
    std::array<float, kEqBandCount> band_energy;     // Live 10-band music spectrum [0..1]
    std::array<float, kEqBandCount> applied_eq_db;   // Analytical EQ curve currently active [-12..+12 dB]
    char active_profile_name[64];

    // Live Dual-Deck DJ AutoMix telemetry (written by AMPLibraryAgent.exe)
    std::atomic<float> live_bpm;
    std::atomic<float> live_bpm_confidence;
    std::atomic<float> live_key_confidence;
    std::atomic<std::int32_t> live_camelot_num;      // 1..12
    std::atomic<std::uint32_t> live_camelot_is_major;// 0='A' minor, 1='B' major
    std::atomic<float> wsola_stretch_ratio;          // [0.84..1.18] pitch-preserving time stretch
    std::atomic<float> vocal_duck_db;                // [0..-18 dB] live anti-vocal-clash attenuation
    std::atomic<float> rolling_energy_rms;           // 20s track average energy (phrase-smart outro)
    std::atomic<float> short_energy_rms;             // 0.6s recent energy
    std::atomic<float> vocal_activity;               // [0..1] live center-channel vocal presence
    std::atomic<std::uint32_t> automix_phase;        // 0=Idle, 1=HoldingForTrackB, 2=Blending
    std::atomic<std::uint32_t> automix_archetype;    // 0=None, 1=ClubBlend, 2=HarmonicSweep, 3=EchoWash, 4=Smooth
    std::atomic<float> automix_progress;             // [0..1] during active DJ blend
    std::atomic<float> deck_a_level;                 // [0..1] outgoing Track A deck meter
    std::atomic<float> deck_b_level;                 // [0..1] incoming Track B deck meter
    char live_key_label[24];                         // e.g. "8A (Am)"

    // --- Live Controls written by AppleMusic.exe ---
    std::atomic<std::uint64_t> control_generation;
    std::atomic<std::uint32_t> dsp_master_enabled;   // 1 = EQ/DSP active, 0 = bit-transparent bypass
    std::atomic<std::uint32_t> use_custom_eq;        // 1 = use custom_gains_db, 0 = use preset_id
    std::atomic<std::uint32_t> crossfeed_override;   // 0 = preset default, 1 = force OFF, 2 = force ON
    std::atomic<std::uint32_t> night_mode_enabled;   // 1 = Night Volume Control / ISO loudness active
    std::atomic<float> live_fade_gain_target;        // [0.0..1.0] smooth sample-accurate Sleep fade gain

    // Dual-Deck DJ AutoMix controls (written by AppleMusic.exe / Exchange UI / SilentStartFix)
    std::atomic<std::uint32_t> automix_enabled;          // 1 = automatic outro DJ transitions ON
    std::atomic<std::uint32_t> automix_style;            // 0=SmartAuto, 1=ClubBeatmatch, 2=EchoThrow, 3=SmoothCrossfade, 4=CrossoverSweep, 5=LoopDrop
    std::atomic<float> automix_blend_seconds;            // 5.0 / 7.0 / 9.5 seconds
    std::atomic<std::uint64_t> automix_prebloom_gen;     // ++ to begin silky 1.8s forward Pre-Mix Reverb/Echo bloom BEFORE skip
    std::atomic<std::uint64_t> automix_trigger_gen;      // ++ to hand off seamlessly into Track B (zero backward jump!)
    std::atomic<std::uint64_t> automix_track_b_ready_gen;// ++ when SMTC confirms Track B started
    std::atomic<std::uint64_t> automix_manual_mix_gen;   // ++ when user clicks "Mix Now" button

    // Cached Track Analysis Hint pushed from SQLite track memory at 0:00
    std::atomic<float> hint_bpm;
    std::atomic<std::int32_t> hint_camelot_num;
    std::atomic<std::uint32_t> hint_camelot_is_major;
    std::atomic<std::uint64_t> hint_generation;

    std::array<float, kEqBandCount> custom_gains_db; // [-12..+12 dB]
    char requested_preset_id[64];
    char live_automix_status[64];                    // Shown in Advanced Monitor tab

    // --- SHM v5: Native AVFoundationCF / Dual-Deck AutoMix Telemetry (AMPLibraryAgent.exe -> AppleMusic.exe) ---
    std::atomic<std::uint32_t> avcf_native_overlap_active; // 1 when AvcfOverlapController has active AVCFQueuePlayer
    std::atomic<std::uint32_t> avcf_overlap_in_progress;   // 1 when 2+ WASAPI streams or native overlap active
    std::atomic<std::uint32_t> dual_wasapi_streams_active; // Count of IAudioRenderClient streams active in last 200 ms
    std::atomic<float> avcf_readback_advance_sec;          // Empirical readback from AVCFPlayerItemGetAdvanceTimeForOverlappedPlayback
    std::atomic<float> up_next_duration_sec;               // Duration of queued Track B if available from AVCF item
    char up_next_title[64];
    char up_next_artist[64];
    char up_next_album[64];

    // --- SHM v5: Native AVFoundationCF / Dual-Deck AutoMix Plan & Controls (AppleMusic.exe -> AMPLibraryAgent.exe) ---
    std::atomic<float> avcf_requested_advance_sec;   // Dynamic 0..24s overlap duration from plan_ios_automix
    std::atomic<float> avcf_requested_cue_in_sec;    // Track B silent intro trim (seconds)
    std::atomic<float> avcf_requested_tempo_ratio;   // Target pitch-locked tempo ratio
    std::atomic<std::uint64_t> avcf_plan_gen;        // ++ to apply advanceTime & cue-in on active AVCFQueuePlayer
    std::atomic<std::uint64_t> avcf_mix_now_gen;     // ++ to trigger native AvcfOverlapController::trigger_mix_now
    std::atomic<float> up_next_bpm;                  // Lookahead BPM of Track B
    std::atomic<float> planned_advance_sec;          // Planned overlap window (seconds) for UI & dual-deck DSP
    char up_next_key_label[24];                      // e.g. "8A (Am)"
    char up_next_harmonic_label[32];                 // e.g. "Exact Match", "Compatible", "Tempo Bridge"
    char planned_archetype_label[32];                // e.g. "Beat-Matched Club Blend"

    // --- SHM v6: BetterAM AutoMix Tap DSP Bridge, Lookahead Metrics & Feature Toggles ---
    // Matches betteram::core::TapTransitionArchetype:
    // 0=PassThrough, 1=BeatmatchBassSwap, 2=CrossoverSweep, 3=EchoOutThrow,
    // 4=LoopRollDrop, 5=RhythmicStabTease, 6=SoftJoinBloom
    std::atomic<std::uint32_t> avcf_transition_archetype;
    std::atomic<float> avcf_source_bpm;                  // Track A active/cached BPM (0 if unknown)
    std::atomic<float> avcf_target_bpm;                  // Octave-resolved Track B BPM (0 if unknown)
    std::atomic<float> avcf_pitch_semitones;             // -1.0, 0.0, or +1.0 for Harmonic Key-Lock
    std::atomic<float> avcf_loudness_jump_db;            // Track B intro LUFS minus Track A outro LUFS
    std::atomic<float> avcf_beat_period_sec;             // 60.0 / ref_bpm clamped [0.25..1.25]
    std::atomic<float> avcf_mix_now_lead_sec;            // Beat-quantized Mix Now lead-in [0.25..0.95]
    std::atomic<float> avcf_bass_swap_point;             // Downbeat-snapped bass swap midpoint [0.35..0.65]
    std::atomic<float> avcf_vocal_carve_depth_db;        // Vocal-collision mid-carve depth in dB on OutgoingA
    std::atomic<std::uint32_t> automix_skip_same_album;        // 1 = preserve gapless continuity on same album
    std::atomic<std::uint32_t> automix_harmonic_key_lock;      // 1 = allow ±1 semitone Harmonic Key-Lock
    std::atomic<std::uint32_t> automix_spatial_handoff;        // 1 = enable Mid/Side stereo spatial handoff
    std::atomic<std::uint32_t> automix_beat_quantized_mix_now; // 1 = snap Mix Now lead-in to next beat boundary
    std::atomic<std::uint32_t> automix_smart_outro_trim;       // 1 = detect long quiet/fading/instrumental outros and mix early
    std::atomic<std::uint32_t> automix_atmos_mode;             // 0 = Native Atmos Mix, 1 = Mix Atmos in Stereo, 2 = Skip Atmos
    char live_mix_badge[96];                             // e.g. "Echo Throw • 124 BPM • 8A → 8A"

    // --- SHM v8: Apple Asset Metadata (SoundCheck iTunNORM, Genre, Track#, BPM) & Dolby Atmos Bridge ---
    std::atomic<std::uint32_t> track_a_is_atmos;
    std::atomic<std::uint32_t> track_b_is_atmos;
    std::atomic<std::uint32_t> track_a_tap_channels;
    std::atomic<std::uint32_t> track_b_tap_channels;
    std::atomic<float> track_a_soundcheck_lufs;          // -70.0 when unavailable
    std::atomic<float> track_b_soundcheck_lufs;          // -70.0 when unavailable
    std::atomic<float> track_a_meta_bpm;                 // Apple asset tmpo/TBPM tag (0 if absent)
    std::atomic<float> track_b_meta_bpm;
    std::atomic<std::uint32_t> track_a_meta_track_num;
    std::atomic<std::uint32_t> track_b_meta_track_num;
    std::atomic<float> avcf_atmos_gain_trim_db;          // Smooth Atmos <-> Stereo loudness trim in dB
    char track_a_genre[48];
    char track_b_genre[48];
    char track_b_local_path[260];                        // Local file path when itemB is a local file:// asset

    // --- SHM v9: Unified 60-Effect Bitmask, Playback Speed & Live Automation Telemetry ---
    std::atomic<std::uint64_t> effects_enabled_mask;     // 1ULL << PlaybackEffectId (written by AppleMusic.exe)
    std::atomic<float> requested_playback_rate;          // [0.75f..1.50f], default 1.0f
    std::atomic<float> applied_playback_rate;            // Actual AVCFQueuePlayer rate readback, default 1.0f
    std::atomic<std::uint32_t> active_dsp_fx_count;      // Popcount of active Engine A Audio DSP bits
    std::atomic<std::int32_t> sleep_timer_remaining_sec; // -1 when inactive; live seconds for sleep-fade / quick-sleep-10m
    std::atomic<std::int32_t> focus_timer_remaining_sec; // -1 when inactive; live seconds for focus-flow-timer
    std::atomic<std::uint32_t> stop_after_song_armed;    // 1 when Stop After Current Song is armed
    std::atomic<std::uint64_t> effects_ui_sync_gen;      // ++ whenever SilentStartFix auto-clears a one-shot effect
    char live_automation_status[64];                     // Live human-readable timer/automation status

    // --- SHM v10: Sing Karaoke, Atmos Leveler, Layout/Lyrics/Motion UX & Social Presence ---
    std::atomic<std::uint8_t> sing_karaoke_enabled;      // 1 = Studio multi-band Karaoke vocal remover ON
    std::atomic<std::uint8_t> sing_vocal_isolate;        // 1 = Acapella / vocal-only monitor mode ON
    std::atomic<std::uint8_t> atmos_leveler_enabled;     // 1 = ITU-R BS.1770 Atmos loudness leveler ON
    std::atomic<std::uint8_t> playbar_position;          // 0=Top (default), 1=Bottom Dock, 2=Floating Pill
    std::atomic<std::uint8_t> lyrics_centered_focus;     // 1 = Centered lyrics + active-line glow + dimmed inactive lines
    std::atomic<std::uint8_t> animated_covers;           // 1 = Smooth breathing/parallax motion on artwork + ambient pulse
    std::atomic<std::uint8_t> spinning_artwork;          // 1 = Smooth vinyl rotation on Now Playing / MiniPlayer cover while playing
    std::atomic<std::uint8_t> hover_time_preview;        // 1 = Live timestamp tooltip when hovering over playback progress slider
    std::atomic<std::uint8_t> song_info_panel;           // 1 = Rich floating Song Info / Audio Quality card in main window
    std::atomic<std::uint8_t> discord_rpc_enabled;       // 1 = Discord Rich Presence enabled
    std::atomic<std::uint8_t> lastfm_enabled;            // 1 = Last.fm scrobbling enabled
    std::atomic<std::uint8_t> current_track_is_playing;  // 1 = Live playback active (written by UI/SMTC)
    std::atomic<float> sing_vocal_level;                 // [0.0..1.5] default 0.15f (0.0=max vocal cut, 1.0=original vocals, 1.5=boost)
    std::atomic<float> current_track_duration_sec;       // Live track duration in seconds (for hover preview / stats)
    std::atomic<float> current_track_position_sec;       // Live track position in seconds

    // --- SHM v11: High-Res Spectrum/Scope Telemetry, Visualizer, Lyrics, Hotkeys, Mixtape & A-B Loop ---
    std::atomic<float> spectrum_32[32];                  // 32 log-spaced spectrum bands [0..1]
    std::atomic<float> scope_64[64];                     // 64 decimated mono waveform samples [-1..1]
    std::atomic<float> beat_pulse;                       // [0..1] fast-attack exponential-decay bass onset pulse
    std::atomic<std::uint8_t> visualizer_enabled;        // 1 = Live visualizer active
    std::atomic<std::uint8_t> visualizer_mode;           // 0=Cinema Bars, 1=Radial Halo, 2=Oscilloscope Ribbon, 3=Lyrics Cinema
    std::atomic<std::uint8_t> desktop_lyrics_enabled;    // 1 = Floating desktop lyrics overlay active
    std::atomic<std::uint8_t> desktop_lyrics_locked;     // 1 = Click-through locked desktop lyrics
    std::atomic<std::uint8_t> hotkeys_enabled;           // 1 = Global media/BetterAM hotkeys enabled
    std::atomic<std::uint8_t> tray_enabled;              // 1 = System tray icon enabled
    std::atomic<std::uint8_t> auto_device_eq_enabled;    // 1 = Automatic endpoint-matched EQ switching enabled
    std::atomic<std::uint8_t> mixtape_record_requested;  // 1 = UI requested live 24-bit mixtape recording
    std::atomic<std::uint8_t> mixtape_is_recording;      // 1 = MixtapeRecorder actively writing WAV
    std::atomic<float> mixtape_elapsed_sec;              // Live mixtape recording duration in seconds
    std::atomic<std::uint64_t> mixtape_bytes_written;    // Live mixtape bytes written to WAV
    std::atomic<std::uint8_t> ab_loop_active;            // 1 = A-B practice/DJ loop active
    std::atomic<float> ab_loop_a_sec;                    // Loop start timestamp in seconds
    std::atomic<float> ab_loop_b_sec;                    // Loop end timestamp in seconds
    std::atomic<std::uint32_t> pending_seek_seq;         // ++ to request seek to pending_seek_target_sec
    std::atomic<float> pending_seek_target_sec;          // Target seek timestamp in seconds (-1.0f = none)
    std::atomic<std::uint32_t> pending_action_seq;       // ++ to dispatch one-shot action code
    std::atomic<std::uint32_t> pending_action_code;      // One-shot control action code (0 = none)

    // --- SHM v12: BetterAM Sing Pro (Neural GPU Separation, Key Transpose & Live Mic Studio) ---
    std::atomic<std::uint8_t> sing_engine_mode;          // 0=Instant DSP, 1=Neural Studio GPU [Voc_FT], 2=Neural Inst HQ [Inst_HQ_3]
    std::atomic<float> sing_inst_level;                  // [0.0..1.5] default 1.0f (instrumental stem gain)
    std::atomic<std::int8_t> sing_pitch_semitones;       // [-6..+6] default 0 (zero-tempo-change key transposer)
    std::atomic<std::uint8_t> sing_mic_enabled;          // 1 = Live Mic Sing-Along active
    std::atomic<float> sing_mic_gain;                    // [0.0..2.0] default 1.0f
    std::atomic<float> sing_mic_reverb;                  // [0.0..1.0] default 0.35f (Hall Reverb wet mix)
    std::atomic<float> sing_mic_echo;                    // [0.0..0.6] default 0.15f (Studio Echo wet mix)
    // Live audio-thread / neural worker -> UI telemetry
    std::atomic<std::uint8_t> sing_neural_active;        // 1 = Neural stem separation actively running
    std::atomic<std::uint8_t> sing_gpu_directml;         // 1 = DirectML GPU acceleration active (0 = CPU fallback)
    std::atomic<float> sing_inference_ms;                // Rolling neural inference latency in milliseconds
    std::atomic<float> sing_mic_level_db;                // Live microphone input level in dBFS (default -96.0f)
    std::atomic<float> sing_pitch_hz;                    // Detected live vocal pitch in Hz (0.0f when unvoiced)
    std::atomic<float> sing_pitch_cents;                 // Pitch deviation from nearest semitone in cents [-50..+50]
    std::atomic<std::uint32_t> sing_pitch_note_packed;   // 4-byte packed ASCII note ("A4\0\0" / "F#4\0"); init 0x00002D2Du ("--")
    std::atomic<std::uint8_t> sing_model_voc_ft_ready;   // 1 = Voc_FT ONNX model downloaded & ready
    std::atomic<std::uint8_t> sing_model_inst_hq_ready;  // 1 = Inst_HQ_3 ONNX model downloaded & ready

    // --- SHM v13: Sub-Millisecond CoreMedia Hardware Clock (0 ms lag for Lyrics / Visualizer / Cues) ---
    std::atomic<std::uint32_t> avcf_clock_seq;           // Seqlock: odd = writing, even = consistent snapshot
    double avcf_clock_pos_sec;                           // Exact AVCFPlayerItemGetCurrentTime() in seconds
    double avcf_clock_dur_sec;                           // Exact AVCFPlayerItemGetDuration() in seconds
    float avcf_clock_rate;                               // Exact AVCFPlayerGetRate() (0.0 paused, >0 playing)
    std::int64_t avcf_clock_qpc_us;                      // System-wide QueryPerformanceCounter() microseconds

    // --- SHM v14: In-Process Silent-Start Oracle Telemetry ---
    std::atomic<std::uint32_t> in_process_silent_rescues; // Count of Layer 2 in-process wakeups in AMPLibraryAgent
};

[[nodiscard]] inline std::int64_t qpc_now_microseconds() noexcept {
    static const std::int64_t freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? static_cast<std::int64_t>(f.QuadPart) : 10000000LL;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const std::int64_t ticks = static_cast<std::int64_t>(now.QuadPart);
    const std::int64_t sec = ticks / freq;
    const std::int64_t rem = ticks % freq;
    return sec * 1000000LL + (rem * 1000000LL) / freq;
}

inline void publish_avcf_clock(
    AudioTelemetryShm* shm,
    double pos_sec,
    double dur_sec,
    float rate) noexcept {
    if (!shm || !std::isfinite(pos_sec) || pos_sec < 0.0) return;
    const std::int64_t now_us = qpc_now_microseconds();
    const std::uint32_t s = shm->avcf_clock_seq.load(std::memory_order_relaxed);
    shm->avcf_clock_seq.store((s + 1u) | 1u, std::memory_order_release);
    shm->avcf_clock_pos_sec = pos_sec;
    shm->avcf_clock_dur_sec = (std::isfinite(dur_sec) && dur_sec > 0.0) ? dur_sec : 0.0;
    shm->avcf_clock_rate = (std::isfinite(rate) && rate >= 0.0f && rate <= 4.0f) ? rate : 0.0f;
    shm->avcf_clock_qpc_us = now_us;
    shm->avcf_clock_seq.store(((s + 1u) | 1u) + 1u, std::memory_order_release);
}

[[nodiscard]] inline bool read_live_avcf_clock(
    const AudioTelemetryShm* shm,
    double& pos_sec_out,
    double& dur_sec_out,
    float& rate_out) noexcept {
    if (!shm) return false;
    for (int tries = 0; tries < 4; ++tries) {
        const std::uint32_t s1 = shm->avcf_clock_seq.load(std::memory_order_acquire);
        if (s1 == 0u || (s1 & 1u) != 0u) continue;
        const double pos = shm->avcf_clock_pos_sec;
        const double dur = shm->avcf_clock_dur_sec;
        const float rate = shm->avcf_clock_rate;
        const std::int64_t sample_us = shm->avcf_clock_qpc_us;
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint32_t s2 = shm->avcf_clock_seq.load(std::memory_order_relaxed);
        if (s1 != s2) continue;

        if (!std::isfinite(pos) || pos < 0.0 || sample_us <= 0) return false;
        const std::int64_t now_us = qpc_now_microseconds();
        const std::int64_t age_us = now_us - sample_us;
        if (age_us < -50000LL || age_us > 350000LL) return false; // stale (>350 ms)

        double est = pos;
        if (rate > 0.01f && age_us > 0) {
            est += (static_cast<double>(age_us) * 1e-6) * static_cast<double>(rate);
        }
        if (std::isfinite(dur) && dur > 0.0) {
            est = std::clamp(est, 0.0, dur);
        }
        pos_sec_out = est;
        dur_sec_out = (std::isfinite(dur) && dur > 0.0) ? dur : 0.0;
        rate_out = rate;
        return true;
    }
    return false;
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

class AudioTelemetryShmHandle {
public:
    AudioTelemetryShmHandle() = default;
    ~AudioTelemetryShmHandle() { close(); }

    AudioTelemetryShmHandle(const AudioTelemetryShmHandle&) = delete;
    AudioTelemetryShmHandle& operator=(const AudioTelemetryShmHandle&) = delete;

    bool open(const std::filesystem::path& data_root) {
        close();
        std::error_code ec;
        std::filesystem::create_directories(data_root, ec);
        const auto shm_path = data_root / "audio_live.shm";

        file_ = CreateFileW(
            shm_path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            file_ = nullptr;
            return false;
        }

        LARGE_INTEGER sz{};
        sz.QuadPart = static_cast<LONGLONG>(sizeof(AudioTelemetryShm));
        if (!SetFilePointerEx(file_, sz, nullptr, FILE_BEGIN) || !SetEndOfFile(file_)) {
            close();
            return false;
        }

        mapping_ = CreateFileMappingW(
            file_,
            nullptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(AudioTelemetryShm)),
            nullptr);
        if (!mapping_) {
            close();
            return false;
        }

        view_ = static_cast<AudioTelemetryShm*>(
            MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(AudioTelemetryShm)));
        if (!view_) {
            close();
            return false;
        }

        if (view_->magic != kAudioShmMagic || view_->version != kAudioShmVersion) {
            std::memset(view_, 0, sizeof(AudioTelemetryShm));
            view_->magic = kAudioShmMagic;
            view_->version = kAudioShmVersion;
            view_->dsp_master_enabled.store(1u, std::memory_order_release);
            view_->live_fade_gain_target.store(1.0f, std::memory_order_release);
            view_->live_bpm.store(120.0f, std::memory_order_release);
            view_->wsola_stretch_ratio.store(1.0f, std::memory_order_release);
            view_->live_camelot_num.store(8, std::memory_order_release);
            view_->automix_blend_seconds.store(7.0f, std::memory_order_release);
            view_->automix_style.store(0u, std::memory_order_release);
            view_->momentary_lufs = -70.0f;
            copy_cstr(view_->live_key_label, sizeof(view_->live_key_label), "Analyzing...");
            copy_cstr(view_->requested_preset_id, sizeof(view_->requested_preset_id), "off");
            copy_cstr(view_->active_profile_name, sizeof(view_->active_profile_name), "Bypass (Flat)");
            copy_cstr(view_->live_automix_status, sizeof(view_->live_automix_status), "Idle");
            view_->avcf_requested_tempo_ratio.store(1.0f, std::memory_order_release);
            view_->avcf_transition_archetype.store(0u, std::memory_order_release);
            view_->avcf_source_bpm.store(0.0f, std::memory_order_release);
            view_->avcf_target_bpm.store(0.0f, std::memory_order_release);
            view_->avcf_pitch_semitones.store(0.0f, std::memory_order_release);
            view_->avcf_loudness_jump_db.store(0.0f, std::memory_order_release);
            view_->avcf_beat_period_sec.store(0.5f, std::memory_order_release);
            view_->avcf_mix_now_lead_sec.store(0.35f, std::memory_order_release);
            view_->avcf_bass_swap_point.store(0.50f, std::memory_order_release);
            view_->avcf_vocal_carve_depth_db.store(-3.5f, std::memory_order_release);
            view_->automix_skip_same_album.store(1u, std::memory_order_release);
            view_->automix_harmonic_key_lock.store(1u, std::memory_order_release);
            view_->automix_spatial_handoff.store(1u, std::memory_order_release);
            view_->automix_beat_quantized_mix_now.store(1u, std::memory_order_release);
            view_->automix_smart_outro_trim.store(1u, std::memory_order_release);
            view_->automix_atmos_mode.store(0u, std::memory_order_release);
            view_->track_a_soundcheck_lufs.store(-70.0f, std::memory_order_release);
            view_->track_b_soundcheck_lufs.store(-70.0f, std::memory_order_release);
            view_->avcf_atmos_gain_trim_db.store(0.0f, std::memory_order_release);
            copy_cstr(view_->live_mix_badge, sizeof(view_->live_mix_badge), "");
            view_->effects_enabled_mask.store(0ULL, std::memory_order_release);
            view_->requested_playback_rate.store(1.0f, std::memory_order_release);
            view_->applied_playback_rate.store(1.0f, std::memory_order_release);
            view_->active_dsp_fx_count.store(0u, std::memory_order_release);
            view_->sleep_timer_remaining_sec.store(-1, std::memory_order_release);
            view_->focus_timer_remaining_sec.store(-1, std::memory_order_release);
            view_->stop_after_song_armed.store(0u, std::memory_order_release);
            view_->effects_ui_sync_gen.store(0ULL, std::memory_order_release);
            copy_cstr(view_->live_automation_status, sizeof(view_->live_automation_status), "");
            view_->sing_karaoke_enabled.store(0u, std::memory_order_release);
            view_->sing_vocal_isolate.store(0u, std::memory_order_release);
            view_->atmos_leveler_enabled.store(0u, std::memory_order_release);
            view_->playbar_position.store(0u, std::memory_order_release);
            view_->lyrics_centered_focus.store(0u, std::memory_order_release);
            view_->animated_covers.store(0u, std::memory_order_release);
            view_->spinning_artwork.store(0u, std::memory_order_release);
            view_->hover_time_preview.store(0u, std::memory_order_release);
            view_->song_info_panel.store(0u, std::memory_order_release);
            view_->discord_rpc_enabled.store(0u, std::memory_order_release);
            view_->lastfm_enabled.store(0u, std::memory_order_release);
            view_->current_track_is_playing.store(0u, std::memory_order_release);
            view_->sing_vocal_level.store(0.15f, std::memory_order_release);
            view_->current_track_duration_sec.store(0.0f, std::memory_order_release);
            view_->current_track_position_sec.store(0.0f, std::memory_order_release);
            for (auto& band : view_->spectrum_32) {
                band.store(0.0f, std::memory_order_release);
            }
            for (auto& sample : view_->scope_64) {
                sample.store(0.0f, std::memory_order_release);
            }
            view_->beat_pulse.store(0.0f, std::memory_order_release);
            view_->visualizer_enabled.store(0u, std::memory_order_release);
            view_->visualizer_mode.store(0u, std::memory_order_release);
            view_->desktop_lyrics_enabled.store(0u, std::memory_order_release);
            view_->desktop_lyrics_locked.store(1u, std::memory_order_release);
            view_->hotkeys_enabled.store(1u, std::memory_order_release);
            view_->tray_enabled.store(1u, std::memory_order_release);
            view_->auto_device_eq_enabled.store(1u, std::memory_order_release);
            view_->mixtape_record_requested.store(0u, std::memory_order_release);
            view_->mixtape_is_recording.store(0u, std::memory_order_release);
            view_->mixtape_elapsed_sec.store(0.0f, std::memory_order_release);
            view_->mixtape_bytes_written.store(0ULL, std::memory_order_release);
            view_->ab_loop_active.store(0u, std::memory_order_release);
            view_->ab_loop_a_sec.store(0.0f, std::memory_order_release);
            view_->ab_loop_b_sec.store(0.0f, std::memory_order_release);
            view_->pending_seek_seq.store(0u, std::memory_order_release);
            view_->pending_seek_target_sec.store(-1.0f, std::memory_order_release);
            view_->pending_action_seq.store(0u, std::memory_order_release);
            view_->pending_action_code.store(0u, std::memory_order_release);
            view_->sing_engine_mode.store(std::uint8_t{0}, std::memory_order_release);
            view_->sing_inst_level.store(1.0f, std::memory_order_release);
            view_->sing_pitch_semitones.store(std::int8_t{0}, std::memory_order_release);
            view_->sing_mic_enabled.store(std::uint8_t{0}, std::memory_order_release);
            view_->sing_mic_gain.store(1.0f, std::memory_order_release);
            view_->sing_mic_reverb.store(0.35f, std::memory_order_release);
            view_->sing_mic_echo.store(0.15f, std::memory_order_release);
            view_->sing_neural_active.store(std::uint8_t{0}, std::memory_order_release);
            view_->sing_gpu_directml.store(std::uint8_t{0}, std::memory_order_release);
            view_->sing_inference_ms.store(0.0f, std::memory_order_release);
            view_->sing_mic_level_db.store(-96.0f, std::memory_order_release);
            view_->sing_pitch_hz.store(0.0f, std::memory_order_release);
            view_->sing_pitch_cents.store(0.0f, std::memory_order_release);
            view_->sing_pitch_note_packed.store(0x00002D2Du, std::memory_order_release);
            view_->sing_model_voc_ft_ready.store(std::uint8_t{0}, std::memory_order_release);
            view_->sing_model_inst_hq_ready.store(std::uint8_t{0}, std::memory_order_release);
            view_->avcf_clock_seq.store(0u, std::memory_order_release);
            view_->avcf_clock_pos_sec = 0.0;
            view_->avcf_clock_dur_sec = 0.0;
            view_->avcf_clock_rate = 0.0f;
            view_->avcf_clock_qpc_us = 0;
            view_->in_process_silent_rescues.store(0u, std::memory_order_release);
        }
        return true;
    }

    void close() {
        if (view_) {
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
        if (file_) {
            CloseHandle(file_);
            file_ = nullptr;
        }
    }

    [[nodiscard]] AudioTelemetryShm* get() noexcept { return view_; }
    [[nodiscard]] const AudioTelemetryShm* get() const noexcept { return view_; }
    [[nodiscard]] bool is_open() const noexcept { return view_ != nullptr; }

private:
    HANDLE file_{nullptr};
    HANDLE mapping_{nullptr};
    AudioTelemetryShm* view_{nullptr};
};

} // namespace betteram::runtime
