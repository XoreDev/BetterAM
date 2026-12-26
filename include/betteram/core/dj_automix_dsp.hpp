#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace betteram::core {

enum class DjMixStyle : std::uint8_t {
    SmartAuto = 0,       // Apple Music iOS-style AI-like AutoMix: picks best transition from live BPM, Key, Energy & Vocals
    BassSwap = 1,        // Forced Club 3-band LR4 Bass-Swap + WSOLA tempo lock + vocal-clash ducking + stereo DJ echo
    EchoWash = 2,        // Forced Lush tempo-synced dotted echo + warm low-pass melt into Track B
    SmoothCrossfade = 3, // Forced Transparent equal-power simultaneous dual-deck overlap
};

enum class DjMixArchetype : std::uint8_t {
    None = 0,
    BeatMatchedClubBlend = 1, // Tempo within ±16% (or half/double time) + compatible key -> WSOLA lock + 3-band LR4 bass-swap
    HarmonicFilterSweep = 2,  // Tempo compatible, keys clash -> tighter mid-scoop filter sweep + drop swap
    EchoWashDropIn = 3,       // Large tempo gap (>16%) or ambient track -> lush tempo echo washout into Track B drop
    SmoothOverlap = 4,        // Transparent equal-power blend (or gentle album transition)
};

enum class DjMixPhase : std::uint8_t {
    Idle = 0,
    PreBloom = 1,         // Real Song A plays forward naturally while blooming into lush stereo reverb + tempo echo
    HoldingForTrackB = 2, // Zero-jump reverb/echo tail (+ vocal-free beat pulse) bridges Apple Music's track switch
    Blending = 3,         // True simultaneous Deck A tail + silky S-curve Deck B overlap
};

struct DjKeyEstimate {
    int pitch_class{0};          // 0=C, 1=C#, ..., 11=B
    bool is_minor{true};         // true=minor (Camelot A), false=major (Camelot B)
    int camelot_number{8};       // 1..12
    char camelot_letter{'A'};    // 'A' (minor) or 'B' (major)
    float confidence{0.0f};      // [0..1]
};

struct DjMixTelemetry {
    DjMixPhase phase{DjMixPhase::Idle};
    DjMixArchetype active_archetype{DjMixArchetype::None};
    float progress{0.0f};          // [0..1] during Blending
    float deck_a_level{0.0f};      // Instantaneous Deck A output level [0..1]
    float deck_b_level{0.0f};      // Instantaneous Deck B output level [0..1]
    float estimated_bpm{120.0f};   // Live estimated BPM [75..165]
    float bpm_confidence{0.0f};    // [0..1]
    float wsola_stretch{1.0f};     // Active pitch-preserving WSOLA tempo stretch ratio [0.84..1.18]
    float vocal_duck_db{0.0f};     // Live adaptive center-channel anti-vocal-clash attenuation [0..-18 dB]
    float rolling_energy_rms{0.0f};// 20-second rolling track loudness for phrase-smart outro sensing
    float short_energy_rms{0.0f};  // 0.6-second recent energy
    float vocal_activity{0.0f};    // [0..1] estimated live center-channel vocal presence
    DjKeyEstimate key{};
};

// Formats a DjKeyEstimate as e.g. "8A (Am)" or "11B (A)".
[[nodiscard]] std::string format_dj_key(const DjKeyEstimate& key);

// Computes best tempo stretch ratio (handling half-time 0.5x & double-time 2.0x automatically!)
// so e.g. 70 BPM <-> 140 BPM returns 1.0x instead of 2.0x.
[[nodiscard]] double compute_smart_tempo_ratio(double bpm_a, double bpm_b, double max_deviation = 0.16) noexcept;

