#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace betteram::core {

enum class DeckRole : std::uint8_t {
    PassThrough = 0, // 100% bit-exact zero-write idle mode
    OutgoingA = 1,   // Isolated outgoing item tap (Track A)
    IncomingB = 2,   // Isolated incoming item tap (Track B)
};

enum class TapTransitionArchetype : std::uint8_t {
    PassThrough = 0,       // No processing (bit-exact pass-through)
    BeatmatchBassSwap = 1, // True LR4 (24 dB/oct, 160 Hz) bass swap + equal-power + -3.5 dB @ 2.2 kHz vocal mid-carve
    CrossoverSweep = 2,    // Steep constant-power LPF down (20k -> 160 Hz) on A + HPF opening on B
    EchoOutThrow = 3,      // Beat-synced stereo ping-pong delay (1/2 or 3/4 beat, fb=0.52, darkening LPF+HPF) on A
    LoopRollDrop = 4,      // Pre-allocated ring buffer rolling 1 -> 1/2 -> 1/4 -> 1/8 bar w/ 3ms micro-xfade + rising HPF
    RhythmicStabTease = 5, // Upbeat close-BPM (>=105 BPM): on-beat rhythmic B swells + complementary A ducking
    SoftJoinBloom = 6,     // Soft/abrupt endings or loud jumps (>=6 dB): gentle LUFS gain trim + 2.8k->20k LPF bloom on B
};

[[nodiscard]] const char* tap_transition_archetype_label(TapTransitionArchetype archetype) noexcept;

struct TapTransitionConfig {
    DeckRole role{DeckRole::PassThrough};
    TapTransitionArchetype archetype{TapTransitionArchetype::BeatmatchBassSwap};
    double delay_sec{0.0};               // Pre-roll before blend starts (output stays 100% bit-exact zero-write!)
    double duration_sec{8.0};            // Total transition duration in seconds (clamped >= 0.1)
    double bass_swap_point{0.50};        // [0.35..0.65] downbeat-snapped bass swap midpoint
    double beat_period_sec{0.50};        // 60.0 / BPM, clamped [0.25..1.25]
    double target_tempo_ratio{1.0};      // [0.92..1.08] pitch-preserving Signalsmith Stretch speed ramp target
    float semitone_nudge{0.0f};          // [-1.0, 0.0, +1.0] Harmonic Key-Lock smooth pitch nudge on OutgoingA
    float loudness_jump_db{0.0f};        // Track B intro LUFS minus Track A outro LUFS (for SoftJoinBloom)
    float vocal_carve_depth_db{-3.5f};   // Vocal-collision peaking EQ dip at 2.2 kHz on OutgoingA
    bool enable_tempo_stretch{true};     // Engage Signalsmith Stretch when |target_tempo_ratio - 1.0| > 0.003
    bool enable_harmonic_key_lock{true}; // Engage Signalsmith Stretch ±1 semitone pitch lock when |semitone_nudge| > 0.01
    bool enable_spatial_handoff{true};   // Mid/Side smooth stereo/surround width sculpting across the blend
    bool is_spatial_atmos{false};        // True when this item is Dolby Atmos / multichannel spatial audio (>2ch)
    float atmos_gain_trim_db{0.0f};      // Smooth Atmos <-> Stereo loudness trim in dB ([-9..+9], ramps to 0 at end)
};

// Allocation-free real-time DJ Transition DSP engine for isolated per-item MTMultitrackAudioProcessingTap callbacks.
// Supports 44.1 / 48 / 96 / 192 kHz, mono/stereo/multi-channel, planar float32 & interleaved float32 / int16.
// - Call prepare(sr, ch) ONCE off the real-time audio thread (e.g. in tap_cb_prepare).
// - arm(), disarm(), and all process_*() methods perform ZERO heap allocations and are denormal-safe.
// - When role == PassThrough (or disarmed, or during delay_sec pre-roll, or after IncomingB completes),
//   output buffers are NEVER written (100% bit-exact zero-write pass-through).
class TapTransitionDsp {
public:
    TapTransitionDsp();
    ~TapTransitionDsp();

    TapTransitionDsp(const TapTransitionDsp&) = delete;
    TapTransitionDsp& operator=(const TapTransitionDsp&) = delete;
    TapTransitionDsp(TapTransitionDsp&&) = delete;
    TapTransitionDsp& operator=(TapTransitionDsp&&) = delete;

    // Pre-allocates all working memory (Signalsmith Stretch, FIFO, ping-pong echo, loop roll ring, scratch).
    // Safe to call again if sample rate or channel count changes (off the audio thread).
    void prepare(double sample_rate_hz, std::uint32_t channels);

