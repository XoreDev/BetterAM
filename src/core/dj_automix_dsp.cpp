#include "betteram/core/dj_automix_dsp.hpp"

#include "betteram/core/automix_engine.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace betteram::core {

namespace {

constexpr double kPi = std::numbers::pi_v<double>;
constexpr double kTwoPi = 2.0 * kPi;
constexpr double kHalfPi = 0.5 * kPi;

// Krumhansl-Schmuckler perceptual key profiles (major and minor, rotated across 12 pitch classes C..B).
constexpr std::array<double, 12> kMajorProfile = {
    6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88
};
constexpr std::array<double, 12> kMinorProfile = {
    6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17
};

// Pitch class (0=C..11=B) -> Camelot wheel number (Major = B, Minor = A).
// Major: C=8B, C#=3B, D=10B, Eb=5B, E=12B, F=7B, F#=2B, G=9B, Ab=4B, A=11B, Bb=6B, B=1B
constexpr std::array<int, 12> kMajorToCamelot = {8, 3, 10, 5, 12, 7, 2, 9, 4, 11, 6, 1};
// Minor: Cm=5A, C#m=12A, Dm=7A, Ebm=2A, Em=9A, Fm=4A, F#m=11A, Gm=6A, Abm=1A, Am=8A, Bbm=3A, Bm=10A
constexpr std::array<int, 12> kMinorToCamelot = {5, 12, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10};

constexpr std::array<const char*, 12> kPitchNames = {
    "C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"
};

float smoothstep(float edge0, float edge1, float x) noexcept {
    if (edge1 <= edge0) return (x >= edge1) ? 1.0f : 0.0f;
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

double exp_sweep(double f_start, double f_end, double t) noexcept {
    const double u = std::clamp(t, 0.0, 1.0);
    return f_start * std::pow(f_end / std::max(1.0, f_start), u);
}

} // namespace

std::string format_dj_key(const DjKeyEstimate& key) {
    const int pc = std::clamp(key.pitch_class, 0, 11);
    const int cnum = std::clamp(key.camelot_number, 1, 12);
    const char clet = (key.camelot_letter == 'B') ? 'B' : 'A';
    return std::to_string(cnum) + std::string(1, clet) + " (" + kPitchNames[static_cast<std::size_t>(pc)] +
           (key.is_minor ? "m)" : ")");
}

double compute_smart_tempo_ratio(double bpm_a, double bpm_b, double max_deviation) noexcept {
    if (bpm_a < 40.0 || bpm_b < 40.0) return 1.0;
    const double candidates[3] = {
        bpm_b / bpm_a,
        (bpm_b * 2.0) / bpm_a,
        (bpm_b * 0.5) / bpm_a,
    };
    double best = candidates[0];
    double best_err = std::abs(best - 1.0);
    for (int i = 1; i < 3; ++i) {
        const double err = std::abs(candidates[i] - 1.0);
        if (err < best_err) {
            best = candidates[i];
            best_err = err;
        }
    }
    return std::clamp(best, 1.0 - max_deviation, 1.0 + max_deviation);
}

// --- Biquad2 ---

void DjAutomixProcessor::Biquad2::set_highpass(double freq_hz, double fs, double q) noexcept {
    if (fs <= 0.0) return;
    const double f = std::clamp(freq_hz, 12.0, fs * 0.45);
    const double w0 = kTwoPi * f / fs;
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * std::clamp(q, 0.4, 8.0));
    const double a0 = 1.0 + alpha;
    b0 = ((1.0 + cw0) * 0.5) / a0;
    b1 = -(1.0 + cw0) / a0;
    b2 = ((1.0 + cw0) * 0.5) / a0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha) / a0;
}

void DjAutomixProcessor::Biquad2::set_lowpass(double freq_hz, double fs, double q) noexcept {
    if (fs <= 0.0) return;
    const double f = std::clamp(freq_hz, 40.0, fs * 0.45);
    const double w0 = kTwoPi * f / fs;
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * std::clamp(q, 0.4, 8.0));
    const double a0 = 1.0 + alpha;
    b0 = ((1.0 - cw0) * 0.5) / a0;
    b1 = (1.0 - cw0) / a0;
    b2 = ((1.0 - cw0) * 0.5) / a0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha) / a0;
}

void DjAutomixProcessor::Biquad2::set_bandpass(double freq_hz, double fs, double q) noexcept {
    if (fs <= 0.0) return;
    const double f = std::clamp(freq_hz, 60.0, fs * 0.44);
    const double w0 = kTwoPi * f / fs;
    const double cw0 = std::cos(w0);
    const double sw0 = std::sin(w0);
    const double alpha = sw0 / (2.0 * std::clamp(q, 0.3, 8.0));
    const double a0 = 1.0 + alpha;
    b0 = alpha / a0;
    b1 = 0.0;
    b2 = -alpha / a0;
    a1 = (-2.0 * cw0) / a0;
    a2 = (1.0 - alpha) / a0;
}

void DjAutomixProcessor::Biquad2::process(float& l, float& r) noexcept {
    const double xl = static_cast<double>(l);
    const double yl = b0 * xl + z1_l;
    z1_l = b1 * xl - a1 * yl + z2_l;
    z2_l = b2 * xl - a2 * yl;

    const double xr = static_cast<double>(r);
    const double yr = b0 * xr + z1_r;
    z1_r = b1 * xr - a1 * yr + z2_r;
    z2_r = b2 * xr - a2 * yr;

    l = static_cast<float>(yl);
    r = static_cast<float>(yr);
}

// --- 4th-Order Linkwitz-Riley 3-Band Isolator ---

void DjAutomixProcessor::LinkwitzRiley3Band::prepare(double fs, double f_low_hz, double f_high_hz) noexcept {
    constexpr double kButterQ = 0.7071067811865476;
    lp_low_1.set_lowpass(f_low_hz, fs, kButterQ);
    lp_low_2.set_lowpass(f_low_hz, fs, kButterQ);
    hp_low_1.set_highpass(f_low_hz, fs, kButterQ);
    hp_low_2.set_highpass(f_low_hz, fs, kButterQ);

    lp_hi_1.set_lowpass(f_high_hz, fs, kButterQ);
    lp_hi_2.set_lowpass(f_high_hz, fs, kButterQ);
    hp_hi_1.set_highpass(f_high_hz, fs, kButterQ);
    hp_hi_2.set_highpass(f_high_hz, fs, kButterQ);
    reset();
}

void DjAutomixProcessor::LinkwitzRiley3Band::reset() noexcept {
    lp_low_1.reset(); lp_low_2.reset();
    hp_low_1.reset(); hp_low_2.reset();
    lp_hi_1.reset();  lp_hi_2.reset();
    hp_hi_1.reset();  hp_hi_2.reset();
}

void DjAutomixProcessor::LinkwitzRiley3Band::split(
    float in_l, float in_r,
    float& low_l, float& low_r,
    float& mid_l, float& mid_r,
    float& hi_l, float& hi_r) noexcept {
    // Low band (< 220 Hz, 24 dB/oct LR4)
    low_l = in_l; low_r = in_r;
    lp_low_1.process(low_l, low_r);
    lp_low_2.process(low_l, low_r);

    // Mid+High band (>= 220 Hz, 24 dB/oct LR4 — sums flat with Low!)
    float mh_l = in_l, mh_r = in_r;
    hp_low_1.process(mh_l, mh_r);
    hp_low_2.process(mh_l, mh_r);

    // Split Mid+High at 2800 Hz into Mid & High (24 dB/oct LR4 — sums flat!)
    mid_l = mh_l; mid_r = mh_r;
    lp_hi_1.process(mid_l, mid_r);
    lp_hi_2.process(mid_l, mid_r);

    hi_l = mh_l; hi_r = mh_r;
    hp_hi_1.process(hi_l, hi_r);
    hp_hi_2.process(hi_l, hi_r);
}

// --- Zero-Allocation Real-Time Stereo WSOLA Pitch-Preserving Time-Stretcher ---

void DjAutomixProcessor::StereoWsola::prepare(double fs) {
    // 44 ms Hann grain with 50% overlap (22 ms hop) + ±6 ms cross-correlation splice search
    grain_frames = std::max<std::size_t>(256u, static_cast<std::size_t>(std::lround(fs * 0.044)) & ~static_cast<std::size_t>(1u));
    hop_out_frames = grain_frames / 2u;
    search_frames = std::max<std::size_t>(32u, static_cast<std::size_t>(std::lround(fs * 0.006)));

    hann_window.resize(grain_frames);
    for (std::size_t i = 0; i < grain_frames; ++i) {
        // Periodic Hann window: 50% overlap sums to exact 1.00000!
        hann_window[i] = 0.5f * (1.0f - std::cos(static_cast<float>(kTwoPi) * static_cast<float>(i) / static_cast<float>(grain_frames)));
    }

    out_ring_frames = grain_frames * 2u;
    out_ring.assign(out_ring_frames * 2u, 0.0f);
    reset(0.0);
}

void DjAutomixProcessor::StereoWsola::reset(double start_pos_frames) noexcept {
    std::fill(out_ring.begin(), out_ring.end(), 0.0f);
    out_read_pos = 0;
    out_avail_frames = 0;
    analysis_cursor = start_pos_frames;
    last_grain_end = static_cast<std::size_t>(std::max(0.0, start_pos_frames));
}

