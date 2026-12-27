#include "betteram/core/tap_transition_dsp.hpp"

#include "signalsmith_stretch_wrapper.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace betteram::core {

namespace {

constexpr double kPi = std::numbers::pi_v<double>;
constexpr double kTwoPi = 2.0 * kPi;
constexpr double kHalfPi = 0.5 * kPi;
constexpr double kButterworthQ = 0.7071067811865476;
constexpr std::size_t kFilterUpdateStride = 16u;

[[nodiscard]] inline double flush_denormal(double x) noexcept {
    return (std::fabs(x) < 1e-24) ? 0.0 : x;
}

[[nodiscard]] inline float flush_denormal_f32(float x) noexcept {
    return (std::fabs(x) < 1e-20f) ? 0.0f : x;
}

[[nodiscard]] inline float sanitize_f32(float x) noexcept {
    return std::isfinite(x) ? x : 0.0f;
}

[[nodiscard]] inline double smoothstep(double edge0, double edge1, double x) noexcept {
    if (edge1 <= edge0) return (x >= edge1) ? 1.0 : 0.0;
    const double t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

[[nodiscard]] inline double exp_sweep(double f_start, double f_end, double u) noexcept {
    const double t = std::clamp(u, 0.0, 1.0);
    const double a = std::max(10.0, f_start);
    const double b = std::max(10.0, f_end);
    return a * std::pow(b / a, t);
}

[[nodiscard]] inline double db_to_linear(double db) noexcept {
    return std::pow(10.0, db / 20.0);
}

[[nodiscard]] inline float soft_clip_f32(float x) noexcept {
    if (x > 1.0f || x < -1.0f) {
        return std::tanh(x);
    }
    return x;
}

// Standard ITU / Dolby channel layout (5.1 / 7.1 / 7.1.4): channel index 3 is LFE (sub-bass <= 120 Hz).
[[nodiscard]] inline bool is_lfe_channel(std::uint32_t c, std::uint32_t total_ch) noexcept {
    return (total_ch >= 6u) && (c == 3u);
}

} // namespace

const char* tap_transition_archetype_label(TapTransitionArchetype archetype) noexcept {
    switch (archetype) {
        case TapTransitionArchetype::PassThrough:
            return "Pass-Through";
        case TapTransitionArchetype::BeatmatchBassSwap:
            return "Beatmatch Bass-Swap";
        case TapTransitionArchetype::CrossoverSweep:
            return "Crossover Sweep";
        case TapTransitionArchetype::EchoOutThrow:
            return "Echo-Out Throw";
        case TapTransitionArchetype::LoopRollDrop:
            return "Loop Roll Drop";
        case TapTransitionArchetype::RhythmicStabTease:
            return "Rhythmic Stab Tease";
        case TapTransitionArchetype::SoftJoinBloom:
            return "Soft Join Bloom";
    }
    return "Beatmatch Bass-Swap";
}

// --- Cytomic ZDF State Variable Filter ---

void TapTransitionDsp::ZdfSvf::set_params(double freq_hz, double fs, double q) noexcept {
    if (fs <= 0.0) return;
    const double fc = std::clamp(freq_hz, 12.0, fs * 0.44);
    g = std::tan(kPi * fc / fs);
    k = 1.0 / std::clamp(q, 0.25, 12.0);
    a1 = 1.0 / (1.0 + g * (g + k));
    a2 = g * a1;
    a3 = g * a2;
}

void TapTransitionDsp::ZdfSvf::process(double v0, double& lp, double& bp, double& hp) noexcept {
    const double v3 = v0 - ic2eq;
    const double v1 = a1 * ic1eq + a2 * v3;
    const double v2 = ic2eq + a2 * ic1eq + a3 * v3;
    ic1eq = flush_denormal(2.0 * v1 - ic1eq);
    ic2eq = flush_denormal(2.0 * v2 - ic2eq);
    lp = v2;
    bp = v1;
    hp = v0 - k * v1 - v2;
}

double TapTransitionDsp::ZdfSvf::process_lp(double v0) noexcept {
    double lp = 0.0, bp = 0.0, hp = 0.0;
    process(v0, lp, bp, hp);
    return lp;
}

double TapTransitionDsp::ZdfSvf::process_hp(double v0) noexcept {
    double lp = 0.0, bp = 0.0, hp = 0.0;
    process(v0, lp, bp, hp);
    return hp;
}

// --- Peaking EQ ---

void TapTransitionDsp::PeakEq::set_peak(double freq_hz, double fs, double q, double gain_db) noexcept {
    if (fs <= 0.0) return;
    const double fc = std::clamp(freq_hz, 40.0, fs * 0.44);
    const double A = std::pow(10.0, std::clamp(gain_db, -18.0, 12.0) / 40.0);
    const double w0 = kTwoPi * fc / fs;
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * std::clamp(q, 0.3, 8.0));
    const double a0 = 1.0 + alpha / A;
    b0 = (1.0 + alpha * A) / a0;
    b1 = (-2.0 * cw0) / a0;
    b2 = (1.0 - alpha * A) / a0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha / A) / a0;
}

double TapTransitionDsp::PeakEq::process(double x) noexcept {
    const double y = b0 * x + z1;
    z1 = flush_denormal(b1 * x - a1 * y + z2);
    z2 = flush_denormal(b2 * x - a2 * y);
    return y;
}

// --- True 4th-Order Linkwitz-Riley (24 dB/oct) Crossover ---

void TapTransitionDsp::LinkwitzRiley4::set_crossover(double freq_hz, double fs) noexcept {
    lp1.set_params(freq_hz, fs, kButterworthQ);
    lp2.set_params(freq_hz, fs, kButterworthQ);
    hp1.set_params(freq_hz, fs, kButterworthQ);
    hp2.set_params(freq_hz, fs, kButterworthQ);
}

void TapTransitionDsp::LinkwitzRiley4::reset() noexcept {
    lp1.reset();
    lp2.reset();
    hp1.reset();
    hp2.reset();
}

void TapTransitionDsp::LinkwitzRiley4::split(double in, double& low, double& high) noexcept {
    low = lp2.process_lp(lp1.process_lp(in));
    high = hp2.process_hp(hp1.process_hp(in));
}

// --- Signalsmith Stretch Pimpl ---

struct TapTransitionDsp::StretchEngine {
    signalsmith::stretch::SignalsmithStretch<float> impl{0x1ADE0001L};
    int block_samples{3072};
    int interval_samples{768};
    int configured_channels{2};
};

// --- TapTransitionDsp Lifecycle ---

TapTransitionDsp::TapTransitionDsp() = default;
TapTransitionDsp::~TapTransitionDsp() = default;

void TapTransitionDsp::prepare(double sample_rate_hz, std::uint32_t channels) {
    sample_rate_hz_ = std::clamp(sample_rate_hz, 8000.0, 384000.0);
    channels_ = std::clamp(channels, 1u, kMaxChannels);
    stretch_channels_ = std::clamp(channels_, 1u, 2u);

    // 1. Pre-allocate Signalsmith Stretch (zero RT allocs after prepare!)
    if (!stretch_) {
        stretch_ = std::make_unique<StretchEngine>();
    }
    const int blk = std::max(512, static_cast<int>(std::lround(sample_rate_hz_ * 0.064)));
    const int ivl = std::max(128, blk / 4);
    stretch_->block_samples = blk;
    stretch_->interval_samples = ivl;
    stretch_->configured_channels = static_cast<int>(stretch_channels_);
    stretch_->impl.configure(stretch_->configured_channels, blk, ivl, /*splitComputation=*/true);

    stretch_fifo_cap_ = std::max<std::size_t>(4096u, static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 2.5)));
    stretch_fifo_.assign(static_cast<std::size_t>(stretch_channels_) * stretch_fifo_cap_, 0.0f);
    stretch_in_scratch_.assign(static_cast<std::size_t>(stretch_channels_) * (kMaxChunkFrames * 2u), 0.0f);
    stretch_out_scratch_.assign(static_cast<std::size_t>(stretch_channels_) * kMaxChunkFrames, 0.0f);

    // 2. Pre-allocate N-Channel Surround/Stereo Ping-Pong Echo Delay Line (1.0 second capacity >= 0.75s max delay)
    echo_cap_ = std::max<std::size_t>(2048u, static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 1.0)));
    echo_buf_.assign(static_cast<std::size_t>(channels_) * echo_cap_, 0.0f);

    // 3. Pre-allocate Loop Roll Capture Ring Buffer (4.5 seconds capacity for full bar even at 60 BPM)
    loop_ring_cap_ = std::max<std::size_t>(4096u, static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 4.5)));
    loop_ring_.assign(static_cast<std::size_t>(channels_) * loop_ring_cap_, 0.0f);
    loop_xfade_frames_ = std::max<std::size_t>(32u, static_cast<std::size_t>(std::lround(sample_rate_hz_ * 0.003)));

    // 4. Initialize filters
    for (std::uint32_t c = 0; c < kMaxChannels; ++c) {
        lr4_[c].set_crossover(160.0, sample_rate_hz_);
        vocal_eq_[c].set_peak(2200.0, sample_rate_hz_, 1.1, 0.0);
        sweep_svf_1_[c].set_params(20000.0, sample_rate_hz_, 0.78);
        sweep_svf_2_[c].set_params(20000.0, sample_rate_hz_, 0.78);
        bloom_svf_[c].set_params(2800.0, sample_rate_hz_, kButterworthQ);
        tease_hp_[c].set_params(220.0, sample_rate_hz_, kButterworthQ);
        echo_fb_lp_[c].set_params(5200.0, sample_rate_hz_, kButterworthQ);
        echo_fb_hp_[c].set_params(240.0, sample_rate_hz_, kButterworthQ);
    }

    prepared_ = true;
    disarm();
}