// Zero-audio-thread-allocation real-time Apple Music iOS-style Dual-Deck DJ AutoMix DSP Engine:
// - 12-second native-rate capture ring + 8-to-16-beat downbeat-aligned phrase freezer (up to 7.5 s — never a short repetitive loop)
// - Real-time Stereo WSOLA (Waveform Similarity Overlap-Add) pitch-preserving time-stretcher (±16% tempo sync with ZERO chipmunk pitch shift)
// - Downbeat kick-sample snap + live Phase-Locked Loop (PLL) aligning Deck A beats to Track B's kicks
// - Phase-coherent 3-band Linkwitz-Riley (LR4, 24 dB/oct) Isolator EQ crossover (LOW <220 Hz, MID 220..2800 Hz, HIGH >2800 Hz)
// - Mid-Side Adaptive Anti-Vocal-Clash Ducking (ducks Deck A center vocals when Track B's singer enters, keeping stereo pads & hats)
// - Real-time 12-pitch-class Chromagram + Krumhansl-Schmuckler Key & Camelot Wheel compatibility detector
// - Smart AutoMix Brain picking BeatMatchedClubBlend, HarmonicFilterSweep, EchoWashDropIn, or SmoothOverlap dynamically
class DjAutomixProcessor {
public:
    DjAutomixProcessor() = default;
    DjAutomixProcessor(const DjAutomixProcessor&) = delete;
    DjAutomixProcessor& operator=(const DjAutomixProcessor&) = delete;

    // Allocates all working buffers once for the given sample rate (supports 44.1 kHz .. 384 kHz).
    // Call off the real-time audio thread! process_interleaved_stereo allocates 0 bytes on the audio thread.
    void prepare(double sample_rate_hz);

    // Zero-allocation real-time sample-rate reconfiguration (never reallocates or memsets capture rings).
    // Safe to call from the real-time WASAPI audio callback when the stream rate switches (e.g. 48 <-> 192 kHz).
    void reconfigure_sample_rate_rt(double sample_rate_hz) noexcept;

    // When enabled, process_interleaved_stereo NEVER runs BPM autocorrelation or Chromagram Goertzel on the
    // audio thread; it only pushes decimated ~4 kHz samples into a lock-free SPSC ring buffer (< 5 us @ 192 kHz).
    // Call poll_background_analysis() periodically (e.g. every 40 ms) on a background worker thread.
    void set_background_analysis_offload(bool enabled) noexcept;

    // Drains the lock-free decimated SPSC ring and runs onset-flux, BPM autocorrelation, Chromagram key
    // detection, energy RMS, and vocal-activity tracking OFF the real-time audio thread.
    void poll_background_analysis() noexcept;

    // Optional hint from SQLite track cache if we already know this track's analyzed BPM/Key from an earlier listen.
    void seed_known_track_hint(float bpm, int camelot_num, char camelot_letter) noexcept;

    // Starts the forward-playing Pre-Mix Reverb/Echo Bloom BEFORE Apple Music switches tracks (zero backward jump!).
    void begin_prebloom(float blend_seconds = 6.5f, DjMixStyle style = DjMixStyle::SmartAuto) noexcept;

    // Hands off seamlessly from the exact current sample T into HoldingForTrackB (no jumping backward to old lyrics!).
    void begin_transition(float blend_seconds = 6.5f, DjMixStyle style = DjMixStyle::SmartAuto) noexcept;

    // Signals that Apple Music switched to Track B so the dual-deck blend starts on Track B's first beat/audio.
    void notify_track_b_ready() noexcept;

    // Immediately aborts any active transition and resets to Idle.
    void cancel_transition() noexcept;

    // Processes interleaved stereo 32-bit float PCM in-place (zero heap allocations, 100% bit-transparent in Idle).
    // capture_enabled : record into the 12s single-stream fallback capture ring (pass false when native FigPlayerOverlap is active).
    // analysis_enabled: feed the lightweight ~4 kHz decimated SPSC ring for live BPM / Key / Energy telemetry.
    void process_interleaved_stereo(
        float* interleaved_lr,
        std::size_t frames,
        bool capture_enabled,
        bool input_is_silent = false,
        bool analysis_enabled = true) noexcept;

    [[nodiscard]] bool is_mixing() const noexcept { return phase_.load(std::memory_order_acquire) != DjMixPhase::Idle; }
    [[nodiscard]] DjMixTelemetry telemetry() const noexcept;
    [[nodiscard]] double sample_rate_hz() const noexcept { return sample_rate_hz_; }

private:
    struct Biquad2 {
        double b0{1.0}, b1{0.0}, b2{0.0}, a1{0.0}, a2{0.0};
        double z1_l{0.0}, z2_l{0.0};
        double z1_r{0.0}, z2_r{0.0};