void DjAutomixProcessor::StereoWsola::synthesize_grain(
    const float* loop_lr,
    std::size_t loop_frames,
    double tempo_ratio) noexcept {
    if (!loop_lr || loop_frames < grain_frames + 8u || out_ring_frames == 0) return;

    const double len = static_cast<double>(loop_frames);
    while (analysis_cursor >= len) analysis_cursor -= len;
    while (analysis_cursor < 0.0) analysis_cursor += len;

    const std::size_t nominal_pos = static_cast<std::size_t>(analysis_cursor) % loop_frames;
    std::size_t best_pos = nominal_pos;

    // When tempo_ratio is effectively 1.0, skip search for bit-exact pass-through!
    if (std::abs(tempo_ratio - 1.0) > 0.004) {
        // Waveform-similarity search: maximize dot product between the tail of the natural continuation
        // (from last_grain_end) and candidate grain starts around nominal_pos (±search_frames),
        // strided cleanly so CPU cost stays < 8 us even at 192 kHz!
        const std::size_t ref_start = last_grain_end % loop_frames;
        const std::size_t cmp_len = std::min<std::size_t>(hop_out_frames / 2u, 384u);
        const std::size_t cmp_stride = std::max<std::size_t>(1u, cmp_len / 48u);
        const std::size_t lag_stride = std::max<std::size_t>(1u, search_frames / 16u);

        double best_score = -1e18;
        const std::int64_t sr = static_cast<std::int64_t>(search_frames);
        for (std::int64_t delta = -sr; delta <= sr; delta += static_cast<std::int64_t>(lag_stride)) {
            const std::size_t cand = static_cast<std::size_t>(
                (static_cast<std::int64_t>(nominal_pos) + delta + static_cast<std::int64_t>(loop_frames)) %
                static_cast<std::int64_t>(loop_frames));
            double dot = 0.0;
            double e_ref = 1e-9;
            double e_cand = 1e-9;
            for (std::size_t k = 0; k < cmp_len; k += cmp_stride) {
                const std::size_t ri = (ref_start + k) % loop_frames;
                const std::size_t ci = (cand + k) % loop_frames;
                const double rm = 0.5 * (loop_lr[2 * ri] + loop_lr[2 * ri + 1]);
                const double cm = 0.5 * (loop_lr[2 * ci] + loop_lr[2 * ci + 1]);
                dot += rm * cm;
                e_ref += rm * rm;
                e_cand += cm * cm;
            }
            const double ncc = dot / std::sqrt(e_ref * e_cand);
            if (ncc > best_score) {
                best_score = ncc;
                best_pos = cand;
            }
        }
    }

    // Overlap-add Hann-windowed grain into out_ring starting at (out_read_pos + out_avail_frames)
    const std::size_t write_base = (out_read_pos + out_avail_frames) % out_ring_frames;
    for (std::size_t i = 0; i < grain_frames; ++i) {
        const std::size_t src = (best_pos + i) % loop_frames;
        const std::size_t dst = (write_base + i) % out_ring_frames;
        const float w = hann_window[i];
        out_ring[2 * dst] += loop_lr[2 * src] * w;
        out_ring[2 * dst + 1] += loop_lr[2 * src + 1] * w;
    }

    // Natural continuation point after hop_out_frames (for next grain's similarity match)
    last_grain_end = (best_pos + hop_out_frames) % loop_frames;
    // Advance analysis cursor by hop_out_frames * tempo_ratio (faster tempo_ratio > 1 skips ahead without changing pitch!)
    analysis_cursor += static_cast<double>(hop_out_frames) * tempo_ratio;
    out_avail_frames += hop_out_frames;
}

void DjAutomixProcessor::StereoWsola::read_next_frame(
    const float* loop_lr,
    std::size_t loop_frames,
    double tempo_ratio,
    float& out_l,
    float& out_r) noexcept {
    if (!loop_lr || loop_frames < grain_frames + 8u || out_ring_frames == 0) {
        out_l = out_r = 0.0f;
        return;
    }
    if (out_avail_frames == 0) {
        synthesize_grain(loop_lr, loop_frames, tempo_ratio);
    }
    out_l = out_ring[2 * out_read_pos];
    out_r = out_ring[2 * out_read_pos + 1];
    // Zero consumed slot immediately so future overlap-adds accumulate cleanly!
    out_ring[2 * out_read_pos] = 0.0f;
    out_ring[2 * out_read_pos + 1] = 0.0f;
    out_read_pos = (out_read_pos + 1u) % out_ring_frames;
    if (out_avail_frames > 0) --out_avail_frames;
}

// --- DjAutomixProcessor ---

void DjAutomixProcessor::configure_bg_analyzer_rate(double fs_analysis) noexcept {
    bg_fs_analysis_ = std::clamp(fs_analysis, 1000.0, 16000.0);
    hop_frames_ = std::max<std::size_t>(1u, static_cast<std::size_t>(std::lround(bg_fs_analysis_ * 0.01)));
    bass_lp_coeff_ = 1.0 - std::exp(-kTwoPi * 160.0 / bg_fs_analysis_);
    vocal_probe_bp_.set_bandpass(1150.0, bg_fs_analysis_, 0.65);
    vocal_probe_bp_.reset();

    for (int pc = 0; pc < 12; ++pc) {
        for (int oct = 0; oct < 3; ++oct) {
            const int midi = 36 + oct * 12 + pc; // C2..B4 (65.4 Hz .. 493.9 Hz)
            const double freq = 440.0 * std::pow(2.0, (static_cast<double>(midi) - 69.0) / 12.0);
            const bool valid = (freq < bg_fs_analysis_ * 0.45);
            chroma_goertzel_valid_[static_cast<std::size_t>(pc)][static_cast<std::size_t>(oct)] = valid;
            chroma_goertzel_coeff_[static_cast<std::size_t>(pc)][static_cast<std::size_t>(oct)] =
                valid ? (2.0 * std::cos(kTwoPi * freq / bg_fs_analysis_)) : 0.0;
        }
    }
}

void DjAutomixProcessor::publish_bg_analysis_telemetry() noexcept {
    pub_estimated_bpm_.store(estimated_bpm_, std::memory_order_relaxed);
    pub_bpm_confidence_.store(bpm_confidence_, std::memory_order_relaxed);
    pub_key_pitch_class_.store(estimated_key_.pitch_class, std::memory_order_relaxed);
    pub_key_is_minor_.store(estimated_key_.is_minor, std::memory_order_relaxed);
    pub_key_camelot_num_.store(estimated_key_.camelot_number, std::memory_order_relaxed);
    pub_key_camelot_letter_.store(estimated_key_.camelot_letter, std::memory_order_relaxed);
    pub_key_confidence_.store(estimated_key_.confidence, std::memory_order_relaxed);
    pub_rolling_energy_rms_.store(rolling_energy_rms_, std::memory_order_relaxed);
    pub_short_energy_rms_.store(short_energy_rms_, std::memory_order_relaxed);
    pub_vocal_activity_.store(vocal_activity_, std::memory_order_relaxed);
    pub_chroma_blocks_seen_.store(chroma_blocks_seen_, std::memory_order_relaxed);
}

DjKeyEstimate DjAutomixProcessor::read_published_key() const noexcept {
    DjKeyEstimate k{};
    k.pitch_class = pub_key_pitch_class_.load(std::memory_order_relaxed);
    k.is_minor = pub_key_is_minor_.load(std::memory_order_relaxed);
    k.camelot_number = pub_key_camelot_num_.load(std::memory_order_relaxed);
    k.camelot_letter = pub_key_camelot_letter_.load(std::memory_order_relaxed);
    k.confidence = pub_key_confidence_.load(std::memory_order_relaxed);
    return k;
}

void DjAutomixProcessor::prepare(double sample_rate_hz) {
    sample_rate_hz_ = std::clamp(sample_rate_hz, 8000.0, 384000.0);

    // 12-second capture ring + 7.8-second Deck A phrase buffer (8 to 16 full beats — sounds natural, never repetitive!)
    capture_capacity_frames_ = static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 12.0));
    deck_a_capacity_frames_ = static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 7.8));
    echo_capacity_frames_ = static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 1.5));

    capture_ring_.assign(capture_capacity_frames_ * 2u, 0.0f);
    deck_a_loop_.assign(deck_a_capacity_frames_ * 2u, 0.0f);
    echo_buf_.assign(echo_capacity_frames_ * 2u, 0.0f);
    wsola_.prepare(sample_rate_hz_);

    capture_write_pos_ = 0;
    capture_valid_frames_ = 0;

    deck_a_loop_frames_ = 0;
    deck_a_beat_frames_ = static_cast<std::size_t>(sample_rate_hz_ * 0.5);
    captured_bpm_ = 120.0;
    captured_key_ = DjKeyEstimate{};
    captured_bpm_conf_ = 0.0f;
    active_tempo_ratio_ = 1.0;

    echo_write_pos_ = 0;
    echo_delay_frames_ = std::max<std::size_t>(1, static_cast<std::size_t>(sample_rate_hz_ * 0.25));

    // Pre-allocate 4-tap warm stereo hall reverb (mutually prime delay times L/R for silky wide stereo tail!)
    constexpr std::array<double, 4> kRevMsL = {29.7, 37.1, 41.3, 47.9};
    constexpr std::array<double, 4> kRevMsR = {31.1, 38.9, 43.1, 50.3};
    for (std::size_t c = 0; c < 4u; ++c) {
        rev_l_[c].prepare(static_cast<std::size_t>(std::lround(sample_rate_hz_ * kRevMsL[c] * 0.001)));
        rev_r_[c].prepare(static_cast<std::size_t>(std::lround(sample_rate_hz_ * kRevMsR[c] * 0.001)));
    }
    rev_send_hp_.set_highpass(260.0, sample_rate_hz_, 0.707);
    rev_send_hp_.reset();
    prebloom_elapsed_sec_ = 0.0;
    has_rhythmic_pulse_ = false;

    // Decimate to ~4000 Hz for lock-free SPSC offload (12x at 48 kHz, 48x at 192 kHz)
    analysis_decim_ = std::max<std::size_t>(1u, static_cast<std::size_t>(std::lround(sample_rate_hz_ / 4000.0)));
    analysis_decim_cnt_ = 0;
    analysis_mid_accum_ = 0.0f;
    analysis_side_accum_ = 0.0f;
    analysis_full_sq_accum_ = 0.0f;
    analysis_ring_.clear();

    const double fs_analysis = sample_rate_hz_ / static_cast<double>(analysis_decim_);
    pending_analysis_fs_.store(fs_analysis, std::memory_order_relaxed);
    bg_seen_reset_gen_ = analysis_reset_gen_.load(std::memory_order_acquire);
    configure_bg_analyzer_rate(fs_analysis);

    track_b_vocal_bp_.set_bandpass(1150.0, sample_rate_hz_, 0.65);
    track_b_vocal_bp_.reset();

    onset_ring_.fill(0.0f);
    onset_write_ = 0;
    onset_count_ = 0;
    hop_accum_frames_ = 0;
    hop_bass_sq_ = 0.0;
    hop_full_sq_ = 0.0;
    hop_mid_vocal_sq_ = 0.0;
    hop_side_sq_ = 0.0;
    bass_lp_state_ = 0.0;
    prev_bass_rms_ = 0.0f;
    prev_full_rms_ = 0.0f;
    rolling_energy_rms_ = 0.0f;
    short_energy_rms_ = 0.0f;
    vocal_activity_ = 0.0f;
    hops_since_bpm_calc_ = 0;
    estimated_bpm_ = 120.0f;
    bpm_confidence_ = 0.0f;

    chroma_buf_.fill(0.0f);
    chroma_buf_pos_ = 0;
    smooth_chroma_.fill(0.0);
    chroma_blocks_seen_ = 0;
    estimated_key_ = DjKeyEstimate{};
    publish_bg_analysis_telemetry();

    // Phase-coherent 3-band LR4 isolators + sweep filters
    lr4_a_.prepare(sample_rate_hz_, 220.0, 2800.0);
    lr4_b_.prepare(sample_rate_hz_, 220.0, 2800.0);
    deck_a_sweep_hp_.set_highpass(18.0, sample_rate_hz_);
    deck_a_sweep_lp_.set_lowpass(19000.0, sample_rate_hz_);
    deck_a_sweep_hp_.reset();
    deck_a_sweep_lp_.reset();

    phase_.store(DjMixPhase::Idle, std::memory_order_release);
    active_archetype_.store(DjMixArchetype::None, std::memory_order_relaxed);
    hold_elapsed_sec_ = 0.0;
    blend_elapsed_sec_ = 0.0;
    track_b_hint_received_ = false;
    saw_input_dip_ = false;
    track_b_archetype_refined_ = false;
    beat_phase_snapped_ = false;
    filter_update_countdown_ = 0;
    track_b_vocal_env_ = 0.0f;
    vocal_duck_gain_.store(1.0f, std::memory_order_relaxed);
    deck_a_level_.store(0.0f, std::memory_order_relaxed);
    deck_b_level_.store(0.0f, std::memory_order_relaxed);
    pub_progress_.store(0.0f, std::memory_order_relaxed);
    pub_wsola_stretch_.store(1.0f, std::memory_order_relaxed);

    prepared_ = true;
}