void TapTransitionDsp::reset_dsp_state_noalloc() noexcept {
    elapsed_frames_ = 0u;
    last_incoming_gain_ = 1.0;
    soft_disarm_active_ = false;
    soft_disarm_start_gain_ = 1.0;
    soft_disarm_elapsed_ = 0u;
    soft_disarm_total_frames_ = 0u;
    stretch_primed_ = false;
    stretch_wet_env_ = 0.0;
    stretch_frac_accum_ = 0.0;
    stretch_fifo_write_ = 0u;
    stretch_fifo_read_ = 0u;
    stretch_fifo_count_ = 0u;

    if (stretch_) {
        stretch_->impl.reset();
        stretch_->impl.setTransposeFactor(1.0f);
    }

    for (std::uint32_t c = 0; c < kMaxChannels; ++c) {
        lr4_[c].reset();
        vocal_eq_[c].reset();
        sweep_svf_1_[c].reset();
        sweep_svf_2_[c].reset();
        bloom_svf_[c].reset();
        tease_hp_[c].reset();
        echo_fb_lp_[c].reset();
        echo_fb_hp_[c].reset();
    }
    filter_stride_ctr_ = 0u;

    std::fill(echo_buf_.begin(), echo_buf_.end(), 0.0f);
    echo_write_ = 0u;

    loop_write_ = 0u;
    loop_captured_ = 0u;
    loop_locked_ = false;
    loop_start_pos_ = 0u;
    loop_read_offset_ = 0u;
    loop_stage_ = 0;
    loop_stage_xfade_rem_ = 0u;
    loop_prev_read_pos_ = 0u;
}

void TapTransitionDsp::arm(const TapTransitionConfig& config) noexcept {
    if (!prepared_) return;

    cfg_ = config;
    cfg_.delay_sec = std::max(0.0, std::isfinite(config.delay_sec) ? config.delay_sec : 0.0);
    cfg_.duration_sec = std::clamp(std::isfinite(config.duration_sec) ? config.duration_sec : 8.0, 0.1, 60.0);
    cfg_.bass_swap_point = std::clamp(std::isfinite(config.bass_swap_point) ? config.bass_swap_point : 0.50, 0.35, 0.65);
    cfg_.beat_period_sec = std::clamp(std::isfinite(config.beat_period_sec) ? config.beat_period_sec : 0.50, 0.25, 1.25);
    cfg_.target_tempo_ratio = std::clamp(std::isfinite(config.target_tempo_ratio) ? config.target_tempo_ratio : 1.0, 0.92, 1.08);
    cfg_.semitone_nudge = std::clamp(std::isfinite(config.semitone_nudge) ? config.semitone_nudge : 0.0f, -2.0f, 2.0f);
    cfg_.loudness_jump_db = std::clamp(std::isfinite(config.loudness_jump_db) ? config.loudness_jump_db : 0.0f, -24.0f, 24.0f);
    cfg_.vocal_carve_depth_db = std::clamp(std::isfinite(config.vocal_carve_depth_db) ? config.vocal_carve_depth_db : -3.5f, -12.0f, 0.0f);
    cfg_.atmos_gain_trim_db = std::clamp(std::isfinite(config.atmos_gain_trim_db) ? config.atmos_gain_trim_db : 0.0f, -9.0f, 9.0f);

    if (cfg_.role == DeckRole::PassThrough || cfg_.archetype == TapTransitionArchetype::PassThrough) {
        disarm();
        return;
    }

    reset_dsp_state_noalloc();

    delay_frames_ = static_cast<std::uint64_t>(std::llround(cfg_.delay_sec * sample_rate_hz_));
    duration_frames_ = std::max<std::uint64_t>(1u, static_cast<std::uint64_t>(std::llround(cfg_.duration_sec * sample_rate_hz_)));

    // Engage Signalsmith Stretch on OutgoingA for stereo/mono streams (keep multichannel Atmos beds
    // phase-locked across all 6-16 channels without stereo-only STFT phase skew!).
    const bool want_tempo = cfg_.enable_tempo_stretch && (std::abs(cfg_.target_tempo_ratio - 1.0) > 0.003);
    const bool want_pitch = cfg_.enable_harmonic_key_lock && (std::abs(cfg_.semitone_nudge) > 0.01f);
    stretch_engaged_ = (cfg_.role == DeckRole::OutgoingA) && (channels_ <= 2u) && !cfg_.is_spatial_atmos &&
                       (want_tempo || want_pitch) && (stretch_ != nullptr);

    // Configure Beat-Synced Stereo/Surround Ping-Pong Echo delay (1/2 or 3/4 beat clamped 0.25..0.75s)
    double echo_sec = cfg_.beat_period_sec * 0.75;
    if (echo_sec > 0.75) {
        echo_sec = cfg_.beat_period_sec * 0.50;
    }
    echo_sec = std::clamp(echo_sec, 0.25, 0.75);
    const std::size_t max_echo = (echo_cap_ > 128u) ? (echo_cap_ - 64u) : 64u;
    echo_delay_l_ = std::clamp(static_cast<std::size_t>(std::lround(echo_sec * sample_rate_hz_)), static_cast<std::size_t>(64u), max_echo);
    echo_delay_r_ = std::clamp(static_cast<std::size_t>(std::lround(echo_sec * 0.94 * sample_rate_hz_)), static_cast<std::size_t>(64u), max_echo);
    for (std::uint32_t c = 0; c < kMaxChannels; ++c) {
        echo_fb_lp_[c].set_params(5200.0, sample_rate_hz_, kButterworthQ);
        echo_fb_hp_[c].set_params(240.0, sample_rate_hz_, kButterworthQ);
    }

    // Configure initial archetype filter states so frame 0 has zero transient jump
    for (std::uint32_t c = 0; c < kMaxChannels; ++c) {
        lr4_[c].set_crossover(160.0, sample_rate_hz_);
        vocal_eq_[c].set_peak(2200.0, sample_rate_hz_, 1.1, 0.0);
        if (cfg_.archetype == TapTransitionArchetype::CrossoverSweep) {
            const double start_f = (cfg_.role == DeckRole::OutgoingA) ? 20000.0 : 4800.0;
            sweep_svf_1_[c].set_params(start_f, sample_rate_hz_, 0.78);
            sweep_svf_2_[c].set_params(start_f, sample_rate_hz_, 0.78);
        } else if (cfg_.archetype == TapTransitionArchetype::LoopRollDrop) {
            sweep_svf_1_[c].set_params(40.0, sample_rate_hz_, 1.05);
            sweep_svf_2_[c].set_params(40.0, sample_rate_hz_, 1.05);
        } else if (cfg_.archetype == TapTransitionArchetype::SoftJoinBloom) {
            const double start_f = (cfg_.role == DeckRole::IncomingB) ? 2800.0 : 20000.0;
            bloom_svf_[c].set_params(start_f, sample_rate_hz_, kButterworthQ);
        } else if (cfg_.archetype == TapTransitionArchetype::RhythmicStabTease) {
            const double start_f = (cfg_.role == DeckRole::IncomingB) ? 240.0 : 60.0;
            tease_hp_[c].set_params(start_f, sample_rate_hz_, kButterworthQ);
        }
    }

    // Configure bar length for LoopRollDrop
    const double raw_bar_sec = std::min(cfg_.beat_period_sec * 4.0, cfg_.duration_sec * 0.45);
    const std::size_t max_bar = (loop_ring_cap_ > 256u) ? (loop_ring_cap_ - 128u) : 512u;
    loop_bar_frames_ = std::clamp(
        static_cast<std::size_t>(std::lround(raw_bar_sec * sample_rate_hz_)),
        loop_xfade_frames_ * 8u,
        max_bar);
    loop_cur_len_ = loop_bar_frames_;

    role_.store(cfg_.role, std::memory_order_release);
    archetype_.store(cfg_.archetype, std::memory_order_release);
    progress_.store(0.0f, std::memory_order_release);
    done_.store(false, std::memory_order_release);
    armed_.store(true, std::memory_order_release);
}