    // Arms a DJ transition with zero heap allocations. Call from the audio thread (or synchronized before process_*).
    void arm(const TapTransitionConfig& config) noexcept;

    // Immediately disarms back to 100% bit-exact PassThrough with zero heap allocations.
    void disarm() noexcept;

    // Smoothly ramps an already-playing IncomingB fade-in back to 1.0 PassThrough over ramp_sec
    // (avoiding abrupt low-to-loud volume jumps on seek/skip/cancel), or disarms immediately if unplayed.
    void soft_disarm(double ramp_sec = 0.18) noexcept;

    // In-place processing entry points (zero RT heap allocations, 100% bit-exact zero-write when idle).
    void process_planar_f32(float* const* bufs, std::uint32_t ch, std::size_t frames) noexcept;
    void process_interleaved_f32(float* pcm, std::uint32_t ch, std::size_t frames) noexcept;
    void process_interleaved_i16(std::int16_t* pcm, std::uint32_t ch, std::size_t frames) noexcept;

    [[nodiscard]] bool is_done() const noexcept { return done_.load(std::memory_order_acquire); }
    [[nodiscard]] float progress() const noexcept { return progress_.load(std::memory_order_acquire); }
    [[nodiscard]] bool is_armed() const noexcept { return armed_.load(std::memory_order_acquire); }
    [[nodiscard]] DeckRole role() const noexcept { return role_.load(std::memory_order_acquire); }
    [[nodiscard]] TapTransitionArchetype archetype() const noexcept { return archetype_.load(std::memory_order_acquire); }
    [[nodiscard]] double sample_rate_hz() const noexcept { return sample_rate_hz_; }
    [[nodiscard]] std::uint32_t channels() const noexcept { return channels_; }
    [[nodiscard]] bool stretch_active() const noexcept { return stretch_engaged_; }

private:
    static constexpr std::uint32_t kMaxChannels = 16u; // Stereo (2), 5.1 (6), 7.1 (8), 7.1.4 (12), Atmos beds/objects (16)
    static constexpr std::size_t kMaxChunkFrames = 512u;

    // Cytomic / ZDF State-Variable Filter (unconditionally stable under rapid cutoff modulation, zero zipper noise).
    struct ZdfSvf {
        double g{0.1};
        double k{1.4142135623730951}; // 1 / Q (Butterworth = sqrt(2))
        double a1{0.0};
        double a2{0.0};
        double a3{0.0};
        double ic1eq{0.0};
        double ic2eq{0.0};

        void reset() noexcept { ic1eq = 0.0; ic2eq = 0.0; }
        void set_params(double freq_hz, double fs, double q = 0.7071067811865476) noexcept;
        void process(double v0, double& lp, double& bp, double& hp) noexcept;
        [[nodiscard]] double process_lp(double v0) noexcept;
        [[nodiscard]] double process_hp(double v0) noexcept;
    };

    // Peaking EQ biquad (RBJ audio EQ cookbook, double precision) for vocal-collision mid-carve.
    struct PeakEq {
        double b0{1.0}, b1{0.0}, b2{0.0}, a1{0.0}, a2{0.0};
        double z1{0.0}, z2{0.0};

        void reset() noexcept { z1 = 0.0; z2 = 0.0; }
        void set_peak(double freq_hz, double fs, double q, double gain_db) noexcept;
        [[nodiscard]] double process(double x) noexcept;
    };

    // True 4th-order Linkwitz-Riley (24 dB/oct, cascaded Butterworth) crossover at fc (default 160 Hz).
    // LP4 + HP4 sums to exact 0.00 dB flat magnitude with zero phase cancellation across all frequencies!
    struct LinkwitzRiley4 {
        ZdfSvf lp1;
        ZdfSvf lp2;
        ZdfSvf hp1;
        ZdfSvf hp2;

        void set_crossover(double freq_hz, double fs) noexcept;
        void reset() noexcept;
        void split(double in, double& low, double& high) noexcept;
    };

    struct StretchEngine; // Pimpl wrapper around vendored SignalsmithStretch (keeps public header lightweight)

    void reset_dsp_state_noalloc() noexcept;
    void process_chunk_planar(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames) noexcept;
    void capture_preroll_chunk(const float* const* ch_ptrs, std::uint32_t ch, std::size_t frames) noexcept;
    void apply_stretch_chunk(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double p_end) noexcept;
    void process_beatmatch_bass_swap(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double dp) noexcept;
    void process_crossover_sweep(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double dp) noexcept;
    void process_echo_out_throw(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double dp) noexcept;
    void process_loop_roll_drop(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double dp) noexcept;
    void process_rhythmic_stab_tease(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double dp) noexcept;
    void process_soft_join_bloom(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double dp) noexcept;
    void apply_spatial_handoff(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double dp) noexcept;
    void apply_atmos_loudness_trim(float* const* ch_ptrs, std::uint32_t ch, std::size_t frames, double p_start, double dp) noexcept;