void DjAutomixProcessor::reconfigure_sample_rate_rt(double sample_rate_hz) noexcept {
    if (!prepared_) return;
    sample_rate_hz_ = std::clamp(sample_rate_hz, 8000.0, 384000.0);

    // Clamp capacities strictly within already-allocated buffers -> ZERO heap allocations, ZERO 33 MB memsets!
    const std::size_t cap_avail = capture_ring_.size() / 2u;
    const std::size_t loop_avail = deck_a_loop_.size() / 2u;
    const std::size_t echo_avail = echo_buf_.size() / 2u;
    capture_capacity_frames_ = std::min(cap_avail, static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 12.0)));
    deck_a_capacity_frames_ = std::min(loop_avail, static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 7.8)));
    echo_capacity_frames_ = std::min(echo_avail, static_cast<std::size_t>(std::ceil(sample_rate_hz_ * 1.5)));

    capture_write_pos_ = 0;
    capture_valid_frames_ = 0;
    deck_a_loop_frames_ = 0;
    deck_a_beat_frames_ = static_cast<std::size_t>(sample_rate_hz_ * 0.5);
    echo_write_pos_ = 0;
    echo_delay_frames_ = std::clamp<std::size_t>(
        static_cast<std::size_t>(sample_rate_hz_ * 0.25),
        1u,
        (echo_capacity_frames_ > 32u) ? (echo_capacity_frames_ - 16u) : 1u);

    rev_send_hp_.set_highpass(260.0, sample_rate_hz_, 0.707);
    rev_send_hp_.reset();
    track_b_vocal_bp_.set_bandpass(1150.0, sample_rate_hz_, 0.65);
    track_b_vocal_bp_.reset();
    lr4_a_.prepare(sample_rate_hz_, 220.0, 2800.0);
    lr4_b_.prepare(sample_rate_hz_, 220.0, 2800.0);
    deck_a_sweep_hp_.set_highpass(18.0, sample_rate_hz_);
    deck_a_sweep_lp_.set_lowpass(19000.0, sample_rate_hz_);
    deck_a_sweep_hp_.reset();
    deck_a_sweep_lp_.reset();

    analysis_decim_ = std::max<std::size_t>(1u, static_cast<std::size_t>(std::lround(sample_rate_hz_ / 4000.0)));
    analysis_decim_cnt_ = 0;
    analysis_mid_accum_ = 0.0f;
    analysis_side_accum_ = 0.0f;
    analysis_full_sq_accum_ = 0.0f;

    const double fs_analysis = sample_rate_hz_ / static_cast<double>(analysis_decim_);
    pending_analysis_fs_.store(fs_analysis, std::memory_order_relaxed);
    analysis_reset_gen_.fetch_add(1u, std::memory_order_release);

    phase_.store(DjMixPhase::Idle, std::memory_order_release);
    active_archetype_.store(DjMixArchetype::None, std::memory_order_relaxed);
    pub_progress_.store(0.0f, std::memory_order_relaxed);
    pub_wsola_stretch_.store(1.0f, std::memory_order_relaxed);
    vocal_duck_gain_.store(1.0f, std::memory_order_relaxed);
}

void DjAutomixProcessor::set_background_analysis_offload(bool enabled) noexcept {
    background_analysis_offload_.store(enabled, std::memory_order_release);
}

void DjAutomixProcessor::seed_known_track_hint(float bpm, int camelot_num, char camelot_letter) noexcept {
    pending_hint_bpm_.store(bpm, std::memory_order_relaxed);
    pending_hint_cnum_.store(camelot_num, std::memory_order_relaxed);
    pending_hint_clet_.store(camelot_letter, std::memory_order_relaxed);
    hint_gen_.fetch_add(1u, std::memory_order_release);

    if (bpm >= 70.0f && bpm <= 170.0f) {
        pub_estimated_bpm_.store(bpm, std::memory_order_relaxed);
        if (pub_bpm_confidence_.load(std::memory_order_relaxed) < 0.45f) {
            pub_bpm_confidence_.store(0.45f, std::memory_order_relaxed);
        }
    }
    if (camelot_num >= 1 && camelot_num <= 12 && (camelot_letter == 'A' || camelot_letter == 'B')) {
        pub_key_camelot_num_.store(camelot_num, std::memory_order_relaxed);
        pub_key_camelot_letter_.store(camelot_letter, std::memory_order_relaxed);
        pub_key_is_minor_.store(camelot_letter == 'A', std::memory_order_relaxed);
        if (pub_key_confidence_.load(std::memory_order_relaxed) < 0.45f) {
            pub_key_confidence_.store(0.45f, std::memory_order_relaxed);
        }
    }
}

void DjAutomixProcessor::push_analysis_decimated(const float* interleaved_lr, std::size_t frames) noexcept {
    if (!interleaved_lr || frames == 0 || analysis_decim_ == 0) return;

    const float inv_decim = 1.0f / static_cast<float>(analysis_decim_);
    for (std::size_t i = 0; i < frames; ++i) {
        const float l = interleaved_lr[2u * i];
        const float r = interleaved_lr[2u * i + 1u];
        const float mid = 0.5f * (l + r);
        const float side = 0.5f * (l - r);
        analysis_mid_accum_ += mid;
        analysis_side_accum_ += side;
        analysis_full_sq_accum_ += mid * mid;
        ++analysis_decim_cnt_;
        if (analysis_decim_cnt_ >= analysis_decim_) {
            const AnalysisDecimSample s{
                analysis_mid_accum_ * inv_decim,
                analysis_side_accum_ * inv_decim,
                analysis_full_sq_accum_ * inv_decim,
            };
            static_cast<void>(analysis_ring_.try_push(s));
            analysis_mid_accum_ = 0.0f;
            analysis_side_accum_ = 0.0f;
            analysis_full_sq_accum_ = 0.0f;
            analysis_decim_cnt_ = 0;
        }
    }
}