void TapTransitionDsp::disarm() noexcept {
    armed_.store(false, std::memory_order_release);
    done_.store(false, std::memory_order_release);
    progress_.store(0.0f, std::memory_order_release);
    role_.store(DeckRole::PassThrough, std::memory_order_release);
    archetype_.store(TapTransitionArchetype::PassThrough, std::memory_order_release);
    cfg_.role = DeckRole::PassThrough;
    cfg_.archetype = TapTransitionArchetype::PassThrough;
    stretch_engaged_ = false;
    elapsed_frames_ = 0u;
    last_incoming_gain_ = 1.0;
    soft_disarm_active_ = false;
    soft_disarm_start_gain_ = 1.0;
    soft_disarm_elapsed_ = 0u;
    soft_disarm_total_frames_ = 0u;
}

void TapTransitionDsp::soft_disarm(double ramp_sec) noexcept {
    if (!prepared_ || !armed_.load(std::memory_order_acquire) ||
        cfg_.role != DeckRole::IncomingB ||
        elapsed_frames_ == 0u ||
        progress_.load(std::memory_order_acquire) >= 0.98f ||
        last_incoming_gain_ >= 0.95) {
        disarm();
        return;
    }
    if (soft_disarm_active_) {
        return;
    }
    const double clamped_sec = std::clamp(std::isfinite(ramp_sec) ? ramp_sec : 0.18, 0.02, 0.50);
    soft_disarm_active_ = true;
    soft_disarm_start_gain_ = std::clamp(last_incoming_gain_, 0.02, 0.98);
    soft_disarm_elapsed_ = 0u;
    soft_disarm_total_frames_ = std::max<std::uint64_t>(
        1u, static_cast<std::uint64_t>(std::llround(clamped_sec * sample_rate_hz_)));
    stretch_engaged_ = false;
}

// --- Read-Only Pre-Roll Capture (During delay_sec: ZERO writes to output buffers!) ---

void TapTransitionDsp::capture_preroll_chunk(
    const float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames) noexcept {
    if (stretch_engaged_ && stretch_fifo_cap_ > 0u) {
        const std::uint32_t sc = std::min(ch, stretch_channels_);
        for (std::size_t i = 0; i < frames; ++i) {
            if (stretch_fifo_count_ >= stretch_fifo_cap_) {
                stretch_fifo_read_ = (stretch_fifo_read_ + 1u) % stretch_fifo_cap_;
                --stretch_fifo_count_;
            }
            for (std::uint32_t c = 0; c < sc; ++c) {
                stretch_fifo_[static_cast<std::size_t>(c) * stretch_fifo_cap_ + stretch_fifo_write_] =
                    sanitize_f32(ch_ptrs[c][i]);
            }
            stretch_fifo_write_ = (stretch_fifo_write_ + 1u) % stretch_fifo_cap_;
            ++stretch_fifo_count_;
        }
    }

    if (cfg_.archetype == TapTransitionArchetype::LoopRollDrop &&
        cfg_.role == DeckRole::OutgoingA &&
        loop_ring_cap_ > 0u) {
        const std::uint32_t lc = std::min(ch, channels_);
        for (std::size_t i = 0; i < frames; ++i) {
            for (std::uint32_t c = 0; c < lc; ++c) {
                loop_ring_[static_cast<std::size_t>(c) * loop_ring_cap_ + loop_write_] =
                    sanitize_f32(ch_ptrs[c][i]);
            }
            loop_write_ = (loop_write_ + 1u) % loop_ring_cap_;
            if (loop_captured_ < loop_ring_cap_) {
                ++loop_captured_;
            }
        }
    }
}

// --- Signalsmith Stretch Tempo Ramp + Harmonic Key-Lock ---

void TapTransitionDsp::apply_stretch_chunk(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double p_end) noexcept {
    if (!stretch_engaged_ || !stretch_ || stretch_fifo_cap_ == 0u || frames == 0u) return;

    const std::uint32_t sc = std::min(ch, stretch_channels_);
    const double p_mid = 0.5 * (p_start + p_end);

    // 1. Push incoming frames into pre-allocated planar FIFO
    for (std::size_t i = 0; i < frames; ++i) {
        if (stretch_fifo_count_ >= stretch_fifo_cap_) {
            stretch_fifo_read_ = (stretch_fifo_read_ + 1u) % stretch_fifo_cap_;
            --stretch_fifo_count_;
        }
        for (std::uint32_t c = 0; c < sc; ++c) {
            stretch_fifo_[static_cast<std::size_t>(c) * stretch_fifo_cap_ + stretch_fifo_write_] =
                sanitize_f32(ch_ptrs[c][i]);
        }
        stretch_fifo_write_ = (stretch_fifo_write_ + 1u) % stretch_fifo_cap_;
        ++stretch_fifo_count_;
    }

    // 2. Smoothly ramp tempo ratio 1.0 -> target_tempo_ratio & Harmonic Key-Lock semitone nudge
    const double ratio_s = smoothstep(0.0, 1.0, p_mid);
    const double cur_ratio = cfg_.enable_tempo_stretch
        ? (1.0 + (cfg_.target_tempo_ratio - 1.0) * ratio_s)
        : 1.0;

    const double key_s = smoothstep(0.0, 0.30, p_mid);
    const float cur_semi = cfg_.enable_harmonic_key_lock
        ? static_cast<float>(cfg_.semitone_nudge * key_s)
        : 0.0f;
    stretch_->impl.setTransposeSemitones(cur_semi, static_cast<float>(8000.0 / sample_rate_hz_));

    // 3. Determine causal input frame count to pop from FIFO
    const double want_f = static_cast<double>(frames) * cur_ratio + stretch_frac_accum_;
    std::size_t want_in = static_cast<std::size_t>(std::max(1.0, std::floor(want_f)));
    stretch_frac_accum_ = want_f - static_cast<double>(want_in);

    const std::size_t max_in = kMaxChunkFrames * 2u - 1u;
    if (want_in > max_in) {
        want_in = max_in;
        stretch_frac_accum_ = 0.0;
    }
    if (want_in > stretch_fifo_count_) {
        want_in = stretch_fifo_count_;
        stretch_frac_accum_ = 0.0;
    }
    if (want_in == 0u) return;

    // 4. Copy want_in frames from FIFO into planar scratch buffer
    const std::size_t in_stride = kMaxChunkFrames * 2u;
    const std::size_t out_stride = kMaxChunkFrames;
    float* in_ptrs[2]{
        stretch_in_scratch_.data(),
        (stretch_channels_ > 1u) ? (stretch_in_scratch_.data() + in_stride) : stretch_in_scratch_.data()
    };
    float* out_ptrs[2]{
        stretch_out_scratch_.data(),
        (stretch_channels_ > 1u) ? (stretch_out_scratch_.data() + out_stride) : stretch_out_scratch_.data()
    };

    for (std::size_t i = 0; i < want_in; ++i) {
        for (std::uint32_t c = 0; c < sc; ++c) {
            in_ptrs[c][i] = stretch_fifo_[static_cast<std::size_t>(c) * stretch_fifo_cap_ + stretch_fifo_read_];
        }
        if (sc == 1u && stretch_channels_ == 2u) {
            in_ptrs[1][i] = in_ptrs[0][i];
        }
        stretch_fifo_read_ = (stretch_fifo_read_ + 1u) % stretch_fifo_cap_;
        --stretch_fifo_count_;
    }

    // 5. Run Signalsmith Stretch (zero RT allocations!)
    stretch_->impl.process(in_ptrs, static_cast<int>(want_in), out_ptrs, static_cast<int>(frames));

    // 6. Click-free 30ms equal-power wet-in blend from dry -> stretched
    const double wet_step = 1.0 / std::max(64.0, sample_rate_hz_ * 0.030);
    for (std::size_t i = 0; i < frames; ++i) {
        if (stretch_wet_env_ < 1.0) {
            stretch_wet_env_ = std::min(1.0, stretch_wet_env_ + wet_step);
            const float g_dry = static_cast<float>(std::cos(stretch_wet_env_ * kHalfPi));
            const float g_wet = static_cast<float>(std::sin(stretch_wet_env_ * kHalfPi));
            for (std::uint32_t c = 0; c < sc; ++c) {
                ch_ptrs[c][i] = flush_denormal_f32(sanitize_f32(ch_ptrs[c][i]) * g_dry + sanitize_f32(out_ptrs[c][i]) * g_wet);
            }
        } else {
            for (std::uint32_t c = 0; c < sc; ++c) {
                ch_ptrs[c][i] = flush_denormal_f32(sanitize_f32(out_ptrs[c][i]));
            }
        }
    }
}