    double sample_rate_hz_{48000.0};
    std::uint32_t channels_{2u};
    bool prepared_{false};

    TapTransitionConfig cfg_{};
    std::atomic<bool> armed_{false};
    std::atomic<bool> done_{false};
    std::atomic<float> progress_{0.0f};
    std::atomic<DeckRole> role_{DeckRole::PassThrough};
    std::atomic<TapTransitionArchetype> archetype_{TapTransitionArchetype::PassThrough};

    std::uint64_t elapsed_frames_{0};
    std::uint64_t delay_frames_{0};
    std::uint64_t duration_frames_{384000};
    double last_incoming_gain_{1.0};
    bool soft_disarm_active_{false};
    double soft_disarm_start_gain_{1.0};
    std::uint64_t soft_disarm_elapsed_{0};
    std::uint64_t soft_disarm_total_frames_{0};
    bool stretch_engaged_{false};
    bool stretch_primed_{false};
    double stretch_wet_env_{0.0};
    double stretch_frac_accum_{0.0};

    // Pre-allocated Signalsmith Stretch engine + planar input FIFO ring & scratch buffers (ZERO RT allocs!)
    std::unique_ptr<StretchEngine> stretch_;
    std::uint32_t stretch_channels_{2u};
    std::vector<float> stretch_fifo_; // [stretch_channels_ * stretch_fifo_cap_]
    std::size_t stretch_fifo_cap_{0};
    std::size_t stretch_fifo_write_{0};
    std::size_t stretch_fifo_read_{0};
    std::size_t stretch_fifo_count_{0};
    std::vector<float> stretch_in_scratch_;  // [stretch_channels_ * (kMaxChunkFrames * 2)]
    std::vector<float> stretch_out_scratch_; // [stretch_channels_ * kMaxChunkFrames]

    // Fixed scratch buffers for interleaved <-> planar conversion (ZERO RT allocs!)
    std::array<std::array<float, kMaxChunkFrames>, kMaxChannels> interleave_buf_{};

    // Per-channel filters (BeatmatchBassSwap LR4 + vocal carve, CrossoverSweep 4th-order SVF, SoftJoinBloom LPF, LoopRoll HPF)
    std::array<LinkwitzRiley4, kMaxChannels> lr4_{};
    std::array<PeakEq, kMaxChannels> vocal_eq_{};
    std::array<ZdfSvf, kMaxChannels> sweep_svf_1_{};
    std::array<ZdfSvf, kMaxChannels> sweep_svf_2_{};
    std::array<ZdfSvf, kMaxChannels> bloom_svf_{};
    std::array<ZdfSvf, kMaxChannels> tease_hp_{};
    std::size_t filter_stride_ctr_{0};

    // Pre-allocated N-Channel Stereo / Surround Ping-Pong Echo Delay Line (EchoOutThrow, up to 16ch Atmos!)
    std::vector<float> echo_buf_; // [channels_ * echo_cap_]
    std::size_t echo_cap_{0};
    std::size_t echo_write_{0};
    std::size_t echo_delay_l_{24000};
    std::size_t echo_delay_r_{24000};
    std::array<ZdfSvf, kMaxChannels> echo_fb_lp_{};
    std::array<ZdfSvf, kMaxChannels> echo_fb_hp_{};

    // Pre-allocated Loop Roll Capture Ring Buffer (LoopRollDrop, up to 4.5 s)
    std::vector<float> loop_ring_; // [kMaxChannels * loop_ring_cap_]
    std::size_t loop_ring_cap_{0};
    std::size_t loop_write_{0};
    std::size_t loop_captured_{0};
    bool loop_locked_{false};
    std::size_t loop_start_pos_{0};
    std::size_t loop_bar_frames_{96000};
    std::size_t loop_cur_len_{96000};
    std::size_t loop_read_offset_{0};
    int loop_stage_{0}; // 0=capture/dry, 1=1bar, 2=1/2bar, 3=1/4bar, 4=1/8bar
    std::size_t loop_xfade_frames_{144}; // 3 ms @ 48 kHz
    std::size_t loop_stage_xfade_rem_{0};
    std::size_t loop_prev_read_pos_{0};
};

} // namespace betteram::core