void DjAutomixProcessor::poll_background_analysis() noexcept {
    if (!prepared_) return;

    const std::uint64_t rgen = analysis_reset_gen_.load(std::memory_order_acquire);
    if (rgen != bg_seen_reset_gen_) {
        bg_seen_reset_gen_ = rgen;
        const double new_fs = pending_analysis_fs_.load(std::memory_order_relaxed);
        if (std::abs(new_fs - bg_fs_analysis_) > 1.0) {
            configure_bg_analyzer_rate(new_fs);
        }
        onset_count_ = 0;
        onset_write_ = 0;
        hop_accum_frames_ = 0;
        hop_bass_sq_ = hop_full_sq_ = hop_mid_vocal_sq_ = hop_side_sq_ = 0.0;
        bass_lp_state_ = 0.0;
        vocal_probe_bp_.reset();
        prev_bass_rms_ = 0.0f;
        prev_full_rms_ = 0.0f;
        hops_since_bpm_calc_ = 0;
        bpm_confidence_ = 0.0f;
        chroma_buf_pos_ = 0;
        smooth_chroma_.fill(0.0);
        chroma_blocks_seen_ = 0;
        estimated_key_.confidence = 0.0f;
        publish_bg_analysis_telemetry();
    }

    const std::uint64_t hgen = hint_gen_.load(std::memory_order_acquire);
    if (hgen != bg_seen_hint_gen_) {
        bg_seen_hint_gen_ = hgen;
        const float hbpm = pending_hint_bpm_.load(std::memory_order_relaxed);
        const int hcnum = pending_hint_cnum_.load(std::memory_order_relaxed);
        const char hclet = pending_hint_clet_.load(std::memory_order_relaxed);
        if (hbpm >= 70.0f && hbpm <= 170.0f) {
            estimated_bpm_ = hbpm;
            bpm_confidence_ = std::max(bpm_confidence_, 0.45f);
        }
        if (hcnum >= 1 && hcnum <= 12 && (hclet == 'A' || hclet == 'B')) {
            estimated_key_.camelot_number = hcnum;
            estimated_key_.camelot_letter = hclet;
            estimated_key_.is_minor = (hclet == 'A');
            estimated_key_.confidence = std::max(estimated_key_.confidence, 0.45f);
        }
        publish_bg_analysis_telemetry();
    }

    AnalysisDecimSample s{};
    bool processed_any = false;
    while (analysis_ring_.try_pop(s)) {
        processed_any = true;
        const double mid = static_cast<double>(s.mid);
        const double side = static_cast<double>(s.side);

        // 1. Kick/Bass & Vocal-band probe at ~4 kHz
        bass_lp_state_ += bass_lp_coeff_ * (mid - bass_lp_state_);
        hop_bass_sq_ += bass_lp_state_ * bass_lp_state_;
        hop_full_sq_ += static_cast<double>(s.full_sq);
        hop_side_sq_ += side * side;

        float vm = s.mid;
        float vs = s.side;
        vocal_probe_bp_.process(vm, vs);
        hop_mid_vocal_sq_ += static_cast<double>(vm) * static_cast<double>(vm);
        ++hop_accum_frames_;

        // 2. Chromagram 512-sample (~128 ms @ 4 kHz) block
        chroma_buf_[chroma_buf_pos_] = s.mid;
        ++chroma_buf_pos_;
        if (chroma_buf_pos_ >= kChromaBlockSize) {
            chroma_buf_pos_ = 0;
            recompute_key_from_chroma();
        }

        // 3. Complete 10 ms (100 Hz) onset hop
        if (hop_accum_frames_ >= hop_frames_) {
            const double inv = 1.0 / static_cast<double>(hop_accum_frames_);
            const float bass_rms = static_cast<float>(std::sqrt(std::max(0.0, hop_bass_sq_ * inv)));
            const float full_rms = static_cast<float>(std::sqrt(std::max(0.0, hop_full_sq_ * inv)));
            const float vocal_rms = static_cast<float>(std::sqrt(std::max(0.0, hop_mid_vocal_sq_ * inv)));
            const float side_rms = static_cast<float>(std::sqrt(std::max(0.0, hop_side_sq_ * inv)));

            const float kick_flux = std::max(0.0f, bass_rms - prev_bass_rms_);
            const float flux = kick_flux * 1.85f + std::max(0.0f, full_rms - prev_full_rms_) * 0.45f;
            prev_bass_rms_ = bass_rms;
            prev_full_rms_ = full_rms;
            hop_bass_sq_ = hop_full_sq_ = hop_mid_vocal_sq_ = hop_side_sq_ = 0.0;
            hop_accum_frames_ = 0;

            if (full_rms > 0.004f) {
                rolling_energy_rms_ = (rolling_energy_rms_ < 1e-4f)
                    ? full_rms
                    : (rolling_energy_rms_ * 0.996f + full_rms * 0.004f);
            }
            short_energy_rms_ = short_energy_rms_ * 0.92f + full_rms * 0.08f;
            const float center_dom = vocal_rms / std::max(0.008f, vocal_rms + side_rms * 1.35f);
            const float voc_inst = (vocal_rms > 0.025f) ? std::clamp((center_dom - 0.35f) * 2.1f, 0.0f, 1.0f) : 0.0f;
            vocal_activity_ = vocal_activity_ * 0.88f + voc_inst * 0.12f;

            onset_ring_[onset_write_] = flux;
            onset_write_ = (onset_write_ + 1u) % kOnsetRingSize;
            if (onset_count_ < kOnsetRingSize) ++onset_count_;

            ++hops_since_bpm_calc_;
            if (hops_since_bpm_calc_ >= 45u && onset_count_ >= 220u) {
                hops_since_bpm_calc_ = 0;
                recompute_bpm_autocorr();
            }
        }
    }

    if (processed_any) {
        publish_bg_analysis_telemetry();
    }
}

void DjAutomixProcessor::recompute_bpm_autocorr() noexcept {
    const std::size_t window = std::min<std::size_t>(onset_count_, 600u);
    if (window < 200u) return;

    double mean = 0.0;
    for (std::size_t k = 0; k < window; ++k) {
        const std::size_t idx = (onset_write_ + kOnsetRingSize - window + k) % kOnsetRingSize;
        mean += static_cast<double>(onset_ring_[idx]);
    }
    mean /= static_cast<double>(window);
    if (mean < 1e-4) {
        bpm_confidence_ *= 0.85f;
        return;
    }

    double best_score = 0.0;
    double sum_scores = 0.0;
    int score_count = 0;
    std::size_t best_lag = 50u;

    for (std::size_t lag = 36u; lag <= 80u; ++lag) {
        double corr = 0.0;
        const std::size_t pairs = window - lag;
        for (std::size_t k = 0; k < pairs; ++k) {
            const std::size_t i0 = (onset_write_ + kOnsetRingSize - window + k) % kOnsetRingSize;
            const std::size_t i1 = (i0 + lag) % kOnsetRingSize;
            corr += (static_cast<double>(onset_ring_[i0]) - mean) * (static_cast<double>(onset_ring_[i1]) - mean);
        }
        corr /= static_cast<double>(pairs);
        const double pos_corr = std::max(0.0, corr);

        const double bpm = 6000.0 / static_cast<double>(lag);
        const double dist = (bpm - 118.0) / 42.0;
        const double prior = 0.72 + 0.28 * std::exp(-0.5 * dist * dist);
        const double weighted = pos_corr * prior;

        sum_scores += weighted;
        ++score_count;
        if (weighted > best_score) {
            best_score = weighted;
            best_lag = lag;
        }
    }

    if (score_count > 0 && best_score > 1e-7) {
        const double avg = sum_scores / static_cast<double>(score_count);
        const double ratio = best_score / std::max(1e-9, avg);
        const float conf = static_cast<float>(std::clamp((ratio - 1.15) / 2.2, 0.0, 1.0));
        const float cand_bpm = static_cast<float>(std::clamp(6000.0 / static_cast<double>(best_lag), 75.0, 165.0));

        if (conf > 0.12f) {
            if (bpm_confidence_ < 0.15f) estimated_bpm_ = cand_bpm;
            else estimated_bpm_ = estimated_bpm_ * 0.72f + cand_bpm * 0.28f;
            bpm_confidence_ = bpm_confidence_ * 0.6f + conf * 0.4f;
        }
    }
}

void DjAutomixProcessor::recompute_key_from_chroma() noexcept {
    // 12-pitch-class Chromagram over 3 musical octaves (C2 = 65.41 Hz .. B4 = 493.88 Hz) at bg_fs_analysis_ (~4 kHz).
    double block_energy = 0.0;
    for (float s : chroma_buf_) block_energy += static_cast<double>(s) * s;
    if (block_energy < 1e-4) return; // Skip silence so key doesn't drift

    std::array<double, 12> chroma{};
    // Fold octaves 2, 3, and 4 using precomputed Goertzel coefficients (zero std::pow/std::cos per block!)
    for (std::size_t pc = 0; pc < 12u; ++pc) {
        double p_sum = 0.0;
        for (std::size_t oct = 0; oct < 3u; ++oct) {
            if (!chroma_goertzel_valid_[pc][oct]) continue;
            const double coeff = chroma_goertzel_coeff_[pc][oct];
            double s0 = 0.0, s1 = 0.0, s2 = 0.0;
            for (std::size_t i = 0; i < kChromaBlockSize; ++i) {
                s0 = static_cast<double>(chroma_buf_[i]) + coeff * s1 - s2;
                s2 = s1;
                s1 = s0;
            }
            const double power = std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2);
            p_sum += std::sqrt(power);
        }
        chroma[pc] = p_sum;
    }

    // Smooth chroma vector over ~3-4 seconds so chord progressions average into true tonic key
    for (std::size_t pc = 0; pc < 12u; ++pc) {
        smooth_chroma_[pc] = smooth_chroma_[pc] * 0.90 + chroma[pc] * 0.10;
    }
    ++chroma_blocks_seen_;
    if (chroma_blocks_seen_ < 8) return; // Wait ~1s before publishing first key estimate

    // Correlate smoothed chromagram against all 24 Krumhansl-Schmuckler Major/Minor profiles
    double c_mean = 0.0;
    for (double v : smooth_chroma_) c_mean += v;
    c_mean /= 12.0;

    double best_r = -2.0;
    double second_r = -2.0;
    int best_pc = 0;
    bool best_minor = true;

    auto eval_profile = [&](const std::array<double, 12>& prof, bool is_min) {
        double p_mean = 0.0;
        for (double v : prof) p_mean += v;
        p_mean /= 12.0;

        for (int tonic = 0; tonic < 12; ++tonic) {
            double num = 0.0, dc = 0.0, dp = 0.0;
            for (int k = 0; k < 12; ++k) {
                const double cv = smooth_chroma_[static_cast<std::size_t>((tonic + k) % 12)] - c_mean;
                const double pv = prof[static_cast<std::size_t>(k)] - p_mean;
                num += cv * pv;
                dc += cv * cv;
                dp += pv * pv;
            }
            const double r = num / std::sqrt(std::max(1e-12, dc * dp));
            if (r > best_r) {
                second_r = best_r;
                best_r = r;
                best_pc = tonic;
                best_minor = is_min;
            } else if (r > second_r) {
                second_r = r;
            }
        }
    };

    eval_profile(kMajorProfile, false);
    eval_profile(kMinorProfile, true);

    estimated_key_.pitch_class = best_pc;
    estimated_key_.is_minor = best_minor;
    estimated_key_.camelot_number = best_minor
        ? kMinorToCamelot[static_cast<std::size_t>(best_pc)]
        : kMajorToCamelot[static_cast<std::size_t>(best_pc)];
    estimated_key_.camelot_letter = best_minor ? 'A' : 'B';
    // Confidence combines absolute correlation and separation from runner-up key
    const double sep = std::max(0.0, best_r - second_r);
    estimated_key_.confidence = static_cast<float>(std::clamp(best_r * 0.65 + sep * 2.5, 0.0, 1.0));
}