// --- Archetype 1: BeatmatchBassSwap (True LR4 160 Hz + Equal-Power + -3.5 dB @ 2.2 kHz Vocal Carve) ---

void TapTransitionDsp::process_beatmatch_bass_swap(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double dp) noexcept {
    const bool is_a = (cfg_.role == DeckRole::OutgoingA);
    const double swap_center = cfg_.bass_swap_point;
    constexpr double kSwapHalfWidth = 0.06; // Smooth 12% swap window (~1 beat)
    const double swap_lo = std::max(0.05, swap_center - kSwapHalfWidth);
    const double swap_hi = std::min(0.95, swap_center + kSwapHalfWidth);

    for (std::size_t i = 0; i < frames; ++i) {
        const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);

        if (is_a && (filter_stride_ctr_++ % kFilterUpdateStride) == 0u) {
            // Smooth vocal-collision mid-carve at 2.2 kHz on A as B enters
            const double carve_u = smoothstep(0.12, 0.55, p);
            const double carve_db = static_cast<double>(cfg_.vocal_carve_depth_db) * carve_u;
            for (std::uint32_t c = 0; c < ch; ++c) {
                vocal_eq_[c].set_peak(2200.0, sample_rate_hz_, 1.1, carve_db);
            }
        }

        const double swap_u = smoothstep(swap_lo, swap_hi, p);
        double low_gain = 1.0;
        double high_gain = 1.0;
        if (is_a) {
            high_gain = std::cos(p * kHalfPi);
            low_gain = std::cos(swap_u * kHalfPi);
        } else {
            high_gain = std::sin(p * kHalfPi);
            low_gain = std::sin(swap_u * kHalfPi);
        }

        // Smooth dry -> LR4 micro-crossfade on OutgoingA frame 0 (and LR4 -> dry before IncomingB
        // returns to PassThrough at p=1.0) so cold LR4 filter phase never emits a start/end click.
        const double wet_a = smoothstep(0.0, 0.015, p);
        const double dry_b_end = smoothstep(0.96, 1.0, p);

        for (std::uint32_t c = 0; c < ch; ++c) {
            const double x = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
            if (is_lfe_channel(c, ch)) {
                // Dolby/ITU LFE channel (sub-bass only): follow bass-swap envelope cleanly without vocal EQ or HPF!
                ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(x * low_gain));
                continue;
            }
            double low = 0.0;
            double high = 0.0;
            lr4_[c].split(x, low, high);
            if (is_a) {
                high = vocal_eq_[c].process(high);
            }
            double y = low * low_gain + high * high_gain;
            if (is_a && wet_a < 1.0) {
                y = (x * high_gain) * (1.0 - wet_a) + y * wet_a;
            } else if (!is_a && dry_b_end > 0.0) {
                y = y * (1.0 - dry_b_end) + (x * high_gain) * dry_b_end;
            }
            ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(y));
        }
    }
}

// --- Archetype 2: CrossoverSweep (Steep LPF 20k->160 Hz on A + Moving HPF Opening on B) ---

void TapTransitionDsp::process_crossover_sweep(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double dp) noexcept {
    const bool is_a = (cfg_.role == DeckRole::OutgoingA);

    for (std::size_t i = 0; i < frames; ++i) {
        const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);

        if ((filter_stride_ctr_++ % kFilterUpdateStride) == 0u) {
            if (is_a) {
                // Moving 4th-order LPF sweeping down 20 kHz -> 160 Hz
                const double fc = exp_sweep(20000.0, 160.0, smoothstep(0.0, 0.92, p));
                for (std::uint32_t c = 0; c < ch; ++c) {
                    sweep_svf_1_[c].set_params(fc, sample_rate_hz_, 0.78);
                    sweep_svf_2_[c].set_params(fc, sample_rate_hz_, 0.78);
                }
            } else {
                // Moving 4th-order HPF opening cleanly from bright highs (4800 Hz) down past 160 Hz -> 20 Hz
                const double fc = exp_sweep(4800.0, 20.0, smoothstep(0.0, 0.90, p));
                for (std::uint32_t c = 0; c < ch; ++c) {
                    sweep_svf_1_[c].set_params(fc, sample_rate_hz_, 0.78);
                    sweep_svf_2_[c].set_params(fc, sample_rate_hz_, 0.78);
                }
            }
        }

        const double gain = is_a ? std::cos(p * kHalfPi) : std::sin(p * kHalfPi);
        // Smoothly crossfade filter wet -> pure dry at end of B (and dry -> filter wet at start of A) for 0 click
        const double wet_a = smoothstep(0.0, 0.04, p);
        const double dry_b_end = smoothstep(0.88, 1.0, p);

        for (std::uint32_t c = 0; c < ch; ++c) {
            const double x = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
            if (is_lfe_channel(c, ch)) {
                ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(x * gain));
                continue;
            }
            double y = x;
            if (is_a) {
                const double lp = sweep_svf_2_[c].process_lp(sweep_svf_1_[c].process_lp(x));
                y = (x * (1.0 - wet_a) + lp * wet_a) * gain;
            } else {
                const double hp = sweep_svf_2_[c].process_hp(sweep_svf_1_[c].process_hp(x));
                y = (hp * (1.0 - dry_b_end) + x * dry_b_end) * gain;
            }
            ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(y));
        }
    }
}

// --- Archetype 3: EchoOutThrow (Beat-Synced Stereo Ping-Pong Delay on A + Clean Drop Entry on B) ---