        void reset() noexcept { z1_l = z2_l = z1_r = z2_r = 0.0; }
        void set_highpass(double freq_hz, double fs, double q = 0.70710678) noexcept;
        void set_lowpass(double freq_hz, double fs, double q = 0.70710678) noexcept;
        void set_bandpass(double freq_hz, double fs, double q = 1.0) noexcept;
        void process(float& l, float& r) noexcept;
    };

    // 4th-order Linkwitz-Riley (24 dB/oct, cascaded Butterworth) 3-band Isolator Splitter (LOW / MID / HIGH).
    struct LinkwitzRiley3Band {
        Biquad2 lp_low_1, lp_low_2;
        Biquad2 hp_low_1, hp_low_2;
        Biquad2 lp_hi_1, lp_hi_2;
        Biquad2 hp_hi_1, hp_hi_2;
        Biquad2 ap_low_1, ap_low_2; // Phase-compensation allpass look-alike via complementary low/high sum

        void prepare(double fs, double f_low_hz = 220.0, double f_high_hz = 2800.0) noexcept;
        void reset() noexcept;
        void split(float in_l, float in_r,
                   float& low_l, float& low_r,
                   float& mid_l, float& mid_r,
                   float& hi_l, float& hi_r) noexcept;
    };

    // Zero-allocation Real-Time Stereo WSOLA (Waveform Similarity Overlap-Add) Pitch-Preserving Time-Stretcher.
    struct StereoWsola {
        std::size_t grain_frames{1920};   // ~40 ms @ 48 kHz (scaled by sample rate)
        std::size_t hop_out_frames{960};  // 50% overlap (20 ms)
        std::size_t search_frames{288};   // ±6 ms similarity splice search
        std::vector<float> hann_window;   // Pre-allocated Hann window (size = grain_frames)
        std::vector<float> out_ring;      // Pre-allocated OLA ring buffer (size = grain_frames * 2 * 2)
        std::size_t out_ring_frames{0};
        std::size_t out_read_pos{0};
        std::size_t out_avail_frames{0};
        double analysis_cursor{0.0};      // Fractional read cursor in Deck A loop
        std::size_t last_grain_end{0};

        void prepare(double fs);
        void reset(double start_pos_frames) noexcept;
        void read_next_frame(
            const float* loop_lr,
            std::size_t loop_frames,
            double tempo_ratio,
            float& out_l,
            float& out_r) noexcept;
        void synthesize_grain(
            const float* loop_lr,
            std::size_t loop_frames,
            double tempo_ratio) noexcept;
    };

    struct AnalysisDecimSample {
        float mid{0.0f};
        float side{0.0f};
        float full_sq{0.0f};
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    // Lock-free SPSC ring carrying decimated ~4 kHz samples from real-time audio thread -> background worker.
    // Capacity 8192 (~2.0 seconds @ 4 kHz) ensures zero drops across 40 ms worker ticks with zero locks/allocs.
    template <std::size_t Capacity>
    class AnalysisSpscRing {
        static_assert((Capacity & (Capacity - 1u)) == 0u, "Capacity must be a power of two");

    public:
        void clear() noexcept {
            read_idx_.store(write_idx_.load(std::memory_order_acquire), std::memory_order_release);
        }

        bool try_push(const AnalysisDecimSample& s) noexcept {
            const std::size_t w = write_idx_.load(std::memory_order_relaxed);
            const std::size_t next = (w + 1u) & (Capacity - 1u);
            if (next == read_idx_.load(std::memory_order_acquire)) {
                return false;
            }
            slots_[w] = s;
            write_idx_.store(next, std::memory_order_release);
            return true;
        }

        bool try_pop(AnalysisDecimSample& out) noexcept {
            const std::size_t r = read_idx_.load(std::memory_order_relaxed);
            if (r == write_idx_.load(std::memory_order_acquire)) {
                return false;
            }
            out = slots_[r];
            read_idx_.store((r + 1u) & (Capacity - 1u), std::memory_order_release);
            return true;
        }