void DjAutomixProcessor::freeze_best_deck_a_phrase() noexcept {
    if (!prepared_ || capture_capacity_frames_ == 0 || capture_valid_frames_ < 2048u) {
        deck_a_loop_frames_ = 0;
        has_rhythmic_pulse_ = false;
        return;
    }

    const double bpm = std::clamp(static_cast<double>(pub_estimated_bpm_.load(std::memory_order_relaxed)), 75.0, 165.0);
    captured_bpm_ = bpm;
    captured_key_ = read_published_key();
    captured_bpm_conf_ = pub_bpm_confidence_.load(std::memory_order_relaxed);

    const double beat_sec = 60.0 / bpm;
    deck_a_beat_frames_ = std::max<std::size_t>(1024u, static_cast<std::size_t>(std::lround(beat_sec * sample_rate_hz_)));

    // Capture a clean 4-beat (1-bar, ~1.5s..2.6s) musical phrase!
    // Always start right at current sample T (zero backward jump) UNLESS the immediate last 2 seconds
    // already faded to near-silence (e.g. a quiet ballad fade-out like Lonely), in which case walk back
    // inside the 12s capture ring to grab the last genuinely audible musical bar so Deck A is never silent!
    const double desired_sec = std::clamp(4.0 * beat_sec, 1.50, 2.80);
    const std::size_t xfade_frames = std::max<std::size_t>(
        128u, static_cast<std::size_t>(sample_rate_hz_ * 0.065)); // 65 ms silky splice
    const std::size_t max_loop = (deck_a_capacity_frames_ > xfade_frames)
        ? (deck_a_capacity_frames_ - xfade_frames)
        : deck_a_capacity_frames_;
    const std::size_t avail_for_loop = (capture_valid_frames_ > xfade_frames)
        ? (capture_valid_frames_ - xfade_frames)
        : 0u;

    const std::size_t loop_frames = std::min<std::size_t>(
        std::min<std::size_t>(static_cast<std::size_t>(std::lround(desired_sec * sample_rate_hz_)), max_loop),
        avail_for_loop);
    if (loop_frames < 2048u) {
        deck_a_loop_frames_ = 0;
        has_rhythmic_pulse_ = false;
        return;
    }

    // Check immediate ending first (bt = 0 = zero jump!); only step backward if the ending already faded silent.
    const std::size_t needed = loop_frames + xfade_frames;
    const std::size_t max_backtrack = (capture_valid_frames_ > needed)
        ? std::min<std::size_t>(capture_valid_frames_ - needed, static_cast<std::size_t>(sample_rate_hz_ * 7.5))
        : 0u;
    const std::size_t bt_step = std::max<std::size_t>(1u, static_cast<std::size_t>(sample_rate_hz_ * 0.5));

    std::size_t chosen_bt = 0;
    double best_rms = -1.0;
    for (std::size_t bt = 0; bt <= max_backtrack; bt += bt_step) {
        const std::size_t end_p = (capture_write_pos_ + capture_capacity_frames_ - bt) % capture_capacity_frames_;
        const std::size_t start_p = (end_p + capture_capacity_frames_ - loop_frames) % capture_capacity_frames_;
        double sq = 0.0;
        const std::size_t stride = std::max<std::size_t>(1u, loop_frames / 384u);
        std::size_t n = 0;
        for (std::size_t i = 0; i < loop_frames; i += stride) {
            const std::size_t idx = (start_p + i) % capture_capacity_frames_;
            const float l = capture_ring_[2 * idx];
            const float r = capture_ring_[2 * idx + 1];
            sq += static_cast<double>(l) * l + static_cast<double>(r) * r;
            ++n;
        }
        const double r_val = (n > 0) ? std::sqrt(sq / static_cast<double>(n * 2u)) : 0.0;
        if (r_val >= 0.045) {
            chosen_bt = bt;
            best_rms = r_val;
            break;
        }
        if (r_val > best_rms) {
            best_rms = r_val;
            chosen_bt = bt;
        }
    }

    const std::size_t region_end = (capture_write_pos_ + capture_capacity_frames_ - chosen_bt) % capture_capacity_frames_;
    const std::size_t body_start = (region_end + capture_capacity_frames_ - loop_frames) % capture_capacity_frames_;
    const std::size_t pre_start = (body_start + capture_capacity_frames_ - xfade_frames) % capture_capacity_frames_;

    // Keep full warm musical body (real-time adaptive vocal ducker handles Track B vocal clashes cleanly!)
    // Apply only a gentle -3 dB softening of harsh vocal presence so Deck A blends like a real DJ deck.
    Biquad2 voc_extract;
    voc_extract.set_bandpass(1450.0, sample_rate_hz_, 1.10);
    voc_extract.reset();

    double rms_sq = 0.0;
    for (std::size_t i = 0; i < loop_frames; ++i) {
        const std::size_t src = (body_start + i) % capture_capacity_frames_;
        const float l = capture_ring_[2 * src];
        const float r = capture_ring_[2 * src + 1];
        float mid = 0.5f * (l + r);
        const float side = 0.5f * (l - r);
        float vm = mid, dummy = 0.0f;
        voc_extract.process(vm, dummy);
        const float clean_mid = mid - vm * 0.30f;
        const float ol = clean_mid + side;
        const float or_ = clean_mid - side;
        deck_a_loop_[2 * i] = ol;
        deck_a_loop_[2 * i + 1] = or_;
        rms_sq += static_cast<double>(ol) * ol + static_cast<double>(or_) * or_;
    }

    // Equal-power splice at the loop wrap so wraparound has 0 clicks
    for (std::size_t i = 0; i < xfade_frames; ++i) {
        const float u = static_cast<float>(i) / static_cast<float>(xfade_frames);
        const float fade_out = std::cos(static_cast<float>(kHalfPi) * u);
        const float fade_in = std::sin(static_cast<float>(kHalfPi) * u);
        const std::size_t dst = loop_frames - xfade_frames + i;
        const std::size_t pre = (pre_start + i) % capture_capacity_frames_;
        deck_a_loop_[2 * dst] = deck_a_loop_[2 * dst] * fade_out + capture_ring_[2 * pre] * fade_in;
        deck_a_loop_[2 * dst + 1] = deck_a_loop_[2 * dst + 1] * fade_out + capture_ring_[2 * pre + 1] * fade_in;
    }

    const double rms = std::sqrt(rms_sq / static_cast<double>(loop_frames * 2u));
    // Gentle outro auto-makeup (capped at +9 dB = 2.8x) so even soft outros stay clearly audible over Track B!
    if (rms > 0.008 && rms < 0.16) {
        const float makeup = static_cast<float>(std::min(2.8, 0.17 / rms));
        for (std::size_t i = 0; i < loop_frames * 2u; ++i) {
            deck_a_loop_[i] = soft_limit(deck_a_loop_[i] * makeup);
        }
    }
    deck_a_loop_frames_ = loop_frames;
    has_rhythmic_pulse_ = (rms > 0.008);
    active_tempo_ratio_ = 1.0;
    wsola_.reset(0.0);

    // IMPORTANT: Do NOT clear echo_buf_ or rev_l_/rev_r_ if PreBloom was already feeding them!
    // That way the stereo reverb + ping-pong echo tail continues with 100% continuous phase across the track switch!
    const double delay_sec = (requested_style_ == DjMixStyle::EchoWash)
        ? std::clamp(beat_sec * 0.75, 0.24, 0.65)
        : std::clamp(beat_sec * 0.50, 0.18, 0.45);
    echo_delay_frames_ = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::lround(delay_sec * sample_rate_hz_)),
        64u,
        (echo_capacity_frames_ > 64u) ? (echo_capacity_frames_ - 32u) : 64u);
    if (phase_.load(std::memory_order_acquire) != DjMixPhase::PreBloom) {
        std::fill(echo_buf_.begin(), echo_buf_.end(), 0.0f);
        echo_write_pos_ = 0;
        for (std::size_t c = 0; c < 4u; ++c) {
            rev_l_[c].clear();
            rev_r_[c].clear();
        }
    }
}

void DjAutomixProcessor::resolve_smart_archetype_for_track_b() noexcept {
    if (requested_style_ != DjMixStyle::SmartAuto) return;

    const DjKeyEstimate cur_key = read_published_key();
    const float cur_bpm = pub_estimated_bpm_.load(std::memory_order_relaxed);
    const float cur_bpm_conf = pub_bpm_confidence_.load(std::memory_order_relaxed);

    // Evaluate Camelot harmonic compatibility between Song A and Song B
    const std::string cam_a = std::to_string(captured_key_.camelot_number) + std::string(1, captured_key_.camelot_letter);
    const std::string cam_b = std::to_string(cur_key.camelot_number) + std::string(1, cur_key.camelot_letter);
    const auto harm = (captured_key_.confidence > 0.28f && cur_key.confidence > 0.28f)
        ? evaluate_camelot_compatibility(cam_a, cam_b)
        : HarmonicCompatibility::AdjacentEnergy;

    // Evaluate smart tempo stretch ratio (half-time & double-time aware!)
    const double raw_ratio = compute_smart_tempo_ratio(captured_bpm_, static_cast<double>(cur_bpm), 0.35);
    const double tempo_diff = std::abs(raw_ratio - 1.0);

    // Apple Music iOS-style Smart AutoMix decision tree:
    if (cur_bpm_conf < 0.18f || captured_bpm_conf_ < 0.18f || tempo_diff > 0.17) {
        // Non-rhythmic track or big tempo jump (>17%) -> lush Echo Washout -> clean Drop-In!
        active_archetype_.store(DjMixArchetype::EchoWashDropIn, std::memory_order_relaxed);
    } else if (harm == HarmonicCompatibility::Clash) {
        // Rhythms lock cleanly, but keys clash -> tighter mid-scoop Harmonic Filter Sweep so chords never clash!
        active_archetype_.store(DjMixArchetype::HarmonicFilterSweep, std::memory_order_relaxed);
    } else {
        // Tempo & harmony align -> Full Beat-Matched Club Blend with WSOLA stretch + 3-band LR4 Bass-Swap!
        active_archetype_.store(DjMixArchetype::BeatMatchedClubBlend, std::memory_order_relaxed);
    }
}

float DjAutomixProcessor::soft_limit(float x) noexcept {
    if (!std::isfinite(x)) return 0.0f;
    const float ax = std::abs(x);
    if (ax <= 0.85f) return x;
    const float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    const float excess = (ax - 0.85f) / 0.14f;
    return sign * (0.85f + 0.14f * std::tanh(excess));
}

void DjAutomixProcessor::begin_prebloom(float blend_seconds, DjMixStyle style) noexcept {
    if (!prepared_) return;
    requested_style_ = style;
    blend_duration_sec_ = std::clamp(static_cast<double>(blend_seconds), 3.0, 12.0);
    prebloom_elapsed_sec_ = 0.0;

    // Configure tempo-synced echo delay and clear reverb/echo cleanly before blooming real Song A!
    const double bpm = std::clamp(static_cast<double>(pub_estimated_bpm_.load(std::memory_order_relaxed)), 75.0, 165.0);
    const double beat_sec = 60.0 / bpm;
    const double delay_sec = (style == DjMixStyle::EchoWash)
        ? std::clamp(beat_sec * 0.75, 0.24, 0.65)
        : std::clamp(beat_sec * 0.50, 0.18, 0.45);
    echo_delay_frames_ = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::lround(delay_sec * sample_rate_hz_)),
        64u,
        (echo_capacity_frames_ > 64u) ? (echo_capacity_frames_ - 32u) : 64u);
    std::fill(echo_buf_.begin(), echo_buf_.end(), 0.0f);
    echo_write_pos_ = 0;
    for (std::size_t c = 0; c < 4u; ++c) {
        rev_l_[c].clear();
        rev_r_[c].clear();
    }
    rev_send_hp_.reset();
    deck_a_sweep_hp_.reset();
    deck_a_sweep_hp_.set_highpass(18.0, sample_rate_hz_);
    phase_.store(DjMixPhase::PreBloom, std::memory_order_release);
}