void TapTransitionDsp::process_echo_out_throw(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double dp) noexcept {
    const bool is_a = (cfg_.role == DeckRole::OutgoingA);

    if (!is_a) {
        // IncomingB: enters cleanly underneath A's ringing stereo echo tail
        for (std::size_t i = 0; i < frames; ++i) {
            const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);
            const double entry_u = smoothstep(0.14, 0.56, p);
            const double high_g = std::sin(entry_u * kHalfPi);
            const double low_u = smoothstep(0.28, 0.62, p);
            const double low_g = std::sin(low_u * kHalfPi);
            for (std::uint32_t c = 0; c < ch; ++c) {
                const double x = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
                double low = 0.0, high = 0.0;
                lr4_[c].split(x, low, high);
                ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(low * low_g + high * high_g));
            }
        }
        return;
    }

    // OutgoingA: N-Channel Stereo/Surround ping-pong echo throw catching A's phrase & ringing over B!
    const std::size_t cap = echo_cap_;
    const std::uint32_t ec = std::min(ch, channels_);
    if (cap < 128u || ec == 0u || echo_buf_.size() < static_cast<std::size_t>(ec) * cap) return;

    constexpr double kFeedback = 0.52;
    for (std::size_t i = 0; i < frames; ++i) {
        const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);

        if ((filter_stride_ctr_++ % kFilterUpdateStride) == 0u) {
            // Progressive darkening in the echo feedback loop (5200 Hz -> 1800 Hz)
            const double lp_fc = exp_sweep(5200.0, 1800.0, p);
            for (std::uint32_t c = 0; c < ec; ++c) {
                echo_fb_lp_[c].set_params(lp_fc, sample_rate_hz_, kButterworthQ);
            }
        }

        const double send_in = smoothstep(0.0, 0.18, p);
        const double send_out = 1.0 - smoothstep(0.42, 0.56, p);
        const double send_gain = 0.78 * send_in * send_out;

        const double dry_u = smoothstep(0.24, 0.56, p);
        const double dry_gain = std::cos(dry_u * kHalfPi);

        const double tail_u = smoothstep(0.88, 1.0, p);
        const double tail_fade = std::cos(tail_u * kHalfPi);

        const std::size_t rl = (echo_write_ + cap - echo_delay_l_) % cap;
        const std::size_t rr = (echo_write_ + cap - echo_delay_r_) % cap;

        auto process_echo_pair = [&](std::uint32_t cl, std::uint32_t cr) {
            const double in_l = static_cast<double>(sanitize_f32(ch_ptrs[cl][i]));
            const double in_r = static_cast<double>(sanitize_f32(ch_ptrs[cr][i]));
            const std::size_t base_l = static_cast<std::size_t>(cl) * cap;
            const std::size_t base_r = static_cast<std::size_t>(cr) * cap;
            const double dl = static_cast<double>(echo_buf_[base_l + rl]);
            const double dr = static_cast<double>(echo_buf_[base_r + rr]);
            const double fl = echo_fb_hp_[cl].process_hp(echo_fb_lp_[cl].process_lp(dl));
            const double fr = echo_fb_hp_[cr].process_hp(echo_fb_lp_[cr].process_lp(dr));
            echo_buf_[base_l + echo_write_] = static_cast<float>(flush_denormal(in_l * send_gain + fr * kFeedback));
            echo_buf_[base_r + echo_write_] = static_cast<float>(flush_denormal(in_r * send_gain + fl * kFeedback));
            ch_ptrs[cl][i] = soft_clip_f32(flush_denormal_f32(static_cast<float>(in_l * dry_gain + fl * 0.88 * tail_fade)));
            ch_ptrs[cr][i] = soft_clip_f32(flush_denormal_f32(static_cast<float>(in_r * dry_gain + fr * 0.88 * tail_fade)));
        };

        auto process_echo_mono = [&](std::uint32_t c) {
            const double in_c = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
            const std::size_t base_c = static_cast<std::size_t>(c) * cap;
            const double dc = static_cast<double>(echo_buf_[base_c + rl]);
            const double fc = echo_fb_hp_[c].process_hp(echo_fb_lp_[c].process_lp(dc));
            echo_buf_[base_c + echo_write_] = static_cast<float>(flush_denormal(in_c * send_gain * 0.75 + fc * kFeedback));
            ch_ptrs[c][i] = soft_clip_f32(flush_denormal_f32(static_cast<float>(in_c * dry_gain + fc * 0.72 * tail_fade)));
        };

        if (ec == 1u) {
            process_echo_mono(0u);
        } else {
            // Front L/R ping-pong
            process_echo_pair(0u, 1u);
            if (ec >= 6u) {
                // ITU / Dolby Atmos 5.1 / 7.1 / 7.1.4 / 16ch:
                // ch 2 = Center (mono echo), ch 3 = LFE (clean dry fade, no muddy sub-bass echo!),
                // ch 4..ec-1 = Surround / Rear / Height L/R ping-pong pairs!
                process_echo_mono(2u);
                ch_ptrs[3][i] = flush_denormal_f32(static_cast<float>(static_cast<double>(sanitize_f32(ch_ptrs[3][i])) * dry_gain));
                for (std::uint32_t c = 4u; c < ec; c += 2u) {
                    if (c + 1u < ec) {
                        process_echo_pair(c, c + 1u);
                    } else {
                        process_echo_mono(c);
                    }
                }
            } else {
                for (std::uint32_t c = 2u; c < ec; c += 2u) {
                    if (c + 1u < ec) {
                        process_echo_pair(c, c + 1u);
                    } else {
                        process_echo_mono(c);
                    }
                }
            }
        }
        echo_write_ = (echo_write_ + 1u) % cap;
    }
}

// --- Archetype 4: LoopRollDrop (1 -> 1/2 -> 1/4 -> 1/8 Bar Roll w/ 3ms Equal-Power Micro-Crossfades + Rising HPF) ---

void TapTransitionDsp::process_loop_roll_drop(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double dp) noexcept {
    const bool is_a = (cfg_.role == DeckRole::OutgoingA);

    if (!is_a) {
        // IncomingB: stays tucked during A's roll tension, then hits cleanly on B's drop!
        for (std::size_t i = 0; i < frames; ++i) {
            const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);
            const double tease_g = 0.22 * smoothstep(0.68, 0.84, p) * (1.0 - smoothstep(0.86, 0.92, p));
            const double drop_g = std::sin(smoothstep(0.84, 0.94, p) * kHalfPi);
            const double g = std::min(1.0, tease_g + drop_g);
            for (std::uint32_t c = 0; c < ch; ++c) {
                const double x = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
                ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(x * g));
            }
        }
        return;
    }

    const std::size_t cap = loop_ring_cap_;
    const std::uint32_t lc = std::min(ch, channels_);
    if (cap < 512u || lc == 0u) return;

    const std::size_t xfade = std::max<std::size_t>(32u, loop_xfade_frames_);

    for (std::size_t i = 0; i < frames; ++i) {
        const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);

        // Determine desired roll stage: 0=capture, 1=1bar, 2=1/2bar, 3=1/4bar, 4=1/8bar
        int target_stage = 0;
        if (p >= 0.78) target_stage = 4;
        else if (p >= 0.64) target_stage = 3;
        else if (p >= 0.48) target_stage = 2;
        else if (p >= 0.28) target_stage = 1;

        if (!loop_locked_) {
            // Capture incoming audio into ring buffer while playing dry
            for (std::uint32_t c = 0; c < lc; ++c) {
                loop_ring_[static_cast<std::size_t>(c) * cap + loop_write_] = sanitize_f32(ch_ptrs[c][i]);
            }
            loop_write_ = (loop_write_ + 1u) % cap;
            if (loop_captured_ < cap) {
                ++loop_captured_;
            }

            if (target_stage >= 1 && loop_captured_ >= xfade * 8u) {
                loop_locked_ = true;
                loop_bar_frames_ = std::clamp(loop_bar_frames_, xfade * 8u, loop_captured_);
                loop_start_pos_ = (loop_write_ + cap - loop_bar_frames_) % cap;
                loop_cur_len_ = loop_bar_frames_;
                loop_read_offset_ = 0u;
                loop_stage_ = 1;
                // Smooth 3ms crossfade from live dry stream into loop start!
                loop_stage_xfade_rem_ = xfade;
                loop_prev_read_pos_ = (loop_write_ + cap - 1u) % cap;
            } else {
                // Still capturing dry audio -> leave ch_ptrs untouched (0 click!)
                continue;
            }
        }

        // Handle stage transitions (1 -> 2 -> 3 -> 4) with 3ms equal-power micro-crossfade!
        if (target_stage > loop_stage_) {
            loop_prev_read_pos_ = (loop_start_pos_ + loop_read_offset_) % cap;
            loop_stage_ = target_stage;
            const std::size_t div = static_cast<std::size_t>(1u) << static_cast<unsigned>(loop_stage_ - 1);
            loop_cur_len_ = std::max(xfade * 3u, loop_bar_frames_ / div);
            if (loop_read_offset_ >= loop_cur_len_) {
                loop_read_offset_ %= std::max<std::size_t>(1u, loop_cur_len_ - xfade);
            }
            loop_stage_xfade_rem_ = xfade;
        }

        // Update rising HPF wash (40 Hz -> 2200 Hz)
        if ((filter_stride_ctr_++ % kFilterUpdateStride) == 0u) {
            const double hpf_u = smoothstep(0.28, 0.92, p);
            const double fc = exp_sweep(40.0, 2200.0, hpf_u);
            for (std::uint32_t c = 0; c < lc; ++c) {
                sweep_svf_1_[c].set_params(fc, sample_rate_hz_, 1.05);
                sweep_svf_2_[c].set_params(fc, sample_rate_hz_, 1.05);
            }
        }

        const double hpf_wet = smoothstep(0.28, 0.36, p);
        const double out_fade = std::cos(smoothstep(0.86, 0.98, p) * kHalfPi);

        // Read from ring buffer with C1-continuous 3ms equal-power loop-wrap crossfade!
        const std::size_t effective_end = (loop_cur_len_ > xfade) ? loop_cur_len_ : (xfade * 2u);
        const std::size_t rem_to_end = (loop_read_offset_ < effective_end) ? (effective_end - loop_read_offset_) : 1u;
        const bool in_wrap_xfade = (rem_to_end <= xfade);
        const std::size_t wrap_k = in_wrap_xfade ? (xfade - rem_to_end) : 0u;
        const double wrap_u = in_wrap_xfade ? (static_cast<double>(wrap_k) / static_cast<double>(xfade)) : 0.0;
        const double wrap_g_tail = in_wrap_xfade ? std::cos(wrap_u * kHalfPi) : 1.0;
        const double wrap_g_head = in_wrap_xfade ? std::sin(wrap_u * kHalfPi) : 0.0;

        const bool in_stage_xfade = (loop_stage_xfade_rem_ > 0u);
        const double stage_u = in_stage_xfade
            ? (static_cast<double>(xfade - loop_stage_xfade_rem_) / static_cast<double>(xfade))
            : 1.0;
        const double stage_g_old = in_stage_xfade ? std::cos(stage_u * kHalfPi) : 0.0;
        const double stage_g_new = in_stage_xfade ? std::sin(stage_u * kHalfPi) : 1.0;

        const std::size_t cur_pos = (loop_start_pos_ + loop_read_offset_) % cap;
        const std::size_t head_pos = (loop_start_pos_ + wrap_k) % cap;

        for (std::uint32_t c = 0; c < lc; ++c) {
            const std::size_t base = static_cast<std::size_t>(c) * cap;
            double s = static_cast<double>(loop_ring_[base + cur_pos]);
            if (in_wrap_xfade) {
                s = s * wrap_g_tail + static_cast<double>(loop_ring_[base + head_pos]) * wrap_g_head;
            }
            if (in_stage_xfade) {
                const double old_s = (loop_stage_ == 1)
                    ? static_cast<double>(sanitize_f32(ch_ptrs[c][i]))
                    : static_cast<double>(loop_ring_[base + loop_prev_read_pos_]);
                s = old_s * stage_g_old + s * stage_g_new;
            }

            const double hp = sweep_svf_2_[c].process_hp(sweep_svf_1_[c].process_hp(s));
            const double y = (s * (1.0 - hpf_wet) + hp * hpf_wet) * out_fade;
            ch_ptrs[c][i] = soft_clip_f32(flush_denormal_f32(static_cast<float>(y)));
        }

        // Advance read head cleanly (wrapping straight to xfade so sample boundary is 100% continuous!)
        ++loop_read_offset_;
        if (loop_read_offset_ >= effective_end) {
            loop_read_offset_ = xfade;
        }
        if (loop_stage_xfade_rem_ > 0u) {
            --loop_stage_xfade_rem_;
            loop_prev_read_pos_ = (loop_prev_read_pos_ + 1u) % cap;
        }
    }
}