    private:
        std::array<AnalysisDecimSample, Capacity> slots_{};
        alignas(64) std::atomic<std::size_t> write_idx_{0};
        alignas(64) std::atomic<std::size_t> read_idx_{0};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    void push_analysis_decimated(const float* interleaved_lr, std::size_t frames) noexcept;
    void configure_bg_analyzer_rate(double fs_analysis) noexcept;
    void recompute_bpm_autocorr() noexcept;
    void recompute_key_from_chroma() noexcept;
    void publish_bg_analysis_telemetry() noexcept;
    [[nodiscard]] DjKeyEstimate read_published_key() const noexcept;
    void freeze_best_deck_a_phrase() noexcept;
    void resolve_smart_archetype_for_track_b() noexcept;
    static float soft_limit(float x) noexcept;

    double sample_rate_hz_{48000.0};
    bool prepared_{false};
    std::atomic<bool> background_analysis_offload_{false};

    // Pre-allocated 12-second rolling capture ring (native sample rate, stereo interleaved).
    std::vector<float> capture_ring_;
    std::size_t capture_capacity_frames_{0};
    std::size_t capture_write_pos_{0};
    std::size_t capture_valid_frames_{0};

    // Pre-allocated frozen beat-aligned Deck A natural phrase (up to 7.6 seconds — 8 or 16 full beats!).
    std::vector<float> deck_a_loop_;
    std::size_t deck_a_capacity_frames_{0};
    std::size_t deck_a_loop_frames_{0};
    std::size_t deck_a_beat_frames_{24000};
    double captured_bpm_{120.0};
    DjKeyEstimate captured_key_{};
    float captured_bpm_conf_{0.0f};
    double active_tempo_ratio_{1.0};

    // Stereo WSOLA pitch-preserving time-stretcher for Deck A.
    StereoWsola wsola_{};

    // Pre-allocated tempo-synced stereo ping-pong DJ echo delay line (1.5 seconds).
    std::vector<float> echo_buf_;
    std::size_t echo_capacity_frames_{0};
    std::size_t echo_write_pos_{0};
    std::size_t echo_delay_frames_{12000};

    // Pre-allocated 4-tap warm damped Stereo Hall Reverb (Schroeder/Moorer comb bank, zero heap allocs).
    struct DampedComb {
        std::vector<float> buf;
        std::size_t pos{0};
        float lp{0.0f};
        void prepare(std::size_t delay_samples) {
            buf.assign(std::max<std::size_t>(32u, delay_samples), 0.0f);
            pos = 0;
            lp = 0.0f;
        }
        void clear() noexcept {
            std::fill(buf.begin(), buf.end(), 0.0f);
            pos = 0;
            lp = 0.0f;
        }
        float tick(float in, float fb, float damp) noexcept {
            const float y = buf[pos];
            lp = y * (1.0f - damp) + lp * damp;
            buf[pos] = in + lp * fb;
            pos = (pos + 1u) % buf.size();
            return y;
        }
    };
    std::array<DampedComb, 4> rev_l_{};
    std::array<DampedComb, 4> rev_r_{};
    Biquad2 rev_send_hp_{};
    double prebloom_elapsed_sec_{0.0};
    bool has_rhythmic_pulse_{false};

    // Audio-thread-only lightweight ~4 kHz decimator -> lock-free SPSC ring (zero locks, zero allocs).
    std::size_t analysis_decim_{12};
    std::size_t analysis_decim_cnt_{0};
    float analysis_mid_accum_{0.0f};
    float analysis_side_accum_{0.0f};
    float analysis_full_sq_accum_{0.0f};
    AnalysisSpscRing<8192> analysis_ring_{};

    // Cross-thread control signals for background analyzer (reset/rate change + cached SQLite hint).
    std::atomic<double> pending_analysis_fs_{4000.0};
    std::atomic<std::uint64_t> analysis_reset_gen_{0};
    std::uint64_t bg_seen_reset_gen_{0};
    std::atomic<float> pending_hint_bpm_{0.0f};
    std::atomic<int> pending_hint_cnum_{0};
    std::atomic<char> pending_hint_clet_{'A'};
    std::atomic<std::uint64_t> hint_gen_{0};
    std::uint64_t bg_seen_hint_gen_{0};