void DjAutomixProcessor::begin_transition(float blend_seconds, DjMixStyle style) noexcept {
    if (!prepared_) return;
    requested_style_ = style;
    blend_duration_sec_ = std::clamp(static_cast<double>(blend_seconds), 3.0, 12.0);
    freeze_best_deck_a_phrase();
    if (deck_a_loop_frames_ < 2048u) {
        phase_.store(DjMixPhase::Idle, std::memory_order_release);
        return;
    }

    // Initial archetype before Track B's BPM/Key arrive (refined dynamically once Track B plays!)
    switch (style) {
        case DjMixStyle::SmartAuto:
            active_archetype_.store(
                has_rhythmic_pulse_ ? DjMixArchetype::BeatMatchedClubBlend : DjMixArchetype::EchoWashDropIn,
                std::memory_order_relaxed);
            break;
        case DjMixStyle::BassSwap:
            active_archetype_.store(DjMixArchetype::BeatMatchedClubBlend, std::memory_order_relaxed);
            break;
        case DjMixStyle::EchoWash:
            active_archetype_.store(DjMixArchetype::EchoWashDropIn, std::memory_order_relaxed);
            break;
        case DjMixStyle::SmoothCrossfade:
            active_archetype_.store(DjMixArchetype::SmoothOverlap, std::memory_order_relaxed);
            break;
    }

    hold_elapsed_sec_ = 0.0;
    blend_elapsed_sec_ = 0.0;
    track_b_hint_received_ = false;
    saw_input_dip_ = false;
    track_b_archetype_refined_ = false;
    beat_phase_snapped_ = false;
    filter_update_countdown_ = 0;
    track_b_vocal_env_ = 0.0f;
    vocal_duck_gain_.store(1.0f, std::memory_order_relaxed);
    pub_progress_.store(0.0f, std::memory_order_relaxed);
    pub_wsola_stretch_.store(1.0f, std::memory_order_relaxed);

    lr4_a_.reset();
    lr4_b_.reset();
    deck_a_sweep_hp_.reset();
    deck_a_sweep_lp_.reset();
    deck_a_sweep_hp_.set_highpass(18.0, sample_rate_hz_);
    deck_a_sweep_lp_.set_lowpass(19000.0, sample_rate_hz_);
    track_b_vocal_bp_.reset();

    pub_bpm_confidence_.store(0.0f, std::memory_order_relaxed);
    pub_chroma_blocks_seen_.store(0, std::memory_order_relaxed);
    analysis_reset_gen_.fetch_add(1u, std::memory_order_release);

    phase_.store(DjMixPhase::HoldingForTrackB, std::memory_order_release);
}

void DjAutomixProcessor::notify_track_b_ready() noexcept {
    track_b_hint_received_ = true;
}

void DjAutomixProcessor::cancel_transition() noexcept {
    phase_.store(DjMixPhase::Idle, std::memory_order_release);
    active_archetype_.store(DjMixArchetype::None, std::memory_order_relaxed);
    hold_elapsed_sec_ = 0.0;
    blend_elapsed_sec_ = 0.0;
    deck_a_level_.store(0.0f, std::memory_order_relaxed);
    deck_b_level_.store(0.0f, std::memory_order_relaxed);
    vocal_duck_gain_.store(1.0f, std::memory_order_relaxed);
    pub_progress_.store(0.0f, std::memory_order_relaxed);
    pub_wsola_stretch_.store(1.0f, std::memory_order_relaxed);
    active_tempo_ratio_ = 1.0;
}