// --- Archetype 5: RhythmicStabTease (On-Beat Rhythmic B Swells + Clean A Ducking Before Full Drop) ---

void TapTransitionDsp::process_rhythmic_stab_tease(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double dp) noexcept {
    const bool is_a = (cfg_.role == DeckRole::OutgoingA);
    const double beat_sec = std::clamp(cfg_.beat_period_sec, 0.25, 0.75);
    const double total_sec = cfg_.duration_sec;

    for (std::size_t i = 0; i < frames; ++i) {
        const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);
        const double t_sec = p * total_sec;
        // 2-beat tease cycle: smooth raised-cosine stab pulse peaking on beat 1 of each 2-beat pair
        const double beat_phase = std::fmod(t_sec / (beat_sec * 2.0), 1.0);
        // Smooth raised-cosine pulse over first 55% of each 2-beat cycle (zero hard edges!)
        double pulse = 0.0;
        if (beat_phase < 0.55) {
            const double u = beat_phase / 0.55;
            pulse = 0.5 * (1.0 - std::cos(kTwoPi * u));
        }

        const double drop_u = smoothstep(0.56, 0.74, p);

        if ((filter_stride_ctr_++ % kFilterUpdateStride) == 0u) {
            if (is_a) {
                const double fc = exp_sweep(50.0, 720.0, smoothstep(0.45, 0.85, p));
                for (std::uint32_t c = 0; c < ch; ++c) {
                    tease_hp_[c].set_params(fc, sample_rate_hz_, kButterworthQ);
                }
            } else {
                // During teases keep sub-bass clean (240 Hz HPF), then open to 20 Hz on full drop!
                const double fc = exp_sweep(240.0, 20.0, drop_u);
                for (std::uint32_t c = 0; c < ch; ++c) {
                    tease_hp_[c].set_params(fc, sample_rate_hz_, kButterworthQ);
                }
            }
        }

        if (is_a) {
            // Duck A cleanly on B's tease swells, then exit smoothly after the drop!
            const double tease_duck = 1.0 - (0.48 * pulse * smoothstep(0.05, 0.45, p) * (1.0 - drop_u));
            const double exit_fade = std::cos(smoothstep(0.56, 0.86, p) * kHalfPi);
            const double hp_wet = smoothstep(0.45, 0.75, p);
            const double g = tease_duck * exit_fade;
            for (std::uint32_t c = 0; c < ch; ++c) {
                const double x = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
                const double hp = tease_hp_[c].process_hp(x);
                const double y = (x * (1.0 - hp_wet) + hp * hp_wet) * g;
                ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(y));
            }
        } else {
            // Tease B in on-beat swells growing 0.35 -> 0.85, then lock to full 1.0 on drop!
            const double tease_depth = 0.35 + 0.50 * smoothstep(0.0, 0.55, p);
            const double tease_gain = pulse * tease_depth * smoothstep(0.0, 0.08, p);
            const double full_gain = std::sin(drop_u * kHalfPi);
            const double g = std::min(1.0, tease_gain * (1.0 - drop_u) + full_gain);
            const double dry_blend = smoothstep(0.68, 0.86, p);
            for (std::uint32_t c = 0; c < ch; ++c) {
                const double x = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
                const double hp = tease_hp_[c].process_hp(x);
                const double y = (hp * (1.0 - dry_blend) + x * dry_blend) * g;
                ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(y));
            }
        }
    }
}

// --- Archetype 6: SoftJoinBloom (Gentle LUFS Gain Trim + 2.8 kHz -> 20 kHz LPF Opening Bloom over 1.5s on B) ---

void TapTransitionDsp::process_soft_join_bloom(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double dp) noexcept {
    const bool is_a = (cfg_.role == DeckRole::OutgoingA);
    const double bloom_dur_sec = std::min(1.5, cfg_.duration_sec * 0.65);
    const double bloom_end_p = std::clamp(bloom_dur_sec / std::max(0.1, cfg_.duration_sec), 0.15, 0.85);
    // Gentle LUFS jump trim on B when B is louder than A (e.g. loudness_jump_db >= 6 dB)
    const double jump_db = std::max(0.0, static_cast<double>(cfg_.loudness_jump_db));
    const double init_trim_db = (jump_db > 1.5) ? -std::min(jump_db * 0.65, 9.0) : 0.0;
    const bool engage_bloom_lpf = (jump_db >= 3.0) || (cfg_.archetype == TapTransitionArchetype::SoftJoinBloom);

    for (std::size_t i = 0; i < frames; ++i) {
        const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);

        if ((filter_stride_ctr_++ % kFilterUpdateStride) == 0u) {
            if (is_a) {
                const double fc = exp_sweep(20000.0, 6000.0, smoothstep(0.60, 1.0, p));
                for (std::uint32_t c = 0; c < ch; ++c) {
                    bloom_svf_[c].set_params(fc, sample_rate_hz_, kButterworthQ);
                }
            } else if (engage_bloom_lpf) {
                const double bloom_u = smoothstep(0.0, bloom_end_p, p);
                const double fc = exp_sweep(2800.0, 20000.0, bloom_u);
                for (std::uint32_t c = 0; c < ch; ++c) {
                    bloom_svf_[c].set_params(fc, sample_rate_hz_, kButterworthQ);
                }
            }
        }

        if (is_a) {
            const double g = std::cos(p * kHalfPi);
            const double lp_wet = smoothstep(0.60, 0.90, p) * 0.65;
            for (std::uint32_t c = 0; c < ch; ++c) {
                const double x = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
                const double lp = bloom_svf_[c].process_lp(x);
                const double y = (x * (1.0 - lp_wet) + lp * lp_wet) * g;
                ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(y));
            }
        } else {
            const double fade_g = std::sin(p * kHalfPi);
            const double trim_db = init_trim_db * (1.0 - smoothstep(0.0, 0.92, p));
            const double trim_g = db_to_linear(trim_db);
            const double dry_u = smoothstep(bloom_end_p * 0.75, std::min(1.0, bloom_end_p * 1.15), p);
            const double g = fade_g * trim_g;
            for (std::uint32_t c = 0; c < ch; ++c) {
                const double x = static_cast<double>(sanitize_f32(ch_ptrs[c][i]));
                double y = x;
                if (engage_bloom_lpf) {
                    const double lp = bloom_svf_[c].process_lp(x);
                    y = lp * (1.0 - dry_u) + x * dry_u;
                }
                ch_ptrs[c][i] = flush_denormal_f32(static_cast<float>(y * g));
            }
        }
    }
}