    // Background-consumer-exclusive 100 Hz onset-flux BPM + energy + vocal + Chromagram Key state.
    double bg_fs_analysis_{4000.0};
    static constexpr std::size_t kOnsetRingSize = 1024u;
    std::array<float, kOnsetRingSize> onset_ring_{};
    std::size_t onset_write_{0};
    std::size_t onset_count_{0};
    std::size_t hop_frames_{40};
    std::size_t hop_accum_frames_{0};
    double hop_bass_sq_{0.0};
    double hop_full_sq_{0.0};
    double hop_mid_vocal_sq_{0.0};
    double hop_side_sq_{0.0};
    double bass_lp_state_{0.0};
    double bass_lp_coeff_{0.22};
    Biquad2 vocal_probe_bp_{};
    float prev_bass_rms_{0.0f};
    float prev_full_rms_{0.0f};
    float rolling_energy_rms_{0.0f};
    float short_energy_rms_{0.0f};
    float vocal_activity_{0.0f};
    std::size_t hops_since_bpm_calc_{0};
    float estimated_bpm_{120.0f};
    float bpm_confidence_{0.0f};

    static constexpr std::size_t kChromaBlockSize = 512u; // ~128 ms @ 4 kHz
    std::array<float, kChromaBlockSize> chroma_buf_{};
    std::size_t chroma_buf_pos_{0};
    std::array<std::array<double, 3>, 12> chroma_goertzel_coeff_{}; // Precomputed 2*cos(w)
    std::array<std::array<bool, 3>, 12> chroma_goertzel_valid_{};
    std::array<double, 12> smooth_chroma_{};
    int chroma_blocks_seen_{0};
    DjKeyEstimate estimated_key_{};

    // Published lock-free analysis telemetry (written by background consumer, read by audio/UI threads).
    std::atomic<float> pub_estimated_bpm_{120.0f};
    std::atomic<float> pub_bpm_confidence_{0.0f};
    std::atomic<int> pub_key_pitch_class_{0};
    std::atomic<bool> pub_key_is_minor_{true};
    std::atomic<int> pub_key_camelot_num_{8};
    std::atomic<char> pub_key_camelot_letter_{'A'};
    std::atomic<float> pub_key_confidence_{0.0f};
    std::atomic<float> pub_rolling_energy_rms_{0.0f};
    std::atomic<float> pub_short_energy_rms_{0.0f};
    std::atomic<float> pub_vocal_activity_{0.0f};
    std::atomic<int> pub_chroma_blocks_seen_{0};

    // Active DJ transition state.
    std::atomic<DjMixPhase> phase_{DjMixPhase::Idle};
    DjMixStyle requested_style_{DjMixStyle::SmartAuto};
    std::atomic<DjMixArchetype> active_archetype_{DjMixArchetype::BeatMatchedClubBlend};
    double blend_duration_sec_{7.0};
    double hold_elapsed_sec_{0.0};
    double blend_elapsed_sec_{0.0};
    bool track_b_hint_received_{false};
    bool saw_input_dip_{false};
    bool track_b_archetype_refined_{false};
    bool beat_phase_snapped_{false};
    std::size_t filter_update_countdown_{0};

    // Phase-coherent 3-band Linkwitz-Riley (LR4) isolator crossovers for BOTH decks + sweep filters.
    LinkwitzRiley3Band lr4_a_{};
    LinkwitzRiley3Band lr4_b_{};
    Biquad2 deck_a_sweep_hp_{};
    Biquad2 deck_a_sweep_lp_{};

    // Adaptive Mid-Side vocal-clash detector & smooth ducking envelope.
    Biquad2 track_b_vocal_bp_{};
    float track_b_vocal_env_{0.0f};
    std::atomic<float> vocal_duck_gain_{1.0f};

    // Smoothed live UI telemetry (atomic for safe cross-thread telemetry() reads).
    std::atomic<float> deck_a_level_{0.0f};
    std::atomic<float> deck_b_level_{0.0f};
    std::atomic<float> pub_progress_{0.0f};
    std::atomic<float> pub_wsola_stretch_{1.0f};
};

} // namespace betteram::core