void DjAutomixProcessor::process_interleaved_stereo(
    float* interleaved_lr,
    std::size_t frames,
    bool capture_enabled,
    bool input_is_silent,
    bool analysis_enabled) noexcept {
    if (!prepared_ || !interleaved_lr || frames == 0) return;

    const double inv_fs = 1.0 / sample_rate_hz_;
    const double block_sec = static_cast<double>(frames) * inv_fs;
    const DjMixPhase cur_phase = phase_.load(std::memory_order_acquire);
    const bool offload_bg = background_analysis_offload_.load(std::memory_order_acquire);

    // 1. IDLE: 100% BIT-TRANSPARENT read-only! Never modifies interleaved_lr!
    //    Only records capture_ring_ when single-stream fallback needs it (capture_enabled == true),
    //    and pushes decimated ~4 kHz samples into the lock-free SPSC ring for off-thread BPM/Key analysis.
    if (cur_phase == DjMixPhase::Idle) {
        float peak = 0.0f;
        if (!input_is_silent) {
            if (capture_enabled && capture_capacity_frames_ > 0) {
                for (std::size_t i = 0; i < frames; ++i) {
                    const float l = interleaved_lr[2u * i];
                    const float r = interleaved_lr[2u * i + 1u];
                    peak = std::max(peak, std::max(std::abs(l), std::abs(r)));
                    capture_ring_[2u * capture_write_pos_] = l;
                    capture_ring_[2u * capture_write_pos_ + 1u] = r;
                    capture_write_pos_ = (capture_write_pos_ + 1u) % capture_capacity_frames_;
                    if (capture_valid_frames_ < capture_capacity_frames_) ++capture_valid_frames_;
                }
            } else {
                for (std::size_t i = 0; i < frames; ++i) {
                    peak = std::max(peak, std::max(std::abs(interleaved_lr[2u * i]),
                                                   std::abs(interleaved_lr[2u * i + 1u])));
                }
            }
            if (analysis_enabled) {
                push_analysis_decimated(interleaved_lr, frames);
                if (!offload_bg) {
                    poll_background_analysis();
                }
            }
        }
        deck_a_level_.store(deck_a_level_.load(std::memory_order_relaxed) * 0.7f, std::memory_order_relaxed);
        deck_b_level_.store(
            deck_b_level_.load(std::memory_order_relaxed) * 0.6f + std::clamp(peak, 0.0f, 1.0f) * 0.4f,
            std::memory_order_relaxed);
        vocal_duck_gain_.store(1.0f, std::memory_order_relaxed);
        active_tempo_ratio_ = 1.0;
        pub_wsola_stretch_.store(1.0f, std::memory_order_relaxed);
        pub_progress_.store(0.0f, std::memory_order_relaxed);
        return;
    }

    // 1.5. PRE-BLOOM: Real Song A plays forward 100% naturally (ZERO jump!) while blooming smoothly
    // into our warm 4-tap stereo hall reverb + tempo-synced 1/2-beat ping-pong echo BEFORE track switch!
    if (cur_phase == DjMixPhase::PreBloom) {
        if (!input_is_silent) {
            if (analysis_enabled) {
                push_analysis_decimated(interleaved_lr, frames);
                if (!offload_bg) {
                    poll_background_analysis();
                }
            }
            if (capture_enabled && capture_capacity_frames_ > 0) {
                for (std::size_t i = 0; i < frames; ++i) {
                    capture_ring_[2u * capture_write_pos_] = interleaved_lr[2u * i];
                    capture_ring_[2u * capture_write_pos_ + 1u] = interleaved_lr[2u * i + 1u];
                    capture_write_pos_ = (capture_write_pos_ + 1u) % capture_capacity_frames_;
                    if (capture_valid_frames_ < capture_capacity_frames_) ++capture_valid_frames_;
                }
            }
        }
        float a_pk = 0.0f;
        const float u = static_cast<float>(std::clamp(prebloom_elapsed_sec_ / 1.6, 0.0, 1.0));
        prebloom_elapsed_sec_ += block_sec;
        deck_a_sweep_hp_.set_highpass(exp_sweep(18.0, 125.0, static_cast<double>(u)), sample_rate_hz_, 0.707);

        for (std::size_t i = 0; i < frames; ++i) {
            float l = input_is_silent ? 0.0f : interleaved_lr[2 * i];
            float r = input_is_silent ? 0.0f : interleaved_lr[2 * i + 1];

            // High-passed reverb/echo send (> 240 Hz) so the bloom sounds airy, warm, and full without mud
            float sl = l, sr = r;
            rev_send_hp_.process(sl, sr);
            const float send = 0.48f * smoothstep(0.0f, 1.0f, u);

            // 4-tap warm damped stereo hall reverb
            float rl = 0.0f, rr = 0.0f;
            for (std::size_t c = 0; c < 4u; ++c) {
                rl += rev_l_[c].tick(sl * send, 0.87f, 0.34f);
                rr += rev_r_[c].tick(sr * send, 0.87f, 0.34f);
            }
            rl *= 0.30f;
            rr *= 0.30f;

            // Tempo-synced ping-pong echo
            const std::size_t er = (echo_write_pos_ + echo_capacity_frames_ - echo_delay_frames_) % echo_capacity_frames_;
            const float dl = echo_buf_[2 * er];
            const float dr = echo_buf_[2 * er + 1];
            echo_buf_[2 * echo_write_pos_] = sl * (send * 0.82f) + dr * 0.48f;
            echo_buf_[2 * echo_write_pos_ + 1] = sr * (send * 0.82f) + dl * 0.48f;
            echo_write_pos_ = (echo_write_pos_ + 1u) % echo_capacity_frames_;

            // Gently lift sub-bass and ease dry Song A down slightly (-1.2 dB) right before handoff
            deck_a_sweep_hp_.process(l, r);
            const float dry_g = 1.0f - 0.14f * u;
            const float ol = soft_limit(l * dry_g + rl * 0.62f + dl * 0.48f);
            const float or_ = soft_limit(r * dry_g + rr * 0.62f + dr * 0.48f);
            interleaved_lr[2 * i] = ol;
            interleaved_lr[2 * i + 1] = or_;
            a_pk = std::max(a_pk, std::max(std::abs(ol), std::abs(or_)));
        }
        deck_a_level_.store(
            deck_a_level_.load(std::memory_order_relaxed) * 0.55f + std::clamp(a_pk, 0.0f, 1.0f) * 0.45f,
            std::memory_order_relaxed);
        deck_b_level_.store(deck_b_level_.load(std::memory_order_relaxed) * 0.7f, std::memory_order_relaxed);
        return;
    }

    // 2. Measure incoming Track B energy
    float in_peak = 0.0f;
    if (!input_is_silent) {
        for (std::size_t i = 0; i < frames; ++i) {
            in_peak = std::max(in_peak, std::max(std::abs(interleaved_lr[2 * i]), std::abs(interleaved_lr[2 * i + 1])));
        }
    }

    // 3. HOLDING FOR TRACK B: Deck A plays seamlessly across Apple Music's track-switch gap (ZERO silence!)
    if (cur_phase == DjMixPhase::HoldingForTrackB) {
        hold_elapsed_sec_ += block_sec;
        if (input_is_silent || in_peak < 0.002f) {
            saw_input_dip_ = true;
        }

        // CRITICAL: Wait until Track B's REAL audible audio arrives (in_peak > 0.005f) before starting the
        // blend countdown! Otherwise Track B's 500-1500 ms priming silence eats up the overlap window before
        // Song B even starts! Safety timeout = 3.2s so an ultra-quiet ambient intro still blends cleanly.
        const bool track_b_audio_live = (!input_is_silent && in_peak > 0.005f);
        const bool start_blend =
            (track_b_hint_received_ && track_b_audio_live && hold_elapsed_sec_ >= 0.12) ||
            (saw_input_dip_ && track_b_audio_live && hold_elapsed_sec_ >= 0.25) ||
            (hold_elapsed_sec_ >= 3.20);

        if (start_blend) {
            phase_.store(DjMixPhase::Blending, std::memory_order_release);
            blend_elapsed_sec_ = 0.0;
            filter_update_countdown_ = 0;
            // Beat-Phase Snap: align WSOLA cursor to nearest beat boundary so Deck A's kick aligns with Track B's entry!
            if (!beat_phase_snapped_ && deck_a_beat_frames_ > 0 && deck_a_loop_frames_ > deck_a_beat_frames_) {
                beat_phase_snapped_ = true;
                const double beat_d = static_cast<double>(deck_a_beat_frames_);
                const double snapped = std::round(wsola_.analysis_cursor / beat_d) * beat_d;
                wsola_.analysis_cursor = std::fmod(std::max(0.0, snapped), static_cast<double>(deck_a_loop_frames_));
            }
        } else {
            // Zero-jump seamless hold: lush stereo hall reverb + tempo echo continue ringing out from
            // exact sample T of Song A, gently supported by the vocal-free instrumental pulse if rhythmic!
            float a_pk = 0.0f;
            const auto arch = active_archetype_.load(std::memory_order_relaxed);
            const float pulse_gain = (arch == DjMixArchetype::EchoWashDropIn || !has_rhythmic_pulse_)
                ? 0.0f
                : static_cast<float>(0.84 * std::exp(-hold_elapsed_sec_ * 0.25));
            for (std::size_t i = 0; i < frames; ++i) {
                float al = 0.0f, ar = 0.0f;
                if (pulse_gain > 0.01f) {
                    wsola_.read_next_frame(deck_a_loop_.data(), deck_a_loop_frames_, 1.0, al, ar);
                }
                float rl = 0.0f, rr = 0.0f;
                for (std::size_t c = 0; c < 4u; ++c) {
                    rl += rev_l_[c].tick(al * pulse_gain * 0.18f, 0.87f, 0.34f);
                    rr += rev_r_[c].tick(ar * pulse_gain * 0.18f, 0.87f, 0.34f);
                }
                rl *= 0.25f;
                rr *= 0.25f;

                const std::size_t er = (echo_write_pos_ + echo_capacity_frames_ - echo_delay_frames_) % echo_capacity_frames_;
                const float dl = echo_buf_[2 * er];
                const float dr = echo_buf_[2 * er + 1];
                echo_buf_[2 * echo_write_pos_] = al * pulse_gain * 0.14f + dr * 0.52f;
                echo_buf_[2 * echo_write_pos_ + 1] = ar * pulse_gain * 0.14f + dl * 0.52f;
                echo_write_pos_ = (echo_write_pos_ + 1u) % echo_capacity_frames_;

                const float ol = soft_limit(al * pulse_gain + rl * 0.72f + dl * 0.58f);
                const float or_ = soft_limit(ar * pulse_gain + rr * 0.72f + dr * 0.58f);
                interleaved_lr[2 * i] = ol;
                interleaved_lr[2 * i + 1] = or_;
                a_pk = std::max(a_pk, std::max(std::abs(ol), std::abs(or_)));
            }
            deck_a_level_.store(
                deck_a_level_.load(std::memory_order_relaxed) * 0.55f + std::clamp(a_pk, 0.0f, 1.0f) * 0.45f,
                std::memory_order_relaxed);
            deck_b_level_.store(deck_b_level_.load(std::memory_order_relaxed) * 0.7f, std::memory_order_relaxed);
            return;
        }
    }

    // 4. BLENDING: True simultaneous Deck A + Deck B overlapping DJ mix!
    // Feed incoming Track B into analyzers & capture ring so Track B's BPM, Key, & Vocal presence lock live!
    if (!input_is_silent) {
        if (analysis_enabled) {
            push_analysis_decimated(interleaved_lr, frames);
            if (!offload_bg) {
                poll_background_analysis();
            }
        }
        if (capture_enabled && capture_capacity_frames_ > 0) {
            for (std::size_t i = 0; i < frames; ++i) {
                capture_ring_[2u * capture_write_pos_] = interleaved_lr[2u * i];
                capture_ring_[2u * capture_write_pos_ + 1u] = interleaved_lr[2u * i + 1u];
                capture_write_pos_ = (capture_write_pos_ + 1u) % capture_capacity_frames_;
                if (capture_valid_frames_ < capture_capacity_frames_) ++capture_valid_frames_;
            }
        }
    }

    const float cur_bpm_conf = pub_bpm_confidence_.load(std::memory_order_relaxed);
    const int cur_chroma_blocks = pub_chroma_blocks_seen_.load(std::memory_order_relaxed);
    const float cur_bpm = pub_estimated_bpm_.load(std::memory_order_relaxed);

    // Once Track B has played ~1.5s and our live analyzer locks onto Track B's BPM/Key,
    // dynamically refine SmartAuto archetype & glide pitch-preserving WSOLA stretch cleanly onto Track B's tempo!
    if (!track_b_archetype_refined_ && blend_elapsed_sec_ >= 1.4 && (cur_bpm_conf > 0.22f || cur_chroma_blocks >= 10)) {
        track_b_archetype_refined_ = true;
        resolve_smart_archetype_for_track_b();
    }
    const auto arch = active_archetype_.load(std::memory_order_relaxed);
    if ((arch == DjMixArchetype::BeatMatchedClubBlend ||
         arch == DjMixArchetype::HarmonicFilterSweep) &&
        cur_bpm_conf > 0.24f && captured_bpm_ > 60.0) {
        // Pitch-preserving WSOLA tempo lock up to ±16% (half-time & double-time aware, ZERO pitch shift!)
        const double target_ratio = compute_smart_tempo_ratio(captured_bpm_, static_cast<double>(cur_bpm), 0.16);
        active_tempo_ratio_ = active_tempo_ratio_ * 0.92 + target_ratio * 0.08;
    } else {
        active_tempo_ratio_ = active_tempo_ratio_ * 0.95 + 1.0 * 0.05;
    }
    pub_wsola_stretch_.store(static_cast<float>(active_tempo_ratio_), std::memory_order_relaxed);

    float block_a_pk = 0.0f;
    float block_b_pk = 0.0f;
    float local_duck = vocal_duck_gain_.load(std::memory_order_relaxed);
    constexpr std::size_t kFilterStepFrames = 64u;
    const float voc_attack = 1.0f - std::exp(-1.0f / static_cast<float>(std::max(100.0, sample_rate_hz_ * 0.025)));
    const float voc_release = 1.0f - std::exp(-1.0f / static_cast<float>(std::max(100.0, sample_rate_hz_ * 0.180)));

    for (std::size_t i = 0; i < frames; ++i) {
        const double t_raw = blend_elapsed_sec_ / blend_duration_sec_;
        const float t = static_cast<float>(std::clamp(t_raw, 0.0, 1.0));
        blend_elapsed_sec_ += inv_fs;

        // Read pitch-preserving WSOLA Deck A stereo frame!
        float al = 0.0f, ar = 0.0f;
        wsola_.read_next_frame(deck_a_loop_.data(), deck_a_loop_frames_, active_tempo_ratio_, al, ar);

        // Read live incoming Track B stereo frame
        float bl = input_is_silent ? 0.0f : interleaved_lr[2 * i];
        float br = input_is_silent ? 0.0f : interleaved_lr[2 * i + 1];

        // Adaptive Center-Channel Anti-Vocal-Clash Detector on Track B!
        // When Track B has strong center-channel vocal energy (300..3000 Hz), smoothly duck Deck A's center mids
        // (-10 to -16 dB) while preserving Deck A's stereo pads, synths, and hi-hats!
        float bm_probe = 0.5f * (bl + br);
        float bs_probe = 0.5f * (bl - br);
        track_b_vocal_bp_.process(bm_probe, bs_probe);
        const float b_voc_abs = std::max(0.0f, std::abs(bm_probe) - std::abs(bs_probe) * 0.65f);
        const float env_coeff = (b_voc_abs > track_b_vocal_env_) ? voc_attack : voc_release;
        track_b_vocal_env_ += (b_voc_abs - track_b_vocal_env_) * env_coeff;
        const float target_duck = (track_b_vocal_env_ > 0.045f)
            ? std::clamp(1.0f - (track_b_vocal_env_ - 0.045f) * 4.5f, 0.18f, 1.0f)
            : 1.0f;
        local_duck += (target_duck - local_duck) * 0.0025f;

        // Smooth DJ sweep filters every 64 frames (zero zipper noise)
        if (filter_update_countdown_ == 0) {
            filter_update_countdown_ = kFilterStepFrames;
            if (arch == DjMixArchetype::EchoWashDropIn) {
                deck_a_sweep_hp_.set_highpass(exp_sweep(25.0, 420.0, static_cast<double>(t)), sample_rate_hz_, 0.72);
                deck_a_sweep_lp_.set_lowpass(exp_sweep(18500.0, 1200.0, static_cast<double>(t)), sample_rate_hz_, 0.88);
            } else if (arch == DjMixArchetype::HarmonicFilterSweep) {
                deck_a_sweep_hp_.set_highpass(exp_sweep(40.0, 2400.0, static_cast<double>(t)), sample_rate_hz_, 0.85);
                deck_a_sweep_lp_.set_lowpass(exp_sweep(18500.0, 5200.0, static_cast<double>(t)), sample_rate_hz_, 0.707);
            } else {
                deck_a_sweep_hp_.set_highpass(exp_sweep(20.0, 900.0, std::max(0.0, (static_cast<double>(t) - 0.55) / 0.45)), sample_rate_hz_, 0.72);
                deck_a_sweep_lp_.set_lowpass(exp_sweep(19000.0, 7200.0, static_cast<double>(t)), sample_rate_hz_, 0.707);
            }
        }
        --filter_update_countdown_;

        float out_a_l = 0.0f, out_a_r = 0.0f;
        float out_b_l = 0.0f, out_b_r = 0.0f;

        if (arch == DjMixArchetype::BeatMatchedClubBlend ||
            arch == DjMixArchetype::HarmonicFilterSweep) {
            // --- PHASE-COHERENT 3-BAND LINKWITZ-RILEY (LR4) CLUB ISOLATOR + VOCAL ANTI-CLASH ---
            float a_lo_l, a_lo_r, a_mid_l, a_mid_r, a_hi_l, a_hi_r;
            float b_lo_l, b_lo_r, b_mid_l, b_mid_r, b_hi_l, b_hi_r;
            lr4_a_.split(al, ar, a_lo_l, a_lo_r, a_mid_l, a_mid_r, a_hi_l, a_hi_r);
            lr4_b_.split(bl, br, b_lo_l, b_lo_r, b_mid_l, b_mid_r, b_hi_l, b_hi_r);

            const float b_entry = smoothstep(0.0f, 0.30f, t);
            const float bass_swap = smoothstep(0.32f, 0.56f, t);
            const float pulse_scale = has_rhythmic_pulse_ ? 0.92f : 0.0f;
            const float g_a_low = pulse_scale * (1.0f - bass_swap);
            const float g_b_low = b_entry * (0.18f + 0.82f * bass_swap);

            const bool key_clash = (arch == DjMixArchetype::HarmonicFilterSweep);
            const float g_a_mid_base = pulse_scale * std::max(0.0f, std::cos(static_cast<float>(kHalfPi) * std::clamp(t * (key_clash ? 1.35f : 1.15f), 0.0f, 1.0f)));
            const float a_mid_c = 0.5f * (a_mid_l + a_mid_r) * g_a_mid_base * local_duck * (key_clash ? 0.60f : 1.0f);
            const float a_mid_s = 0.5f * (a_mid_l - a_mid_r) * g_a_mid_base;
            const float a_mid_out_l = a_mid_c + a_mid_s;
            const float a_mid_out_r = a_mid_c - a_mid_s;

            const float g_b_mid = smoothstep(0.0f, 0.38f, t);
            const float g_a_hi = pulse_scale * std::pow(std::max(0.0f, std::cos(static_cast<float>(kHalfPi) * t)), 1.05f);
            const float g_b_hi = smoothstep(0.0f, 0.32f, t);

            float dry_a_l = a_lo_l * g_a_low + a_mid_out_l + a_hi_l * g_a_hi;
            float dry_a_r = a_lo_r * g_a_low + a_mid_out_r + a_hi_r * g_a_hi;
            deck_a_sweep_hp_.process(dry_a_l, dry_a_r);
            deck_a_sweep_lp_.process(dry_a_l, dry_a_r);

            const float tail_fade = 1.0f - smoothstep(0.55f, 1.0f, t);
            float rl = 0.0f, rr = 0.0f;
            for (std::size_t c = 0; c < 4u; ++c) {
                rl += rev_l_[c].tick(a_hi_l * g_a_hi * 0.16f, 0.85f * tail_fade, 0.38f);
                rr += rev_r_[c].tick(a_hi_r * g_a_hi * 0.16f, 0.85f * tail_fade, 0.38f);
            }
            rl *= 0.25f;
            rr *= 0.25f;

            const std::size_t echo_read = (echo_write_pos_ + echo_capacity_frames_ - echo_delay_frames_) % echo_capacity_frames_;
            const float dl = echo_buf_[2 * echo_read];
            const float dr = echo_buf_[2 * echo_read + 1];
            const float fb = 0.44f * (1.0f - smoothstep(0.65f, 1.0f, t));
            echo_buf_[2 * echo_write_pos_] = (a_hi_l * g_a_hi * 0.18f) + dr * fb;
            echo_buf_[2 * echo_write_pos_ + 1] = (a_hi_r * g_a_hi * 0.18f) + dl * fb;
            echo_write_pos_ = (echo_write_pos_ + 1u) % echo_capacity_frames_;

            const float tail_duck = 0.55f + 0.45f * local_duck;
            out_a_l = dry_a_l + (rl * 0.68f + dl * 0.54f) * tail_fade * tail_duck;
            out_a_r = dry_a_r + (rr * 0.68f + dr * 0.54f) * tail_fade * tail_duck;
            out_b_l = b_lo_l * g_b_low + b_mid_l * g_b_mid + b_hi_l * g_b_hi;
            out_b_r = b_lo_r * g_b_low + b_mid_r * g_b_mid + b_hi_r * g_b_hi;
        } else if (arch == DjMixArchetype::EchoWashDropIn) {
            const float tail_fade = 1.0f - smoothstep(0.48f, 1.0f, t);
            float rl = 0.0f, rr = 0.0f;
            for (std::size_t c = 0; c < 4u; ++c) {
                rl += rev_l_[c].tick(0.0f, 0.87f * tail_fade, 0.36f);
                rr += rev_r_[c].tick(0.0f, 0.87f * tail_fade, 0.36f);
            }
            rl *= 0.25f;
            rr *= 0.25f;

            const std::size_t echo_read = (echo_write_pos_ + echo_capacity_frames_ - echo_delay_frames_) % echo_capacity_frames_;
            const float dl = echo_buf_[2 * echo_read];
            const float dr = echo_buf_[2 * echo_read + 1];
            const float fb = 0.50f * (1.0f - smoothstep(0.65f, 1.0f, t));
            echo_buf_[2 * echo_write_pos_] = dr * fb;
            echo_buf_[2 * echo_write_pos_ + 1] = dl * fb;
            echo_write_pos_ = (echo_write_pos_ + 1u) % echo_capacity_frames_;

            const float gain_b = smoothstep(0.0f, 0.42f, t);
            const float tail_duck = 0.55f + 0.45f * local_duck;
            out_a_l = (rl * 0.78f + dl * 0.64f) * tail_fade * tail_duck;
            out_a_r = (rr * 0.78f + dr * 0.64f) * tail_fade * tail_duck;
            out_b_l = bl * gain_b;
            out_b_r = br * gain_b;
        } else {
            const float gain_a = std::max(0.0f, std::cos(static_cast<float>(kHalfPi) * t));
            const float gain_b = smoothstep(0.0f, 0.45f, t);
            out_a_l = al * gain_a * 0.55f;
            out_a_r = ar * gain_a * 0.55f;
            out_b_l = bl * gain_b;
            out_b_r = br * gain_b;
        }

        interleaved_lr[2 * i] = soft_limit(out_a_l + out_b_l);
        interleaved_lr[2 * i + 1] = soft_limit(out_a_r + out_b_r);

        block_a_pk = std::max(block_a_pk, std::max(std::abs(out_a_l), std::abs(out_a_r)));
        block_b_pk = std::max(block_b_pk, std::max(std::abs(out_b_l), std::abs(out_b_r)));
    }

    vocal_duck_gain_.store(local_duck, std::memory_order_relaxed);
    deck_a_level_.store(
        deck_a_level_.load(std::memory_order_relaxed) * 0.55f + std::clamp(block_a_pk, 0.0f, 1.0f) * 0.45f,
        std::memory_order_relaxed);
    deck_b_level_.store(
        deck_b_level_.load(std::memory_order_relaxed) * 0.55f + std::clamp(block_b_pk, 0.0f, 1.0f) * 0.45f,
        std::memory_order_relaxed);
    const float prog = (blend_duration_sec_ > 0.0)
        ? static_cast<float>(std::clamp(blend_elapsed_sec_ / blend_duration_sec_, 0.0, 1.0))
        : 0.0f;
    pub_progress_.store(prog, std::memory_order_relaxed);

    if (blend_elapsed_sec_ >= blend_duration_sec_) {
        phase_.store(DjMixPhase::Idle, std::memory_order_release);
        active_archetype_.store(DjMixArchetype::None, std::memory_order_relaxed);
        blend_elapsed_sec_ = 0.0;
        deck_a_level_.store(0.0f, std::memory_order_relaxed);
        vocal_duck_gain_.store(1.0f, std::memory_order_relaxed);
        pub_progress_.store(0.0f, std::memory_order_relaxed);
        pub_wsola_stretch_.store(1.0f, std::memory_order_relaxed);
        active_tempo_ratio_ = 1.0;
    }
}