// --- Innovation #2: Mid/Side 3D Stereo Spatial Handoff ---

void TapTransitionDsp::apply_spatial_handoff(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double dp) noexcept {
    if (!cfg_.enable_spatial_handoff || ch < 2u) return;

    const bool is_a = (cfg_.role == DeckRole::OutgoingA);

    for (std::size_t i = 0; i < frames; ++i) {
        const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);
        double width = 1.0;
        if (is_a) {
            // OutgoingA narrows gently 1.0 -> 0.58 into center/reverb wash
            width = 1.0 - 0.42 * smoothstep(0.08, 0.92, p);
        } else {
            // IncomingB opens smoothly 0.88 -> 1.12 -> 1.00
            if (p < 0.55) {
                width = 0.88 + 0.24 * smoothstep(0.0, 0.55, p);
            } else {
                width = 1.12 - 0.12 * smoothstep(0.55, 1.0, p);
            }
        }

        auto sculpt_pair = [&](std::uint32_t cl, std::uint32_t cr) {
            const double l = static_cast<double>(ch_ptrs[cl][i]);
            const double r = static_cast<double>(ch_ptrs[cr][i]);
            const double mid = 0.5 * (l + r);
            const double side = 0.5 * (l - r) * width;
            ch_ptrs[cl][i] = flush_denormal_f32(static_cast<float>(mid + side));
            ch_ptrs[cr][i] = flush_denormal_f32(static_cast<float>(mid - side));
        };

        // Always sculpt Front L/R (0, 1), plus Surround/Rear/Height pairs (4..ch) on 5.1/7.1/7.1.4 Atmos beds
        // while keeping Center (2) and LFE (3) untouched!
        sculpt_pair(0u, 1u);
        if (ch >= 6u) {
            for (std::uint32_t c = 4u; c + 1u < ch; c += 2u) {
                sculpt_pair(c, c + 1u);
            }
        }
    }
}

void TapTransitionDsp::apply_atmos_loudness_trim(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames,
    double p_start,
    double dp) noexcept {
    const double trim_db_cfg = static_cast<double>(cfg_.atmos_gain_trim_db);
    if (std::abs(trim_db_cfg) < 0.25) return;

    const bool is_a = (cfg_.role == DeckRole::OutgoingA);
    for (std::size_t i = 0; i < frames; ++i) {
        const double p = std::clamp(p_start + static_cast<double>(i) * dp, 0.0, 1.0);
        // OutgoingA smoothly ramps 0 dB -> atmos_gain_trim_db (e.g. boosting quiet -18 LUFS Atmos or easing loud stereo);
        // IncomingB smoothly ramps atmos_gain_trim_db -> 0 dB (zero click at p=1.0 handoff to PassThrough!).
        const double cur_db = is_a
            ? (trim_db_cfg * smoothstep(0.0, 0.70, p))
            : (trim_db_cfg * (1.0 - smoothstep(0.05, 0.96, p)));
        const float g = static_cast<float>(db_to_linear(cur_db));
        for (std::uint32_t c = 0; c < ch; ++c) {
            ch_ptrs[c][i] = soft_clip_f32(flush_denormal_f32(ch_ptrs[c][i] * g));
        }
    }
}

// --- Core Planar Chunk Dispatcher ---

void TapTransitionDsp::process_chunk_planar(
    float* const* ch_ptrs,
    std::uint32_t ch,
    std::size_t frames) noexcept {
    if (frames == 0u || ch == 0u) return;

    // 0. Smooth gain-recovery ramp when IncomingB is cancelled mid-fade (prevents sudden +15 dB volume boom!).
    if (soft_disarm_active_) {
        const std::uint64_t total_r = std::max<std::uint64_t>(1u, soft_disarm_total_frames_);
        const double inv_r = 1.0 / static_cast<double>(total_r);
        for (std::size_t i = 0; i < frames; ++i) {
            if (soft_disarm_elapsed_ >= total_r) {
                break;
            }
            const double u = static_cast<double>(soft_disarm_elapsed_) * inv_r;
            const double blend = 0.5 * (1.0 - std::cos(kPi * u));
            const float g = static_cast<float>(soft_disarm_start_gain_ + (1.0 - soft_disarm_start_gain_) * blend);
            for (std::uint32_t c = 0; c < ch; ++c) {
                ch_ptrs[c][i] = flush_denormal_f32(sanitize_f32(ch_ptrs[c][i]) * g);
            }
            ++soft_disarm_elapsed_;
            last_incoming_gain_ = static_cast<double>(g);
        }
        if (soft_disarm_elapsed_ >= total_r) {
            disarm();
        }
        return;
    }

    const std::uint64_t end_frame = elapsed_frames_ + frames;

    // 1. Pre-roll delay window: 100% bit-exact zero-write PassThrough (read-only capture for stretch/loop)
    if (end_frame <= delay_frames_) {
        capture_preroll_chunk(ch_ptrs, ch, frames);
        elapsed_frames_ = end_frame;
        return;
    }

    // Handle chunk straddling delay_frames_ cleanly by splitting at the exact boundary sample
    std::size_t offset = 0u;
    if (elapsed_frames_ < delay_frames_) {
        const std::size_t pre = static_cast<std::size_t>(delay_frames_ - elapsed_frames_);
        capture_preroll_chunk(ch_ptrs, ch, pre);
        elapsed_frames_ = delay_frames_;
        offset = pre;
    }

    const std::size_t active_frames = frames - offset;
    if (active_frames == 0u) return;

    float* sub_ptrs[kMaxChannels]{};
    for (std::uint32_t c = 0; c < ch; ++c) {
        sub_ptrs[c] = ch_ptrs[c] + offset;
    }

    const std::uint64_t blend_pos = elapsed_frames_ - delay_frames_;

    // 2. Post-completion handling:
    //    - IncomingB: returns to 100% bit-exact zero-write PassThrough!
    //    - OutgoingA: stays cleanly silenced (0.0f) so trailing buffers never pop back to full volume!
    if (blend_pos >= duration_frames_) {
        elapsed_frames_ += active_frames;
        progress_.store(1.0f, std::memory_order_release);
        done_.store(true, std::memory_order_release);
        if (cfg_.role == DeckRole::IncomingB) {
            armed_.store(false, std::memory_order_release);
            role_.store(DeckRole::PassThrough, std::memory_order_release);
            return; // 100% bit-exact zero-write!
        }
        for (std::uint32_t c = 0; c < ch; ++c) {
            std::memset(sub_ptrs[c], 0, active_frames * sizeof(float));
        }
        return;
    }

    // Handle chunk straddling duration_frames_ cleanly
    const std::uint64_t rem_blend = duration_frames_ - blend_pos;
    const std::size_t proc_frames = static_cast<std::size_t>(std::min<std::uint64_t>(active_frames, rem_blend));

    const double inv_dur = 1.0 / static_cast<double>(duration_frames_);
    const double p_start = static_cast<double>(blend_pos) * inv_dur;
    const double p_end = static_cast<double>(blend_pos + proc_frames) * inv_dur;

    // 3. Optional Signalsmith Stretch (pitch-preserving tempo ramp + Harmonic Key-Lock ±1 semitone)
    if (stretch_engaged_) {
        apply_stretch_chunk(sub_ptrs, ch, proc_frames, p_start, p_end);
    }

    double in_sq_sum = 0.0;
    const bool track_in_gain = (cfg_.role == DeckRole::IncomingB);
    if (track_in_gain) {
        for (std::size_t i = 0; i < proc_frames; ++i) {
            const double s = static_cast<double>(sanitize_f32(sub_ptrs[0][i]));
            in_sq_sum += s * s;
        }
    }

    // 4. Execute selected Musical DJ Archetype
    switch (cfg_.archetype) {
        case TapTransitionArchetype::BeatmatchBassSwap:
            process_beatmatch_bass_swap(sub_ptrs, ch, proc_frames, p_start, inv_dur);
            break;
        case TapTransitionArchetype::CrossoverSweep:
            process_crossover_sweep(sub_ptrs, ch, proc_frames, p_start, inv_dur);
            break;
        case TapTransitionArchetype::EchoOutThrow:
            process_echo_out_throw(sub_ptrs, ch, proc_frames, p_start, inv_dur);
            break;
        case TapTransitionArchetype::LoopRollDrop:
            process_loop_roll_drop(sub_ptrs, ch, proc_frames, p_start, inv_dur);
            break;
        case TapTransitionArchetype::RhythmicStabTease:
            process_rhythmic_stab_tease(sub_ptrs, ch, proc_frames, p_start, inv_dur);
            break;
        case TapTransitionArchetype::SoftJoinBloom:
            process_soft_join_bloom(sub_ptrs, ch, proc_frames, p_start, inv_dur);
            break;
        case TapTransitionArchetype::PassThrough:
            break;
    }

    // 5. Optional Mid/Side 3D Stereo/Surround Spatial Handoff + Atmos <-> Stereo Loudness Compensation
    apply_spatial_handoff(sub_ptrs, ch, proc_frames, p_start, inv_dur);
    apply_atmos_loudness_trim(sub_ptrs, ch, proc_frames, p_start, inv_dur);

    if (track_in_gain) {
        double out_sq_sum = 0.0;
        for (std::size_t i = 0; i < proc_frames; ++i) {
            const double s = static_cast<double>(sanitize_f32(sub_ptrs[0][i]));
            out_sq_sum += s * s;
        }
        if (in_sq_sum > 1e-10) {
            const double ratio = std::sqrt(out_sq_sum / in_sq_sum);
            last_incoming_gain_ = std::clamp(ratio, 0.02, 1.0);
        } else {
            last_incoming_gain_ = std::clamp(std::sin(std::clamp(p_end, 0.0, 1.0) * kHalfPi), 0.02, 1.0);
        }
    }

    // 6. Tail frames beyond duration_frames_ inside the same chunk
    if (proc_frames < active_frames) {
        const std::size_t tail = active_frames - proc_frames;
        if (cfg_.role == DeckRole::OutgoingA) {
            for (std::uint32_t c = 0; c < ch; ++c) {
                std::memset(sub_ptrs[c] + proc_frames, 0, tail * sizeof(float));
            }
        }
        // IncomingB tail frames remain untouched (100% bit-exact zero-write)!
    }

    elapsed_frames_ += active_frames;
    const float new_prog = static_cast<float>(std::clamp(p_end, 0.0, 1.0));
    progress_.store(new_prog, std::memory_order_release);

    if (elapsed_frames_ >= delay_frames_ + duration_frames_) {
        done_.store(true, std::memory_order_release);
        if (cfg_.role == DeckRole::IncomingB) {
            armed_.store(false, std::memory_order_release);
            role_.store(DeckRole::PassThrough, std::memory_order_release);
        }
    }
}

// --- Public Entry Points (Planar f32, Interleaved f32, Interleaved i16) ---

void TapTransitionDsp::process_planar_f32(float* const* bufs, std::uint32_t ch, std::size_t frames) noexcept {
    if (!prepared_ || !armed_.load(std::memory_order_acquire)) {
        return; // 100% bit-exact zero-write PassThrough!
    }
    if (!bufs || ch == 0u || frames == 0u) return;

    const std::uint32_t use_ch = std::min(ch, kMaxChannels);
    for (std::uint32_t c = 0; c < use_ch; ++c) {
        if (!bufs[c]) return;
    }

    std::size_t pos = 0u;
    while (pos < frames) {
        const std::size_t chunk = std::min(frames - pos, kMaxChunkFrames);
        float* chunk_ptrs[kMaxChannels]{};
        for (std::uint32_t c = 0; c < use_ch; ++c) {
            chunk_ptrs[c] = bufs[c] + pos;
        }
        process_chunk_planar(chunk_ptrs, use_ch, chunk);
        pos += chunk;
        if (!armed_.load(std::memory_order_relaxed)) {
            break; // IncomingB transitioned back to PassThrough — leave remaining frames bit-exact!
        }
    }
}

void TapTransitionDsp::process_interleaved_f32(float* pcm, std::uint32_t ch, std::size_t frames) noexcept {
    if (!prepared_ || !armed_.load(std::memory_order_acquire)) {
        return; // 100% bit-exact zero-write PassThrough!
    }
    if (!pcm || ch == 0u || frames == 0u) return;

    const std::uint32_t use_ch = std::min(ch, kMaxChannels);
    float* planar_ptrs[kMaxChannels]{};
    for (std::uint32_t c = 0; c < use_ch; ++c) {
        planar_ptrs[c] = interleave_buf_[c].data();
    }

    std::size_t pos = 0u;
    while (pos < frames) {
        const std::size_t chunk = std::min(frames - pos, kMaxChunkFrames);

        // Fast zero-write pre-roll path: if entire chunk stays inside delay_frames_, only capture without writing pcm!
        if (elapsed_frames_ + chunk <= delay_frames_) {
            for (std::size_t i = 0; i < chunk; ++i) {
                const std::size_t base = (pos + i) * ch;
                for (std::uint32_t c = 0; c < use_ch; ++c) {
                    planar_ptrs[c][i] = pcm[base + c];
                }
            }
            capture_preroll_chunk(planar_ptrs, use_ch, chunk);
            elapsed_frames_ += chunk;
            pos += chunk;
            continue;
        }

        for (std::size_t i = 0; i < chunk; ++i) {
            const std::size_t base = (pos + i) * ch;
            for (std::uint32_t c = 0; c < use_ch; ++c) {
                planar_ptrs[c][i] = pcm[base + c];
            }
        }

        process_chunk_planar(planar_ptrs, use_ch, chunk);

        for (std::size_t i = 0; i < chunk; ++i) {
            const std::size_t base = (pos + i) * ch;
            for (std::uint32_t c = 0; c < use_ch; ++c) {
                pcm[base + c] = planar_ptrs[c][i];
            }
        }

        pos += chunk;
        if (!armed_.load(std::memory_order_relaxed)) {
            break;
        }
    }
}

void TapTransitionDsp::process_interleaved_i16(std::int16_t* pcm, std::uint32_t ch, std::size_t frames) noexcept {
    if (!prepared_ || !armed_.load(std::memory_order_acquire)) {
        return; // 100% bit-exact zero-write PassThrough!
    }
    if (!pcm || ch == 0u || frames == 0u) return;

    const std::uint32_t use_ch = std::min(ch, kMaxChannels);
    float* planar_ptrs[kMaxChannels]{};
    for (std::uint32_t c = 0; c < use_ch; ++c) {
        planar_ptrs[c] = interleave_buf_[c].data();
    }

    constexpr float kI16ToF32 = 1.0f / 32768.0f;
    constexpr float kF32ToI16 = 32767.0f;

    std::size_t pos = 0u;
    while (pos < frames) {
        const std::size_t chunk = std::min(frames - pos, kMaxChunkFrames);
        const std::uint64_t start_before = elapsed_frames_;

        if (start_before + chunk <= delay_frames_) {
            for (std::size_t i = 0; i < chunk; ++i) {
                const std::size_t base = (pos + i) * ch;
                for (std::uint32_t c = 0; c < use_ch; ++c) {
                    planar_ptrs[c][i] = static_cast<float>(pcm[base + c]) * kI16ToF32;
                }
            }
            capture_preroll_chunk(planar_ptrs, use_ch, chunk);
            elapsed_frames_ += chunk;
            pos += chunk;
            continue;
        }

        const std::size_t write_begin = (start_before < delay_frames_)
            ? static_cast<std::size_t>(delay_frames_ - start_before)
            : 0u;
        const bool is_b = (cfg_.role == DeckRole::IncomingB);
        const std::uint64_t end_limit = delay_frames_ + duration_frames_;
        const std::size_t write_end = (is_b && start_before + chunk > end_limit)
            ? ((end_limit > start_before) ? static_cast<std::size_t>(end_limit - start_before) : 0u)
            : chunk;

        for (std::size_t i = 0; i < chunk; ++i) {
            const std::size_t base = (pos + i) * ch;
            for (std::uint32_t c = 0; c < use_ch; ++c) {
                planar_ptrs[c][i] = static_cast<float>(pcm[base + c]) * kI16ToF32;
            }
        }

        process_chunk_planar(planar_ptrs, use_ch, chunk);

        for (std::size_t i = write_begin; i < write_end; ++i) {
            const std::size_t base = (pos + i) * ch;
            for (std::uint32_t c = 0; c < use_ch; ++c) {
                const float clamped = std::clamp(sanitize_f32(planar_ptrs[c][i]), -1.0f, 1.0f);
                const long v = std::lround(clamped * kF32ToI16);
                pcm[base + c] = static_cast<std::int16_t>(std::clamp(v, -32768L, 32767L));
            }
        }

        pos += chunk;
        if (!armed_.load(std::memory_order_relaxed)) {
            break;
        }
    }
}

} // namespace betteram::core