DjMixTelemetry DjAutomixProcessor::telemetry() const noexcept {
    DjMixTelemetry t{};
    t.phase = phase_.load(std::memory_order_acquire);
    t.active_archetype = active_archetype_.load(std::memory_order_relaxed);
    t.progress = (t.phase == DjMixPhase::Blending) ? pub_progress_.load(std::memory_order_relaxed) : 0.0f;
    t.deck_a_level = deck_a_level_.load(std::memory_order_relaxed);
    t.deck_b_level = deck_b_level_.load(std::memory_order_relaxed);
    t.estimated_bpm = pub_estimated_bpm_.load(std::memory_order_relaxed);
    t.bpm_confidence = pub_bpm_confidence_.load(std::memory_order_relaxed);
    t.wsola_stretch = pub_wsola_stretch_.load(std::memory_order_relaxed);
    const float duck = vocal_duck_gain_.load(std::memory_order_relaxed);
    t.vocal_duck_db = (duck < 0.99f)
        ? static_cast<float>(20.0 * std::log10(std::max(0.05f, duck)))
        : 0.0f;
    t.rolling_energy_rms = pub_rolling_energy_rms_.load(std::memory_order_relaxed);
    t.short_energy_rms = pub_short_energy_rms_.load(std::memory_order_relaxed);
    t.vocal_activity = pub_vocal_activity_.load(std::memory_order_relaxed);
    t.key = read_published_key();
    return t;
}

} // namespace betteram::core
